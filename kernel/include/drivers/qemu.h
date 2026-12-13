/* SPDX-License-Identifier: MIT */
/*
 * QEMU isa-debug-exit device: lets tests end the VM with a status code.
 *
 * QEMU exits with status (code << 1) | 1, so SUCCESS -> 33, FAILURE -> 35.
 * Without the device (real hardware, plain `make run`) qemu_exit() halts
 * instead, and writes nothing to the port.
 */
#ifndef MINIOS_DRIVERS_QEMU_H
#define MINIOS_DRIVERS_QEMU_H

#include <compiler.h>
#include <types.h>

#define QEMU_DEBUG_EXIT_PORT 0xF4

enum qemu_exit_code {
    QEMU_EXIT_SUCCESS = 0x10,
    QEMU_EXIT_FAILURE = 0x11,
};

/* True if the isa-debug-exit device answers at QEMU_DEBUG_EXIT_PORT. */
bool qemu_exit_present(void);

__noreturn void qemu_exit(enum qemu_exit_code code);

#endif /* MINIOS_DRIVERS_QEMU_H */
