/*
 * caldate.c - the date maths and the names of calendar.h, part 1: days,
 * weekdays, ISO weeks, month grids for any week start, and the English
 * names of the months and weekdays.
 *
 * Split out of calendar.c (31 December 2026) so code that only needs dates
 * - the login and lock screens' calendar (user/programs/login/face.c) -
 * links them without the events file and its system calls, and the host
 * tests (tests/host/login_test.c) build exactly this code. The rules are
 * calendar.c's, unchanged: a date becomes "days since 1970" once
 * (src/lib/time.c's exact formulas), and everything else is integer
 * arithmetic on that number; only adding months works on (year, month).
 */
#include <stddef.h>
#include "calendar.h"
#include "lib/time.h"

#define SECONDS_PER_DAY 86400

/* =============================================================== dates == */

bool cal_is_leap_year(int32_t year)
{
    return time_is_leap_year(year);
}

int cal_days_in_month(int32_t year, int month)
{
    if (month < 1 || month > 12)
        return 0;
    return time_days_in_month(year, (uint8_t)month);
}

bool cal_date_valid(struct cal_date d)
{
    return d.year >= CAL_YEAR_MIN && d.year <= CAL_YEAR_MAX && d.month >= 1 && d.month <= 12 &&
           d.day >= 1 && d.day <= cal_days_in_month(d.year, d.month);
}

int64_t cal_day_number(struct cal_date d)
{
    /* Midnight of the date in Unix time is an exact multiple of a day. */
    struct date_time dt = { d.year, d.month, d.day, 0, 0, 0, 0 };
    return time_to_unix(&dt) / SECONDS_PER_DAY;
}

struct cal_date cal_from_day_number(int64_t day)
{
    struct date_time dt;
    time_from_unix(day * SECONDS_PER_DAY, &dt);
    return cal_date_make(dt.year, dt.month, dt.day);
}

int cal_compare(struct cal_date a, struct cal_date b)
{
    if (a.year != b.year)
        return a.year < b.year ? -1 : 1;
    if (a.month != b.month)
        return a.month < b.month ? -1 : 1;
    if (a.day != b.day)
        return a.day < b.day ? -1 : 1;
    return 0;
}

int cal_weekday(struct cal_date d)
{
    return cal_weekday_of_day(cal_day_number(d));
}

int cal_iso_week(struct cal_date d, int32_t *iso_year)
{
    /* ISO 8601: a week belongs to the year that has its THURSDAY, and
     * week 1 is the one with the year's first Thursday. So: find this
     * week's Thursday; its year is the week's year, and counting
     * Thursdays from that year's first one gives the number. */
    int64_t day = cal_day_number(d);
    int64_t thursday = day - (cal_weekday_of_day(day) - 1) + 3;
    struct cal_date t = cal_from_day_number(thursday);
    int64_t jan1 = cal_day_number(cal_date_make(t.year, 1, 1));
    if (iso_year != NULL)
        *iso_year = t.year;
    return (int)((thursday - jan1) / 7 + 1);
}

int cal_iso_weeks_in_year(int32_t year)
{
    int jan1 = cal_weekday(cal_date_make(year, 1, 1));
    int dec31 = cal_weekday(cal_date_make(year, 12, 31));
    return jan1 == 4 || dec31 == 4 ? 53 : 52;
}

static int64_t first_day(void)
{
    return cal_day_number(cal_date_make(CAL_YEAR_MIN, 1, 1));
}

int64_t cal_last_day_number(void)
{
    return cal_day_number(cal_date_make(CAL_YEAR_MAX, 12, 31));
}

struct cal_date cal_add_days(struct cal_date d, int64_t n)
{
    int64_t day = cal_day_number(d);
    /* Clamp n first: day + n must not overflow either. */
    int64_t lo = first_day(), hi = cal_last_day_number();
    if (n < lo - day)
        n = lo - day;
    if (n > hi - day)
        n = hi - day;
    return cal_from_day_number(day + n);
}

struct cal_date cal_add_months(struct cal_date d, int64_t n)
{
    int64_t lo = (int64_t)CAL_YEAR_MIN * 12, hi = (int64_t)CAL_YEAR_MAX * 12 + 11;
    int64_t months = (int64_t)d.year * 12 + (d.month - 1);
    if (n < lo - months)
        n = lo - months;
    if (n > hi - months)
        n = hi - months;
    months += n;
    int32_t year = (int32_t)(months / 12);
    int month = (int)(months % 12) + 1;
    int last = cal_days_in_month(year, month);
    return cal_date_make(year, month, d.day > last ? last : d.day);
}

void cal_month_step(int32_t *year, int *month, int n)
{
    struct cal_date d = cal_add_months(cal_date_make(*year, *month, 1), n);
    *year = d.year;
    *month = d.month;
}

struct cal_date cal_week_start(struct cal_date d, unsigned week_start)
{
    if (week_start < 1 || week_start > 7)
        week_start = 1;
    unsigned column = ((unsigned)cal_weekday(d) + 7 - week_start) % 7;
    return cal_add_days(d, -(int64_t)column);
}

struct cal_date cal_grid_start_from(int32_t year, int month, unsigned week_start)
{
    return cal_week_start(cal_date_make(year, month, 1), week_start);
}

int cal_grid_rows_from(int32_t year, int month, unsigned week_start)
{
    int64_t first = cal_day_number(cal_date_make(year, month, 1));
    int64_t lead = first - cal_day_number(cal_grid_start_from(year, month, week_start));
    return (int)((lead + cal_days_in_month(year, month) + 6) / 7);
}

struct cal_date cal_grid_start(int32_t year, int month)
{
    return cal_grid_start_from(year, month, 1);
}

int cal_grid_rows(int32_t year, int month)
{
    return cal_grid_rows_from(year, month, 1);
}

/* ------------------------------------------------------------- names -- */

static const char *const month_names[12] = {
    "January", "February", "March", "April", "May", "June", "July", "August", "September",
    "October", "November", "December"
};
static const char *const weekday_names[7] = {
    "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"
};
static const char *const month_shorts[12] = {
    "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};
static const char *const weekday_shorts[7] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };

const char *cal_month_name(int month)
{
    return month >= 1 && month <= 12 ? month_names[month - 1] : "?";
}

const char *cal_month_short(int month)
{
    return month >= 1 && month <= 12 ? month_shorts[month - 1] : "?";
}

const char *cal_weekday_name(int weekday)
{
    return weekday >= 1 && weekday <= 7 ? weekday_names[weekday - 1] : "?";
}

const char *cal_weekday_short(int weekday)
{
    return weekday >= 1 && weekday <= 7 ? weekday_shorts[weekday - 1] : "?";
}
