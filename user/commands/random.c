/*
 * random - the random generator: ready or not, where its randomness came
 * from, and the health of each source (G8d: the kernel shell's `random`,
 * as a program; HWINFO_RANDOM, which anyone may read).
 */
#include "command.h"
#include "lib/errno.h"
#include "abi/hwinfo.h"

static struct command c = {
    .name = "random",
    .group = HELP_GROUP_SECURITY,
    .usage = "random",
    .about = "Shows whether the random generator is ready (keys and secure connections\n"
             "wait for it), where its randomness came from, and each source's health.",
    .options = COMMAND_JSON,
};

static struct hwinfo_random st;

static const char *const seed_states[HWINFO_RANDOM_SEED_STATES] = {
    "no system volume (yet)", "none saved (a first start)", "fresh: mixed in and counted",
    "mixed in, not counted: the last start ended without a save",
    "mixed in, not counted: written on another computer",
    "mixed in, not counted: read before", "mixed in, not counted: could not be replaced",
    "damaged: refused and replaced", "the disk would not read it",
    "none: the system volume takes no writes",
};

static const char *const verdicts[HWINFO_RANDOM_VERDICTS] = {
    "earned", "first", "same", "stuck", "too regular", "unhealthy", "over the cap", "other",
};

static int selftest(void)
{
    int failures = 0;
    char out[4096];
    const char *plain[] = { "random" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "Random generator: ") &&
                            command_contains(out, "Saved seed: "), "the lines");
    const char *json[] = { "random", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"ready\":") &&
                            command_contains(out, "\"sources\":["), "--json");
    printf("random selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc > 1)
        return command_usage(&c, "random takes no arguments");
    long err = hwinfo(HWINFO_RANDOM, &st, sizeof st, 0);
    if (err < 0) {
        command_error(&c, (int)err, "the kernel did not say: %s", error_name((int)err));
        return command_end(&c);
    }
    bool ready = st.flags & HWINFO_RANDOM_READY;
    const char *cpu = st.cpu_source == HWINFO_RANDOM_CPU_RDSEED ? "RDSEED"
                    : st.cpu_source == HWINFO_RANDOM_CPU_RDRAND ? "RDRAND" : "none";
    const char *seed = st.seed_state < HWINFO_RANDOM_SEED_STATES ? seed_states[st.seed_state]
                                                                 : "unknown";
    uint32_t sources = st.source_count < HWINFO_RANDOM_SOURCES_MAX ? st.source_count
                                                                   : HWINFO_RANDOM_SOURCES_MAX;
    if (c.json) {
        json_bool(&c, "ready", ready);
        json_uint(&c, "credited_bits", st.credited_bits);
        json_uint(&c, "ready_bits", st.ready_bits);
        json_uint(&c, "reseeds", st.reseeds);
        json_string(&c, "cpu_source", cpu);
        json_bool(&c, "cpu_counted", st.flags & HWINFO_RANDOM_CPU_COUNTED);
        json_bool(&c, "cpu_broken", st.flags & HWINFO_RANDOM_CPU_BROKEN);
        json_uint(&c, "cpu_bits", st.cpu_bits);
        json_uint(&c, "jitter_bits", st.jitter_bits);
        json_uint(&c, "input_bits", st.input_bits);
        json_uint(&c, "seed_bits", st.seed_bits);
        json_string(&c, "seed", seed);
        json_uint(&c, "seed_saves", st.seed_saves);
        json_uint(&c, "folds", st.folds);
        json_array(&c, "sources");
        for (uint32_t i = 0; i < sources; i++) {
            const struct hwinfo_random_source *s = &st.sources[i];
            json_object(&c, NULL);
            json_string(&c, "name", s->name);
            json_uint(&c, "events", s->events);
            json_uint(&c, "earned_eighths", s->earned_eighths);
            json_bool(&c, "healthy", s->health == HWINFO_RANDOM_HEALTH_GOOD);
            json_uint(&c, "health_failures", s->health_failures);
            json_end_object(&c);
        }
        json_end_array(&c);
        return command_end(&c);
    }
    command_print(&c, "Random generator: %s, %u of %u bits of entropy credited, %lu reseeds\n",
                  ready ? "READY" : "NOT READY (keys and secure connections wait)",
                  st.credited_bits, st.ready_bits, (unsigned long)st.reseeds);
    command_print(&c, "  CPU (%s): %u bits%s%s\n", cpu, st.cpu_bits,
                  (st.flags & HWINFO_RANDOM_CPU_UNTRUSTED) ? " (random.trust_cpu=off: not "
                                                             "counted)" : "",
                  (st.flags & HWINFO_RANDOM_CPU_BROKEN) ? "; BROKEN: a value repeated, never "
                                                          "used again" : "");
    command_print(&c, "  Timing jitter at boot: %u bits%s\n", st.jitter_bits,
                  (st.flags & HWINFO_RANDOM_JITTER_UNTRUSTED)
                      ? " (random.trust_jitter=off: not counted)" : "");
    command_print(&c, "  Saved seed: %s; %u saved since the start%s; %u bits from it\n", seed,
                  st.seed_saves, st.seed_error < 0 ? " (the last save failed)" : "",
                  st.seed_bits);
    command_print(&c, "  Folded in at a person's request: %lu time(s)\n",
                  (unsigned long)st.folds);
    command_print(&c, "  Input events: %u bits earned; every event is mixed in, credit only "
                  "where earned:\n", st.input_bits);
    for (uint32_t i = 0; i < sources; i++) {
        const struct hwinfo_random_source *s = &st.sources[i];
        command_print(&c, "    %-8s %lu events, %lu.%03lu bits earned; health %s (%lu "
                      "failures)\n", s->name, (unsigned long)s->events,
                      (unsigned long)(s->earned_eighths / 8),
                      (unsigned long)(s->earned_eighths % 8 * 125),
                      s->health == HWINFO_RANDOM_HEALTH_GOOD ? "good"
                                                             : "FAILED, earning nothing",
                      (unsigned long)s->health_failures);
        if (s->events == 0)
            continue;
        command_print(&c, "             ");
        bool first = true;
        for (int v = 0; v < HWINFO_RANDOM_VERDICTS; v++) {
            if (s->verdicts[v] == 0)
                continue;
            command_print(&c, "%s%s %lu", first ? "" : ", ", verdicts[v],
                          (unsigned long)s->verdicts[v]);
            first = false;
        }
        command_print(&c, "\n");
    }
    return command_end(&c);
}
