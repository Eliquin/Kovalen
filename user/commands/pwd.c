/*
 * pwd - print the working folder (G8d: the kernel shell's `pwd`, as a
 * program). --json: {"command":"pwd","version":1,"path":"/home/ana",...}
 */
#include "command.h"

static struct command c = {
    .name = "pwd",
    .group = HELP_GROUP_FILES,
    .usage = "pwd",
    .about = "Prints the working folder.",
    .options = COMMAND_JSON,
};

static int selftest(void)
{
    int failures = 0;
    char out[512];
    const char *plain[] = { "pwd" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0, "pwd runs");
    char cwd[FILE_PATH_MAX], line[FILE_PATH_MAX + 2];
    COMMAND_CHECK(failures, getcwd(cwd, sizeof cwd) >= 0, "getcwd");
    snprintf(line, sizeof line, "%s\n", cwd);
    COMMAND_CHECK(failures, strcmp(out, line) == 0, "it prints the working folder");
    const char *json[] = { "pwd", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"path\":\"/"), "pwd --json");
    const char *extra[] = { "pwd", "x" };
    COMMAND_CHECK(failures, command_run_capture(extra, 2, out, sizeof out) == 2,
                  "an argument is a usage error");
    printf("pwd selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
        return command_usage(&c, "pwd takes no arguments");
    if (c.json)
        json_string(&c, "path", c.cwd);
    else
        command_print(&c, "%s\n", c.cwd);
    return command_end(&c);
}
