// SPDX-License-Identifier: MIT
#include <arch/cpu.h>
#include <arch/irqflags.h>
#include <core/irq.h>
#include <core/panic.h>
#include <core/preempt.h>
#include <core/spinlock.h>
#include <core/time.h>
#include <sched/sched.h>

void preempt_check_resched(void)
{
    if (need_resched() && preempt_count() == 0 && arch_irqs_enabled() && !in_irq() &&
        sched_is_running())
        sched_preempt();
}

void preempt_enable(void)
{
    percpu_dec(preempt_count);
    preempt_check_resched();
}

void might_sleep(void)
{
#ifdef CONFIG_DEBUG
    if (in_irq())
        panic("might_sleep() from an IRQ handler");
    if (preempt_count() != 0)
        panic("might_sleep() while atomic (preempt_count %u)", preempt_count());
    if (!arch_irqs_enabled())
        panic("might_sleep() with interrupts disabled");
#endif
}

static u64 spin_timeout_ms = SPINLOCK_TIMEOUT_MS;

static __noreturn void spinlock_recursion(const struct spinlock *lock)
{
    panic("spinlock '%s': recursive acquisition (would deadlock)", lock->name);
}

void spin_lock_contended(struct spinlock *lock)
{
    u32 me = this_cpu_id() + 1;
    u64 limit = spin_timeout_ms * tsc_khz(); /* TSC cycles; 0 until the TSC is calibrated */
    u64 start = rdtsc();

    for (;;) {
        u32 holder = __atomic_load_n(&lock->locked, __ATOMIC_RELAXED);
        u32 free = 0;

        if (holder == me)
            spinlock_recursion(lock);
        if (holder == 0) {
            if (__atomic_compare_exchange_n(&lock->locked, &free, me, false, __ATOMIC_ACQUIRE,
                                            __ATOMIC_RELAXED)) {
                lock->wait_cycles += rdtsc() - start; /* the lock's own: held now */
                lock->waits++;
                return;
            }
            continue;
        }
        if (limit && rdtsc() - start > limit)
            panic("spinlock '%s': CPU %u still holds it after %llu ms", lock->name, holder - 1,
                  (unsigned long long)spin_timeout_ms);
        cpu_pause();
    }
}

void spinlock_test_set_timeout_ms(u64 ms)
{
    spin_timeout_ms = ms;
}
