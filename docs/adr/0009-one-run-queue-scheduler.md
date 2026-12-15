# 0009 One run queue after SMP

- Status: accepted
- Date: 2026-12-14

## Context

SMP needs per-CPU run queues and lock-free per-CPU state, or the one
global queue serializes wakeups and loses work.

## Decision

Implemented per-CPU state (GS-based, spinlocks are lock-free), but kept
one run queue under one lock; CPUs are chosen by IPI. The design's
benchmarks showed `sched_lock` contention is real but far below TCG:
about 9.6% of context switches waited on it, at ~3.8 µs each.

## Consequences

- Simpler; measured SMP overhead is acceptable.
- Per-CPU run queues are deferred; revisit if measurements change.
