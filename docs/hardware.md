# Running minios on a real PC

The boot kit is one image, `build/<config>/usb-ktest.img`, which runs the in-kernel test
suite on a real PC. When it finishes it leaves pass, skip and fail counts on the screen.
It boots under the BIOS (legacy boot, or CSM on a UEFI machine) and under UEFI. It never
writes to the PC's own disks: the kernel has no disk driver, and only the firmware and
the loader read the stick.

No real PC has run minios yet. Every result in the table at the end comes from someone
who booted this kit.

## Build it

```sh
make usb-image                  # build/debug/usb-ktest.img (172 tests)
make usb-image CONFIG=release   # build/release/usb-ktest.img (165 tests)
```

The debug build runs 7 more tests, which check what debug builds alone check (heap
poisoning and the like). It also stops at more of the kernel's own consistency checks.
Use debug first; the release build is the one the benchmarks describe.

The image is 36 MiB. Its first 2 MiB hold the BIOS boot path: stage 1 in the MBR,
stage 2, the kernel and the initrd. Partition 2 is a FAT32 EFI system partition with
`EFI/BOOT/BOOTX64.EFI` and the same kernel and initrd under `minios/`. The command
line is `ktest`. [design/boot.md](design/boot.md) has the layout.

## Write it to a USB stick

Writing replaces everything on the stick. Write to the whole device, not to one of
its partitions.

**Linux**

```sh
lsblk -d -o NAME,SIZE,MODEL,TRAN            # find the stick: TRAN is usb
sudo dd if=build/debug/usb-ktest.img of=/dev/sdX bs=4M conv=fsync status=progress
```

**macOS**

```sh
diskutil list external physical             # find the stick: /dev/diskN
diskutil unmountDisk /dev/diskN
sudo dd if=build/debug/usb-ktest.img of=/dev/rdiskN bs=4m
diskutil eject /dev/diskN
```

**Windows**: [Rufus](https://rufus.ie) (it writes an `.img` as it is, in DD mode) or
[balenaEtcher](https://etcher.balena.io).

To check the write, plug the stick back in. One FAT32 volume named `MINIOS` should
appear, holding `EFI/BOOT/BOOTX64.EFI` and `minios/`. Windows may offer to format the
other partition: say no.

## Firmware settings

Open the boot menu, usually with F12, F11, F10, F9, F8 or Esc right after power-on, and
pick the stick. If it is not listed, or the PC boots its own system instead, change
these in the firmware setup (F2 or Del), then try again:

| Setting | For | Why |
|---------|-----|-----|
| **Secure Boot: off** | UEFI | The loader is not signed. With Secure Boot on, the firmware refuses it, sometimes with no message. |
| **CSM / Legacy boot / "Legacy Support": on** | BIOS | Needed to boot the BIOS path on a UEFI PC. Many PCs from about 2020 on have no CSM; test UEFI only on those. |
| **Fast Boot: off** | both | Fast boot can skip USB, so the stick never appears. |
| **USB boot / "Boot from USB": on** | both | Some machines ship with it off. |
| **USB legacy support: on** | BIOS | Lets the BIOS read the stick through INT 13h. |

The boot menu often lists the stick twice: `UEFI: <stick>` boots the UEFI path, and the
plain entry boots the BIOS path. If the firmware has both, run both, and record each as
a row of its own. Put changed settings back when you are done.

No keyboard is needed: the tests type through the keyboard controller themselves, where
it allows it, and skip where it does not.

## What you will see

On the BIOS path, stage 1 and stage 2 first print progress digits (`1`, then `2`…`7`).
On the UEFI path the loader prints `minios-efi:` lines. Then the kernel's boot log
scrolls past, followed by the tests: `# 58 name` as each starts and `ok 58 - name`
when it ends. The suite takes a few seconds; under QEMU it takes about three. At the
end:

```
# ktest: minios 1.7.0 (debug build), UEFI, Intel(R) Core(TM) i5-8250U CPU @ 1.60GHz
# ktest: PASS: 164 passed, 8 skipped, 0 failed, of 172
# ktest: done, halted (no QEMU exit device); power off to restart
```

If any test failed, the verdict is `FAIL` and one more line names the first failure, with
its file, line and message:

```
# ktest: first failure: tsc_rate_matches_an_independent_measurement: tests/kernel/te
st_apic.c:273: expected: agrees(khz, tsc_khz(), w.slack, w.tsc)
```

(an example: a line longer than the screen runs on into the next).

Then the machine halts. Hold the power button to turn it off.

A **skipped** test needs something the PC does not have, and says what on its line:

| Reason | Meaning |
|--------|---------|
| `no 8042` | no PS/2 keyboard controller (common on laptops and newer PCs booted by UEFI) |
| `the 8042 does not echo command 0xd2` | a keyboard controller the tests cannot type through (often the firmware's USB keyboard emulation) |
| `no UART at COM1 (its loopback self-test failed)` | no serial port |
| `no screen console` | the loader found no usable framebuffer |
| `no HPET`, `no PIT to measure with`, `8259 mode`, ... | interrupt hardware the PC lacks; see [design/interrupts.md](design/interrupts.md) |

One skip (`the local APIC timer drives the tick`) happens on every machine with a local
APIC. Under QEMU, with no 8042 and no COM1, 11 tests skip.

## What to photograph

Take each photo straight on, with the whole screen in frame and the text sharp.

1. **The last screen.** It names the minios version, build, loader (BIOS or UEFI) and CPU,
   gives the verdict and counts, and on a failure names the first one. That one photo
   is enough for the results table.
2. **If it stopped before the summary**, the screen as it is once nothing has changed for
   two minutes:
   - a `KERNEL PANIC` block: all of it, down to `end of panic`;
   - otherwise the last `# N name` line names the test that hung.
3. **If the kernel never started**: on the BIOS path, the last progress code, which may be
   an error such as `!D` (disk read) or `!M` (memory map; see
   [design/boot.md](design/boot.md)); on the UEFI path, the `minios-efi:` lines.
4. **The firmware's version and the machine's model**, from the setup screen's main page
   or the label on the machine, for the table.

If the PC has a serial port, the whole run also goes out on COM1 at 115200 8N1. A
null-modem cable to another computer captures it as text.

## Results

One row per machine and boot path. To add yours, open a pull request that adds the row,
with the photos attached. Under "Result", copy the verdict line, and the first failure if
there was one.

| Machine | CPU | Firmware | BIOS or UEFI | minios | Result |
|---------|-----|----------|--------------|--------|--------|
| *No real PC yet.* | | | | | |

Reference runs, not real PCs: CI boots the same image from a USB stick under QEMU, by
SeaBIOS (BIOS) and OVMF (UEFI), with TCG emulation and with KVM on GitHub's runners (so
far AMD EPYC 7763 and 9V74, and Intel Xeon 6975P-C). Each run passes with 1 skip, and
with 11 when QEMU leaves out the exit device, the 8042 and COM1, as a real PC may.
