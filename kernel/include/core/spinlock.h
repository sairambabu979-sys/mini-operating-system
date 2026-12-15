/* SPDX-License-Identifier: MIT */
/*
 * Spinlocks.
 *
 * Always IRQ-saving: any lock may be shared with an interrupt handler, and
 * a handler that interrupts the holder of the lock it wants would spin
 * forever. Taking a lock also disables preemption.
 *
 * A held lock records its holder's CPU. A CPU that wants a lock it already
 * holds would wait for itself for ever, so that panics as recursion. A lock
 * another CPU holds is waited for, and one waited on for
 * SPINLOCK_TIMEOUT_MS panics too, naming the lock and its holder: locks are
 * held for microseconds, so that is a deadlock, and it ends in a message.
 */
#ifndef MINIOS_CORE_SPINLOCK_H
#define MINIOS_CORE_SPINLOCK_H

#include <arch/irqflags.h>
#include <arch/percpu.h>
#include <compiler.h>
#include <core/preempt.h>
#include <types.h>

#define SPINLOCK_TIMEOUT_MS 2000

struct spinlock {
    volatile u32 locked; /* 0 when free, else the holder's CPU id + 1 */
    const char *name;
    u64 wait_cycles; /* TSC spent waiting for it, all told (the benchmarks) */
    u32 waits;       /* acquisitions that had to wait */
};

#define SPINLOCK_INIT(lock_name)                                                                   \
    {                                                                                              \
        .locked = 0, .name = (lock_name)                                                           \
    }

/* Waits for a lock another CPU holds; panics if this CPU holds it. */
void spin_lock_contended(struct spinlock *lock);

/* Test hook: how long spin_lock_contended() waits before it panics. */
void spinlock_test_set_timeout_ms(u64 ms);

static __always_inline void spin_acquire(struct spinlock *lock)
{
    u32 free = 0;

    if (!__atomic_compare_exchange_n(&lock->locked, &free, this_cpu_id() + 1, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        spin_lock_contended(lock);
}

static inline __must_check irqflags_t spin_lock_irqsave(struct spinlock *lock)
{
    irqflags_t flags = arch_irq_save();

    preempt_disable();
    spin_acquire(lock);
    return flags;
}

static inline void spin_unlock_irqrestore(struct spinlock *lock, irqflags_t flags)
{
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
    preempt_enable_no_resched();
    arch_irq_restore(flags);
    preempt_check_resched(); /* only now can a pending reschedule happen */
}

/*
 * Raw variants for the scheduler, which hands a held lock across a context
 * switch: no IRQ state is saved or restored, and unlocking never
 * reschedules. Callers manage interrupts themselves.
 */
static inline void spin_lock_raw(struct spinlock *lock)
{
    preempt_disable();
    spin_acquire(lock);
}

static inline void spin_unlock_raw(struct spinlock *lock)
{
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
    preempt_enable_no_resched();
}

static inline bool spin_is_locked(const struct spinlock *lock)
{
    return __atomic_load_n(&lock->locked, __ATOMIC_RELAXED) != 0;
}

#endif /* MINIOS_CORE_SPINLOCK_H */
