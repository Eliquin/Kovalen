/*
 * clear - clear the screen (G8d: the kernel shell's `clear`, as a
 * program). A form feed: the console and the Terminal's text grid both
 * clear on it (user/programs/terminal/grid.c).
 */
#include "command.h"

static struct command c = {
    .name = "clear",
    .group = HELP_GROUP_OTHER,
    .usage = "clear",
    .about = "Clears the screen (or the terminal window).",
};

static int selftest(void)
{
    int failures = 0;
    char out[64];
    const char *plain[] = { "clear" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            strcmp(out, "\f") == 0, "a form feed");
    const char *extra[] = { "clear", "x" };
    COMMAND_CHECK(failures, command_run_capture(extra, 2, out, sizeof out) == 2,
                  "takes no arguments");
    printf("clear selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
        return command_usage(&c, "clear takes no arguments");
    command_write(&c, "\f", 1);
    return command_end(&c);
}
