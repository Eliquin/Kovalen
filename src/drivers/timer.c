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
#include "arch/x86_64/io.h"
#include "arch/x86_64/cpu.h"
#include "lib/panic.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/pic.h"
#include "drivers/timer.h"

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
    /* Sleeping needs the timer interrupt to wake us up. If interrupts are
     * off, we would sleep forever: that's a bug in the caller. */
    KASSERT(interrupts_enabled());

    /* Round UP, so sleep(1) waits at least 1 ms rather than not at all. */
    uint64_t wait_ticks = (milliseconds * TIMER_HZ + 999) / 1000;
    uint64_t end = ticks + wait_ticks;

    for (;;) {
        interrupts_disable();
        if (ticks >= end)
            break;
        /* Atomically re-enable interrupts and sleep (see cpu.h for why
         * this must be a single step). */
        cpu_enable_interrupts_and_halt();
    }
    interrupts_enable();
}
