// SPDX-License-Identifier: MIT
/*
 * Scheduler. See <sched/sched.h> and docs/design/scheduler.md.
 *
 * Policy: a multi-level feedback queue. The highest level with a runnable
 * task runs, round robin within it. A task that has used one slice of CPU
 * at its level, in one piece or in many, moves down one; slices count
 * ticks, and the TSC charges runs shorter than a tick, which ticks never
 * see. A task that wakes above the running task preempts it, and the task
 * it cuts short keeps its place. Once a second, tasks that wait or starve
 * go back to the top.
 *
 * Locking: one IRQ-safe lock, sched_lock, protects every task's state, the
 * run queues, the sleep list, wait queues and the task tree. schedule()
 * takes it, and the task that resumes after the switch releases it, so
 * the lock is held across switch_context. Interrupts stay off throughout.
 *
 * Two kinds of switch:
 *   - voluntary (schedule): the task chose to stop. A BLOCKED task stays
 *     off the run queue until something wakes it.
 *   - involuntary (sched_preempt, on interrupt exit): the task is put back
 *     on the run queue *whatever its state*. That is what makes wait loops
 *     safe: a task preempted between marking itself BLOCKED and re-checking
 *     its condition must not sleep, or a wakeup that already happened
 *     would be lost.
 */
#define pr_fmt(fmt) "sched: " fmt

#include <arch/cpu.h>
#include <arch/irqflags.h>
#include <arch/percpu.h>
#include <arch/segments.h>
#include <arch/smp.h>
#include <core/boot.h>
#include <core/irq.h>
#include <core/klog.h>
#include <core/panic.h>
#include <core/preempt.h>
#include <core/printk.h>
#include <core/spinlock.h>
#include <core/time.h>
#include <fs/file.h>
#include <lib/cmdline.h>
#include <lib/errno.h>
#include <lib/string.h>
#include <mm/kmalloc.h>
#include <mm/vmalloc.h>
#include <sched/sched.h>

#include "sched_internal.h"

struct task *switch_context(struct task *prev, struct task *next);
void task_trampoline(void);
void sched_task_start(struct task *last);

#define BOTTOM (SCHED_LEVELS - 1)

static struct spinlock sched_lock = SPINLOCK_INIT("sched");
/* One FIFO per level, 0 the top. */
static struct list_head run_queue[SCHED_LEVELS] = {
    LIST_HEAD_INIT(run_queue[0]),
    LIST_HEAD_INIT(run_queue[1]),
    LIST_HEAD_INIT(run_queue[2]),
};
static_assert(SCHED_LEVELS == 3, "one initializer per level");
static const u32 slice_ticks[SCHED_LEVELS] = SCHED_SLICE_TICKS;
static unsigned top_level;  /* BOTTOM under sched=rr: no task ranks above another */
static u64 cycles_per_tick; /* TSC */
static u64 last_boost_tick;
static bool boost_requested; /* sched_test_boost_at_next_tick() */
static struct list_head sleep_list = LIST_HEAD_INIT(sleep_list);
static struct list_head all_tasks = LIST_HEAD_INIT(all_tasks);

static struct task boot_task;
static int next_pid = 2; /* 0: idle, 1: the boot task (kmain) */
static bool running;
static u64 context_switches;
static u32 ntasks;
static u32 nallocated = 1;   /* the boot task; atomic, as task_free runs unlocked */
static bool kicked[CPU_MAX]; /* sent a reschedule it has not acted on yet */

/* Then every kernel stack reuses a freed range: no fresh VA, no new page tables. */
static_assert(TASK_MAX + VMALLOC_QUARANTINE <= VMALLOC_REUSE_SLOTS, "vmalloc reuse ring too small");

struct task *task_current(void)
{
    struct task *t;

    percpu_read_ptr(current, t);
    return t;
}

static struct task *this_idle(void)
{
    struct task *t;

    percpu_read_ptr(idle, t);
    return t;
}

bool sched_is_running(void)
{
    return running;
}

static void lock_sched(irqflags_t *flags)
{
    *flags = arch_irq_save();
    spin_lock_raw(&sched_lock);
}

static void unlock_sched(irqflags_t flags)
{
    spin_unlock_raw(&sched_lock);
    arch_irq_restore(flags);
}

/* --- run queues and wakeups (sched_lock held) ----------------------------- */

static void enqueue(struct task *t)
{
    if (t->on_rq || t->idle)
        return;
    list_push_back(&run_queue[t->level], &t->run_link);
    t->on_rq = true;
}

static bool may_run(const struct task *t, u32 cpu)
{
    return t->pinned == TASK_ANY_CPU || t->pinned == cpu;
}

/* The first task this CPU may run, of the highest level that has one; taken off if `take`. */
static struct task *first_here(bool take)
{
    u32 me = this_cpu_id();

    for (unsigned level = 0; level < SCHED_LEVELS; level++)
        list_for_each(it, &run_queue[level])
        {
            struct task *t = list_entry(it, struct task, run_link);

            if (!may_run(t, me))
                continue;
            if (take) {
                list_remove(&t->run_link);
                t->on_rq = false;
            }
            return t;
        }
    return NULL;
}

static struct task *dequeue(void)
{
    return first_here(true);
}

static void make_runnable(struct task *t)
{
    t->state = TASK_RUNNABLE;
    enqueue(t);
}

/* Has `cpu` reschedule: this one at once, another through an IPI. */
static void kick(u32 cpu)
{
    kicked[cpu] = true;
    if (cpu == this_cpu_id())
        set_need_resched(true);
    else
        smp_send_reschedule(cpu);
}

/*
 * Picks a CPU for a task that just became runnable: an idle one it may
 * run on, not already sent a reschedule; else, if it `preempts` (a wakeup,
 * a boost), the one running the lowest-ranked task, if that ranks below
 * it. Otherwise the task waits its turn. MLFQ's rule 4, for N CPUs.
 */
static void place_locked(struct task *t, bool preempts)
{
    u32 victim = TASK_ANY_CPU;
    u8 lowest = t->level;

    for (u32 cpu = 0; cpu < smp_cpus(); cpu++) {
        const struct task *cur = cpus[cpu].current;

        if (!may_run(t, cpu) || kicked[cpu])
            continue;
        if (cur->idle) {
            kick(cpu);
            return;
        }
        if (preempts && cur->level > lowest) {
            lowest = cur->level;
            victim = cpu;
        }
    }
    if (victim != TASK_ANY_CPU)
        kick(victim);
}

static void wake_locked(struct task *t)
{
    if (t->waiting_on) {
        list_remove(&t->wait_link);
        t->waiting_on = NULL;
    }
    if (t->sleeping) {
        list_remove(&t->wait_link);
        t->sleeping = false;
    }
    if (t->state != TASK_BLOCKED)
        return;
    /*
     * A task can be woken while it is still on a CPU: one between
     * sched_prepare_wait() and its condition check, interrupted by the
     * handler that wakes it. It only becomes RUNNING again; queueing it would leave a
     * stale run-queue entry once it carries on (and, if it then exits, a
     * zombie that gets scheduled, or a freed task still queued). Should it
     * still call schedule(), a RUNNING prev is simply a yield.
     */
    if (t->running_on != TASK_NOT_RUNNING) {
        t->state = TASK_RUNNING;
        return;
    }
    t->woken_tsc = rdtsc();
    make_runnable(t);
    /*
     * Ranked above the running task, it preempts it: at this interrupt's
     * exit, or at the next preemption point if a task woke it. A task at
     * the same level waits its turn.
     */
    place_locked(t, true);
}

static void wake_queue_locked(struct wait_queue *wq, bool all)
{
    while (!list_empty(&wq->waiters)) {
        wake_locked(list_first_entry(&wq->waiters, struct task, wait_link));
        if (!all)
            break;
    }
}

/* --- task memory ----------------------------------------------------------- */

static void task_free(struct task *t)
{
    sched_arch_task_free(t); /* address space, FPU state */
    vfree(t->kstack);
    kfree(t);
    __atomic_fetch_sub(&nallocated, 1, __ATOMIC_RELAXED);
}

/*
 * Builds the frame switch_context pops for a task that has never run:
 *
 *   top - 8    0               fake return address: backtraces stop here
 *   top - 16   0               padding: RSP is 16-aligned after the ret
 *   top - 24   task_trampoline
 *   top - 32   rbp = 0         frame-pointer chain terminator
 *   top - 40   rbx = 0
 *   top - 48   r12 = fn
 *   top - 56   r13 = arg
 *   top - 64   r14 = 0
 *   top - 72   r15 = 0         <- saved_rsp
 */
static void task_setup_stack(struct task *t, int (*fn)(void *), void *arg)
{
    uptr *sp = (uptr *)t->kstack_top;

    *--sp = 0;
    *--sp = 0;
    *--sp = (uptr)task_trampoline;
    *--sp = 0;
    *--sp = 0;
    *--sp = (uptr)fn;
    *--sp = (uptr)arg;
    *--sp = 0;
    *--sp = 0;
    t->saved_rsp = (uptr)sp;
}

static void task_init_common(struct task *t, const char *name)
{
    strlcpy(t->name, name, sizeof(t->name));
    list_init(&t->children);
    list_init(&t->sibling);
    list_init(&t->run_link);
    list_init(&t->wait_link);
    list_init(&t->all_link);
    wait_queue_init(&t->child_exit);
    t->running_on = TASK_NOT_RUNNING;
    t->pinned = TASK_ANY_CPU;
}

struct task *sched_task_alloc(int (*fn)(void *), void *arg, const char *name, int *err)
{
    if (__atomic_fetch_add(&nallocated, 1, __ATOMIC_RELAXED) >= TASK_MAX) {
        __atomic_fetch_sub(&nallocated, 1, __ATOMIC_RELAXED);
        *err = -EAGAIN;
        return NULL;
    }

    struct task *t = kzalloc(sizeof(*t));

    if (t)
        t->kstack = vmalloc(KSTACK_SIZE);
    if (!t || !t->kstack) {
        kfree(t);
        __atomic_fetch_sub(&nallocated, 1, __ATOMIC_RELAXED);
        *err = -ENOMEM;
        return NULL;
    }
    t->kstack_top = (uptr)t->kstack + KSTACK_SIZE;
    task_init_common(t, name);
    task_setup_stack(t, fn, arg);
    return t;
}

void sched_task_discard(struct task *t)
{
    task_free(t);
}

/* Adds a fully built task to the task tree and makes it runnable. */
void sched_admit(struct task *t, unsigned flags)
{
    irqflags_t irq;

    lock_sched(&irq);
    t->pid = next_pid++;
    t->detached = flags & KTHREAD_DETACHED;
    if (!t->detached) {
        t->parent = task_current();
        list_push_back(&t->parent->children, &t->sibling);
    }
    list_push_back(&all_tasks, &t->all_link);
    ntasks++;
    t->level = top_level; /* new tasks start at the top */
    t->time_slice = slice_ticks[t->level];
    t->pinned = task_current()->pinned;
    make_runnable(t);
    place_locked(t, false); /* an idle CPU takes it; it preempts no one */
    unlock_sched(irq);
}

void task_pin(struct task *t, u32 cpu)
{
    irqflags_t flags;

    BUG_ON(cpu != TASK_ANY_CPU && cpu >= smp_cpus());
    lock_sched(&flags);
    t->pinned = cpu;
    if (t->on_rq)
        place_locked(t, false);

    bool move = t == task_current() && !may_run(t, t->running_on);

    unlock_sched(flags);
    if (move)
        schedule(); /* queued, it goes to a CPU it may run on */
}

struct task *kthread_create(int (*fn)(void *), void *arg, const char *name, unsigned flags)
{
    int err;
    struct task *t = sched_task_alloc(fn, arg, name, &err);

    if (t)
        sched_admit(t, flags);
    return t;
}

/* --- switching -------------------------------------------------------------- */

/*
 * Runs on the *next* task's stack right after a switch, with sched_lock
 * still held by the switch. `last` is the task switched away from; if it
 * was a detached zombie, nothing references it any more and its stack is
 * no longer in use, so this is the moment it can be freed.
 */
static void finish_switch(struct task *last)
{
    bool reap = last->state == TASK_ZOMBIE && last->detached;

    if (reap) {
        list_remove(&last->all_link);
        ntasks--;
    }
    spin_unlock_raw(&sched_lock);
    if (reap)
        task_free(last);
}

/* First C code of every new task (called from task_trampoline). */
void sched_task_start(struct task *last)
{
    finish_switch(last);
    cpu_irq_enable();
}

/*
 * A task that has used one slice of CPU at its level moves down one. The
 * tick counts the slice down, so CPU-bound tasks move in step. The TSC
 * adds up runs that end between ticks, which no tick sees: without it, a
 * task that slept across every tick would stay on top for ever and
 * preempt everything below it. At the bottom a used slice is refilled:
 * round robin. A slice is refilled only once it is used, never at
 * switch-in, so blocking just before the end buys no fresh one. Returns
 * whether the slice was used.
 */
static bool charge(struct task *t, u64 now)
{
    t->level_cycles += now - t->ran_since;
    bool used = t->time_slice == 0 ||
                (t->level < BOTTOM && t->level_cycles >= slice_ticks[t->level] * cycles_per_tick);

    if (!used)
        return false;
    if (t->level < BOTTOM)
        t->level++;
    t->time_slice = slice_ticks[t->level];
    t->level_cycles = 0;
    return true;
}

static void __schedule(bool preempted)
{
    struct task *prev = task_current();
    irqflags_t flags;

    if (preempt_count() != 0)
        panic("schedule() while atomic (preempt_count %u, task %s)", preempt_count(), prev->name);
    if (in_irq())
        panic("schedule() called from an IRQ handler");

    lock_sched(&flags);
    set_need_resched(false);
    kicked[this_cpu_id()] = false;

    u64 now = rdtsc();
    bool used = !prev->idle && charge(prev, now); /* before queueing: it may move down */

    if (prev->state == TASK_RUNNING || (preempted && prev->state == TASK_BLOCKED)) {
        make_runnable(prev);
        /*
         * Cut short by a task ranked above it, it keeps its place and the
         * rest of its slice. At the back, it would wait a whole round for
         * that rest, then another for its next slice: every cut would cost
         * it a slice.
         */
        if (preempted && !used && !prev->idle) {
            list_remove(&prev->run_link);
            list_push_front(&run_queue[prev->level], &prev->run_link);
        }
    } else if (prev->state == TASK_RUNNABLE) {
        enqueue(prev); /* woken between preparing to wait and getting here */
    }
    if (prev->on_rq)
        place_locked(prev, false); /* an idle CPU may take it at once */

    struct task *next = dequeue();

    if (!next)
        next = this_idle();
    /* Every task runs on one CPU at a time: a queued one runs on none. */
    BUG_ON(next != prev && next->running_on != TASK_NOT_RUNNING);
    next->state = TASK_RUNNING;
    next->ran_since = now;
    next->ran_lately = true;

    if (next == prev) {
        unlock_sched(flags);
        return;
    }
    context_switches++;
    next->switches_in++;

    sched_arch_switch(prev, next);       /* address space, kernel stack, FPU */
    prev->running_on = TASK_NOT_RUNNING; /* no other CPU takes it before the lock drops */
    next->running_on = this_cpu_id();
    percpu_write_ptr(current, next);
    struct task *last = switch_context(prev, next);

    /* We are `prev` again, resumed by someone else's switch. */
    finish_switch(last);
    arch_irq_restore(flags);
}

void schedule(void)
{
    __schedule(false);
}

void sched_preempt(void)
{
    __schedule(true);
}

/* Strong definition of the IRQ layer's weak hook: the preemption point. */
void irq_exit_hook(void)
{
    if (need_resched() && preempt_count() == 0 && running)
        sched_preempt();
}

void sched_yield(void)
{
    schedule(); /* RUNNING -> back of its level: only that level or above runs first */
}

/*
 * Back to the top with a whole slice: tasks that wait, which may have
 * stopped being CPU-bound, and tasks that starve, queued without running
 * since the last boost. Tasks that run stay where they are: lifting them
 * too would restart their round at the bottom, and those that had their
 * turn in it would stay a slice ahead of those that had not.
 */
static void boost_locked(u64 now)
{
    list_for_each(it, &all_tasks)
    {
        struct task *t = list_entry(it, struct task, all_link);
        bool waiting = t->state == TASK_BLOCKED;
        bool starved = t->state == TASK_RUNNABLE && !t->ran_lately;

        bool runs = t->running_on != TASK_NOT_RUNNING;

        t->ran_lately = runs; /* it runs on into the next period */
        if (runs || t->idle || t->level == 0 || !(waiting || starved))
            continue;
        t->level = 0;
        t->time_slice = slice_ticks[0];
        t->level_cycles = 0;
        if (t->on_rq) {
            list_remove(&t->run_link);
            list_push_back(&run_queue[0], &t->run_link);
            place_locked(t, true);
        }
    }
    last_boost_tick = now;
    boost_requested = false;
}

/*
 * Timer tick, in IRQ context (interrupts off), on every CPU: each charges
 * its own task. Only the boot CPU's wakes sleepers and boosts, as only it
 * advances time_ticks().
 */
static void sched_tick(void)
{
    u64 now = time_ticks();
    struct task *cur = task_current();
    bool boot = this_cpu_id() == 0;

    spin_lock_raw(&sched_lock);
    cur->runtime_ticks++;

    while (boot && !list_empty(&sleep_list)) {
        struct task *t = list_first_entry(&sleep_list, struct task, wait_link);

        if (t->wake_tick > now)
            break;
        wake_locked(t);
    }

    if (cur->idle) {
        if (first_here(false))
            set_need_resched(true); /* a wakeup's IPI went elsewhere, or was missed */
    } else if (cur->time_slice > 0) {
        cur->time_slice--;
        if (cur->time_slice == 0)
            set_need_resched(true);
    }
    if (boot && top_level == 0 && (boost_requested || now - last_boost_tick >= SCHED_BOOST_TICKS))
        boost_locked(now);
    spin_unlock_raw(&sched_lock);
}

/* --- sleeping and waiting --------------------------------------------------- */

void sleep_ticks(u64 n)
{
    u64 deadline = time_ticks() + n;
    struct task *t = task_current();

    if (n == 0) {
        sched_yield();
        return;
    }
    while (time_ticks() < deadline) {
        irqflags_t flags;

        lock_sched(&flags);
        if (!t->sleeping) {
            /* Keep the sleep list sorted by deadline: the tick scans its head only. */
            struct list_head *pos = &sleep_list;

            list_for_each(it, &sleep_list)
            {
                if (list_entry(it, struct task, wait_link)->wake_tick > deadline)
                    break;
                pos = it;
            }
            t->wake_tick = deadline;
            t->sleeping = true;
            list_insert_between(&t->wait_link, pos, pos->next);
        }
        t->state = TASK_BLOCKED;
        unlock_sched(flags);
        might_sleep();
        schedule();
    }

    irqflags_t flags;

    lock_sched(&flags);
    if (t->sleeping) {
        list_remove(&t->wait_link);
        t->sleeping = false;
    }
    t->state = TASK_RUNNING;
    unlock_sched(flags);
}

void sleep_ms(u64 ms)
{
    /*
     * The current tick is already partly over: n ticks from now can be
     * just over n - 1 tick periods. One more makes the duration a minimum.
     */
    sleep_ticks(time_ms_to_ticks(ms) + 1);
}

void wait_queue_init(struct wait_queue *wq)
{
    list_init(&wq->waiters);
}

void sched_prepare_wait(struct wait_queue *wq)
{
    struct task *t = task_current();
    irqflags_t flags;

    lock_sched(&flags);
    if (t->waiting_on != wq) {
        BUG_ON(t->waiting_on != NULL || t->sleeping);
        list_push_back(&wq->waiters, &t->wait_link);
        t->waiting_on = wq;
    }
    /* BLOCKED before the caller re-checks its condition: see the file comment. */
    t->state = TASK_BLOCKED;
    unlock_sched(flags);
}

void sched_finish_wait(struct wait_queue *wq)
{
    struct task *t = task_current();
    irqflags_t flags;

    lock_sched(&flags);
    if (t->waiting_on == wq) {
        list_remove(&t->wait_link);
        t->waiting_on = NULL;
    }
    t->state = TASK_RUNNING;
    unlock_sched(flags);
}

void wake_up_one(struct wait_queue *wq)
{
    irqflags_t flags;

    lock_sched(&flags);
    wake_queue_locked(wq, false);
    unlock_sched(flags);
}

void wake_up_all(struct wait_queue *wq)
{
    irqflags_t flags;

    lock_sched(&flags);
    wake_queue_locked(wq, true);
    unlock_sched(flags);
}

/* --- exit and wait ---------------------------------------------------------- */

__noreturn void task_exit(int code)
{
    struct task *t = task_current();
    irqflags_t flags;

    if (t == &boot_task || t->idle)
        panic("task %s (pid %d) must never exit", t->name, t->pid);

    /*
     * Its files close now, and its memory goes back, not when (or if) the
     * parent reaps it.
     */
    fd_close_all(t);
    sched_arch_task_exit(t);
    lock_sched(&flags);
    BUG_ON(t->on_rq); /* running tasks are never queued: see wake_locked() */
    t->exit_code = code;

    /* Orphans are adopted by the boot task, which reaps whatever it is given. */
    while (!list_empty(&t->children)) {
        struct task *c = list_first_entry(&t->children, struct task, sibling);

        list_remove(&c->sibling);
        c->parent = &boot_task;
        list_push_back(&boot_task.children, &c->sibling);
        if (c->state == TASK_ZOMBIE)
            wake_queue_locked(&boot_task.child_exit, true);
    }
    t->state = TASK_ZOMBIE;
    if (t->parent)
        wake_queue_locked(&t->parent->child_exit, true);
    spin_unlock_raw(&sched_lock);
    (void)flags; /* interrupts stay off: this task never runs again */

    schedule();
    panic("zombie task %d was scheduled", t->pid);
}

int task_wait(int pid, int *status)
{
    struct task *self = task_current();

    for (;;) {
        irqflags_t flags;
        bool have_child = false;
        struct task *zombie = NULL;

        lock_sched(&flags);
        list_for_each(it, &self->children)
        {
            struct task *c = list_entry(it, struct task, sibling);

            if (pid != -1 && c->pid != pid)
                continue;
            have_child = true;
            if (c->state == TASK_ZOMBIE) {
                zombie = c;
                break;
            }
        }
        if (!have_child) {
            unlock_sched(flags);
            return -ECHILD;
        }
        if (zombie) {
            list_remove(&zombie->sibling);
            list_remove(&zombie->all_link);
            ntasks--;
            unlock_sched(flags);

            int zpid = zombie->pid;

            if (status)
                *status = zombie->exit_code;
            task_free(zombie);
            return zpid;
        }
        /* Block until a child exits. A preemption here just loops again. */
        if (self->waiting_on != &self->child_exit) {
            list_push_back(&self->child_exit.waiters, &self->wait_link);
            self->waiting_on = &self->child_exit;
        }
        self->state = TASK_BLOCKED;
        unlock_sched(flags);
        schedule();

        lock_sched(&flags);
        if (self->waiting_on) {
            list_remove(&self->wait_link);
            self->waiting_on = NULL;
        }
        self->state = TASK_RUNNING;
        unlock_sched(flags);
    }
}

/* --- init ------------------------------------------------------------------- */

__noreturn void sched_idle_run(void)
{
    /* sti; hlt is atomic with respect to interrupts: no wakeup is missed. */
    for (;;) {
        cpu_irq_enable();
        console_drain(); /* output logged with interrupts off reaches the screen */
        __asm__ volatile("sti; hlt" ::: "memory");
    }
}

static int idle_main(void *arg)
{
    (void)arg;
    sched_idle_run();
}

void sched_init(void)
{
    char policy[8];

    if (cmdline_get(boot_info_get()->cmdline, "sched", policy, sizeof(policy))) {
        if (strcmp(policy, "rr") == 0)
            top_level = BOTTOM; /* round robin: every task on the bottom level */
        else
            pr_warn("unknown sched=%s ignored\n", policy);
    }
    cycles_per_tick = tsc_khz() * 1000 / TIMER_HZ; /* time_init() has calibrated the TSC */

    task_init_common(&boot_task, "kmain");
    boot_task.pid = 1;
    boot_task.state = TASK_RUNNING;
    boot_task.level = top_level;
    boot_task.time_slice = slice_ticks[top_level];
    boot_task.ran_since = rdtsc();
    list_push_back(&all_tasks, &boot_task.all_link);
    boot_task.running_on = 0;
    percpu_write_ptr(current, &boot_task);

    int err;
    struct task *idle_task = sched_task_alloc(idle_main, NULL, "idle", &err);

    if (!idle_task)
        panic("sched: cannot allocate the idle task");
    idle_task->pid = 0;
    idle_task->idle = true;
    idle_task->state = TASK_RUNNABLE; /* never on the run queue: picked when it is empty */
    list_push_back(&all_tasks, &idle_task->all_link); /* counted in ntasks; listed too */
    percpu_write_ptr(idle, idle_task);

    ntasks = 2;
    last_boost_tick = time_ticks();
    time_set_tick_hook(sched_tick);
    running = true;
    if (top_level == BOTTOM)
        pr_info("round robin (sched=rr), %u ms slices, %lu KiB kernel stacks\n",
                slice_ticks[BOTTOM], KSTACK_SIZE / 1024);
    else
        pr_info("MLFQ, %d levels (%u/%u/%u ms slices), boost every %d ms, %lu KiB kernel stacks\n",
                SCHED_LEVELS, slice_ticks[0], slice_ticks[1], slice_ticks[2], SCHED_BOOST_TICKS,
                KSTACK_SIZE / 1024);
}

/* Another CPU's idle tasks are not in the task tree: nothing waits for them or lists them. */
struct task *sched_idle_task_alloc(u32 cpu)
{
    int err;
    struct task *t = sched_task_alloc(idle_main, NULL, "idle", &err);

    if (!t)
        return NULL;
    t->idle = true;
    t->state = TASK_RUNNING; /* the CPU starts on its stack */
    t->running_on = cpu;
    cpus[cpu].idle = t;
    cpus[cpu].current = t;
    return t;
}

void sched_idle_task_free(struct task *t)
{
    task_free(t);
}

void sched_get_stats(struct sched_stats *out)
{
    irqflags_t flags;
    u32 runnable = 0;

    lock_sched(&flags);
    for (unsigned level = 0; level < SCHED_LEVELS; level++)
        list_for_each(it, &run_queue[level]) runnable++;
    out->context_switches = context_switches;
    out->tasks = ntasks;
    out->allocated = __atomic_load_n(&nallocated, __ATOMIC_RELAXED);
    out->runnable = runnable;
    out->last_boost_tick = last_boost_tick;
    out->lock_waits = sched_lock.waits;
    out->lock_wait_cycles = sched_lock.wait_cycles;
    unlock_sched(flags);
}

bool sched_is_mlfq(void)
{
    return top_level == 0;
}

void sched_test_boost_at_next_tick(void)
{
    irqflags_t flags;

    lock_sched(&flags);
    boost_requested = true;
    unlock_sched(flags);
}
