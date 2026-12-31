/*
 * selftest.c - `calendar --selftest`: checks the calendar library
 * (user/lib/calendar.c) without opening a window.
 *
 * The kernel's test run starts it (src/proc/calendar_app_test.c) and
 * expects exit code 0. Every failed check is printed with its line and
 * what was expected; the exit code is the number of failures (at most
 * 100), so the test log says exactly what broke.
 *
 * What is covered:
 *   - date maths: leap years (1900, 2000, 2024, 2100), month lengths,
 *     day numbers both ways over the whole supported range, weekdays of
 *     known dates, ISO week numbers including the 53-week years and the
 *     weeks that belong to the year before or after, adding days and
 *     months (31 January + 1 month), the month grid
 *   - one line of the events file: written and read back, damaged lines
 *     of every kind, comments, unknown fields, over-long text
 *   - a whole file: empty, damaged (bad lines skipped and kept), repeated
 *     and missing ids, a huge line, CRLF line ends, too many events
 *   - the store on a real file in /tmp: add, change, remove, two
 *     programs changing it in turn, a damaged file, a file too big, a
 *     stale lock, an interrupted save
 *   - repeats: daily, weekly, monthly on the 31st, yearly on 29 February,
 *     the sorted list of a range
 *   - reminders: due / not yet / already shown, across midnight, a day
 *     before, repeating events, all-day events, the toast's text
 *   - the quick "+ Add event" box
 */
#include "kovalen.h"
#include "calendar.h"
#include "calapp.h"
#include "golden.h"
#include "gfx/system.h"

static int failures, checks;

#define CHECK(cond) check((cond), #cond, __LINE__)
#define CHECK_EQ(a, b) check_eq((int64_t)(a), (int64_t)(b), #a, #b, __LINE__)
#define CHECK_STR(a, b) check_str((a), (b), #a, __LINE__)

static void check(bool ok, const char *what, int line)
{
    checks++;
    if (!ok) {
        failures++;
        printf("calendar selftest FAILED (line %d): %s\n", line, what);
    }
}

static void check_eq(int64_t a, int64_t b, const char *wa, const char *wb, int line)
{
    checks++;
    if (a != b) {
        failures++;
        printf("calendar selftest FAILED (line %d): %s == %s\n    got %lld, expected %lld\n",
               line, wa, wb, (long long)a, (long long)b);
    }
}

static void check_str(const char *a, const char *b, const char *wa, int line)
{
    checks++;
    if (strcmp(a, b) != 0) {
        failures++;
        printf("calendar selftest FAILED (line %d): %s\n    got      \"%s\"\n    expected \"%s\"\n",
               line, wa, a, b);
    }
}

static struct cal_date D(int y, int m, int d)
{
    return cal_date_make(y, m, d);
}

static bool same(struct cal_date a, struct cal_date b)
{
    return cal_same(a, b);
}

/* Field by field: a struct's padding bytes are not part of its value. */
static bool same_event(const struct cal_event *a, const struct cal_event *b)
{
    return a->id == b->id && same(a->date, b->date) && a->start == b->start &&
           a->end == b->end && a->remind == b->remind && a->repeat == b->repeat &&
           a->color == b->color && strcmp(a->title, b->title) == 0 &&
           strcmp(a->place, b->place) == 0 && strcmp(a->notes, b->notes) == 0 &&
           strcmp(a->extra, b->extra) == 0;
}

/* Unix time of a date and a time of day. */
static int64_t T(int y, int m, int d, int h, int mi)
{
    return cal_day_number(D(y, m, d)) * 86400 + h * 3600 + mi * 60;
}

static int64_t DN(int y, int m, int d)
{
    return cal_day_number(D(y, m, d));
}

/* ======================================================== date maths == */

static void test_leap_years(void)
{
    CHECK(!cal_is_leap_year(1900));     /* every 100th: not            */
    CHECK(cal_is_leap_year(2000));      /* every 400th: yes            */
    CHECK(cal_is_leap_year(2024));
    CHECK(!cal_is_leap_year(2100));
    CHECK(!cal_is_leap_year(2026));
    CHECK_EQ(cal_days_in_month(1900, 2), 28);
    CHECK_EQ(cal_days_in_month(2000, 2), 29);
    CHECK_EQ(cal_days_in_month(2024, 2), 29);
    CHECK_EQ(cal_days_in_month(2100, 2), 28);
    CHECK_EQ(cal_days_in_month(2026, 4), 30);
    CHECK_EQ(cal_days_in_month(2026, 12), 31);
    CHECK_EQ(cal_days_in_month(2026, 0), 0);
    CHECK_EQ(cal_days_in_month(2026, 13), 0);
    CHECK(cal_date_valid(D(2024, 2, 29)));
    CHECK(!cal_date_valid(D(2026, 2, 29)));
    CHECK(!cal_date_valid(D(2026, 4, 31)));
    CHECK(!cal_date_valid(D(0, 1, 1)));
    CHECK(!cal_date_valid(D(10000, 1, 1)));
    CHECK(cal_date_valid(D(1, 1, 1)) && cal_date_valid(D(9999, 12, 31)));
}

static void test_day_numbers(void)
{
    CHECK_EQ(DN(1970, 1, 1), 0);
    CHECK_EQ(DN(1969, 12, 31), -1);
    CHECK_EQ(DN(2000, 1, 1), 10957);
    CHECK_EQ(DN(2026, 12, 4), 20791);
    /* Both ways, all through the supported years (every 13th day). */
    int bad = 0;
    for (int64_t day = DN(1, 1, 1); day <= DN(9999, 12, 31); day += 13) {
        struct cal_date d = cal_from_day_number(day);
        if (!cal_date_valid(d) || cal_day_number(d) != day)
            bad++;
    }
    CHECK_EQ(bad, 0);
    /* And each day of a leap year and its neighbours, in order. */
    bad = 0;
    struct cal_date d = D(2023, 12, 31);
    for (int i = 0; i < 800; i++) {
        struct cal_date next = cal_add_days(d, 1);
        if (cal_compare(next, d) <= 0 || cal_day_number(next) != cal_day_number(d) + 1)
            bad++;
        d = next;
    }
    CHECK_EQ(bad, 0);
    CHECK(cal_compare(D(2026, 1, 1), D(2025, 12, 31)) > 0);
    CHECK(cal_compare(D(2026, 1, 1), D(2026, 1, 2)) < 0);
}

static void test_weekdays(void)
{
    CHECK_EQ(cal_weekday(D(2026, 12, 4)), 5);       /* a Friday            */
    CHECK_EQ(cal_weekday(D(1970, 1, 1)), 4);        /* a Thursday          */
    CHECK_EQ(cal_weekday(D(2000, 1, 1)), 6);        /* a Saturday          */
    CHECK_EQ(cal_weekday(D(1900, 1, 1)), 1);        /* a Monday            */
    CHECK_EQ(cal_weekday(D(2024, 2, 29)), 4);
    CHECK_EQ(cal_weekday(D(1, 1, 1)), 1);           /* proleptic Gregorian */
    CHECK_EQ(cal_weekday(D(9999, 12, 31)), 5);
    CHECK_EQ(cal_weekday(D(1969, 12, 28)), 7);      /* before 1970: Sunday */
    CHECK_STR(cal_weekday_name(5), "Friday");
    CHECK_STR(cal_weekday_short(7), "Sun");
    CHECK_STR(cal_month_name(12), "December");
    CHECK_STR(cal_month_name(13), "?");
}

static void test_iso_weeks(void)
{
    int32_t y;
    CHECK_EQ(cal_iso_week(D(2026, 12, 4), &y), 49);
    CHECK_EQ(y, 2026);
    CHECK_EQ(cal_iso_week(D(2027, 1, 1), &y), 53);  /* the end of 2026's  */
    CHECK_EQ(y, 2026);
    CHECK_EQ(cal_iso_week(D(2024, 12, 30), &y), 1); /* already 2025's     */
    CHECK_EQ(y, 2025);
    CHECK_EQ(cal_iso_week(D(2021, 1, 3), &y), 53);
    CHECK_EQ(y, 2020);
    CHECK_EQ(cal_iso_week(D(2008, 12, 29), &y), 1);
    CHECK_EQ(y, 2009);
    CHECK_EQ(cal_iso_week(D(2010, 1, 3), &y), 53);
    CHECK_EQ(y, 2009);
    CHECK_EQ(cal_iso_week(D(2026, 1, 1), &y), 1);
    CHECK_EQ(cal_iso_week(D(2025, 1, 1), NULL), 1);
    CHECK_EQ(cal_iso_weeks_in_year(2026), 53);      /* starts on a Thursday */
    CHECK_EQ(cal_iso_weeks_in_year(2020), 53);      /* leap, starts Wednesday */
    CHECK_EQ(cal_iso_weeks_in_year(2015), 53);
    CHECK_EQ(cal_iso_weeks_in_year(2004), 53);
    CHECK_EQ(cal_iso_weeks_in_year(2025), 52);
    CHECK_EQ(cal_iso_weeks_in_year(2024), 52);
    CHECK_EQ(cal_iso_weeks_in_year(2100), 52);
    /* Every week number is 1..weeks_in_year of its own year. */
    int bad = 0;
    for (int64_t day = DN(1999, 1, 1); day <= DN(2031, 1, 1); day++) {
        int week = cal_iso_week(cal_from_day_number(day), &y);
        if (week < 1 || week > cal_iso_weeks_in_year(y))
            bad++;
        /* A Monday starts the next week number (or week 1). */
        if (cal_weekday_of_day(day) == 1 && day > DN(1999, 1, 1)) {
            int32_t py;
            int prev = cal_iso_week(cal_from_day_number(day - 1), &py);
            if (!(week == prev + 1 || (week == 1 && prev == cal_iso_weeks_in_year(py))))
                bad++;
        }
    }
    CHECK_EQ(bad, 0);
}

static void test_adding(void)
{
    CHECK(same(cal_add_days(D(2026, 12, 31), 1), D(2027, 1, 1)));
    CHECK(same(cal_add_days(D(2024, 2, 28), 1), D(2024, 2, 29)));
    CHECK(same(cal_add_days(D(2100, 2, 28), 1), D(2100, 3, 1)));
    CHECK(same(cal_add_days(D(2000, 3, 1), -1), D(2000, 2, 29)));
    CHECK(same(cal_add_days(D(2026, 12, 4), 365), D(2027, 12, 4)));
    CHECK(same(cal_add_days(D(9999, 12, 30), 10), D(9999, 12, 31)));    /* clamped */
    CHECK(same(cal_add_days(D(1, 1, 2), -10), D(1, 1, 1)));
    CHECK(same(cal_add_months(D(2026, 1, 31), 1), D(2026, 2, 28)));
    CHECK(same(cal_add_months(D(2024, 1, 31), 1), D(2024, 2, 29)));
    CHECK(same(cal_add_months(D(2024, 2, 29), 12), D(2025, 2, 28)));
    CHECK(same(cal_add_months(D(2024, 2, 29), 48), D(2028, 2, 29)));
    CHECK(same(cal_add_months(D(2026, 12, 15), 1), D(2027, 1, 15)));
    CHECK(same(cal_add_months(D(2026, 3, 31), -1), D(2026, 2, 28)));
    CHECK(same(cal_add_months(D(2026, 1, 15), -13), D(2024, 12, 15)));
    CHECK(same(cal_add_months(D(2026, 5, 31), 1), D(2026, 6, 30)));
    CHECK(same(cal_add_months(D(9999, 12, 1), 5), D(9999, 12, 1)));       /* clamped */
    CHECK(same(cal_add_months(D(1, 1, 31), -1), D(1, 1, 31)));
    int32_t y = 2026;
    int m = 12;
    cal_month_step(&y, &m, 1);
    CHECK(y == 2027 && m == 1);
    cal_month_step(&y, &m, -2);
    CHECK(y == 2026 && m == 11);
    CHECK(same(cal_grid_start(2026, 12), D(2026, 11, 30)));
    CHECK(same(cal_grid_start(2026, 6), D(2026, 6, 1)));       /* a Monday */
    CHECK(same(cal_grid_start(2027, 1), D(2026, 12, 28)));
    CHECK_EQ(cal_grid_rows(2026, 12), 5);
    CHECK_EQ(cal_grid_rows(2021, 2), 4);    /* 28 days from a Monday */
    CHECK_EQ(cal_grid_rows(2025, 6), 6);    /* 30 days from a Sunday */
    CHECK_EQ(cal_grid_rows(2024, 2), 5);
}

static void test_text(void)
{
    char text[64], iso[11], t[6];
    cal_format_long(D(2026, 12, 4), text, sizeof text);
    CHECK_STR(text, "Friday, 4 December 2026");
    cal_format_iso(D(7, 3, 9), iso);
    CHECK_STR(iso, "0007-03-09");
    cal_format_time(845, t);
    CHECK_STR(t, "14:05");
    cal_format_time(1440, t);
    CHECK_STR(t, "24:00");
    struct cal_date d;
    CHECK(cal_parse_date("2026-12-04", &d) && same(d, D(2026, 12, 4)));
    CHECK(!cal_parse_date("2026-02-30", &d));
    CHECK(!cal_parse_date("2026-1-04", &d));
    CHECK(!cal_parse_date("abcd-12-04", &d));
    CHECK(!cal_parse_date("0000-01-01", &d));
    CHECK(!cal_parse_date("2026-12-04x", &d));
    int m;
    CHECK(cal_parse_time("9:05", &m, false) && m == 545);
    CHECK(cal_parse_time("00:00", &m, false) && m == 0);
    CHECK(cal_parse_time("24:00", &m, true) && m == 1440);
    CHECK(!cal_parse_time("24:00", &m, false));
    CHECK(!cal_parse_time("12:60", &m, false));
    CHECK(!cal_parse_time("25:00", &m, true));
    CHECK(!cal_parse_time("1200", &m, false));
    cal_reminder_label(15, text, sizeof text);
    CHECK_STR(text, "15 minutes before");
    cal_reminder_label(60, text, sizeof text);
    CHECK_STR(text, "1 hour before");
    cal_reminder_label(1440, text, sizeof text);
    CHECK_STR(text, "1 day before");
    cal_reminder_label(0, text, sizeof text);
    CHECK_STR(text, "At the start");
    cal_reminder_label(CAL_NO_REMINDER, text, sizeof text);
    CHECK_STR(text, "None");
}

/* ===================================================== one event line == */

static void test_event_lines(void)
{
    struct cal_event e, back;
    cal_event_init(&e, D(2026, 12, 4));
    e.id = 0x6c1f02aa;
    e.start = 14 * 60;
    e.end = 15 * 60;
    e.repeat = CAL_REPEAT_WEEKLY;
    e.remind = 15;
    e.color = CAL_COLOR_GREEN;
    strlcpy(e.title, "Meeting with \"Ana\"", sizeof e.title);
    strlcpy(e.place, "Room 2 \\ east", sizeof e.place);
    strlcpy(e.notes, "Line 1\nLine 2\tend", sizeof e.notes);
    char line[CAL_LINE_MAX + 1];
    size_t n = cal_event_format(&e, line, sizeof line);
    CHECK(n > 0);
    CHECK_STR(line, "event id=6c1f02aa date=2026-12-04 time=14:00-15:00 repeat=weekly remind=15 "
                    "color=green title=\"Meeting with \\\"Ana\\\"\" place=\"Room 2 \\\\ east\" "
                    "notes=\"Line 1\\nLine 2\\tend\"");
    CHECK_EQ(cal_event_parse(line, n, &back, NULL), 1);
    CHECK(same_event(&e, &back));
    CHECK_EQ(cal_event_format(&e, line, 20), 0);    /* doesn't fit: nothing */

    const char *why;
    const char *good = "  event date=2027-01-01 title=Lunch time=all-day remind=0 mood=great";
    CHECK_EQ(cal_event_parse(good, strlen(good), &back, &why), 1);
    CHECK(back.id == 0 && back.start == CAL_ALL_DAY && back.remind == 0);
    CHECK_STR(back.title, "Lunch");
    CHECK_STR(back.extra, " mood=great");           /* a newer field, kept */
    CHECK_EQ(cal_event_parse("", 0, &back, NULL), 0);

    /* A newer version's fields are written back exactly (audit 14 L12):
     * an older build editing an event must not drop them. */
    const char *newer = "event date=2027-01-02 alarmb=5 title=Gym later=\"a \\\"b\\\" c\"";
    CHECK_EQ(cal_event_parse(newer, strlen(newer), &back, &why), 1);
    CHECK_STR(back.extra, " alarmb=5 later=\"a \\\"b\\\" c\"");
    strlcpy(back.title, "Gym (moved)", sizeof back.title);
    n = cal_event_format(&back, line, sizeof line);
    CHECK(n > 0);
    CHECK(strstr(line, " title=\"Gym (moved)\" alarmb=5 later=\"a \\\"b\\\" c\"") != NULL);
    struct cal_event again;
    CHECK_EQ(cal_event_parse(line, n, &again, NULL), 1);
    CHECK(same_event(&back, &again));
    /* More unknown fields than an event holds: the whole line is "not
     * understood", so the store keeps it as it is instead of cutting. */
    char crowded[CAL_LINE_MAX];
    size_t c = (size_t)snprintf(crowded, sizeof crowded, "event date=2027-01-02 title=x");
    for (int i = 0; c + 16 < CAL_EXTRA_MAX + 64; i++)
        c += (size_t)snprintf(crowded + c, sizeof crowded - c, " field%c=%08d", 'a' + i % 26, i);
    CHECK_EQ(cal_event_parse(crowded, c, &back, &why), -1);
    CHECK(why != NULL);
    /* The longest event, every text byte escaped, with full kept fields,
     * still fits a line the reader takes. */
    cal_event_init(&back, D(2026, 12, 4));
    back.id = 0xFFFFFFFF;
    back.start = 0;
    back.end = 24 * 60;
    back.remind = CAL_REMIND_MAX;
    back.repeat = CAL_REPEAT_MONTHLY;
    back.color = CAL_COLOR_ORANGE;
    memset(back.title, '"', sizeof back.title - 1);
    memset(back.place, '\\', sizeof back.place - 1);
    memset(back.notes, '\n', sizeof back.notes - 1);
    back.extra[0] = ' ';
    memset(back.extra + 1, 'x', sizeof back.extra - 2);
    back.extra[3] = '=';
    n = cal_event_format(&back, line, sizeof line);
    CHECK(n > 0 && n <= CAL_LINE_MAX);
    CHECK_EQ(cal_event_parse(line, n, &again, NULL), 1);
    CHECK(same_event(&back, &again));
    CHECK_EQ(cal_event_parse("   # a comment", 14, &back, NULL), 0);

    static const char *const bad[] = {
        "event date=2026-12-04 title=\"no end",
        "event date=2026-13-01 title=x",
        "event date=2026-12-04 time=15:00-14:00 title=x",
        "event date=2026-12-04 time=14:00-14:00 title=x",
        "event date=2026-12-04 time=14:00 title=x",
        "event date=2026-12-04 time=24:00-24:00 title=x",
        "event date=2026-12-04 repeat=hourly title=x",
        "event date=2026-12-04 remind=99999 title=x",
        "event date=2026-12-04 remind=-5 title=x",
        "event date=2026-12-04 color=pink title=x",
        "event date=2026-12-04",
        "event date=2026-12-04 title=\"   \"",
        "event title=x",
        "event id=xyz date=2026-12-04 title=x",
        "event id=123456789 date=2026-12-04 title=x",
        "event date=2026-12-04 title=\"x\"y",
        "event date=2026-12-04 title=ab\"c",
        "event date=2026-12-04 title=\"bad \\q escape\"",
        "event date=2026-12-04 =x title=x",
        "event date=2026-12-04 Title=x",
        "eventdate=2026-12-04 title=x",
        "garbage",
        "event",
    };
    int wrong = 0;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        why = NULL;
        if (cal_event_parse(bad[i], strlen(bad[i]), &back, &why) != -1 || why == NULL) {
            printf("    accepted: %s\n", bad[i]);
            wrong++;
        }
    }
    CHECK_EQ(wrong, 0);

    /* Over-long text is cut, never in the middle of a character. */
    char longline[1200];
    size_t at = (size_t)snprintf(longline, sizeof longline, "event date=2026-12-04 title=\"");
    for (int i = 0; i < 200; i++) {
        longline[at++] = (char)0xC3;     /* é */
        longline[at++] = (char)0xA9;
    }
    longline[at++] = '"';
    longline[at] = '\0';
    CHECK_EQ(cal_event_parse(longline, at, &back, NULL), 1);
    size_t tl = strlen(back.title);
    CHECK(tl < CAL_TITLE_MAX && tl % 2 == 0 && (uint8_t)back.title[tl - 1] == 0xA9);

    /* Problems, as the editor shows them. */
    cal_event_init(&e, D(2026, 12, 4));
    CHECK(cal_event_problem(&e) != NULL);           /* no title            */
    strlcpy(e.title, "x", sizeof e.title);
    CHECK(cal_event_problem(&e) == NULL);
    e.start = 600;
    e.end = 600;
    CHECK_STR(cal_event_problem(&e), "The end must be after the start.");
    e.end = 1441;
    CHECK(cal_event_problem(&e) != NULL);
    e.end = 1440;
    CHECK(cal_event_problem(&e) == NULL);
    e.date = D(2026, 2, 29);
    CHECK(cal_event_problem(&e) != NULL);
}

/* ========================================================= a whole file == */

static void test_parse_files(void)
{
    struct cal_store s;
    cal_store_init(&s, "/tmp/unused.events");
    CHECK_EQ(cal_store_parse(&s, "", 0), 0);
    CHECK_EQ(s.count, 0);
    CHECK_EQ(s.skipped, 0);

    const char *text =
        "# a comment\r\n"
        "event id=00000001 date=2026-12-04 time=09:00-10:00 title=\"First\"\r\n"
        "\n"
        "event id=00000002 date=2026-12-05 title=Broken\"\n"
        "this is not an event\n"
        "event id=00000001 date=2026-12-06 title=\"Same id\"\n"
        "event date=2026-12-07 title=\"No id\"\n"
        "event id=00000003 date=2026-12-08 title=\"Last, no newline\"";
    CHECK_EQ(cal_store_parse(&s, text, strlen(text)), 0);
    CHECK_EQ(s.count, 4);
    CHECK_EQ(s.skipped, 2);
    CHECK_EQ(s.first_bad_line, 4);
    if (s.count == 4) {
        CHECK_EQ(s.events[0].id, 1);
        CHECK(s.events[1].id != 0 && s.events[1].id != 1 && s.events[1].id != 3);
        CHECK(s.events[2].id != 0 && s.events[2].id != s.events[1].id);
        CHECK_STR(s.events[3].title, "Last, no newline");
    }
    /* The made-up ids are the same every time the file is read. */
    uint32_t made1 = s.count == 4 ? s.events[1].id : 0, made2 = s.count == 4 ? s.events[2].id : 0;
    CHECK(s.kept != NULL && strstr(s.kept, "this is not an event\n") != NULL);
    CHECK(s.kept != NULL && strstr(s.kept, "title=Broken\"") != NULL);

    /* Written out and read again: the same events, the bad lines kept. */
    char *out;
    size_t size;
    CHECK_EQ(cal_store_format(&s, &out, &size), 0);
    struct cal_store again;
    cal_store_init(&again, "/tmp/unused.events");
    CHECK_EQ(cal_store_parse(&again, out, size), 0);
    CHECK_EQ(again.count, 4);
    CHECK_EQ(again.skipped, 2);
    for (int i = 0; i < again.count && i < s.count; i++)
        CHECK(same_event(&again.events[i], &s.events[i]));
    free(out);
    CHECK_EQ(cal_store_parse(&again, text, strlen(text)), 0);
    CHECK(again.count == 4 && again.events[1].id == made1 && again.events[2].id == made2);
    cal_store_free(&again);

    /* A huge line is skipped - and kept, to be written back (audit 14:
     * nothing in a readable file is dropped); the next line still counts. */
    size_t huge = 100000;
    char *big = malloc(huge + 200);
    CHECK(big != NULL);
    if (big != NULL) {
        size_t n = (size_t)snprintf(big, 200, "event date=2026-12-04 title=\"");
        memset(big + n, 'x', huge);
        n += huge;
        n += (size_t)snprintf(big + n, 200, "\"\nevent date=2026-12-05 title=ok\n");
        CHECK_EQ(cal_store_parse(&s, big, n), 0);
        CHECK_EQ(s.count, 1);
        CHECK_EQ(s.skipped, 1);
        CHECK_EQ(s.kept_size, huge + 30 + 1);
        free(big);
    }

    /* Too many events: the first CAL_EVENTS_MAX count, the rest are kept
     * as they are (as far as CAL_KEPT_MAX goes). */
    size_t many = CAL_EVENTS_MAX + 10;
    char *lots = malloc(many * 48 + 1);
    CHECK(lots != NULL);
    if (lots != NULL) {
        size_t n = 0;
        for (size_t i = 0; i < many; i++)
            n += (size_t)snprintf(lots + n, 48, "event date=2026-12-04 title=e%u\n", (unsigned)i);
        CHECK_EQ(cal_store_parse(&s, lots, n), 0);
        CHECK_EQ(s.count, CAL_EVENTS_MAX);
        CHECK_EQ(s.skipped, 10);
        free(lots);
    }
    /* Just a header, or just junk: an empty calendar, no crash. */
    CHECK_EQ(cal_store_parse(&s, "# x\n# y\n", 8), 0);
    CHECK_EQ(s.count, 0);
    CHECK_EQ(cal_store_parse(&s, "\n\n\n\x01\x02\xFF\n", 7), 0);
    CHECK_EQ(s.count, 0);
    CHECK_EQ(s.skipped, 1);
    cal_store_free(&s);
}

/* ======================================================= a real file == */

#define PATH "/tmp/calendar-selftest.events"

static void remove_files(void)
{
    file_delete(PATH);
    file_delete(PATH ".new");
    file_delete(PATH ".old");
    file_delete(PATH ".lock");
}

static int write_text(const char *path, const char *text, size_t size)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return h;
    long n = file_write(h, text, size);
    handle_close(h);
    return n == (long)size ? 0 : -EIO;
}

static uint64_t file_size(const char *path)
{
    struct file_info info;
    return file_stat(path, &info) == 0 ? info.size : 0;
}

static struct cal_event make(const char *title, struct cal_date d, int start, int end)
{
    struct cal_event e;
    cal_event_init(&e, d);
    strlcpy(e.title, title, sizeof e.title);
    e.start = (int16_t)start;
    e.end = (int16_t)end;
    return e;
}

static void test_store_files(void)
{
    remove_files();
    struct cal_store a, b;
    cal_store_init(&a, PATH);
    cal_store_init(&b, PATH);
    CHECK_EQ(cal_store_load(&a), 0);                /* no file: empty      */
    CHECK_EQ(a.count, 0);
    CHECK(!cal_store_changed(&a));

    struct cal_event e1 = make("One", D(2026, 12, 4), 600, 660);
    struct cal_event e2 = make("Two", D(2026, 12, 5), CAL_ALL_DAY, CAL_ALL_DAY);
    CHECK_EQ(cal_store_add(&a, &e1), 0);
    CHECK_EQ(cal_store_add(&a, &e2), 0);
    CHECK(e1.id != 0 && e2.id != 0 && e1.id != e2.id);
    CHECK_EQ(a.count, 2);
    CHECK(!cal_store_changed(&a));                  /* our own write       */

    /* Another program sees them, and adds one; the first notices. */
    CHECK_EQ(cal_store_load(&b), 0);
    CHECK_EQ(b.count, 2);
    struct cal_event e3 = make("Three", D(2026, 12, 6), 0, 1440);
    CHECK_EQ(cal_store_add(&b, &e3), 0);
    CHECK(cal_store_changed(&a));
    CHECK_EQ(cal_store_refresh(&a), 1);
    CHECK_EQ(a.count, 3);
    CHECK_EQ(cal_store_refresh(&a), 0);

    /* Changing in one program doesn't undo what the other did: a changes
     * e1 without having seen b's newest add. */
    struct cal_event e4 = make("Four", D(2026, 12, 7), 60, 120);
    CHECK_EQ(cal_store_add(&b, &e4), 0);
    struct cal_event changed = *cal_store_find(&a, e1.id);
    strlcpy(changed.title, "One, renamed", sizeof changed.title);
    CHECK_EQ(cal_store_update(&a, &changed), 0);
    CHECK_EQ(a.count, 4);
    CHECK(cal_store_find(&a, e4.id) != NULL);
    CHECK_STR(cal_store_find(&a, e1.id)->title, "One, renamed");

    /* Remove; a second remove finds nothing. */
    CHECK_EQ(cal_store_remove(&b, e2.id), 0);
    CHECK_EQ(cal_store_remove(&a, e2.id), -ENOENT);
    CHECK_EQ(a.count, 3);
    CHECK_EQ(cal_store_update(&a, &e2), -ENOENT);
    struct cal_event invalid = make("", D(2026, 12, 4), CAL_ALL_DAY, CAL_ALL_DAY);
    CHECK_EQ(cal_store_add(&a, &invalid), -EINVAL);

    /* A damaged file: the good lines count, the bad one survives a save. */
    const char *damaged = "event id=0000000a date=2026-12-04 title=Good\n"
                          "event id=0000000b date=2026-99-04 title=Bad\n";
    CHECK_EQ(write_text(PATH, damaged, strlen(damaged)), 0);
    CHECK_EQ(cal_store_load(&a), 0);
    CHECK_EQ(a.count, 1);
    CHECK_EQ(a.skipped, 1);
    struct cal_event e5 = make("Five", D(2026, 12, 9), CAL_ALL_DAY, CAL_ALL_DAY);
    CHECK_EQ(cal_store_add(&a, &e5), 0);
    CHECK_EQ(a.count, 2);
    char *text = NULL;
    int h = file_open(PATH, FILE_READ);
    if (h >= 0) {
        text = malloc(4096);
        long n = text != NULL ? file_read(h, text, 4095) : -1;
        if (n >= 0)
            text[n] = '\0';
        handle_close(h);
    }
    CHECK(text != NULL && strstr(text, "date=2026-99-04 title=Bad") != NULL);
    CHECK(text != NULL && strstr(text, "title=\"Five\"") != NULL);
    free(text);

    /* A stale lock (its program is gone: the file isn't open) is taken
     * over; a held one makes saving give up with -EBUSY. */
    CHECK_EQ(write_text(PATH ".lock", "", 0), 0);
    struct cal_event e6 = make("Six", D(2026, 12, 10), CAL_ALL_DAY, CAL_ALL_DAY);
    CHECK_EQ(cal_store_add(&a, &e6), 0);
    int held = file_open(PATH ".lock", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
    CHECK(held >= 0);
    struct cal_event e7 = make("Seven", D(2026, 12, 11), CAL_ALL_DAY, CAL_ALL_DAY);
    CHECK_EQ(cal_store_add(&a, &e7), -EBUSY);
    handle_close(held);
    file_delete(PATH ".lock");

    /* A save interrupted between its renames: .new is the good one. */
    const char *newer = "event id=00000042 date=2026-12-24 title=\"From .new\"\n";
    CHECK_EQ(file_rename(PATH, PATH ".old"), 0);
    CHECK_EQ(write_text(PATH ".new", newer, strlen(newer)), 0);
    struct cal_event e8 = make("Eight", D(2026, 12, 25), CAL_ALL_DAY, CAL_ALL_DAY);
    CHECK_EQ(cal_store_add(&a, &e8), 0);
    CHECK_EQ(a.count, 2);
    CHECK(cal_store_find(&a, 0x42) != NULL);
    struct file_info info;
    CHECK(file_stat(PATH ".new", &info) == -ENOENT && file_stat(PATH ".old", &info) == -ENOENT);

    /* A change whose file would pass CAL_FILE_MAX is refused, the file
     * as it was and still readable (audit 14 M3: once the writer made a
     * file the reader then refused, and the calendar was locked out). A
     * file of kept lines just under the limit; a small event still fits. */
    {
        size_t target = CAL_FILE_MAX - 600, line_len = 60000, n = 0;
        char *junk = malloc(target);
        CHECK(junk != NULL);
        if (junk != NULL) {
            while (n < target) {
                size_t len = target - n < line_len ? target - n : line_len;
                memcpy(junk + n, "junk ", len < 5 ? len : 5);
                if (len > 5)
                    memset(junk + n + 5, 'j', len - 5);
                junk[n + len - 1] = '\n';
                n += len;
            }
            CHECK_EQ(write_text(PATH, junk, target), 0);
            free(junk);
            struct cal_store c;
            cal_store_init(&c, PATH);
            CHECK_EQ(cal_store_load(&c), 0);
            CHECK(c.skipped > 0 && c.kept_size == target);
            struct cal_event wordy = make("Wordy", D(2026, 12, 7), CAL_ALL_DAY, CAL_ALL_DAY);
            memset(wordy.notes, '"', sizeof wordy.notes - 1);
            CHECK_EQ(cal_store_add(&c, &wordy), -EFBIG);
            CHECK_EQ(file_size(PATH), target);
            CHECK(strstr(cal_store_error_text(-EFBIG), "too big") != NULL);
            struct cal_event small = make("Small", D(2026, 12, 7), CAL_ALL_DAY, CAL_ALL_DAY);
            CHECK_EQ(cal_store_add(&c, &small), 0);
            CHECK(file_size(PATH) > target && file_size(PATH) <= CAL_FILE_MAX);
            CHECK_EQ(cal_store_load(&c), 0);        /* what it wrote reads  */
            CHECK(c.count == 1 && c.kept_size == target);
            cal_store_free(&c);
        }
    }

    /* A full calendar of the longest lines fits the file the reader
     * takes, and reads back whole. */
    {
        struct cal_store full;
        cal_store_init(&full, PATH);
        struct cal_event w = make("x", D(2026, 12, 4), 0, 24 * 60);
        memset(w.title, '"', sizeof w.title - 1);
        memset(w.place, '"', sizeof w.place - 1);
        memset(w.notes, '"', sizeof w.notes - 1);
        w.extra[0] = ' ';
        memset(w.extra + 1, 'y', sizeof w.extra - 2);
        w.extra[3] = '=';
        full.events = malloc(CAL_EVENTS_MAX * sizeof *full.events);
        CHECK(full.events != NULL);
        if (full.events != NULL) {
            full.capacity = full.count = CAL_EVENTS_MAX;
            for (int i = 0; i < CAL_EVENTS_MAX; i++) {
                full.events[i] = w;
                full.events[i].id = 0x10000000u + (uint32_t)i;
            }
            char *text;
            size_t size;
            CHECK_EQ(cal_store_format(&full, &text, &size), 0);
            CHECK(size <= CAL_FILE_MAX - CAL_KEPT_MAX);
            struct cal_store back;
            cal_store_init(&back, PATH);
            CHECK_EQ(cal_store_parse(&back, text, size), 0);
            CHECK(back.count == CAL_EVENTS_MAX && back.skipped == 0);
            CHECK(back.count == CAL_EVENTS_MAX && same_event(&back.events[1999], &full.events[1999]));
            free(text);
            cal_store_free(&back);
        }
        cal_store_free(&full);
    }

    /* A file too big is not read - nor overwritten. */
    size_t big = CAL_FILE_MAX + 100;
    char *junk = malloc(big);
    CHECK(junk != NULL);
    if (junk != NULL) {
        memset(junk, '#', big);
        CHECK_EQ(write_text(PATH, junk, big), 0);
        free(junk);
        CHECK_EQ(cal_store_load(&b), -EFBIG);
        CHECK(b.count > 0);                         /* kept what it had    */
        CHECK_EQ(cal_store_add(&b, &e8), -EFBIG);
        CHECK_EQ(file_size(PATH), big);
    }
    /* Not a text file. */
    CHECK_EQ(write_text(PATH, "event\0x", 7), 0);
    CHECK_EQ(cal_store_load(&b), -EINVAL);
    /* Gone again: an empty calendar. */
    remove_files();
    CHECK(cal_store_changed(&b));
    CHECK_EQ(cal_store_refresh(&b), 1);
    CHECK_EQ(b.count, 0);
    cal_store_free(&a);
    cal_store_free(&b);
    remove_files();
}

/* ============================================================ repeats == */

static void test_repeats(void)
{
    struct cal_event w = make("Weekly", D(2026, 12, 4), 600, 660);
    w.repeat = CAL_REPEAT_WEEKLY;
    int64_t d;
    CHECK(cal_occurs_on(&w, DN(2026, 12, 4)));
    CHECK(cal_occurs_on(&w, DN(2026, 12, 11)));
    CHECK(!cal_occurs_on(&w, DN(2026, 12, 10)));
    CHECK(!cal_occurs_on(&w, DN(2026, 11, 27)));    /* before it began     */
    CHECK(cal_next_occurrence(&w, DN(2026, 12, 5), &d) && d == DN(2026, 12, 11));
    CHECK(cal_next_occurrence(&w, DN(2020, 1, 1), &d) && d == DN(2026, 12, 4));
    CHECK(cal_occurs_on(&w, DN(2036, 12, 5)));      /* 522 weeks later     */

    struct cal_event m = make("Monthly", D(2026, 1, 31), CAL_ALL_DAY, CAL_ALL_DAY);
    m.repeat = CAL_REPEAT_MONTHLY;
    CHECK(cal_occurs_on(&m, DN(2026, 2, 28)));      /* the last day        */
    CHECK(cal_occurs_on(&m, DN(2026, 3, 31)));
    CHECK(cal_occurs_on(&m, DN(2026, 4, 30)));
    CHECK(!cal_occurs_on(&m, DN(2026, 3, 28)));
    CHECK(cal_occurs_on(&m, DN(2028, 2, 29)));
    CHECK(cal_next_occurrence(&m, DN(2026, 2, 1), &d) && d == DN(2026, 2, 28));
    CHECK(cal_next_occurrence(&m, DN(2026, 3, 1), &d) && d == DN(2026, 3, 31));

    struct cal_event y = make("Leap birthday", D(2024, 2, 29), CAL_ALL_DAY, CAL_ALL_DAY);
    y.repeat = CAL_REPEAT_YEARLY;
    CHECK(cal_occurs_on(&y, DN(2025, 2, 28)));
    CHECK(!cal_occurs_on(&y, DN(2025, 3, 1)));
    CHECK(cal_occurs_on(&y, DN(2028, 2, 29)));
    CHECK(!cal_occurs_on(&y, DN(2028, 2, 28)));
    CHECK(cal_next_occurrence(&y, DN(2025, 3, 1), &d) && d == DN(2026, 2, 28));
    CHECK(cal_next_occurrence(&y, DN(9999, 3, 1), &d) == false);    /* the end of time */

    struct cal_event one = make("Once", D(2026, 12, 4), 600, 660);
    CHECK(!cal_next_occurrence(&one, DN(2026, 12, 5), &d));
    CHECK(cal_occurs_on(&one, DN(2026, 12, 4)));

    /* A week of everything, sorted: day, all-day first, then by time. */
    struct cal_event list[4];
    list[0] = make("Daily standup", D(2026, 11, 1), 9 * 60, 9 * 60 + 15);
    list[0].repeat = CAL_REPEAT_DAILY;
    list[1] = make("B lunch", D(2026, 12, 2), 12 * 60, 13 * 60);
    list[2] = make("A holiday", D(2026, 12, 2), CAL_ALL_DAY, CAL_ALL_DAY);
    list[3] = make("Early", D(2026, 12, 2), 7 * 60, 8 * 60);
    struct cal_occurrence occ[16];
    int n = cal_occurrences(list, 4, DN(2026, 11, 30), DN(2026, 12, 6), occ, 16);
    CHECK_EQ(n, 10);
    if (n == 10) {
        CHECK(occ[0].day == DN(2026, 11, 30) && occ[0].event == &list[0]);
        CHECK(occ[2].day == DN(2026, 12, 2) && occ[2].event == &list[2]);   /* all day */
        CHECK(occ[3].event == &list[3]);                                    /* 07:00   */
        CHECK(occ[4].event == &list[0]);                                    /* 09:00   */
        CHECK(occ[5].event == &list[1]);                                    /* 12:00   */
        CHECK(occ[9].day == DN(2026, 12, 6));
    }
    CHECK_EQ(cal_occurrences(list, 4, DN(2026, 11, 30), DN(2026, 12, 6), occ, 3), 10);
    CHECK_EQ(cal_occurrences(list, 4, DN(2026, 10, 1), DN(2026, 10, 31), occ, 16), 0);
    bool busy[7];
    cal_busy_days(&list[1], 3, DN(2026, 11, 30), 7, busy);
    CHECK(!busy[0] && !busy[1] && busy[2] && !busy[3] && !busy[6]);
    /* A daily event over a long range is capped, not looped forever. */
    struct cal_occurrence many[8];
    CHECK_EQ(cal_occurrences(list, 1, DN(2026, 11, 1), DN(2099, 1, 1), many, 8), 400);
}

/* ========================================================== reminders == */

static void test_reminders(void)
{
    struct cal_event e[4];
    e[0] = make("Meeting with Ana", D(2026, 12, 4), 14 * 60, 15 * 60);
    e[0].remind = 15;
    strlcpy(e[0].place, "Room 2", sizeof e[0].place);
    struct cal_due due[8];
    char title[CAL_TITLE_MAX], body[160];

    /* Due in the minute it fires, not before, not again after. */
    CHECK_EQ(cal_reminders_due(e, 1, T(2026, 12, 4, 13, 44), T(2026, 12, 4, 13, 45), due, 8), 1);
    CHECK_EQ(due[0].fire, T(2026, 12, 4, 13, 45));
    CHECK_EQ(due[0].day, DN(2026, 12, 4));
    CHECK_EQ(cal_reminders_due(e, 1, T(2026, 12, 4, 13, 40), T(2026, 12, 4, 13, 44), due, 8), 0);
    CHECK_EQ(cal_reminders_due(e, 1, T(2026, 12, 4, 13, 45), T(2026, 12, 4, 13, 46), due, 8), 0);
    CHECK_EQ(cal_next_reminder(e, 1, T(2026, 12, 4, 13, 0)), T(2026, 12, 4, 13, 45));
    CHECK_EQ(cal_next_reminder(e, 1, T(2026, 12, 4, 13, 45)), INT64_MAX);
    due[0].event = &e[0];
    due[0].day = DN(2026, 12, 4);
    cal_reminder_text(&due[0], T(2026, 12, 4, 13, 45), title, sizeof title, body, sizeof body);
    CHECK_STR(title, "Meeting with Ana");
    CHECK_STR(body, "in 15 minutes, 14:00 \xC2\xB7 Room 2");
    cal_reminder_text(&due[0], T(2026, 12, 4, 14, 0), title, sizeof title, body, sizeof body);
    CHECK_STR(body, "now, 14:00 \xC2\xB7 Room 2");
    cal_reminder_text(&due[0], T(2026, 12, 4, 13, 0), title, sizeof title, body, sizeof body);
    CHECK_STR(body, "in 1 hour, 14:00 \xC2\xB7 Room 2");
    cal_reminder_text(&due[0], T(2026, 12, 4, 14, 10), title, sizeof title, body, sizeof body);
    CHECK_STR(body, "started at 14:00 \xC2\xB7 Room 2");

    /* Across midnight: the reminder is on the day before the event. */
    e[1] = make("Night train", D(2026, 12, 5), 10, 70);
    e[1].remind = 30;
    CHECK_EQ(cal_reminders_due(&e[1], 1, T(2026, 12, 4, 23, 39), T(2026, 12, 4, 23, 40), due, 8), 1);
    CHECK_EQ(due[0].day, DN(2026, 12, 5));
    cal_reminder_text(&due[0], T(2026, 12, 4, 23, 40), title, sizeof title, body, sizeof body);
    CHECK_STR(body, "in 30 minutes, 00:10");
    CHECK_EQ(cal_next_reminder(&e[1], 1, T(2026, 12, 4, 12, 0)), T(2026, 12, 4, 23, 40));

    /* A day before. */
    e[2] = make("Dentist", D(2026, 12, 5), 9 * 60, 10 * 60);
    e[2].remind = 1440;
    CHECK_EQ(cal_next_reminder(&e[2], 1, T(2026, 12, 1, 0, 0)), T(2026, 12, 4, 9, 0));
    CHECK_EQ(cal_reminders_due(&e[2], 1, T(2026, 12, 4, 8, 59), T(2026, 12, 4, 9, 0), due, 8), 1);
    cal_reminder_text(&due[0], T(2026, 12, 4, 9, 0), title, sizeof title, body, sizeof body);
    CHECK_STR(body, "tomorrow, 09:00");

    /* Repeating: every day at 08:00, at the start; and long after its
     * first day. */
    e[3] = make("Pills", D(2020, 1, 1), 8 * 60, 8 * 60 + 5);
    e[3].repeat = CAL_REPEAT_DAILY;
    e[3].remind = 0;
    CHECK_EQ(cal_next_reminder(&e[3], 1, T(2026, 12, 4, 8, 0)), T(2026, 12, 5, 8, 0));
    CHECK_EQ(cal_next_reminder(&e[3], 1, T(2026, 12, 4, 7, 59)), T(2026, 12, 4, 8, 0));
    CHECK_EQ(cal_reminders_due(&e[3], 1, T(2026, 12, 4, 7, 0), T(2026, 12, 4, 8, 0), due, 8), 1);
    /* Asleep for three days: only the last day's reminders come. */
    CHECK_EQ(cal_reminders_due(&e[3], 1, T(2026, 12, 1, 7, 0), T(2026, 12, 4, 8, 0), due, 8), 1);
    struct cal_event weekly = e[0];
    weekly.date = D(2026, 11, 6);
    weekly.repeat = CAL_REPEAT_WEEKLY;
    CHECK_EQ(cal_next_reminder(&weekly, 1, T(2026, 12, 4, 14, 0)), T(2026, 12, 11, 13, 45));

    /* All day: counted from 09:00. */
    struct cal_event allday = make("Holiday", D(2026, 12, 4), CAL_ALL_DAY, CAL_ALL_DAY);
    allday.remind = 0;
    CHECK_EQ(cal_next_reminder(&allday, 1, T(2026, 12, 4, 0, 0)), T(2026, 12, 4, 9, 0));
    due[0].event = &allday;
    due[0].day = DN(2026, 12, 4);
    cal_reminder_text(&due[0], T(2026, 12, 4, 9, 0), title, sizeof title, body, sizeof body);
    CHECK_STR(body, "today, all day");
    due[0].day = DN(2026, 12, 12);
    cal_reminder_text(&due[0], T(2026, 12, 4, 9, 0), title, sizeof title, body, sizeof body);
    CHECK_STR(body, "Sat 12 Dec, all day");

    /* Several at once, in order of time; none without a reminder. */
    struct cal_event two[3];
    two[0] = make("Later", D(2026, 12, 4), 10 * 60, 11 * 60);
    two[0].remind = 0;
    two[1] = make("Sooner", D(2026, 12, 4), 9 * 60 + 30, 10 * 60);
    two[1].remind = 0;
    two[2] = make("Silent", D(2026, 12, 4), 9 * 60 + 45, 10 * 60);
    CHECK_EQ(cal_reminders_due(two, 3, T(2026, 12, 4, 9, 0), T(2026, 12, 4, 10, 0), due, 8), 2);
    CHECK(due[0].event == &two[1] && due[1].event == &two[0]);
    CHECK_EQ(cal_reminders_due(two, 3, T(2026, 12, 4, 9, 0), T(2026, 12, 4, 10, 0), due, 1), 1);
    CHECK_EQ(cal_reminders_due(two, 3, T(2026, 12, 4, 10, 0), T(2026, 12, 4, 9, 0), due, 8), 0);
    CHECK_EQ(cal_next_reminder(two, 0, 0), INT64_MAX);
}

/* ========================================================== quick add == */

static void test_quick(void)
{
    struct cal_event e;
    CHECK(cal_quick_event("14:00 Meeting with Ana", D(2026, 12, 4), &e));
    CHECK(e.start == 840 && e.end == 900 && e.remind == CAL_QUICK_REMINDER);
    CHECK_STR(e.title, "Meeting with Ana");
    CHECK(cal_quick_event("  9:30-10:15 Dentist  ", D(2026, 12, 4), &e));
    CHECK(e.start == 570 && e.end == 615);
    CHECK_STR(e.title, "Dentist");
    CHECK(cal_quick_event("Lunch", D(2026, 12, 4), &e));
    CHECK(e.start == CAL_ALL_DAY && e.remind == CAL_NO_REMINDER);
    CHECK(cal_quick_event("2027 plans", D(2026, 12, 4), &e));
    CHECK(e.start == CAL_ALL_DAY);
    CHECK_STR(e.title, "2027 plans");
    CHECK(cal_quick_event("23:30 Late", D(2026, 12, 4), &e));
    CHECK(e.end == 1440);
    CHECK(cal_quick_event("22:00-24:00 Party", D(2026, 12, 4), &e));
    CHECK(e.end == 1440);
    CHECK(!cal_quick_event("15:00-14:00 Backwards", D(2026, 12, 4), &e));
    CHECK(!cal_quick_event("14:00", D(2026, 12, 4), &e));
    CHECK(!cal_quick_event("   ", D(2026, 12, 4), &e));
    CHECK(!cal_quick_event("x", D(2026, 2, 30), &e));
}

/* ========================================================= app model == */

static void test_app_model(void)
{
    /* The week a date is in, and the period steps of each view. */
    CHECK(same(cal_week_start(D(2026, 12, 4), 1), D(2026, 11, 30)));
    CHECK(same(cal_week_start(D(2026, 11, 30), 1), D(2026, 11, 30)));
    CHECK(same(cal_week_start(D(2027, 1, 3), 1), D(2026, 12, 28)));
    /* Weeks that start on Sunday (7) or Saturday (6), the Regional
     * setting (K481), and a bad value falling back to Monday. */
    CHECK(same(cal_week_start(D(2026, 12, 4), 7), D(2026, 11, 29)));
    CHECK(same(cal_week_start(D(2026, 11, 29), 7), D(2026, 11, 29)));
    CHECK(same(cal_week_start(D(2026, 12, 4), 6), D(2026, 11, 28)));
    CHECK(same(cal_week_start(D(2026, 12, 5), 6), D(2026, 12, 5)));
    CHECK(same(cal_week_start(D(2026, 12, 4), 0), D(2026, 11, 30)));
    CHECK(same(cal_week_start(D(2026, 12, 4), 8), D(2026, 11, 30)));
    /* February 2026 starts on a Sunday: 4 rows when weeks start then. */
    CHECK(same(cal_grid_start_from(2026, 2, 1), D(2026, 1, 26)));
    CHECK(same(cal_grid_start_from(2026, 2, 7), D(2026, 2, 1)));
    CHECK(same(cal_grid_start_from(2026, 2, 6), D(2026, 1, 31)));
    CHECK_EQ(cal_grid_rows_from(2026, 2, 1), 5);
    CHECK_EQ(cal_grid_rows_from(2026, 2, 7), 4);
    CHECK_EQ(cal_grid_rows_from(2026, 2, 6), 5);
    CHECK_EQ(cal_grid_rows_from(2026, 8, 1), 6);   /* 1 August 2026 is a Saturday */
    CHECK_EQ(cal_grid_rows_from(2026, 8, 6), 5);
    CHECK(same(calapp_step(D(2026, 1, 31), VIEW_MONTH, 1), D(2026, 2, 28)));
    CHECK(same(calapp_step(D(2026, 12, 4), VIEW_WEEK, -1), D(2026, 11, 27)));
    CHECK(same(calapp_step(D(2026, 12, 31), VIEW_DAY, 1), D(2027, 1, 1)));
    /* Dragging snaps to 15 minutes and keeps the event within its day. */
    CHECK_EQ(calapp_snap(14 * 60 + 7), 14 * 60);
    CHECK_EQ(calapp_snap(14 * 60 + 8), 14 * 60 + 15);
    struct cal_event e = make("x", D(2026, 12, 4), 600, 690);
    calapp_move(&e, D(2026, 12, 6), 23 * 60);
    CHECK(same(e.date, D(2026, 12, 6)) && e.start == 1440 - 90 && e.end == 1440);
    calapp_move(&e, D(2026, 12, 7), -30);
    CHECK(e.start == 0 && e.end == 90);
    /* Search matches title, place and notes, ignoring case. */
    struct cal_event s = make("Meeting with Ana", D(2026, 12, 4), 600, 660);
    strlcpy(s.place, "Room 2", sizeof s.place);
    strlcpy(s.notes, "bring SLIDES", sizeof s.notes);
    CHECK(calapp_matches(&s, "ana"));
    CHECK(calapp_matches(&s, "room"));
    CHECK(calapp_matches(&s, "slides"));
    CHECK(!calapp_matches(&s, "dentist"));
    CHECK(calapp_matches(&s, ""));
}

/* --------------------------------------------------- reference pictures -- */

/* The window in four fixed states (a fixed "today", fixed events), drawn
 * headless through kui and hashed (golden.h; PLAN.md TK1, TK4). On kui
 * (TK4) the pictures are the old ones pixel for pixel but for the decided
 * looks the owner accepted on 21 December 2026: the text box (B), the
 * colour swatches (B) and the toolkit's 16-point chevrons. A changed hash
 * is printed with the new number; the picture is looked at (--golden-out)
 * before it is changed. */
#define GOLDEN_CALENDAR_MONTH   0xc9c38b8910681cdcull
#define GOLDEN_CALENDAR_WEEK    0xb1c96b6736810ce5ull
#define GOLDEN_CALENDAR_DAY     0x87fd22915ecf02deull
#define GOLDEN_CALENDAR_EDITOR  0x708c872fff4aa27bull
#define GOLDEN_CALENDAR_MONTH_LIGHT  0xf8f6785b469fbf97ull
#define GOLDEN_CALENDAR_WEEK_150     0x45e27f031c1dc097ull
#define GOLDEN_CALENDAR_MONTH_SUNDAY 0x8926bbecedfef772ull
/* TK9: the month at 150% text (its day numbers whole, not "..."), and in
 * high contrast (K582, 25 December 2026: all-day chips on the window's ground) */
#define GOLDEN_CALENDAR_MONTH_TEXT_150 0xf72bf5bcafa5871aull
#define GOLDEN_CALENDAR_MONTH_CONTRAST 0x8df65a075aa0081cull

static const char picture_events[] =
    "event id=00000101 date=2026-12-07 time=09:00-10:30 color=blue title=\"Planning\" place=\"Room 2\"\n"
    "event id=00000102 date=2026-12-08 time=13:00-14:00 color=green title=\"Lunch with Ana\"\n"
    "event id=00000103 date=2026-12-09 color=orange title=\"Release day\"\n"
    "event id=00000104 date=2026-12-10 time=16:00-17:30 color=purple title=\"Review\"\n"
    "event id=00000105 date=2026-12-10 time=08:30-09:00 color=red title=\"Dentist\"\n"
    "event id=00000106 date=2026-12-24 color=teal title=\"Holiday\"\n";

/* The window at 940 x 640, drawn headless through the toolkit as the app
 * runs it (kui_app_*), and hashed. */
static int picture_setup(kui_app *a, void *user)
{
    (void)user;
    return calendar_templates(kui_app_ui(a));
}

/* The person's choices the pictures are drawn with (K481); NULL: the
 * defaults. The window is 940 x 640 points at their scale. */
static const struct kui_choices *shown_choices;

/* Called with each picture before it is hashed (NULL: none). */
static void (*picture_probe)(const struct gfx_surface *s);

/* K582, option B: in high contrast an all-day chip ("Release day", the
 * 9th) has the window's ground inside its edge, so its white text is
 * 21:1; in the dark theme it is the event's colour. 1 if that holds. */
static int chip_ground_is_window(const struct gfx_surface *s)
{
    for (int i = 0; i < app.target_count; i++) {
        const struct target *t = &app.targets[i];
        if (t->kind != T_EVENT || t->id != 0x103)
            continue;
        /* Right of the title, inside the edge. */
        int32_t x = t->rect.x + t->rect.w - PX(5), y = t->rect.y + t->rect.h / 2;
        if (x < 0 || y < 0 || x >= s->width || y >= s->height)
            return -1;
        uint32_t got = s->pixels[y * s->stride + x] & 0xFFFFFF;
        return got == (INK(WINDOW) & 0xFFFFFF);
    }
    return -1;                          /* the chip wasn't drawn */
}

static int chip_seen_dark = -2, chip_seen_contrast = -2;

static void probe_dark(const struct gfx_surface *s)
{
    chip_seen_dark = chip_ground_is_window(s);
}

static void probe_contrast(const struct gfx_surface *s)
{
    chip_seen_contrast = chip_ground_is_window(s);
}

static void picture(const char *name, uint64_t expected)
{
    struct gfx_surface s;
    checks++;
    uint32_t scale = shown_choices != NULL ? shown_choices->scale : 100;
    int32_t width = (int32_t)(940 * scale / 100), height = (int32_t)(640 * scale / 100);
    if (gfx_surface_alloc(&s, width, height) < 0) {
        printf("FAIL picture %s: no memory\n", name);
        failures++;
        return;
    }
    struct kui_app_def def = { .size = sizeof def, .state = &app, .view = calendar_view,
                               .update = calendar_update, .setup = picture_setup };
    kui_app *a = NULL;
    int r = kui_app_create(&def, &a);
    if (r == 0 && shown_choices != NULL &&
        kui_app_follow(a, shown_choices, kui_system_theme(shown_choices->dark)) < 0)
        r = -EINVAL;
    if (r == 0)
        r = kui_app_frame(a, width, height);
    if (r != 0) {
        printf("FAIL picture %s: the window (%d)\n", name, r);
        failures++;
    } else {
        kui_paint(kui_app_ui(a), &s, true);
        if (picture_probe != NULL)
            picture_probe(&s);
        if (golden_check("calendar", name, &s, expected) < 0)
            failures++;
    }
    kui_app_destroy(a);
    gfx_surface_free(&s);
}

static void test_pictures(void)
{
    static struct calapp saved;          /* static: the struct is large */
    saved = app;
    memset(&app, 0, sizeof app);
    cal_store_init(&app.store, "/tmp/unused-pictures.events");
    if (cal_store_parse(&app.store, picture_events, sizeof picture_events - 1) != 0 ||
        app.store.count != 6) {
        printf("FAIL picture events don't parse\n");
        failures++;
        cal_store_free(&app.store);
        app = saved;
        return;
    }
    app.week_numbers = true;
    app.today = (struct cal_date){ 2026, 12, 9 };
    app.now_minute = 11 * 60 + 20;
    app.selected = app.today;
    app.scroll = 8 * HOUR_H;                    /* the grid from 08:00 */

    app.view = VIEW_MONTH;
    picture_probe = probe_dark;
    picture("month", GOLDEN_CALENDAR_MONTH);
    picture_probe = NULL;
    app.view = VIEW_WEEK;
    picture("week", GOLDEN_CALENDAR_WEEK);
    app.view = VIEW_DAY;
    app.selected = (struct cal_date){ 2026, 12, 10 };
    picture("day", GOLDEN_CALENDAR_DAY);
    app.view = VIEW_MONTH;
    app.selected = app.today;
    editor_open_event(&app.store.events[0]);
    picture("editor", GOLDEN_CALENDAR_EDITOR);
    app.editor.open = false;

    /* K481: light, 150%, and a week from Sunday with American dates. */
    struct kui_choices light = *kui_get_choices(NULL);
    light.dark = false;
    shown_choices = &light;
    picture("month-light", GOLDEN_CALENDAR_MONTH_LIGHT);
    struct kui_choices big = *kui_get_choices(NULL);
    big.scale = 150;
    shown_choices = &big;
    app.view = VIEW_WEEK;
    picture("week-150", GOLDEN_CALENDAR_WEEK_150);
    struct kui_choices us = *kui_get_choices(NULL);
    us.week_start = 7;
    us.date_format = KUI_DATE_MDY;
    shown_choices = &us;
    app.view = VIEW_MONTH;
    picture("month-sunday", GOLDEN_CALENDAR_MONTH_SUNDAY);
    struct kui_choices text = *kui_get_choices(NULL);
    text.text_size = 150;
    shown_choices = &text;
    picture("month-text-150", GOLDEN_CALENDAR_MONTH_TEXT_150);
    struct kui_choices contrast = *kui_get_choices(NULL);
    contrast.high_contrast = true;
    shown_choices = &contrast;
    picture_probe = probe_contrast;
    picture("month-contrast", GOLDEN_CALENDAR_MONTH_CONTRAST);
    picture_probe = NULL;
    shown_choices = NULL;
    checks++;
    if (chip_seen_dark != 0 || chip_seen_contrast != 1) {
        printf("FAIL high contrast chips: the all-day chip's ground is %s in the dark theme and "
               "%s in high contrast (K582: the window's in high contrast only)\n",
               chip_seen_dark == 1 ? "the window's" : chip_seen_dark == 0 ? "its colour" : "not found",
               chip_seen_contrast == 1 ? "the window's" : chip_seen_contrast == 0 ? "its colour"
                                                                                   : "not found");
        failures++;
    }
    cal_store_free(&app.store);
    app = saved;
}

/* ------------------------------------------------------------ the window -- */

/* The window as calendar runs it, without a screen (kui_app_*): the tool
 * bar's buttons, tabs and search box, the keys, the commands, the editor
 * saving to a real file, and the body's own pointer - clicks, a
 * double-click, the wheel and a drag that moves an event. Each step is
 * painted, as the body's targets are those last drawn. */
static struct gfx_surface win;

static void win_step(kui_app *a)
{
    struct kui_event none = { .size = sizeof none };
    kui_app_event(a, &none);            /* the messages, to update */
    kui_app_frame(a, 940, 640);
    kui_paint(kui_app_ui(a), &win, true);
}

static void win_key(kui_app *a, uint32_t key, uint32_t mods)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = key,
                           .modifiers = mods };
    kui_app_event(a, &e);
    win_step(a);
}

static void win_type(kui_app *a, const char *text)
{
    for (; *text != '\0'; text++) {
        struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = text, .text_len = 1 };
        kui_app_event(a, &e);
        win_step(a);
    }
}

static uint64_t win_time = 1000;

static void win_pointer(kui_app *a, uint32_t kind, int32_t x, int32_t y, int32_t delta)
{
    win_time += kind == KUI_EV_POINTER_DOWN ? 100 : 10;
    struct kui_event e = { .size = sizeof e, .kind = kind, .x = x, .y = y, .button = 1,
                           .delta = delta, .time_ms = win_time };
    kui_app_event(a, &e);
    win_step(a);
}

static void win_click(kui_app *a, int32_t x, int32_t y)
{
    win_pointer(a, KUI_EV_POINTER_MOVE, x, y, 0);
    win_pointer(a, KUI_EV_POINTER_DOWN, x, y, 0);
    win_pointer(a, KUI_EV_POINTER_UP, x, y, 0);
}

static kui_id toolbar_id(const char *key, int n)
{
    static const char *const path[] = { "calendar", "toolbar", "controls" };
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    for (size_t i = 0; i < sizeof path / sizeof path[0]; i++)
        id = kui_child_id(id, kui_key(path[i]));
    return kui_child_id(id, n < 0 ? kui_key(key) : kui_key_n(key, (uint64_t)n));
}

static int press_toolbar(kui_app *a, const char *key, int n)
{
    int r = kui_act(kui_app_ui(a), toolbar_id(key, n), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    win_step(a);
    return r;
}

/* The window point of a minute in a day column of the time grid. */
static bool grid_point(int column, int minute, int32_t *x, int32_t *y)
{
    struct grid g;
    grid_layout(&g);
    *x = -1;
    for (int32_t px = g.x; px < g.x + g.w; px++)
        if (grid_column_at(&g, px) == column) {
            *x = px + 6;
            break;
        }
    for (int32_t py = g.top; py < g.bottom; py++)
        if (grid_minute_at(&g, py) >= minute) {
            *y = py + 2;
            return *x >= 0;
        }
    return false;
}

static void test_window(void)
{
    static struct calapp saved;
    saved = app;
    memset(&app, 0, sizeof app);
    remove_files();
    cal_store_init(&app.store, PATH);
    CHECK_EQ(cal_store_load(&app.store), 0);
    app.week_numbers = true;
    app.today = (struct cal_date){ 2026, 12, 9 };
    app.now_minute = 11 * 60 + 20;
    app.selected = app.today;
    app.view = VIEW_MONTH;
    app.scroll = 8 * HOUR_H;
    app.editor.focus_to = -1;

    struct kui_app_def def = { .size = sizeof def, .state = &app, .view = calendar_view,
                               .update = calendar_update, .setup = picture_setup,
                               .keys_msg = MSG_KEYS, .close_msg = MSG_CLOSE };
    kui_app *a = NULL;
    CHECK(gfx_surface_alloc(&win, 940, 640) == 0);
    CHECK_EQ(kui_app_create(&def, &a), 0);
    if (a == NULL || win.pixels == NULL) {
        cal_store_free(&app.store);
        app = saved;
        return;
    }
    win_step(a);

    /* the tool bar: the arrows, Today, the tabs */
    CHECK_EQ(press_toolbar(a, "next", -1), 0);
    CHECK(app.selected.year == 2027 && app.selected.month == 1);
    CHECK_EQ(press_toolbar(a, "prev", -1), 0);
    CHECK_EQ(press_toolbar(a, "prev", -1), 0);
    CHECK(app.selected.month == 11);
    CHECK_EQ(press_toolbar(a, "today", -1), 0);
    CHECK(cal_same(app.selected, app.today));
    CHECK_EQ(press_toolbar(a, "view", VIEW_WEEK), 0);
    CHECK_EQ(app.view, VIEW_WEEK);

    /* keys no control used: d, the arrows, Page Down, Home, m */
    win_type(a, "d");
    CHECK_EQ(app.view, VIEW_DAY);
    win_key(a, KUI_KEY_RIGHT, 0);
    CHECK_EQ(app.selected.day, 10);
    win_key(a, KUI_KEY_PAGE_DOWN, 0);
    CHECK_EQ(app.selected.day, 11);
    win_key(a, KUI_KEY_HOME, 0);
    CHECK(cal_same(app.selected, app.today));
    win_type(a, "m");
    CHECK_EQ(app.view, VIEW_MONTH);

    /* Ctrl+N: a new event today at the next hour; typed, Enter saves it
     * to the file */
    win_key(a, 'n', KUI_MOD_CTRL);
    CHECK(app.editor.open && !app.editor.existing);
    win_type(a, "Lunch");
    CHECK_STR(app.editor.fields[ED_TITLE], "Lunch");
    win_key(a, KUI_KEY_ENTER, 0);
    CHECK(!app.editor.open);
    CHECK_EQ(app.store.count, 1);
    struct cal_store disk;
    cal_store_init(&disk, PATH);
    CHECK_EQ(cal_store_load(&disk), 0);
    CHECK_EQ(disk.count, 1);
    if (disk.count == 1) {
        CHECK_STR(disk.events[0].title, "Lunch");
        CHECK_EQ(disk.events[0].start, 12 * 60);
    }
    cal_store_free(&disk);

    /* a problem keeps the editor open and puts the keys in its box */
    win_key(a, 'n', KUI_MOD_CTRL);
    win_key(a, KUI_KEY_ENTER, 0);
    CHECK(app.editor.open && app.editor.problem != NULL);
    CHECK_EQ(app.store.count, 1);
    CHECK_EQ(kui_focused(kui_app_ui(a)), editor_field_id(ED_TITLE));
    /* an end before the start: the keys go to the end's box */
    win_type(a, "Tea");
    struct gfx_rect end_box;
    CHECK(kui_rect_of(kui_app_ui(a), editor_field_id(ED_END), &end_box));
    CHECK_EQ(kui_act(kui_app_ui(a), editor_field_id(ED_END), KUI_ACT_FOCUS,
                     KUI_SOURCE_PERSON, 0), 0);
    win_step(a);
    win_key(a, 'a', KUI_MOD_CTRL);
    win_type(a, "08:00");
    CHECK_STR(app.editor.fields[ED_END], "08:00");
    CHECK_EQ(kui_act(kui_app_ui(a), editor_field_id(ED_TITLE), KUI_ACT_FOCUS,
                     KUI_SOURCE_PERSON, 0), 0);
    win_step(a);
    win_key(a, KUI_KEY_ENTER, 0);
    CHECK(app.editor.open && app.editor.problem != NULL);
    CHECK_EQ(kui_focused(kui_app_ui(a)), editor_field_id(ED_END));
    CHECK_EQ(app.store.count, 1);
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK(!app.editor.open);

    /* Ctrl+F: the search box takes the keys; typing searches; Esc
     * clears it */
    win_key(a, 'f', KUI_MOD_CTRL);
    CHECK_EQ(kui_focused(kui_app_ui(a)), calendar_search_id());
    win_type(a, "lun");
    CHECK_STR(app.search, "lun");
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK_STR(app.search, "");

    /* the body: the wheel turns the month; a double-click on a day opens
     * a new all-day event there */
    struct gfx_rect body;
    kui_id body_id = kui_child_id(kui_child_id(kui_child_id(0, kui_key("kui-root")),
                                               kui_key("calendar")), kui_key("body"));
    CHECK(kui_rect_of(kui_app_ui(a), body_id, &body) && body.y == TOOLBAR_H);
    int32_t cx = body.x + body.w / 2, cy = body.y + body.h / 2;
    win_pointer(a, KUI_EV_WHEEL, cx, cy, 1);
    CHECK_EQ(app.selected.month, 1);
    win_pointer(a, KUI_EV_WHEEL, cx, cy, -1);
    CHECK_EQ(app.selected.month, 12);
    win_click(a, cx, cy);
    struct cal_date clicked = app.selected;
    CHECK(!app.editor.open);
    win_pointer(a, KUI_EV_POINTER_DOWN, cx, cy, 0);
    win_pointer(a, KUI_EV_POINTER_UP, cx, cy, 0);
    CHECK(app.editor.open && cal_same(app.selected, clicked));
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK(!app.editor.open);

    /* the week: Lunch (today, 12:00) dragged to the next day at 14:00 */
    CHECK_EQ(press_toolbar(a, "today", -1), 0);
    CHECK_EQ(press_toolbar(a, "view", VIEW_WEEK), 0);
    struct grid g;
    grid_layout(&g);
    int col = (int)(cal_day_number(app.today) - g.first);
    int32_t x0, y0, x1, y1;
    CHECK(grid_point(col, 12 * 60 + 10, &x0, &y0));
    CHECK(grid_point(col + 1, 14 * 60 + 10, &x1, &y1));
    win_pointer(a, KUI_EV_POINTER_MOVE, x0, y0, 0);
    win_pointer(a, KUI_EV_POINTER_DOWN, x0, y0, 0);
    CHECK(app.dragging);
    win_pointer(a, KUI_EV_POINTER_MOVE, (x0 + x1) / 2, (y0 + y1) / 2, 0);
    win_pointer(a, KUI_EV_POINTER_MOVE, x1, y1, 0);
    win_pointer(a, KUI_EV_POINTER_UP, x1, y1, 0);
    CHECK(!app.dragging);
    CHECK_EQ(app.store.count, 1);
    if (app.store.count == 1) {
        CHECK(cal_same(app.store.events[0].date, cal_add_days(app.today, 1)));
        CHECK_EQ(app.store.events[0].start, 14 * 60);
        CHECK_EQ(app.store.events[0].end, 15 * 60);
    }
    /* a click on it opens it */
    CHECK(grid_point(col + 1, 14 * 60 + 10, &x1, &y1));
    win_click(a, x1, y1);
    CHECK(app.editor.open && app.editor.existing);
    win_key(a, KUI_KEY_ESCAPE, 0);

    /* the window's close button: the app quits */
    kui_app_close(a);
    int code = -1;
    CHECK(kui_app_done(a, &code) && code == 0);

    kui_app_destroy(a);
    gfx_surface_free(&win);
    cal_store_free(&app.store);
    remove_files();
    app = saved;
}

int calendar_selftest(void)
{
    test_leap_years();
    test_day_numbers();
    test_weekdays();
    test_iso_weeks();
    test_adding();
    test_text();
    test_event_lines();
    test_parse_files();
    test_store_files();
    test_repeats();
    test_reminders();
    test_quick();
    test_app_model();
    test_pictures();
    test_window();
    printf("calendar selftest: %d checks, %d failed\n", checks, failures);
    return failures > 100 ? 100 : failures;
}

/* `calendar --selftest save PATH N`: one event made from N (the same N,
 * the same bytes: a fixed id seed) added to the events file PATH with
 * cal_store_add - one real save, under the lock, re-reading the file
 * first. The kernel's power-cut test (src/proc/safe_save_test.c) runs it
 * with the disk's writes cut at many places. */
int calendar_save_only(const char *path, const char *number)
{
    uint32_t n = 0;
    for (const char *c = number; *c >= '0' && *c <= '9'; c++)
        n = n * 10 + (uint32_t)(*c - '0');
    struct cal_store store;
    cal_store_init(&store, path);
    store.seed = 0x5AFE0000u + n;
    int err = cal_store_load(&store);
    struct cal_event e;
    cal_event_init(&e, (struct cal_date){ 2026, 12, (uint8_t)(1 + n % 28) });
    snprintf(e.title, sizeof e.title, "Saved event %u", n);
    snprintf(e.place, sizeof e.place, "Room %u", n);
    size_t used = 0;
    while (used + 40 < sizeof e.notes)
        used += (size_t)snprintf(e.notes + used, sizeof e.notes - used, "notes of save %u. ", n);
    if (err == 0)
        err = cal_store_add(&store, &e);
    if (err < 0)
        printf("calendar: saving %s: %s\n", path, error_name(err));
    cal_store_free(&store);
    return err < 0 ? 1 : 0;
}
