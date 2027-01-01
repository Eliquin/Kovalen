/*
 * cpus - the processors, and how busy each has been (G8d: the kernel
 * shell's `cpus`, as a program; SYS_CPU_STATS).
 *
 *   cpus          each processor: its interrupt controller id, how busy
 *                 it was over the last half second and since it started
 *
 *   cpus tlb      root: the TLB invalidations by cause and caller
 *   cpus locks    root: how often the kernel's locks were contended
 *                 (both STATS_REPORT: the kernel's own text, for a person
 *                 chasing a problem; --json gives it as one string)
 */
#include "command.h"
#include "lib/errno.h"
#include "abi/stats.h"

#define SAMPLE_MS 500

static struct command c = {
    .name = "cpus",
    .group = HELP_GROUP_HARDWARE,
    .usage = "cpus [tlb | locks]",
    .about = "Lists the processors and how busy each one is (measured over half a\n"
             "second) and has been since it started. Root: 'tlb' the TLB invalidations,\n"
             "'locks' how often the kernel's locks were contended.",
    .options = COMMAND_JSON,
};

static struct cpu_stats before[CPU_STATS_MAX], after[CPU_STATS_MAX];

static unsigned percent(uint64_t idle, uint64_t total)
{
    if (total == 0)
        return 0;
    if (idle > total)
        idle = total;
    return (unsigned)((total - idle) * 100 / total);
}

/* `cpus tlb` and `cpus locks`: the kernel's own text (abi/stats.h). */
static int report(const char *word, uint32_t which)
{
    static char text[STATS_REPORT_MAX];
    long n = stats_report(which, text);
    if (n == -EPERM || n == -EACCES) {
        command_error(&c, (int)n, n == -EPERM ? "only root may read the kernel's %s counters "
                      "('sudo cpus %s')" : "an agent may not read the kernel's %s counters%s",
                      word, n == -EPERM ? word : "");
        return command_end(&c);
    }
    if (n < 0 && n != -ERANGE) {
        command_error(&c, (int)n, "can't read the kernel's %s counters: %s", word,
                      error_name((int)n));
        return command_end(&c);
    }
    text[STATS_REPORT_MAX - 1] = '\0';
    if (c.json) {
        json_string(&c, "report", text);
        json_bool(&c, "cut", n == -ERANGE);
    } else {
        command_print_text(&c, text);     /* the kernel's lines, as laid out */
        if (n == -ERANGE)
            command_print(&c, "(cut: the report is longer than %u bytes)\n", STATS_REPORT_MAX);
    }
    return command_end(&c);
}

static int selftest(void)
{
    int failures = 0;
    char out[8192];
    COMMAND_CHECK(failures, percent(25, 100) == 75 && percent(0, 0) == 0 &&
                            percent(200, 100) == 0, "the busy share");
    const char *plain[] = { "cpus" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, " CPU  APIC") &&
                            command_contains(out, "processor"), "the table");
    const char *json[] = { "cpus", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"processors\":[{\"index\":0,"), "--json");
    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;
    const char *tlb[] = { "cpus", "tlb" };
    int r = command_run_capture(tlb, 2, out, sizeof out);
    COMMAND_CHECK(failures, root ? r == 0 && command_contains(out, "TLB invalidations")
                                 : r == 1 && command_contains(out, "only root"),
                  "tlb: the report (root), or refused");
    const char *locks[] = { "cpus", "--json", "locks" };
    r = command_run_capture(locks, 3, out, sizeof out);
    COMMAND_CHECK(failures, root ? r == 0 && command_contains(out, "\"report\":\"")
                                 : r == 1, "locks --json");
    printf("cpus selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc == 2 && (strcmp(argv[1], "tlb") == 0 || strcmp(argv[1], "locks") == 0))
        return report(argv[1], strcmp(argv[1], "tlb") == 0 ? STATS_REPORT_TLB
                                                           : STATS_REPORT_LOCKS);
    if (argc > 1)
        return command_usage(&c, "no option %s", argv[1]);
    long n = cpu_stats(before, CPU_STATS_MAX);
    if (n <= 0) {
        command_error(&c, n < 0 ? (int)n : -EIO, "the kernel did not count the processors");
        return command_end(&c);
    }
    sleep_ms(SAMPLE_MS);
    long m = cpu_stats(after, CPU_STATS_MAX);
    if (m < n)
        n = m < 0 ? 0 : m;
    if (c.json)
        json_array(&c, "processors");
    else
        command_print(&c, " CPU  APIC  NOW  SINCE START\n");
    for (long i = 0; i < n; i++) {
        unsigned now = percent(after[i].idle_ticks - before[i].idle_ticks,
                               after[i].total_ticks - before[i].total_ticks);
        unsigned all = percent(after[i].idle_ticks, after[i].total_ticks);
        if (c.json) {
            json_object(&c, NULL);
            json_uint(&c, "index", after[i].index);
            json_uint(&c, "apic_id", after[i].apic_id);
            json_uint(&c, "busy_percent", now);
            json_uint(&c, "busy_percent_since_start", all);
            json_end_object(&c);
        } else {
            command_print(&c, "%4u  %4u  %3u%%  %3u%%\n", after[i].index, after[i].apic_id,
                          now, all);
        }
    }
    if (c.json)
        json_end_array(&c);
    else if (n == 1)
        command_print(&c, "One processor schedules threads.\n");
    else
        command_print(&c, "%ld processors share one run queue; device interrupts go to "
                      "processor 0.\n", n);
    return command_end(&c);
}
