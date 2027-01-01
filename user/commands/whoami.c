/*
 * whoami - the account this program (and so the shell) acts as (G8d:
 * the kernel shell's `whoami`, as a program).
 */
#include "command.h"

static struct command c = {
    .name = "whoami",
    .group = HELP_GROUP_USERS,
    .usage = "whoami",
    .about = "Prints the name of the account you act as.",
    .options = COMMAND_JSON,
};

static int selftest(void)
{
    int failures = 0;
    char out[128], line[ACCOUNT_NAME_MAX + 2];
    struct account_entry me;
    COMMAND_CHECK(failures, identity(&me) == 0, "who am I");
    snprintf(line, sizeof line, "%s\n", me.name);
    const char *plain[] = { "whoami" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            strcmp(out, line) == 0, "the account's name");
    printf("whoami selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
        return command_usage(&c, "whoami takes no arguments");
    struct account_entry me;
    int err = identity(&me);
    if (err < 0)
        command_error(&c, err, "can't tell: %s", "the kernel did not say");
    else if (c.json) {
        json_string(&c, "user", me.name);
        json_uint(&c, "uid", me.uid);
    } else
        command_print(&c, "%s\n", me.name);
    return command_end(&c);
}
