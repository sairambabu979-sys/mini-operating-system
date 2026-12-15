// SPDX-License-Identifier: MIT
/*
 * Exception and interrupt dispatch.
 *
 * Policy (docs/PLAN.md §5.3):
 *   - kernel-mode fault at an exception-table address: resume at the fixup
 *   - #BP: report and continue (a breakpoint is not an error)
 *   - NMI: report and continue; stop for good during another CPU's panic
 *   - anything else in kernel mode: panic with a full decode
 *   - user mode: kill the process (process_kill_on_fault); #MC panics
 */
#define pr_fmt(fmt) "traps: " fmt

#include <arch/cpu.h>
#include <arch/cpuid.h>
#include <arch/extable.h>
#include <arch/io.h>
#include <arch/paging.h>
#include <arch/percpu.h>
#include <arch/setjmp.h>
#include <arch/smp.h>
#include <arch/trap.h>
#include <core/irq.h>
#include <core/klog.h>
#include <core/panic.h>
#include <mm/vmm.h>
#include <proc/process.h>
#include <sched/sched.h>

static const char *const exception_names[VEC_FIRST_IRQ] = {
    [VEC_DIVIDE_ERROR] = "#DE divide error",
    [VEC_DEBUG] = "#DB debug",
    [VEC_NMI] = "NMI",
    [VEC_BREAKPOINT] = "#BP breakpoint",
    [VEC_OVERFLOW] = "#OF overflow",
    [VEC_BOUND_RANGE] = "#BR bound range exceeded",
    [VEC_INVALID_OPCODE] = "#UD invalid opcode",
    [VEC_DEVICE_NOT_AVAILABLE] = "#NM device not available",
    [VEC_DOUBLE_FAULT] = "#DF double fault",
    [VEC_INVALID_TSS] = "#TS invalid TSS",
    [VEC_SEGMENT_NOT_PRESENT] = "#NP segment not present",
    [VEC_STACK_FAULT] = "#SS stack-segment fault",
    [VEC_GENERAL_PROTECTION] = "#GP general protection",
    [VEC_PAGE_FAULT] = "#PF page fault",
    [VEC_X87_FP] = "#MF x87 floating-point",
    [VEC_ALIGNMENT_CHECK] = "#AC alignment check",
    [VEC_MACHINE_CHECK] = "#MC machine check",
    [VEC_SIMD_FP] = "#XM SIMD floating-point",
    [VEC_VIRTUALIZATION] = "#VE virtualization",
    [VEC_CONTROL_PROTECTION] = "#CP control protection",
    [VEC_HYPERVISOR_INJECTION] = "#HV hypervisor injection",
    [VEC_VMM_COMMUNICATION] = "#VC VMM communication",
    [VEC_SECURITY] = "#SX security",
};

const char *trap_name(u64 vector)
{
    if (vector < VEC_FIRST_IRQ)
        return exception_names[vector] ? exception_names[vector] : "reserved exception";
    return "external interrupt";
}

#define CMOS_INDEX_PORT  0x70
#define CMOS_NMI_DISABLE 0x80

static struct trap_expectation *expectation;
static u64 breakpoint_count;
static u64 ac_entries;
static volatile u64 nmi_count, nmi_reported, nmi_last_rip;

void trap_expect(struct trap_expectation *e, u64 vector, struct kjmp_buf *resume)
{
    *e = (struct trap_expectation){
        .armed = true, .owner = task_current(), .vector = vector, .resume = resume};
    expectation = e;
}

void trap_expect_clear(void)
{
    expectation = NULL;
}

/* Vectors that are traps: the saved RIP already points past the instruction. */
static bool vector_is_trap(u64 vector)
{
    return vector == VEC_BREAKPOINT || vector == VEC_OVERFLOW || vector == VEC_DEBUG;
}

/* Returns true if a test was expecting this trap and execution can resume. */
static bool handle_expected(struct trap_frame *f)
{
    struct trap_expectation *e = expectation;

    if (!e || !e->armed || e->vector != f->vector || e->owner != task_current())
        return false;

    e->armed = false;
    e->hit = true;
    e->error_code = f->error_code;
    e->cr2 = read_cr2();
    e->handler_rsp = read_rsp();
    e->handler_rflags = read_rflags();

    uptr fixup = extable_find(f->rip);

    if (fixup) {
        f->rip = fixup;
        return true;
    }
    if (e->resume)
        klongjmp(e->resume, 1);
    if (vector_is_trap(f->vector))
        return true;
    panic_trap(f, "expected trap fired with no way to resume");
}

/*
 * A write to a copy-on-write page gets its writer a private copy and the
 * instruction retries. The copy may come from user mode or from a
 * copy_to_user() inside a syscall; either way the page is the current
 * process's own user memory, and a kernel-mode fault that was an actual
 * SMAP violation still faults after the copy and takes the normal path.
 */
static bool handle_cow_fault(struct trap_frame *f)
{
    /*
     * Check the vector and the fault bits before task_current(): the #GP
     * from a bad iretq reaches this handler with the *user* GS still
     * loaded (enter_user's swapgs has run, iret_fault has not), and a
     * per-CPU read there would fault inside the fault handler.
     */
    if (f->vector != VEC_PAGE_FAULT || !(f->error_code & PF_WRITE) || !(f->error_code & PF_PRESENT))
        return false;
    struct task *t = task_current();
    uptr cr2;

    if (!t->as)
        return false;
    cr2 = read_cr2();
    if (cr2 >= KERNEL_HALF)
        return false;
    return vmm_cow_fault(t->as, cr2) == 0;
}

static void handle_exception(struct trap_frame *f)
{
    if (handle_expected(f))
        return;
    if (handle_cow_fault(f))
        return;

    /* A process's fault is the process's problem: it dies, the kernel does not. */
    if (trap_from_user(f) && f->vector != VEC_NMI && f->vector != VEC_MACHINE_CHECK)
        process_kill_on_fault(f);

    switch (f->vector) {
    case VEC_BREAKPOINT:
        breakpoint_count++;
        pr_info("breakpoint at %#llx\n", (unsigned long long)(f->rip - 1));
        return;
    case VEC_NMI:
        if (panic_on_other_cpu())
            smp_park(); /* that CPU's NMI: its panic must be the only output */
        /*
         * NMIs ignore IF: the interrupted code may hold any lock, the
         * console's included, so printing here would deadlock (or, with
         * recursion detection, panic). Count it; the next maskable
         * interrupt, which cannot arrive while a lock is held, reports it.
         */
        nmi_last_rip = f->rip;
        __atomic_fetch_add(&nmi_count, 1, __ATOMIC_RELAXED);
        return;
    default:
        break;
    }

    if (!trap_from_user(f)) {
        uptr fixup = extable_find(f->rip);

        if (fixup) {
            f->rip = fixup;
            return;
        }
    }
    panic_trap(f, "unhandled exception");
}

void trap_dispatch(struct trap_frame *f)
{
    /*
     * Interrupt delivery clears NT and TF but not AC, and AC in ring 0 means
     * SMAP is off: a process that sets it, or a tick landing inside a user
     * copy, would run this handler and whatever it switches to unprotected.
     * iretq restores the interrupted context's own AC from the frame.
     */
    if (read_rflags() & RFLAGS_AC) {
        ac_entries++;
        if (cpu_features()->smap)
            __asm__ volatile("clac" ::: "memory");
    }

    if (f->vector < VEC_FIRST_IRQ) {
        handle_exception(f);
        return;
    }
    irq_dispatch(f);
}

void trap_report_nmis(void)
{
    if (this_cpu_id() != 0)
        return; /* the boot CPU reports every CPU's: one count, one reporter */
    u64 n = nmi_count;

    if (n != nmi_reported) {
        pr_warn("%llu NMI(s) received, the last at %#llx\n", (unsigned long long)(n - nmi_reported),
                (unsigned long long)nmi_last_rip);
        nmi_reported = n;
    }
}

u64 trap_nmi_count(void)
{
    return nmi_count;
}

u64 trap_ac_entries(void)
{
    return ac_entries;
}

u64 trap_breakpoint_count(void)
{
    return breakpoint_count;
}

void nmi_enable(void)
{
    /* Bit 7 of the CMOS index port gates NMI; stage 2 set it before long mode. */
    outb(CMOS_INDEX_PORT, inb(CMOS_INDEX_PORT) & (u8)~CMOS_NMI_DISABLE);
}
