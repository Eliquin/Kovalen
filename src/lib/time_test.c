/*
 * time_test.c - tests for the calendar arithmetic and the clock chip.
 */
#include "lib/time.h"
#include "lib/string.h"
#include "drivers/rtc.h"
#include "drivers/timer.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/smp.h"
#include "sched/thread.h"
#include "lib/kprintf.h"
#include "test/ktest.h"

static struct date_time make(int32_t y, uint8_t mo, uint8_t d, uint8_t h, uint8_t mi, uint8_t s)
{
    struct date_time dt = { .year = y, .month = mo, .day = d,
                            .hour = h, .minute = mi, .second = s };
    return dt;
}

KTEST(time_known_dates)
{
    struct date_time dt = make(1970, 1, 1, 0, 0, 0);
    KCHECK_EQ(time_to_unix(&dt), 0);

    dt = make(2000, 3, 1, 0, 0, 0);               /* just after a 400-year leap day */
    KCHECK_EQ(time_to_unix(&dt), 951868800);

    dt = make(2038, 1, 19, 3, 14, 8);             /* the famous 32-bit overflow */
    KCHECK_EQ(time_to_unix(&dt), 2147483648ll);

    dt = make(1969, 12, 31, 23, 59, 59);          /* before 1970: negative */
    KCHECK_EQ(time_to_unix(&dt), -1);

    time_from_unix(1764720000, &dt);              /* 2025-12-03 00:00:00, a Wednesday */
    KCHECK_EQ(dt.year, 2025);
    KCHECK_EQ(dt.month, 12);
    KCHECK_EQ(dt.day, 3);
    KCHECK_EQ(dt.weekday, 3);

    time_from_unix(-1, &dt);
    KCHECK_EQ(dt.year, 1969);
    KCHECK_EQ(dt.second, 59);
    KCHECK_EQ(dt.weekday, 3);                     /* Wednesday */
}

KTEST(time_leap_years)
{
    KCHECK(time_is_leap_year(2024));
    KCHECK(!time_is_leap_year(2025));
    KCHECK(!time_is_leap_year(1900));             /* every 100th: no  */
    KCHECK(time_is_leap_year(2000));              /* every 400th: yes */
    KCHECK_EQ(time_days_in_month(2024, 2), 29);
    KCHECK_EQ(time_days_in_month(2023, 2), 28);

    struct date_time bad = make(2023, 2, 29, 0, 0, 0);
    KCHECK(!time_is_valid(&bad));
    bad = make(2024, 4, 31, 0, 0, 0);
    KCHECK(!time_is_valid(&bad));
    bad = make(2024, 13, 1, 0, 0, 0);
    KCHECK(!time_is_valid(&bad));
}

KTEST(time_round_trips_every_day_for_centuries)
{
    /* From 1900 to 2200, day by day: date -> unix -> date must match, and
     * consecutive days must be exactly 86400 seconds apart. */
    struct date_time dt = make(1900, 1, 1, 12, 34, 56);
    int64_t previous = time_to_unix(&dt) - 86400;
    uint8_t previous_weekday = 0;
    bool first = true;

    while (dt.year < 2200) {
        int64_t t = time_to_unix(&dt);
        KCHECK_EQ(t - previous, 86400);

        struct date_time back;
        time_from_unix(t, &back);
        KCHECK_EQ(back.year, dt.year);
        KCHECK_EQ(back.month, dt.month);
        KCHECK_EQ(back.day, dt.day);
        KCHECK_EQ(back.hour, 12);
        KCHECK_EQ(back.second, 56);
        if (!first)
            KCHECK_EQ(back.weekday, (previous_weekday + 1) % 7);
        previous_weekday = back.weekday;
        first = false;
        previous = t;

        /* Next day, by hand. */
        if (++dt.day > time_days_in_month(dt.year, dt.month)) {
            dt.day = 1;
            if (++dt.month > 12) {
                dt.month = 1;
                dt.year++;
            }
        }
    }
}

KTEST(time_format_is_fixed_width)
{
    struct date_time dt;
    time_from_unix(951868800 + 3 * 3600 + 4 * 60 + 5, &dt);
    char text[TIME_STRING_SIZE];
    time_format(&dt, text);
    KCHECK_STR_EQ(text, "Wed 2000-03-01 03:04:05");
}

KTEST(rtc_gives_a_plausible_date)
{
    /* QEMU's clock follows the host's. Any valid date after this code was
     * written is plausible; a broken driver would give garbage. */
    struct date_time dt;
    KCHECK_EQ(rtc_read(&dt), 0);
    KCHECK(time_is_valid(&dt));
    KCHECK(dt.year >= 2024 && dt.year < 2200);

    int64_t now;
    KCHECK(time_now(&now));
    int64_t direct = time_to_unix(&dt);
    /* time_now (boot reading + timer) and a fresh reading agree closely. */
    KCHECK(now - direct <= 2 && direct - now <= 2);
}

/* --- the clock against the real-time clock (debt K46) ---------------------- */

/*
 * Threads that keep interrupts off on every CPU for 10 ms at a time, with
 * 1 ms breaks: in those 11 ms at most one or two tick interrupts get
 * through. A clock that counted ticks lost about 90% of the time this
 * way (the bug K46 describes, seen under emulation when a host stops a
 * virtual CPU); one read from a counter loses nothing.
 */
static volatile bool hogs_stop;

/* The first counter the clock could use, read directly. */
static enum timer_clock spin_counter(void)
{
    for (int c = 0; c < TIMER_CLOCK_TICKS; c++)
        if (timer_clock_available((enum timer_clock)c))
            return (enum timer_clock)c;
    return TIMER_CLOCK_COUNT;
}

static int hold_interrupts_off(void *argument)
{
    enum timer_clock counter = *(const enum timer_clock *)argument;
    while (!__atomic_load_n(&hogs_stop, __ATOMIC_ACQUIRE)) {
        uint64_t flags = irq_save();
        uint64_t start = timer_clock_read_ns(counter);
        while (timer_clock_read_ns(counter) - start < 10000000ull) {
            smp_service_requests();         /* other CPUs' TLB requests */
            cpu_relax();
        }
        irq_restore(flags);
        thread_sleep_ms(1);
    }
    return 0;
}

/* The moment the real-time clock's second changes, as Unix time; polled
 * every 2 ms, so found within a few ms. False if the chip can't be read
 * or the second doesn't change within 3 s of uptime. */
static bool next_rtc_second(int64_t *second)
{
    struct date_time dt;
    if (rtc_read(&dt) != 0)
        return false;
    int64_t first = time_to_unix(&dt);
    uint64_t give_up = timer_uptime_ms() + 3000;
    while (timer_uptime_ms() < give_up) {
        thread_sleep_ms(2);
        if (rtc_read(&dt) != 0)
            return false;
        if (time_to_unix(&dt) != first) {
            *second = time_to_unix(&dt);
            return true;
        }
    }
    return false;
}

KTEST(clock_keeps_pace_with_the_rtc_while_interrupts_are_held_off)
{
    enum timer_clock counter = spin_counter();
    if (counter == TIMER_CLOCK_COUNT)
        return;                     /* nothing to time the hogs with */
    struct sched_stats stats;
    sched_get_stats(&stats);
    enum { MAX = 16 };
    uint32_t count = stats.cpus == 0 ? 1 : (stats.cpus < MAX ? stats.cpus : MAX);
    hogs_stop = false;
    struct thread *hogs[MAX];
    for (uint32_t i = 0; i < count; i++)
        hogs[i] = thread_create("irq-off hog", hold_interrupts_off, &counter);

    /* From one change of the RTC's second to the change 4 seconds later:
     * exactly 4 s of real time, give or take the polling. */
    int64_t rtc_start = 0, rtc_end = 0, wall_start = 0, wall_end = 0;
    uint64_t uptime_start = 0, uptime_end = 0;
    bool started = next_rtc_second(&rtc_start);
    if (started) {
        uptime_start = timer_uptime_ms();
        started = time_now(&wall_start);
    }
    bool ended = started;
    while (ended && rtc_end < rtc_start + 4) {
        ended = next_rtc_second(&rtc_end);
        uptime_end = timer_uptime_ms();
    }
    if (ended)
        ended = time_now(&wall_end);

    __atomic_store_n(&hogs_stop, true, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < count; i++)
        if (hogs[i] != NULL)
            thread_join(hogs[i]);
    for (uint32_t i = 0; i < count; i++)
        KCHECK(hogs[i] != NULL);
    KCHECK(started && ended);

    uint64_t real_ms = (uint64_t)(rtc_end - rtc_start) * 1000;
    uint64_t counted = uptime_end - uptime_start;
    kprintf("(%u CPU(s) held off; RTC %lu ms, clock %lu ms) ", count, real_ms, counted);
    /* The uptime: within 250 ms (polling, and a hog may delay the poller
     * by a slice). A tick-counting clock shows about 400 ms here. */
    KCHECK(counted + 250 >= real_ms && counted <= real_ms + 250);
    /* The wall clock (time_now) too, within its one-second resolution. */
    KCHECK(wall_end - wall_start >= rtc_end - rtc_start - 1 &&
           wall_end - wall_start <= rtc_end - rtc_start + 1);
}

/* G8c: a time outside the years 0000-9999 - a broken clock chip, a
 * damaged timestamp on a disk, a hostile packet - is clamped to the
 * nearest end: the year stays a 4-digit one and the date a real one. */
KTEST(time_from_unix_clamps_the_year)
{
    struct date_time dt;
    char text[TIME_STRING_SIZE];
    time_from_unix(INT64_MIN, &dt);
    KCHECK(dt.year == 0 && dt.month == 1 && dt.day == 1 && dt.hour == 0 && dt.minute == 0 &&
           dt.second == 0);
    KCHECK(time_is_valid(&dt));
    time_from_unix(INT64_MAX, &dt);
    KCHECK(dt.year == 9999 && dt.month == 12 && dt.day == 31 && dt.hour == 23 &&
           dt.minute == 59 && dt.second == 59);
    KCHECK(time_is_valid(&dt));
    time_format(&dt, text);
    KCHECK_EQ(strlen(text), 23);
    /* The ends themselves are kept as they are. */
    time_from_unix(-62167219200ll, &dt);
    KCHECK_EQ(time_to_unix(&dt), -62167219200ll);
    time_from_unix(253402300799ll, &dt);
    KCHECK_EQ(time_to_unix(&dt), 253402300799ll);
    time_from_unix(253402300800ll, &dt);
    KCHECK_EQ(time_to_unix(&dt), 253402300799ll);
}
