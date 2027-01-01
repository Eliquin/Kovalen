/*
 * echo - print its words, one space between them, and a new line (G8d).
 *
 *   echo [-n] [TEXT...]      -n: no new line at the end
 *
 * Writing to a file is the shell's: echo hi > notes.txt (kosh opens the
 * file; echo only prints).
 */
#include "command.h"

static struct command c = {
    .name = "echo",
    .group = HELP_GROUP_OTHER,
    .usage = "echo [-n] [TEXT...]",
    .about = "Prints the words given, with one space between them.\n"
             "  -n   no new line at the end\n"
             "To write a file: echo TEXT > FILE (or >> FILE to add to its end).",
};

static int selftest(void)
{
    int failures = 0;
    char out[256];
    const char *words[] = { "echo", "a", "b  c" };
    COMMAND_CHECK(failures, command_run_capture(words, 3, out, sizeof out) == 0 &&
                            strcmp(out, "a b  c\n") == 0, "words with one space between");
    const char *none[] = { "echo" };
    COMMAND_CHECK(failures, command_run_capture(none, 1, out, sizeof out) == 0 &&
                            strcmp(out, "\n") == 0, "no words: a new line");
    const char *n[] = { "echo", "-n", "x" };
    COMMAND_CHECK(failures, command_run_capture(n, 3, out, sizeof out) == 0 &&
                            strcmp(out, "x") == 0, "-n");
    const char *dash[] = { "echo", "--", "-n" };
    COMMAND_CHECK(failures, command_run_capture(dash, 3, out, sizeof out) == 0 &&
                            strcmp(out, "-n\n") == 0, "-- ends the options");
    /* Audit 16, M1: standard output that fails with a real error is a
     * failure: exit 1, said on standard error - never a quiet success.
     * The error here is a /tmp file whose shared position is at 4 GiB,
     * where ramfs refuses every write (-EFBIG), as a full disk would. */
    char dir[FILE_PATH_MAX], path[FILE_PATH_MAX], said[256];
    COMMAND_CHECK(failures, command_scratch("echo", dir) == 0, "make the test folder");
    snprintf(path, sizeof path, "%s/out", dir);
    int full = -1, ends[2] = { -1, -1 }, code = -1;
    size_t got = 0;
    if (file_save_atomic(path, "", 0) == 0 && (full = file_open(path, FILE_WRITE)) >= 0 &&
        file_seek(full, (int64_t)1 << 32, SEEK_SET) == (int64_t)1 << 32 &&
        file_write(full, "x", 1) < 0 && pipe_create(ends, 0) == 0) {
        const char *hello[] = { "echo", "hello" };
        struct process_spawn request = {
            .program = (uint64_t)(uintptr_t)hello[0],
            .argv = (uint64_t)(uintptr_t)hello,
            .argc = 2,
            .std = { PIPE_SPAWN_INHERIT, full, ends[1] },
            .uid = PROCESS_SPAWN_SAME_ACCOUNT,
            .gid = PROCESS_SPAWN_SAME_ACCOUNT,
        };
        struct process_spawned spawned;
        int64_t pid = process_spawn(&request, &spawned);
        handle_close(ends[1]);
        if (pid >= 0) {
            long n;
            while (got + 1 < sizeof said &&
                   (n = file_read(ends[0], said + got, sizeof said - 1 - got)) > 0)
                got += (size_t)n;
            if (wait_child(pid, &code) < 0)
                code = -1;
            handle_close(spawned.handle);
        }
        handle_close(ends[0]);
    }
    said[got] = '\0';
    if (full >= 0)
        handle_close(full);
    COMMAND_CHECK(failures, code == 1 && command_contains(said, "can't write standard output"),
                  "a failing standard output is a failure");
    command_scratch_remove(dir);
    printf("echo selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
    bool newline = true;
    if (first < argc && strcmp(argv[first], "-n") == 0) {
        newline = false;
        first++;
    }
    if (first < argc && strcmp(argv[first], "--") == 0)
        first++;
    for (int i = first; i < argc; i++) {
        if (i > first)
            command_write(&c, " ", 1);
        command_write(&c, argv[i], strlen(argv[i]));
    }
    if (newline)
        command_write(&c, "\n", 1);
    return command_end(&c);
}
