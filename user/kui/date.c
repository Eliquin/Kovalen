/*
 * date.c - Kovalen UI's date arithmetic (kui.h "TK2g"): the calendar,
 * its keys and the date picker work on YYYYMMDD numbers, and programs get
 * the same helpers so they don't each write their own.
 *
 * A date is turned into a day number (days since 1970-01-01) for the
 * sums, and back. The two conversions are Howard Hinnant's public-domain
 * "days_from_civil" and "civil_from_days" (chrono-compatible low-level
 * date algorithms): exact for every date of the proleptic Gregorian
 * calendar with integer arithmetic only, so they need no tables and no
 * C library. user/lib/calendar.c does the same through src/lib/time.c,
 * which needs the kernel's helpers; the toolkit builds for the host too,
 * so it keeps its own (30 lines). Years 1 to 9999, as calendar.h.
 */
#include "kui/internal.h"

#define DATE_MIN 10101                  /* 0001-01-01 */
#define DATE_MAX 99991231               /* 9999-12-31 */

static int32_t days_in_month(int32_t year, int32_t month)
{
    static const int8_t days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return month == 2 && leap ? 29 : days[month - 1];
}

bool kui_date_valid(int32_t date)
{
    if (date < DATE_MIN || date > DATE_MAX)
        return false;
    int32_t y = date / 10000, m = date / 100 % 100, d = date % 100;
    return y >= 1 && m >= 1 && m <= 12 && d >= 1 && d <= days_in_month(y, m);
}

/* Days since 1970-01-01 (negative before). The date must be valid. */
static int64_t day_number(int32_t date)
{
    int64_t y = date / 10000, m = date / 100 % 100, d = date % 100;
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;                                    /* 0-399 */
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;   /* 0-365 */
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;            /* 0-146096 */
    return era * 146097 + doe - 719468;
}

/* The date of a day number, or 0 outside years 1-9999. */
static int32_t from_day_number(int64_t z)
{
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1;
    int64_t m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
    if (y < 1 || y > 9999)
        return 0;
    return (int32_t)(y * 10000 + m * 100 + d);
}

int32_t kui_date_add_days(int32_t date, int32_t days)
{
    if (!kui_date_valid(date))
        return 0;
    return from_day_number(day_number(date) + days);
}

int32_t kui_date_add_months(int32_t date, int32_t months)
{
    if (!kui_date_valid(date))
        return 0;
    int64_t index = (int64_t)(date / 10000) * 12 + (date / 100 % 100 - 1) + months;
    int64_t y = index >= 0 ? index / 12 : -1;
    if (y < 1 || y > 9999)
        return 0;
    int32_t m = (int32_t)(index % 12) + 1, d = date % 100;
    int32_t last = days_in_month((int32_t)y, m);
    return (int32_t)y * 10000 + m * 100 + (d > last ? last : d);
}

/* Monday 0 ... Sunday 6 (1970-01-01 was a Thursday). */
int32_t kui__weekday(int32_t date)
{
    int64_t z = day_number(date);
    return (int32_t)(((z % 7) + 7 + 3) % 7);
}

int32_t kui__days_in_month(int32_t year, int32_t month)
{
    return days_in_month(year, month);
}

bool kui_date_parse(const char *text, size_t length, int32_t *date)
{
    if (text == NULL || length != 10 || text[4] != '-' || text[7] != '-')
        return false;
    int32_t v = 0;
    for (size_t i = 0; i < 10; i++) {
        if (i == 4 || i == 7)
            continue;
        if (text[i] < '0' || text[i] > '9')
            return false;
        v = v * 10 + (text[i] - '0');
    }
    if (!kui_date_valid(v))
        return false;
    *date = v;
    return true;
}

void kui_date_format(int32_t date, char out[11])
{
    if (!kui_date_valid(date)) {
        out[0] = '\0';
        return;
    }
    /* YYYYMMDD's digits with two dashes (valid: eight digits, year >= 1) */
    for (int i = 9, v = date; i >= 0; i--) {
        if (i == 4 || i == 7) {
            out[i] = '-';
            continue;
        }
        out[i] = (char)('0' + v % 10);
        v /= 10;
    }
    out[10] = '\0';
}
