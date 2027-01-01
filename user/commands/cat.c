/*
 * cat - print files (G8d: the kernel shell's `cat`, as a program).
 *
 *   cat [FILE...]       no FILE, or "-": what comes in (a pipe, a file
 *                       given with <)
 *
 * The bytes go out as they are; on the screen a missing last new line is
 * added, so the prompt stays on its own line.
 */
#include "command.h"
#include "lib/errno.h"

#define BUFFER (64u * 1024)

static struct command c = {
    .name = "cat",
    .group = HELP_GROUP_FILES,
    .usage = "cat [FILE...]",
    .about = "Prints files, one after the other. With no FILE (or \"-\") it prints what\n"
             "comes in: cat < notes.txt, or another program's output through |.",
};

static char buffer[BUFFER];
static char last = '\n';

/* Copy handle `in` to the output. 0, or the read error. */
static int pour(int in)
{
    long n;
    while ((n = file_read(in, buffer, sizeof buffer)) > 0) {
        command_write(&c, buffer, (size_t)n);
        last = buffer[n - 1];
        if (c.out_failed)
            return 0;                   /* the reader went away: done */
    }
    return n < 0 ? (int)n : 0;
}

static void show(const char *typed)
{
    if (strcmp(typed, "-") == 0) {
        int err = pour(0);
        if (err < 0)
            command_error(&c, err, "can't read what comes in: %s", error_name(err));
        return;
    }
    char path[FILE_PATH_MAX];
    if (command_path(&c, typed, path) < 0)
        return;
    int file = file_open(path, FILE_READ);
    if (file == -EISDIR) {
        command_error(&c, file, "%s is a folder ('ls %s' lists it)", path, typed);
        return;
    }
    if (file < 0) {
        command_fail(&c, "read", path, file);
        return;
    }
    int err = pour(file);
    if (err < 0)
        command_fail(&c, "read", path, err);
    handle_close(file);
}

static int selftest(void)
{
    int failures = 0;
    char dir[FILE_PATH_MAX], a[FILE_PATH_MAX], b[FILE_PATH_MAX], out[1024];
    COMMAND_CHECK(failures, command_scratch("cat", dir) == 0, "make the test folder");
    snprintf(a, sizeof a, "%s/a", dir);
    snprintf(b, sizeof b, "%s/b", dir);
    COMMAND_CHECK(failures, file_save_atomic(a, "one\n", 4) == 0, "write a");
    COMMAND_CHECK(failures, file_save_atomic(b, "two", 3) == 0, "write b");
    const char *both[] = { "cat", a, b };
    COMMAND_CHECK(failures, command_run_capture(both, 3, out, sizeof out) == 0 &&
                            strcmp(out, "one\ntwo") == 0, "the files, byte for byte");
    const char *folder[] = { "cat", dir };
    COMMAND_CHECK(failures, command_run_capture(folder, 2, out, sizeof out) == 1 &&
                            command_contains(out, "is a folder"), "a folder is refused");
    char missing[FILE_PATH_MAX];
    snprintf(missing, sizeof missing, "%s/none", dir);
    const char *gone[] = { "cat", missing, a };
    COMMAND_CHECK(failures, command_run_capture(gone, 3, out, sizeof out) == 1 &&
                            command_contains(out, "there is no ") &&
                            command_contains(out, "one\n"), "goes on after a missing file");
    command_scratch_remove(dir);
    printf("cat selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    int first = 1;
    if (first < argc && strcmp(argv[first], "--") == 0)
        first++;
    if (first == argc && !command_input_redirected())
        return command_usage(&c, "which file? (or give it one through < or |)");
    if (first == argc)
        show("-");
    for (int i = first; i < argc; i++)
        show(argv[i]);
    /* On a screen, end on a new line (not into a pipe or a file: there
     * the bytes stay exactly as they were). */
    if (last != '\n' && !command_output_redirected())
        command_write(&c, "\n", 1);
    return command_end(&c);
}
