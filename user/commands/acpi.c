/*
 * acpi - what the firmware's AML interpreter knows (G8d stage 4: the
 * kernel shell's `acpi`, as a program; STATS_ACPI_REPORT).
 *
 *   acpi               the interpreter: state, objects, errors, EC, SCI
 *   acpi tree [PATH]   the namespace below PATH (all of it without one)
 *   acpi eval PATH     one read-only method of a fixed list (_STA _BST _BIF
 *                      _BIX _PSR _LID _BCL _BQC _TMP _HID _UID _ADR _CRS _STR
 *                      _CRT), e.g. 'acpi eval \_SB.BAT0._BST'
 *   acpi devices       battery, charger, lid, buttons, EC, fans, thermal
 *                      zones and backlight, with their paths
 *   acpi events        the firmware's recent notifications
 *   acpi backlight     how the screen's brightness could be set (reads only)
 *
 * Root only: evaluating runs the firmware's code. The text is the
 * kernel's, for a person (kosh's '> FILE' puts the long tree in a file
 * for Notepad); --json wraps it in one string.
 */
#include "command.h"
#include "lib/errno.h"

#define FIRST_TRY (1u << 20)

static struct command c = {
    .name = "acpi",
    .group = HELP_GROUP_HARDWARE,
    .usage = "acpi [tree [PATH] | devices | eval PATH | events | backlight]",
    .about = "Shows what the firmware's AML interpreter knows: its state, the namespace,\n"
             "the devices, one read-only method, the recent notifications, or the\n"
             "backlight's ways. Root only.",
    .options = COMMAND_JSON,
};

static int selftest(void)
{
    int failures = 0;
    static char out[16384];
    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;
    const char *plain[] = { "acpi" };
    int r = command_run_capture(plain, 1, out, sizeof out);
    COMMAND_CHECK(failures, root ? r == 0 && command_contains(out, "AML interpreter:")
                                 : r == 1 && command_contains(out, "only root"),
                  "the summary (root), or refused");
    if (root) {
        const char *eval[] = { "acpi", "eval", "\\_SB._INI" };
        COMMAND_CHECK(failures, command_run_capture(eval, 3, out, sizeof out) == 0 &&
                                (command_contains(out, "only these read-only methods") ||
                                 command_contains(out, "not running")),
                      "eval: only the read-only list");
        const char *json[] = { "acpi", "--json", "events" };
        COMMAND_CHECK(failures, command_run_capture(json, 3, out, sizeof out) == 0 &&
                                command_contains(out, "\"report\":\""), "--json");
    }
    const char *bad[] = { "acpi", "devices", "extra" };
    COMMAND_CHECK(failures, command_run_capture(bad, 3, out, sizeof out) == 2, "usage");
    const char *no_path[] = { "acpi", "eval" };
    COMMAND_CHECK(failures, command_run_capture(no_path, 2, out, sizeof out) == 2,
                  "eval needs a path");
    printf("acpi selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    struct stats_acpi_request req;
    memset(&req, 0, sizeof req);
    const char *word = argc >= 2 ? argv[1] : "";
    const char *path = argc >= 3 ? argv[2] : "";
    if (argc > 3)
        return command_usage(&c, "too many words");
    if (argc == 1)
        req.part = STATS_ACPI_SUMMARY;
    else if (strcmp(word, "tree") == 0)
        req.part = STATS_ACPI_TREE;
    else if (strcmp(word, "eval") == 0 && argc == 3)
        req.part = STATS_ACPI_EVAL;
    else if (strcmp(word, "devices") == 0 && argc == 2)
        req.part = STATS_ACPI_DEVICES;
    else if (strcmp(word, "events") == 0 && argc == 2)
        req.part = STATS_ACPI_EVENTS;
    else if (strcmp(word, "backlight") == 0 && argc == 2)
        req.part = STATS_ACPI_BACKLIGHT;
    else
        return command_usage(&c, "%s", strcmp(word, "eval") == 0 ? "eval needs a PATH"
                                                                  : "no such part");
    if (strlen(path) >= sizeof req.path)
        return command_usage(&c, "the path is longer than %u characters",
                             STATS_ACPI_PATH_MAX - 1);
    memcpy(req.path, path, strlen(path) + 1);
    /* Most parts fit in a megabyte; the whole tree of a big laptop may not:
     * then once more with the largest the kernel gives. */
    size_t size = FIRST_TRY;
    char *text = NULL;
    long n;
    for (;;) {
        free(text);
        text = malloc(size);
        if (text == NULL) {
            command_error(&c, -ENOMEM, "out of memory");
            return command_end(&c);
        }
        req.size = size;
        n = stats_acpi_report(&req, text);
        if (n != -ERANGE || size == STATS_ACPI_REPORT_MAX)
            break;
        size = STATS_ACPI_REPORT_MAX;
    }
    if (n == -EPERM)
        command_error(&c, (int)n, "only root may use this: it runs the firmware's code ('sudo "
                      "acpi')");
    else if (n == -EACCES)
        command_error(&c, (int)n, "an agent may not run the firmware's code");
    else if (n < 0 && n != -ERANGE)
        command_error(&c, (int)n, "the kernel did not say: %s", error_name((int)n));
    else if (c.json) {
        json_string(&c, "report", text);
        json_bool(&c, "cut", n == -ERANGE);
    } else {
        command_write(&c, text, strlen(text));
        if (n == -ERANGE)
            command_print(&c, "(cut: longer than %u bytes)\n", STATS_ACPI_REPORT_MAX);
    }
    free(text);
    return command_end(&c);
}
