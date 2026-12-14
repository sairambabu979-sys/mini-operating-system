// SPDX-License-Identifier: MIT
#include <arch/msr.h>
#include <arch/percpu.h>

struct percpu cpus[CPU_MAX];

void percpu_init(u32 cpu)
{
    /*
     * The null selector first: on Intel, loading one clears the base, so
     * it must not come after (gdt_init() leaves GS alone for this reason).
     */
    __asm__ volatile("movw %w0, %%gs" : : "r"(0) : "memory");
    cpus[cpu].id = cpu;
    wrmsr(MSR_GS_BASE, (u64)(uptr)&cpus[cpu]);
    wrmsr(MSR_KERNEL_GS_BASE, 0); /* the user's GS base, until swapgs */
}
