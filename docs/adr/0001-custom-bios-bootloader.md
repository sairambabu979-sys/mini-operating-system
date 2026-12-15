# 0001 Custom two-stage BIOS bootloader

- Status: accepted
- Date: 2026-12-14

## Context

The project requires booting without GRUB, Limine or any other third-party
bootloader, on a machine whose only firmware we control, and with the
loader able to run in real mode and switch to long mode itself.

## Decision

We write our own two-stage BIOS loader: stage 1 (MBR) loads stage 2,
which enables A20, enters long mode, scans memory, stages the kernel and
initrd images, and jumps to the ELF entry.

## Consequences

- No external dependency; the image is self-contained.
- Stage 2 must be small and use only real-mode/16-bit-safe instructions.
- Real hardware quirks (A20, INT 13h chunking, firmware quirks) are handled
  and tested in QEMU; a real PC has not been run yet.
