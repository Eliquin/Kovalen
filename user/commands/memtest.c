/*
 * memtest - a test of the RAM that is free right now (G8d stage 4: the
 * kernel shell's `memtest`, as a program; STATS_MEMTEST).
 *
 *   memtest [MB] [PASSES]   test MB of the free RAM (all it can spare if
 *                           left out), PASSES times (1-100, 1)
 *
 * Root only. Each pass runs the five patterns (mm/memtest.h); each pattern
 * is one call, in which the kernel takes the spare RAM, writes the pattern
 * into all of it before reading any back, and gives it back. Ctrl+C stops
 * the step in progress (the kernel gives the RAM back) and ends the test.
 * The memory the kernel and the running programs use is not tested - boot
 * a memory tester from a stick for that.
 */
#include "command.h"
#include "lib/errno.h"

#define PASSES_MAX 100

static struct command c = {
    .name = "memtest",
    .group = HELP_GROUP_HARDWARE,
    .usage = "memtest [MB] [PASSES]",
    .about = "Tests MB of the free RAM (all it can spare if left out), PASSES times\n"
             "(1-100, 1): five patterns written and read back. Ctrl+C stops. Root only.",
    .options = COMMAND_JSON,
};

static const char *const pattern_names[STATS_MEMTEST_PATTERNS] = {
    "own address", "checkerboard", "checkerboard inverted", "walking ones", "random",
};

static volatile bool interrupted;

static void on_interrupt(int signal, struct signal_info *info, struct signal_context *context)
{
    (void)signal;
    (void)info;
    (void)context;
    interrupted = true;
}

static bool parse_count(const char *word, uint64_t max, uint64_t *out)
{
    uint64_t n = 0;
    if (*word == '\0')
        return false;
    for (; *word != '\0'; word++) {
        if (*word < '0' || *word > '9')
            return false;
        n = n * 10 + (uint64_t)(*word - '0');
        if (n > max)
            return false;
    }
    *out = n;
    return n > 0;
}

static int selftest(void)
{
    int failures = 0;
    char out[8192];
    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;
    const char *small[] = { "memtest", "8" };
    int r = command_run_capture(small, 2, out, sizeof out);
    COMMAND_CHECK(failures, root ? r == 0 && command_contains(out, "walking ones") &&
                                       command_contains(out, "memtest: no errors in 8 MiB")
                                 : r == 1 && command_contains(out, "only root"),
                  "8 MiB, one pass (root), or refused");
    if (root) {
        const char *json[] = { "memtest", "--json", "4", "2" };
        COMMAND_CHECK(failures, command_run_capture(json, 4, out, sizeof out) == 0 &&
                                command_contains(out, "\"tested_mib\":4") &&
                                command_contains(out, "\"steps\":10") &&
                                command_contains(out, "\"wrong\":0"),
                      "--json, two passes");
    }
    const char *zero[] = { "memtest", "0" };
    COMMAND_CHECK(failures, command_run_capture(zero, 2, out, sizeof out) == 2, "0 MB: usage");
    const char *many[] = { "memtest", "8", "101" };
    COMMAND_CHECK(failures, command_run_capture(many, 3, out, sizeof out) == 2,
                  "101 passes: usage");
    printf("memtest selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    uint64_t mib = 0, passes = 1;
    if (argc > 3 || (argc >= 2 && !parse_count(argv[1], 1ull << 30, &mib)) ||
        (argc == 3 && !parse_count(argv[2], PASSES_MAX, &passes)))
        return command_usage(&c, "MB is a number above 0, PASSES 1-%d", PASSES_MAX);
    /* Ctrl+C: the kernel ends the step in progress (-EINTR), and we stop. */
    if (signal_handle(SIGINT, on_interrupt, 0) < 0) {
        command_error(&c, -EIO, "can't take Ctrl+C");
        return command_end(&c);
    }
    static struct stats_memtest step;
    uint64_t seed = uptime_ns() * 0x9E3779B97F4A7C15ull;
    uint64_t wrong = 0, tested = 0, steps = 0, started = uptime_ms(), shown = 0;
    bool stopped = false, told = false;
    if (c.json)
        json_array(&c, "bad");
    for (uint64_t pass = 1; pass <= passes && !stopped; pass++) {
        for (uint32_t pattern = 0; pattern < STATS_MEMTEST_PATTERNS && !stopped; pattern++) {
            memset(&step, 0, sizeof step);
            step.mib = mib;
            step.pattern = pattern;
            step.seed = seed;
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            int err = stats_memtest(&step);
            if (err == -EPERM || err == -EACCES) {
                command_error(&c, err, err == -EPERM ? "only root tests the memory ('sudo "
                              "memtest')" : "an agent may not test the memory");
                return command_end(&c);
            }
            if (err == -ENOMEM) {
                command_error(&c, err, "too little free memory to test (%llu MiB free, %llu "
                              "MiB kept for the system)", (unsigned long long)step.free_mib,
                              (unsigned long long)step.kept_mib);
                return command_end(&c);
            }
            if (err == -EBUSY) {
                command_error(&c, err, "another memory test is running");
                return command_end(&c);
            }
            if (err < 0 && err != -EINTR) {
                command_error(&c, err, "the test step failed: %s", error_name(err));
                return command_end(&c);
            }
            if (!told) {
                told = true;
                if (mib != 0 && step.tested_mib < mib && !c.json)
                    command_print(&c, "memtest: only %llu MiB can be spared (%llu MiB free, "
                                  "%llu MiB kept for the system); testing that\n",
                                  (unsigned long long)step.tested_mib,
                                  (unsigned long long)step.free_mib,
                                  (unsigned long long)step.kept_mib);
                if (!c.json)
                    command_print(&c, "memtest: testing %llu MiB of free RAM, %llu pass%s of "
                                  "%u patterns (Ctrl+C stops)\n",
                                  (unsigned long long)step.tested_mib,
                                  (unsigned long long)passes, passes == 1 ? "" : "es",
                                  STATS_MEMTEST_PATTERNS);
            }
            tested = step.tested_mib;
            stopped = err == -EINTR || interrupted;
            if (err == 0)
                steps++;
            wrong += step.wrong;
            uint32_t bad = step.bad_count <= STATS_MEMTEST_BAD_MAX ? step.bad_count
                                                                   : STATS_MEMTEST_BAD_MAX;
            for (uint32_t i = 0; i < bad; i++, shown++) {
                const struct stats_memtest_bad *b = &step.bad[i];
                if (c.json) {
                    json_object(&c, NULL);
                    json_uint(&c, "phys", b->phys);
                    json_uint(&c, "expected", b->expected);
                    json_uint(&c, "actual", b->actual);
                    json_uint(&c, "more_in_block", b->more);
                    json_string(&c, "pattern", pattern_names[pattern]);
                    json_end_object(&c);
                } else if (shown < 20) {
                    command_print(&c, "    BAD at %#llx: wrote %016llx, read %016llx (bits "
                                  "%016llx)%s\n", (unsigned long long)b->phys,
                                  (unsigned long long)b->expected,
                                  (unsigned long long)b->actual,
                                  (unsigned long long)(b->expected ^ b->actual),
                                  b->more > 0 ? " and more in the same block" : "");
                }
            }
            if (!c.json) {
                command_print(&c, "  pass %llu/%llu: %-22s", (unsigned long long)pass,
                              (unsigned long long)passes, pattern_names[pattern]);
                if (stopped)
                    command_print(&c, " stopped\n");
                else if (step.wrong == 0)
                    command_print(&c, " ok\n");
                else
                    command_print(&c, " %llu wrong word%s\n", (unsigned long long)step.wrong,
                                  step.wrong == 1 ? "" : "s");
                command_flush(&c);
            }
        }
    }
    uint64_t seconds = (uptime_ms() - started) / 1000;
    if (c.json) {
        json_end_array(&c);
        json_uint(&c, "tested_mib", tested);
        json_uint(&c, "steps", steps);
        json_uint(&c, "wrong", wrong);
        json_bool(&c, "stopped", stopped);
        json_uint(&c, "seconds", seconds);
    } else if (wrong == 0) {
        command_print(&c, "memtest: no errors in %llu MiB (%llu s)%s\n",
                      (unsigned long long)tested, (unsigned long long)seconds,
                      stopped ? " - stopped before the end" : "");
    } else {
        command_print(&c, "memtest: %llu WRONG WORD%s - this RAM is faulty. Copy what matters "
                      "off the computer, then have the memory checked or replaced.\n",
                      (unsigned long long)wrong, wrong == 1 ? "" : "S");
    }
    int end = command_end(&c);
    return end != 0 ? end : wrong != 0 ? 1 : 0;
}
