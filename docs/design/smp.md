# SMP (design)

**Status: built, in five parts, and released as v1.9.0.** This is stretch goal 3 in
[PLAN.md](../PLAN.md#stretch-goals-post-v10-in-priority-order): starting
the other CPUs, real spinlocks, and a scheduler that uses every CPU. The
plan was to move each section into the document it changes (boot,
interrupts, memory, scheduler) once built; it stays here instead, as the
one document of how the CPUs work together.

## What changes

minios runs on the boot CPU and leaves every other one halted. This
starts each enabled CPU the MADT lists, up to `CPU_MAX` (32), gives each
its own state, and lets the scheduler run tasks on all of them.
`cpus=N` on the command line uses at most N, and `cpus=1` is v1.8.0's
kernel on one CPU, a fallback like `noapic`.

The 8259 and PIT path (`noapic`, or a CPU without a local APIC) stays on
one CPU: other CPUs are started and interrupted through local APICs.

## Decisions

| Decision | Instead of | Why |
|----------|-----------|-----|
| One run queue, the MLFQ's three levels, shared by every CPU under the one scheduler lock | per-CPU run queues | The lock stays held across the switch, as now, so no CPU can pick a task another CPU is still switching away from, and the lost-wakeup argument in [scheduler.md](scheduler.md) carries over unchanged. No balancing code: an idle CPU takes the next task. The cost is one contended lock and no cache affinity, which a lock-wait counter will measure; per-CPU queues come after, if the numbers ask for them. |
| Device interrupts stay on the boot CPU | spreading them | The keyboard, COM1 and the tick's sleep list are light. One CPU handling them keeps their drivers' locking as it is. |
| Synchronous TLB shootdown for kernel mappings only | flushing user mappings too, or lazy batching | User mappings never need one (below). Kernel stacks are freed a few hundred times a second at most; an IPI round trip each is cheap at that rate, and simpler than deferring the free. |
| Start CPUs one at a time | one broadcast INIT-SIPI-SIPI | Each CPU then has its own timeout and its own error message, and needs no lock-free way to number itself. It costs about 10 ms of boot per CPU. |
| `CPU_MAX` 32 | every CPU the MADT lists (up to 64) | Per-CPU arrays stay small. CPUs past it are reported and left halted. |

## Per-CPU state

Today one `struct percpu` holds the syscall stack, and `preempt_count`,
`need_resched`, `irq_depth` and the scheduler's `current_task` are plain
globals. All of them become per-CPU, in one array:

```c
struct percpu {            /* arch/percpu.h, as parts 1 to 4a built it */
    u64 kernel_rsp;        /* syscall.asm, through asm-offsets as before */
    u64 user_rsp;
    struct task *current;  /* task_current(): one read through GS */
    struct task *idle;     /* this CPU's idle task */
    u32 id;                /* index in cpus[]; 0 is the boot CPU */
    u32 preempt_count;
    u32 irq_depth;
    u32 ticks;             /* this CPU's timer interrupts */
    bool need_resched;
};

extern struct percpu cpus[CPU_MAX];
```

`current` and the idle task joined it in part 4a. The TLB shootdown slots
(part 3) are an array in `smp.c` instead, since every CPU reads every
one. Each CPU points GS_BASE at its own entry, so the entry code
keeps using `[gs:PERCPU_KERNEL_RSP]` unchanged; `percpu_init()` is the
first thing `kmain` does, since every spinlock reads the CPU's id through
GS. In C, `this_cpu_id()` reads it.

**Preemptible code reads per-CPU fields in one instruction.** A task can
be preempted and moved to another CPU between two instructions, so
`this_cpu()->preempt_count++` could add to the wrong CPU's counter.
`current`, `preempt_count` and `need_resched` get accessors that compile
to a single `%gs`-relative instruction (`incl %gs:off`, `movq %gs:off`).
Reading `current` is then always the reader itself, whichever CPU it is
on. Any other field is read with preemption or interrupts off.

**Each CPU gets its own GDT, TSS and IST stacks.** The TSS holds the
ring-0 stack and the three IST stacks, and the GDT holds the TSS's
descriptor, so neither can be shared: `gdt.c` keeps one of each per CPU,
indexed by its id. The IDT is shared. A started CPU's
IST stacks come from `vmalloc()`, so unlike the boot CPU's, which sit
side by side in `.bss` (PLAN.md §11), they have guard pages.

## Spinlocks

Today a held spinlock can only be wanted by its own holder, so contention
panics as recursion. With more CPUs, contention is normal:

- `spin_lock` spins (with `pause`) until the lock is free, and records
  the owner CPU.
- A CPU that wants a lock it already holds still panics: recursion.
- A lock spun on for 2 s of TSC time panics, naming the lock and the CPU
  that holds it. Locks are held for microseconds, so that is a deadlock,
  and it ends in a message rather than a hang.

A spinlock still disables interrupts and preemption on the CPU that holds
it. Nine places used interrupts-off sections as their only exclusion,
which on one CPU was enough. Seven guard state another CPU will reach and
took locks in part 1: two in `i8042.c` (with its IRQ 1 reads), two in
`pit.c`, and three in `serial.c`, whose lock covers every use of the UART
(below). The other two run on the boot CPU before any other starts and
stay as they are: `input.c`'s COM1 drain at boot, and `time.c`'s
calibration.

## Starting the other CPUs

A CPU starts in real mode at a page below 1 MiB, named by the SIPI's
vector. The PMM never hands out the low 1 MiB, so the kernel takes four
pages of usable RAM there (`pmm_low_area()`: the existing
`find_free_area()` over `[0x1000, 0x9F000)`, clear of the initrd): the
startup code and its data, and a PML4, PDPT and PD. Without four usable
pages, which should not happen, the kernel says so and runs on one CPU.

The startup tables map the low 2 MiB at their identity address, for the
instructions that run right after paging comes on, and copy the kernel's
PML4 entries for the upper half. The kernel half is frozen after boot, so
the copies stay valid.

**The startup code** (`kernel/arch/x86_64/ap_start.asm`, in `.rodata`:
copied to the page, never run in place) does what stage 2 does, in one
step from real mode to long mode: CR4.PAE, CR3, EFER.LME and EFER.NXE
(the kernel's tables use NX), the GDT, then CR0.PE and CR0.PG together.
Everything in it is addressed relative to its start, so it has no
relocations and nothing in it is patched: it works out the GDT's base and
the far jump's target from CS. The boot CPU fills in only the data block
at its end: the startup tables, the stack, the CPU's number and
`ap_entry`'s address. In 64-bit mode it loads the stack from there and
calls `ap_entry` in the upper half, with RBP zero to end backtraces.

**The boot CPU starts them one at a time.** For each CPU in MADT order,
skipping itself, a CPU listed twice, and in xAPIC mode an APIC ID from
255 up (not addressable), it:

1. allocates a kernel stack and three IST stacks, all from `vmalloc()`
   (part 4 makes the stack its idle task's);
2. fills the data block;
3. sends INIT, waits 10 ms, sends a SIPI, waits 200 µs, and sends the
   second SIPI anyway, as the Intel SDM's sequence does (a CPU the first
   one started ignores it);
4. waits up to 200 ms for the CPU to mark itself online. One that does
   not, or that reports what it lacks, is named by APIC ID and left
   halted; the rest still start. It gets INIT again first, back to waiting
   for a SIPI, so that it cannot run on later in the reused startup page,
   and its stacks are freed.

**On the new CPU, `ap_entry`** sets up what the boot CPU set up for
itself:

- GS_BASE first, as on the boot CPU, then its GDT, TSS and IST stacks,
  and `lidt` of the shared IDT;
- the kernel's page tables, then the boot CPU's PAT, CR0 and CR4, copied
  as they are: CR0.WP, NE and MP, and CR4.PGE, SMEP, SMAP, OSFXSR,
  OSXMMEXCPT and MCE. INIT leaves CR0.CD set, so caching comes on here;
- STAR, LSTAR, FMASK and EFER.SCE for system calls (`syscall_init()`);
- its local APIC, in the boot CPU's mode (`lapic_init_ap()`). If the boot
  CPU is in x2APIC mode, the new CPU switches itself;
- its LAPIC timer, at 1000 Hz with the boot CPU's calibrated count. The
  timer's input clock is the same for every core of a package.

A CPU that lacks what the boot CPU uses (global pages, the PAT, machine
checks, SMEP, SMAP, x2APIC) reports it and halts. NX cannot be checked
first: the startup code needs it. Then the CPU marks itself online and
halts between interrupts, taking its tick and IPIs; it runs no task until
part 4.

## Interrupts and IPIs

The I/O APIC keeps routing every device interrupt to the boot CPU. New
vectors:

| Vector | Sent when | Handler |
|--------|-----------|---------|
| call (`0xFC`, part 2) | `smp_call()`: tests run a function on another CPU | runs it, interrupts off, and acknowledges it |
| reschedule (part 4) | a woken task should run on another CPU (below) | sets that CPU's `need_resched`; the switch comes at the interrupt's exit |
| TLB flush (`0xFB`, part 3) | another CPU unmapped kernel pages | flushes every range waiting for it and says so |
| NMI (part 2) | a CPU panics | halts with interrupts off, so the panic's output is the only output |

A panic sends an NMI to each other online CPU, waits up to 100 ms for
them to stop, then prints as now, with one line more: which CPU panicked
and how many others stopped. It sends them one by one, not with the "all
excluding self" shorthand, which would also reach CPUs that never
started: those `cpus=N` left out or that failed, which may sit in
firmware code the kernel has since reused. If two CPUs panic at once, the
first to claim the panic prints and the other halts. NMIs reach a CPU
with interrupts off, so a CPU stuck spinning still stops.

**A panicking CPU knows itself by its APIC ID**, not through GS: it may
be a CPU still starting, and an NMI can arrive where GS is still, or
already, the user's (the syscall paths' edges), so the NMI handler reads
no per-CPU data either.

**An `mfence` comes before every IPI in x2APIC mode.** The ICR write is a
`wrmsr`, which does not wait for earlier stores. Without the fence, the
target could take the interrupt before it can see the data it was sent
for. **In xAPIC mode an IPI is sent with interrupts off:** the ICR takes
two writes, and an interrupt handler's IPI between them would take ours.

## Time

Every CPU's LAPIC timer ticks at 1000 Hz and counts in that CPU's
`struct percpu`; from part 4 it also charges that CPU's running task, as
the tick does now. Only the boot CPU's tick advances
`time_ticks()`, wakes sleepers and runs the boost. Each CPU counting its
own ticks into the shared count would run the clock N times too fast.

## TLB shootdown

**User mappings need none.** Processes are single-threaded, kernel
threads run on the kernel's own tables, every switch loads the incoming
task's CR3 (which flushes every non-global entry), and the kernel does not
use PCID. An address space is therefore cached only by the CPU running its
task. A CPU that ran it has flushed it by switching away, and a process
is torn down only after its CPU has switched to the kernel's tables.

**Kernel mappings are global**, so their entries survive a CR3 load on
every CPU that used them. Only `vmalloc.c` takes one away: `vfree()`
(kernel stacks, mostly), and `vmalloc()` or `iomap()` taking back a failed
range. Adding a mapping needs no flush, since x86 does not cache missing
entries.

When a kernel mapping goes (`tlb_shootdown()`):

1. the CPU changes the page tables and flushes its own entries, which
   `vmm_unmap_page()` does;
2. it writes the range into its own slot, marks every other online CPU as
   waiting there (one bit each), sends each a TLB flush IPI, and waits
   until each has flushed the range and cleared its bit;
3. only then do the frames go back to the PMM, and the range to
   `vmalloc`'s ring. `vfree()` does this 16 pages at a time, so a kernel
   stack takes one shootdown.

A slot per CPU that shoots down, rather than a mailbox per CPU that
flushes, lets any number of CPUs shoot down at once without a lock.

Two rules keep this from deadlocking:

- **No shootdown with a spinlock held.** Spinlocks spin with interrupts
  off, so a CPU waiting for a lock the initiator holds would never take
  the IPI. `vfree()` takes its locks only around each step and shoots
  down between them, and its callers hold none: `finish_switch()` frees a
  dead task's stack after it drops `sched_lock`, and `task_wait()` after
  it drops it too.
- **A CPU waiting for acknowledgments serves the shootdowns sent to it.**
  Two CPUs can shoot down at once, each with interrupts off (a detached
  task's stack is freed in `finish_switch()`, interrupts off). Each then
  flushes for the other from its wait loop.

`smp_call()` had to follow the first rule too. It let one caller at a
time in with a spinlock and waited holding it, so a call that shot down
could wait for the caller's CPU while that CPU waited for the call. It now
claims its turn with an atomic flag and waits with interrupts on, so the
caller's CPU keeps flushing.

The wait is bounded too. A CPU that never acknowledges is named in a
panic: `tlb: CPU n has not flushed ... within 1000 ms`.

## The scheduler on every CPU

Every CPU runs `schedule()` against the same three queues under the same
`sched_lock`, now a real spinlock. Each has its own `current`, its own
idle task, and its own `preempt_count` and `need_resched`. The lock is
still taken in `schedule()` and released by the task that resumes, on the
same CPU. While it is held, no other CPU can switch.

**A woken task may already be running elsewhere.** Today `wake_locked()`
spots a task that is still running between `sched_prepare_wait()` and
`schedule()` by comparing it with `current_task`. With more CPUs, that
task can be running on another one. Each task gets `running_on`, its CPU
or none, set at switch-in and cleared at switch-out under the lock. The
check becomes `running_on != NONE`.

**Where a woken task runs.** `wake_locked()` queues the task, as now,
then picks a CPU:

- an idle one, if any: it gets a reschedule IPI and takes the task;
- otherwise the CPU running the lowest-ranked task, if the woken task
  ranks above it. If that is this CPU it sets `need_resched`, otherwise it
  sends a reschedule IPI;
- otherwise nobody: the task waits its turn.

That is MLFQ's rule 4 for N CPUs. A wakeup that ranks above the
lowest-ranked running task preempts that task.

**Rule 1 becomes: each CPU takes the highest-ranked task when it
schedules.** At the bottom, CPU-bound tasks share one round robin among
all the CPUs: a CPU whose slice runs out puts its task at the back and
takes the head. The boost still runs once a second, from the boot CPU's
tick. It skips tasks that are running on any CPU, where today it skips the
one current task.

**Pinning.** `task_pin(t, cpu)` lets only that CPU run `t`, and
`dequeue()` skips tasks pinned elsewhere. Tests use it to keep a
one-CPU property testable on many CPUs, such as the MLFQ tests and the
fairness test.

## Code that assumed one CPU

Besides the per-CPU state and the interrupts-off sections above:

- **The console needs nothing.** The screen is fed outside
  `console_lock`, but one feeder at a time already: `screen_busy`, taken
  under the lock, sends any other caller away, and the feeder loops until
  nothing is left.
- **The serial port.** Transmit polling (the console, on any CPU) and IRQ
  4's receive both read the line status, and reading it clears its error
  bits; on one CPU they could never overlap. One lock now covers every use
  of the UART. Output during a panic goes without it, since the panicking
  context may hold it.
- **ktest.** Tests run threads on other CPUs, which call `KEXPECT`.
  `current_failures` and `first_failure` get a spinlock.
- **Interrupt statistics.** Every CPU's tick and IPIs pass through
  `irq_count()`'s counters, so they count atomically, and so do NMIs.
  The boot CPU alone reports NMIs: one reporter for one count, and no
  report lands while a test on the boot CPU holds interrupts off.
- **The test hooks** `trap_expect()` and `panic_expect()` were global: one
  armed on one CPU would catch another CPU's trap. Since part 4a each
  belongs to the task that armed it, and another task's trap or panic,
  on any CPU, goes by.
- **Tests that call `preempt_disable()`** (in `test_sched.c`,
  `test_pipe.c`, `test_user.c` and `test_vmm.c`). On one CPU it stops
  every other thread; with more, it stops none. Where a test relies on
  that, it pins its threads, takes a lock, or tests something else.

## Parts

Each part is one PR that leaves the suite green.

1. **Per-CPU state and real spinlocks, on one CPU (built).** The `percpu` array
   and accessors, per-CPU GDT, TSS and IST stacks, and spinlocks that spin
   with owner and timeout. The interrupts-off sections become locks, and
   the console and ktest are made safe. Nothing else changes in
   behaviour. Tests: recursion and the timeout still panic, and the suite
   passes as it is.
2. **Starting the other CPUs (built).** The startup code and sequence,
   `ap_entry` with the per-CPU setup, LAPIC timers, the IPIs, and the
   panic stop, plus `cpus=N`. Started CPUs only take their tick and IPIs.
   Tests (`tests/kernel/test_smp.c`, run under `-smp 2` and `-smp 4`):
   - every CPU the MADT lists comes online, and `cpus=2` under `-smp 4`
     starts two;
   - code run on each CPU by IPI finds the boot CPU's control registers,
     MSRs and APIC set-up, and each CPU's tick runs at the boot CPU's rate;
   - IPIs reach every CPU and come back;
   - a lock taken from every CPU at once loses no update;
   - a panic on CPU 1 while CPU 0 prints stops CPU 0 and prints once
     (`selftest=smp-panic` under `-smp 2`).
3. **TLB shootdown (built).** The slots, the protocol and its two rules,
   in `vfree()` and the other unmaps. Tests:
   - a mapping freed on one CPU faults on every CPU afterwards, read by a
     probe with an exception-table fixup;
   - every CPU shooting down at once, interrupts off, all finish.
4. **The scheduler on every CPU**, in two halves.
   - **4a (built): no change in behaviour.** Each CPU's `current` and
     idle task in its `struct percpu`; each task's `running_on`, set and
     cleared under `sched_lock` at each switch, which `wake_locked()` and
     the boost test where they compared a task with the one current task;
     and the test hooks owned by the task that armed them. The other CPUs
     start on their idle task's stack but still run no task. Tests: each
     CPU runs its own task, which knows where it runs; a trap expectation
     catches only its own task's trap.
   - **4b (built): the other CPUs run tasks.** Each CPU's idle loop is the
     scheduler's, and its tick charges its own task. A task that becomes
     runnable goes to an idle CPU it may run on, or, for a wakeup or a
     boost, preempts the lowest-ranked running task if it outranks it;
     another CPU learns of it by a reschedule IPI (`0xFA`), and a CPU
     already sent one is passed over until it acts. `schedule()` panics if
     it would switch to a task running on another CPU. `task_pin()` lets
     one CPU run a task, and a new task starts pinned as its creator is:
     the kernel tests pin themselves to CPU 0, so the suite keeps the
     one-CPU properties its tests were written for (`preempt_disable()`
     stopping every other thread, say), and the SMP tests unpin the
     threads they make. The design meant to audit those tests one by one;
     inheriting the pin keeps them all as they are. Only the boot CPU
     draws the screen, as only it takes device interrupts: a print there
     has drawn by the time it returns, which the console tests rely on.
     The whole suite passes under `-smp 1`, `2` and `4`, and the init demo
     under `-smp 2` and `4`. Tests:
   - four spinners on four CPUs each get nearly a whole CPU;
   - no task ever runs on two CPUs at once;
   - a sleeper woken across CPUs runs within a tick;
   - producer/consumer between CPUs loses no wakeup;
   - thread churn across CPUs gives back every frame.
5. **Measurements, and v1.9.0 (built).** `make bench` boots with four
   CPUs and measures an IPI round trip (`smp_call()` to CPU 1 and back),
   a wakeup across CPUs, and how often `schedule()` waits for
   `sched_lock` with two yielding threads per CPU; spinlocks count the
   waits and the cycles waited, on the contended path only. Under QEMU
   11.1's TCG on an Apple Silicon Mac: 8 us, 17 us median, and 101,091
   waits in 114,018 switches at 7 us each. TCG there may run the vCPUs
   one at a time, so a CPU can wait while the holder's vCPU is not even
   running: KVM's numbers decide whether per-CPU queues are worth it.
   CI's `kvm` job runs every `-smp` run of `make test` on four real CPUs.

## Testing

`make test` runs the in-kernel suite again under QEMU `-smp 2` and
`-smp 4` (BIOS), `-smp 2` (UEFI) and `-smp 4` with `cpus=2`, and `make
test-x2apic` runs it under `-smp 2` too, where each started CPU switches
itself to x2APIC mode. On one CPU the seven tests that need another skip.
CI's `kvm` job runs all of it with real parallelism (GitHub's runners have
four CPUs). The init demo joins the `-smp` runs in part 4, once tasks run
on every CPU. Under TCG, QEMU runs the
vCPUs of an x86 guest in parallel threads on an x86 host. On an arm64
host, such as this Mac, it may run them one at a time, because the
guest's memory ordering is stronger than the host's. So races get their
real test in CI and under KVM. As with MLFQ, timing assertions count
ticks.

## Not in this change

- Per-CPU run queues and load balancing (above).
- Device interrupts on other CPUs, MSI, and PCI.
- Threads that share an address space. These would need user-mapping
  shootdowns.
- CPU hotplug, NUMA, and PCID.

## Risks

- **Real PCs.** Firmware should leave the other CPUs waiting for SIPI,
  after a BIOS boot and after ExitBootServices. Some need the full
  delays, which the sequence keeps. A CPU that fails is named and left
  out; it does not stop the boot.
- **Deadlocks.** Synchronous IPIs and spinning locks bring them. The two
  shootdown rules prevent the known ones, and every wait is bounded, so
  one would end in a panic that names a lock or a CPU.
- **Tests that assumed one CPU.** The `-smp` runs will find more than
  this audit lists. The fix belongs in the test unless the test shows a
  kernel bug.
- **One lock for the whole scheduler.** Every context switch on every
  CPU takes it. Part 5 measures what it costs.
