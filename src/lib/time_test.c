/*
 * time_test.c - tests for the calendar arithmetic and the clock chip.
 */
#include "lib/time.h"
#include "lib/string.h"
#include "drivers/rtc.h"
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
