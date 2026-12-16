/*
 * random_cmds.c - see random_cmds.h.
 */
#include "shell/random_cmds.h"
#include "lib/random.h"
#include "lib/entropy_health.h"
#include "lib/kprintf.h"

void cmd_random(const char *args)
{
    if (args != NULL && args[0] != '\0') {
        kprintf("Usage: random   (the random generator: ready or not, and its sources)\n");
        return;
    }
    struct random_stats st;
    random_get_stats(&st);
    kprintf("Random generator: %s, %u bits of entropy credited since boot, %lu reseeds\n",
            st.ready ? "READY" : "NOT READY (keys and SOCKET_RANDOM wait)",
            st.credited_bits, st.reseeds);
    kprintf("  CPU (RDSEED/RDRAND): %lu words counted, %lu failed reads, %lu all-0/all-1 "
            "(not counted)%s\n", st.cpu_words, st.cpu_failures, st.cpu_suspect,
            st.cpu_broken ? "; BROKEN: a value repeated, never used again" : "");
    kprintf("  Timing jitter at boot: %lu run(s), %lu bits, %lu samples refused by the "
            "health tests\n", st.jitter_runs, st.jitter_bits, st.jitter_unhealthy);
    kprintf("  Input events: %lu in all, every one mixed in; credit only where earned:\n",
            st.events);
    for (int i = 0; i < RANDOM_SOURCES; i++) {
        const struct random_source_stats *s = &st.sources[i];
        kprintf("    %-8s %lu events, %lu.%03lu bits earned; health %s (repetition %lu, "
                "proportion %lu failures)\n",
                random_source_name((enum random_source)i), s->samples,
                s->credited_eighths / 8, (s->credited_eighths % 8) * 125,
                s->unhealthy ? "FAILED, earning nothing" : "good",
                s->rct_failures, s->apt_failures);
        if (s->samples == 0)
            continue;
        kprintf("             ");
        bool first = true;
        for (int v = 0; v < ENTROPY_VERDICTS; v++) {
            if (s->verdicts[v] == 0)
                continue;
            kprintf("%s%s %lu", first ? "" : ", ",
                    entropy_verdict_name((enum entropy_verdict)v), s->verdicts[v]);
            first = false;
        }
        kprintf("\n");
    }
}
