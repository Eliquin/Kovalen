/*
 * log - the kernel's messages since the computer started (G8d stage 4:
 * the kernel shell's `log`, as a program; kernel_log.h). Root only: the
 * log tells a lot about the machine.
 *
 *   log             this boot's messages (the boot's, then the newest)
 *   log problems    only the warnings and failures, with their details
 *   log previous    the boot before's, kept on the system disk (the last
 *                   thing it wrote is how far it got: fs/logkeep.h)
 */
#include "command.h"
#include "kernel_log.h"

static struct command c = {
    .name = "log",
    .group = HELP_GROUP_SYSTEM,
    .usage = "log [problems | previous]",
    .about = "The kernel's messages since the computer started; 'problems': only the "
             "warnings and failures; 'previous': the boot before's.",
    .options = COMMAND_JSON,
};

static int selftest(void)
{
    int failures = 0;
    char out[8192];
    const char *all[] = { "log" };
    int r = command_run_capture(all, 1, out, sizeof out);
    COMMAND_CHECK(failures, (r == 0 && command_contains(out, "[  OK  ]")) ||
                            (r == 1 && command_contains(out, "only root")),
                  "this boot's log");
    const char *json[] = { "log", "--json", "problems" };
    r = command_run_capture(json, 3, out, sizeof out);
    COMMAND_CHECK(failures, (r == 0 && command_contains(out, "\"lines\":[")) ||
                            (r == 1 && command_contains(out, "only root")),
                  "problems as JSON");
    const char *bad[] = { "log", "everything" };
    COMMAND_CHECK(failures, command_run_capture(bad, 2, out, sizeof out) == 2, "usage");
    printf("log selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

/* Each line of the text as a JSON string. */
static void json_lines(const char *text)
{
    json_array(&c, "lines");
    char line[1024];
    for (const char *p = text; *p != '\0';) {
        const char *end = strchr(p, '\n');
        size_t n = end != NULL ? (size_t)(end - p) : strlen(p);
        size_t keep = n < sizeof line - 1 ? n : sizeof line - 1;
        memcpy(line, p, keep);
        line[keep] = '\0';
        json_string(&c, NULL, line);
        p += n;
        if (*p == '\n')
            p++;
    }
    json_end_array(&c);
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    bool problems = argc == 2 && strcmp(argv[1], "problems") == 0;
    bool previous = argc == 2 && strcmp(argv[1], "previous") == 0;
    if (argc > 2 || (argc == 2 && !problems && !previous))
        return command_usage(&c, "problems or previous");
    struct kernel_log log;
    int err = previous ? kernel_log_previous(&log) : kernel_log_now(&log, problems);
    if (err < 0) {
        kernel_log_error(&c, err, previous);
        return command_end(&c);
    }
    if (c.json) {
        if (previous)
            json_string(&c, "file", log.path);
        json_lines(log.text);
        if (!previous)
            json_uint(&c, "boot_lost", log.boot_lost);
    } else {
        if (previous)
            command_print(&c, "%s:\n", log.path);
        command_write(&c, log.text, log.length);
        if (log.boot_lost > 0)
            command_print(&c, "(%llu boot message(s) did not fit in the history)\n",
                          (unsigned long long)log.boot_lost);
        if (problems && log.length == 0)
            command_print(&c, "No warnings or failures since the computer started.\n");
    }
    kernel_log_free(&log);
    return command_end(&c);
}
