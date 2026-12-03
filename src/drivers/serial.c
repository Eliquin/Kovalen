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
#include "drivers/serial.h"

#define COM1 0x3F8

/* Register offsets from the base port. */
#define REG_DATA        0   /* write a byte here to send it                   */
#define REG_INT_ENABLE  1   /* which events cause interrupts                   */
#define REG_FIFO_CTRL   2   /* small hardware buffer settings                  */
#define REG_LINE_CTRL   3   /* data format (bits per character, etc.)          */
#define REG_MODEM_CTRL  4   /* control signals                                 */
#define REG_LINE_STATUS 5   /* bit 5 = "ready to accept another byte"          */

void serial_init(void)
{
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
}

void serial_putc(char c)
{
    /* Many terminals expect "\r\n" (carriage return + line feed). */
    if (c == '\n')
        serial_putc('\r');

    /* Wait until the UART can take another byte (bit 5 of line status). */
    while ((inb(COM1 + REG_LINE_STATUS) & 0x20) == 0)
        ;

    outb(COM1 + REG_DATA, (uint8_t)c);
}

void serial_write(const char *text)
{
    while (*text)
        serial_putc(*text++);
}
