/*
 * readlink - what symbolic links point to (G8d: the kernel shell's
 * `readlink`, as a program): the text kept in the link, as it was made.
 */
#include "command.h"
#include "lib/errno.h"

static struct command c = {
    .name = "readlink",
    .group = HELP_GROUP_FILES,
    .usage = "readlink PATH...",
    .about = "Prints what each symbolic link points to.",
    .options = COMMAND_JSON,
};

static int selftest(void)
{
    int failures = 0;
    char dir[FILE_PATH_MAX], s[FILE_PATH_MAX], out[1024];
    COMMAND_CHECK(failures, command_scratch("readlink", dir) == 0, "make the test folder");
    snprintf(s, sizeof s, "%s/s", dir);
    COMMAND_CHECK(failures, file_symlink("../target", s) == 0, "make a link");
    const char *one[] = { "readlink", s };
    COMMAND_CHECK(failures, command_run_capture(one, 2, out, sizeof out) == 0 &&
                            strcmp(out, "../target\n") == 0, "the link's text");
    const char *json[] = { "readlink", "--json", s };
    COMMAND_CHECK(failures, command_run_capture(json, 3, out, sizeof out) == 0 &&
                            command_contains(out, "\"target\":\"../target\""), "--json");
    const char *notlink[] = { "readlink", dir };
    COMMAND_CHECK(failures, command_run_capture(notlink, 2, out, sizeof out) == 1 &&
                            command_contains(out, "is not a symbolic link"), "not a link");
    command_scratch_remove(dir);
    printf("readlink selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    int first = argc > 1 && strcmp(argv[1], "--") == 0 ? 2 : 1;
    if (first == argc)
        return command_usage(&c, "which link?");
    if (c.json)
        json_array(&c, "links");
    for (int i = first; i < argc; i++) {
        char path[FILE_PATH_MAX], target[FILE_PATH_MAX];
        if (command_path(&c, argv[i], path) < 0)
            continue;
        long n = file_readlink(path, target, sizeof target);
        if (n == -EINVAL)
            command_error(&c, (int)n, "%s is not a symbolic link", path);
        else if (n < 0)
            command_fail(&c, "read", path, (int)n);
        else if (c.json) {
            json_object(&c, NULL);
            json_string(&c, "path", path);
            json_string(&c, "target", target);
            json_end_object(&c);
        } else
            command_print(&c, "%s\n", target);
    }
    return command_end(&c);
}
