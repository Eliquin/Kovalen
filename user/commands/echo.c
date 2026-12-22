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
