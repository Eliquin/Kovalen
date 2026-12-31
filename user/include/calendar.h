/*
 * calendar.h - dates, events and reminders, shared by the desktop's
 * calendar pop-up and the Calendar app (user/lib/calendar.c).
 *
 * Three parts, each usable on its own:
 *
 * 1. DATE MATHS
 *    A date is a struct cal_date (year, month, day). For arithmetic it is
 *    turned into a DAY NUMBER: the days since 1 January 1970 (the same
 *    count Unix time uses, so day * 86400 is that day's midnight in
 *    Unix time). Adding days is then plain addition, the difference of two
 *    dates a subtraction, and the weekday a remainder. The conversions
 *    are the time library's (src/lib/time.c), which are exact for any
 *    date. Weeks start on MONDAY and are numbered the ISO 8601 way (week
 *    1 is the week with the year's first Thursday), as in most of the
 *    world. Years 1 to 9999 are supported (four digits in the file).
 *
 * 2. EVENTS AND THE EVENTS FILE
 *    An event has a title, a date, a start and end time or "all day", a
 *    place and notes, a colour, a repeat rule and a reminder. Each user's
 *    events are kept in CAL_EVENTS_FILE - /config is the user's own
 *    Settings folder in their home (src/session/homes.h), so every
 *    account has its own calendar. The format, one event per line:
 *
 *      # Kovalen calendar: one event per line. See user/include/calendar.h.
 *      event id=6c1f02aa date=2026-12-04 time=14:00-15:00 repeat=weekly
 *            remind=15 color=blue title="Meeting with Ana" place="Room 2"
 *            notes="Bring the \"slides\"\nand coffee"
 *
 *    (one line in the file; wrapped here). The fields:
 *      id      8 hex digits, unique in the file: how a change names the
 *              event it changes. Missing or repeated: one is made up (the
 *              same one by every program reading that file).
 *      date    YYYY-MM-DD: the day, or the FIRST day of a repeating event
 *      time    all-day, or HH:MM-HH:MM (the end after the start, at most
 *              24:00; events don't span midnight)
 *      repeat  none, daily, weekly, monthly or yearly. Monthly on the 31st
 *              (or yearly on 29 February) falls on the LAST day of shorter
 *              months, as cal_add_months() does.
 *      remind  none, or the minutes before the start (0 = at the start,
 *              at most 10080 = a week). An all-day event "starts" at
 *              09:00 for its reminder.
 *      color   blue, green, orange, red, purple, teal or grey
 *      title   (required) place, notes: text in double quotes; \" \\ \n
 *              and \t inside. A bare word without quotes works too.
 *    Fields may come in any order; unknown fields (a newer version's)
 *    are kept as they are and written back after the known ones; a line
 *    with more of them than CAL_EXTRA_MAX holds is kept whole as a line
 *    not understood (below). Blank lines and lines starting with '#' are comments.
 *
 *    ROBUSTNESS: a line that can't be understood (a bad date, a broken
 *    quote, an end before its start, longer than CAL_LINE_MAX) is SKIPPED
 *    and counted - the rest of the file still counts - and kept as it is
 *    when the file is saved again (every such line, of any length), so a
 *    typo made in Notepad loses nothing. A file over CAL_FILE_MAX is not
 *    read at all (and not overwritten), and a change that would make the
 *    file pass CAL_FILE_MAX is refused with -EFBIG, the file unchanged. Saving is atomic, as the settings
 *    library does it: under a lock file the file is READ AGAIN, the one
 *    change (add / change / delete one event, by id) is applied to that,
 *    and the result is written to a ".new" file that then takes the old
 *    one's place - so the pop-up and the app, both changing the file,
 *    never undo each other's changes, and a crash leaves the old file or
 *    the new one, never half of one.
 *
 * 3. REPEATS AND REMINDERS
 *    cal_occurrences() lists every occurrence of the events in a range of
 *    days (a month grid, a week), cal_reminders_due() the reminders that
 *    fire in a time span, and cal_next_reminder() when the next one does -
 *    so a program can sleep until then instead of checking every second.
 *
 * Nothing here draws or needs a window; everything is tested by
 * `calendar --selftest` (user/programs/calendar/selftest.c).
 */
#ifndef CALENDAR_H
#define CALENDAR_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ------------------------------------------------------------- dates -- */

#define CAL_YEAR_MIN   1
#define CAL_YEAR_MAX   9999

struct cal_date {
    int32_t year;                       /* CAL_YEAR_MIN..CAL_YEAR_MAX      */
    uint8_t month;                      /* 1-12                            */
    uint8_t day;                        /* 1-31                            */
};

bool    cal_is_leap_year(int32_t year);
/* 28-31, or 0 for a month outside 1-12. */
int     cal_days_in_month(int32_t year, int month);
/* Every field in range (no 31 April, no 29 February 2026)? */
bool    cal_date_valid(struct cal_date d);
static inline struct cal_date cal_date_make(int32_t year, int month, int day)
{
    struct cal_date d = { year, (uint8_t)month, (uint8_t)day };
    return d;
}

/* Date <-> days since 1970-01-01 (negative before). d must be valid. */
int64_t cal_day_number(struct cal_date d);
/* The day number of 31 December CAL_YEAR_MAX: the last day kept. */
int64_t cal_last_day_number(void);
struct cal_date cal_from_day_number(int64_t day);
/* -1, 0 or 1 as a is before, the same as or after b. */
int     cal_compare(struct cal_date a, struct cal_date b);
static inline bool cal_same(struct cal_date a, struct cal_date b)
{
    return cal_compare(a, b) == 0;
}

/* 1 = Monday ... 7 = Sunday (ISO 8601). */
int     cal_weekday(struct cal_date d);
static inline int cal_weekday_of_day(int64_t day)
{
    int64_t w = (day + 3) % 7;          /* 1970-01-01 was a Thursday       */
    return (int)(w < 0 ? w + 7 : w) + 1;
}
/* The ISO week (1-53) and the year it belongs to (*iso_year may be NULL):
 * 1 January 2027 is in week 53 of 2026; 31 December 2024 in week 1 of
 * 2025. */
int     cal_iso_week(struct cal_date d, int32_t *iso_year);
/* 52, or 53 for "long" years (those whose 1 January or 31 December is a
 * Thursday). */
int     cal_iso_weeks_in_year(int32_t year);

/* d + n days (n may be negative). Clamped to the supported years. */
struct cal_date cal_add_days(struct cal_date d, int64_t n);
/* d + n months, the day clamped to the new month's length: 31 January + 1
 * month = 28 (or 29) February. Clamped to the supported years. */
struct cal_date cal_add_months(struct cal_date d, int64_t n);
/* The first of a month moved by n months (for "previous/next month"). */
void    cal_month_step(int32_t *year, int *month, int n);
/* The Monday on or before the 1st of the month: a month grid's first cell. */
struct cal_date cal_grid_start(int32_t year, int month);
/* How many week rows a month spans (4-6). */
int     cal_grid_rows(int32_t year, int month);
/* The same for weeks that start on `week_start`, an ISO weekday (1
 * Monday ... 6 Saturday, 7 Sunday: Settings > Region, system_prefs.h);
 * anything else is Monday. cal_week_start: the first day of d's week. */
struct cal_date cal_week_start(struct cal_date d, unsigned week_start);
struct cal_date cal_grid_start_from(int32_t year, int month, unsigned week_start);
int     cal_grid_rows_from(int32_t year, int month, unsigned week_start);

/* Names. month 1-12, weekday 1-7 (Monday first); "?" when out of range. */
const char *cal_month_name(int month);          /* "December"             */
const char *cal_month_short(int month);         /* "Dec"                  */
const char *cal_weekday_name(int weekday);      /* "Friday"               */
const char *cal_weekday_short(int weekday);     /* "Fri"                  */

/* "Friday, 4 December 2026". Returns the length (as snprintf). */
size_t  cal_format_long(struct cal_date d, char *out, size_t size);
/* "2026-12-04" (11 bytes with the '\0'). */
void    cal_format_iso(struct cal_date d, char out[11]);
/* "14:05" for minute-of-day 845 (6 bytes); 1440 is "24:00". */
void    cal_format_time(int minutes, char out[6]);
/* "2026-12-04" -> date. Exactly that form; false if it isn't one or the
 * date doesn't exist. */
bool    cal_parse_date(const char *text, struct cal_date *out);
/* "14:05" or "9:05" -> minutes (0-1439, or 1440 for "24:00" if
 * allow_24 is set). */
bool    cal_parse_time(const char *text, int *minutes, bool allow_24);

/* Today and the minute of the day from the clock (Unix time; Kovalen's
 * clock is local time). False if the clock is unknown (then 1 January
 * 1970, 00:00). Either pointer may be NULL. *seconds gets the time. */
bool    cal_now(struct cal_date *today, int *minute_of_day, int64_t *seconds);

/* ------------------------------------------------------------ events -- */

#define CAL_EVENTS_FILE   "/config/calendar.events"
#define CAL_TITLE_MAX     96            /* bytes, with the '\0'            */
#define CAL_PLACE_MAX     96
#define CAL_NOTES_MAX     480
#define CAL_EXTRA_MAX     384           /* a newer version's fields, kept  */
#define CAL_LINE_MAX      2048          /* longer lines are skipped        */
#define CAL_EVENTS_MAX    2000          /* events in one file              */
/* Room for lines Kovalen can't read, beside a full calendar. Every such
 * line is kept, however many (the file they came from was readable);
 * this much is sure to fit next to CAL_EVENTS_MAX longest lines. */
#define CAL_KEPT_MAX      (64 * 1024)
/* Larger files are not read, and a change that would make the file
 * larger is refused (-EFBIG) - so the library never writes a file it
 * would then refuse to read (audit 14). CAL_EVENTS_MAX events of the
 * longest line, CAL_KEPT_MAX of kept lines and the header fit (checked by
 * a _Static_assert in calendar.c). */
#define CAL_FILE_MAX      (4 * 1024 * 1024 + 128 * 1024)
#define CAL_ALL_DAY       (-1)          /* start of an all-day event       */
#define CAL_NO_REMINDER   (-1)
#define CAL_REMIND_MAX    10080         /* a week, in minutes              */
#define CAL_ALL_DAY_START (9 * 60)      /* an all-day event's reminder time */

enum cal_repeat {
    CAL_REPEAT_NONE, CAL_REPEAT_DAILY, CAL_REPEAT_WEEKLY, CAL_REPEAT_MONTHLY,
    CAL_REPEAT_YEARLY, CAL_REPEAT_COUNT
};
enum cal_color {
    CAL_COLOR_BLUE, CAL_COLOR_GREEN, CAL_COLOR_ORANGE, CAL_COLOR_RED, CAL_COLOR_PURPLE,
    CAL_COLOR_TEAL, CAL_COLOR_GREY, CAL_COLOR_COUNT
};

struct cal_event {
    uint32_t        id;                 /* never 0                         */
    struct cal_date date;               /* the (first) day                 */
    int16_t         start, end;         /* minutes of the day; start ==
                                           CAL_ALL_DAY for all day         */
    int16_t         remind;             /* minutes before, CAL_NO_REMINDER */
    uint8_t         repeat;             /* enum cal_repeat                 */
    uint8_t         color;              /* enum cal_color                  */
    char            title[CAL_TITLE_MAX];
    char            place[CAL_PLACE_MAX];
    char            notes[CAL_NOTES_MAX];
    /* Fields this version doesn't know (a newer Kovalen's), exactly as
     * they were in the file - " name=value name2=\"text\"" - written back
     * after the known ones, so an older build editing the file loses
     * nothing. Empty for a new event. */
    char            extra[CAL_EXTRA_MAX];
};

/* A new event's defaults on a date: all day, blue, no repeat, no reminder. */
void        cal_event_init(struct cal_event *e, struct cal_date date);
/* NULL if the event is fine, else why not, as a sentence for the user
 * ("The end must be after the start."). */
const char *cal_event_problem(const struct cal_event *e);
static inline bool cal_event_all_day(const struct cal_event *e)
{
    return e->start == CAL_ALL_DAY;
}

const char *cal_repeat_name(int repeat);    /* "weekly" (file), "?"        */
const char *cal_repeat_label(int repeat);   /* "Every week" (for people)   */
const char *cal_color_name(int color);      /* "blue"                      */
/* The colour as 0xRRGGBB (pick it with gfx_rgb(c >> 16, c >> 8 & 255, ...)). */
uint32_t    cal_color_rgb(int color);
/* The reminder choices the apps offer, and a label for any value:
 * "None", "At the start", "5 minutes before", "1 hour before", "1 day
 * before", "90 minutes before". */
extern const int16_t cal_reminder_choices[];
extern const int     cal_reminder_choice_count;
void        cal_reminder_label(int remind, char *out, size_t size);

/* What was typed in a quick "+ Add event" box, as an event on `date`:
 *   "Lunch"                      all day
 *   "14:00 Meeting with Ana"     14:00-15:00 (an hour; at most to 24:00)
 *   "9:30-10:15 Dentist"         9:30-10:15
 * A timed event gets a 15-minute reminder. False if no title is left or
 * the times are wrong (an end before the start). */
#define CAL_QUICK_REMINDER 15
bool        cal_quick_event(const char *text, struct cal_date date, struct cal_event *out);

/* One event as a line of the file (no '\n'). Returns the length, or 0 if
 * it didn't fit (size >= CAL_LINE_MAX is always enough). */
size_t      cal_event_format(const struct cal_event *e, char *out, size_t size);
/* Parse one line of the file. 1 = an event (id 0 when the line had none),
 * 0 = blank or a comment, -1 = not understood (*why says what, if not
 * NULL). */
int         cal_event_parse(const char *line, size_t length, struct cal_event *out,
                            const char **why);

/* ------------------------------------------------------- the file store -- */

struct cal_store {
    char              path[256];
    struct cal_event *events;           /* in the file's order             */
    int               count, capacity;
    int               skipped;          /* lines not understood, last load */
    int               first_bad_line;   /* the first of them (1-based), or 0 */
    char             *kept;             /* those lines, to write back      */
    size_t            kept_size;
    /* What the file looked like when last read or written, to notice a
     * change by someone else without reading it (cal_store_changed). */
    bool              stamp_exists;
    int64_t           stamp_modified;
    uint64_t          stamp_size;
    uint32_t          seed;             /* for new ids                     */
};

/* Set up an empty store for a file (no reading yet). */
void cal_store_init(struct cal_store *s, const char *path);
void cal_store_free(struct cal_store *s);
/* Read the file. 0 (a missing file is an empty calendar), or -EFBIG,
 * -ENOMEM, -EIO, ...: then the store keeps what it had. */
int  cal_store_load(struct cal_store *s);
/* Parse text as if it were the file (the self-test uses this). */
int  cal_store_parse(struct cal_store *s, const char *text, size_t size);
/* The whole file's text, malloc'd, into *text and *size. 0 or -ENOMEM. */
int  cal_store_format(const struct cal_store *s, char **text, size_t *size);
/* Has the file changed since we last read or wrote it? (Its modified time
 * and size: one stat, no reading.) */
bool cal_store_changed(const struct cal_store *s);
/* Reload if changed: 1 reloaded, 0 unchanged, or an error. */
int  cal_store_refresh(struct cal_store *s);

/* Change the file - each re-reads it first, under its lock (see above).
 * add gives e->id a new id. 0, or -ENOENT (update/remove: no such event
 * any more), -ENOSPC (CAL_EVENTS_MAX), -EINVAL (cal_event_problem), -EBUSY
 * (the lock is held too long), -EFBIG (the file is, or would become,
 * larger than CAL_FILE_MAX), or a filesystem error. The store then shows
 * the file as it now is. cal_store_error_text() words such an error for
 * the person ("The calendar file would pass its 4 MiB limit...").
 * -ENOMEM while reading the file refuses the change rather than drop a
 * line it couldn't keep. */
int  cal_store_add(struct cal_store *s, struct cal_event *e);
int  cal_store_update(struct cal_store *s, const struct cal_event *e);
int  cal_store_remove(struct cal_store *s, uint32_t id);
/* A sentence for an error of the calls above (never NULL). */
const char *cal_store_error_text(int err);
/* The event with this id, or NULL. */
const struct cal_event *cal_store_find(const struct cal_store *s, uint32_t id);

/* ----------------------------------------------- repeats and reminders -- */

/* The first day >= from on which the event happens, or false if none
 * (a one-off event in the past). */
bool cal_next_occurrence(const struct cal_event *e, int64_t from, int64_t *day);
bool cal_occurs_on(const struct cal_event *e, int64_t day);

struct cal_occurrence {
    const struct cal_event *event;
    int64_t                 day;
};
/*
 * Every occurrence on days first..last (inclusive), sorted by day, then
 * all-day events first, then by start time, then by title. Stores at most
 * `max`; returns how many there are in all (more than max: some left
 * out). The range is capped at 400 days.
 */
int  cal_occurrences(const struct cal_event *events, int count, int64_t first, int64_t last,
                     struct cal_occurrence *out, int max);
/* busy[i] = some event happens on day first + i (i < days, days <= 400). */
void cal_busy_days(const struct cal_event *events, int count, int64_t first, int days,
                   bool *busy);

/* When an occurrence starts (Unix seconds; all-day: 09:00), and when its
 * reminder fires (CAL_NO_REMINDER: INT64_MAX). */
int64_t cal_start_time(const struct cal_event *e, int64_t day);
int64_t cal_reminder_time(const struct cal_event *e, int64_t day);

struct cal_due {
    const struct cal_event *event;
    int64_t                 day;        /* the occurrence's day            */
    int64_t                 fire;       /* when the reminder fires         */
};
/* The reminders that fire in (from, to] - after `from`, up to and
 * including `to` - sorted by time. A span over a day is cut to its last
 * day (older reminders are stale). At most max; returns how many stored. */
int  cal_reminders_due(const struct cal_event *events, int count, int64_t from, int64_t to,
                       struct cal_due *out, int max);
/* The time of the first reminder after `after`, or INT64_MAX (none within
 * the next 400 days). */
int64_t cal_next_reminder(const struct cal_event *events, int count, int64_t after);
/* The toast for a reminder, as of `now`: title "Meeting with Ana", body
 * "in 15 minutes, 14:00 - Room 2" ("now", "tomorrow, 09:30", "Sat 5 Dec,
 * all day"...). */
void cal_reminder_text(const struct cal_due *due, int64_t now, char *title, size_t title_size,
                       char *body, size_t body_size);

#endif
