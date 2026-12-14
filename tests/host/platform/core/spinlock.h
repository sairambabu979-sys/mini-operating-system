/* SPDX-License-Identifier: MIT */
/*
 * Spinlocks for kernel code compiled into the host tests: one thread, so
 * nothing to wait for. Taking a lock its holder already holds still traps,
 * as it panics in the kernel.
 */
#ifndef MINIOS_CORE_SPINLOCK_H
#define MINIOS_CORE_SPINLOCK_H

#include <arch/irqflags.h>
#include <types.h>

struct spinlock {
    bool locked;
    const char *name;
};

#define SPINLOCK_INIT(lock_name)                                                                   \
    {                                                                                              \
        .locked = false, .name = (lock_name)                                                       \
    }

static inline irqflags_t spin_lock_irqsave(struct spinlock *lock)
{
    if (lock->locked)
        __builtin_trap();
    lock->locked = true;
    return arch_irq_save();
}

static inline void spin_unlock_irqrestore(struct spinlock *lock, irqflags_t flags)
{
    lock->locked = false;
    arch_irq_restore(flags);
}

#endif /* MINIOS_CORE_SPINLOCK_H */
