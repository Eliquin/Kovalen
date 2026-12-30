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

/* ---- fresh review (30 December 2026), K1067 ---- */

/* One line parked as a handler would; the bytes parked right after. */
static size_t park_a_line_as_a_handler(unsigned n)
{
    uint64_t flags = irq_save();
    this_cpu_irq_enter();
    kprintf("k1067e %04u: a steady stream of interrupt-time text\n", n);
    size_t parked = console_parked_bytes();
    this_cpu_irq_exit();
    irq_restore(flags);
    return parked;
}

struct busy_console {
    size_t parked;
    uint64_t passes;
};

/* Runs with the console lock held: park text as a handler (the worker is
 * woken, on another CPU when there is one), then keep the console for a
 * while, as a long print does, and count the worker's passes meanwhile. */
static void hold_the_console(void *context)
{
    struct busy_console *busy = context;
    busy->parked = print_as_a_handler("k1067f");
    uint64_t before = console_worker_passes_for_tests();
    uint64_t end = timer_uptime_ns() + 30ull * 1000000ull;
    while (timer_uptime_ns() < end)
        cpu_relax();
    busy->passes = console_worker_passes_for_tests() - before;
}

KTEST(a_busy_console_does_not_make_the_console_worker_spin)
{
    /* Before the fix the worker looked again at once while another CPU
     * held the console: thousands of passes in 30 ms, a CPU burnt. Now
     * it sleeps 2 ms (or until a handler's wake) between looks. On one
     * CPU the worker can't run meanwhile at all; the check still holds. */
    struct busy_console busy = { 0, 0 };
    console_locked(hold_the_console, &busy);
    KCHECK(busy.parked > 0);
    KCHECK(busy.passes <= 40);
    KCHECK(parked_drained_within(2000));   /* printed after, by someone */
}

KTEST(a_steady_stream_the_worker_keeps_up_with_is_not_starved)
{
    /* Handlers keep the parking area topped up, so it is never empty, but
     * the worker prints all along. Before the fix the starved clock ran
     * from the area's last empty moment, so after the limit handlers fell
     * back to printing in their interrupt although the worker kept up. */
    uint64_t limit = console_starved_ms_for_tests(40);
    uint64_t starved_before = console_starved_count_for_tests();
    uint64_t end = timer_uptime_ms() + 400;
    unsigned lines = 0;
    while (timer_uptime_ms() < end) {
        if (console_parked_bytes() < 512)
            (void)park_a_line_as_a_handler(lines++);
        else
            thread_yield();
    }
    uint64_t starved = console_starved_count_for_tests() - starved_before;
    console_starved_ms_for_tests(limit);
    KCHECK(lines > 0);
    KCHECK_EQ(starved, 0);
    KCHECK(parked_drained_within(2000));
}
