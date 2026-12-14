# Scheduler

Sources: `kernel/sched/`, `kernel/arch/x86_64/switch.asm`,
`kernel/include/sched/`.

## Policy

A **multi-level feedback queue**: three levels, 0 (top) to 2 (bottom), each
a FIFO run queue. It ranks tasks by what they have done. A task that
mostly waits uses little CPU and stays at the top, so when it wakes it runs
at once, ahead of everything below it. A CPU-bound task sinks. Nothing is
declared: there is no priority syscall.

1. The highest level with a runnable task runs. Within a level, round robin.
2. A new task (`kthread_create`, `spawn`) starts at the top.
3. A task that has used one slice of CPU at its level, in one piece or in
   many, moves down one level. At the bottom it gets a new slice and goes
   to the back: round robin.
4. A task that wakes ranked above the running task preempts it, and so
   does any task that wakes while idle runs. The task it cuts short keeps
   its place.
5. Once a second, tasks that wait, and tasks that starve (queued through a
   whole second without running), go back to the top.

| Level | Slice | For |
|------:|------:|-----|
| 0 | 2 ms | tasks that mostly wait |
| 1 | 5 ms | a short burst of work, such as a command that computes for a few ms: it finishes before it reaches the bottom, 7 ms in all |
| 2 | 10 ms | CPU-bound tasks, with round robin's slice: they share the CPU exactly as under round robin |

Slices count ticks (1 ms at 1000 Hz). An idle task (`sti; hlt`) runs when
every queue is empty and is never queued itself. The boot context becomes
task 1, `kmain`, which also adopts orphans; idle is task 0.

**`sched=rr`** on the command line starts every task at the bottom level
and turns the boost off. No task then ranks above another, so the policy
is round robin. It is the latency benchmark's baseline and a fallback,
like `noapic`, and `make test` runs the in-kernel suite with it as well.

### Charging CPU time

**Slices count ticks.** The tick takes one from the running task's slice
and, at zero, asks for a switch; that switch moves the task down a level
(rule 3). CPU-bound tasks therefore move through the levels in step, and
at the bottom they get exactly the same ticks in the same order.

**Runs shorter than a tick are charged with the TSC.** A task that runs
between two ticks and blocks before the next is never running when a tick
lands, so ticks alone never charge it. It would stay at the top for ever
and, by rule 4, preempt everything below it each time it woke: a known way
to take most of the CPU from a tick-based scheduler without any privilege
(Tsafrir, Etsion and Feitelson, "Secretly Monopolizing the CPU Without
Superuser Privileges", USENIX Security 2007). So every pass through
`schedule()` also adds the TSC time since the task was switched in to its
`level_cycles`, and a task whose `level_cycles` reach its level's slice
moves down then, whatever its tick count. This applies above the bottom
only: at the bottom there is nowhere to move, and slices stay pure ticks.
Under emulation the TSC and the tick drift apart by part of a tick, so a
task cut short can move down a tick early, above the bottom only.

**A slice is refilled when it runs out or the task changes level**, not
when the task is switched in, so blocking just before a slice ends buys no
fresh one.

### Cut short, a task keeps its place

A task preempted by one ranked above it goes back to the **front** of its
level, with the rest of its slice. At the back, as the design first had
it, it would wait a whole round for that rest and another for its next
slice: every cut cost it a slice. The fairness test caught it. The console
thread wakes every 50 ms, and in 400 ms two of four spinners, the two it
happened to cut, fell 40 ticks behind the other two.

### The boost

Once a second the tick lifts, back to the top with a whole slice:

- **tasks that wait** (blocked): one that was CPU-bound and now mostly
  waits, such as a shell after a long listing, ranks at the top again;
- **tasks that starve**: queued since the previous boost without running.
  Each task sinks after 7 ms of CPU above the bottom, but every new task
  starts at the top, so a steady stream of them could hold the bottom off
  for ever. A task held off waits less than two seconds.

**Tasks that run stay where they are.** The design first boosted every
task, as the textbook rule does. That restarts the round at the bottom:
tasks that had their turn in it stay a slice ahead of those that had not,
for good, and the fairness test, which forces a boost halfway through,
failed with it. Lifting CPU-bound tasks would also put them back among the
waiting ones at the top for 7 ms each, once a second.

`ran_lately` tells starving from running: set at every switch-in, cleared
by each boost, except for the task on the CPU, which runs on into the next
period.

### Wakeups

`wake_locked()` queues a task at the back of its level, then asks for a
switch if the task ranks above the running one, or if idle is running. The
switch comes at an existing preemption point (below): at once on
interrupt exit if an interrupt woke it (a key, COM1, the end of a sleep,
an IPI), within a tick if a task did (a pipe, a mutex). A task never
preempts one at its own level, and a task woken while it is still running
is not queued and preempts nothing.

Leaving idle is faster in both modes: a wakeup that does not come from the
tick no longer waits for the next tick to end idle.

**`yield`** puts the task at the back of its own level, so the CPU goes
only to tasks at that level or above. A task alone at the highest level in
use gets the CPU straight back; one that spins on `yield` still sinks after
7 ms of CPU, through the TSC charge.

### Limits

- No priority inheritance. A task holding a mutex that a task above it
  waits for can be held up by tasks in between, but not for long: they
  sink after 7 ms of CPU.
- Wait queues stay first come, first served, whatever the waiters' levels.
- A pipeline whose reader ranks above its writer switches more: each write
  can wake the reader and preempt the writer.
- Under TCG, drawing a framebuffer scroll takes up to 8.4 ms
  ([console.md](console.md)), more than the 7 ms above the bottom, so a
  shell that scrolls the screen sinks until the next boost.
- The TSC charge assumes a constant-rate TSC. Where it follows the clock
  speed, runs shorter than a tick are charged in proportion; only moving
  down above the bottom depends on that.

## Task lifecycle

```
 kthread_create ──► RUNNABLE ◄──────► RUNNING ──task_exit──► ZOMBIE ──task_wait──► freed
                       ▲                 │
                       └──── BLOCKED ◄───┘   sleep_ms, wait_event, task_wait
```

A task never frees its own kernel stack, since it is running on it:
- **Joinable** tasks are reaped by their parent in `task_wait()`, which also
  delivers the exit code.
- **Detached** tasks (`KTHREAD_DETACHED`) are freed by whichever task runs
  next (see below).

A process's address space and FPU area go back at exit, not at reaping.
`task_exit()` first calls `sched_arch_task_exit()`, which detaches both,
moves the task onto the kernel's page tables (interrupts off for that
step, so a preemption can only switch it back in on the kernel's tables),
and then frees both. A zombie holds only its task struct and its 16 KiB
kernel stack, so a parent that never waits pins little.

Orphans are re-parented to `kmain`.

**At most `TASK_MAX` (256) tasks.** The count (`sched_stats.allocated`)
runs from allocation to the final free, so it includes zombies, tasks
being built or freed, and the boot and idle tasks. Creation beyond it
fails: `kthread_create()` returns NULL and `spawn` returns `-EAGAIN`. A
spawn loop in user mode therefore cannot take every frame for kernel
stacks and address spaces. A build-time check keeps `TASK_MAX` plus
vmalloc's quarantine within its reuse ring, so kernel stacks recycle
freed VA instead of growing the page tables (see [memory.md](memory.md)).

## The context switch

```nasm
switch_context:            ; rdi = prev, rsi = next
    push rbp, rbx, r12, r13, r14, r15
    mov  [rdi + saved_rsp], rsp
    mov  rsp, [rsi + saved_rsp]
    mov  rax, rdi          ; "who ran before me", for the resumed task
    pop  r15, r14, r13, r12, rbx, rbp
    ret
```

Only callee-saved registers are saved: `switch_context` is an ordinary C
call, so the compiler already treats the others as clobbered. The return
value matters. The task that resumes learns which task it replaced, and
that is the first moment a detached zombie's stack is provably unused,
so `finish_switch()` frees it there.

A new task's stack is built so that the first `ret` lands in
`task_trampoline` with RSP 16-byte aligned, the entry function in R12, its
argument in R13, and RBP = 0, which terminates panic backtraces.

## Locking across the switch

One IRQ-safe lock, `sched_lock`, protects every task's state, the run
queues, the sleep list, the wait queues and the task tree. `schedule()`
takes it, and the task that resumes *after* the switch releases it
(`finish_switch`), so the lock is held across `switch_context` with
interrupts off. `preempt_count` (per CPU) passes from one task to the next
the same way.

## Preemption

The timer tick sets `need_resched` when the slice runs out, and a wakeup
sets it when the woken task ranks above the running one. The switch itself
happens in two places:
- **interrupt exit**: `irq_exit_hook()`, after the PIC has been sent EOI;
- **re-enabling preemption** (`spin_unlock_irqrestore`, `preempt_enable`),
  so a slice that expired while a lock was held is honoured as soon as it
  is released.

In both cases only when `preempt_count == 0`.

`schedule()` panics if called while atomic (`preempt_count > 0`) or from
an IRQ handler. Both are bugs that would otherwise hang the machine
somewhere else entirely.

## Never losing a wakeup

`wait_event(wq, cond)` is:

```c
for (;;) {
    sched_prepare_wait(wq);  /* join wq, state = BLOCKED */
    if (cond) break;         /* re-check AFTER becoming BLOCKED */
    schedule();
}
sched_finish_wait(wq);       /* leave wq, state = RUNNING */
```

A waker that runs after `prepare_wait` finds the task on the queue and
makes it runnable, so the wakeup cannot fall in the gap.

**A wakeup can find its target still running.** An interrupt that arrives
between `prepare_wait` and `schedule()` may wake the very task it
interrupted. That task is still on the CPU, so `wake_locked()` only makes
it RUNNING again and does not queue it. Queueing it would leave a stale
run-queue entry once it carried on, and if it then exited, the zombie
would be scheduled (or a freed task left queued). If the task still calls
`schedule()`, a RUNNING task there is simply a yield. `task_exit()` checks
the rule: an exiting task found on the run queue is a `BUG_ON`.

**The subtle case is preemption.** If the timer preempts a task between
`prepare_wait` and `schedule()`, the task is BLOCKED. A naive scheduler
would leave it off the run queue, and if the wakeup had already happened
(the condition is true), nothing would ever wake it. So two paths:

- `schedule()` (voluntary) leaves a BLOCKED task off the run queue.
- `sched_preempt()` (involuntary) puts the task back on the run queue
  **whatever its state**. The worst outcome is one extra loop iteration.

`sleep_ms()` loops on its deadline for the same reason: a preemption can
make `schedule()` return early, but never the sleep. The sleep list is
sorted by deadline, so the tick only ever inspects its head.

**Sleeps are a minimum.** `sleep_ms(ms)` waits for `ms` rounded up to whole
ticks, plus one. The current tick is already partly over when the sleep
starts, so `n` tick deliveries can come just over `n - 1` tick periods
later: without the extra tick, `sleep_ms(1)` returned as little as 130 µs
after it was called. (`sleep_ticks(n)` itself counts tick deliveries and
adds nothing.)

## Sleeping mutex

`struct mutex`: blocking, non-recursive, owner-checked. Lock is
`wait_event(&m->waiters, compare_exchange(owner, NULL, current))`; unlock
clears the owner and wakes one waiter. If a running task grabs the lock
first, the woken waiter just blocks again and is woken by that owner's
unlock. Recursive locking, unlocking by a non-owner, and use from IRQ
context all panic.

## Tests (`tests/kernel/test_sched.c`)

| Test | What it proves |
|------|----------------|
| exit code through `task_wait`; `-ECHILD` | lifecycle and reaping |
| four CPU-bound threads that never yield all make progress, and their CPU time in ticks is within one slice of each other (plus two ticks for the exit runs), across the console thread's wakeups and a boost forced halfway through | preemption works, CPU-bound tasks share the CPU exactly, a task cut short keeps its place, and a boost leaves running tasks alone (loop counts are no measure under emulation: they follow the host) |
| a thread with the CPU to itself is at level 0 for its first 2 ticks of CPU, level 1 for the next 5, then level 2 (retried if another task or a boost runs meanwhile) | rules 2 and 3, in ticks |
| a thread that runs half of every tick and sleeps across each tick edge leaves the top after about 2 ms of its own CPU, though the tick charged it less than its 2-tick slice | runs shorter than a tick are charged: without the TSC it would stay at the top for ever |
| with four spinners at the bottom, a thread that sleeps 2 ticks at a time runs within a tick of every one of 20 wakeups | rule 4: a wakeup preempts the levels below (round robin would make it wait up to 40 ticks) |
| a boost (forced through a test hook) lifts a thread asleep at the bottom, leaves a running spinner there, and lifts the spinner once it is held off the CPU from one boost to the next; the last periodic boost is less than a second old | rule 5, and that the tick keeps applying it |
| `sleep_ms(30)` lasts ≥ 30 ticks (and, loosely, < 80); `sleep_ms(1)`, started at 20 points within a tick, always spans ≥ 2 tick deliveries; sleepers wake in deadline order | sleep list, sleep rounding |
| a waiter whose wait condition sends a self-IPI, so the interrupt handler wakes it while it is still running, 4 times; the waiter checks it is not queued, then exits | the `wake_locked()` rule (needs a local APIC) |
| producer/consumer through a 4-slot buffer, 3000 items | no lost wakeups (a lost one hangs the test, which the runner fails on timeout) |
| 4 threads doing read-*yield*-write on a counter under a mutex: exactly 1200 | mutual exclusion under forced interleaving |
| mutex misuse; `schedule()` while atomic | misuse is caught, not hung |
| orphan adopted and reaped by `kmain` | re-parenting |
| 200 threads created and reaped, after a warm-up round of 200; detached threads | all memory is returned: every frame and heap object; a detached thread frees itself |

The fairness test measures across a forced boost, so it first waits until
the boost period has room for its 400-tick window plus a margin. A periodic
boost inside the window would clear every queued task's `ran_lately` mark,
and the forced boost would then lift the spinners it is meant to leave
alone: 7 ticks each at the upper levels. That is the starvation rule doing
its job, not a fairness failure, and it is what failed one KVM run in CI
(ticks 117 107 111 104, 13 apart) before the wait went in.

The four MLFQ tests skip under `sched=rr`, where `make test` runs the
suite once more.

The timing-sensitive tests were run 18 times with 6 QEMU instances
competing for 4 host cores, with no failures. Two harness bugs turned up
along the way:
- concurrent runs contended for the disk image's write lock (fixed with
  `-snapshot`),
- the original TSC-vs-PIT test was asserting emulator timing fidelity;
  it now checks the PIT programming exactly. Rate checks for the TSC and
  the LAPIC timer were added later, against the test's own PIT window
  and with a measured error bound (see [interrupts.md](interrupts.md)).

The MLFQ suite was later run 16 times at once, beside 8 runs under
`sched=rr`, all passing.

`tests/kernel/test_user.c` covers the rest of the lifecycle: zombies that
hold no user memory (reaping 8 of them frees at most a kernel stack and a
task struct each), and creation stopping at exactly `TASK_MAX`, where
`kthread_create()` returns NULL and `spawn` returns `-EAGAIN`, then
working again once tasks are reaped.

Two use-after-frees in the first draft of these tests were caught by the
kmalloc poison: they read `t->pid` after `task_wait()` had freed `t`.
