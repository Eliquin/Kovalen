/*
 * timer.c - our first real driver: the PIT (Programmable Interval Timer).
 *
 * The PIT is a chip with a crystal that ticks 1,193,182 times per second.
 * We give it a "divisor" N, and it fires IRQ 0 every N ticks. With
 * N = 1193182 / 100 we get 100 interrupts per second, i.e. one every 10 ms.
 *
 * Each interrupt we add 1 to a counter. Now the kernel knows how much time
 * has passed. A real OS uses this same tick to switch between programs
 * ("multitasking") - that could be your next step!
 */
#include <stdint.h>
#include "io.h"
#include "idt.h"
#include "pic.h"
#include "timer.h"

#define PIT_FREQUENCY 1193182
#define PIT_CHANNEL0  0x40      /* the counter connected to IRQ 0 */
#define PIT_COMMAND   0x43

/*
 * "volatile" tells the compiler: this value changes behind your back (in an
 * interrupt), so always really read it from memory, never assume it's the
 * same as last time. Forgetting this is a classic kernel bug.
 */
static volatile uint64_t ticks;

/* Runs 100 times per second, from interrupt_handler() in idt.c. */
static void timer_irq(struct interrupt_frame *frame)
{
    (void)frame;        /* unused; this line avoids a compiler warning */
    ticks++;
}

void timer_init(void)
{
    uint16_t divisor = PIT_FREQUENCY / TIMER_HZ;

    /*
     * Command byte 0x36 = 0011 0110:
     *   bits 6-7 = 00  channel 0
     *   bits 4-5 = 11  we will send the divisor as low byte, then high byte
     *   bits 1-3 = 011 mode 3, "square wave": repeat forever
     *   bit 0    = 0   count in binary
     */
    outb(PIT_COMMAND, 0x36);
    outb(PIT_CHANNEL0, divisor & 0xFF);         /* low byte  */
    outb(PIT_CHANNEL0, (divisor >> 8) & 0xFF);  /* high byte */

    irq_register(0, timer_irq);
    pic_unmask(0);
}

uint64_t timer_ticks(void)
{
    return ticks;
}

void timer_sleep_ms(uint64_t milliseconds)
{
    uint64_t end = ticks + (milliseconds * TIMER_HZ) / 1000;
    while (ticks < end)
        cpu_halt();     /* sleep until the next interrupt, then check again */
}
