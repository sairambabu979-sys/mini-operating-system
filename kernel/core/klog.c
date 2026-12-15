// SPDX-License-Identifier: MIT
#include <core/klog.h>
#include <core/printk.h>
#include <core/time.h>
#include <lib/string.h>

static enum log_level current_level = LOG_INFO;
static bool time_started;

static const char *const level_tags[] = {
    [LOG_ERR] = "ERROR: ",
    [LOG_WARN] = "WARNING: ",
    [LOG_INFO] = "",
    [LOG_DEBUG] = "debug: ",
};

static const char *const level_names[] = {
    [LOG_ERR] = "err",
    [LOG_WARN] = "warn",
    [LOG_INFO] = "info",
    [LOG_DEBUG] = "debug",
};

enum log_level klog_get_level(void)
{
    return current_level;
}

void klog_set_level(enum log_level level)
{
    current_level = level;
}

bool klog_parse_level(const char *name, enum log_level *out)
{
    for (usize i = 0; i < ARRAY_SIZE(level_names); i++) {
        if (strcmp(name, level_names[i]) == 0) {
            *out = (enum log_level)i;
            return true;
        }
    }
    return false;
}

void klog_start_time(void)
{
    time_started = true;
}

void klog(enum log_level level, const char *fmt, ...)
{
    va_list ap;

    if (level > current_level)
        return;
    if (time_started) {
        u64 ticks = time_ticks();
        u64 ms = ticks / TIMER_HZ * 1000 + ticks % TIMER_HZ * 1000 / TIMER_HZ;
        u64 secs = ms / 1000;

        ms %= 1000;
        kprintf("[%5llu.%03llu] ", (unsigned long long)secs, (unsigned long long)ms);
    }
    kprintf("%s", level_tags[level]);
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);
}
