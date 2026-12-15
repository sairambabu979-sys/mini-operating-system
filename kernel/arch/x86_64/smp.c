// SPDX-License-Identifier: MIT
/*
 * Starting the other CPUs, IPIs to them, TLB shootdowns, and stopping them
 * for a panic. See <arch/smp.h> and docs/design/smp.md.
 *
 * The startup code needs four pages below 1 MiB, which the PMM never hands
 * out: the code (ap_start.asm) with its data block, then a PML4, a PDPT and
 * a PD. The tables map the low 2 MiB at their own address and copy the
 * kernel's PML4 entries for the upper half, which vmm_init_late() froze,
 * so the copies stay valid. The boot CPU starts the others one at a time,
 * so one copy of the code serves them all.
 */
#define pr_fmt(fmt) "smp: " fmt

#include <acpi/acpi.h>
#include <arch/cpu.h>
#include <arch/cpuid.h>
#include <arch/irqflags.h>
#include <arch/lapic.h>
#include <arch/msr.h>
#include <arch/paging.h>
#include <arch/percpu.h>
#include <arch/segments.h>
#include <arch/smp.h>
#include <arch/trap.h>
#include <core/boot.h>
#include <core/irq.h>
#include <core/klog.h>
#include <core/panic.h>
#include <core/preempt.h>
#include <core/printk.h>
#include <core/time.h>
#include <lib/cmdline.h>
#include <lib/string.h>
#include <mm/pmm.h>
#include <mm/vmalloc.h>
#include <mm/vmm.h>
#include <proc/process.h>
#include <sched/sched.h>

#define STARTUP_PAGES        4u
#define INIT_DELAY_US        10000u /* INIT, then the startup IPIs: the SDM's sequence */
#define SIPI_DELAY_US        200u
#define ONLINE_WAIT_MS       200u
#define CALL_TIMEOUT_MS      1000u
#define SHOOTDOWN_TIMEOUT_MS 1000u
#define STOP_WAIT_MS         100u
#define XAPIC_BROADCAST      0xFFu /* xAPIC destination "every CPU": no CPU has this ID */

extern const u8 ap_start[], ap_start_data[], ap_start_end[]; /* ap_start.asm */

__noreturn void ap_entry(u32 cpu);

static u32 ncpus = 1; /* online, numbered 0 to ncpus - 1 */
static u32 apic_ids[CPU_MAX];

/* What every started CPU copies from the boot CPU. */
static struct {
    u64 cr0, cr4, pat;
} boot_cpu;

/* The CPU being started, and what it reports back. */
static struct {
    uptr ist[IST_COUNT];
    const char *error; /* why it stopped short of coming online */
    bool online;
} starting;

struct call {
    void (*fn)(void *);
    void *arg;
    bool pending; /* posted, not yet run */
};

static struct call calls[CPU_MAX];
static bool calls_out; /* a caller's calls are posted: one caller at a time */
static u32 parked;     /* CPUs stopped by smp_park() */

static_assert(CPU_MAX <= 32, "a shootdown's waiting set is a u32");

/* Each CPU's shootdown in progress: the range, and the CPUs yet to flush it (bit n: CPU n). */
static struct {
    uptr start;
    usize pages;
    u32 waiting;
} shootdowns[CPU_MAX];

u32 smp_cpus(void)
{
    return ncpus;
}

u32 smp_apic_id(u32 cpu)
{
    return apic_ids[cpu];
}

/* --- on the started CPU ----------------------------------------------------- */

static __noreturn void ap_fail(const char *why)
{
    __atomic_store_n(&starting.error, why, __ATOMIC_RELEASE);
    cpu_halt_forever();
}

/*
 * The first C code of a started CPU, on its own stack and still on the
 * startup page tables (ap_start.asm). It sets itself up as the boot CPU
 * is set up, comes online, and becomes its idle task, whose stack it is on.
 */
__noreturn void ap_entry(u32 cpu)
{
    const char *why;

    percpu_init(cpu); /* first, as on the boot CPU: spinlocks read the CPU's id through GS */
    gdt_init(starting.ist);
    idt_load();
    why = cpu_missing_feature();
    if (why)
        ap_fail(why);
    write_cr3(vmm_kernel_space()->pml4_phys);
    if (cpu_features()->pat)
        wrmsr(MSR_PAT, boot_cpu.pat);
    write_cr0(boot_cpu.cr0); /* caching on, too: INIT left CR0.CD set */
    write_cr4(boot_cpu.cr4);
    syscall_init();
    why = lapic_init_ap();
    if (why)
        ap_fail(why);
    time_start_ap_tick();
    __atomic_store_n(&starting.online, true, __ATOMIC_RELEASE);
    sched_idle_run(); /* tasks come with reschedule IPIs */
}

/* --- starting them ---------------------------------------------------------- */

/* "cpus=N": a number from 1 (at most CPU_MAX); 0 if it is not one. */
static u32 parse_cpus(const char *s)
{
    u32 n = 0;

    for (; *s >= '0' && *s <= '9'; s++)
        n = MIN(n * 10 + (u32)(*s - '0'), CPU_MAX);
    return *s ? 0 : n;
}

static void call_interrupt(struct trap_frame *frame, void *ctx);
static void tlb_interrupt(struct trap_frame *frame, void *ctx);
static void resched_interrupt(struct trap_frame *frame, void *ctx);

/*
 * Copies the startup code below 1 MiB and builds its page tables. Returns
 * their physical address, or 0 without four free pages there.
 */
static u64 prepare_startup(void)
{
    u64 low = pmm_low_area(STARTUP_PAGES * PAGE_SIZE_4K);

    if (!low)
        return 0;
    u8 *code = phys_to_virt(low);
    u64 *pml4 = phys_to_virt(low + PAGE_SIZE_4K);
    u64 *pdpt = phys_to_virt(low + 2 * PAGE_SIZE_4K);
    u64 *pd = phys_to_virt(low + 3 * PAGE_SIZE_4K);
    const u64 *kernel = phys_to_virt(vmm_kernel_space()->pml4_phys);
    struct ap_start_data *data = (void *)(code + (ap_start_data - ap_start));

    BUG_ON((usize)(ap_start_end - ap_start) > PAGE_SIZE_4K);
    memcpy(code, ap_start, (usize)(ap_start_end - ap_start));
    memset(pml4, 0, 3 * PAGE_SIZE_4K);
    pd[0] = PTE_PRESENT | PTE_WRITE | PTE_HUGE; /* 0-2 MiB at their own address */
    pdpt[0] = virt_to_phys_hhdm(pd) | PTE_PRESENT | PTE_WRITE;
    pml4[0] = virt_to_phys_hhdm(pdpt) | PTE_PRESENT | PTE_WRITE;
    memcpy(&pml4[PT_ENTRIES / 2], &kernel[PT_ENTRIES / 2], PT_ENTRIES / 2 * sizeof(u64));
    data->cr3 = virt_to_phys_hhdm(pml4);
    data->entry = (u64)(uptr)ap_entry;

    boot_cpu.cr0 = read_cr0();
    boot_cpu.cr4 = read_cr4();
    boot_cpu.pat = cpu_features()->pat ? rdmsr(MSR_PAT) : 0;
    BUG_ON(irq_register_local(VEC_SMP_CALL, call_interrupt, NULL) != 0);
    BUG_ON(irq_register_local(VEC_TLB_FLUSH, tlb_interrupt, NULL) != 0);
    BUG_ON(irq_register_local(VEC_RESCHEDULE, resched_interrupt, NULL) != 0);
    return low;
}

static void free_stacks(struct task *idle, void *const ist[IST_COUNT])
{
    if (idle)
        sched_idle_task_free(idle);
    for (int i = 0; i < IST_COUNT; i++)
        vfree(ist[i]);
}

/*
 * Starts the CPU with this APIC ID as CPU number ncpus, through the
 * startup code at `page`. Returns once it is online, or once it is named
 * and halted for good.
 */
static void start_cpu(u32 apic, u64 page)
{
    struct ap_start_data *data = phys_to_virt(page + (u64)(ap_start_data - ap_start));
    struct task *idle = sched_idle_task_alloc(ncpus); /* its stack is the CPU's */
    void *ist[IST_COUNT] = {0};
    bool have_stacks = idle != NULL;

    for (int i = 0; i < IST_COUNT; i++) {
        ist[i] = vmalloc(IST_STACK_SIZE);
        have_stacks &= ist[i] != NULL;
    }
    if (!have_stacks) {
        free_stacks(idle, ist);
        pr_warn("CPU with APIC ID %u: no memory for its stacks; left halted\n", apic);
        return;
    }
    starting.error = NULL;
    starting.online = false;
    for (int i = 0; i < IST_COUNT; i++)
        starting.ist[i] = (uptr)ist[i] + IST_STACK_SIZE;
    data->stack = idle->kstack_top;
    data->cpu = ncpus;

    lapic_send_init(apic);
    tsc_delay_us(INIT_DELAY_US);
    lapic_send_startup(apic, (u8)(page >> 12));
    tsc_delay_us(SIPI_DELAY_US);
    lapic_send_startup(apic, (u8)(page >> 12)); /* ignored by a CPU the first one started */

    u64 start = rdtsc();
    const char *error;
    bool online;

    for (;;) {
        online = __atomic_load_n(&starting.online, __ATOMIC_ACQUIRE);
        error = __atomic_load_n(&starting.error, __ATOMIC_ACQUIRE);
        if (online || error || rdtsc() - start >= tsc_khz() * ONLINE_WAIT_MS)
            break;
        cpu_pause();
    }
    if (online) {
        apic_ids[ncpus] = apic;
        __atomic_store_n(&ncpus, ncpus + 1, __ATOMIC_RELEASE);
        return;
    }
    /* Back to waiting for a startup IPI: it must not run on later, in the reused page. */
    lapic_send_init(apic);
    tsc_delay_us(INIT_DELAY_US);
    free_stacks(idle, ist);
    pr_warn("CPU with APIC ID %u %s; left halted\n", apic,
            error ? error : "did not come online within 200 ms");
}

/* True for the APIC ID of a CPU to start: not online yet, and addressable. */
static bool should_start(u32 apic)
{
    for (u32 cpu = 0; cpu < ncpus; cpu++)
        if (apic_ids[cpu] == apic)
            return false; /* the boot CPU, or listed twice */
    if (!lapic_x2apic_mode() && apic >= XAPIC_BROADCAST) {
        pr_warn("CPU with APIC ID %u needs x2APIC mode; left halted\n", apic);
        return false;
    }
    return true;
}

/* Starts the CPUs the MADT lists, in its order, until `limit` are online. */
static void start_listed(const struct acpi_madt_info *madt, u32 limit)
{
    u64 page = prepare_startup();

    if (!page) {
        pr_warn("no 16 KiB free below 1 MiB for the startup code\n");
        return;
    }
    for (u32 i = 0; i < MIN(madt->ncpus, ACPI_MAX_CPUS) && ncpus < limit; i++)
        if (should_start(madt->cpu_apic_ids[i]))
            start_cpu(madt->cpu_apic_ids[i], page);
}

void smp_init(void)
{
    const struct acpi_madt_info *madt = acpi_madt();
    u32 listed = madt ? MAX(madt->ncpus, 1u) : 1;
    u32 limit = CPU_MAX;
    bool option = false;
    char value[12];

    if (irq_mode() != IRQ_MODE_APIC) {
        pr_info("1 of %u CPU(s) online (8259 mode)\n", listed);
        return;
    }
    apic_ids[0] = lapic_id();
    if (cmdline_get(boot_info_get()->cmdline, "cpus", value, sizeof(value))) {
        u32 n = parse_cpus(value);

        if (n) {
            limit = n;
            option = true;
        } else {
            pr_warn("cpus=%s ignored: want a number from 1\n", value);
        }
    }
    if (madt && listed > 1 && limit > 1)
        start_listed(madt, limit);

    if (option && limit < listed)
        pr_info("%u of %u CPU(s) online (cpus=%u)\n", ncpus, listed, limit);
    else if (listed > CPU_MAX)
        pr_info("%u of %u CPU(s) online (CPU_MAX is %u)\n", ncpus, listed, CPU_MAX);
    else
        pr_info("%u of %u CPU(s) online\n", ncpus, listed);
}

/* --- running code on them --------------------------------------------------- */

static void call_interrupt(struct trap_frame *frame, void *ctx)
{
    struct call *c = &calls[this_cpu_id()];

    (void)frame;
    (void)ctx;
    if (__atomic_load_n(&c->pending, __ATOMIC_ACQUIRE)) {
        c->fn(c->arg);
        __atomic_store_n(&c->pending, false, __ATOMIC_RELEASE);
    }
}

static void post(u32 cpu, void (*fn)(void *), void *arg)
{
    calls[cpu].fn = fn;
    calls[cpu].arg = arg;
    __atomic_store_n(&calls[cpu].pending, true, __ATOMIC_RELEASE);
    lapic_send_ipi(apic_ids[cpu], VEC_SMP_CALL);
}

static void wait_for(u32 cpu)
{
    u64 start = rdtsc();

    while (__atomic_load_n(&calls[cpu].pending, __ATOMIC_ACQUIRE)) {
        if (rdtsc() - start > tsc_khz() * CALL_TIMEOUT_MS)
            panic("smp: CPU %u (APIC ID %u) did not run a call within %u ms", cpu, apic_ids[cpu],
                  CALL_TIMEOUT_MS);
        cpu_pause();
    }
}

/*
 * Waits for this caller's turn with interrupts on. A spinlock would keep
 * them off: then a call that shoots down could wait for this CPU, while
 * this CPU waited for that call.
 */
static void claim_calls(void)
{
    bool out = false;

    BUG_ON(!arch_irqs_enabled());
    while (!__atomic_compare_exchange_n(&calls_out, &out, true, false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED)) {
        out = false;
        cpu_pause();
    }
}

void smp_call(u32 cpu, void (*fn)(void *), void *arg)
{
    BUG_ON(cpu >= ncpus);
    claim_calls();

    irqflags_t flags = arch_irq_save();
    bool here = cpu == this_cpu_id();

    if (here)
        fn(arg);
    else
        post(cpu, fn, arg);
    arch_irq_restore(flags);
    if (!here)
        wait_for(cpu);
    __atomic_store_n(&calls_out, false, __ATOMIC_RELEASE);
}

void smp_call_all(void (*fn)(void *), void *arg)
{
    claim_calls();

    irqflags_t flags = arch_irq_save();
    u32 me = this_cpu_id();

    for (u32 cpu = 0; cpu < ncpus; cpu++)
        if (cpu != me)
            post(cpu, fn, arg);
    fn(arg);
    arch_irq_restore(flags);
    for (u32 cpu = 0; cpu < ncpus; cpu++)
        if (cpu != me)
            wait_for(cpu);
    __atomic_store_n(&calls_out, false, __ATOMIC_RELEASE);
}

static void resched_interrupt(struct trap_frame *frame, void *ctx)
{
    (void)frame;
    (void)ctx;
    set_need_resched(true); /* irq_exit_hook() switches, after the EOI */
}

void smp_send_reschedule(u32 cpu)
{
    lapic_send_ipi(apic_ids[cpu], VEC_RESCHEDULE);
}

/* --- TLB shootdowns --------------------------------------------------------- */

/* Flushes here every range another CPU is waiting for this one to flush, and says so. */
static void serve_shootdowns(void)
{
    u32 bit = 1u << this_cpu_id();

    for (u32 cpu = 0; cpu < ncpus; cpu++) {
        if (!(__atomic_load_n(&shootdowns[cpu].waiting, __ATOMIC_ACQUIRE) & bit))
            continue;
        for (usize i = 0; i < shootdowns[cpu].pages; i++)
            invlpg(shootdowns[cpu].start + i * PAGE_SIZE_4K);
        __atomic_fetch_and(&shootdowns[cpu].waiting, ~bit, __ATOMIC_RELEASE);
    }
}

static void tlb_interrupt(struct trap_frame *frame, void *ctx)
{
    (void)frame;
    (void)ctx;
    serve_shootdowns();
}

void tlb_shootdown(uptr start, usize pages)
{
    irqflags_t flags = arch_irq_save(); /* one CPU to the end: its slot is in use */
    u32 me = this_cpu_id();
    u32 online = ncpus >= 32 ? ~0u : (1u << ncpus) - 1;
    u32 others = online & ~(1u << me);

    if (others) {
        shootdowns[me].start = start;
        shootdowns[me].pages = pages;
        __atomic_store_n(&shootdowns[me].waiting, others, __ATOMIC_RELEASE);
        for (u32 cpu = 0; cpu < ncpus; cpu++)
            if (others & (1u << cpu))
                lapic_send_ipi(apic_ids[cpu], VEC_TLB_FLUSH);

        u64 begin = rdtsc();
        u32 left;

        while ((left = __atomic_load_n(&shootdowns[me].waiting, __ATOMIC_ACQUIRE)) != 0) {
            serve_shootdowns(); /* a CPU this one waits for may be waiting for this one */
            if (rdtsc() - begin > tsc_khz() * SHOOTDOWN_TIMEOUT_MS)
                panic("tlb: CPU %u has not flushed %#lx (%lu pages) within %u ms",
                      (u32)__builtin_ctz(left), start, pages, SHOOTDOWN_TIMEOUT_MS);
            cpu_pause();
        }
    }
    arch_irq_restore(flags);
}

/* --- stopping them ---------------------------------------------------------- */

/*
 * A panicking CPU finds itself by its APIC ID, not this_cpu_id(): it may be
 * one that is still starting, and an NMI can land where GS is still, or
 * already, the user's (the syscall paths' edges).
 */
void smp_stop_others(void)
{
    if (!lapic_active())
        return; /* only ever one CPU */
    u32 me = lapic_boot_id(), asked = 0;

    for (u32 cpu = 0; cpu < ncpus; cpu++)
        if (apic_ids[cpu] != me && lapic_send_nmi(apic_ids[cpu]))
            asked++;

    u64 start = rdtsc();

    while (__atomic_load_n(&parked, __ATOMIC_ACQUIRE) < asked &&
           rdtsc() - start < tsc_khz() * STOP_WAIT_MS)
        cpu_pause();
}

void smp_report_stop(void)
{
    if (!lapic_active())
        return;
    u32 me = lapic_boot_id(), cpu = 0;

    while (cpu < ncpus && apic_ids[cpu] != me)
        cpu++;
    u32 others = cpu < ncpus ? ncpus - 1 : ncpus;
    u32 stopped = __atomic_load_n(&parked, __ATOMIC_ACQUIRE);

    if (others == 0)
        return; /* one CPU: the report it always had */
    if (cpu < ncpus)
        kprintf("on CPU %u; %u of %u other CPU(s) stopped\n", cpu, stopped, others);
    else
        kprintf("on a CPU still starting (APIC ID %u); %u of %u other CPU(s) stopped\n", me,
                stopped, others);
}

__noreturn void smp_park(void)
{
    __atomic_fetch_add(&parked, 1, __ATOMIC_RELEASE);
    cpu_halt_forever(); /* in the NMI handler: no NMI gets through until an iretq */
}

static void selftest_ap_panic(void *arg)
{
    (void)arg;
    tsc_delay_us(20000); /* the boot CPU prints meanwhile */
    panic("selftest: CPU %u panics while the boot CPU prints", this_cpu_id());
}

__noreturn void smp_selftest_panic(void)
{
    if (ncpus < 2)
        panic("selftest smp-panic: no second CPU to panic on");
    post(1, selftest_ap_panic, NULL); /* not waited for: it never returns */
    for (int i = 0; i < 1000; i++) {
        kprintf("selftest: the boot CPU still prints (%d)\n", i);
        tsc_delay_us(1000);
    }
    panic("selftest smp-panic: CPU 1 did not panic");
}
