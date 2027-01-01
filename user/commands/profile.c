/*
 * profile - where the processors spend their time (G8d stage 4: the kernel
 * shell's `profile`, as a program; abi/stats.h STATS_PROFILE, the
 * sampling profiler in sched/profile.h). Root only.
 *
 *   profile [SECONDS]   sample for SECONDS (1-60, 5 if not said), then
 *                       the top kernel functions and programs
 *
 * A function that shows in 30% of the samples took about 30% of the time.
 * The program waits in the kernel while it samples.
 */
#include "command.h"

static struct command c = {
    .name = "profile",
    .group = HELP_GROUP_SYSTEM,
    .usage = "profile [SECONDS]",
    .about = "Samples where the processors spend their time for SECONDS (1 to 60, 5 if not "
             "said) and shows the top kernel functions and programs.",
    .options = COMMAND_JSON,
};

static int selftest(void)
{
    int failures = 0;
    char out[8192];
    const char *one[] = { "profile", "1" };
    int r = command_run_capture(one, 2, out, sizeof out);
    COMMAND_CHECK(failures, (r == 0 && command_contains(out, "samples in") &&
                             command_contains(out, "Kernel functions")) ||
                            (r == 1 && command_contains(out, "only root")),
                  "a profile of one second");
    const char *json[] = { "profile", "--json", "1" };
    r = command_run_capture(json, 3, out, sizeof out);
    COMMAND_CHECK(failures, (r == 0 && command_contains(out, "\"kernel_top\":[")) ||
                            (r == 1 && command_contains(out, "only root")),
                  "as JSON");
    const char *zero[] = { "profile", "0" };
    COMMAND_CHECK(failures, command_run_capture(zero, 2, out, sizeof out) == 2, "0 seconds");
    const char *long_one[] = { "profile", "61" };
    COMMAND_CHECK(failures, command_run_capture(long_one, 2, out, sizeof out) == 2, "61 seconds");
    const char *word[] = { "profile", "five" };
    COMMAND_CHECK(failures, command_run_capture(word, 2, out, sizeof out) == 2, "not a number");
    printf("profile selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

static unsigned tenths(uint64_t part, uint64_t whole)
{
    return whole == 0 ? 0 : (unsigned)((part * 1000 + whole / 2) / whole);
}

static void list(const char *key, const char *title, const struct stats_profile_entry *e,
                 uint32_t count, uint64_t whole)
{
    if (c.json) {
        json_array(&c, key);
        for (uint32_t i = 0; i < count; i++) {
            json_object(&c, NULL);
            json_string(&c, "name", e[i].name);
            json_uint(&c, "samples", e[i].samples);
            json_end_object(&c);
        }
        json_end_array(&c);
        return;
    }
    command_print(&c, "%s\n", title);
    if (count == 0)
        command_print(&c, "    (none)\n");
    for (uint32_t i = 0; i < count; i++) {
        unsigned p = tenths(e[i].samples, whole);
        command_print(&c, "  %3u.%u%%  %6llu  %s\n", p / 10, p % 10,
                      (unsigned long long)e[i].samples, e[i].name);
    }
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    uint64_t seconds = 5;
    if (argc > 2)
        return command_usage(&c, "one number of seconds at most");
    if (argc == 2) {
        seconds = 0;
        for (const char *p = argv[1]; *p != '\0'; p++) {
            if (*p < '0' || *p > '9' || seconds > STATS_PROFILE_SECONDS_MAX)
                return command_usage(&c, "SECONDS is 1 to %d", STATS_PROFILE_SECONDS_MAX);
            seconds = seconds * 10 + (uint64_t)(*p - '0');
        }
        if (argv[1][0] == '\0' || seconds == 0 || seconds > STATS_PROFILE_SECONDS_MAX)
            return command_usage(&c, "SECONDS is 1 to %d", STATS_PROFILE_SECONDS_MAX);
    }
    if (!c.json) {
        command_print(&c, "Sampling for %llu second(s)...\n", (unsigned long long)seconds);
        command_flush(&c);
    }
    struct stats_profile *p = malloc(sizeof *p);
    if (p == NULL) {
        command_error(&c, -ENOMEM, "out of memory");
        return command_end(&c);
    }
    int err = stats_profile(seconds, p);
    if (err == -EPERM)
        command_error(&c, err, "only root can profile the machine ('sudo profile')");
    else if (err == -EACCES)
        command_error(&c, err, "refused: an agent doesn't profile the machine (docs/AGENTS.md)");
    else if (err == -EBUSY)
        command_error(&c, err, "another profile is running");
    else if (err < 0)
        command_error(&c, err, "can't profile");
    if (err < 0) {
        free(p);
        return command_end(&c);
    }
    uint32_t kc = p->kernel_count < STATS_PROFILE_TOP ? p->kernel_count : STATS_PROFILE_TOP;
    uint32_t uc = p->user_count < STATS_PROFILE_TOP ? p->user_count : STATS_PROFILE_TOP;
    if (c.json) {
        json_uint(&c, "samples", p->samples);
        json_uint(&c, "ms", p->ms);
        json_uint(&c, "cpus", p->cpus);
        json_uint(&c, "idle", p->idle);
        json_uint(&c, "kernel", p->kernel);
        json_uint(&c, "programs", p->user);
        json_bool(&c, "dropped", p->dropped != 0);
    } else {
        unsigned idle = tenths(p->idle, p->samples), kern = tenths(p->kernel, p->samples);
        unsigned user = tenths(p->user, p->samples);
        command_print(&c, "%llu samples in %llu ms on %u processor(s)%s\n",
                      (unsigned long long)p->samples, (unsigned long long)p->ms, p->cpus,
                      p->dropped ? " (some dropped: too many)" : "");
        command_print(&c, "  idle %u.%u%%, kernel %u.%u%%, programs %u.%u%%\n", idle / 10,
                      idle % 10, kern / 10, kern % 10, user / 10, user % 10);
    }
    list("kernel_top", "Kernel functions (of all samples):", p->kernel_top, kc, p->samples);
    list("program_top", "Programs (of all samples):", p->user_top, uc, p->samples);
    free(p);
    return command_end(&c);
}
