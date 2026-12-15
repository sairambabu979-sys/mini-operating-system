// SPDX-License-Identifier: MIT
/*
 * Console tests: the log ring, the screen consoles end to end (down to the
 * pixels or VGA cells actually in video memory), and the write-combining
 * memory type the framebuffer is mapped with.
 */
#include <arch/cpuid.h>
#include <arch/irqflags.h>
#include <arch/msr.h>
#include <arch/paging.h>
#include <core/boot.h>
#include <core/klog.h>
#include <core/ktest.h>
#include <core/printk.h>
#include <core/time.h>
#include <drivers/screen.h>
#include <lib/cmdline.h>
#include <lib/font8x8.h>
#include <lib/string.h>
#include <mm/vmalloc.h>
#include <mm/vmm.h>

static bool log_tail_contains(const char *needle)
{
    static char tail[512];
    usize n = console_log_read(tail, sizeof(tail) - 1);

    tail[n] = '\0';
    for (usize i = 0; i + strlen(needle) <= n; i++)
        if (memcmp(tail + i, needle, strlen(needle)) == 0)
            return true;
    return false;
}

KTEST(console_log_keeps_recent_output)
{
    kprintf("console-log-probe-%d\n", 4242);
    KEXPECT(log_tail_contains("console-log-probe-4242\n"));
    KEXPECT(!log_tail_contains("console-log-probe-4243"));
}

/* "[ 1234.567] ": seconds since boot, three digits of milliseconds. */
static bool parse_klog_time(const char *s, u64 *ms)
{
    u64 secs = 0, frac = 0;

    if (*s++ != '[')
        return false;
    while (*s == ' ')
        s++;
    if (*s < '0' || *s > '9')
        return false;
    while (*s >= '0' && *s <= '9')
        secs = secs * 10 + (u64)(*s++ - '0');
    if (*s++ != '.')
        return false;
    for (int i = 0; i < 3; i++) {
        if (*s < '0' || *s > '9')
            return false;
        frac = frac * 10 + (u64)(*s++ - '0');
    }
    if (strncmp(s, "] ", 2) != 0)
        return false;
    *ms = secs * 1000 + frac;
    return true;
}

KTEST(klog_prefixes_messages_with_the_tick_time)
{
    static char tail[512];
    const char *probe = "klog-time-probe\n";
    enum log_level old = klog_get_level();
    usize n = 0, at = 0;
    u64 ms = 0;

    klog_set_level(LOG_INFO);
    klog(LOG_INFO, "%s", probe);
    klog_set_level(old);
    n = console_log_read(tail, sizeof(tail) - 1);
    tail[n] = '\0';
    for (; at + strlen(probe) <= n; at++)
        if (memcmp(tail + at, probe, strlen(probe)) == 0)
            break;
    KEXPECT(at + strlen(probe) <= n);
    while (at > 0 && tail[at - 1] != '\n')
        at--;
    KEXPECT(parse_klog_time(tail + at, &ms));
    KEXPECT(ms > 0); /* the boot took longer than a tick */
    u64 now = time_ticks() * 1000 / TIMER_HZ;

    KEXPECT(ms <= now + 100);
    KEXPECT(now <= ms + 5000);
}

KTEST(screen_console_matches_the_loader)
{
    const struct boot_info *bi = boot_info_get();
    char value[16];

    if (cmdline_get(bi->cmdline, "console", value, sizeof(value)) && strcmp(value, "serial") == 0) {
        KEXPECT(screen_grid() == NULL);
        KEXPECT(console_screen() == NULL);
        return;
    }
    /*
     * Under UEFI the screen follows the loader: OVMF has a GOP framebuffer
     * when QEMU has a display adapter with one, and none with -vga none. A
     * loader that lost the GOP on the default machine still fails its run:
     * the three screen tests below would skip, and the skip count is exact.
     * SeaBIOS always leaves text mode 3.
     */
    if (bi->loader == BOOT_LOADER_UEFI) {
        KEXPECT_EQ(screen_framebuffer() != NULL, bi->framebuffer.phys != 0);
        if (bi->framebuffer.phys == 0) {
            KEXPECT(screen_grid() == NULL);
            KEXPECT(console_screen() == NULL);
            return;
        }
    } else {
        KEXPECT(screen_vga_text() != NULL);
    }
    KEXPECT(screen_grid() != NULL);
    KEXPECT(console_screen() != NULL);
}

/* Prints a unique line and returns the grid row it landed on. */
static u32 print_probe(const char *text)
{
    kprintf("%s\n", text);
    return screen_grid()->row - 1; /* the newline moved the cursor down one */
}

KTEST(screen_shows_printed_text)
{
    static const char probe[] = "screen-probe: the quick brown fox";
    const struct textgrid *g = screen_grid();

    if (!g)
        KTEST_SKIP("no screen console");
    if (g->row == 0)
        kprintf("\n"); /* make sure the probe does not start on the top row */
    /*
     * No console_drain() here: with interrupts on and no other feeder able to
     * be mid-feed (feeding is not preemptible), kprintf itself must have
     * drawn the line by the time it returns. Rendered, not just stored.
     */
    u32 row = print_probe(probe);

    for (u32 i = 0; i < sizeof(probe) - 1; i++) {
        KEXPECT_EQ(textgrid_cell(g, i, row), (u8)probe[i]);
        KEXPECT_EQ(g->shown[row * g->cols + i], (u8)probe[i]);
    }

    const volatile u16 *vga = screen_vga_text();

    if (vga) {
        for (u32 i = 0; i < sizeof(probe) - 1; i++)
            KEXPECT_EQ(vga[row * g->cols + i], 0x0700u | (u8)probe[i]);
        return;
    }

    /* Framebuffer: read back every pixel of the first two cells of the probe. */
    const struct fb_surface *fb = screen_framebuffer();
    u32 cw = screen_cell_width(), ch = screen_cell_height();
    u32 fg = fb_color(fb, SCREEN_FG), bg = fb_color(fb, SCREEN_BG);

    for (u32 cell = 0; cell < 2; cell++) {
        const u8 *glyph = font8x8[(u8)probe[cell]];

        for (u32 y = 0; y < ch; y++) {
            const volatile u32 *line =
                (const volatile u32 *)((uptr)fb->base + (usize)(row * ch + y) * fb->pitch);

            for (u32 x = 0; x < cw; x++) {
                bool ink = (glyph[y * 8 / ch] >> (x * 8 / cw)) & 1;

                KEXPECT_EQ(line[cell * cw + x], ink ? fg : bg);
            }
        }
    }
}

KTEST(screen_scrolls_without_losing_lines)
{
    const struct textgrid *g = screen_grid();

    if (!g)
        KTEST_SKIP("no screen console");
    u64 scrolls = g->scrolls;

    for (u32 i = 0; i < g->rows + 2; i++)
        kprintf("scroll-probe line %u\n", i);
    KEXPECT(g->scrolls >= scrolls + 2);
    KEXPECT_EQ(g->row, g->rows - 1); /* parked on the last row */

    /* The last line printed sits just above the cursor, intact and rendered. */
    static const char last[] = "scroll-probe line ";

    for (u32 i = 0; i < sizeof(last) - 1; i++) {
        KEXPECT_EQ(textgrid_cell(g, i, g->rows - 2), (u8)last[i]);
        KEXPECT_EQ(g->shown[(g->rows - 2) * g->cols + i], (u8)last[i]);
    }
}

/*
 * Drawing can take milliseconds, and a timer tick missed with interrupts
 * off is never counted. Output printed with them off is logged at once
 * but drawn only once they are back on.
 */
KTEST(screen_drawing_waits_for_interrupts)
{
    const struct textgrid *g = screen_grid();
    static const char probe[] = "deferred-probe";

    if (!g)
        KTEST_SKIP("no screen console");
    kprintf("\n"); /* start the probe on a fresh line */
    u32 row = g->row, col = g->col;
    u64 scrolls = g->scrolls; /* on the bottom row, a drawn line scrolls instead of moving */
    irqflags_t flags = arch_irq_save();

    kprintf("%s\n", probe);
    KEXPECT(log_tail_contains("deferred-probe\n")); /* logged (and on COM1) */
    KEXPECT_EQ(g->row, row);                        /* but not drawn */
    KEXPECT_EQ(g->col, col);
    KEXPECT_EQ(g->scrolls, scrolls);
    arch_irq_restore(flags);
    console_drain(); /* what the idle loop does */

    u32 at = g->row - 1;

    for (u32 i = 0; i < sizeof(probe) - 1; i++)
        KEXPECT_EQ(textgrid_cell(g, i, at), (u8)probe[i]);
    KEXPECT_EQ(screen_render_violations(), 0); /* over the whole boot so far */
}

KTEST(pat_entry_one_is_write_combining)
{
    if (!cpu_features()->pat)
        KTEST_SKIP("no PAT");
    KEXPECT_EQ(rdmsr(MSR_PAT), PAT_KERNEL);
    KEXPECT_EQ((rdmsr(MSR_PAT) >> 8) & 0xFF, PAT_WC);

    void *p = iomap(0xFEC00000ull, PAGE_SIZE_4K, VM_WRITE | VM_WC);
    u64 pa, pte;

    KEXPECT(p != NULL);
    KEXPECT(vmm_translate(vmm_kernel_space(), (uptr)p, &pa, &pte));
    KEXPECT((pte & PTE_PWT) && !(pte & PTE_PCD)); /* PAT index 1 */
}
