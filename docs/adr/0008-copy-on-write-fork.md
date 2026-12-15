# 0008 Copy-on-write fork

- Status: accepted
- Date: 2026-12-14

## Context

`spawn()` created every process fresh; duplicating an existing process
by forking needs the user pages shared until written.

## Decision

`fork()` shares the address spaces: writable pages are marked
read-only with the software `PTE_SW_COW` bit in both spaces and the PMM
keeps a reference per frame; the next write to a COW page gives the
writer a private copy. Read-only pages (text, rodata) are shared with
no copying. Open fds, the FPU state and the trap frame are copied.

## Consequences

- Refcounts on PMM frames (`pmm_page_ref`/`pmm_page_unref`) must free a
  frame at the last unref; `pmm_free_page()` refuses a frame with more
  than one reference.
- The per-CPU run queues remain deferred: measured `sched_lock` waits are
  ~10% of context switches under KVM, far below TCG.
