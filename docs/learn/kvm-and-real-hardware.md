# How minios tests itself under KVM and on a real PC

For someone who knows C but not operating systems. Read it next to the code it names.

## The problem

Every test used to boot under QEMU's **TCG**: a translator that reads each guest
instruction and runs equivalent host code. That is slow but forgiving. Timing is the
emulator's, the CPU is whatever QEMU says (`-cpu max`), and QEMU supplies helpful extra
devices. A real PC has none of that help. **KVM** sits in between: the guest's
instructions run on the host's real CPU, in the processor's virtualization mode, and
QEMU only emulates the devices. Under KVM the clocks, the TSC (the CPU's cycle counter)
and CPUID (the instruction a program asks "what CPU is this?") are real.

## 1. Running under KVM, and proving it (`tests/qemu/run_tests.py`)

`QEMU_ACCEL=kvm` makes `accel_args()` return `-accel kvm -cpu host`. If `/dev/kvm` is
missing, it exits with the reason. Plain QEMU would not fall back either, but now the
reason is printed. The proof runs inside the guest. A hypervisor sets CPUID leaf 1,
ECX bit 31, and names itself at leaf `0x40000000`: `KVMKVMKVM` or `TCGTCGTCGTCG`. The
kernel logs that name (`kernel/arch/x86_64/cpu.c`), and the first test run requires the
name of the accelerator it asked for.

KVM broke two tests, both in the tests:
- **A20.** On the first PCs, addresses past 1 MiB wrapped around to 0. A "gate" on
  address line 20 turns that off. The A20 test images first turn the gate off to show
  their method can turn it back on. KVM has no gate (memory accesses go straight
  through the real CPU), so A20 stays on. The images now say so and boot on
  (`boot/stage2.asm`).
- **gdb.** A software breakpoint is an `int3` byte written over the code. Under TCG,
  QEMU checks breakpoints as it translates, with no write. Under KVM it must write the
  byte through the guest's page tables, and before the kernel runs those don't exist.
  `hbreak` uses the CPU's debug registers instead.

## 2. How a test run ends (`kernel/drivers/qemu.c`, `kernel/core/ktest.c`)

Under QEMU, a test kernel ends the run by writing to I/O port `0xF4`, where QEMU's
`isa-debug-exit` device turns the value into QEMU's exit status. A real PC has no such
device. Reading a port nobody answers returns `0xFF` (the bus "floats high"); the device
returns 0. So `qemu_exit_present()` reads the port, but only when the hypervisor bit is
set, so a real PC's chipset is never poked. Without the device the kernel prints its
summary and halts:

```
# ktest: minios 1.8.0 (debug build), BIOS, QEMU TCG CPU version 2.5+
# ktest: PASS: 171 passed, 1 skipped, 0 failed, of 172
# ktest: done, halted (no QEMU exit device); power off to restart
```

The summary is written for a photo: version, loader and CPU, the counts, and on failure
the first failure's file, line and message. Before each test, `# 58 name` names a test
that hangs. The runner cross-checks the summary against the TAP lines (`summary_problem()`).

## 3. Reading the screen from outside (`run_tests.py`)

With no exit device and no serial port, the screen is the only output. Under the BIOS
the kernel writes text straight into video memory at physical `0xB8000`: 80×25 cells of
two bytes (character, colour). The runner asks QEMU, over its control socket (QMP), to
copy those 4000 bytes to a file (`pmemsave`), and keeps every other byte. A halted kernel
draws nothing more, so the run is over when two reads 0.25 s apart are equal and show
what they must (`halted_showing()`). Stopping at the first match missed a panic printed
just after the summary.

## 4. Tests that need QEMU's help (`kernel/drivers/i8042.c`)

The keyboard tests type through the 8042 keyboard controller's command `0xD2`: "pretend
the keyboard sent this byte". A real controller may ignore it. At start-up, with the
keyboard interrupt still off, the driver sends `0xD2` with `0x00` (no key sends that)
and reads the answer. If it isn't `0x00`, the typing tests skip with
`the 8042 does not echo command 0xd2`. The host tests check that logic against a fake
controller (`tests/host/test_i8042.c`).

## 5. The bug this found (`kernel/arch/x86_64/setjmp.asm`)

The CPU's interrupt flag (IF, in RFLAGS) says whether interrupts may arrive. An exception
handler runs with IF off, and the `iretq` that ends it restores the old RFLAGS. Some
tests provoke a fault on purpose and escape the handler with `klongjmp`, the kernel's
`longjmp`. That is a jump, not an `iretq`, so IF stayed off, and every later test ran
without interrupts. QEMU's exit came right after the last test, so nothing noticed. On
the "real PC" path the summary was drawn with interrupts off, and a check panicked.
`ksetjmp` now saves RFLAGS and `klongjmp` restores it, and the runner fails any test
that returns with IF off.

## 6. One stick, two firmwares (`tools/mkimage.py`)

A BIOS loads sector 0 (the MBR) and runs it: that is stage 1. UEFI firmware ignores that
code. It looks for a partition of type `0xEF` (an EFI system partition), formatted FAT,
and runs `\EFI\BOOT\BOOTX64.EFI` from it. `make usb-image` puts both on one disk:
stage 1, stage 2, kernel and initrd at the front, and the FAT partition at the next MiB.
Stage 1 leaves bytes 3–89 zero, because some BIOSes booting USB write disk geometry
there.

## Check yourself

1. Why does `qemu_exit_present()` read port `0xF4` before writing to it, and why only
   when CPUID reports a hypervisor? What could go wrong on a real PC without that check?
2. TCG could turn A20 off and KVM cannot. Why? What do the A20 test images do now in
   each case, and why is that not a weakened test?
3. After `klongjmp` out of a page-fault handler, why were interrupts still off? Why did
   no test notice until the kernel ran without QEMU's exit device?
4. With no exit device, how does the runner decide the kernel has finished? Why does it
   compare two screen reads instead of stopping at the first that matches?
5. How does one USB image boot under both a BIOS and UEFI? Which part of the image does
   each firmware read first?
