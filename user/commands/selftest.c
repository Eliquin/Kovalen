/*
 * selftest - each app checks itself (G8d stage 4: the kernel shell's
 * `selftest`, as a program). Root only, as before: the apps' self-tests
 * write scratch files and a throwaway settings domain.
 *
 *   selftest              every app below
 *   selftest APP ...      only those
 *
 * Each runs as `APP --selftest` with this program's output and the
 * keyboard; Ctrl+C stops the one running and the rest are not run.
 * Exit code: 0 when every chosen one passed, 1 otherwise.
 *
 * Disks is not here: its self-test wants a scratch disk. The services'
 * self-tests are run by the kernel's tests, not on a running system.
 */
#include "command.h"
#include "abi/exceptions.h"

static struct command c = {
    .name = "selftest",
    .group = HELP_GROUP_APPS,
    .usage = "selftest [APP ...]",
    .about = "Runs each app's own --selftest (all of them, or the ones named) and says which "
             "passed.",
    .options = COMMAND_JSON,
};

static const struct {
    const char *name;
    const char *extra;      /* a second argument, or NULL */
} apps[] = {
    { "calc", NULL },    { "calendar", NULL }, { "files", NULL },    { "imgview", NULL },
    { "music", "fast" }, { "notepad", NULL },  { "paint", NULL },    { "search", NULL },
    { "settings", NULL },{ "sysmon", NULL },   { "taskmgr", NULL },  { "terminal", NULL },
};
#define APPS (sizeof apps / sizeof apps[0])

enum { NOT_RUN = -100000, MISSING = -100001 };

static int index_of(const char *name)
{
    for (unsigned i = 0; i < APPS; i++)
        if (strcmp(apps[i].name, name) == 0)
            return (int)i;
    return -1;
}

static int selftest(void)
{
    int failures = 0;
    char out[4096];
    const char *unknown[] = { "selftest", "nosuchapp" };
    int r = command_run_capture(unknown, 2, out, sizeof out);
    COMMAND_CHECK(failures, r == 1 && (command_contains(out, "has no self-test here") ||
                                       command_contains(out, "only root")),
                  "an app without a self-test");
    const char *calc[] = { "selftest", "--json", "calc" };
    r = command_run_capture(calc, 3, out, sizeof out);
    COMMAND_CHECK(failures, (r == 0 && command_contains(out, "\"passed\":1")) ||
                            (r == 1 && command_contains(out, "only root")),
                  "calc's self-test, run from here");
    printf("selftest selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    struct account_entry me;
    if (identity(&me) != 0 || me.uid != 0) {
        command_error(&c, -EPERM, "only root runs the apps' self-tests ('sudo selftest')");
        return command_end(&c);
    }
    bool chosen[APPS] = { false };
    for (int w = 1; w < argc; w++) {
        int i = index_of(argv[w]);
        if (i < 0) {
            char names[200] = "";
            size_t used = 0;
            for (unsigned j = 0; j < APPS && used < sizeof names; j++)
                used += (size_t)snprintf(names + used, sizeof names - used, " %s",
                                         apps[j].name);
            command_error(&c, -ENOENT, "'%s' has no self-test here. These do:%s", argv[w],
                          names);
            return command_end(&c);
        }
        chosen[i] = true;
    }
    if (argc == 1)
        for (unsigned i = 0; i < APPS; i++)
            chosen[i] = true;

    /* Ctrl+C is for the app running: this program goes on to say what
     * happened (and runs no more). */
    struct signal_action ignore = { .handler = SIGNAL_IGNORE };
    signal_action(SIGINT, &ignore, NULL);

    int result[APPS];
    for (unsigned i = 0; i < APPS; i++)
        result[i] = NOT_RUN;
    bool stopped = false;
    for (unsigned i = 0; i < APPS && !stopped; i++) {
        if (!chosen[i])
            continue;
        if (!c.json) {
            command_print(&c, "--- %s --selftest\n", apps[i].name);
            command_flush(&c);
        }
        const char *run[3] = { apps[i].name, "--selftest", apps[i].extra };
        int code = 0;
        int err = command_run_foreground(run, apps[i].extra != NULL ? 3 : 2, &code);
        if (err < 0) {
            if (!c.json)
                command_print(&c, "selftest: can't start %s: %s\n", apps[i].name,
                              error_name(err));
            result[i] = MISSING;
            continue;
        }
        result[i] = code;
        stopped = EXIT_IS_SIGNAL(code) && EXIT_SIGNAL_NUMBER(code) == SIGINT;
    }

    int bad = 0, passed = 0;
    if (c.json)
        json_array(&c, "apps");
    else
        command_print(&c, "\nSelf-tests:\n");
    for (unsigned i = 0; i < APPS; i++) {
        if (!chosen[i])
            continue;
        const char *what;
        if (result[i] == NOT_RUN) {
            what = "not run (stopped)";
        } else if (result[i] == MISSING) {
            what = "not installed";
            bad++;
        } else if (result[i] == 0) {
            what = "passed";
            passed++;
        } else {
            what = "FAILED";
            bad++;
        }
        bool has_code = result[i] != NOT_RUN && result[i] != MISSING && result[i] != 0;
        if (c.json) {
            json_object(&c, NULL);
            json_string(&c, "app", apps[i].name);
            json_string(&c, "result", what);
            if (has_code)
                json_int(&c, "exit_code", result[i]);
            json_end_object(&c);
        } else {
            command_print(&c, "  %-10s %s", apps[i].name, what);
            if (has_code)
                command_print(&c, " (exit code %d)", result[i]);
            command_print(&c, "\n");
        }
    }
    if (c.json) {
        json_end_array(&c);
        json_int(&c, "passed", passed);
        json_int(&c, "failed", bad);
        json_bool(&c, "stopped", stopped);
    } else {
        command_print(&c, "%d passed, %d failed%s\n", passed, bad,
                      stopped ? "; stopped with Ctrl+C" : "");
    }
    int end = command_end(&c);
    return end != 0 ? end : bad > 0 ? 1 : 0;
}
