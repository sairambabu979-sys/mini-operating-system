/* SPDX-License-Identifier: MIT */
/*
 * The other CPUs (docs/design/smp.md): starting them, running code on
 * them, and stopping them for a panic.
 *
 * CPU 0 is the boot CPU. smp_init() starts each other CPU the MADT lists,
 * one at a time, and numbers them 1, 2, ... as they come online. Until the
 * scheduler uses them (part 4 of the design), a started CPU takes its own
 * timer tick and IPIs and halts in between; it runs no task.
 */
#ifndef MINIOS_ARCH_SMP_H
#define MINIOS_ARCH_SMP_H

#include <compiler.h>
#include <types.h>

/* The data block of the startup code (ap_start.asm), filled in for each CPU. */
struct ap_start_data {
    u64 cr3;   /* the startup page tables: below 4 GiB, as real mode loads CR3 */
    u64 stack; /* top of the CPU's kernel stack */
    u64 entry; /* ap_entry() */
    u64 cpu;   /* the CPU's number: ap_entry()'s argument */
};

/*
 * Starts every other CPU the MADT lists, up to "cpus=N" and CPU_MAX, on
 * the APIC path only. A CPU that does not come online is named and left
 * halted; the others still start. Call once the boot CPU's control
 * registers and MSRs are final and the tick is calibrated.
 */
void smp_init(void);

/* CPUs online, the boot CPU included: they are numbered 0 to smp_cpus() - 1. */
u32 smp_cpus(void);

/* The local APIC ID of an online CPU. */
u32 smp_apic_id(u32 cpu);

/* Has another online CPU reschedule, at its interrupt's exit (the scheduler's wakeups). */
void smp_send_reschedule(u32 cpu);

/*
 * Runs fn(arg) on `cpu`, from an IPI's handler there, and returns once it
 * has. fn runs with interrupts off, on this CPU too. One caller at a time:
 * a caller waits with interrupts on, for its turn and for its call, so
 * that this CPU still answers other CPUs meanwhile. Call with interrupts
 * on. Panics if the CPU has not run it within a second.
 */
void smp_call(u32 cpu, void (*fn)(void *), void *arg);

/* The same on every online CPU at once, this one included; returns once all have run it. */
void smp_call_all(void (*fn)(void *), void *arg);

/*
 * After this CPU has unmapped kernel pages [start, start + pages * 4 KiB)
 * and flushed them from its own TLB: has every other online CPU flush them
 * too, and returns once all have. Kernel mappings are global, so they
 * survive a CR3 load on every CPU that used them; only after this may the
 * frames or the range be reused. Two rules keep it from deadlocking: hold
 * no spinlock, since a CPU spinning for it with interrupts off could never
 * flush; and the wait itself flushes what other CPUs ask of this one, so
 * two CPUs shooting down at once, interrupts off, both finish. Panics if
 * a CPU has not flushed within a second.
 */
void tlb_shootdown(uptr start, usize pages);

/*
 * For panic(): NMIs every other online CPU, then waits up to 100 ms for
 * them to stop. Takes no lock and reads no per-CPU data, so it works from
 * any context.
 */
void smp_stop_others(void);

/* For panic(), after its banner: the CPU that panicked and the others stopped. Nothing with one CPU. */
void smp_report_stop(void);

/* For the NMI handler: stops this CPU for good, for another CPU's panic. */
__noreturn void smp_park(void);

/* selftest=smp-panic: CPU 1 panics while this one prints. The panic must stop this one. */
__noreturn void smp_selftest_panic(void);

#endif /* MINIOS_ARCH_SMP_H */
