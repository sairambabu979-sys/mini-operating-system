// SPDX-License-Identifier: MIT
/*
 * 8254 PIT. See <drivers/pit.h>.
 */
#include <arch/io.h>
#include <arch/irqflags.h>
#include <core/spinlock.h>
#include <drivers/pit.h>

#define PIT_CH0_DATA 0x40
#define PIT_CH2_DATA 0x42
#define PIT_CMD      0x43
#define PORT_B       0x61 /* bit 0: channel 2 gate, bit 1: speaker, bit 5: channel 2 output */

#define CMD_CH0_MODE2  0x34 /* channel 0, lobyte/hibyte, rate generator, binary */
#define CMD_CH0_MODE0  0x30 /* channel 0, lobyte/hibyte, interrupt on terminal count */
#define CMD_CH2_MODE0  0xB0 /* channel 2, lobyte/hibyte, interrupt on terminal count */
#define CMD_LATCH_CH0  0x00
#define PORT_B_GATE2   0x01
#define PORT_B_SPEAKER 0x02
#define PORT_B_OUT2    0x20

static u16 divisor;
/* Channel 0's two-byte transfers: no other CPU or handler may come between the bytes. */
static struct spinlock lock = SPINLOCK_INIT("pit");

static void load_ch0(u8 cmd, u16 count)
{
    irqflags_t flags = spin_lock_irqsave(&lock);

    outb(PIT_CMD, cmd);
    outb(PIT_CH0_DATA, count & 0xFF);
    outb(PIT_CH0_DATA, count >> 8);
    spin_unlock_irqrestore(&lock, flags);
}

void pit_start_periodic(u16 d)
{
    divisor = d;
    load_ch0(CMD_CH0_MODE2, d);
}

void pit_stop(void)
{
    load_ch0(CMD_CH0_MODE0, 1);
}

u16 pit_divisor(void)
{
    return divisor;
}

u16 pit_read_counter(void)
{
    irqflags_t flags = spin_lock_irqsave(&lock);

    outb(PIT_CMD, CMD_LATCH_CH0);
    u8 lo = inb(PIT_CH0_DATA);
    u8 hi = inb(PIT_CH0_DATA);

    spin_unlock_irqrestore(&lock, flags);
    return (u16)(hi << 8 | lo);
}

void pit_oneshot_start(u16 count)
{
    /* Gate on, speaker off; mode 0 drives the output low until the count runs out. */
    outb(PORT_B, (inb(PORT_B) & ~PORT_B_SPEAKER) | PORT_B_GATE2);
    outb(PIT_CMD, CMD_CH2_MODE0);
    outb(PIT_CH2_DATA, count & 0xFF);
    outb(PIT_CH2_DATA, count >> 8);
}

bool pit_oneshot_done(void)
{
    return inb(PORT_B) & PORT_B_OUT2;
}

bool pit_present(void)
{
    pit_oneshot_start(1193); /* 1 ms */
    if (pit_oneshot_done())
        return false; /* no 8254: port 0x61 floats high */

    /*
     * And it must count: a clock-gated 8254 answers but never runs out,
     * and as the tick on the 8259 path it would hang the first wait
     * silently. A port read takes about a microsecond on hardware, so a
     * million of them allow the 1 ms count a thousand times over.
     */
    for (u32 i = 0; i < 1000000; i++)
        if (pit_oneshot_done())
            return true;
    return false;
}
