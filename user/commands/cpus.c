/*
 * cpus - the processors, and how busy each has been (G8d: the kernel
 * shell's `cpus`, as a program; SYS_CPU_STATS).
 *
 *   cpus          each processor: its interrupt controller id, how busy
 *                 it was over the last half second and since it started
 *
 * The kernel shell's 'cpus tlb' and 'cpus locks' read the kernel's own
 * counters; a program can't yet (G8d stage 4: the diagnostics call), so
 * until then they are typed in the kernel's console, and this says so.
 */
#include "command.h"
#include "lib/errno.h"

#define SAMPLE_MS 500

static struct command c = {
    .name = "cpus",
    .usage = "cpus",
    .about = "Lists the processors and how busy each one is (measured over half a\n"
             "second) and has been since it started.",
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
    const char *tlb[] = { "cpus", "tlb" };
    COMMAND_CHECK(failures, command_run_capture(tlb, 2, out, sizeof out) == 1 &&
                            command_contains(out, "kernel's console"), "tlb: said where it is");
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
    if (argc == 2 && (strcmp(argv[1], "tlb") == 0 || strcmp(argv[1], "locks") == 0)) {
        command_error(&c, -ENOSYS, "'cpus %s' reads the kernel's own counters, which a "
                      "program can't read yet: type it in the kernel's console", argv[1]);
        return command_end(&c);
    }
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
