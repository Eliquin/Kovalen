/*
 * pic.c - the 8259 PIC (Programmable Interrupt Controller).
 *
 * Devices cannot talk to the CPU directly. They send a signal on an "IRQ
 * line" to the PIC, and the PIC interrupts the CPU. A PC has two PICs chained
 * together, giving 16 IRQ lines:
 *
 *   IRQ 0  timer            IRQ 8  real-time clock
 *   IRQ 1  keyboard         IRQ 12 PS/2 mouse
 *   IRQ 2  (link to 2nd PIC) IRQ 14/15 old hard disk controllers
 *   IRQ 4  serial port COM1 ...
 *
 * PROBLEM: by default the PIC sends IRQ 0-7 as interrupt numbers 8-15, which
 * clash with CPU exceptions (8 = double fault!). So the first thing we do is
 * "remap" it: IRQ 0-15 become interrupt numbers 32-47.
 *
 * (Modern PCs use a newer controller called the APIC. The old PIC is still
 * emulated by every PC and by VMware, and it is much simpler to learn.)
 */
#include <stdint.h>
#include "io.h"
#include "pic.h"

#define PIC1_COMMAND 0x20       /* first ("master") PIC */
#define PIC1_DATA    0x21
#define PIC2_COMMAND 0xA0       /* second ("slave") PIC */
#define PIC2_DATA    0xA1

#define PIC_EOI      0x20       /* "end of interrupt" command */

void pic_init(void)
{
    /*
     * The PIC is configured with a fixed sequence of 4 "initialization
     * command words" (ICW1-ICW4). This sequence is from the chip's datasheet.
     */

    /* ICW1: start initialization, and say that ICW4 will follow. */
    outb(PIC1_COMMAND, 0x11); io_wait();
    outb(PIC2_COMMAND, 0x11); io_wait();

    /* ICW2: the new interrupt numbers. PIC1 starts at 32, PIC2 at 40. */
    outb(PIC1_DATA, 32); io_wait();
    outb(PIC2_DATA, 40); io_wait();

    /* ICW3: how they are wired. PIC1: "PIC2 is on my line 2" (bit 2 = 0x04).
     * PIC2: "I am connected to line 2" (value 2). */
    outb(PIC1_DATA, 0x04); io_wait();
    outb(PIC2_DATA, 0x02); io_wait();

    /* ICW4: use 8086 mode (the normal mode for PCs). */
    outb(PIC1_DATA, 0x01); io_wait();
    outb(PIC2_DATA, 0x01); io_wait();

    /*
     * "Mask" (block) every IRQ for now. A 1 bit = blocked. Drivers unblock
     * their own IRQ when they are ready, using pic_unmask(). We keep IRQ 2
     * open on PIC1, because that is where PIC2 is connected.
     */
    outb(PIC1_DATA, 0xFF & ~(1 << 2));
    outb(PIC2_DATA, 0xFF);
}

/* Allow one IRQ line through. */
void pic_unmask(int irq)
{
    uint16_t port = PIC1_DATA;
    if (irq >= 8) {
        port = PIC2_DATA;
        irq -= 8;
    }
    uint8_t mask = inb(port);
    outb(port, mask & ~(1 << irq));
}

/*
 * After handling an IRQ we MUST tell the PIC "done", or it will never send
 * that IRQ (or any lower-priority one) again. IRQs 8-15 go through both PICs,
 * so both need to be told.
 */
void pic_send_eoi(int irq)
{
    if (irq >= 8)
        outb(PIC2_COMMAND, PIC_EOI);
    outb(PIC1_COMMAND, PIC_EOI);
}
