// SPDX-License-Identifier: MIT
/*
 * In-kernel test runner. See <core/ktest.h>.
 */
#include <arch/cpuid.h>
#include <arch/irqflags.h>
#include <boot/boot_info.h>
#include <core/boot.h>
#include <core/ktest.h>
#include <core/printk.h>
#include <core/spinlock.h>
#include <lib/printf.h>
#include <sched/sched.h>
#include <version.h>

extern const struct ktest __ktest_start[], __ktest_end[];

static int current_failures;
static const char *current_skip;
static const char *current_name;
static char first_failure[160]; /* "test: file:line: message" of the run's first failure */
/* A test's threads can fail at once, on different CPUs. */
static struct spinlock fail_lock = SPINLOCK_INIT("ktest");

void ktest_fail(const char *file, int line, const char *fmt, ...)
{
    va_list ap;
    irqflags_t flags = spin_lock_irqsave(&fail_lock);

    current_failures++;
    kprintf("    # %s:%d: ", file, line);
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);
    kprintf("\n");
    if (!first_failure[0]) {
        int n = k_snprintf(first_failure, sizeof(first_failure), "%s: %s:%d: ", current_name, file,
                           line);

        if (n > 0 && (usize)n < sizeof(first_failure)) {
            va_start(ap, fmt);
            k_vsnprintf(first_failure + n, sizeof(first_failure) - (usize)n, fmt, ap);
            va_end(ap);
        }
    }
    spin_unlock_irqrestore(&fail_lock, flags);
}

void ktest_skip(const char *reason)
{
    current_skip = reason;
}

/*
 * The run's last lines, for a screen and a photo of it: what ran it, the
 * verdict and counts, and the first failure. TAP comments, so a TAP
 * parser passes over them.
 */
static void print_summary(int total, int failed, int skipped)
{
    const struct boot_info *bi = boot_info_get();

    kprintf("# ktest: %s %s (%s build), %s, %s\n", MINIOS_NAME, MINIOS_VERSION, MINIOS_BUILD,
            bi->loader == BOOT_LOADER_UEFI ? "UEFI" : "BIOS", cpu_features()->brand);
    kprintf("# ktest: %s: %d passed, %d skipped, %d failed, of %d\n", failed ? "FAIL" : "PASS",
            total - failed - skipped, skipped, failed, total);
    if (failed)
        kprintf("# ktest: first failure: %s\n", first_failure);
}

int ktest_run_all(void)
{
    int total = (int)(__ktest_end - __ktest_start);
    int failed = 0, skipped = 0;

    first_failure[0] = '\0';
    /* Written for one CPU: the suite runs on CPU 0, and so do the tasks it creates. */
    task_pin(task_current(), 0);
    kprintf("TAP version 13\n1..%d\n", total);
    for (int i = 0; i < total; i++) {
        const struct ktest *t = &__ktest_start[i];

        current_failures = 0;
        current_skip = NULL;
        current_name = t->name;
        kprintf("# %d %s\n", i + 1, t->name); /* on screen, names a test that hangs */
        t->fn();
        if (!arch_irqs_enabled()) { /* the next test, and the screen, would run without them */
            ktest_fail(t->file, 0, "returned with interrupts off");
            cpu_irq_enable();
        }
        if (current_skip && !current_failures) {
            kprintf("ok %d - %s # SKIP %s\n", i + 1, t->name, current_skip);
            skipped++;
            continue;
        }
        kprintf("%s %d - %s\n", current_failures ? "not ok" : "ok", i + 1, t->name);
        if (current_failures)
            failed++;
    }
    print_summary(total, failed, skipped);
    return failed;
}
