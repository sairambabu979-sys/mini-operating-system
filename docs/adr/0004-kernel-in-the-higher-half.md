# 0004 Kernel in the higher half

- Status: accepted
- Date: 2026-12-14

## Context

The kernel needs its own address space, with the bootloader's identity
map gone, and code may assume addresses far from the loader's.

## Decision

The kernel is linked at `KERNEL_VMA = 0xFFFFFFFF80000000` and its
sections get their own page tables; physical 0-1 GiB stays available
through the direct map.

## Consequences

- `-mcmodel=kernel` is required.
- The kernel image's frames are reserved by the PMM from
  `boot_info->kernel_phys_start/end`, and mapped read-only in the direct
  map.
- KASLR for the kernel image is still open (stretch goal 7).
