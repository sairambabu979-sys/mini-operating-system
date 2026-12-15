# 0010 Physical KASLR for the kernel image

- Status: accepted
- Date: 2026-12-14

## Context

Stretch goal 7 asked for KASLR for the kernel image. The kernel is linked as a
fixed-address `ET_EXEC` ELF at `KERNEL_VMA` (`0xFFFFFFFF80000000`) and loaded at
physical 1 MiB (`kernel/linker.ld`, BIOS/UEFI loaders, and early VMM
assumptions). There is no relocation/PIE support, and the boot path assumes the
linked virtual layout.

## Decision

Randomize the kernel's *physical* load base, not its virtual base:

- Both loaders pick a 2 MiB-aligned slide (seeded from `RDTSC`), constrained so
  the slid image stays within the loader's reachable/staged window.
- BIOS: stage 2 computes the ELF PT_LOAD extent, copies segments to
  `p_paddr + slide`, records the slid range in `boot_info`, and patches the
  higher-half boot PD so fixed kernel VAs map to the slid physical pages. The
  0-2 MiB page is split into 4 KiB entries when slid so low memory (notably
  `boot_info` at physical `0x1000`) stays linearly mapped.
- UEFI: the loader claims the slid range from firmware (falling back to the
  linked address if it cannot), copies segments to the slid physical pages, and
  patches a separate higher-half PD.
- The VMM records `kernel_phys_slide` from `boot_info` and uses it for
  early page-table frame addressing and kernel-image VA->PA mappings. PMM
  reserves the slid `boot_info.kernel_phys_*` range as before.

## Consequences

- The kernel image physical address is randomized on each boot (2 MiB
  granularity), while virtual addresses remain fixed.
- This is not full KASLR: the higher-half virtual base and symbol addresses are
  unchanged, and the entropy source is weak (`RDTSC`). Virtual-base
  randomization would require a relocatable/PIE kernel image, loader relocation
  handling, and updates to link/boot/VMM assumptions.
- No `boot_info` layout change was needed (version remains 5); loaders still
  report the actual loaded physical range.
