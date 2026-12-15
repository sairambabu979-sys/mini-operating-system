// SPDX-License-Identifier: MIT
/*
 * Microbenchmarks, run with "bench" on the command line (make bench).
 *
 * Each reports the median of several batches in TSC cycles, plus
 * nanoseconds via the boot-time TSC calibration. Under QEMU's TCG these
 * numbers measure the emulator as much as the kernel; compare them only
 * with each other, or rerun under KVM.
 */
#define pr_fmt(fmt) "bench: " fmt

#include <arch/cpu.h>
#include <arch/smp.h>
#include <core/bench.h>
#include <core/klog.h>
#include <core/time.h>
#include <mm/kmalloc.h>
#include <mm/pmm.h>
#include <proc/process.h>
#include <sched/sched.h>

#define BATCHES 9
#define ITERS   2000

static void sort_u64(u64 *v, int n)
{
    for (int i = 1; i < n; i++) {
        u64 x = v[i];
        int j = i;

        for (; j > 0 && v[j - 1] > x; j--)
            v[j] = v[j - 1];
        v[j] = x;
    }
}

static void report(const char *what, u64 *per_op, int n)
{
    sort_u64(per_op, n);
    u64 median = per_op[n / 2];

    pr_info("%-32s %8llu cycles  %8llu ns\n", what, (unsigned long long)median,
            (unsigned long long)(median * 1000000 / tsc_khz()));
}

static void bench_pmm(void)
{
    u64 r[BATCHES];

    for (int b = 0; b < BATCHES; b++) {
        u64 t0 = rdtsc();

        for (int i = 0; i < ITERS; i++)
            pmm_free_page(pmm_alloc_page());
        r[b] = (rdtsc() - t0) / ITERS;
    }
    report("pmm alloc+free (4 KiB)", r, BATCHES);
}

static void bench_kmalloc(void)
{
    u64 r[BATCHES];

    for (int b = 0; b < BATCHES; b++) {
        u64 t0 = rdtsc();

        for (int i = 0; i < ITERS; i++)
            kfree(kmalloc(64));
        r[b] = (rdtsc() - t0) / ITERS;
    }
    report("kmalloc+kfree (64 B)", r, BATCHES);
}

static volatile bool pong_stop;

static int yielder(void *arg)
{
    (void)arg;
    while (!pong_stop)
        sched_yield();
    return 0;
}

/* Two runnable threads yielding to each other: one yield = one switch. */
static void bench_context_switch(void)
{
    u64 r[BATCHES];

    pong_stop = false;
    if (!kthread_create(yielder, NULL, "bench-peer", 0))
        return;
    for (int b = 0; b < BATCHES; b++) {
        u64 t0 = rdtsc();

        for (int i = 0; i < ITERS; i++)
            sched_yield();
        r[b] = (rdtsc() - t0) / (2ull * ITERS); /* each round trip is two switches */
    }
    pong_stop = true;
    (void)task_wait(-1, NULL);
    report("context switch (kthread)", r, BATCHES);
}

static volatile bool hogs_stop;

static int hog(void *arg)
{
    (void)arg;
    while (!hogs_stop)
        ;
    return 0;
}

enum { WAKEUPS_MAX = 1000 };
static u64 wakeup_cycles[WAKEUPS_MAX];
static int wakeups;

/* Sleeps 2 ticks at a time for 1.1 s, so that a boost lands in the run. */
static int timed_sleeper(void *arg)
{
    (void)arg;
    u64 end = time_ticks() + 1100;

    wakeups = 0;
    while (time_ticks() < end && wakeups < WAKEUPS_MAX) {
        sleep_ticks(2);
        wakeup_cycles[wakeups++] = rdtsc() - task_current()->woken_tsc;
    }
    return 0;
}

/*
 * From a wakeup to running, beside four CPU-bound threads: what the policy
 * is for. Boot with "bench sched=rr" for round robin's figures.
 */
static void bench_wakeup_latency(void)
{
    enum { HOGS = 4 };
    int started = 0;

    hogs_stop = false;
    for (int i = 0; i < HOGS; i++)
        started += kthread_create(hog, NULL, "bench-hog", 0) != NULL;
    sleep_ms(50); /* time for them to sink to the bottom */

    struct task *s = kthread_create(timed_sleeper, NULL, "bench-sleeper", 0);

    if (s)
        (void)task_wait(s->pid, NULL);
    hogs_stop = true;
    for (int i = 0; i < started; i++)
        (void)task_wait(-1, NULL);
    if (wakeups == 0)
        return;
    sort_u64(wakeup_cycles, wakeups);
    pr_info("%-32s %8llu us median, %llu us max (%d wakeups, %s)\n",
            "wakeup latency, 4 busy threads",
            (unsigned long long)(wakeup_cycles[wakeups / 2] * 1000 / tsc_khz()),
            (unsigned long long)(wakeup_cycles[wakeups - 1] * 1000 / tsc_khz()), wakeups,
            sched_is_mlfq() ? "MLFQ" : "round robin");
}

#define SMP_ITERS 200

static void nop_call(void *arg)
{
    (void)arg;
}

/* smp_call() to CPU 1 and back: the IPI, its handler, and the acknowledgment. */
static void bench_ipi_round_trip(void)
{
    u64 r[BATCHES];

    for (int b = 0; b < BATCHES; b++) {
        u64 t0 = rdtsc();

        for (int i = 0; i < SMP_ITERS; i++)
            smp_call(1, nop_call, NULL);
        r[b] = (rdtsc() - t0) / SMP_ITERS;
    }
    report("IPI round trip (smp_call)", r, BATCHES);
}

static struct wait_queue xwake_wq = WAIT_QUEUE_INIT(xwake_wq);
static volatile bool xwake_go, xwake_stop;
static volatile u64 xwake_sent;

static int cross_cpu_waiter(void *arg)
{
    (void)arg;
    for (;;) {
        wait_event(&xwake_wq, xwake_go || xwake_stop);
        if (xwake_stop)
            return 0;
        wakeup_cycles[wakeups++] = rdtsc() - xwake_sent;
        xwake_go = false;
    }
}

/* A thread on CPU 1, blocked, woken from CPU 0: until it runs, through the reschedule IPI. */
static void bench_cross_cpu_wakeup(void)
{
    struct task *t = kthread_create(cross_cpu_waiter, NULL, "bench-waiter", 0);

    if (!t)
        return;
    task_pin(t, 1);
    wakeups = 0;
    xwake_stop = false;
    for (int i = 0; i < 200; i++) {
        u64 deadline = time_ticks() + 1000;

        while (t->state != TASK_BLOCKED && time_ticks() < deadline)
            sleep_ms(1);
        xwake_sent = rdtsc();
        xwake_go = true;
        wake_up_one(&xwake_wq);
        while (xwake_go && time_ticks() < deadline)
            cpu_pause();
    }
    xwake_stop = true;
    wake_up_one(&xwake_wq);
    (void)task_wait(-1, NULL);
    if (wakeups == 0)
        return;
    sort_u64(wakeup_cycles, wakeups);
    pr_info("%-32s %8llu us median, %llu us max (%d wakeups)\n", "wakeup latency, across CPUs",
            (unsigned long long)(wakeup_cycles[wakeups / 2] * 1000 / tsc_khz()),
            (unsigned long long)(wakeup_cycles[wakeups - 1] * 1000 / tsc_khz()), wakeups);
}

/* Two yielding threads per CPU, anywhere, for 200 ms: how often schedule() waits for sched_lock. */
static void bench_sched_lock(void)
{
    struct sched_stats s0, s1;
    int n = 2 * (int)smp_cpus(), started = 0;

    pong_stop = false;
    for (; started < n; started++) {
        struct task *t = kthread_create(yielder, NULL, "bench-yielder", 0);

        if (!t)
            break;
        task_pin(t, TASK_ANY_CPU);
    }
    sched_get_stats(&s0);
    sleep_ms(200);
    sched_get_stats(&s1);
    pong_stop = true;
    for (int i = 0; i < started; i++)
        (void)task_wait(-1, NULL);

    u64 waits = s1.lock_waits - s0.lock_waits;
    u64 cycles = s1.lock_wait_cycles - s0.lock_wait_cycles;

    pr_info("%-32s %llu waits in %llu switches, %llu ns each (%d yielders, %u CPUs)\n",
            "sched_lock under load", (unsigned long long)waits,
            (unsigned long long)(s1.context_switches - s0.context_switches),
            (unsigned long long)(waits ? cycles / waits * 1000000 / tsc_khz() : 0), started,
            smp_cpus());
}

void bench_run_all(void)
{
    /* The one-CPU numbers stay comparable: they run on CPU 0, with what they create. */
    task_pin(task_current(), 0);
    pr_info("median of %d batches x %d iterations; TSC %llu kHz\n", BATCHES, ITERS,
            (unsigned long long)tsc_khz());
    bench_pmm();
    bench_kmalloc();
    bench_context_switch();
    bench_wakeup_latency();
    if (smp_cpus() > 1) {
        bench_ipi_round_trip();
        bench_cross_cpu_wakeup();
        bench_sched_lock();
    }

    /* The syscall benchmark measures from ring 3 (user/programs/bench.c). */
    int pid = process_spawn("bench");
    int status = -1;

    if (pid > 0)
        (void)task_wait(pid, &status);
    pr_info("done (user benchmark exit %d)\n", status);
}
