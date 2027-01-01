/*
 * uptime - how long since the computer started (G8d: the kernel shell's
 * `uptime`, as a program): "Up for 2h 05m 31s".
 */
#include "command.h"

static struct command c = {
    .name = "uptime",
    .group = HELP_GROUP_SYSTEM,
    .usage = "uptime",
    .about = "Prints how long the computer has been running.",
    .options = COMMAND_JSON,
};

static int selftest(void)
{
    int failures = 0;
    char out[128];
    const char *plain[] = { "uptime" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            strncmp(out, "Up for ", 7) == 0, "Up for ...");
    const char *json[] = { "uptime", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"milliseconds\":"), "--json");
    printf("uptime selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc > 1)
        return command_usage(&c, "uptime takes no arguments");
    uint64_t ms = uptime_ms();
    if (c.json) {
        json_uint(&c, "milliseconds", ms);
    } else {
        char span[48];
        command_duration_text(ms, span, sizeof span);      /* shared with status */
        command_print(&c, "Up for %s\n", span);
    }
    return command_end(&c);
}
