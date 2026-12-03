/*
 * timer.c - our first real driver: the PIT (Programmable Interval Timer).
 *
 * The PIT is a chip with a crystal that ticks 1,193,182 times per second.
 * We give it a "divisor" N, and it fires IRQ 0 every N crystal ticks.
 * With N = 1193 we get an interrupt about 1000 times per second.
 *
 * Every interrupt we add 1 to a counter, so the kernel knows how much time
 * has passed - and we tell the scheduler, which uses the tick to switch
 * threads and to wake sleeping ones.
 *
 * WHY "ABOUT" 1000?
 * 1193182 / 1193 = 1000.15 interrupts per second, not exactly 1000 (the
 * divisor must be a whole number). Treating each tick as exactly 1 ms
 * would make the clock gain 13 seconds per day. So conversions between
 * ticks and milliseconds use the real numbers (PIT_FREQUENCY / divisor).
 */
#include <stdint.h>
#include "arch/x86_64/io.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/pic.h"
#include "drivers/timer.h"
#include "sched/thread.h"

#define PIT_FREQUENCY 1193182ull
#define PIT_CHANNEL0  0x40      /* the counter connected to IRQ 0 */
#define PIT_COMMAND   0x43

/* Rounded to the nearest whole number: 1193. */
#define PIT_DIVISOR   ((PIT_FREQUENCY + TIMER_HZ / 2) / TIMER_HZ)
_Static_assert(PIT_DIVISOR > 0 && PIT_DIVISOR <= 65535, "PIT divisor must fit in 16 bits");

/*
 * "volatile" tells the compiler: this value changes behind your back (in an
 * interrupt), so always really read it from memory, never assume it's the
 * same as last time. Forgetting this is a classic kernel bug.
 * A 64-bit read or write is a single instruction on x86-64, so a reader
 * can never see a half-updated value.
 */
static volatile uint64_t ticks;

/* Runs ~1000 times per second, from interrupt_handler() in idt.c. */
static void timer_irq(struct interrupt_frame *frame)
{
    (void)frame;        /* unused; this line avoids a compiler warning */
    uint64_t now = ticks + 1;
    ticks = now;
    sched_tick(now);
}

void timer_init(void)
{
    /*
     * Command byte 0x36 = 0011 0110:
     *   bits 6-7 = 00  channel 0
     *   bits 4-5 = 11  we will send the divisor as low byte, then high byte
     *   bits 1-3 = 011 mode 3, "square wave": repeat forever
     *   bit 0    = 0   count in binary
     */
    outb(PIT_COMMAND, 0x36);
    outb(PIT_CHANNEL0, PIT_DIVISOR & 0xFF);         /* low byte  */
    outb(PIT_CHANNEL0, (PIT_DIVISOR >> 8) & 0xFF);  /* high byte */

    irq_register(0, timer_irq);
    pic_unmask(0);
}

uint64_t timer_ticks(void)
{
    return ticks;
}

/* One tick lasts PIT_DIVISOR / PIT_FREQUENCY seconds. The products below
 * only overflow after hundreds of years of uptime. */
uint64_t timer_ticks_to_ms(uint64_t count)
{
    return count * PIT_DIVISOR * 1000 / PIT_FREQUENCY;
}

uint64_t timer_ms_to_ticks(uint64_t milliseconds)
{
    /* Huge values (e.g. "wait forever" passed by mistake) would overflow
     * the multiplication; clamp them to ~500 years instead. */
    const uint64_t limit = 1ull << 44;
    if (milliseconds > limit)
        milliseconds = limit;
    uint64_t denominator = PIT_DIVISOR * 1000;
    return (milliseconds * PIT_FREQUENCY + denominator - 1) / denominator;
}

uint64_t timer_uptime_ms(void)
{
    return timer_ticks_to_ms(ticks);
}

uint64_t timer_deadline_ms(uint64_t milliseconds)
{
    return ticks + timer_ms_to_ticks(milliseconds) + 1;
}
