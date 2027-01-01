/*
 * su - a shell as another account: kosh, started as NAME (root when no
 * name is given) after NAME's password; 'exit' comes back (G8d stage 4:
 * the kernel shell's `su`, as a program; abi/process.h's
 * PROCESS_SPAWN_AS).
 *
 * The kernel decides, as for sudo: the password as at the login screen,
 * never the built-in one, never for an agent, no service accounts, only
 * from the window in front (or the console); every start and refusal in
 * the security log. The new shell gets NAME's own environment (its HOME,
 * USER), and starts in this folder when NAME may enter it, else in "/".
 */
#include "command.h"

static struct command c = {
    .name = "su",
    .group = HELP_GROUP_USERS,
    .usage = "su [NAME]",
    .about = "Starts a shell (kosh) as NAME - root when no name is given - after NAME's "
             "password. 'exit' ends it and comes back here.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static int selftest(void)
{
    int failures = 0;
    char out[1024];
    const char *preview[] = { "su", "--preview", "--json", "root" };
    COMMAND_CHECK(failures, command_run_capture(preview, 4, out, sizeof out) == 0 &&
                            command_contains(out, "\"would\":\"start a shell\"") &&
                            command_contains(out, "\"account\":\"root\""),
                  "--preview");
    const char *two[] = { "su", "root", "user" };
    COMMAND_CHECK(failures, command_run_capture(two, 3, out, sizeof out) == 2, "usage");
    /* Nothing that would ask for a password (a captured child still
     * reads the console): `su` is driven through a terminal by
     * src/session/run_as_test.c (termtest su). */
    printf("su selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc > 2)
        return command_usage(&c, "one account at most");
    const char *account = argc == 2 ? argv[1] : "root";
    if (c.preview) {
        if (c.json) {
            json_string(&c, "would", "start a shell");
            json_string(&c, "account", account);
        } else {
            command_print(&c, "Would ask for %s's password and start a shell as %s.\n",
                          account, account);
        }
        return command_end(&c);
    }
    if (c.json)
        return command_usage(&c, "--json is for --preview; the shell itself is not JSON");
    command_flush(&c);
    const char *shell[] = { "kosh", NULL };
    int code = command_run_as(&c, account, shell, 1);
    command_end(&c);
    return code;
}
