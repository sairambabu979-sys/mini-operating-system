# 0002 x86_64 and 4-level paging

- Status: accepted
- Date: 2026-12-14

## Context

The target is a modern x86_64 machine, and the plan called for 4-level
page tables with W^X, NX and guard pages.

## Decision

x86_64 with 4-level paging; user and kernel addresses in the same 47-bit
canonical space; NX, write protection, user/supervisor and execute-only
enforcement everywhere.

## Consequences

- No i386 fallback; no 32-bit mode except the one-step real → long-mode
  transition in stage 2.
- Higher-half kernel addresses so `-mcmodel=kernel` works.
- KASLR remains open (stretch goal 7); the kernel image's placement is
  fixed today.
