/* SPDX-License-Identifier: MIT */
/*
 * Tasks and the scheduler.
 *
 * Policy: a multi-level feedback queue (docs/design/scheduler.md). Three
 * levels with 2, 5 and 10-tick slices: a task that uses a whole slice of
 * CPU at its level moves down one, a task that wakes above the running
 * one preempts it, and once a second tasks that wait or starve go back to
 * the top. "sched=rr" puts every task on the bottom level: round robin. The timer
 * never switches tasks itself; it sets need_resched, and the switch
 * happens on interrupt exit (after EOI) or when preemption is re-enabled.
 *
 * Task lifecycle:
 *
 *   created -> RUNNABLE <-> RUNNING -> ZOMBIE -> reaped (task_wait)
 *                  ^           |
 *                  +- BLOCKED <+   (sleep, wait queue)
 *
 * A task never frees its own kernel stack: a zombie's resources are freed
 * by its parent in task_wait(), or, for detached threads, by whichever
 * task runs next.
 */
#ifndef MINIOS_SCHED_SCHED_H
#define MINIOS_SCHED_SCHED_H

#include <compiler.h>
#include <core/preempt.h>
#include <lib/list.h>
#include <types.h>
#include <uapi/syscall.h>

#define TASK_NAME_MAX   16
#define KSTACK_SIZE     (16ul * 1024)
#define TIME_SLICE_TICK 10 /* the bottom level's slice, and round robin's */
#define SCHED_LEVELS    3
/* Slices in ticks, top level first. */
#define SCHED_SLICE_TICKS                                                                          \
    {                                                                                              \
        2, 5, TIME_SLICE_TICK                                                                      \
    }
/* Every task goes back to the top this often, in ticks. */
#define SCHED_BOOST_TICKS 1000
/*
 * Live tasks, zombies and the boot and idle tasks included. Creation
 * beyond it fails (-EAGAIN from spawn), so a spawn loop in user mode
 * cannot take every frame for kernel stacks and address spaces.
 */
#define TASK_MAX 256

/* struct task's running_on when it runs on no CPU. */
#define TASK_NOT_RUNNING 0xFFFFFFFFu
/* task_pin()'s `cpu` for a task any CPU may run. */
#define TASK_ANY_CPU 0xFFFFFFFFu

enum task_state {
    TASK_RUNNING,  /* on the CPU */
    TASK_RUNNABLE, /* on the run queue */
    TASK_BLOCKED,  /* sleeping or on a wait queue */
    TASK_ZOMBIE,   /* exited, waiting to be reaped */
};

struct wait_queue {
    struct list_head waiters;
};

#define WAIT_QUEUE_INIT(name)                                                                      \
    {                                                                                              \
        .waiters = LIST_HEAD_INIT((name).waiters)                                                  \
    }

struct address_space;
struct file;

/* A process's fds: 0-2, then FILES_MAX from FD_FIRST (<uapi/syscall.h>, <fs/file.h>). */
#define TASK_FDS (FD_FIRST + FILES_MAX)

struct task {
    uptr saved_rsp; /* switch.asm: must stay first (asm-offsets checks) */
    void *kstack;   /* vmalloc base; NULL for the boot task */
    uptr kstack_top;
    struct address_space *as;   /* NULL: kernel thread */
    void *fpu_state;            /* FXSAVE area for user tasks */
    uptr user_entry;            /* first user RIP (processes only) */
    struct file *fds[TASK_FDS]; /* NULL: not open; all NULL in a kernel thread */

    enum task_state state;
    int pid;
    char name[TASK_NAME_MAX];
    int exit_code;
    bool detached; /* freed automatically on exit; cannot be waited for */

    struct task *parent;
    struct list_head children;
    struct list_head sibling;
    struct wait_queue child_exit; /* this task waits here for children */

    struct list_head run_link; /* run queue */
    bool on_rq;
    struct list_head wait_link; /* wait queue or sleep list */
    struct wait_queue *waiting_on;
    u64 wake_tick;
    bool sleeping;
    struct list_head all_link;

    u32 time_slice; /* ticks left of its slice: refilled when it runs out or the level changes */
    u64 runtime_ticks;
    u64 switches_in;

    u8 level;         /* 0 is the top */
    bool ran_lately;  /* switched in since the last boost */
    bool idle;        /* a CPU's idle task */
    u64 level_cycles; /* TSC cycles used at this level, added up at each schedule() */
    u64 ran_since;    /* TSC when it was switched in */
    u64 woken_tsc;    /* TSC at its last wakeup (the latency benchmark) */

    u32 running_on; /* its CPU while it runs there, else TASK_NOT_RUNNING (sched_lock) */
    u32 pinned;     /* the one CPU that may run it, or TASK_ANY_CPU */
};

static_assert(__builtin_offsetof(struct task, saved_rsp) == 0, "switch.asm assumes offset 0");

/* Turns the boot context into the first task ("kmain") and starts the timer hook. */
void sched_init(void);
bool sched_is_running(void);

/* The task running on this CPU: one per-CPU read, right on whichever CPU runs it. */
struct task *task_current(void);

/*
 * For smp.c: the idle task of CPU `cpu`, which it starts on and runs; NULL
 * when out of memory. Free it with sched_idle_task_free() if the CPU does
 * not start.
 */
struct task *sched_idle_task_alloc(u32 cpu);
void sched_idle_task_free(struct task *t);

/* For smp.c: a started CPU, on its idle task's stack, runs the idle loop for good. */
__noreturn void sched_idle_run(void);

/*
 * Lets only CPU `cpu` run `t` (TASK_ANY_CPU: every CPU), from its next
 * switch; a task that pins itself elsewhere moves at once. A new task
 * starts pinned as its creator is. The kernel tests pin themselves to CPU
 * 0, so the suite keeps the one-CPU properties it was written for.
 */
void task_pin(struct task *t, u32 cpu);

enum {
    KTHREAD_DETACHED = 1u << 0,
};

/* Creates a runnable kernel thread running fn(arg). NULL on out-of-memory or at TASK_MAX. */
__must_check struct task *kthread_create(int (*fn)(void *), void *arg, const char *name,
                                         unsigned flags);

/*
 * Waits for a child to exit (pid, or -1 for any), reaps it, stores its
 * exit code in *status, and returns its pid. -ECHILD if there is no such
 * child.
 */
int task_wait(int pid, int *status);

__noreturn void task_exit(int code);

void sched_yield(void);
void sleep_ticks(u64 ticks);
void sleep_ms(u64 ms);

/* The core: picks the next task and switches to it. Not for IRQ handlers. */
void schedule(void);

/* Involuntary switch (time slice over): the task stays runnable. */
void sched_preempt(void);

/* Wait queues. wait_event() re-checks `cond` after every wakeup. */
void wait_queue_init(struct wait_queue *wq);
void wake_up_one(struct wait_queue *wq);
void wake_up_all(struct wait_queue *wq);

/* Internal halves of wait_event(); see sched.c for the lost-wakeup argument. */
void sched_prepare_wait(struct wait_queue *wq);
void sched_finish_wait(struct wait_queue *wq);

#define wait_event(wq, cond)                                                                       \
    do {                                                                                           \
        for (;;) {                                                                                 \
            sched_prepare_wait(wq);                                                                \
            if (cond)                                                                              \
                break;                                                                             \
            might_sleep();                                                                         \
            schedule();                                                                            \
        }                                                                                          \
        sched_finish_wait(wq);                                                                     \
    } while (0)

struct sched_stats {
    u64 context_switches;
    u32 tasks;     /* in the task tree */
    u32 allocated; /* counted against TASK_MAX: also those being built or freed */
    u32 runnable;
    u64 last_boost_tick;  /* when every task last went back to the top */
    u64 lock_waits;       /* sched_lock acquisitions that had to wait */
    u64 lock_wait_cycles; /* and the TSC cycles they waited */
};

void sched_get_stats(struct sched_stats *out);

/* False under "sched=rr", where every task stays on the bottom level. */
bool sched_is_mlfq(void);

/* Test hook: the next tick boosts every task to the top, whenever the last boost was. */
void sched_test_boost_at_next_tick(void);

#endif /* MINIOS_SCHED_SCHED_H */
