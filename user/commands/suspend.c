/*
 * suspend - pause a program: it gets no processor time until 'resume' (G8d: the
 * kernel shell's `suspend`, as a program; SCHED_SUSPEND, abi/thread.h).
 *
 *   suspend PID|NAME...
 *
 * The owner or root may; never process 1 or the security service, and
 * nobody may suspend a program it descends from (nothing could resume
 * it). The kernel decides; a refusal says which rule.
 */
#include "command.h"
#include "lib/errno.h"

static struct command c = {
    .name = "suspend",
    .group = HELP_GROUP_PROCESSES,
    .usage = "suspend PID|NAME...",
    .about = "Pauses programs: they use no processor time until 'resume'.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static void act(const char *word)
{
    struct process_entry p;
    if (command_find_process(&c, word, &p) < 0)
        return;
    if (c.preview) {
        command_would(&c, "Would suspend process %ld (%s)", (long)p.pid, p.name);
        return;
    }
    int err = process_suspend(p.pid);
    if (err == -EINVAL && p.pid == getpid()) {
        command_error(&c, err, "that is suspend itself");
        return;
    }
    if (err < 0) {
        command_process_refused(&c, &p, err);
        return;
    }
    if (c.json) {
        json_object(&c, NULL);
        json_int(&c, "pid", p.pid);
        json_string(&c, "name", p.name);
        json_string(&c, "result", "suspended");
        json_end_object(&c);
    } else {
        command_print(&c, "Process %ld (%s) is suspended: it uses no processor time until "
                      "'resume %ld'.\n", (long)p.pid, p.name, (long)p.pid);
    }
}

static int selftest(void)
{
    int failures = 0;
    char out[1024], pid_text[24];
    const char *argv[] = { "sleep", "60" };
    struct process_spawn request = {
        .program = (uint64_t)(uintptr_t)"sleep",
        .argv = (uint64_t)(uintptr_t)argv, .argc = 2, .cwd = 0,
        .std = { PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT, PIPE_SPAWN_INHERIT },
        .flags = 0, .uid = PROCESS_SPAWN_SAME_ACCOUNT, .gid = PROCESS_SPAWN_SAME_ACCOUNT,
    };
    struct process_spawned spawned;
    int64_t pid = process_spawn(&request, &spawned);
    COMMAND_CHECK(failures, pid > 0, "start a sleeper");
    if (pid <= 0)
        return 1;
    snprintf(pid_text, sizeof pid_text, "%ld", (long)pid);
    /* The sleeper is our child, suspend's sibling: not suspend's own
     * child, and suspend runs here outside the foreground - the kernel's
     * rule (audit 7, K970: freezing follows SIGNAL_SEND's foreground
     * rule) refuses, and suspend must say which rule. Run from the
     * foreground it is suspended. Either way the answer is clear, as in
     * kill's self-test. */
    const char *act_argv[] = { "suspend", pid_text };
    int r = command_run_capture(act_argv, 2, out, sizeof out);
    COMMAND_CHECK(failures, (r == 0 && command_contains(out, "is suspended")) ||
                            (r == 1 && command_contains(out, "foreground")),
                  "suspends it, or names the rule that refused");
    /* Resuming stays open to the sleeper's parent either way. */
    COMMAND_CHECK(failures, process_resume(pid) == 0, "resume it");
    const char *self[] = { "suspend", "suspend" };
    COMMAND_CHECK(failures, command_run_capture(self, 2, out, sizeof out) == 1,
                  "not itself");
    const char *preview[] = { "suspend", "--preview", pid_text };
    COMMAND_CHECK(failures, command_run_capture(preview, 3, out, sizeof out) == 0 &&
                            command_contains(out, "Would suspend"), "--preview");
    /* --preview --json is JSON, the preview inside it (audit 16, M4). */
    const char *pj[] = { "suspend", "--preview", "--json", pid_text };
    COMMAND_CHECK(failures, command_run_capture(pj, 4, out, sizeof out) == 0 &&
                            command_json_whole(out) && command_contains(out, "\"would\":"),
                  "--preview --json");
    int code;
    kill(pid);
    COMMAND_CHECK(failures, wait_child(pid, &code) == pid, "the sleeper ended");
    handle_close(spawned.handle);
    printf("suspend selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
        return command_usage(&c, "which program? ('ps' lists them)");
    if (c.json)
        json_array(&c, "programs");
    for (int i = first; i < argc; i++)
        act(argv[i]);
    return command_end(&c);
}
