/*
 * nice - a program's priority (G8d: the kernel shell's `nice`, as a
 * program).
 *
 *   nice PID|NAME                 show it
 *   nice PID|NAME LEVEL           idle, low, normal, high (high: root)
 *
 * The four levels share the processor 1 : 4 : 16 : 32 (abi/thread.h);
 * none is starved. The owner or root may change it; the kernel decides.
 */
#include "command.h"
#include "lib/errno.h"
#include "abi/thread.h"

static struct command c = {
    .name = "nice",
    .group = HELP_GROUP_PROCESSES,
    .usage = "nice PID|NAME [idle|low|normal|high]",
    .about = "Shows or changes how much processor time a program gets, by level:\n"
             "idle, low, normal or high (high: root only). They share the processor\n"
             "1 : 4 : 16 : 32, and none is ever starved.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static const char *const levels[] = { "idle", "low", "normal", "high" };

static int selftest(void)
{
    int failures = 0;
    char out[1024], me[24];
    snprintf(me, sizeof me, "%ld", (long)getpid());
    const char *show[] = { "nice", me };
    COMMAND_CHECK(failures, command_run_capture(show, 2, out, sizeof out) == 0 &&
                            command_contains(out, "runs at normal priority"), "shows it");
    const char *low[] = { "nice", me, "low" };
    COMMAND_CHECK(failures, command_run_capture(low, 3, out, sizeof out) == 0 &&
                            sched_get_priority(0) == 1, "lowers it");
    const char *normal[] = { "nice", me, "normal" };
    COMMAND_CHECK(failures, command_run_capture(normal, 3, out, sizeof out) == 0 &&
                            sched_get_priority(0) == 2, "puts it back");
    /* --preview --json is JSON, the preview inside it (audit 16, M4). */
    const char *pj[] = { "nice", "--preview", "--json", me, "low" };
    COMMAND_CHECK(failures, command_run_capture(pj, 5, out, sizeof out) == 0 &&
                            command_json_whole(out) && command_contains(out, "\"would\":") &&
                            sched_get_priority(0) == 2, "--preview --json");
    const char *bad[] = { "nice", me, "fast" };
    COMMAND_CHECK(failures, command_run_capture(bad, 3, out, sizeof out) == 2 &&
                            command_contains(out, "idle, low, normal and high"), "a bad level");
    printf("nice selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc < 2 || argc > 3)
        return command_usage(&c, "which program, and (to change it) which level?");
    int want = -1;
    if (argc == 3) {
        for (int i = 0; i < 4; i++)
            if (strcmp(argv[2], levels[i]) == 0)
                want = i;
        if (want < 0)
            return command_usage(&c, "the levels are idle, low, normal and high");
    }
    struct process_entry p;
    if (command_find_process(&c, argv[1], &p) < 0)
        return command_end(&c);
    int now = sched_get_priority(p.pid);
    if (now < 0) {
        command_process_refused(&c, &p, now);
        return command_end(&c);
    }
    if (want >= 0 && c.preview) {
        command_would(&c, "Would change process %ld (%s) from %s to %s priority",
                      (long)p.pid, p.name, now < 4 ? levels[now] : "?", levels[want]);
        return command_end(&c);
    }
    if (want >= 0) {
        int err = sched_set_priority(p.pid, (unsigned)want);
        struct account_entry me;
        if (err == -EPERM && want == 3 && identity(&me) == 0 && me.uid != 0) {
            command_error(&c, err, "only root may raise a program above normal (try 'sudo "
                          "nice %s high')", argv[1]);
            return command_end(&c);
        }
        if (err < 0) {
            command_process_refused(&c, &p, err);
            return command_end(&c);
        }
        now = want;
    }
    if (c.json) {
        json_int(&c, "pid", p.pid);
        json_string(&c, "name", p.name);
        json_string(&c, "priority", now < 4 ? levels[now] : "unknown");
    } else {
        command_print(&c, "Process %ld (%s) runs at %s priority%s.\n", (long)p.pid, p.name,
                      now < 4 ? levels[now] : "an unknown", want >= 0 ? " now" : "");
    }
    return command_end(&c);
}
