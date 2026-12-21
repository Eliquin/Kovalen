/*
 * uptime - how long since the computer started (G8d: the kernel shell's
 * `uptime`, as a program): "Up for 2h 05m 31s".
 */
#include "command.h"

static struct command c = {
    .name = "uptime",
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
    uint64_t ms = uptime_ms(), s = ms / 1000;
    if (c.json)
        json_uint(&c, "milliseconds", ms);
    else if (s >= 86400)
        command_print(&c, "Up for %lud %luh %02lum %02lus\n", (unsigned long)(s / 86400),
                      (unsigned long)(s / 3600 % 24), (unsigned long)(s / 60 % 60),
                      (unsigned long)(s % 60));
    else
        command_print(&c, "Up for %luh %02lum %02lus\n", (unsigned long)(s / 3600),
                      (unsigned long)(s / 60 % 60), (unsigned long)(s % 60));
    return command_end(&c);
}
