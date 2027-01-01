/*
 * sleep - wait some time, quietly (G8d). For scripts and lines such as
 * "sleep 5 && notify done"; Ctrl+C ends it.
 *
 *   sleep SECONDS        a whole number or a decimal ("0.5"), at most a day
 */
#include "command.h"

#define MAX_MS (86400ull * 1000)

static struct command c = {
    .name = "sleep",
    .group = HELP_GROUP_OTHER,
    .usage = "sleep SECONDS",
    .about = "Waits SECONDS (a whole number or a decimal such as 0.5; at most 86400).",
};

/* "5", "0.25", "1.5" -> milliseconds. False for anything else. */
static bool parse_seconds(const char *text, uint64_t *ms)
{
    uint64_t whole = 0, fraction = 0, scale = 1000;
    const char *p = text;
    if (*p == '\0')
        return false;
    for (; *p >= '0' && *p <= '9'; p++) {
        whole = whole * 10 + (uint64_t)(*p - '0');
        if (whole > MAX_MS / 1000)
            return false;
    }
    if (*p == '.') {
        p++;
        if (*p == '\0' && p - 1 == text)
            return false;                       /* "." alone */
        for (; *p >= '0' && *p <= '9'; p++)
            if (scale > 1) {
                scale /= 10;
                fraction += (uint64_t)(*p - '0') * scale;
            }
    }
    if (*p != '\0' || (p == text))
        return false;
    *ms = whole * 1000 + fraction;
    return *ms <= MAX_MS;
}

static int selftest(void)
{
    int failures = 0;
    uint64_t ms;
    COMMAND_CHECK(failures, parse_seconds("5", &ms) && ms == 5000, "5");
    COMMAND_CHECK(failures, parse_seconds("0.25", &ms) && ms == 250, "0.25");
    COMMAND_CHECK(failures, parse_seconds("1.0005", &ms) && ms == 1000, "beyond ms is cut");
    COMMAND_CHECK(failures, parse_seconds("86400", &ms) && ms == MAX_MS, "a day");
    COMMAND_CHECK(failures, !parse_seconds("86401", &ms), "more than a day");
    COMMAND_CHECK(failures, !parse_seconds("", &ms) && !parse_seconds(".", &ms) &&
                            !parse_seconds("5s", &ms) && !parse_seconds("-1", &ms),
                  "not numbers");
    char out[256];
    const char *quick[] = { "sleep", "0.05" };
    uint64_t before = uptime_ms();
    COMMAND_CHECK(failures, command_run_capture(quick, 2, out, sizeof out) == 0 &&
                            out[0] == '\0' && uptime_ms() - before >= 50, "sleeps, quietly");
    const char *bad[] = { "sleep", "soon" };
    COMMAND_CHECK(failures, command_run_capture(bad, 2, out, sizeof out) == 2, "a bad time");
    printf("sleep selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    uint64_t ms;
    if (argc != 2 || !parse_seconds(argv[1], &ms))
        return command_usage(&c, "how many seconds? (a number up to 86400)");
    sleep_ms(ms);
    return command_end(&c);
}
