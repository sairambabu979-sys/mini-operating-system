// SPDX-License-Identifier: MIT
/*
 * 16550 UART driver. See <drivers/serial.h>: output polled, receive on
 * IRQ 4 through core/input.c.
 */
#include <arch/io.h>
#include <arch/irqflags.h>
#include <core/spinlock.h>
#include <drivers/serial.h>

#define COM1 0x3F8

/* Register offsets from the base port. */
enum {
    UART_DATA = 0, /* THR/RBR; divisor low when DLAB=1 */
    UART_IER = 1,  /* interrupt enable; divisor high when DLAB=1 */
    UART_FCR = 2,  /* FIFO control (write) */
    UART_LCR = 3,  /* line control */
    UART_MCR = 4,  /* modem control */
    UART_LSR = 5,  /* line status */
};

#define LCR_DLAB       0x80
#define LCR_8N1        0x03
#define FCR_ENABLE     0xC7 /* enable, clear RX/TX, 14-byte threshold */
#define MCR_DTR_RTS    0x03
#define MCR_OUT2       0x08 /* gates the IRQ line on PC hardware */
#define MCR_LOOPBACK   0x10
#define LSR_DATA_READY 0x01
#define LSR_OVERRUN    0x02
#define LSR_ERRORS     0x1C /* parity, framing, break */
#define LSR_THR_EMPTY  0x20
#define LSR_TX_IDLE    0x40 /* shift register empty too */
#define LSR_ABSENT     0xFF
#define IER_RDA        0x01 /* received data available */
#define TX_IDLE_SPINS  1000000
#define BAUD_DIVISOR   1 /* 115200 / 115200 */

static bool serial_present;
static struct serial_rx_stats rx_stats;

/*
 * Held for every use of the UART's registers and of the state here:
 * transmit polling (the console, on any CPU) and receive (IRQ 4) both read
 * the line status, and reading it clears its error bits. Only output
 * during a panic goes without it (serial_putc_unlocked()).
 */
static struct spinlock lock = SPINLOCK_INIT("serial");

/*
 * Reading the line status clears its receive-error bits, which describe
 * the byte at the head of the receive FIFO. Transmit polling reads it
 * too, so it keeps what it saw here for the drain to apply to that byte.
 * Both sides hold the lock.
 */
static u8 lsr_rx_seen;

static u8 read_lsr(void)
{
    u8 lsr = inb(COM1 + UART_LSR);

    if (lsr != LSR_ABSENT)
        lsr_rx_seen |= lsr & (LSR_OVERRUN | LSR_ERRORS);
    return lsr;
}

bool serial_init(void)
{
    bool ok = false;
    irqflags_t flags = spin_lock_irqsave(&lock);

    serial_present = false;
    outb(COM1 + UART_IER, 0x00);
    outb(COM1 + UART_LCR, LCR_DLAB);
    outb(COM1 + UART_DATA, BAUD_DIVISOR & 0xFF);
    outb(COM1 + UART_IER, BAUD_DIVISOR >> 8);
    outb(COM1 + UART_LCR, LCR_8N1);
    outb(COM1 + UART_FCR, FCR_ENABLE);

    /*
     * Loopback self-test: a byte written must read back unchanged, once the
     * line status says it has arrived (a bounded wait: there is no clock
     * yet). Normal mode again whatever happened: a port left in loopback
     * would swallow everything sent to it.
     */
    outb(COM1 + UART_MCR, MCR_LOOPBACK | MCR_OUT2 | MCR_DTR_RTS);
    outb(COM1 + UART_DATA, 0xAE);
    for (int polls = 0; polls < SERIAL_INIT_POLLS; polls++) {
        u8 lsr = inb(COM1 + UART_LSR);

        if (lsr == LSR_ABSENT)
            break;
        if (lsr & LSR_DATA_READY) {
            ok = inb(COM1 + UART_DATA) == 0xAE;
            break;
        }
    }
    outb(COM1 + UART_MCR, MCR_OUT2 | MCR_DTR_RTS);
    lsr_rx_seen = 0; /* no receive errors carried over from before a (re)init */
    serial_present = ok;
    spin_unlock_irqrestore(&lock, flags);
    return ok;
}

/*
 * One byte, once the transmitter has room, however long that takes: under
 * QEMU it waits while the host side is paused (Ctrl-S, a slow terminal)
 * and nothing is lost. A bound here was tried: any short enough to help on
 * a stuck UART drops output under QEMU's flow control (docs/design/
 * console.md). With no UART the status reads 0xFF, room included.
 */
static void serial_putc_raw(char c)
{
    while (!(read_lsr() & LSR_THR_EMPTY))
        ;
    outb(COM1 + UART_DATA, (u8)c);
}

static void put(char c)
{
    if (c == '\n')
        serial_putc_raw('\r');
    serial_putc_raw(c);
}

void serial_putc(char c)
{
    if (!serial_present)
        return;
    irqflags_t flags = spin_lock_irqsave(&lock);

    put(c);
    spin_unlock_irqrestore(&lock, flags);
}

void serial_putc_unlocked(char c)
{
    if (serial_present)
        put(c);
}

void serial_write(const char *s, usize len)
{
    for (usize i = 0; i < len; i++)
        serial_putc(s[i]);
}

bool serial_is_present(void)
{
    return serial_present;
}

void serial_rx_enable(void)
{
    irqflags_t flags = spin_lock_irqsave(&lock);

    outb(COM1 + UART_IER, IER_RDA);
    spin_unlock_irqrestore(&lock, flags);
}

void serial_rx_disable(void)
{
    irqflags_t flags = spin_lock_irqsave(&lock);

    outb(COM1 + UART_IER, 0x00);
    spin_unlock_irqrestore(&lock, flags);
}

void serial_rx_kick(void)
{
    irqflags_t flags = spin_lock_irqsave(&lock);

    outb(COM1 + UART_IER, 0x00);
    outb(COM1 + UART_IER, IER_RDA);
    spin_unlock_irqrestore(&lock, flags);
}

usize serial_rx_drain(u8 *buf, usize cap, bool *more, bool *dead)
{
    usize n = 0, taken = 0;
    irqflags_t flags = spin_lock_irqsave(&lock);

    *more = false;
    *dead = false;
    for (;;) {
        u8 lsr = inb(COM1 + UART_LSR);

        if (lsr == LSR_ABSENT) {
            *dead = true;
            break;
        }
        if (!(lsr & LSR_DATA_READY))
            break;
        if (taken == cap) { /* dropped bytes count: a stream of them must not hold the CPU */
            *more = true;
            break;
        }
        u8 byte = inb(COM1 + UART_DATA);

        taken++;
        lsr |= lsr_rx_seen; /* what transmit polling saw of this byte */
        lsr_rx_seen = 0;
        if (lsr & LSR_OVERRUN)
            rx_stats.overruns++;
        if (lsr & LSR_ERRORS) {
            rx_stats.errors++;
            continue;
        }
        buf[n++] = byte;
    }
    spin_unlock_irqrestore(&lock, flags);
    return n;
}

void serial_rx_get_stats(struct serial_rx_stats *out)
{
    irqflags_t flags = spin_lock_irqsave(&lock);

    *out = rx_stats;
    spin_unlock_irqrestore(&lock, flags);
}

/* Spins until the transmitter has sent everything; false if it never does. */
static bool wait_tx_idle(void)
{
    for (int spins = TX_IDLE_SPINS; spins; spins--)
        if (read_lsr() & LSR_TX_IDLE)
            return true;
    return false;
}

void serial_test_framing_error_seen(void)
{
    irqflags_t flags = spin_lock_irqsave(&lock);

    lsr_rx_seen |= 0x08; /* framing error */
    spin_unlock_irqrestore(&lock, flags);
}

bool serial_test_loopback_inject(const u8 *bytes, usize n)
{
    irqflags_t flags = spin_lock_irqsave(&lock);
    bool ok = n <= 14 && wait_tx_idle(); /* what the console sent last must go out, not loop back */

    if (ok)
        outb(COM1 + UART_MCR, MCR_LOOPBACK | MCR_OUT2 | MCR_DTR_RTS);
    for (usize i = 0; ok && i < n; i++) {
        outb(COM1 + UART_DATA, bytes[i]);
        ok = wait_tx_idle();
    }
    outb(COM1 + UART_MCR, MCR_OUT2 | MCR_DTR_RTS);
    spin_unlock_irqrestore(&lock, flags);
    return ok;
}
