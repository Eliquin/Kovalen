/*
 * time.c - calendar arithmetic. See time.h.
 *
 * Counting days between dates looks simple but is full of traps (leap
 * years, months of different lengths, negative numbers). Instead of loops
 * over years and months, we use Howard Hinnant's well-known formulas
 * ("days_from_civil" / "civil_from_days", public domain). They are exact
 * for any date and need no tables or loops.
 *
 * THE TRICK: start the year in MARCH. Then February - the odd month - is
 * the LAST month of the year, and its leap day falls at the very end where
 * it doesn't disturb any other month. The months March..January then follow
 * a regular 153-days-per-5-months pattern, which a single formula captures:
 * day_of_year = (153 * month_from_march + 2) / 5 + day - 1.
 * Years are grouped into "eras" of 400 years (146097 days), after which the
 * whole calendar repeats exactly.
 */
#include "lib/time.h"
#include "lib/kprintf.h"

#define SECONDS_PER_DAY 86400

bool time_is_leap_year(int32_t year)
{
    /* Every 4th year, except every 100th, except every 400th. */
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

uint8_t time_days_in_month(int32_t year, uint8_t month)
{
    static const uint8_t days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (month < 1 || month > 12)
        return 0;
    if (month == 2 && time_is_leap_year(year))
        return 29;
    return days[month - 1];
}

bool time_is_valid(const struct date_time *dt)
{
    return dt->month >= 1 && dt->month <= 12 &&
           dt->day >= 1 && dt->day <= time_days_in_month(dt->year, dt->month) &&
           dt->hour < 24 && dt->minute < 60 && dt->second < 60;
}

/* Days since 1970-01-01 for a date. */
static int64_t days_from_civil(int64_t year, int64_t month, int64_t day)
{
    year -= month <= 2;                                      /* Jan/Feb belong to the previous "March year" */
    int64_t era = (year >= 0 ? year : year - 399) / 400;     /* rounds down for negative years */
    int64_t year_of_era = year - era * 400;                  /* 0..399 */
    int64_t month_from_march = month > 2 ? month - 3 : month + 9;   /* Mar=0 .. Feb=11 */
    int64_t day_of_year = (153 * month_from_march + 2) / 5 + day - 1;
    int64_t day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return era * 146097 + day_of_era - 719468;               /* 719468 = days from 0000-03-01 to 1970-01-01 */
}

/* The reverse: a day number since 1970-01-01 -> year, month, day. */
static void civil_from_days(int64_t days, int64_t *year, uint8_t *month, uint8_t *day)
{
    days += 719468;
    int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    int64_t day_of_era = days - era * 146097;                                  /* 0..146096 */
    int64_t year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524
                           - day_of_era / 146096) / 365;                       /* 0..399 */
    int64_t day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    int64_t month_from_march = (5 * day_of_year + 2) / 153;                    /* 0..11 */
    *day = (uint8_t)(day_of_year - (153 * month_from_march + 2) / 5 + 1);
    *month = (uint8_t)(month_from_march < 10 ? month_from_march + 3 : month_from_march - 9);
    *year = year_of_era + era * 400 + (*month <= 2);
}

int64_t time_to_unix(const struct date_time *dt)
{
    int64_t days = days_from_civil(dt->year, dt->month, dt->day);
    return days * SECONDS_PER_DAY + dt->hour * 3600 + dt->minute * 60 + dt->second;
}

/*
 * The range time_from_unix gives dates for: 0000-01-01 00:00:00 to
 * 9999-12-31 23:59:59 (G8c). A time outside it - a clock chip or a disk
 * or a network packet saying something absurd - is clamped to the
 * nearest end: the year stays a 4-digit one (time_format's fixed 23
 * characters hold, and no int32_t ever has to take a 64-bit year), and
 * the date stays a real one. time_to_unix of these two dates.
 */
#define TIME_UNIX_MIN (-62167219200ll)
#define TIME_UNIX_MAX (253402300799ll)

void time_from_unix(int64_t seconds, struct date_time *dt)
{
    if (seconds < TIME_UNIX_MIN)
        seconds = TIME_UNIX_MIN;
    else if (seconds > TIME_UNIX_MAX)
        seconds = TIME_UNIX_MAX;
    /* Split into whole days and the seconds within the day, rounding DOWN
     * also for negative numbers (C's / rounds towards zero). */
    int64_t days = seconds / SECONDS_PER_DAY;
    int64_t rest = seconds % SECONDS_PER_DAY;
    if (rest < 0) {
        rest += SECONDS_PER_DAY;
        days--;
    }

    int64_t year;
    civil_from_days(days, &year, &dt->month, &dt->day);
    dt->year = (int32_t)year;
    dt->hour = (uint8_t)(rest / 3600);
    dt->minute = (uint8_t)(rest / 60 % 60);
    dt->second = (uint8_t)(rest % 60);

    /* 1970-01-01 was a Thursday (4). */
    int64_t weekday = (days + 4) % 7;
    dt->weekday = (uint8_t)(weekday < 0 ? weekday + 7 : weekday);
}

void time_format(const struct date_time *dt, char out[TIME_STRING_SIZE])
{
    static const char names[7][4] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    ksnprintf(out, TIME_STRING_SIZE, "%s %04d-%02u-%02u %02u:%02u:%02u",
              names[dt->weekday % 7], (int)dt->year, dt->month, dt->day,
              dt->hour, dt->minute, dt->second);
}
