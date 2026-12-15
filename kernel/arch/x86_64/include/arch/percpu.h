/* SPDX-License-Identifier: MIT */
/*
 * Per-CPU data, reached through GS in kernel mode: each CPU's GS_BASE
 * points at its own entry of cpus[].
 *
 * The syscall entry needs a kernel stack before it may touch any memory
 * through RSP, and GS (after swapgs) is the only register it can use to
 * find one.
 *
 * A task can be preempted, and with more CPUs moved to another one,
 * between any two instructions. The accessors here are one %gs-relative
 * instruction each, so they act on the CPU that runs them. The rest of the
 * struct is used with interrupts off.
 */
#ifndef MINIOS_ARCH_PERCPU_H
#define MINIOS_ARCH_PERCPU_H

#include <compiler.h>
#include <types.h>

#define CPU_MAX 32

struct task;

struct percpu {
    u64 kernel_rsp;       /* top of the current task's kernel stack */
    u64 user_rsp;         /* scratch: user RSP during syscall entry */
    struct task *current; /* the task running here: task_current() */
    struct task *idle;    /* this CPU's idle task */
    u32 id;               /* index in cpus[]; 0 is the boot CPU */
    u32 preempt_count;    /* see <core/preempt.h> */
    u32 irq_depth;        /* interrupt handlers running on this CPU */
    u32 ticks;            /* this CPU's timer interrupts; wraps after 49 days */
    bool need_resched;    /* see <core/preempt.h> */
};

extern struct percpu cpus[CPU_MAX];

/* Points GS at cpus[cpu]: the first thing a CPU does, before it takes any lock. */
void percpu_init(u32 cpu);

#define PERCPU_OFF(field) __builtin_offsetof(struct percpu, field)

/* For the u32 fields. */
#define percpu_read_u32(field, out)                                                                \
    __asm__ volatile("movl %%gs:%c1, %0" : "=r"(out) : "i"(PERCPU_OFF(field)))
#define percpu_inc(field) __asm__ volatile("incl %%gs:%c0" : : "i"(PERCPU_OFF(field)) : "memory")
/* For the pointer fields. */
#define percpu_read_ptr(field, out)                                                                \
    __asm__ volatile("movq %%gs:%c1, %0" : "=r"(out) : "i"(PERCPU_OFF(field)))
#define percpu_write_ptr(field, value)                                                             \
    __asm__ volatile("movq %0, %%gs:%c1" : : "r"(value), "i"(PERCPU_OFF(field)) : "memory")
#define percpu_dec(field) __asm__ volatile("decl %%gs:%c0" : : "i"(PERCPU_OFF(field)) : "memory")

static __always_inline u32 this_cpu_id(void)
{
    u32 id;

    percpu_read_u32(id, id);
    return id;
}

#endif /* MINIOS_ARCH_PERCPU_H */
