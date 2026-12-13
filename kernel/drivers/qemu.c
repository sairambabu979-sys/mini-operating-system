// SPDX-License-Identifier: MIT
#include <arch/cpu.h>
#include <arch/cpuid.h>
#include <arch/io.h>
#include <drivers/qemu.h>

bool qemu_exit_present(void)
{
    /*
     * The device reads as 0; a port nothing decodes floats to 0xff. Only a
     * hypervisor can have one, so on bare metal the port is never touched:
     * some chipset might decode it.
     */
    return (cpuid(1, 0).ecx & (1u << 31)) && inb(QEMU_DEBUG_EXIT_PORT) != 0xFF;
}

__noreturn void qemu_exit(enum qemu_exit_code code)
{
    if (qemu_exit_present())
        outl(QEMU_DEBUG_EXIT_PORT, code);
    cpu_halt_forever();
}
