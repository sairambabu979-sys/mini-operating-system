/* SPDX-License-Identifier: MIT */
/*
 * Preemption control, per CPU.
 *
 * preempt_count() > 0 means the current context must not be switched away
 * from involuntarily: it holds a spinlock or explicitly disabled
 * preemption. The timer only preempts at count 0.
 */
#ifndef MINIOS_CORE_PREEMPT_H
#define MINIOS_CORE_PREEMPT_H

#include <arch/percpu.h>
#include <compiler.h>
#include <types.h>

static __always_inline u32 preempt_count(void)
{
    u32 n;

    percpu_read_u32(preempt_count, n);
    return n;
}

static __always_inline void preempt_disable(void)
{
    percpu_inc(preempt_count);
}

/*
 * Set when this CPU should switch tasks: the running task's slice is used
 * up, or a task that outranks it woke.
 */
static __always_inline bool need_resched(void)
{
    bool v;

    __asm__ volatile("movb %%gs:%c1, %0" : "=q"(v) : "i"(PERCPU_OFF(need_resched)));
    return v;
}

static __always_inline void set_need_resched(bool v)
{
    __asm__ volatile("movb %0, %%gs:%c1" : : "q"(v), "i"(PERCPU_OFF(need_resched)) : "memory");
}

/* Reschedules if one is pending and the context allows it. */
void preempt_check_resched(void);

/* Re-enables preemption; reschedules now if the timer asked for it. */
void preempt_enable(void);

/*
 * Asserts that the caller may block: task context, preemption enabled,
 * interrupts on. Debug builds panic otherwise; release builds do nothing.
 * Call it at the top of anything that schedules the caller away.
 */
void might_sleep(void);

/* Like preempt_enable(), but never reschedules (used while switching). */
static __always_inline void preempt_enable_no_resched(void)
{
    percpu_dec(preempt_count);
}

#endif /* MINIOS_CORE_PREEMPT_H */
