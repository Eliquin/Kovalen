/*
 * logout - end the session: every program of the person logged in stops,
 * the desktop goes and the login screen comes back (G8d: the kernel
 * shell's `logout`, as a program; SYS_LOGIN's LOGIN_LOGOUT).
 *
 * The kernel decides (G8d stage 4): root, or the person logged in from a
 * program in the foreground - a command in a window in the background
 * must not end everyone's work. An agent never may (docs/AGENTS.md).
 *
 * In kosh, `exit` ends the shell (a terminal window closes; at the
 * console, the console's login comes back); `logout` ends the session.
 */
#include "command.h"

static struct command c = {
    .name = "logout",
    .group = HELP_GROUP_USERS,
    .usage = "logout",
    .about = "Ends the session of the person logged in (every program of theirs stops).",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

/* Logging out is checked by the kernel test that runs `logout` in and out
 * of the foreground (src/session/lock_logout_test.c). */
static int selftest(void)
{
    int failures = 0;
    char out[1024];
    const char *preview[] = { "logout", "--preview" };
    COMMAND_CHECK(failures, command_run_capture(preview, 2, out, sizeof out) == 0 &&
                            command_contains(out, "Would end the session"),
                  "--preview");
    const char *extra[] = { "logout", "now" };
    COMMAND_CHECK(failures, command_run_capture(extra, 2, out, sizeof out) == 2, "usage");
    printf("logout selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
        return command_usage(&c, "logout takes no arguments");
    if (c.preview) {
        if (c.json)
            json_string(&c, "would", "logout");
        else
            command_print(&c, "Would end the session: every program of the person logged "
                              "in stops.\n");
        return command_end(&c);
    }
    command_flush(&c);
    int err = logout();
    if (err == 0 && c.json)
        json_bool(&c, "logging_out", true);
    else if (err == 0)
        command_print(&c, "Logging out...\n");
    else if (err == -ENOENT)
        command_error(&c, err, "nobody is logged in");
    else if (err == -EPERM)
        command_error(&c, err, "only root, or the person logged in from the window in the "
                               "foreground, may end the session");
    else if (err == -EACCES)
        command_error(&c, err, "refused: an agent may not end the session");
    else
        command_error(&c, err, "can't end the session");
    return command_end(&c);
}
