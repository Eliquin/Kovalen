/*
 * serial.c - send text out of the COM1 serial port.
 *
 * WHY: The serial port is the simplest output device a PC has. It works even
 * when the screen code is broken, so it is the #1 debugging tool for kernel
 * developers. Everything our kernel prints is also copied here.
 *
 * In VMware you can connect the virtual serial port to a TEXT FILE on your
 * Windows host (see README.md). Then you can read the kernel's log even if
 * the virtual machine crashes.
 *
 * HOW: COM1 is a chip called a UART (16550). It has 8 registers, reached
 * through I/O ports 0x3F8 to 0x3FF.
 */
#include <stdint.h>
#include "arch/x86_64/io.h"
#include "drivers/driver_list.h"
#include <stdbool.h>
#include "drivers/serial.h"

#define COM1 0x3F8

/* Register offsets from the base port. */
#define REG_DATA        0   /* write a byte here to send it                   */
#define REG_INT_ENABLE  1   /* which events cause interrupts                   */
#define REG_FIFO_CTRL   2   /* small hardware buffer settings                  */
#define REG_LINE_CTRL   3   /* data format (bits per character, etc.)          */
#define REG_MODEM_CTRL  4   /* control signals                                 */
#define REG_LINE_STATUS 5   /* bit 5 = "ready to accept another byte"          */
#define REG_SCRATCH     7   /* a spare byte: used to see if a UART is there    */

#define LSR_THR_EMPTY   0x20 /* the transmit FIFO is completely empty          */
#define FIFO_DEPTH      16   /* 16550A transmit FIFO                            */

/*
 * How long to wait for the UART to take a byte, counted in status reads
 * (each an I/O access of about a microsecond): ~20 ms, far longer than a
 * 16-byte FIFO takes to drain at 115200 baud (1.4 ms). A UART that never
 * gets ready - VMware's serial port connected to a pipe nobody reads, or a
 * broken emulated chip - must cost the kernel a short delay, not a hang
 * (this runs with interrupts off, inside every kprintf and panic).
 */
#define READY_SPIN_LIMIT 20000

static bool     present;     /* a UART answered at COM1                      */
static bool     stuck;       /* it stopped draining: don't wait on it again  */
static unsigned fifo_room;   /* bytes we may still write without checking   */
static unsigned fifo_depth = 1;
static uint64_t written;      /* bytes handed to the UART, ever: a crash
                                 inside a crash watches it for progress */

void serial_init(void)
{
    /* Is there a UART at all? Its scratch register keeps what is written
     * to it; an empty port reads back all ones. Without one, every byte
     * would otherwise wait for a "ready" bit that never comes. */
    outb(COM1 + REG_SCRATCH, 0xA5);
    if (inb(COM1 + REG_SCRATCH) != 0xA5)
        return;
    outb(COM1 + REG_SCRATCH, 0x5A);
    if (inb(COM1 + REG_SCRATCH) != 0x5A)
        return;

    outb(COM1 + REG_INT_ENABLE, 0x00); /* no interrupts, we only send        */

    /*
     * Set the speed ("baud rate"). The UART's clock runs at 115200 ticks per
     * second; we set a divisor. Divisor 1 = 115200 baud (the fastest).
     * Setting bit 7 of the line control register (DLAB) temporarily turns
     * registers 0 and 1 into the low/high bytes of the divisor.
     */
    outb(COM1 + REG_LINE_CTRL, 0x80);  /* DLAB on                            */
    outb(COM1 + 0, 0x01);              /* divisor low byte  = 1              */
    outb(COM1 + 1, 0x00);              /* divisor high byte = 0              */

    /* 0x03 = 8 data bits, no parity, 1 stop bit ("8N1"), and DLAB off. */
    outb(COM1 + REG_LINE_CTRL, 0x03);

    outb(COM1 + REG_FIFO_CTRL, 0xC7);  /* enable + clear FIFOs, 14-byte level*/
    outb(COM1 + REG_MODEM_CTRL, 0x03); /* "data terminal ready" + "request to send" */

    /* Bits 6-7 of the interrupt identification register (same port as
     * FIFO control) read 11 when a working 16-byte FIFO is on (16550A and
     * every emulated UART). Then, each time the transmitter reports
     * "empty", 16 bytes can be written without asking again - one status
     * read per 16 bytes instead of per byte. Older chips: one at a time. */
    fifo_depth = (inb(COM1 + REG_FIFO_CTRL) & 0xC0) == 0xC0 ? FIFO_DEPTH : 1;
    fifo_room = 0;
    present = true;
    driver_attach(DRIVER_SERIAL, "COM1");
}

/*
 * Not locked: callers serialise output (kprintf's lock). A panic printing
 * without that lock can at worst miscount fifo_room and drop a byte - it
 * can never block.
 */
void serial_putc(char c)
{
    if (!present)
        return;
    /* Many terminals expect "\r\n" (carriage return + line feed). */
    if (c == '\n')
        serial_putc('\r');

    if (fifo_room == 0) {
        /* Wait (bounded) until the FIFO has drained completely. */
        unsigned spins = 0;
        while ((inb(COM1 + REG_LINE_STATUS) & LSR_THR_EMPTY) == 0) {
            /* Once stuck, check just once per byte: output resumes if the
             * other end starts reading again, at almost no cost if not. */
            if (stuck || ++spins > READY_SPIN_LIMIT) {
                stuck = true;
                return;                     /* drop the byte */
            }
            __asm__ volatile ("pause");
        }
        stuck = false;
        fifo_room = fifo_depth;
    }
    outb(COM1 + REG_DATA, (uint8_t)c);
    fifo_room--;
    __atomic_store_n(&written, written + 1, __ATOMIC_RELAXED);
}

uint64_t serial_bytes_written(void)
{
    return __atomic_load_n(&written, __ATOMIC_RELAXED);
}

void serial_write(const char *text)
{
    while (*text)
        serial_putc(*text++);
}
