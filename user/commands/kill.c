/*
 * kill - stop a program (G8d: the kernel shell's `kill`, as a program).
 *
 *   kill PID|NAME        politely: SIGTERM, so it can save its work; the
 *                        kernel ends it 5 s later if it hasn't (SYS_
 *                        PROCESS_END)
 *   kill -9 PID|NAME     at once (SIGKILL)
 *
 * The kernel decides who may: your own programs (root: any) - process 1
 * and the security service never - and one that isn't your child only
 * while you are in the foreground (docs/AGENTS.md: an agent never ends
 * the person's programs). A refusal says which rule.
 */
#include "command.h"
#include "lib/errno.h"
#include "abi/signal.h"

static struct command c = {
    .name = "kill",
    .group = HELP_GROUP_PROCESSES,
    .usage = "kill [-9] PID|NAME...",
    .about = "Asks programs to stop: they may save their work first, and are ended\n"
             "5 seconds later if they haven't. 'ps' shows them.\n"
             "  -9   end them at once, without letting them finish",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static bool force;

static void stop(const char *word)
{
    struct process_entry p;
    if (command_find_process(&c, word, &p) < 0)
        return;
    if (p.pid == getpid()) {
        command_error(&c, -EINVAL, "that is kill itself");
        return;
    }
    if (c.preview) {
        command_would(&c, "Would %s process %ld (%s)", force ? "end at once" : "ask to stop",
                      (long)p.pid, p.name);
        return;
    }
    int err = force ? signal_send(p.pid, SIGKILL) : process_end(p.pid);
    if (err < 0) {
        command_process_refused(&c, &p, err);
        return;
    }
    if (c.json) {
        json_object(&c, NULL);
        json_int(&c, "pid", p.pid);
        json_string(&c, "name", p.name);
        json_string(&c, "result", force ? "killed" : "asked to stop");
        json_end_object(&c);
    } else if (force) {
        command_print(&c, "Process %ld (%s) was stopped at once.\n", (long)p.pid, p.name);
    } else {
        command_print(&c, "Asked process %ld (%s) to stop ('kill -9 %ld' if it doesn't).\n",
                      (long)p.pid, p.name, (long)p.pid);
    }
}

/* Start a child that waits (`sleep`), for the self-test to stop. */
static int64_t start_sleeper(int *handle)
{
    const char *argv[] = { "sleep", "60" };
    struct process_spawn request = {
        .program = (uint64_t)(uintptr_t)"sleep",
        .argv = (uint64_t)(uintptr_t)argv, .argc = 2, .cwd = 0,
        .std = { PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT },
        .flags = 0, .uid = PROCESS_SPAWN_SAME_ACCOUNT, .gid = PROCESS_SPAWN_SAME_ACCOUNT,
    };
    struct process_spawned spawned;
    int64_t pid = process_spawn(&request, &spawned);
    *handle = pid >= 0 ? spawned.handle : -1;
    return pid;
}

static int selftest(void)
{
    int failures = 0;
    char out[1024], pid_text[24];
    int handle, code = 0;
    int64_t pid = start_sleeper(&handle);
    COMMAND_CHECK(failures, pid > 0, "start a sleeper");
    if (pid <= 0)
        return 1;
    snprintf(pid_text, sizeof pid_text, "%ld", (long)pid);
    const char *preview[] = { "kill", "--preview", pid_text };
    COMMAND_CHECK(failures, command_run_capture(preview, 3, out, sizeof out) == 0 &&
                            command_contains(out, "Would ask to stop") &&
                            wait_child_no_hang(pid, &code) == -EAGAIN,
                  "--preview stops nothing");
    /* --preview --json is JSON, the preview inside it (audit 16, M4). */
    const char *pj[] = { "kill", "--preview", "--json", pid_text };
    COMMAND_CHECK(failures, command_run_capture(pj, 4, out, sizeof out) == 0 &&
                            command_json_whole(out) && command_contains(out, "\"would\":") &&
                            wait_child_no_hang(pid, &code) == -EAGAIN, "--preview --json");
    /* The sleeper is our child, kill's sibling: not kill's own child,
     * and kill runs here outside the foreground - the kernel's rule
     * refuses, and kill must say which rule. Unless the test runs in
     * the foreground; then it is stopped. Either way the answer is clear. */
    const char *polite[] = { "kill", pid_text };
    int r = command_run_capture(polite, 2, out, sizeof out);
    COMMAND_CHECK(failures, (r == 0 && command_contains(out, "Asked process")) ||
                            (r == 1 && command_contains(out, "foreground")),
                  "asks politely, or names the rule that refused");
    if (r != 0)
        kill(pid);                      /* our own child: always ours to end */
    COMMAND_CHECK(failures, wait_child(pid, &code) == pid, "the sleeper ended");
    handle_close(handle);
    const char *gone[] = { "kill", pid_text };
    COMMAND_CHECK(failures, command_run_capture(gone, 2, out, sizeof out) == 1 &&
                            command_contains(out, "there is no process"), "a gone one");
    const char *one[] = { "kill", "1" };
    COMMAND_CHECK(failures, command_run_capture(one, 2, out, sizeof out) == 1,
                  "process 1 is refused");
    const char *nobody[] = { "kill", "no-such-program-x" };
    COMMAND_CHECK(failures, command_run_capture(nobody, 2, out, sizeof out) == 1 &&
                            command_contains(out, "no running program called"), "a name");
    printf("kill selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
    for (; first < argc && argv[first][0] == '-'; first++) {
        if (strcmp(argv[first], "-9") == 0 || strcmp(argv[first], "-KILL") == 0)
            force = true;
        else if (strcmp(argv[first], "-TERM") == 0 || strcmp(argv[first], "-15") == 0)
            force = false;
        else if (strcmp(argv[first], "--") == 0) {
            first++;
            break;
        } else
            return command_usage(&c, "no option %s", argv[first]);
    }
    if (first == argc)
        return command_usage(&c, "which program? ('ps' lists them)");
    if (c.json)
        json_array(&c, "programs");
    for (int i = first; i < argc; i++)
        stop(argv[i]);
    return command_end(&c);
}
