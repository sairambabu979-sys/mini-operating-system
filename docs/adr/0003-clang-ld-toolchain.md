# 0003 clang + lld toolchain

- Status: accepted
- Date: 2026-12-14

## Context

No cross gcc is available and the project must build on both Linux CI and
macOS locally.

## Decision

C17 compiled with clang; the final link with lld
(`ld.lld`, `lld-link` for the UEFI loader). Assembly with nasm.

## Consequences

- Formatting (clang-format) and linting (clang-tidy) come from clang's
  tools; both must be installed.
- The Makefile refuses builds that would let red-zone or vector
  registers into kernel code, and CI checks the kernel binary.
