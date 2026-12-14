/* SPDX-License-Identifier: MIT */
/*
 * The TSC, for kernel code compiled into the host tests (the 8042 driver):
 * test_i8042.c's counter, which every read advances by one tick, at the
 * 1 MHz tsc_khz() reports. A timeout of N microseconds is then N polls, and
 * ends at once. Found before kernel/include for the drivers that need it
 * only (Makefile).
 */
#ifndef MINIOS_CORE_TIME_H
#define MINIOS_CORE_TIME_H

#include <types.h>

u64 rdtsc(void);
u64 tsc_khz(void);

#define __builtin_ia32_pause() ((void)0) /* the host need not be x86 */

#endif /* MINIOS_CORE_TIME_H */
