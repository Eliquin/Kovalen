/*
 * timer_test.c - tests for the clock (timer.c) and the TSC hand-shake
 * (arch/x86_64/tsc.c).
 *
 * What matters most (debt K46): the clock is read from a counter, so it
 * keeps the right time while interrupts are off or lost, it never goes
 * backwards on any CPU, and all the counters agree on how long a second
 * is. The arithmetic and the calibration's choice are tested with made-up
 * numbers, including the noise QEMU without KVM produces.
 */
#include <stdint.h>
#include <stdbool.h>
#include "drivers/timer.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/tsc.h"
#include "sched/thread.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "test/ktest.h"

#define NS_PER_MS 1000000ull

/* --- the arithmetic -------------------------------------------------------- */

KTEST(clock_arithmetic_keeps_a_second_a_second)
{
    /* PM timer, HPET (14.318 and 100 MHz), PIT, and TSCs up to 5.2 GHz. */
    static const uint64_t rates[] = { 3579545, 14318180, 100000000, 1193182,
                                      2100000000ull, 2496000000ull, 5200000000ull };
    for (unsigned i = 0; i < sizeof rates / sizeof rates[0]; i++) {
        uint64_t factor = timer_scale_factor(1000000000ull, rates[i]);
        KCHECK(factor != 0);
        uint64_t second = timer_scale(rates[i], factor);
        KCHECK(second <= 1000000000ull && second >= 999999999ull);
        /* An hour of counts is an hour within 10 microseconds. */
        uint64_t hour = timer_scale(rates[i] * 3600, factor);
        KCHECK(hour <= 3600000000000ull && hour >= 3600000000000ull - 10000);
    }
    /* The PIT tick of last resort: 1193 / 1193182 s each. */
    uint64_t tick = timer_scale_factor(1000000000ull * 1193, 1193182);
    uint64_t thousand = timer_scale(1000, tick);
    KCHECK(thousand >= 999847000ull && thousand <= 999848000ull);

    /* a * b / c without overflow in the middle; refusals instead of a
     * divide error. */
    KCHECK_EQ(timer_muldiv(UINT64_MAX, 3, 3), UINT64_MAX);
    KCHECK_EQ(timer_muldiv(1ull << 40, 1ull << 40, 1ull << 50), 1ull << 30);
    KCHECK_EQ(timer_muldiv(5, 7, 0), 0);
    KCHECK_EQ(timer_muldiv(UINT64_MAX, UINT64_MAX, 1), 0);     /* doesn't fit */
    KCHECK_EQ(timer_scale_factor(1, 0), 0);
}

KTEST(tsc_offset_estimate_takes_the_middle_of_the_round_trip)
{
    KCHECK_EQ(tsc_offset_estimate(100, 1150, 200), 1000);
    KCHECK_EQ((uint64_t)tsc_offset_estimate(1000, 500, 1100), (uint64_t)-550);
    /* Across the 64-bit wrap of the new CPU's counter. */
    KCHECK_EQ(tsc_offset_estimate(UINT64_MAX - 9, 5, 10), 5);
}

/* K83: when IA32_TSC_ADJUST is written, and what is written. */
KTEST(tsc_adjust_is_written_only_on_real_hardware_that_has_it)
{
    KCHECK_EQ(tsc_adjust_choose(false, true, false), TSC_ADJUST_NOT_NEEDED);
    KCHECK_EQ(tsc_adjust_choose(false, false, true), TSC_ADJUST_NOT_NEEDED);
    KCHECK_EQ(tsc_adjust_choose(true, false, false), TSC_ADJUST_NO_MSR);
    KCHECK_EQ(tsc_adjust_choose(true, false, true), TSC_ADJUST_NO_MSR);
    KCHECK_EQ(tsc_adjust_choose(true, true, true), TSC_ADJUST_VIRTUAL);
    KCHECK_EQ(tsc_adjust_choose(true, true, false), TSC_ADJUST_WRITE);
    /* Every software-only case says why; nothing to say otherwise. */
    KCHECK(tsc_adjust_reason(TSC_ADJUST_NO_MSR)[0] != '\0');
    KCHECK(tsc_adjust_reason(TSC_ADJUST_VIRTUAL)[0] != '\0');
    KCHECK(tsc_adjust_reason(TSC_ADJUST_NO_EFFECT)[0] != '\0');
    KCHECK_EQ(tsc_adjust_reason(TSC_ADJUST_WRITE)[0], '\0');
}

KTEST(tsc_adjust_arithmetic_with_the_legion_offsets)
{
    /* The Legion 5's application processors (K82): about 4 032 841 600
     * counts (1.6 s) from processor 0's. The register moves the counter by
     * the change written, so the new value is the old one plus the offset,
     * in either direction and across the 64-bit wrap of the register. */
    const int64_t legion = -4032841600ll;
    KCHECK_EQ(tsc_adjust_target(0, legion), (uint64_t)legion);
    KCHECK_EQ(tsc_adjust_target(5000000000ull, legion), 5000000000ull - 4032841600ull);
    KCHECK_EQ(tsc_adjust_target((uint64_t)-100, 4032841600ll), 4032841500ull);
    KCHECK_EQ(tsc_adjust_target(12345, 0), 12345);

    /* Measured again after the write: within the error left - it worked;
     * the same offset again - the write did nothing (an emulator). */
    KCHECK(tsc_adjust_took_effect(legion, 20));
    KCHECK(tsc_adjust_took_effect(legion, -32));
    KCHECK(tsc_adjust_took_effect(-legion, 0));
    KCHECK(!tsc_adjust_took_effect(legion, legion + 30));
    KCHECK(!tsc_adjust_took_effect(-legion, -legion));
    KCHECK(!tsc_adjust_took_effect(INT64_MIN, INT64_MIN));   /* no overflow */
    KCHECK(tsc_adjust_took_effect(INT64_MIN, 0));
}

/* --- the calibration's choice ---------------------------------------------- */

/* Six moments 10 ms apart for a TSC of `hz`, each read cleanly (100
 * counts of bracket). */
static void clean_run(uint64_t hz, uint64_t *tsc, uint64_t *ns, uint64_t *bracket)
{
    for (unsigned i = 0; i < 6; i++) {
        ns[i] = 5000000000ull + i * 10 * NS_PER_MS;
        tsc[i] = 77777777ull + timer_muldiv(ns[i] - ns[0], hz, 1000000000ull);
        bracket[i] = 100;
    }
}

static uint64_t off_ppm(uint64_t got, uint64_t want)
{
    uint64_t d = got > want ? got - want : want - got;
    return timer_muldiv(d, 1000000, want);
}

KTEST(clock_calibration_survives_noisy_readings)
{
    const uint64_t hz = 2496000000ull;
    uint64_t tsc[6], ns[6], bracket[6];
    uint32_t spread;
    const char *method;

    clean_run(hz, tsc, ns, bracket);
    uint64_t rate = timer_calibration_result(tsc, ns, bracket, 6, &spread, &method);
    KCHECK(off_ppm(rate, hz) <= 1);
    KCHECK_STR_EQ(method, "whole run");

    /* A virtual CPU stopped in the middle of reading one boundary: that
     * reading is 2 ms late on the TSC and its bracket shows it. */
    clean_run(hz, tsc, ns, bracket);
    tsc[3] += hz / 500;
    bracket[3] = hz / 250;
    rate = timer_calibration_result(tsc, ns, bracket, 6, &spread, &method);
    KCHECK(off_ppm(rate, hz) <= 10);

    /* The same at the first boundary: the whole run can't be trusted, the
     * median window can. */
    clean_run(hz, tsc, ns, bracket);
    tsc[0] -= hz / 500;
    bracket[0] = hz / 250;
    rate = timer_calibration_result(tsc, ns, bracket, 6, &spread, &method);
    KCHECK(off_ppm(rate, hz) <= 10);
    KCHECK_STR_EQ(method, "median window");

    /* A late reading that the bracket did NOT catch (the reference chip
     * itself answered late) spoils two windows; the median ignores them. */
    clean_run(hz, tsc, ns, bracket);
    ns[2] += 3 * NS_PER_MS;
    rate = timer_calibration_result(tsc, ns, bracket, 6, &spread, &method);
    KCHECK(off_ppm(rate, hz) <= 10);
    KCHECK(spread > 100000);            /* and the disagreement is reported */

    /* A broken reference whose windows disagree wildly: no answer. */
    clean_run(hz, tsc, ns, bracket);
    ns[1] += 4 * NS_PER_MS;
    ns[2] += 1 * NS_PER_MS;
    ns[3] += 9 * NS_PER_MS;
    ns[4] += 2 * NS_PER_MS;
    KCHECK_EQ(timer_calibration_result(tsc, ns, bracket, 6, &spread, &method), 0);

    /* A reference that stood still, and too few moments. */
    clean_run(hz, tsc, ns, bracket);
    for (unsigned i = 0; i < 6; i++)
        ns[i] = ns[0];
    KCHECK_EQ(timer_calibration_result(tsc, ns, bracket, 6, &spread, &method), 0);
    KCHECK_EQ(timer_calibration_result(tsc, ns, bracket, 1, &spread, &method), 0);
}

/* --- the real counters ----------------------------------------------------- */

/* Every counter at (nearly) the same moment. Under emulation the host may
 * stop this virtual CPU between two readings, so a sample that took more
 * than 200 us is taken again (a few times at most). Returns the clock. */
static uint64_t sample_counters(uint64_t *out)
{
    uint64_t clock = 0;
    for (int tries = 0; tries < 20; tries++) {
        uint64_t flags = irq_save();
        clock = timer_uptime_ns();
        for (int c = 0; c < TIMER_CLOCK_TICKS; c++)
            out[c] = timer_clock_read_ns((enum timer_clock)c);
        uint64_t took = timer_uptime_ns() - clock;
        irq_restore(flags);
        if (took < 200000)
            break;
    }
    return clock;
}

KTEST(clock_counters_agree_on_how_long_a_second_is)
{
    enum timer_clock clock = timer_clock_kind();
    KCHECK(timer_clock_available(clock));
    uint64_t start[TIMER_CLOCK_COUNT], end[TIMER_CLOCK_COUNT];
    uint64_t uptime_start = sample_counters(start);
    thread_sleep_ms(300);
    uint64_t uptime_end = sample_counters(end);

    /* The yardstick is the clock - unless the clock counts ticks (no
     * counter on this machine, or "clock=ticks"): ticks may be lost, which
     * is the point of the counters, so then the first counter is it. */
    uint64_t elapsed = uptime_end - uptime_start;
    if (clock == TIMER_CLOCK_TICKS) {
        int first = 0;
        while (first < TIMER_CLOCK_TICKS && !timer_clock_available((enum timer_clock)first))
            first++;
        if (first == TIMER_CLOCK_TICKS)
            return;                     /* nothing to compare */
        elapsed = end[first] - start[first];
    }
    KCHECK(elapsed >= 300 * NS_PER_MS);
    kprintf("(clock: %s;", timer_clock_name(clock));
    for (int c = 0; c < TIMER_CLOCK_TICKS; c++) {
        if (!timer_clock_available((enum timer_clock)c))
            continue;
        uint64_t counted = end[c] - start[c];
        kprintf(" %s %lu us", timer_clock_name((enum timer_clock)c), counted / 1000);
        /* Within 0.5% and the time the readings themselves took. */
        uint64_t allowed = elapsed / 200 + 2 * NS_PER_MS;
        KCHECK(counted + allowed >= elapsed && counted <= elapsed + allowed);
    }
    kprintf(") ");
}

/* Spin for `ms` with interrupts off, timed by a counter read directly
 * (not by the clock under test). False if there is no counter to read. */
static bool spin_with_interrupts_off(uint64_t ms)
{
    enum timer_clock counter = TIMER_CLOCK_COUNT;
    for (int c = 0; c < TIMER_CLOCK_TICKS && counter == TIMER_CLOCK_COUNT; c++)
        if (timer_clock_available((enum timer_clock)c))
            counter = (enum timer_clock)c;
    if (counter == TIMER_CLOCK_COUNT)
        return false;
    uint64_t flags = irq_save();
    uint64_t start = timer_clock_read_ns(counter);
    while (timer_clock_read_ns(counter) - start < ms * NS_PER_MS) {
        smp_service_requests();             /* don't hold up other CPUs */
        cpu_relax();
    }
    irq_restore(flags);
    return true;
}

KTEST(clock_keeps_counting_while_interrupts_are_off)
{
    if (timer_clock_kind() == TIMER_CLOCK_TICKS)
        return;                 /* no counter on this machine: nothing to show */
    /* Not a single tick interrupt can arrive here for 40 ms - which is
     * what a host that stops a virtual CPU looks like. The clock must have
     * moved on by all of it. */
    uint64_t before = timer_uptime_ms();
    KCHECK(spin_with_interrupts_off(40));
    uint64_t after = timer_uptime_ms();
    /* At least all of it. (More only if the host stopped this virtual
     * CPU around the spin; a second is a generous bound for that.) */
    KCHECK(after - before >= 39 && after - before <= 1000);
}

/* Every CPU reads the clock as fast as it can and checks it never sees
 * less than the largest value any CPU has seen BEFORE its own reading. */
static volatile uint64_t largest_seen;
static volatile uint32_t backwards;
static volatile uint32_t readers_done;

static int read_clock_hard(void *argument)
{
    (void)argument;
    uint64_t end = timer_uptime_ms() + 300;
    uint64_t mine = 0;
    while (timer_uptime_ms() < end) {
        for (int i = 0; i < 1000; i++) {
            uint64_t seen = __atomic_load_n(&largest_seen, __ATOMIC_SEQ_CST);
            uint64_t now = timer_uptime_ns();
            if (now < seen || now < mine)
                __atomic_add_fetch(&backwards, 1, __ATOMIC_RELAXED);
            mine = now;
            while (now > seen && !__atomic_compare_exchange_n(&largest_seen, &seen, now, false,
                                                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                ;
        }
    }
    __atomic_add_fetch(&readers_done, 1, __ATOMIC_SEQ_CST);
    return 0;
}

KTEST(clock_never_goes_backwards_on_any_cpu)
{
    enum { MAX = 8 };
    struct sched_stats stats;
    sched_get_stats(&stats);
    uint32_t count = stats.cpus < 2 ? 2 : (stats.cpus < MAX ? stats.cpus : MAX);
    largest_seen = 0;
    backwards = 0;
    readers_done = 0;
    struct thread *threads[MAX];
    for (uint32_t i = 0; i < count; i++)
        threads[i] = thread_create("clock reader", read_clock_hard, NULL);
    for (uint32_t i = 0; i < count; i++)
        if (threads[i] != NULL)
            thread_join(threads[i]);
    for (uint32_t i = 0; i < count; i++)
        KCHECK(threads[i] != NULL);
    KCHECK_EQ(readers_done, count);
    KCHECK_EQ(backwards, 0);
}

KTEST(every_cpu_compared_its_tsc_with_the_boot_cpu)
{
    uint64_t online = smp_online_cpus();
    for (uint32_t i = 1; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || !(online & (1ull << i)))
            continue;
        KCHECK(c->tsc_sync_state != TSC_SYNC_NOT_RUN);
        if (c->tsc_sync_state == TSC_SYNC_FAILED) {
            /* Then the clock must not be built on per-CPU counters, if
             * there was anything else to build it on. */
            KCHECK(timer_clock_kind() != TIMER_CLOCK_TSC ||
                   (!timer_clock_available(TIMER_CLOCK_HPET) &&
                    !timer_clock_available(TIMER_CLOCK_PM)));
        } else if (c->tsc_sync_state == TSC_SYNC_IN_STEP) {
            KCHECK_EQ(c->tsc_offset, 0);
        }
        /* TSC_ADJUST moved a counter only where it was written, and the
         * value left there is what the once-a-minute check expects. */
        KCHECK(c->tsc_adjusted == 0 || c->tsc_adjust_choice == TSC_ADJUST_WRITE);
        if (c->tsc_adjust_choice == TSC_ADJUST_WRITE || c->tsc_adjust_choice == TSC_ADJUST_NO_EFFECT)
            KCHECK(c->tsc_adjust_watched);
        if (c->tsc_adjust_watched)
            KCHECK_EQ(c->tsc_adjust_repairs, 0);
    }
}

KTEST(clock_moves_to_another_counter_without_a_jump)
{
    /* Every problem is noted and checked only after the original counter
     * is back: a failed check must not leave the clock on a test choice. */
    enum timer_clock original = timer_clock_kind();
    int switched = 0, refused = 0, jumped = 0, slow = 0;
    uint64_t worst_jump = 0, worst_elapsed = 0;
    for (int c = 0; c < TIMER_CLOCK_TICKS; c++) {
        if (!timer_clock_available((enum timer_clock)c))
            continue;
        uint64_t before = timer_uptime_ns();
        if (!timer_clock_switch((enum timer_clock)c) || timer_clock_kind() != (enum timer_clock)c) {
            refused++;
            continue;
        }
        uint64_t after = timer_uptime_ns();
        if (after < before || after - before >= 100 * NS_PER_MS) {
            jumped++;
            worst_jump = after - before;
        }
        /* And it keeps time on the new counter. */
        uint64_t start = timer_uptime_ms();
        spin_with_interrupts_off(20);
        uint64_t elapsed = timer_uptime_ms() - start;
        if (elapsed < 19 || elapsed > 1000) {
            slow++;
            worst_elapsed = elapsed;
        }
        switched++;
    }
    bool restored = timer_clock_switch(original);
    KCHECK(restored);
    KCHECK_EQ(timer_clock_kind(), original);
    KCHECK_EQ(refused, 0);
    KCHECK_EQ(jumped, 0);
    (void)worst_jump;
    KCHECK_EQ(slow, 0);
    (void)worst_elapsed;
    /* Asking for a counter that isn't there changes nothing. */
    KCHECK(!timer_clock_switch(TIMER_CLOCK_COUNT));
    KCHECK_EQ(timer_clock_kind(), original);
    KCHECK(switched > 0 || original == TIMER_CLOCK_TICKS);
}
