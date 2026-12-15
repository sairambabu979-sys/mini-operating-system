# 0006 syscall/sysret with the iretq fallback

- Status: accepted
- Date: 2026-12-14

## Context

The fastest path for a ring-3 syscall is `syscall` then `sysret`; the
non-canonical RCX hazard must be handled.

## Decision

The fast path is `syscall`/`sysret`; the fallback, on a non-canonical
RCX, leaves the trap frame and returns through `iretq`.

## Consequences

- Syscall entry is validated and the argument pointers checked
  (`-EFAULT`).
- `fork()` and `exec()` need the trap frame itself, so their dispatch is
  special-cased while the table keeps them NULL.
