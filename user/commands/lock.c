/*
 * lock - lock the screen: the kernel's secure screen covers everything
 * and asks for the password of the person logged in (G8d: the kernel
 * shell's `lock`, as a program; SYS_LOGIN's LOGIN_LOCK).
 *
 * The kernel decides (G8d stage 4): root, or the person logged in from a
 * program in the foreground - a command typed in the window they look
 * at, not one running in a window in the background. An agent never may
 * (docs/AGENTS.md: the session).
 */
#include "command.h"

static struct command c = {
    .name = "lock",
    .group = HELP_GROUP_SECURITY,
    .usage = "lock",
    .about = "Locks the screen; the password of the person logged in unlocks it.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

/* Locking is checked by the kernel test that runs `lock` in and out of
 * the foreground (src/session/lock_logout_test.c); here only what can be
 * checked without locking the screen of the machine it runs on. */
static int selftest(void)
{
    int failures = 0;
    char out[1024];
    const char *preview[] = { "lock", "--preview", "--json" };
    COMMAND_CHECK(failures, command_run_capture(preview, 3, out, sizeof out) == 0 &&
                            command_contains(out, "\"would\":\"lock\""),
                  "--preview");
    const char *extra[] = { "lock", "now" };
    COMMAND_CHECK(failures, command_run_capture(extra, 2, out, sizeof out) == 2, "usage");
    printf("lock selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
        return command_usage(&c, "lock takes no arguments");
    if (c.preview) {
        if (c.json)
            json_string(&c, "would", "lock");
        else
            command_print(&c, "Would lock the screen.\n");
        return command_end(&c);
    }
    int err = login_lock();
    if (err == 0 && c.json)
        json_bool(&c, "locked", true);
    else if (err == 0)
        command_print(&c, "The screen is locked; your password unlocks it.\n");
    else if (err == -ENOENT)
        command_error(&c, err, "nobody is logged in");
    else if (err == -EPERM)
        command_error(&c, err, "only root, or the person logged in from the window in the "
                               "foreground, may lock the session");
    else if (err == -ENODEV)
        command_error(&c, err, "there is no secure screen here (no graphical screen); "
                               "'logout' leaves the console safely");
    else if (err == -EBUSY)
        command_error(&c, err, "the rescue console has the screen");
    else if (err == -EACCES)
        command_error(&c, err, "refused: an agent may not lock the session");
    else
        command_error(&c, err, "can't lock the session");
    return command_end(&c);
}
