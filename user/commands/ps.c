/*
 * ps - the running programs, and with -k the kernel's threads (G8d: the
 * kernel shell's `ps`, as a program).
 *
 *    PID  PARENT  USER    PROGRAM          STATE      MEMORY  THREADS  CPU (ms)
 *     12       1  root    netk             running   812 KiB        3       140
 *
 * STATE: running, suspended or finished (not yet collected). Flags after
 * the name: [service] a system service, [fg] has the keyboard. The last
 * line: threads, context switches and processors (STATS_SCHED).
 */
#include "command.h"
#include "lib/errno.h"
#include "abi/stats.h"

#define KTHREADS_MAX 512

static struct command c = {
    .name = "ps",
    .group = HELP_GROUP_PROCESSES,
    .usage = "ps [-k]",
    .about = "Lists the running programs.\n"
             "  -k   the kernel's own threads too",
    .options = COMMAND_JSON,
};

static const char *state_word(const struct process_entry *p)
{
    if (p->state != PROCESS_ENTRY_RUNNING)
        return "finished";
    return (p->flags & PROCESS_ENTRY_SUSPENDED) ? "suspended" : "running";
}

static void show_programs(void)
{
    struct process_entry *list = malloc(PROCESS_LIST_MAX * sizeof *list);
    if (list == NULL) {
        command_error(&c, -ENOMEM, "out of memory");
        return;
    }
    long n = process_list(list, PROCESS_LIST_MAX);
    if (n < 0) {
        command_error(&c, (int)n, "can't list the programs: %s", error_name((int)n));
        free(list);
        return;
    }
    if (c.json)
        json_array(&c, "programs");
    else
        command_print(&c, " PID  PARENT  %-8s %-16s %-9s %10s  %7s  %8s\n", "USER", "PROGRAM",
                      "STATE", "MEMORY", "THREADS", "CPU (ms)");
    for (long i = 0; i < n; i++) {
        const struct process_entry *p = &list[i];
        char user[ACCOUNT_NAME_MAX + 8];
        command_user_name(p->uid, user, sizeof user);
        if (c.json) {
            json_object(&c, NULL);
            json_int(&c, "pid", p->pid);
            json_int(&c, "parent", p->parent_pid);
            json_string(&c, "user", user);
            json_string(&c, "name", p->name);
            json_string(&c, "state", state_word(p));
            if (p->state != PROCESS_ENTRY_RUNNING)
                json_int(&c, "exit_code", p->exit_code);
            json_uint(&c, "memory_bytes", p->memory_bytes);
            json_uint(&c, "handles", p->handles);
            json_uint(&c, "threads", p->threads);
            json_uint(&c, "cpu_ms", p->cpu_time_ms);
            json_uint(&c, "started_ms", p->start_ms);
            json_bool(&c, "service", p->flags & PROCESS_ENTRY_SERVICE);
            json_bool(&c, "foreground", p->flags & PROCESS_ENTRY_FOREGROUND);
            json_bool(&c, "system", p->flags & PROCESS_ENTRY_SYSTEM);
            json_end_object(&c);
            continue;
        }
        char parent[16];
        if (p->parent_pid == 0)
            strlcpy(parent, "kernel", sizeof parent);
        else
            snprintf(parent, sizeof parent, "%ld", (long)p->parent_pid);
        command_print(&c, "%4ld  %6s  %-8s %-16s %-9s %6lu KiB  %7u  %8lu%s%s\n",
                      (long)p->pid, parent, user, p->name, state_word(p),
                      (unsigned long)(p->memory_bytes / 1024), p->threads,
                      (unsigned long)p->cpu_time_ms,
                      (p->flags & PROCESS_ENTRY_SERVICE) ? "  [service]" : "",
                      (p->flags & PROCESS_ENTRY_FOREGROUND) ? "  [fg]" : "");
    }
    if (c.json)
        json_end_array(&c);
    free(list);
}

static const char *thread_state(uint8_t state)
{
    switch (state) {
    case KERNEL_THREAD_READY:    return "ready";
    case KERNEL_THREAD_RUNNING:  return "running";
    case KERNEL_THREAD_WAITING:  return "waiting";
    default:                     return "other";
    }
}

static void show_kernel_threads(void)
{
    struct kernel_thread_entry *list = malloc(KTHREADS_MAX * sizeof *list);
    if (list == NULL) {
        command_error(&c, -ENOMEM, "out of memory");
        return;
    }
    long total = kernel_threads(list, KTHREADS_MAX);
    long n = total > KTHREADS_MAX ? KTHREADS_MAX : total;
    if (n < 0) {
        command_error(&c, (int)n, "can't list the kernel's threads: %s", error_name((int)n));
        free(list);
        return;
    }
    if (c.json)
        json_array(&c, "kernel_threads");
    else
        command_print(&c, "\n  ID  %-20s %-8s %3s %10s\n", "KERNEL THREAD", "STATE", "ON",
                      "CPU (ms)");
    for (long i = 0; i < n; i++) {
        const struct kernel_thread_entry *t = &list[i];
        if (c.json) {
            json_object(&c, NULL);
            json_uint(&c, "id", t->id);
            json_string(&c, "name", t->name);
            json_string(&c, "state", thread_state(t->state));
            json_int(&c, "cpu", t->cpu);
            json_uint(&c, "cpu_ms", t->cpu_ns / 1000000);
            json_end_object(&c);
            continue;
        }
        char on[8] = "-";
        if (t->cpu >= 0)
            snprintf(on, sizeof on, "%d", t->cpu);
        command_print(&c, "%4lu  %-20s %-8s %3s %10lu\n", (unsigned long)t->id, t->name,
                      thread_state(t->state), on, (unsigned long)(t->cpu_ns / 1000000));
    }
    if (c.json) {
        json_end_array(&c);
        json_int(&c, "kernel_threads_total", total);
    } else if (total > n) {
        command_print(&c, "  ... and %ld more\n", total - n);
    }
    free(list);
}

static int selftest(void)
{
    int failures = 0;
    static char out[32768];
    const char *plain[] = { "ps" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, " PID  PARENT") &&
                            command_contains(out, " ps "), "lists the programs, itself too");
    COMMAND_CHECK(failures, command_contains(out, " threads, "), "the summary line");
    const char *k[] = { "ps", "-k", "--json" };
    COMMAND_CHECK(failures, command_run_capture(k, 3, out, sizeof out) == 0 &&
                            command_contains(out, "\"programs\":[{\"pid\":") &&
                            command_contains(out, "\"kernel_threads\":[") &&
                            command_contains(out, "\"ok\":true}"), "--json with -k");
    printf("ps selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    unsigned flags = 0;
    for (int i = 1; i < argc; i++)
        if (!command_flags(argv[i], "k", &flags))
            return command_usage(&c, "no option %s", argv[i]);
    show_programs();
    if (flags & 1)
        show_kernel_threads();
    struct sched_summary s;
    if (stats_sched(&s) == 0) {
        if (c.json) {
            json_object(&c, "summary");
            json_uint(&c, "threads", s.threads);
            json_uint(&c, "context_switches", s.context_switches);
            json_uint(&c, "processors", s.cpus);
            json_end_object(&c);
        } else {
            command_print(&c, "%lu threads, %lu context switches, %u processor(s)\n",
                          (unsigned long)s.threads, (unsigned long)s.context_switches, s.cpus);
        }
    }
    return command_end(&c);
}
