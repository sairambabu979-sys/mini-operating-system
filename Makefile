# SPDX-License-Identifier: MIT
#
# Top-level, non-recursive build. Everything lands in $(BUILD).
#
#   make                 build the kernel and disk images
#   make run             boot build/<config>/disk.img in QEMU (CMDLINE="..." to pass options;
#                        QEMU_DISPLAY=gtk to see the screen console too)
#   make debug           same, halted at reset waiting for gdb on :1234
#   make test            host unit tests, binary checks, in-kernel tests under QEMU
#                        (QEMU_ACCEL=kvm: every guest under KVM, -cpu host; needs /dev/kvm)
#   make check           check-format + lint + test for one CONFIG (gate commits on it);
#                        CI runs it for debug and release, plus make test-x2apic
#   make test-x2apic     the suite in x2APIC mode; needs QEMU >= 9.0 (QEMU=/path/to/binary)
#   make usb-image       the hardware self-test for a USB stick, BIOS and UEFI (docs/hardware.md)
#   make lint            clang-tidy over kernel sources
#   make format          reformat all C sources in place
#   make check-format    fail if any C source is not clang-formatted
#
# CONFIG=debug (default) or CONFIG=release.

.DEFAULT_GOAL := all
.SUFFIXES:
.DELETE_ON_ERROR:
# Keep chained intermediates (e.g. crt0.asm.o): deleting them forces relinks on every build.
.SECONDARY:
MAKEFLAGS += --no-builtin-rules --no-builtin-variables

CONFIG  ?= debug
BUILD   ?= build/$(CONFIG)

CC      := clang
LD      := ld.lld
NASM    := nasm
OBJCOPY := llvm-objcopy
HOSTCC  := gcc
PYTHON  := python3

# Quiet output by default ("  CC  file.c"); `make V=1` prints full commands.
ifeq ($(V),1)
Q :=
msg = @:
else
Q := @
msg = @printf '  %-7s %s\n' $(1) $(2);
endif

ifeq ($(filter $(CONFIG),debug release),)
$(error CONFIG must be 'debug' or 'release', got '$(CONFIG)')
endif

# --------------------------------------------------------------------------
# Kernel flags. See docs/PLAN.md §6 for why each one is here.
# --------------------------------------------------------------------------

CLANG_RESOURCE_DIR := $(shell $(CC) -print-resource-dir)

KERNEL_INCLUDES := -Ikernel/include -Ikernel/arch/x86_64/include -I$(BUILD)/gen

KERNEL_CFLAGS := \
	--target=x86_64-unknown-none-elf -std=c17 \
	-ffreestanding -nostdinc -isystem $(CLANG_RESOURCE_DIR)/include \
	-mcmodel=kernel -mno-red-zone -mgeneral-regs-only -fno-pic -fno-pie \
	-fno-omit-frame-pointer -fno-strict-aliasing -fno-common \
	-fno-asynchronous-unwind-tables -fno-unwind-tables \
	-fstack-protector-strong -mstack-protector-guard=global \
	-Wall -Wextra -Werror -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
	-Wvla -Wcast-align -Wpointer-arith -Wundef -Wimplicit-fallthrough \
	-ffile-prefix-map=$(CURDIR)/= \
	$(KERNEL_INCLUDES)

# Flags whose absence compiles cleanly but corrupts state at run time.
# (Interrupts clobber the red zone; SSE would clobber user FPU state.)
$(foreach f,-mno-red-zone -mgeneral-regs-only -mcmodel=kernel, \
  $(if $(filter $(f),$(KERNEL_CFLAGS)),,$(error kernel build requires $(f))))

ifeq ($(CONFIG),debug)
KERNEL_CFLAGS += -O2 -g -DCONFIG_DEBUG=1
# Kernel UBSan; the runtime is kernel/core/ubsan.c. -fsanitize=function needs
# type metadata a freestanding kernel does not provide. Handlers are the
# recoverable variants: they panic by default, but tests can observe them.
KERNEL_UBSAN_FLAGS := -fsanitize=undefined -fno-sanitize=function
KERNEL_CFLAGS += $(KERNEL_UBSAN_FLAGS)
else
# Debug info in release too: kernel.elf stays debuggable; disk images are stripped.
KERNEL_CFLAGS += -O2 -g -DNDEBUG
endif

# Host unit-test flags: kernel library code built for Linux under ASan/UBSan.
HOST_CFLAGS := -std=gnu17 -O1 -g -fno-omit-frame-pointer -fno-builtin \
	-fsanitize=address,undefined -fno-sanitize-recover=all \
	-Wall -Wextra -Werror -Ikernel/include

# User programs: same freestanding toolchain, but SSE allowed (the kernel
# saves user FPU state), no kernel code model, linked at 4 MiB.
USER_CFLAGS := --target=x86_64-unknown-none-elf -std=c17 \
	-ffreestanding -nostdinc -isystem $(CLANG_RESOURCE_DIR)/include \
	-fno-pic -fno-pie -O2 -fno-stack-protector -fno-omit-frame-pointer \
	-fno-asynchronous-unwind-tables -fno-unwind-tables \
	-Wall -Wextra -Werror -Wshadow -Wstrict-prototypes -Wvla \
	-ffile-prefix-map=$(CURDIR)/= -Ikernel/include -Iuser/lib
USER_LDFLAGS := -nostdlib -static -z max-page-size=0x1000 -z noexecstack --build-id=none \
	--strip-all

# Rebuild everything when the flags change, not only when sources do.
FLAGS_STAMP := $(BUILD)/flags.stamp
FLAGS_SIG   := $(CC) $(KERNEL_CFLAGS) | $(HOSTCC) $(HOST_CFLAGS) | $(USER_CFLAGS)
$(shell mkdir -p $(BUILD) && { printf '%s' '$(FLAGS_SIG)' | cmp -s - $(FLAGS_STAMP) || \
	printf '%s' '$(FLAGS_SIG)' > $(FLAGS_STAMP); })

KERNEL_ASFLAGS := -f elf64 -w+all -Ikernel/arch/x86_64/ -I$(BUILD)/gen/
KERNEL_LDFLAGS := -nostdlib -static -z max-page-size=0x1000 -z noexecstack \
	--build-id=none -T kernel/linker.ld

# --------------------------------------------------------------------------
# Generated headers: C struct layouts exported to NASM (kernel/asm-offsets.c)
# --------------------------------------------------------------------------

ASM_OFFSETS := $(BUILD)/gen/asm-offsets.inc

$(BUILD)/gen/asm-offsets.s: kernel/asm-offsets.c $(FLAGS_STAMP)
	@mkdir -p $(@D)
	$(call msg,GEN,$@)
	$(Q)$(CC) $(KERNEL_CFLAGS) -MMD -MP -MT $@ -S $< -o $@

$(ASM_OFFSETS): $(BUILD)/gen/asm-offsets.s
	$(call msg,GEN,$@)
	$(Q){ echo '; Generated from kernel/asm-offsets.c. Do not edit.'; \
	  sed -n 's/^.*->\([A-Za-z0-9_]*\) \(-\{0,1\}[0-9][0-9]*\).*$$/%define \1 \2/p' $<; } > $@

# --------------------------------------------------------------------------
# Kernel
# --------------------------------------------------------------------------

KERNEL_C_SRCS   := $(sort $(filter-out kernel/asm-offsets.c,$(shell find kernel -name '*.c')) \
                          $(wildcard tests/kernel/*.c))
KERNEL_ASM_SRCS := $(sort $(shell find kernel -name '*.asm'))
KERNEL_OBJS     := $(KERNEL_C_SRCS:%.c=$(BUILD)/%.o) $(KERNEL_ASM_SRCS:%.asm=$(BUILD)/%.asm.o)

# kernel.elf keeps debug info for gdb; the stripped copy is what goes on disk.
KERNEL_ELF      := $(BUILD)/kernel.elf
KERNEL_STRIPPED := $(BUILD)/kernel.stripped.elf

KERNEL_C_OBJS := $(KERNEL_C_SRCS:%.c=$(BUILD)/%.o)

$(KERNEL_C_OBJS): $(BUILD)/%.o: %.c $(FLAGS_STAMP)
	@mkdir -p $(@D)
	$(call msg,CC,$<)
	$(Q)$(CC) $(KERNEL_CFLAGS) -MMD -MP -c $< -o $@

# NASM 2.16's -MD leaves %include'd files out of the dependency file (it
# lists only the source), so a separate -M pass, which gets them right,
# writes it. Without this, changing a struct layout in asm-offsets.inc did
# not rebuild the assembly that uses it.
nasm_deps = $(NASM) $(1) -M -MF $(2) -MP -MT $(3) $(4)

$(BUILD)/kernel/%.asm.o: kernel/%.asm | $(ASM_OFFSETS)
	@mkdir -p $(@D)
	$(call msg,NASM,$<)
	$(Q)$(call nasm_deps,$(KERNEL_ASFLAGS),$(@:.o=.d),$@,$<)
	$(Q)$(NASM) $(KERNEL_ASFLAGS) $< -o $@

# --------------------------------------------------------------------------
# User programs, packed into the initrd as bin/NAME (kernel/proc/process.c loads them)
# --------------------------------------------------------------------------

USER_LIB_OBJS := $(BUILD)/user/user/lib/libsys.o $(BUILD)/user/user/lib/lineedit.o \
	$(BUILD)/user/kernel/lib/printf.o $(BUILD)/user/kernel/lib/string.o \
	$(BUILD)/user/user/lib/crt0.asm.o
USER_PROGRAMS := $(sort $(basename $(notdir $(wildcard user/programs/*.c user/programs/*.asm))))
USER_ELFS     := $(USER_PROGRAMS:%=$(BUILD)/user/bin/%.elf)

# A kernel test checks the initrd holds every program. Generated as the Makefile
# is read, and rewritten only when the list changes (as cmdline.stamp is).
comma := ,
USER_PROGRAMS_H    := $(BUILD)/gen/user_programs.h
USER_PROGRAMS_LINE := \#define USER_PROGRAM_NAMES $(patsubst %,"%"$(comma),$(USER_PROGRAMS))
$(shell mkdir -p $(BUILD)/gen && { printf '%s\n' '$(USER_PROGRAMS_LINE)' | \
	cmp -s - $(USER_PROGRAMS_H) || printf '%s\n' '$(USER_PROGRAMS_LINE)' > $(USER_PROGRAMS_H); })
$(BUILD)/tests/kernel/test_initrd.o: $(USER_PROGRAMS_H)

$(BUILD)/user/%.o: %.c $(FLAGS_STAMP)
	@mkdir -p $(@D)
	$(call msg,CC,$<)
	$(Q)$(CC) $(USER_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/user/%.asm.o: %.asm
	@mkdir -p $(@D)
	$(call msg,NASM,$<)
	$(Q)$(NASM) -f elf64 -w+all $< -o $@

# C programs link against the runtime; assembly programs bring their own script.
$(BUILD)/user/bin/%.elf: $(BUILD)/user/user/programs/%.o $(USER_LIB_OBJS) user/linker.ld
	@mkdir -p $(@D)
	$(call msg,LD,$@)
	$(Q)$(LD) $(USER_LDFLAGS) -T user/linker.ld $(BUILD)/user/user/lib/crt0.asm.o $< \
	  $(filter-out %crt0.asm.o,$(USER_LIB_OBJS)) -o $@

$(BUILD)/user/bin/%.elf: $(BUILD)/user/user/programs/%.asm.o user/programs/%.ld
	@mkdir -p $(@D)
	$(call msg,LD,$@)
	$(Q)$(LD) $(USER_LDFLAGS) -T user/programs/$*.ld $< -o $@

# The initrd: every user program as bin/NAME and every file under rootfs/ at its path there,
# in a ustar archive, with etc/manifest holding
# each file's hash for the kernel tests. Every image carries it, and the kernel runs its
# programs from there.
INITRD       := $(BUILD)/initrd.tar
ROOTFS_FILES := $(sort $(shell find rootfs -type f))
# A file removed or renamed changes no prerequisite's time: this stamp, rewritten only
# when the list changes (as cmdline.stamp is), and user_programs.h make the initrd follow.
ROOTFS_STAMP := $(BUILD)/rootfs.stamp
$(shell mkdir -p $(BUILD) && { printf '%s\n' $(ROOTFS_FILES) | cmp -s - $(ROOTFS_STAMP) || \
	printf '%s\n' $(ROOTFS_FILES) > $(ROOTFS_STAMP); })
$(INITRD): $(USER_ELFS) $(ROOTFS_FILES) $(ROOTFS_STAMP) $(USER_PROGRAMS_H) tools/mkinitrd.py
	$(call msg,INITRD,$@)
	$(Q)$(PYTHON) tools/mkinitrd.py -o $@ --manifest etc/manifest \
	  $(foreach p,$(USER_PROGRAMS),bin/$(p)=$(BUILD)/user/bin/$(p).elf) \
	  $(foreach f,$(ROOTFS_FILES),$(f:rootfs/%=%)=$(f))

# Code that UBSan reports through must not itself be instrumented.
$(BUILD)/kernel/core/ubsan.o: KERNEL_CFLAGS += -fno-sanitize=all

# Symbol table: link once with an empty table, generate the real one from
# that binary, link again, then prove no function moved (tools/gen_ksyms.py).
KERNEL_PASS1 := $(BUILD)/kernel.pass1.elf
KSYMS_EMPTY  := $(BUILD)/gen/ksyms_empty.c
KSYMS        := $(BUILD)/gen/ksyms.c

$(KSYMS_EMPTY): tools/gen_ksyms.py
	@mkdir -p $(@D)
	$(call msg,GEN,$@)
	$(Q)$(PYTHON) tools/gen_ksyms.py --empty -o $@

$(KSYMS): $(KERNEL_PASS1) tools/gen_ksyms.py
	$(call msg,GEN,$@)
	$(Q)$(PYTHON) tools/gen_ksyms.py $< -o $@

$(BUILD)/gen/%.o: $(BUILD)/gen/%.c $(FLAGS_STAMP)
	$(call msg,CC,$<)
	$(Q)$(CC) $(KERNEL_CFLAGS) -c $< -o $@

$(KERNEL_PASS1): $(KERNEL_OBJS) $(BUILD)/gen/ksyms_empty.o kernel/linker.ld
	$(call msg,LD,$@)
	$(Q)$(LD) $(KERNEL_LDFLAGS) $(KERNEL_OBJS) $(BUILD)/gen/ksyms_empty.o -o $@

$(KERNEL_ELF): $(KERNEL_OBJS) $(BUILD)/gen/ksyms.o kernel/linker.ld
	$(call msg,LD,$@)
	$(Q)$(LD) $(KERNEL_LDFLAGS) $(KERNEL_OBJS) $(BUILD)/gen/ksyms.o -o $@
	$(Q)$(PYTHON) tools/gen_ksyms.py --check $@ $(KSYMS)

$(KERNEL_STRIPPED): $(KERNEL_ELF)
	$(call msg,STRIP,$@)
	$(Q)$(OBJCOPY) --strip-all $< $@

# --------------------------------------------------------------------------
# Bootloader and disk images
# --------------------------------------------------------------------------

BOOT_ASFLAGS := -f bin -w+all -Iboot/inc/ -I$(BUILD)/gen/
STAGE1 := $(BUILD)/boot/stage1.bin
STAGE2 := $(BUILD)/boot/stage2.bin

$(BUILD)/boot/%.bin: boot/%.asm | $(ASM_OFFSETS)
	@mkdir -p $(@D)
	$(call msg,NASM,$<)
	$(Q)$(call nasm_deps,$(BOOT_ASFLAGS),$(@:.bin=.d),$@,$<)
	$(Q)$(NASM) $(BOOT_ASFLAGS) $< -o $@

# Stage 2 test builds: A20 off first, then back on by one method only.
A20_METHODS := bios kbc fast

$(BUILD)/boot/stage2-a20-%.bin: boot/stage2.asm | $(ASM_OFFSETS)
	@mkdir -p $(@D)
	$(call msg,NASM,$(@F))
	$(Q)$(call nasm_deps,$(BOOT_ASFLAGS) -DA20_SELFTEST=$*,$(@:.bin=.d),$@,$<)
	$(Q)$(NASM) $(BOOT_ASFLAGS) -DA20_SELFTEST=$* $< -o $@

# Same kernel binary in both images; only the command line differs, so the
# tests exercise exactly what `make run` boots.
DISK_IMG := $(BUILD)/disk.img
TEST_IMG := $(BUILD)/disk-ktest.img
CMDLINE  ?=

TEST_NOAPIC_IMG := $(BUILD)/disk-ktest-noapic.img
TEST_NOHPET_IMG := $(BUILD)/disk-ktest-nohpet.img
TEST_QUIET_IMG  := $(BUILD)/disk-ktest-quiet.img
TEST_X2APIC_IMG := $(BUILD)/disk-ktest-x2apic.img
TEST_RR_IMG     := $(BUILD)/disk-ktest-rr.img
PANIC_IMG       := $(BUILD)/disk-panic.img
DEMO_IMG        := $(BUILD)/disk-demo.img
SHELL_IMG       := $(BUILD)/disk-shell.img
BADINIT_IMG     := $(BUILD)/disk-badinit.img
NOINITRD_IMG    := $(BUILD)/disk-noinitrd.img
BADINITRD_IMG   := $(BUILD)/disk-badinitrd.img
BENCH_IMG       := $(BUILD)/disk-bench.img
BENCH_RR_IMG    := $(BUILD)/disk-bench-rr.img
HANG_IMG        := $(BUILD)/disk-selftest-hang.img
TRIPLEFAULT_IMG := $(BUILD)/disk-selftest-triplefault.img
PLANTED_IMG     := $(BUILD)/disk-ktest-planted.img
TEST_CPUS2_IMG  := $(BUILD)/disk-ktest-cpus2.img
SMP_PANIC_IMG   := $(BUILD)/disk-selftest-smp-panic.img
BIG_KERNEL      := $(BUILD)/kernel-big.elf
BIG_IMG         := $(BUILD)/disk-ktest-big.img

# A kernel ELF padded past 1 MiB: stage 2 then reads the image over
# several INT 13h chunks, which the normal image (about 520 KiB) does
# not (see the risk register in docs/PLAN.md).
$(BIG_KERNEL): $(KERNEL_STRIPPED)
	@mkdir -p $(@D)
	$(call msg,PAD,$@)
	$(Q)$(PYTHON) -c 'import sys; d = open(sys.argv[1], "rb").read(); pad = max(0, (1 << 21) - len(d)); assert len(d) + pad > 1048576; open(sys.argv[2], "wb").write(d + bytes(pad))' $< $@

$(BIG_IMG): $(STAGE1) $(STAGE2) $(BIG_KERNEL) $(INITRD) tools/mkimage.py
	$(call msg,IMAGE,$@)
	$(Q)$(PYTHON) tools/mkimage.py --stage1 $(STAGE1) --stage2 $(STAGE2) \
	  --kernel $(BIG_KERNEL) --initrd $(INITRD) --cmdline "ktest" -o $@

# $(call bios_image,<image>,<command line>): a BIOS disk image of the same kernel.
define bios_image
$(1): $$(STAGE1) $$(STAGE2) $$(KERNEL_STRIPPED) $$(INITRD) tools/mkimage.py
	$$(call msg,IMAGE,$$@)
	$$(Q)$$(PYTHON) tools/mkimage.py --stage1 $$(STAGE1) --stage2 $$(STAGE2) \
	  --kernel $$(KERNEL_STRIPPED) --initrd $$(INITRD) --cmdline "$(2)" -o $$@
endef

$(eval $(call bios_image,$(TEST_IMG),ktest))
$(eval $(call bios_image,$(TEST_NOAPIC_IMG),ktest noapic))
$(eval $(call bios_image,$(TEST_NOHPET_IMG),ktest nohpet))
$(eval $(call bios_image,$(TEST_QUIET_IMG),ktest console=serial loglevel=warn))
$(eval $(call bios_image,$(TEST_X2APIC_IMG),ktest x2apic))
$(eval $(call bios_image,$(TEST_RR_IMG),ktest sched=rr))
$(eval $(call bios_image,$(PANIC_IMG),selftest=panic))
$(eval $(call bios_image,$(DEMO_IMG),exit-after-init))
$(eval $(call bios_image,$(SHELL_IMG),init=sh exit-after-init))
$(eval $(call bios_image,$(BADINIT_IMG),init=no-such-prog exit-after-init))
$(eval $(call bios_image,$(BENCH_IMG),bench))
$(eval $(call bios_image,$(BENCH_RR_IMG),bench sched=rr))
$(eval $(call bios_image,$(HANG_IMG),selftest=hang))
$(eval $(call bios_image,$(TRIPLEFAULT_IMG),selftest=triplefault))
$(eval $(call bios_image,$(PLANTED_IMG),ktest ktest-plant-failure))
$(eval $(call bios_image,$(TEST_CPUS2_IMG),ktest cpus=2))
$(eval $(call bios_image,$(SMP_PANIC_IMG),selftest=smp-panic))

# Without an initrd, and with one that is not an archive (the kernel ELF): both must panic
# saying so, since init lives in the initrd.
$(NOINITRD_IMG): $(STAGE1) $(STAGE2) $(KERNEL_STRIPPED) tools/mkimage.py
	$(call msg,IMAGE,$@)
	$(Q)$(PYTHON) tools/mkimage.py --stage1 $(STAGE1) --stage2 $(STAGE2) \
	  --kernel $(KERNEL_STRIPPED) --cmdline "exit-after-init" -o $@
$(BADINITRD_IMG): $(STAGE1) $(STAGE2) $(KERNEL_STRIPPED) tools/mkimage.py
	$(call msg,IMAGE,$@)
	$(Q)$(PYTHON) tools/mkimage.py --stage1 $(STAGE1) --stage2 $(STAGE2) \
	  --kernel $(KERNEL_STRIPPED) --initrd $(KERNEL_STRIPPED) --cmdline "exit-after-init" -o $@

A20_IMGS := $(A20_METHODS:%=$(BUILD)/disk-a20-%.img)

$(BUILD)/disk-a20-%.img: $(STAGE1) $(BUILD)/boot/stage2-a20-%.bin $(KERNEL_STRIPPED) $(INITRD) \
	  tools/mkimage.py
	$(call msg,IMAGE,$@)
	$(Q)$(PYTHON) tools/mkimage.py --stage1 $(STAGE1) --stage2 $(BUILD)/boot/stage2-a20-$*.bin \
	  --kernel $(KERNEL_STRIPPED) --initrd $(INITRD) --cmdline "exit-after-init" -o $@

# --------------------------------------------------------------------------
# UEFI loader (boot/efi) and UEFI boot images
# --------------------------------------------------------------------------

EFI_CFLAGS := --target=x86_64-unknown-windows -std=c17 \
	-ffreestanding -nostdinc -isystem $(CLANG_RESOURCE_DIR)/include \
	-mno-red-zone -mgeneral-regs-only -mno-stack-arg-probe -fno-stack-protector -O2 \
	-Wall -Wextra -Werror -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wvla \
	-ffile-prefix-map=$(CURDIR)/= -Ikernel/include
EFI_SRCS   := boot/efi/loader.c kernel/lib/printf.c kernel/lib/string.c
EFI_OBJS   := $(EFI_SRCS:%.c=$(BUILD)/efi/%.o)
EFI_LOADER := $(BUILD)/efi/BOOTX64.EFI

$(BUILD)/efi/%.o: %.c $(FLAGS_STAMP)
	@mkdir -p $(@D)
	$(call msg,CC-EFI,$<)
	$(Q)$(CC) $(EFI_CFLAGS) -MMD -MP -c $< -o $@

$(EFI_LOADER): $(EFI_OBJS)
	$(call msg,LD,$@)
	$(Q)lld-link /nologo /subsystem:efi_application /entry:efi_main /nodefaultlib \
	  /machine:x64 /out:$@ $(EFI_OBJS)

UEFI_IMG       := $(BUILD)/disk-uefi.img
UEFI_TEST_IMG  := $(BUILD)/disk-uefi-ktest.img
UEFI_DEMO_IMG  := $(BUILD)/disk-uefi-demo.img
UEFI_SHELL_IMG := $(BUILD)/disk-uefi-shell.img

# $(call uefi_image,<image>,<command line>): the same kernel behind the UEFI loader.
define uefi_image
$(1): $$(EFI_LOADER) $$(KERNEL_STRIPPED) $$(INITRD) tools/mkesp.py $(3)
	$$(call msg,ESP,$$@)
	$$(Q)$$(PYTHON) tools/mkesp.py --loader $$(EFI_LOADER) --kernel $$(KERNEL_STRIPPED) \
	  --initrd $$(INITRD) --cmdline "$(2)" -o $$@
endef

$(eval $(call uefi_image,$(UEFI_TEST_IMG),ktest))
$(eval $(call uefi_image,$(UEFI_DEMO_IMG),exit-after-init))
$(eval $(call uefi_image,$(UEFI_SHELL_IMG),init=sh exit-after-init))

# The boot kit (docs/hardware.md): the in-kernel tests on a USB stick for a real PC. One
# hybrid image: the BIOS runs stage 1 from its MBR, UEFI firmware the loader from its EFI
# system partition (disk-uefi-ktest.img, as partition 2).
USB_IMG := $(BUILD)/usb-ktest.img

$(USB_IMG): $(STAGE1) $(STAGE2) $(KERNEL_STRIPPED) $(INITRD) $(UEFI_TEST_IMG) tools/mkimage.py
	$(call msg,IMAGE,$@)
	$(Q)$(PYTHON) tools/mkimage.py --stage1 $(STAGE1) --stage2 $(STAGE2) \
	  --kernel $(KERNEL_STRIPPED) --initrd $(INITRD) --cmdline "ktest" --esp $(UEFI_TEST_IMG) -o $@

.PHONY: usb-image
usb-image: $(USB_IMG)
	@echo "$(USB_IMG): write it to a USB stick (docs/hardware.md)"

# The run image embeds $(CMDLINE); this stamp changes only when it does.
CMDLINE_STAMP := $(BUILD)/cmdline.stamp
$(shell mkdir -p $(BUILD) && { printf '%s' '$(CMDLINE)' | cmp -s - $(CMDLINE_STAMP) || \
	printf '%s' '$(CMDLINE)' > $(CMDLINE_STAMP); })

$(eval $(call uefi_image,$(UEFI_IMG),$(CMDLINE),$(CMDLINE_STAMP)))

$(DISK_IMG): $(STAGE1) $(STAGE2) $(KERNEL_STRIPPED) $(INITRD) tools/mkimage.py $(CMDLINE_STAMP)
	$(call msg,IMAGE,$@)
	$(Q)$(PYTHON) tools/mkimage.py --stage1 $(STAGE1) --stage2 $(STAGE2) \
	  --kernel $(KERNEL_STRIPPED) --initrd $(INITRD) --cmdline "$(CMDLINE)" -o $@

.PHONY: all
all: $(DISK_IMG) $(TEST_IMG) $(TEST_NOAPIC_IMG) $(TEST_NOHPET_IMG) $(TEST_QUIET_IMG) $(TEST_RR_IMG) $(PANIC_IMG) $(DEMO_IMG) $(BENCH_IMG) \
	$(HANG_IMG) $(TRIPLEFAULT_IMG) $(PLANTED_IMG) $(UEFI_IMG) $(UEFI_TEST_IMG) $(UEFI_DEMO_IMG) $(A20_IMGS) \
	$(SHELL_IMG) $(BADINIT_IMG) $(UEFI_SHELL_IMG) $(NOINITRD_IMG) $(BADINITRD_IMG) $(KERNEL_ELF) \
	$(INITRD) $(USB_IMG) $(TEST_CPUS2_IMG) $(SMP_PANIC_IMG)

# --------------------------------------------------------------------------
# Running
# --------------------------------------------------------------------------

QEMU       := qemu-system-x86_64
# The console is on stdio either way; QEMU_DISPLAY=gtk (or sdl) also opens a
# window showing the screen console (VGA text under BIOS, framebuffer under UEFI).
QEMU_DISPLAY ?= none
QEMU_FLAGS := -m 128M -cpu max -no-reboot -serial stdio -display $(QEMU_DISPLAY) -monitor none \
              -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
              -drive file=$(DISK_IMG),format=raw,if=ide
# For the interactive targets: this terminal is COM1 in raw mode, so Ctrl-C
# reaches the guest (which receives COM1) and Ctrl-A x quits QEMU.
QEMU_RUN_FLAGS := $(subst -serial stdio,-serial mon:stdio,$(QEMU_FLAGS))

.PHONY: run run-uefi run-shell run-shell-uefi debug bench

# Boots disk-uefi.img through OVMF, found as the tests find it (run_tests.py: Debian's
# or Homebrew's, or OVMF_CODE and OVMF_VARS, from the environment or the make command line).
# ovmf_setup sets $code and copies the store, in the shell of the recipe line it starts.
ovmf_setup = pair="$$(OVMF_CODE='$(OVMF_CODE)' OVMF_VARS='$(OVMF_VARS)' \
	$(PYTHON) tests/qemu/run_tests.py --print-ovmf)" || exit 1; \
	set -- $$pair; code=$$1; cp "$$2" $(BUILD)/OVMF_VARS.fd;
ovmf_drives = -drive if=pflash,format=raw,readonly=on,file="$$code" \
	-drive if=pflash,format=raw,file=$(BUILD)/OVMF_VARS.fd
run-uefi: $(UEFI_IMG)
	@$(ovmf_setup) $(QEMU) $(subst $(DISK_IMG),$(UEFI_IMG),$(QEMU_RUN_FLAGS)) $(ovmf_drives) $(QEMU_EXTRA)
# Numbers under TCG reflect the emulator too; use QEMU_EXTRA="-enable-kvm -cpu host" for real ones.
# The second run is round robin (sched=rr), for its wakeup latency.
bench: $(BENCH_IMG) $(BENCH_RR_IMG)
	$(Q)$(QEMU) $(subst $(DISK_IMG),$(BENCH_IMG),$(QEMU_FLAGS)) -smp 4 $(QEMU_EXTRA) | grep --line-buffered 'bench:' || true
	$(Q)$(QEMU) $(subst $(DISK_IMG),$(BENCH_RR_IMG),$(QEMU_FLAGS)) $(QEMU_EXTRA) | grep --line-buffered 'bench: wakeup' || true

run: $(DISK_IMG)
	$(QEMU) $(QEMU_RUN_FLAGS) $(QEMU_EXTRA)

# The shell, typed at from this terminal (COM1, as for run). QEMU_DISPLAY=gtk opens a window to type on the PS/2
# keyboard instead. Leaving the shell ends the run (status 33 is success).
run-shell: $(SHELL_IMG)
	$(QEMU) $(subst $(DISK_IMG),$(SHELL_IMG),$(QEMU_RUN_FLAGS)) $(QEMU_EXTRA) || test $$? -eq 33
run-shell-uefi: $(UEFI_SHELL_IMG)
	@$(ovmf_setup) $(QEMU) $(subst $(DISK_IMG),$(UEFI_SHELL_IMG),$(QEMU_RUN_FLAGS)) $(ovmf_drives) \
	  $(QEMU_EXTRA) || test $$? -eq 33

# Waits for gdb on :1234 before the first instruction. In another shell:
#   gdb -x tools/gdb/gdbinit $(KERNEL_ELF)
debug: $(DISK_IMG) $(KERNEL_ELF)
	$(QEMU) $(QEMU_FLAGS) -s -S -d int,cpu_reset -D $(BUILD)/qemu-debug.log $(QEMU_EXTRA)

# --------------------------------------------------------------------------
# Host unit tests: pure kernel modules compiled for Linux under ASan/UBSan.
# --------------------------------------------------------------------------

HOST_TEST_KERNEL_SRCS := kernel/lib/string.c kernel/lib/printf.c kernel/lib/cmdline.c \
	kernel/mm/memmap.c kernel/mm/buddy.c kernel/proc/elf.c kernel/acpi/tables.c \
	kernel/lib/textgrid.c kernel/lib/fbrender.c kernel/lib/font8x8.c kernel/lib/kbdmap.c \
	kernel/lib/tar.c kernel/fs/tarfs.c kernel/fs/tmpfs.c kernel/drivers/serial.c \
	kernel/drivers/i8042.c
HOST_TEST_USER_SRCS   := user/lib/lineedit.c
HOST_TEST_SRCS        := $(sort $(wildcard tests/host/*.c))
HOST_TEST_BIN         := $(BUILD)/tests/host/run_host_tests


HOST_TEST_OBJS := $(HOST_TEST_SRCS:%.c=$(BUILD)/host/%.o) \
	$(HOST_TEST_KERNEL_SRCS:%.c=$(BUILD)/host/%.o) $(HOST_TEST_USER_SRCS:%.c=$(BUILD)/host/%.o)

$(BUILD)/host/tests/%.o: tests/%.c $(FLAGS_STAMP)
	@mkdir -p $(@D)
	$(call msg,HOSTCC,$<)
	$(Q)$(HOSTCC) $(HOST_CFLAGS) -MMD -MP -c $< -o $@

# Kernel sources get their libc-named symbols renamed (see kernel_shim.h).
$(BUILD)/host/kernel/%.o: kernel/%.c $(FLAGS_STAMP)
	@mkdir -p $(@D)
	$(call msg,HOSTCC,$<)
	$(Q)$(HOSTCC) $(HOST_CFLAGS) -include tests/host/kernel_shim.h -MMD -MP -c $< -o $@

# Pure user-space library code: no libc calls, so no renaming needed.
$(BUILD)/host/user/%.o: user/%.c $(FLAGS_STAMP)
	@mkdir -p $(@D)
	$(call msg,HOSTCC,$<)
	$(Q)$(HOSTCC) $(HOST_CFLAGS) -Iuser/lib -MMD -MP -c $< -o $@

$(HOST_TEST_BIN): $(HOST_TEST_OBJS)
	@mkdir -p $(@D)
	$(call msg,HOSTLD,$@)
	$(Q)$(HOSTCC) $(HOST_CFLAGS) $^ -o $@

.PHONY: test host-test qemu-test check-binary gdb-test
test: host-test check-binary qemu-test gdb-test

# The gdb helpers (tools/gdb/minios.py), driven against a live kernel.
gdb-test: $(DISK_IMG) $(KERNEL_ELF)
	$(Q)$(PYTHON) tests/gdb/test_gdb_helpers.py --image $(DISK_IMG) --kernel $(KERNEL_ELF)

# Drivers whose port I/O the host tests model, and their spinlocks: tests/host/platform/ comes first.
$(BUILD)/host/kernel/drivers/serial.o: HOST_CFLAGS := -Itests/host/platform $(HOST_CFLAGS)
# The 8042 driver's TSC is the model's too (platform/core/time.h), so the platform comes first.
$(BUILD)/host/kernel/drivers/i8042.o: HOST_CFLAGS := -Itests/host/platform $(HOST_CFLAGS)

# The tar reader's tests also read the initrd the build makes.
$(BUILD)/host/tests/host/test_tar.o: HOST_CFLAGS += -DINITRD_PATH='"$(INITRD)"'

host-test: $(HOST_TEST_BIN) $(INITRD)
	$(Q)$(HOST_TEST_BIN)
	$(Q)$(PYTHON) tests/host/test_mkinitrd.py -q
	$(Q)$(PYTHON) tests/host/test_mkimage.py -q

# The panic run checks the whole crash path: decode, CR2, registers and a
# backtrace symbolized through the faulting function back to kmain.
# The 4G run puts RAM above the 4 GiB PCI hole, exercising a sparse memory map.
# The interrupt paths: APICs calibrated by the HPET (default), APICs calibrated
# by PIT channel 2 (no HPET table), APICs with no PIT at all (as on platforms
# that gate it off), no reference clock at all (must panic, not hang), and the
# legacy 8259 + PIT ("noapic").
# QEMU_ACCEL=kvm (CI's kvm job) runs every guest under KVM on the host CPU; see run_tests.py.
QEMU_CPU := $(if $(filter kvm,$(QEMU_ACCEL)),host,max)
# What the guest sees at CPUID 0x40000000: the first run proves which accelerator ran it.
QEMU_SIGNATURE := $(if $(filter kvm,$(QEMU_ACCEL)),KVMKVMKVM,TCGTCGTCGTCG)
# The brand string the guest must report: the host's under KVM ("INTEL(R) XEON(R) ..." on
# some runners), QEMU's own under TCG.
QEMU_BRAND := $(if $(filter kvm,$(QEMU_ACCEL)),(AMD|Intel|INTEL).+,QEMU TCG CPU version 2\.5\+)
# KVM has no A20 gate: the A20 test builds must find A20 stuck on, and say so.
A20_OFF_THEN_ON := A20 test: off, then on by $$m
A20_STUCK_ON    := A20 test: A20 cannot be turned off here; $$m not tested
A20_EXPECT      := $(if $(filter kvm,$(QEMU_ACCEL)),$(A20_STUCK_ON),$(A20_OFF_THEN_ON))
X10  := xxxxxxxxxx
X100 := $(X10)$(X10)$(X10)$(X10)$(X10)$(X10)$(X10)$(X10)$(X10)$(X10)
qemu-test: $(TEST_IMG) $(TEST_NOAPIC_IMG) $(TEST_NOHPET_IMG) $(TEST_QUIET_IMG) $(TEST_RR_IMG) $(PANIC_IMG) $(DEMO_IMG) $(BENCH_IMG) $(HANG_IMG) \
	  $(TRIPLEFAULT_IMG) $(PLANTED_IMG) $(UEFI_TEST_IMG) $(UEFI_DEMO_IMG) $(A20_IMGS) $(SHELL_IMG) $(BADINIT_IMG) \
	  $(NOINITRD_IMG) $(BADINITRD_IMG) \
	  $(UEFI_SHELL_IMG) $(USB_IMG) $(TEST_CPUS2_IMG) $(SMP_PANIC_IMG) $(BIG_IMG)
	$(Q)$(PYTHON) tests/qemu/check_runner.py --hang-image $(HANG_IMG) \
	  --triplefault-image $(TRIPLEFAULT_IMG) --clean-image $(DEMO_IMG) \
	  --planted-image $(PLANTED_IMG) --panic-image $(BADINIT_IMG) --log-dir $(BUILD)/logs
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_IMG) --log-dir $(BUILD)/logs --skips 8 \
	  --expect '^cpu: .* hypervisor=$(QEMU_SIGNATURE)$$' --expect '^cpu: $(QEMU_BRAND)$$' \
	  --expect 'calibrated against the HPET' --expect '^sched: MLFQ, 3 levels ' \
	  --expect '^smp: 1 of 1 CPU\(s\) online$$' \
	  --expect '^input: PS/2 keyboard on IRQ 1, 8042 config 0x[0-9a-f]+ -> 0x61$$' \
	  --expect '^input: COM1 receive on IRQ 4$$' --expect '^# 1 [a-z0-9_]+$$' \
	  --reject 'WARNING: (i8042|input): ' --reject 'done, halted'
	@# Round robin: the suite again with every task on one level (the four MLFQ tests skip).
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_RR_IMG) --log-dir $(BUILD)/logs --skips 12 \
	  --expect '^sched: round robin \(sched=rr\)'
	@# More CPUs (docs/design/smp.md): each one the MADT lists starts, takes its own tick and
	@# IPIs, and idles; the seven SMP tests that skip on one CPU run here. cpus=2 caps them.
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_IMG) --log-dir $(BUILD)/logs --skips 1 \
	  --log-suffix smp2 --expect '^smp: 2 of 2 CPU\(s\) online$$' -- -smp 2
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_IMG) --log-dir $(BUILD)/logs --skips 1 \
	  --log-suffix smp4 --expect '^smp: 4 of 4 CPU\(s\) online$$' -- -smp 4
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_CPUS2_IMG) --log-dir $(BUILD)/logs --skips 1 \
	  --expect '^smp: 2 of 4 CPU\(s\) online \(cpus=2\)$$' -- -smp 4
	@# CPU 1 panics while CPU 0 prints: CPU 0 must stop before the panic prints, and it prints once.
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(SMP_PANIC_IMG) --log-dir $(BUILD)/logs \
	  --expect-panic --expect '^smp: 2 of 2 CPU\(s\) online$$' \
	  --expect '^selftest: the boot CPU still prints' --expect 'KERNEL PANIC' \
	  --expect '^on CPU 1; 1 of 1 other CPU\(s\) stopped$$' \
	  --expect '^selftest: CPU 1 panics while the boot CPU prints$$' \
	  --expect '#[0-9]+ +0x[0-9a-f]+ selftest_ap_panic\+0x' --expect 'end of panic' \
	  --reject '(?s)KERNEL PANIC.*the boot CPU still prints' \
	  --reject '(?s)KERNEL PANIC.*KERNEL PANIC' --reject 'recursive panic' -- -smp 2
	@# The init demo with its programs spread over every CPU.
	$(Q)for n in 2 4; do \
	  $(PYTHON) tests/qemu/run_tests.py --image $(DEMO_IMG) --log-dir $(BUILD)/logs --no-tap \
	    --log-suffix smp$$n --expect 'init: all children reaped, 0 unexpected' \
	    --expect 'init exited with status 0' -- -smp $$n || exit 1; \
	done
	$(Q)$(PYTHON) -c 'import sys; sys.stdout.buffer.write(bytes(range(240)))' > $(BUILD)/typeahead.bin
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_IMG) --log-dir $(BUILD)/logs --skips 8 \
	  --log-suffix typeahead --stdin-file $(BUILD)/typeahead.bin \
	  --expect '^typeahead: [1-9][0-9]* bytes, in order$$'
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_IMG) --log-dir $(BUILD)/logs --skips 13 \
	  --log-suffix noi8042 --expect 'calibrated against the HPET' \
	  --expect 'WARNING: i8042: no controller \(status 0xff\)' \
	  --expect '^input: COM1 receive on IRQ 4$$' -- -machine pc,i8042=off
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_IMG) --log-dir $(BUILD)/logs --skips 8 \
	  --memory 4G --expect 'calibrated against the HPET'
	@# As on a real PC: no isa-debug-exit, so the kernel halts with its summary on screen;
	@# then with no COM1 and no 8042 either, every test that needs one must skip, not fail.
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_IMG) --log-dir $(BUILD)/logs --skips 8 \
	  --log-suffix noexit --without exit-device \
	  --screen-expect '^# ktest: minios [0-9.]+ \($(CONFIG) build\), BIOS, .+$$' \
	  --screen-expect '^# ktest: PASS: [0-9]+ passed, 8 skipped, 0 failed, of [0-9]+$$' \
	  --screen-expect '^# ktest: done, halted \(no QEMU exit device\); power off to restart$$'
	@# Bare metal as the kernel sees it, with no hypervisor bit in CPUID: it must not touch the
	@# exit device even though one is there, and halt instead.
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_IMG) --log-dir $(BUILD)/logs --skips 8 \
	  --log-suffix nohypervisor --without exit-device --expect '^cpu: .* hypervisor=none$$' \
	  --screen-expect '^# ktest: PASS: [0-9]+ passed, 8 skipped, 0 failed, of [0-9]+$$' \
	  --screen-expect '^# ktest: done, halted' \
	  -- -cpu $(QEMU_CPU),-hypervisor -device isa-debug-exit,iobase=0xf4,iosize=0x04
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_IMG) --log-dir $(BUILD)/logs --no-tap \
	  --log-suffix hardware --without exit-device --without serial \
	  --screen-expect '^# ktest: PASS: [0-9]+ passed, 18 skipped, 0 failed, of [0-9]+$$' \
	  --screen-expect '^# ktest: done, halted' -- -machine pc,i8042=off
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_IMG) --log-dir $(BUILD)/logs --skips 10 \
	  --log-suffix nohpet --expect 'calibrated against the PIT' -- -machine pc,hpet=off
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_IMG) --log-dir $(BUILD)/logs --skips 11 \
	  --log-suffix nopit --expect 'calibrated against the HPET' -- -machine pc,pit=off
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_IMG) --log-dir $(BUILD)/logs \
	  --log-suffix noclock --expect-panic \
	  --expect 'no working reference clock: the PIT \(no HPET\) did not time a 50 ms window' \
	  -- -machine pc,pit=off,hpet=off
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_NOHPET_IMG) --log-dir $(BUILD)/logs --skips 10 \
	  --expect 'HPET disabled on the command line' --expect 'calibrated against the PIT'
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_NOHPET_IMG) --log-dir $(BUILD)/logs \
	  --log-suffix nopit --expect-panic --expect 'HPET disabled on the command line' \
	  --expect 'no working reference clock: the PIT \(HPET not used\) did not time a 50 ms window' \
	  -- -machine pc,pit=off
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_IMG) --log-dir $(BUILD)/logs --skips 16 \
	  --log-suffix nolapic --expect '^cpu: .* apic=0 ' \
	  --expect '^irq: using the 8259 PIC \(the CPU has no local APIC\)$$' \
	  --expect '^time: tick: PIT at 1000 Hz .*calibrated against the HPET$$' \
	  --reject '^lapic: ' --reject '^ioapic: ' -- -cpu $(QEMU_CPU),-apic
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(DEMO_IMG) --log-dir $(BUILD)/logs --no-tap \
	  --log-suffix noacpi --expect 'acpi: no RSDP found' \
	  --expect 'irq: using the 8259 PIC \(no MADT\)' \
	  --expect 'tick: PIT at 1000 Hz .*calibrated against the PIT' \
	  --expect 'init: all children reaped, 0 unexpected' --expect 'init exited with status 0' \
	  --reject '^hpet: ' -- -machine pc,acpi=off
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_NOAPIC_IMG) --log-dir $(BUILD)/logs --skips 16 \
	  --expect 'calibrated against the HPET' --expect '^smp: 1 of 1 CPU\(s\) online \(8259 mode\)$$'
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_NOAPIC_IMG) --log-dir $(BUILD)/logs --skips 18 \
	  --log-suffix nohpet --expect 'tick: PIT at 1000 Hz .*calibrated against the PIT' \
	  -- -machine pc,hpet=off
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_NOAPIC_IMG) --log-dir $(BUILD)/logs \
	  --log-suffix nopit --expect-panic \
	  --expect 'irq: using the 8259 PIC \(noapic on the command line\)' \
	  --expect 'no PIT: the 8259 path \(noapic on the command line\) has no other tick' \
	  -- -machine pc,pit=off
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(TEST_QUIET_IMG) --log-dir $(BUILD)/logs --skips 11 \
	  --expect 'WARNING: traps: 1 NMI\(s\) received' \
	  --expect 'screen_shows_printed_text # SKIP no screen console' \
	  --reject '^(cpu|vmm|pmm|initrd|screen|acpi|ioapic|lapic|irq|hpet|time|sched|smp|traps|proc|syscall|input|i8042): '
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(PANIC_IMG) --log-dir $(BUILD)/logs \
	  --expect-panic \
	  --expect 'KERNEL PANIC' \
	  --expect 'exception 14 \(#PF page fault\), error code 0x2, from kernel mode' \
	  --expect 'page fault: write hit a non-present page in kernel mode' \
	  --expect 'page-table walk for 0x80000000:' \
	  --expect 'CR2 0000000080000000' \
	  --expect '#0 +0x[0-9a-f]+ selftest_page_fault\+0x' \
	  --expect '#[0-9]+ +0x[0-9a-f]+ kmain\+0x' \
	  --expect 'end of panic'
	@# The same suite with the raw kernel ELF over 1 MiB: the loader's
	@# chunked INT 13h reads are then exercised end to end.
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(BIG_IMG) --log-dir $(BUILD)/logs --log-suffix bigkernel --skips 8
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(DEMO_IMG) --log-dir $(BUILD)/logs --no-tap \
	  --expect 'init: pid [0-9]+, starting 11 programs' \
	  --expect 'init: all children reaped, 0 unexpected' \
	  --expect 'init exited with status 0'
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(DEMO_IMG) --log-dir $(BUILD)/logs --no-tap \
	  --log-suffix noi8042 --expect 'init: all children reaped, 0 unexpected' \
	  --expect 'init exited with status 0' -- -machine pc,i8042=off
	$(Q)$(PYTHON) tests/qemu/boot_keypress.py --image $(DEMO_IMG) --log-dir $(BUILD)/logs
	@# The shell, typed at on the PS/2 keyboard through QMP and on COM1. No session types an
	@# empty line, so two prompts in a row mean a line ended twice (the runner would then type
	@# its next step at the stale prompt, and the session could still look right).
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(SHELL_IMG) --log-dir $(BUILD)/logs --no-tap \
	  --type-after '^sh> ' --type 'help\n' --type-after '^sh> ' --type 'hellp\x7fo\n' \
	  --type-after '^sh> ' --type 'xyz\x15nosuch\n' --type-after '^sh> ' --type 'abc\x03' \
	  --type-after '^sh> ' --type 'faulter\n' --type-after '^sh> ' --type 'echo hello  world\n' \
	  --type-after '^sh> ' --type 'ls /bin\n' --type-after '^sh> ' --type 'cat /etc/motd /nope\n' \
	  --type-after '^sh> ' --type 'cat\nhi\n\x04' --type-after '^sh> ' --type 'cat /etc/motd|wc\n' \
	  --type-after '^sh> ' --type 'echo hi>/tmp/x\n' --type-after '^sh> ' --type 'cat </tmp/x\n' \
	  --type-after '^sh> ' --type 'cat /bin/sh>/tmp/a\n' --type-after '^sh> ' --type 'cat /tmp/a>>/tmp/a\n' \
	  --type-after '^sh> ' --type 'echo hi>/tmp/e\n' --type-after '^sh> ' --type 'wc /etc/motd>/tmp/e\n' \
	  --type-after '^sh> ' --type 'ls /tmp>/tmp/e\n' --type-after '^sh> ' --type 'rm /tmp/a\n' \
	  --type-after '^sh> ' --type 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n' \
	  --type-after '^sh> ' --type 'sh\n' --type-after '^sh> ' --type '\x04' \
	  --type-after '^sh> ' --type 'exit\n' \
	  --expect '^input: PS/2 keyboard on IRQ 1, 8042 config 0x[0-9a-f]+ -> 0x61$$' \
	  --expect '^sh: type a program' --expect '^  hello$$' --expect 'hellp\x08 \x08o' \
	  --expect '^hello: hello from ring 3' --expect '^\[exit 42\]$$' \
	  --expect 'xyz(\x08 \x08){3}nosuch' --expect '^sh: nosuch: not found$$' --expect 'abc\^C$$' \
	  --expect 'killed by #PF' --expect '^\[exit 142\]$$' \
	  --expect '^hello world$$' --expect '^cat +[1-9][0-9]*$$' --expect '^\[exit 0\]$$' \
	  --expect '^Welcome to minios\.$$' --expect '^cat: /nope: not found$$' --expect '^\[exit 1\]$$' \
	  --expect '^sh> cat\nhi\nhi\n\[exit 0\]$$' --expect '^2 16 89\n\[exit 0 0\]$$' \
	  --expect '^sh> echo hi>/tmp/x\n\[exit 0\]$$' --expect '^sh> cat </tmp/x\nhi\n\[exit 0\]$$' \
	  --expect '^sh> cat /bin/sh>/tmp/a\n\[exit 0\]$$' \
	  --expect '^cat: standard output: no space left\n\[exit 1\]$$' \
	  --expect '^echo: standard output: no space left\n\[exit 1\]$$' \
	  --expect '^wc: standard output: no space left\n\[exit 1\]$$' \
	  --expect '^ls: standard output: no space left\n\[exit 1\]$$' \
	  --expect '^sh> rm /tmp/a\n\[exit 0\]$$' \
	  --expect '^sh> a{31}$$' \
	  --expect '^sh: name too long' --expect '^\[exit 0\]$$' --expect 'init exited with status 0' \
	  --reject 'KERNEL PANIC' --reject 'WARNING: (i8042|input): ' --reject '^sh> \nsh> '
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(SHELL_IMG) --log-dir $(BUILD)/logs --no-tap \
	  --input serial --log-suffix serial \
	  --type-after '^sh> ' --type 'hellp\x7fo\r' \
	  --type-after '^sh> ' --type '\x1b[A\x1b[1;5Dhello\r\n' \
	  --type-after '^sh> ' --type '$(X100)\x15hello\r' \
	  --type-after '^sh> ' --type '\x04' \
	  --expect 'WARNING: i8042: no controller \(status 0xff\)' --expect '^input: COM1 receive on IRQ 4' \
	  --expect 'hellp\x08 \x08o' --expect '^\[exit 42\]$$' --expect '^\[exit 42\]$$' \
	  --expect '^\[exit 42\]$$' --expect 'init exited with status 0' --reject '\[1;5D' \
	  --reject '^sh> \nsh> ' \
	  -- -machine pc,i8042=off
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(SHELL_IMG) --log-dir $(BUILD)/logs --no-tap \
	  --log-suffix ps2-8259 --type-after '^sh> ' --type 'hello\n' --type-after '^sh> ' --type '\x04' \
	  --expect '^irq: using the 8259 PIC \(the CPU has no local APIC\)$$' \
	  --expect '^input: PS/2 keyboard' --expect '^\[exit 42\]$$' --expect 'init exited with status 0' \
	  --reject '^sh> \nsh> ' -- -cpu $(QEMU_CPU),-apic
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(BADINIT_IMG) --log-dir $(BUILD)/logs --expect-panic \
	  --expect "cannot start init 'no-such-prog': -2"
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(NOINITRD_IMG) --log-dir $(BUILD)/logs --expect-panic \
	  --expect '^initrd: none$$' --expect "cannot start init 'init': no initrd to load it from"
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(BADINITRD_IMG) --log-dir $(BUILD)/logs --expect-panic \
	  --expect '^ERROR: initrd: \[0x[0-9a-f]+000-0x[0-9a-f]+\) is not a valid ustar archive: not used$$' \
	  --expect "cannot start init 'init': no initrd to load it from"
	$(Q)for m in $(A20_METHODS); do \
	  $(PYTHON) tests/qemu/run_tests.py --image $(BUILD)/disk-a20-$$m.img --log-dir $(BUILD)/logs \
	    --no-tap --expect "$(A20_EXPECT)" \
	    --expect '^input: PS/2 keyboard on IRQ 1' \
	    --expect 'init exited with status 0' || exit 1; \
	done
	$(Q)$(PYTHON) tests/qemu/run_tests.py --uefi --image $(UEFI_SHELL_IMG) --log-dir $(BUILD)/logs \
	  --no-tap --type-after '^sh> ' --type 'hello\n' --type-after '^sh> ' --type 'cat /etc/motd\n' \
	  --type-after '^sh> ' --type 'exit\n' \
	  --expect 'loader: UEFI' --expect '-> 0x65$$' --expect '^\[exit 42\]$$' \
	  --expect '^Welcome to minios\.$$' \
	  --expect 'init exited with status 0' --reject '^sh> \nsh> '
	$(Q)$(PYTHON) tests/qemu/run_tests.py --uefi --image $(UEFI_TEST_IMG) --log-dir $(BUILD)/logs \
	  --skips 8 --expect 'calibrated against the HPET' \
	  --expect '^input: PS/2 keyboard on IRQ 1, 8042 config 0x[0-9a-f]+ -> 0x65$$' \
	  --reject 'WARNING: (i8042|input): '
	@# The other CPUs after OVMF and ExitBootServices, where a real PC most often starts them.
	$(Q)$(PYTHON) tests/qemu/run_tests.py --uefi --image $(UEFI_TEST_IMG) --log-dir $(BUILD)/logs \
	  --log-suffix smp2 --skips 1 --expect '^smp: 2 of 2 CPU\(s\) online$$' -- -smp 2
	$(Q)$(PYTHON) tests/qemu/run_tests.py --uefi --image $(UEFI_TEST_IMG) --log-dir $(BUILD)/logs \
	  --log-suffix nogop --skips 11 \
	  --expect 'minios-efi: no usable framebuffer \(no graphics output protocol\)' \
	  --expect 'screen: no framebuffer from the loader: no screen console' \
	  --expect 'calibrated against the HPET' -- -vga none
	$(Q)$(PYTHON) tests/qemu/run_tests.py --uefi --image $(UEFI_TEST_IMG) --log-dir $(BUILD)/logs \
	  --log-suffix noclock --expect-panic \
	  --expect 'screen: framebuffer [0-9]+x[0-9]+ at 0x[0-9a-f]+: [0-9]+x[0-9]+ text' \
	  --expect 'no working reference clock: the PIT \(no HPET\) did not time a 50 ms window' \
	  --expect 'end of panic' --reject '(?s)KERNEL PANIC.*KERNEL PANIC' --reject 'recursive panic' \
	  -- -machine pc,pit=off,hpet=off
	$(Q)$(PYTHON) tests/qemu/run_tests.py --uefi --image $(UEFI_DEMO_IMG) --log-dir $(BUILD)/logs \
	  --no-tap --expect 'loader: UEFI' --expect 'init: all children reaped, 0 unexpected' \
	  --expect 'init exited with status 0'
	$(Q)$(PYTHON) tests/qemu/run_tests.py --uefi --image $(UEFI_DEMO_IMG) --log-dir $(BUILD)/logs \
	  --memory 8G --no-tap --expect 'loader image at 0x[1-9a-f][0-9a-f]{8,},' \
	  --expect 'init exited with status 0'
	$(Q)$(PYTHON) tests/qemu/run_tests.py --uefi --image $(UEFI_DEMO_IMG) --log-dir $(BUILD)/logs \
	  --log-suffix bltonly --no-tap \
	  --expect 'minios-efi: no usable framebuffer \(no linear framebuffer \(Blt only\)\)' \
	  --expect 'screen: no framebuffer from the loader: no screen console' \
	  --expect 'init exited with status 0' -- -vga none -device virtio-gpu-pci
	@# The boot kit's image, from a USB stick on xHCI: SeaBIOS boots its MBR, OVMF its EFI
	@# system partition; and under the BIOS as on a real PC, with the summary on screen.
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(USB_IMG) --usb --log-dir $(BUILD)/logs \
	  --log-suffix bios --skips 8 --expect 'calibrated against the HPET' --expect '^loader: BIOS$$'
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(USB_IMG) --usb --uefi --log-dir $(BUILD)/logs \
	  --log-suffix uefi --skips 8 --expect 'calibrated against the HPET' --expect '^loader: UEFI$$'
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(USB_IMG) --usb --log-dir $(BUILD)/logs --no-tap \
	  --log-suffix hardware --without exit-device --without serial \
	  --screen-expect '^# ktest: minios [0-9.]+ \($(CONFIG) build\), BIOS, .+$$' \
	  --screen-expect '^# ktest: PASS: [0-9]+ passed, 18 skipped, 0 failed, of [0-9]+$$' \
	  --screen-expect '^# ktest: done, halted' -- -machine pc,i8042=off
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(BENCH_IMG) --log-dir $(BUILD)/logs --no-tap \
	  --expect 'bench: context switch' --expect 'bench: wakeup latency, .*MLFQ\)$$' \
	  --expect 'bench: syscall round trip' --expect 'user benchmark exit 0'
	$(Q)$(PYTHON) tests/qemu/run_tests.py --image $(BENCH_IMG) --log-dir $(BUILD)/logs --no-tap \
	  --log-suffix smp2 --expect 'bench: IPI round trip' --expect 'bench: wakeup latency, across CPUs' \
	  --expect 'bench: sched_lock under load' --expect 'user benchmark exit 0' -- -smp 2

# The suite in x2APIC mode, the mode recent Intel firmware hands over in.
# QEMU emulates x2APIC under TCG only from 9.0 (Ubuntu 24.04 ships 8.2),
# so this run names its emulator: make test-x2apic QEMU=/path/to/qemu-system-x86_64.
# CI builds QEMU 9.2 for it.
.PHONY: test-x2apic
test-x2apic: $(TEST_X2APIC_IMG)
	$(Q)QEMU=$(QEMU) $(PYTHON) tests/qemu/run_tests.py --image $(TEST_X2APIC_IMG) \
	  --log-dir $(BUILD)/logs --skips 8 \
	  --expect 'x2APIC mode \(switched on by the x2apic option\)' \
	  --expect 'calibrated against the HPET'
	@# The option switches the boot CPU only: each other CPU must switch itself.
	$(Q)QEMU=$(QEMU) $(PYTHON) tests/qemu/run_tests.py --image $(TEST_X2APIC_IMG) \
	  --log-dir $(BUILD)/logs --skips 1 --log-suffix smp2 \
	  --expect 'x2APIC mode \(switched on by the x2apic option\)' \
	  --expect '^smp: 2 of 2 CPU\(s\) online$$' -- -smp 2

# Static checks on the linked kernel (e.g. no SSE instructions slipped in).
check-binary: $(KERNEL_ELF)
	$(Q)$(PYTHON) tools/check_kernel.py $(KERNEL_ELF)

# --------------------------------------------------------------------------
# Code quality
# --------------------------------------------------------------------------

FORMAT_SRCS := $(shell find boot kernel tests user -name '*.c' -o -name '*.h')

# Everything CI checks for this configuration, in CI's order. Run before every commit.
.PHONY: check
check: check-format lint
	$(Q)$(MAKE) --no-print-directory test

.PHONY: format check-format lint
format:
	$(Q)clang-format -i $(FORMAT_SRCS)

check-format:
	$(Q)clang-format --dry-run --Werror $(FORMAT_SRCS)

lint: $(ASM_OFFSETS)
	$(Q)clang-tidy --quiet $(KERNEL_C_SRCS) -- $(KERNEL_CFLAGS)
	$(Q)clang-tidy --quiet $(wildcard user/lib/*.c user/programs/*.c) -- $(USER_CFLAGS) -I$(BUILD)/gen
	$(Q)clang-tidy --quiet boot/efi/loader.c -- $(EFI_CFLAGS)

.PHONY: clean
clean:
	rm -rf build

-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
