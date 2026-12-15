# Architecture decision records

Each record is immutable once accepted. New records are appended, numbered
in the order they were decided. The rationale for the kernel's overall
decisions also lives in `docs/PLAN.md` §2 and the design docs.

| Number | Title | Status |
|--------|-------|--------|
| [0001](0001-custom-bios-bootloader.md) | Custom two-stage BIOS bootloader | Accepted |
| [0002](0002-x86_64-and-4-level-paging.md) | x86_64 and 4-level paging | Accepted |
| [0003](0003-clang-ld-toolchain.md) | clang + lld toolchain | Accepted |
| [0004](0004-kernel-in-the-higher-half.md) | Kernel in the higher half | Accepted |
| [0005](0005-preemptible-kernel.md) | Preemptible kernel | Accepted |
| [0006](0006-syscall-sysret-with-iretq-fallback.md) | syscall/sysret with the iretq fallback | Accepted |
| [0007](0007-initrd-instead-of-embedding-programs.md) | initrd, not an embedded program list | Accepted |
| [0008](0008-copy-on-write-fork.md) | Copy-on-write fork | Accepted |
| [0009](0009-one-run-queue-scheduler.md) | One run queue after SMP | Accepted |
| [0010](0010-physical-kaslr-for-the-kernel-image.md) | Physical KASLR for the kernel image | Accepted |
