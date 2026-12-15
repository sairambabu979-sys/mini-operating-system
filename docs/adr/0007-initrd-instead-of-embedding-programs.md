# 0007 initrd instead of embedding programs

- Status: accepted
- Date: 2026-12-14

## Context

Embedding every user program in the kernel image wastes space and makes
the kernel binary the single source of truth.

## Decision

A ustar initrd is built separately, carried by both loaders, reserved by
the PMM, read-only. Programs open files by path.

## Consequences

- The kernel image shrinks a lot.
- There is no VFS layer; one read-only file system needs none.
- Programs that read the initrd files themselves.
