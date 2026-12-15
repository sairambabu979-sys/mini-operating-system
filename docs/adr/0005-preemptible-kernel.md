# 0005 Preemptible kernel

- Status: accepted
- Date: 2026-12-14

## Context

The scheduler must preempt busy kernel threads, and every critical
section must still be atomic.

## Decision

The kernel is preemptible in task context: a per-CPU counter, preemption
allowed only at counter 0. Locks are spinlocks taken with
`spin_lock_irqsave`, so an interrupt cannot arrive while one is held.

## Consequences

- A lock holder is never cut short mid-critical-section.
- Code that may sleep (`sleep_ms()`, `wait_event()`) calls
  `might_sleep()` in debug builds: task context, preemption enabled,
  interrupts on, or it panics.
- SMP added lock-free per-CPU state and per-CPU spinlock holders.
