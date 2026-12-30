/*
 * console_worker_test.c - interrupt handlers never print themselves
 * (K1067, lib/kprintf.c "NOT IN INTERRUPT CONTEXT").
 *
 * Printing from an interrupt handler ran with interrupts off for as long
 * as the printing took: milliseconds for a line that scrolls the screen
 * (measured in QEMU: up to 4.6 ms on 1 CPU and 13.7 ms on 4 for one drain
 * of the parking area, 2.4 ms for one wheel step of the scrollback). Now
 * a handler parks its text and notes its scroll, and the console worker
 * prints them with interrupts on. These tests stand in for a handler by
 * raising this CPU's interrupt depth with interrupts off (what the
 * interrupt entry does), and hold the worker back so the state left by
 * the "handler" can be seen before the worker takes it.
 */
#include <stdint.h>
#include "lib/kprintf.h"
#include "lib/string.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "test/ktest.h"

#define MESSAGE_LINES 16                /* 16 lines of 64: 1 KiB */

/* Print MESSAGE_LINES lines as a handler would; the bytes parked right
 * after (still "in the handler", so nothing else on this CPU ran). */
static size_t print_as_a_handler(const char *tag)
{
    uint64_t flags = irq_save();
    this_cpu_irq_enter();
    for (unsigned i = 0; i < MESSAGE_LINES; i++)
        kprintf("%s %02u: printed in an interrupt handler, by the worker\n", tag, i);
    size_t parked = console_parked_bytes();
    this_cpu_irq_exit();
    irq_restore(flags);
    return parked;
}

static bool parked_drained_within(uint64_t ms)
{
    uint64_t end = timer_uptime_ms() + ms;
    while (console_parked_bytes() != 0) {
        if (timer_uptime_ms() > end)
            return false;
        thread_sleep_ms(5);
    }
    return true;
}

KTEST(an_interrupt_handlers_text_is_printed_by_the_console_worker)
{
    KCHECK(console_worker_runs());
    bool was = console_worker_pause_for_tests(true);
    /* The console is free, but the handler only parks: about a kilobyte,
     * all of it still waiting (before K1067 it was printed right there,
     * with interrupts off, and nothing was left). */
    size_t parked = print_as_a_handler("k1067a");
    /* The worker prints it once it may (let go before any check: a
     * failed check ends the test). */
    console_worker_pause_for_tests(was);
    KCHECK(parked >= MESSAGE_LINES * 50);
    KCHECK(parked_drained_within(2000));
}

KTEST(a_starved_console_worker_lets_the_handler_print)
{
    bool was = console_worker_pause_for_tests(true);
    uint64_t limit = console_starved_ms_for_tests(10);
    size_t first = print_as_a_handler("k1067b");
    thread_sleep_ms(30);                /* longer than the limit */
    /* The worker didn't come (held back): a broken machine's messages
     * must still get out, so this handler prints everything itself -
     * the old text and all its own lines, not only the first. */
    size_t second = print_as_a_handler("k1067c");
    console_starved_ms_for_tests(limit);
    console_worker_pause_for_tests(was);
    KCHECK(first > 0);
    KCHECK_EQ(second, 0);
    KCHECK(parked_drained_within(2000));
    thread_sleep_ms(50);                /* the worker's turn to run */
    /* The worker ran again: the next handler only parks. */
    KCHECK(console_worker_pause_for_tests(true) == was);
    size_t third = print_as_a_handler("k1067d");
    console_worker_pause_for_tests(was);
    KCHECK(third > 0);
    KCHECK(parked_drained_within(2000));
}

KTEST(a_scroll_from_an_interrupt_handler_is_drawn_by_the_worker)
{
    /* The test machine has a screen, and nothing has lent it out. */
    KCHECK(screen_width() != 0 && !screen_console_detached());
    if (screen_width() == 0 || screen_console_detached())
        return;
    /* Enough lines above to scroll back through. */
    for (unsigned i = 0; i < 60; i++)
        kprintf("k1067 scrollback line %u\n", i);
    console_scroll(INT64_MIN);
    console_catch_up();
    KCHECK_EQ(screen_scrollback_offset(), 0);
    bool was = console_worker_pause_for_tests(true);
    uint64_t flags = irq_save();
    this_cpu_irq_enter();
    console_scroll(3);                  /* a wheel step, as input.c notes it */
    console_catch_up();
    uint64_t in_handler = screen_scrollback_offset();
    this_cpu_irq_exit();
    irq_restore(flags);
    console_worker_pause_for_tests(was);
    /* Not repainted in the handler (a whole window, interrupts off)... */
    KCHECK_EQ(in_handler, 0);
    /* ... but by the worker, at once when it may. */
    uint64_t end = timer_uptime_ms() + 2000;
    while (screen_scrollback_offset() == 0 && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    KCHECK_EQ(screen_scrollback_offset(), 3);
    console_scroll(INT64_MIN);
    console_catch_up();
    KCHECK_EQ(screen_scrollback_offset(), 0);
}
