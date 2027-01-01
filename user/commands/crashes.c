/*
 * crashes - what crashed: programs, services, the kernel (G8d stage 4: the
 * kernel shell's `crashes`, as a program; kernel_log.h). Root only.
 *
 *   crashes            in this boot
 *   crashes previous   in the boot before (its log on the system disk -
 *                      what survives a crash that took the machine down)
 *
 * The lines of the log that say so: a crash leaves lines like
 *   Program 'desktop' (process 31) crashed: Page fault at draw+0x40 ...
 *   initk: netk: running -> waiting to restart (crashed: exit code 139)
 *   *** KERNEL CRASH *** CPU EXCEPTION 14: Page fault
 */
#include "command.h"
#include "kernel_log.h"

#define SHOWN_MAX 400

static struct command c = {
    .name = "crashes",
    .group = HELP_GROUP_SYSTEM,
    .usage = "crashes [previous]",
    .about = "The lines of the kernel's log about programs, services or the kernel "
             "crashing, in this boot or the boot before.",
    .options = COMMAND_JSON,
};

static bool crash_line(const char *line, size_t length)
{
    static const char *const words[] = {
        "crashed", "KERNEL CRASH", "waiting to restart", "gave up", "-> broken",
        "panic", "Rescue: THE RESCUE CONSOLE TAKES OVER",
    };
    for (size_t w = 0; w < sizeof words / sizeof words[0]; w++) {
        size_t n = strlen(words[w]);
        for (size_t i = 0; i + n <= length; i++)
            if (memcmp(line + i, words[w], n) == 0)
                return true;
    }
    return false;
}

static int selftest(void)
{
    int failures = 0;
    char out[8192];
    const char *now[] = { "crashes" };
    int r = command_run_capture(now, 1, out, sizeof out);
    COMMAND_CHECK(failures, (r == 0 && (command_contains(out, "Nothing crashed") ||
                                        command_contains(out, " line"))) ||
                            (r == 1 && command_contains(out, "only root")),
                  "this boot");
    const char *json[] = { "crashes", "--json" };
    r = command_run_capture(json, 2, out, sizeof out);
    COMMAND_CHECK(failures, (r == 0 && command_contains(out, "\"lines\":[")) ||
                            (r == 1 && command_contains(out, "only root")),
                  "as JSON");
    const char *bad[] = { "crashes", "yesterday" };
    COMMAND_CHECK(failures, command_run_capture(bad, 2, out, sizeof out) == 2, "usage");
    COMMAND_CHECK(failures, crash_line("initk: netk: running -> waiting to restart", 42) &&
                            !crash_line("[  OK  ] Disks: ready", 21),
                  "what counts as a crash line");
    printf("crashes selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    bool previous = argc == 2 && strcmp(argv[1], "previous") == 0;
    if (argc > 2 || (argc == 2 && !previous))
        return command_usage(&c, "previous, or nothing for this boot");
    struct kernel_log log;
    int err = previous ? kernel_log_previous(&log) : kernel_log_now(&log, false);
    if (err < 0) {
        kernel_log_error(&c, err, previous);
        return command_end(&c);
    }
    unsigned count = 0;
    char line[1024];
    if (c.json)
        json_array(&c, "lines");
    for (const char *p = log.text; *p != '\0';) {
        const char *end = strchr(p, '\n');
        size_t n = end != NULL ? (size_t)(end - p) : strlen(p);
        if (n > 0 && crash_line(p, n)) {
            if (count < SHOWN_MAX) {
                size_t keep = n < sizeof line - 1 ? n : sizeof line - 1;
                memcpy(line, p, keep);
                line[keep] = '\0';
                if (c.json)
                    json_string(&c, NULL, line);
                else
                    command_print(&c, "%s\n", line);
            }
            count++;
        }
        p += n;
        if (*p == '\n')
            p++;
    }
    if (c.json) {
        json_end_array(&c);
        json_uint(&c, "count", count);
        json_bool(&c, "previous", previous);
    } else if (count == 0) {
        command_print(&c, "Nothing crashed in %s.\n", previous ? "the boot before" : "this boot");
    } else {
        if (count > SHOWN_MAX)
            command_print(&c, "... and %u more\n", count - SHOWN_MAX);
        command_print(&c, "%u line%s. The details: 'log problems'%s.\n", count,
                      count == 1 ? "" : "s", previous ? ", 'log previous'" : "");
    }
    kernel_log_free(&log);
    return command_end(&c);
}
