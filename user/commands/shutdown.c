/*
 * shutdown - stop every service and program, save all data and switch off the
 * computer (G8d: the kernel shell's `shutdown`, as a program).
 *
 * The request goes to initk (power(), user/lib/init_client.c), which
 * decides and stops the services in order (docs/SERVICES.md section 2,
 * rule 5): root, or the program in the foreground - the person at the
 * machine, which a command typed at kosh in the window they look at is.
 * A program in a background window is refused, as the kernel shell's
 * `shutdown` was. An agent never may (docs/AGENTS.md: the machine's power).
 * Only when initk is not running at all (a rescue boot) is the kernel
 * asked directly.
 */
#include "command.h"

static struct command c = {
    .name = "shutdown",
    .group = HELP_GROUP_POWER,
    .usage = "shutdown",
    .about = "Saves everything and switches off the computer (root, or the person at it).",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

/* Only what can be checked without doing it: the usage, and --preview. */
static int selftest(void)
{
    int failures = 0;
    char out[1024];
    const char *preview[] = { "shutdown", "--preview" };
    COMMAND_CHECK(failures, command_run_capture(preview, 2, out, sizeof out) == 0 &&
                            command_contains(out, "Would switch off the computer"),
                  "--preview");
    const char *json[] = { "shutdown", "--preview", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 3, out, sizeof out) == 0 &&
                            command_contains(out, "\"would\":\"shutdown\""),
                  "--preview --json");
    const char *extra[] = { "shutdown", "now" };
    COMMAND_CHECK(failures, command_run_capture(extra, 2, out, sizeof out) == 2, "usage");
    printf("shutdown selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
        return command_usage(&c, "shutdown takes no arguments");
    if (c.preview) {
        if (c.json)
            json_string(&c, "would", "shutdown");
        else
            command_print(&c, "Would switch off the computer, after every service and program "
                              "has stopped and saved.\n");
        return command_end(&c);
    }
    command_flush(&c);
    int err = power(POWER_OFF);
    if (err == -EPERM)
        command_error(&c, err, "only root or the program in the foreground may; this one "
                               "is in a window in the background");
    else if (err == -EBUSY)
        command_error(&c, err, "the computer is already shutting down");
    else if (err < 0)
        command_error(&c, err, "initk did not take the request: %s", error_name(err));
    else if (c.json)
        json_bool(&c, "started", true);
    else
        command_print(&c, "Shutting down...\n");
    return command_end(&c);
}
