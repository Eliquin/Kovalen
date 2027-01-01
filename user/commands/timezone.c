/*
 * timezone - the time zone the clock is in, and (root) choosing one
 * (G8d: the kernel shell's `timezone`, as a program; CLOCK_OP_ZONE and
 * CLOCK_OP_SET_ZONE, abi/clock.h).
 *
 *   timezone
 *   timezone set OFFSET [NAME]    "+01:00 Berlin", "UTC-5", "UTC"; whole
 *                                 quarter hours, -12:00 to +14:00
 *
 * The clock keeps local time, so choosing a zone moves it by the
 * difference: the same moment shows the new zone's time.
 */
#include "command.h"
#include "lib/errno.h"
#include "abi/clock.h"

static struct command c = {
    .name = "timezone",
    .group = HELP_GROUP_SYSTEM,
    .usage = "timezone\n       timezone set OFFSET [NAME]",
    .about = "Shows the time zone. 'timezone set' chooses one (root only): an offset from\n"
             "UTC in whole quarter hours and a name, e.g. 'timezone set +01:00 Berlin'.\n"
             "Summer time is not followed by itself: choose the zone again when it\n"
             "starts or ends.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

/* "+01:00", "-05:30", "UTC+2", "UTC" -> minutes east of UTC. */
static bool parse_zone(const char *p, int32_t *minutes)
{
    bool utc = (p[0] == 'U' || p[0] == 'u') && (p[1] == 'T' || p[1] == 't') &&
               (p[2] == 'C' || p[2] == 'c');
    if (utc)
        p += 3;
    int sign = *p == '+' ? 1 : *p == '-' ? -1 : 0;
    if (sign == 0) {
        if (!utc || *p != '\0')
            return false;
        *minutes = 0;
        return true;
    }
    p++;
    int hours = 0, mins = 0, n = 0;
    for (; n < 2 && *p >= '0' && *p <= '9'; n++)
        hours = hours * 10 + (*p++ - '0');
    if (n == 0)
        return false;
    if (*p == ':') {
        p++;
        if (!(p[0] >= '0' && p[0] <= '9' && p[1] >= '0' && p[1] <= '9'))
            return false;
        mins = (p[0] - '0') * 10 + (p[1] - '0');
        p += 2;
    }
    int32_t total = sign * (hours * 60 + mins);
    if (*p != '\0' || mins > 59 || mins % 15 != 0 || total < CLOCK_ZONE_MIN_MINUTES ||
        total > CLOCK_ZONE_MAX_MINUTES)
        return false;
    *minutes = total;
    return true;
}

static void offset_text(int32_t minutes, char *out, size_t size)
{
    int32_t a = minutes < 0 ? -minutes : minutes;
    snprintf(out, size, "UTC%c%02d:%02d", minutes < 0 ? '-' : '+', (int)(a / 60),
             (int)(a % 60));
}

static void show(void)
{
    struct clock_zone z;
    int err = clock_zone(&z);
    if (err < 0) {
        command_error(&c, err, "can't read the time zone: %s", error_name(err));
        return;
    }
    char offset[16];
    offset_text(z.offset_minutes, offset, sizeof offset);
    bool chosen = z.flags & CLOCK_ZONE_CHOSEN;
    if (c.json) {
        json_bool(&c, "chosen", chosen);
        json_int(&c, "minutes", z.offset_minutes);
        json_string(&c, "name", chosen ? z.name : "");
    } else if (chosen) {
        command_print(&c, "Time zone: %s (%s)\n", offset, z.name);
    } else {
        command_print(&c, "Time zone: not chosen - the clock shows what the clock chip says "
                      "('timezone set' chooses one)\n");
    }
}

static int selftest(void)
{
    int failures = 0;
    int32_t m;
    COMMAND_CHECK(failures, parse_zone("+01:00", &m) && m == 60, "+01:00");
    COMMAND_CHECK(failures, parse_zone("-05:30", &m) && m == -330, "-05:30");
    COMMAND_CHECK(failures, parse_zone("UTC+2", &m) && m == 120, "UTC+2");
    COMMAND_CHECK(failures, parse_zone("utc", &m) && m == 0, "UTC");
    COMMAND_CHECK(failures, parse_zone("+14:00", &m) && m == 840, "+14:00");
    COMMAND_CHECK(failures, !parse_zone("+14:15", &m), "past +14:00");
    COMMAND_CHECK(failures, !parse_zone("+01:10", &m), "quarter hours only");
    COMMAND_CHECK(failures, !parse_zone("Berlin", &m) && !parse_zone("+", &m) &&
                            !parse_zone("+1:5", &m), "not offsets");
    char out[256];
    const char *plain[] = { "timezone" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "Time zone: "), "shows it");
    const char *preview[] = { "timezone", "--preview", "set", "+01:00", "Berlin" };
    COMMAND_CHECK(failures, command_run_capture(preview, 5, out, sizeof out) == 0 &&
                            command_contains(out, "Would choose UTC+01:00 (Berlin)"),
                  "--preview");
    /* --preview --json is JSON, the preview inside it (audit 16, M4). */
    const char *pj[] = { "timezone", "--preview", "--json", "set", "+01:00", "Berlin" };
    COMMAND_CHECK(failures, command_run_capture(pj, 6, out, sizeof out) == 0 &&
                            command_json_whole(out) && command_contains(out, "\"would\":"),
                  "--preview --json");
    printf("timezone selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc == 1) {
        show();
        return command_end(&c);
    }
    if (strcmp(argv[1], "set") != 0 || argc < 3)
        return command_usage(&c, "'timezone' shows it; 'timezone set OFFSET [NAME]' "
                             "chooses one");
    struct clock_zone z;
    memset(&z, 0, sizeof z);
    if (!parse_zone(argv[2], &z.offset_minutes))
        return command_usage(&c, "give an offset from UTC in whole quarter hours, -12:00 "
                             "to +14:00: '+01:00', '-05:30', 'UTC+2', 'UTC'");
    /* The name: the rest of the words. */
    size_t used = 0;
    for (int i = 3; i < argc; i++) {
        size_t n = strlen(argv[i]);
        if (used + n + (used ? 1 : 0) >= sizeof z.name)
            return command_usage(&c, "the name is too long (at most %d characters)",
                                 CLOCK_ZONE_NAME_MAX - 1);
        if (used)
            z.name[used++] = ' ';
        memcpy(z.name + used, argv[i], n);
        used += n;
    }
    char offset[16];
    offset_text(z.offset_minutes, offset, sizeof offset);
    if (used == 0)
        strlcpy(z.name, offset, sizeof z.name);
    if (c.preview) {
        command_would(&c, "Would choose %s (%s)", offset, z.name);
        return command_end(&c);
    }
    int err = clock_set_zone(&z);
    if (err == -EPERM)
        command_error(&c, err, "only root may choose the time zone (try 'sudo timezone "
                      "set ...')");
    else if (err == -EINVAL)
        command_error(&c, err, "the name must be plain text (at most %d characters)",
                      CLOCK_ZONE_NAME_MAX - 1);
    else if (err == -ENOENT || err == -EIO || err == -EROFS || err == -ENOSPC)
        command_error(&c, err, "the time zone could not be saved (%s); nothing changed",
                      error_name(err));
    else if (err < 0)
        command_error(&c, err, "%s", error_name(err));
    else {
        show();
        if (!c.json)
            command_print(&c, "Summer time is not followed by itself: choose the zone again "
                          "when it starts or ends.\n");
    }
    return command_end(&c);
}
