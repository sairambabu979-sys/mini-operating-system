// SPDX-License-Identifier: MIT
/*
 * The 8042 driver's start (kernel/drivers/i8042.c) against a model
 * controller, for what QEMU's cannot show: one that does not echo command
 * 0xD2, or echoes the byte changed, as real ones may. The keyboard tests
 * type through 0xD2, so then they must skip, and the keyboard still work.
 * Port I/O reaches the model through test_serial.c's host_inb/host_outb.
 */
#include "test.h"

#include <core/klog.h>
#include <drivers/i8042.h>

#include <string.h>

enum fake_kbd { ECHOES, IGNORED, CHANGED };

static struct {
    bool absent;          /* every read is 0xFF */
    enum fake_kbd d2;     /* what command 0xD2 does with its byte */
    u8 config, expecting; /* expecting: the command whose data byte comes next */
    u8 out[16];
    unsigned nout;
} kbc;

static u64 tsc;

u64 rdtsc(void)
{
    return tsc++;
}

u64 tsc_khz(void)
{
    return 1000;
}

void klog(enum log_level level, const char *fmt, ...)
{
    (void)level;
    (void)fmt;
}

static void reset(enum fake_kbd d2)
{
    memset(&kbc, 0, sizeof(kbc));
    kbc.d2 = d2;
    kbc.config = 0x47; /* as firmware leaves it: translation, system flag, both IRQs */
}

static void queue(u8 byte)
{
    if (kbc.nout < sizeof(kbc.out))
        kbc.out[kbc.nout++] = byte;
}

u8 kbc_inb(u16 port)
{
    if (kbc.absent)
        return 0xFF;
    if (port == 0x64)
        return kbc.nout ? 0x01 : 0x00; /* output buffer full; the input buffer is always empty */
    if (!kbc.nout)
        return 0;
    u8 byte = kbc.out[0];

    memmove(kbc.out, kbc.out + 1, --kbc.nout);
    return byte;
}

void kbc_outb(u16 port, u8 value)
{
    if (kbc.absent)
        return;
    if (port == 0x64) {
        if (value == 0x20)
            queue(kbc.config);
        kbc.expecting = value == 0x60 || value == 0xD2 ? value : 0;
        return;
    }
    u8 cmd = kbc.expecting;

    kbc.expecting = 0;
    if (cmd == 0x60)
        kbc.config = value;
    else if (cmd == 0xD2 && kbc.d2 != IGNORED)
        queue(kbc.d2 == ECHOES ? value : value ^ 0x80);
    else if (!cmd && value == 0xF4) /* to the keyboard: enable scanning */
        queue(0xFA);
}

TEST(i8042_finds_that_command_0xd2_echoes)
{
    u8 old_config, new_config;

    reset(ECHOES);
    EXPECT_TRUE(i8042_init(&old_config, &new_config));
    EXPECT_TRUE(i8042_can_fake_kbd());
    EXPECT_EQ(kbc.nout, 0); /* the echo was taken, not left for IRQ 1 */
}

TEST(i8042_keeps_the_keyboard_when_0xd2_is_not_echoed)
{
    u8 old_config, new_config;

    reset(IGNORED);
    EXPECT_TRUE(i8042_init(&old_config, &new_config));
    EXPECT_TRUE(!i8042_can_fake_kbd());
    EXPECT_EQ(old_config, 0x47);
    EXPECT_EQ(new_config & 0x73, 0x61); /* keyboard IRQ on, mouse clock off, translation on */
    EXPECT_EQ(kbc.config, new_config);
}

TEST(i8042_does_not_trust_0xd2_when_its_byte_comes_back_changed)
{
    u8 old_config, new_config;

    reset(CHANGED);
    EXPECT_TRUE(i8042_init(&old_config, &new_config));
    EXPECT_TRUE(!i8042_can_fake_kbd());
}

TEST(i8042_without_a_controller_cannot_fake_keys)
{
    u8 old_config, new_config;

    reset(ECHOES);
    EXPECT_TRUE(i8042_init(&old_config, &new_config)); /* one that echoes, first */
    kbc.absent = true;
    EXPECT_TRUE(!i8042_init(&old_config, &new_config));
    EXPECT_TRUE(!i8042_can_fake_kbd());
}
