/*
 * time.h - calendar dates and "Unix time".
 *
 * Computers usually store a moment in time as ONE number: the seconds since
 * 1 January 1970, 00:00:00 ("Unix time"). It's easy to compare, subtract
 * and store (file timestamps). People want year/month/day/hour instead.
 * This file converts between the two.
 *
 * There are no time zones here: the date is whatever the clock chip says
 * (in VMware that is normally your Windows local time).
 */
#ifndef LIB_TIME_H
#define LIB_TIME_H

#include <stdint.h>
#include <stdbool.h>

struct date_time {
    int32_t year;       /* e.g. 2026                    */
    uint8_t month;      /* 1-12                         */
    uint8_t day;        /* 1-31                         */
    uint8_t hour;       /* 0-23                         */
    uint8_t minute;     /* 0-59                         */
    uint8_t second;     /* 0-59 (no leap seconds)       */
    uint8_t weekday;    /* 0 = Sunday ... 6 = Saturday  */
};

bool    time_is_leap_year(int32_t year);
uint8_t time_days_in_month(int32_t year, uint8_t month);

/* Is every field in range (e.g. no 31 April)? weekday is not checked. */
bool    time_is_valid(const struct date_time *dt);

/* Date -> seconds since 1970 (negative before 1970). dt must be valid. */
int64_t time_to_unix(const struct date_time *dt);

/* Seconds since 1970 -> date (fills in weekday too). Clamped to the
 * years 0000 to 9999: a time before or after gives the first or last
 * second of that range (time.c says why). */
void    time_from_unix(int64_t seconds, struct date_time *dt);

/* "Thu 2026-12-03 14:05:09" (always 23 characters + '\0'). */
#define TIME_STRING_SIZE 24
void    time_format(const struct date_time *dt, char out[TIME_STRING_SIZE]);

/*
 * The current wall-clock time, as Unix time: the real-time clock read at
 * boot plus the time the timer has counted since. Returns false if the
 * clock could not be read at boot (then the time is unknown).
 */
bool    time_now(int64_t *unix_seconds);

#endif
