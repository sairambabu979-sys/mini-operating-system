// SPDX-License-Identifier: MIT
/*
 * The other CPUs (docs/design/smp.md, parts 2 and 3): every one the MADT
 * lists comes online, set up as the boot CPU is; IPIs reach each one and
 * come back; a spinlock holds when every CPU takes it at once; and a
 * kernel mapping freed on one CPU is gone on every one, even when they all
 * free at once. On one CPU the tests that need another skip: make test
 * runs the suite again under -smp 2 and -smp 4.
 */
#include <acpi/acpi.h>
#include <arch/cpu.h>
#include <arch/cpuid.h>
#include <arch/extable.h>
#include <arch/lapic.h>
#include <arch/msr.h>
#include <arch/paging.h>
#include <arch/percpu.h>
#include <arch/smp.h>
#include <arch/trap.h>
#include <core/boot.h>
#include <core/irq.h>
#include <core/ktest.h>
#include <core/spinlock.h>
#include <core/time.h>
#include <lib/cmdline.h>
#include <mm/kmalloc.h>
#include <mm/pmm.h>
#include <mm/vmalloc.h>
#include <mm/vmm.h>
#include <sched/sched.h>

#define MSR_APIC_BASE 0x1Bu
#define APIC_BASE_BSP (1ull << 8)               /* the one bit that differs between CPUs */
#define LVT_READ_ONLY ((1u << 12) | (1u << 14)) /* delivery status, remote IRR */
#define HAMMER_ROUNDS 10000

/* "cpus=N" from the command line; 0 without it. */
static u32 cpus_option(void)
{
    char value[12];
    u32 n = 0;

    if (!cmdline_get(boot_info_get()->cmdline, "cpus", value, sizeof(value)))
        return 0;
    for (const char *s = value; *s >= '0' && *s <= '9'; s++)
        n = n * 10 + (u32)(*s - '0');
    return n;
}

KTEST(smp_every_listed_cpu_comes_online)
{
    const struct acpi_madt_info *madt = acpi_madt();
    bool apic = irq_mode() == IRQ_MODE_APIC && madt;
    u32 want = apic ? MIN(madt->ncpus, CPU_MAX) : 1; /* the 8259 path stays on one CPU */

    if (apic && cpus_option())
        want = MIN(want, cpus_option());
    KEXPECT_EQ(smp_cpus(), want);
    if (!apic)
        return;
    KEXPECT_EQ(smp_apic_id(0), lapic_id());
    for (u32 cpu = 0; cpu < smp_cpus(); cpu++) {
        bool listed = false;

        for (u32 i = 0; i < MIN(madt->ncpus, ACPI_MAX_CPUS); i++)
            listed |= madt->cpu_apic_ids[i] == smp_apic_id(cpu);
        KEXPECT(listed);
        KEXPECT_EQ(cpus[cpu].id, cpu);
        for (u32 other = 0; other < cpu; other++)
            KEXPECT(smp_apic_id(other) != smp_apic_id(cpu));
    }
}

struct cpu_state {
    u64 cr0, cr3, cr4, efer, pat, star, lstar, fmask, gs_base, apic_base;
    u32 id, tpr, svr, lint0, lint1, lvt_error, lvt_timer, timer_init, timer_divide, esr;
};

static struct cpu_state states[CPU_MAX];

static void read_state(void *arg)
{
    struct cpu_state *s = &states[this_cpu_id()];

    (void)arg;
    s->cr0 = read_cr0();
    s->cr3 = read_cr3();
    s->cr4 = read_cr4();
    s->efer = rdmsr(MSR_EFER);
    s->pat = cpu_features()->pat ? rdmsr(MSR_PAT) : 0;
    s->star = rdmsr(MSR_STAR);
    s->lstar = rdmsr(MSR_LSTAR);
    s->fmask = rdmsr(MSR_FMASK);
    s->gs_base = rdmsr(MSR_GS_BASE);
    s->apic_base = rdmsr(MSR_APIC_BASE) & ~APIC_BASE_BSP;
    s->id = this_cpu_id();
    s->tpr = lapic_read(LAPIC_TPR);
    s->svr = lapic_read(LAPIC_SVR);
    s->lint0 = lapic_read(LAPIC_LVT_LINT0) & ~LVT_READ_ONLY;
    s->lint1 = lapic_read(LAPIC_LVT_LINT1) & ~LVT_READ_ONLY;
    s->lvt_error = lapic_read(LAPIC_LVT_ERROR) & ~LVT_READ_ONLY;
    s->lvt_timer = lapic_read(LAPIC_LVT_TIMER) & ~LVT_READ_ONLY;
    s->timer_init = lapic_read(LAPIC_TIMER_INIT);
    s->timer_divide = lapic_read(LAPIC_TIMER_DIVIDE);
    s->esr = lapic_read_esr();
}

/*
 * Code run on each CPU by IPI finds the boot CPU's control registers,
 * MSRs and APIC set-up, and each CPU's timer ticks at the boot CPU's rate.
 * The rate check catches a wrong count or divider, which is off by a
 * factor; emulation only adds a few ticks of jitter.
 */
KTEST(smp_other_cpus_are_set_up_as_the_boot_cpu)
{
    u32 n = smp_cpus(), before[CPU_MAX], delta[CPU_MAX];

    if (n < 2)
        KTEST_SKIP("one CPU");
    smp_call_all(read_state, NULL);

    const struct cpu_state *b = &states[0];

    for (u32 cpu = 1; cpu < n; cpu++) {
        const struct cpu_state *s = &states[cpu];

        KEXPECT_EQ(s->id, cpu);
        KEXPECT_EQ(s->gs_base, (u64)(uptr)&cpus[cpu]);
        KEXPECT_EQ(s->cr3, vmm_kernel_space()->pml4_phys);
        KEXPECT_EQ(s->cr0, b->cr0);
        KEXPECT_EQ(s->cr4, b->cr4);
        KEXPECT_EQ(s->efer, b->efer);
        KEXPECT_EQ(s->pat, b->pat);
        KEXPECT_EQ(s->star, b->star);
        KEXPECT_EQ(s->lstar, b->lstar);
        KEXPECT_EQ(s->fmask, b->fmask);
        KEXPECT_EQ(s->apic_base, b->apic_base);
        KEXPECT_EQ(s->tpr, b->tpr);
        KEXPECT_EQ(s->svr, b->svr);
        KEXPECT_EQ(s->lint0, b->lint0);
        KEXPECT_EQ(s->lint1, b->lint1);
        KEXPECT_EQ(s->lvt_error, b->lvt_error);
        KEXPECT_EQ(s->lvt_timer, b->lvt_timer);
        KEXPECT_EQ(s->timer_init, b->timer_init);
        KEXPECT_EQ(s->timer_divide, b->timer_divide);
        KEXPECT_EQ(s->esr, 0);
    }

    for (u32 cpu = 0; cpu < n; cpu++)
        before[cpu] = __atomic_load_n(&cpus[cpu].ticks, __ATOMIC_RELAXED);
    sleep_ms(200);
    for (u32 cpu = 0; cpu < n; cpu++)
        delta[cpu] = __atomic_load_n(&cpus[cpu].ticks, __ATOMIC_RELAXED) - before[cpu];
    for (u32 cpu = 1; cpu < n; cpu++) {
        KEXPECT(delta[cpu] * 4 >= delta[0] * 3);
        KEXPECT(delta[cpu] * 4 <= delta[0] * 5);
    }
}

static volatile u32 replies;

static void count_reply(struct trap_frame *frame, void *ctx)
{
    (void)frame;
    (void)ctx;
    replies++;
}

static void reply_to_boot_cpu(void *arg)
{
    (void)arg;
    lapic_send_ipi(smp_apic_id(0), VEC_APIC_TEST);
}

/*
 * One CPU at a time, waiting for each reply: two replies pending at once
 * would be one interrupt.
 */
KTEST(smp_ipis_reach_every_cpu_and_come_back)
{
    if (smp_cpus() < 2)
        KTEST_SKIP("one CPU");
    KEXPECT_EQ(irq_register_local(VEC_APIC_TEST, count_reply, NULL), 0);
    for (u32 cpu = 1; cpu < smp_cpus(); cpu++) {
        u32 want = replies + 1;

        smp_call(cpu, reply_to_boot_cpu, NULL); /* the call's IPI reached it */

        u64 deadline = rdtsc() + tsc_khz() * 1000;

        while (replies < want && rdtsc() < deadline)
            cpu_pause();
        KEXPECT_EQ(replies, want); /* and its reply came back */
    }
    irq_unregister_local(VEC_APIC_TEST);
}

static struct spinlock hammered = SPINLOCK_INIT("smp test");
static volatile u64 hammer_count;
static u32 hammer_arrived;

/* On every CPU at once: HAMMER_ROUNDS increments under one lock, each with room for a race. */
static void hammer(void *arg)
{
    u64 deadline = rdtsc() + tsc_khz() * 1000;

    (void)arg;
    __atomic_fetch_add(&hammer_arrived, 1, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&hammer_arrived, __ATOMIC_ACQUIRE) < smp_cpus() && rdtsc() < deadline)
        cpu_pause(); /* start together, for all the contention there is to get */
    for (int i = 0; i < HAMMER_ROUNDS; i++) {
        irqflags_t flags = spin_lock_irqsave(&hammered);
        u64 v = hammer_count;

        cpu_pause(); /* a lock that let two CPUs in would lose an update here */
        hammer_count = v + 1;
        spin_unlock_irqrestore(&hammered, flags);
    }
}

KTEST(smp_lock_taken_from_every_cpu_at_once_loses_no_update)
{
    if (smp_cpus() < 2)
        KTEST_SKIP("one CPU");
    hammer_count = 0;
    hammer_arrived = 0;
    smp_call_all(hammer, NULL);
    KEXPECT_EQ(hammer_count, (u64)smp_cpus() * HAMMER_ROUNDS);
}

#define PROBE_MAGIC 0x5EED5EED5EED5EEDull

static uptr probe_addr;
static struct {
    bool ok;
    u64 value;
} probed[CPU_MAX];

static void probe_on_cpu(void *arg)
{
    u32 cpu = this_cpu_id();

    (void)arg;
    probed[cpu].ok = probe_read_u64(probe_addr, &probed[cpu].value);
}

/*
 * Every CPU reads a vmalloc page, so its TLB holds the translation. After
 * vfree() on this CPU, every one must fault on it, which the probe's
 * exception-table fixup reports. Without the shootdown, the other CPUs
 * would still read the freed frame: the translation is global.
 */
KTEST(smp_freed_mapping_faults_on_every_cpu)
{
    u64 *p = vmalloc(PAGE_SIZE_4K);

    KEXPECT(p != NULL);
    if (!p)
        return;
    *p = PROBE_MAGIC;
    probe_addr = (uptr)p;
    smp_call_all(probe_on_cpu, NULL);
    for (u32 cpu = 0; cpu < smp_cpus(); cpu++) {
        KEXPECT(probed[cpu].ok);
        KEXPECT_EQ(probed[cpu].value, PROBE_MAGIC);
    }
    vfree(p);
    smp_call_all(probe_on_cpu, NULL);
    for (u32 cpu = 0; cpu < smp_cpus(); cpu++)
        KEXPECT(!probed[cpu].ok);
}

static void *areas[CPU_MAX];
static u32 freeing;

/* On every CPU at once, interrupts off: each frees its own area, shooting down at the others. */
static void free_own_area(void *arg)
{
    u64 deadline = rdtsc() + tsc_khz() * 1000;

    (void)arg;
    __atomic_fetch_add(&freeing, 1, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&freeing, __ATOMIC_ACQUIRE) < smp_cpus() && rdtsc() < deadline)
        cpu_pause();
    vfree(areas[this_cpu_id()]);
}

/*
 * Each CPU waits for the others' acknowledgments with interrupts off, so
 * each finishes only because its wait also flushes for the others. A
 * deadlock ends in the shootdown's timeout panic.
 */
KTEST(smp_shootdowns_from_every_cpu_at_once_all_finish)
{
    u32 n = smp_cpus();
    u64 pa, pte;

    if (n < 2)
        KTEST_SKIP("one CPU");
    for (u32 cpu = 0; cpu < n; cpu++) {
        areas[cpu] = vmalloc(PAGE_SIZE_4K);
        KEXPECT(areas[cpu] != NULL);
        if (!areas[cpu])
            return;
    }
    freeing = 0;
    smp_call_all(free_own_area, NULL);
    for (u32 cpu = 0; cpu < n; cpu++)
        KEXPECT(!vmm_translate(vmm_kernel_space(), (uptr)areas[cpu], &pa, &pte));
}

static struct task *ran_here[CPU_MAX];
static u32 said_on[CPU_MAX];

static void note_task(void *arg)
{
    u32 cpu = this_cpu_id();

    (void)arg;
    ran_here[cpu] = task_current();
    said_on[cpu] = ran_here[cpu]->running_on; /* interrupts off: it cannot move meanwhile */
}

/* Each CPU runs its own task, which knows where it runs; the other CPUs, their idle tasks. */
KTEST(smp_each_cpu_runs_its_own_task)
{
    smp_call_all(note_task, NULL);
    for (u32 cpu = 0; cpu < smp_cpus(); cpu++) {
        KEXPECT(ran_here[cpu] != NULL);
        KEXPECT_EQ(said_on[cpu], cpu);
        for (u32 other = 0; other < cpu; other++)
            KEXPECT(ran_here[other] != ran_here[cpu]);
    }
    for (u32 cpu = 1; cpu < smp_cpus(); cpu++)
        KEXPECT(ran_here[cpu] == cpus[cpu].idle && ran_here[cpu]->idle);
}

static void probe_unmapped(void *arg)
{
    u64 v;

    (void)arg;
    (void)probe_read_u64(VMALLOC_BASE, &v); /* the region's first page is never mapped */
}

/*
 * A trap expectation belongs to the task that armed it: a fault on another
 * CPU, in another task, is that task's own, and its fixup handles it.
 */
KTEST(smp_trap_expectation_catches_only_its_own_task)
{
    struct trap_expectation e;
    u64 v;

    trap_expect(&e, VEC_PAGE_FAULT, NULL);
    for (u32 cpu = 1; cpu < smp_cpus(); cpu++)
        smp_call(cpu, probe_unmapped, NULL);
    KEXPECT(!e.hit);
    KEXPECT(!probe_read_u64(VMALLOC_BASE, &v));
    KEXPECT(e.hit);
    trap_expect_clear();
}

#define SPIN_TICKS 200ull

static volatile bool spin_stop;

static int spin_until_stopped(void *arg)
{
    (void)arg;
    while (!spin_stop)
        cpu_pause();
    return 0;
}

/*
 * As many CPU-bound threads as CPUs, on any CPU: each gets nearly a whole
 * CPU, as each idle CPU takes the next queued task.
 */
KTEST(smp_spinners_each_get_nearly_a_whole_cpu)
{
    u32 n = smp_cpus(), made = 0;
    struct task *ts[CPU_MAX];

    if (n < 2)
        KTEST_SKIP("one CPU");
    spin_stop = false;
    for (; made < n; made++) {
        ts[made] = kthread_create(spin_until_stopped, NULL, "spinner", 0);
        if (!ts[made])
            break;
        task_pin(ts[made], TASK_ANY_CPU);
    }
    KEXPECT_EQ(made, n);
    sleep_ms(SPIN_TICKS);
    spin_stop = true;
    for (u32 i = 0; i < made; i++)
        KEXPECT(ts[i]->runtime_ticks * 4 >= SPIN_TICKS * 3);
    while (task_wait(-1, NULL) > 0)
        ;
}

static struct wait_queue sleeper_wq = WAIT_QUEUE_INIT(sleeper_wq);
static volatile bool sleeper_go;
static volatile u64 sleeper_ran_tick;
static volatile u32 sleeper_ran_on;

static int cross_cpu_sleeper(void *arg)
{
    (void)arg;
    wait_event(&sleeper_wq, sleeper_go);
    sleeper_ran_on = this_cpu_id();
    sleeper_ran_tick = time_ticks();
    return 0;
}

/* A task woken from another CPU runs on its own within a tick: the wakeup sends it an IPI. */
KTEST(smp_a_sleeper_woken_from_another_cpu_runs_within_a_tick)
{
    u32 target = smp_cpus() - 1;

    if (smp_cpus() < 2)
        KTEST_SKIP("one CPU");
    sleeper_go = false;
    sleeper_ran_tick = 0;

    struct task *t = kthread_create(cross_cpu_sleeper, NULL, "sleeper", 0);

    KEXPECT(t != NULL);
    if (!t)
        return;
    task_pin(t, target);

    u64 deadline = time_ticks() + 1000;

    while (t->state != TASK_BLOCKED && time_ticks() < deadline)
        sleep_ms(1);
    KEXPECT_EQ(t->state, TASK_BLOCKED);

    u64 woken = time_ticks();

    sleeper_go = true;
    wake_up_one(&sleeper_wq);
    while (!sleeper_ran_tick && time_ticks() < deadline)
        cpu_pause();
    KEXPECT(sleeper_ran_tick != 0 && sleeper_ran_tick <= woken + 1);
    KEXPECT_EQ(sleeper_ran_on, target);
    KEXPECT(task_wait(-1, NULL) > 0);
}

#define PC_ITEMS 2000

static struct wait_queue pc_wq = WAIT_QUEUE_INIT(pc_wq);
static volatile u32 produced, consumed;

static int pc_producer(void *arg)
{
    (void)arg;
    for (u32 i = 0; i < PC_ITEMS; i++) {
        __atomic_fetch_add(&produced, 1, __ATOMIC_RELEASE);
        wake_up_one(&pc_wq);
        if (i % 8 == 7)
            sched_yield();
    }
    return 0;
}

static int pc_consumer(void *arg)
{
    (void)arg;
    while (consumed < PC_ITEMS) {
        wait_event(&pc_wq, __atomic_load_n(&produced, __ATOMIC_ACQUIRE) > consumed);
        consumed++;
    }
    return 0;
}

/*
 * A producer on one CPU and a consumer on another, through a wait queue.
 * A wakeup can find the consumer still running on its CPU, between
 * preparing to wait and sleeping (running_on): none may be lost, or the
 * consumer stops short of the last item.
 */
KTEST(smp_producer_and_consumer_on_two_cpus_lose_no_wakeup)
{
    if (smp_cpus() < 2)
        KTEST_SKIP("one CPU");
    produced = 0;
    consumed = 0;

    struct task *c = kthread_create(pc_consumer, NULL, "consumer", 0);
    struct task *p = c ? kthread_create(pc_producer, NULL, "producer", 0) : NULL;

    KEXPECT(c != NULL && p != NULL);
    if (c)
        task_pin(c, 1);
    if (p)
        task_pin(p, smp_cpus() > 2 ? 2 : 0);

    u64 deadline = time_ticks() + 5000;

    while (p && consumed < PC_ITEMS && time_ticks() < deadline)
        sleep_ms(10);
    KEXPECT_EQ(consumed, p ? PC_ITEMS : 0);
    if (consumed < PC_ITEMS) { /* a lost wakeup: let it finish, to reap it */
        produced = 2 * PC_ITEMS;
        wake_up_all(&pc_wq);
    }
    while (task_wait(-1, NULL) > 0)
        ;
}

static int churn_nop(void *arg)
{
    (void)arg;
    return 0;
}

/*
 * Threads created and reaped across every CPU give back every frame: they
 * exit on other CPUs, and their stacks are freed here, after a shootdown.
 * No task ever ran on two CPUs at once, or schedule() would have panicked.
 */
KTEST(smp_thread_churn_across_cpus_returns_all_memory)
{
    struct pmm_stats p0 = {0}, p1;
    struct kmalloc_stats k0 = {0}, k1;

    for (int round = 0; round < 2; round++) {
        if (round == 1) {
            pmm_get_stats(&p0);
            kmalloc_get_stats(&k0);
        }
        for (int i = 0; i < 200; i++) {
            struct task *t = kthread_create(churn_nop, NULL, "churn", 0);

            KEXPECT(t != NULL);
            if (t)
                task_pin(t, TASK_ANY_CPU);
            if (i % 8 == 7)
                while (task_wait(-1, NULL) > 0)
                    ;
        }
        while (task_wait(-1, NULL) > 0)
            ;
    }
    pmm_get_stats(&p1);
    kmalloc_get_stats(&k1);
    KEXPECT_EQ(k1.small_live, k0.small_live);
    KEXPECT_EQ(p1.free_frames, p0.free_frames);
}
