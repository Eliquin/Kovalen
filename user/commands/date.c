/*
 * date - the date and time, and (root) setting the clock (G8d: the
 * kernel shell's `date`, as a program).
 *
 *   date                                  "Monday 2026-12-21 14:03:12"
 *                                         and the time zone
 *   date set YYYY-MM-DD HH:MM[:SS]        set the clock and the clock
 *                                         chip (root; CLOCK_OP_SET)
 *
 * The clock keeps local time (abi/clock.h), as Windows does on the same
 * computer.
 */
#include "command.h"
#include "lib/errno.h"
#include "lib/time.h"
#include "abi/clock.h"

static struct command c = {
    .name = "date",
    .group = HELP_GROUP_SYSTEM,
    .usage = "date\n       date set YYYY-MM-DD HH:MM[:SS]",
    .about = "Prints the date, the time and the time zone.\n"
             "'date set' sets the clock (root only), e.g. 'date set 2026-12-08 14:30'.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

/* Exactly `digits` digits (1..digits with `loose`) into *out. */
static const char *number(const char *p, int digits, bool loose, int *out)
{
    int value = 0, n = 0;
    while (n < digits && *p >= '0' && *p <= '9') {
        value = value * 10 + (*p++ - '0');
        n++;
    }
    if (n == 0 || (!loose && n != digits))
        return NULL;
    *out = value;
    return p;
}

/* "YYYY-MM-DD HH:MM[:SS]" (or with 'T'), 2000-2099, a real date. */
static bool parse_date_time(const char *p, int64_t *out)
{
    int year, month, day, hour, minute, second = 0;
    while (*p == ' ')
        p++;
    if ((p = number(p, 4, false, &year)) == NULL || *p++ != '-' ||
        (p = number(p, 2, true, &month)) == NULL || *p++ != '-' ||
        (p = number(p, 2, true, &day)) == NULL)
        return false;
    if (*p != ' ' && *p != 'T')
        return false;
    while (*++p == ' ')
        ;
    if ((p = number(p, 2, true, &hour)) == NULL || *p++ != ':' ||
        (p = number(p, 2, false, &minute)) == NULL)
        return false;
    if (*p == ':' && (p = number(p + 1, 2, false, &second)) == NULL)
        return false;
    while (*p == ' ')
        p++;
    if (*p != '\0' || year < 2000 || year > 2099)
        return false;
    struct date_time dt = { year, (uint8_t)month, (uint8_t)day, (uint8_t)hour,
                            (uint8_t)minute, (uint8_t)second, 0 };
    if (month < 1 || month > 12 || hour > 23 || minute > 59 || second > 59 ||
        !time_is_valid(&dt))
        return false;
    *out = time_to_unix(&dt);
    return true;
}

static void zone_text(const struct clock_zone *z, char *out, size_t size)
{
    int32_t a = z->offset_minutes < 0 ? -z->offset_minutes : z->offset_minutes;
    snprintf(out, size, "UTC%c%02d:%02d", z->offset_minutes < 0 ? '-' : '+', (int)(a / 60),
             (int)(a % 60));
}

static int show(void)
{
    int64_t now;
    struct clock_zone z;
    if (unix_time(&now) < 0 || now <= 0) {
        command_error(&c, -EIO, "the date is unknown (the clock chip could not be read)");
        return command_end(&c);
    }
    bool zone_known = clock_zone(&z) == 0;
    struct date_time dt;
    char text[TIME_STRING_SIZE], offset[16] = "";
    time_from_unix(now, &dt);
    time_format(&dt, text);
    if (zone_known)
        zone_text(&z, offset, sizeof offset);
    if (c.json) {
        json_int(&c, "seconds", now);
        json_string(&c, "text", text);
        if (zone_known && (z.flags & CLOCK_ZONE_CHOSEN)) {
            json_int(&c, "zone_minutes", z.offset_minutes);
            json_string(&c, "zone", z.name);
        } else {
            json_null(&c, "zone");
        }
        return command_end(&c);
    }
    command_print(&c, "%s\n", text);
    if (zone_known && (z.flags & CLOCK_ZONE_CHOSEN))
        command_print(&c, "Time zone: %s (%s)\n", offset, z.name);
    else
        command_print(&c, "Time zone: not chosen - the clock shows what the clock chip says "
                      "('timezone set' chooses one)\n");
    return command_end(&c);
}

static int selftest(void)
{
    int failures = 0;
    int64_t t;
    COMMAND_CHECK(failures, parse_date_time("2026-12-08 14:30", &t), "a date and time");
    struct date_time dt;
    time_from_unix(t, &dt);
    COMMAND_CHECK(failures, dt.year == 2026 && dt.month == 12 && dt.day == 8 &&
                            dt.hour == 14 && dt.minute == 30 && dt.second == 0, "its parts");
    COMMAND_CHECK(failures, parse_date_time("2026-1-5T9:05:07", &t), "loose parts and T");
    COMMAND_CHECK(failures, !parse_date_time("2026-02-30 10:00", &t), "no 30 February");
    COMMAND_CHECK(failures, !parse_date_time("1999-01-01 10:00", &t), "2000-2099 only");
    COMMAND_CHECK(failures, !parse_date_time("2026-01-01 24:00", &t), "no hour 24");
    COMMAND_CHECK(failures, !parse_date_time("2026-01-01", &t), "the time is needed");
    COMMAND_CHECK(failures, !parse_date_time("2026-01-01 10:00 x", &t), "nothing after");
    char out[256];
    const char *plain[] = { "date" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "Time zone: "), "shows it");
    const char *preview[] = { "date", "--preview", "set", "2030-01-01", "10:00" };
    COMMAND_CHECK(failures, command_run_capture(preview, 5, out, sizeof out) == 0 &&
                            command_contains(out, "Would set the clock"), "--preview");
    /* --preview --json is JSON, the preview inside it (audit 16, M4). */
    const char *pj[] = { "date", "--preview", "--json", "set", "2030-01-01", "10:00" };
    COMMAND_CHECK(failures, command_run_capture(pj, 6, out, sizeof out) == 0 &&
                            command_json_whole(out) && command_contains(out, "\"would\":"),
                  "--preview --json");
    const char *bad[] = { "date", "set", "soon" };
    COMMAND_CHECK(failures, command_run_capture(bad, 3, out, sizeof out) == 2,
                  "a bad date is refused");
    printf("date selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc == 1)
        return show();
    if (strcmp(argv[1], "set") != 0)
        return command_usage(&c, "no option %s", argv[1]);
    /* "date set 2026-12-08 14:30" arrives as two words, or one quoted. */
    char text[64];
    if (argc == 3)
        snprintf(text, sizeof text, "%s", argv[2]);
    else if (argc == 4)
        snprintf(text, sizeof text, "%s %s", argv[2], argv[3]);
    else
        text[0] = '\0';
    int64_t when;
    if (!parse_date_time(text, &when))
        return command_usage(&c, "give the date and time as YYYY-MM-DD HH:MM[:SS] "
                             "(2000-2099), e.g. 'date set 2026-12-08 14:30'");
    struct date_time dt;
    char shown[TIME_STRING_SIZE];
    time_from_unix(when, &dt);
    time_format(&dt, shown);
    if (c.preview) {
        command_would(&c, "Would set the clock to %s", shown);
        return command_end(&c);
    }
    int err = clock_set_seconds(when);
    if (err == -EPERM)
        command_error(&c, err, "only root may set the clock (try 'sudo date set ...')");
    else if (err < 0)
        command_error(&c, err, "the clock chip refused: %s", error_name(err));
    else if (c.json)
        json_int(&c, "seconds", when);
    else
        command_print(&c, "The clock is set: %s\n", shown);
    return command_end(&c);
}
