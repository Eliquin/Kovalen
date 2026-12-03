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
#include "arch/x86_64/io.h"
#include "arch/x86_64/pic.h"
#include "arch/x86_64/cpu.h"
#include "lib/panic.h"
#include "sync/spinlock.h"

#define PIC1_COMMAND 0x20       /* first ("master") PIC */
#define PIC1_DATA    0x21
#define PIC2_COMMAND 0xA0       /* second ("slave") PIC */
#define PIC2_DATA    0xA1

#define PIC_EOI      0x20       /* "end of interrupt" command */
#define PIC_READ_ISR 0x0B       /* "tell me which IRQs are being served" */

/* The mask registers are changed by read-modify-write, from any CPU: one
 * lock, or two CPUs masking different lines could undo each other's
 * change. (EOI and the spurious check run only on the boot CPU, inside
 * the interrupt the PIC delivered there, and need no lock.) */
static struct spinlock pic_lock = SPINLOCK_INIT("8259 PIC");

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
    KASSERT(irq >= 0 && irq < 16);
    uint64_t flags = spin_lock_irqsave(&pic_lock);
    uint16_t port = PIC1_DATA;
    if (irq >= 8) {
        /* IRQs 8-15 reach the CPU through IRQ 2 of the first PIC (the
         * "cascade"), so that one must be open too. */
        outb(PIC1_DATA, inb(PIC1_DATA) & ~(1 << 2));
        port = PIC2_DATA;
        irq -= 8;
    }
    uint8_t mask = inb(port);
    outb(port, mask & ~(1 << irq));
    spin_unlock_irqrestore(&pic_lock, flags);
}

void pic_mask(int irq)
{
    KASSERT(irq >= 0 && irq < 16);
    uint64_t flags = spin_lock_irqsave(&pic_lock);
    uint16_t port = irq >= 8 ? PIC2_DATA : PIC1_DATA;
    outb(port, inb(port) | (1 << (irq & 7)));
    spin_unlock_irqrestore(&pic_lock, flags);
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

/* Read the "In-Service Register": one bit per IRQ currently being handled. */
static uint8_t read_isr(uint16_t command_port)
{
    outb(command_port, PIC_READ_ISR);
    return inb(command_port);
}

/*
 * SPURIOUS IRQs
 * If an IRQ signal disappears in the tiny moment between the PIC noticing
 * it and the CPU asking "which IRQ is it?", the PIC answers with its lowest
 * priority line: IRQ 7 (or IRQ 15 on the second PIC). No device actually
 * wants anything. We detect this by asking the PIC whether that IRQ is
 * REALLY being served (its In-Service bit is set).
 *
 * For a fake IRQ we must NOT send "end of interrupt" to that PIC (it isn't
 * expecting one). But a fake IRQ 15 did pass through the first PIC's line 2,
 * so the FIRST PIC still needs its EOI.
 */
bool pic_is_spurious(int irq)
{
    if (irq == 7 && !(read_isr(PIC1_COMMAND) & (1 << 7)))
        return true;
    if (irq == 15 && !(read_isr(PIC2_COMMAND) & (1 << 7))) {
        outb(PIC1_COMMAND, PIC_EOI);
        return true;
    }
    return false;
}
