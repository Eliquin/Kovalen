/*
 * resume - let a suspended program run again (G8d: the
 * kernel shell's `resume`, as a program; SCHED_RESUME, abi/thread.h).
 *
 *   resume PID|NAME...
 *
 * The owner or root may; never process 1 or the security service, and
 * nobody may suspend a program it descends from (nothing could resume
 * it). The kernel decides; a refusal says which rule.
 */
#include "command.h"
#include "lib/errno.h"

static struct command c = {
    .name = "resume",
    .group = HELP_GROUP_PROCESSES,
    .usage = "resume PID|NAME...",
    .about = "Lets suspended programs run again.",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static void act(const char *word)
{
    struct process_entry p;
    if (command_find_process(&c, word, &p) < 0)
        return;
    if (!(p.flags & PROCESS_ENTRY_SUSPENDED)) {
        if (c.json) {
            json_object(&c, NULL);
            json_int(&c, "pid", p.pid);
            json_string(&c, "name", p.name);
            json_string(&c, "result", "not suspended");
            json_end_object(&c);
        } else {
            command_print(&c, "Process %ld (%s) was not suspended; it runs.\n", (long)p.pid,
                          p.name);
        }
        return;
    }
    if (c.preview) {
        command_would(&c, "Would resume process %ld (%s)", (long)p.pid, p.name);
        return;
    }
    int err = process_resume(p.pid);
    if (err == -EINVAL && p.pid == getpid()) {
        command_error(&c, err, "that is resume itself");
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
        json_string(&c, "result", "resumed");
        json_end_object(&c);
    } else {
        command_print(&c, "Process %ld (%s) runs again.\n", (long)p.pid, p.name);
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
    COMMAND_CHECK(failures, process_suspend(pid) == 0, "suspend it");
    const char *act_argv[] = { "resume", pid_text };
    COMMAND_CHECK(failures, command_run_capture(act_argv, 2, out, sizeof out) == 0 &&
                            command_contains(out, "runs again"), "resumes it");
    const char *running[] = { "resume", pid_text };
    COMMAND_CHECK(failures, command_run_capture(running, 2, out, sizeof out) == 0 &&
                            command_contains(out, "was not suspended"),
                  "one that runs is said to run");
    COMMAND_CHECK(failures, process_suspend(pid) == 0, "suspend it again");
    const char *preview[] = { "resume", "--preview", pid_text };
    COMMAND_CHECK(failures, command_run_capture(preview, 3, out, sizeof out) == 0 &&
                            command_contains(out, "Would resume"), "--preview");
    /* --preview --json is JSON, the preview inside it (audit 16, M4). */
    const char *pj[] = { "resume", "--preview", "--json", pid_text };
    COMMAND_CHECK(failures, command_run_capture(pj, 4, out, sizeof out) == 0 &&
                            command_json_whole(out) && command_contains(out, "\"would\":"),
                  "--preview --json");
    int code;
    kill(pid);
    COMMAND_CHECK(failures, wait_child(pid, &code) == pid, "the sleeper ended");
    handle_close(spawned.handle);
    printf("resume selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
