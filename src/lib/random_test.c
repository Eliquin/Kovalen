/*
 * random_test.c - the kernel's random generator (lib/random.h): seeded
 * at boot, the health checks on its sources, the two ways to ask, and
 * output that is at least not obviously wrong (the statistics can't
 * prove randomness; they catch a generator that is broken).
 */
#include "test/ktest.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/bits.h"
#include "lib/errno.h"
#include "sched/thread.h"
#include "lib/kprintf.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "arch/x86_64/cpu.h"

KTEST(random_is_seeded_at_boot)
{
    struct random_stats st;
    random_get_stats(&st);
    KCHECK(st.ready);
    KCHECK(random_ready());
    KCHECK(st.credited_bits >= 256);
    KCHECK(st.reseeds >= 1);
    KCHECK(!st.cpu_broken);
    /* Seeded from somewhere real: the CPU's source or the jitter. */
    KCHECK(st.cpu_words > 0 || st.jitter_bits >= 256);
}

KTEST(random_source_health_checks)
{
    /* Timing deltas: a repeat or a constant step carries nothing. */
    KCHECK(!random_jitter_sample_ok(0, 5, 3));
    KCHECK(!random_jitter_sample_ok(7, 7, 3));
    KCHECK(!random_jitter_sample_ok(9, 7, 5));     /* +2, +2: a counter */
    KCHECK(random_jitter_sample_ok(10, 7, 5));
    KCHECK(random_jitter_sample_ok(3, 7, 5));
    KCHECK(!random_jitter_sample_ok(120, 124, 120));   /* period two */
    /* The CPU's words: the same value twice in a row is a broken source. */
    KCHECK(random_cpu_value_repeats(0x1234, 0x1234));
    KCHECK(!random_cpu_value_repeats(0x1234, 0x1235));
    /* All zeros or all ones: what a failing RDRAND gives with the carry
     * set - mixed in, never counted. */
    KCHECK(random_cpu_value_suspect(0));
    KCHECK(random_cpu_value_suspect(UINT64_MAX));
    KCHECK(!random_cpu_value_suspect(0x8000000000000000ull));
    KCHECK(!random_cpu_value_suspect(1));
}

static uint64_t pointer_eighths(void)
{
    struct random_stats st;
    random_get_stats(&st);
    return st.sources[RANDOM_SOURCE_POINTER].credited_eighths;
}

/* The review's point (owner, 16 December 2026): events no longer earn
 * credit by their number. A machine sending distinct events as fast as it
 * can - here a tight loop, as a scripted device's reports through the
 * real path - earns next to nothing, and never more than the source's
 * cap; the same value over and over earns nothing at all; events spaced
 * irregularly, as a person's, do earn. Every one is still mixed in. */
KTEST(random_events_earn_credit_only_when_irregular)
{
    struct random_stats before, after;
    random_get_stats(&before);
    uint64_t t0 = timer_uptime_ms();
    for (uint32_t i = 0; i < 20000; i++)
        random_note_event(RANDOM_SOURCE_POINTER, 0x5000000000ull + i);
    uint64_t burst_ms = timer_uptime_ms() - t0;
    random_get_stats(&after);
    const struct random_source_stats *b = &before.sources[RANDOM_SOURCE_POINTER];
    const struct random_source_stats *a = &after.sources[RANDOM_SOURCE_POINTER];
    uint64_t earned = a->credited_eighths - b->credited_eighths;
    uint64_t refused = (a->verdicts[ENTROPY_STUCK] - b->verdicts[ENTROPY_STUCK]) +
                       (a->verdicts[ENTROPY_REGULAR] - b->verdicts[ENTROPY_REGULAR]) +
                       (a->verdicts[ENTROPY_UNHEALTHY] - b->verdicts[ENTROPY_UNHEALTHY]) +
                       (a->verdicts[ENTROPY_RATE_CAPPED] - b->verdicts[ENTROPY_RATE_CAPPED]);
    KCHECK_EQ(after.events - before.events, 20000);         /* all mixed in */
    KCHECK_EQ(a->samples - b->samples, 20000);
    /* The cap bounds it whatever the timing: 8 bits a second. */
    KCHECK(earned <= (burst_ms / 1000 + 2) * 8 * 8);
    KCHECK(refused >= 19000);
    kprintf("  burst of 20000 in %lu ms earned %lu/8 bits; refused %lu\n", burst_ms,
               earned, refused);

    /* The same value again and again: nothing (after the first, which
     * differs from the burst's last and may rightly earn). */
    random_note_event(RANDOM_SOURCE_POINTER, 0x77);
    uint64_t e0 = pointer_eighths();
    for (int i = 0; i < 2000; i++)
        random_note_event(RANDOM_SOURCE_POINTER, 0x77);
    KCHECK_EQ(pointer_eighths(), e0);

    /* Irregular, person-like spacing (3-17 ms): most events pass the
     * judge - earned, or held back only by the cap (8 bits a second: in
     * the under-a-second these take, at most 16 events can earn). A new
     * cap period first: the burst above may have used this one's up. */
    thread_sleep_ms(1100);
    uint64_t seed = 0x9E3779B97F4A7C15ull;
    random_get_stats(&before);
    for (int i = 0; i < 40; i++) {
        seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
        thread_sleep_ms(3 + seed % 15);
        random_note_event(RANDOM_SOURCE_POINTER, 0x6000000000ull + (uint64_t)i * 3);
    }
    random_get_stats(&after);
    b = &before.sources[RANDOM_SOURCE_POINTER];
    a = &after.sources[RANDOM_SOURCE_POINTER];
    uint64_t earned_events = a->verdicts[ENTROPY_CREDITED] - b->verdicts[ENTROPY_CREDITED];
    uint64_t capped = a->verdicts[ENTROPY_RATE_CAPPED] - b->verdicts[ENTROPY_RATE_CAPPED];
    kprintf("  40 irregular events: %lu earned, %lu over the cap\n", earned_events, capped);
    KCHECK(earned_events >= 8);
    KCHECK(earned_events + capped >= 30);

    /* A source number from a confused caller: mixed in, judged nowhere. */
    random_get_stats(&before);
    random_note_event(RANDOM_SOURCES, 1);
    random_note_event((enum random_source)1000, 2);
    random_get_stats(&after);
    KCHECK_EQ(after.events - before.events, 2);
    for (int i = 0; i < RANDOM_SOURCES; i++)
        KCHECK_EQ(after.sources[i].samples, before.sources[i].samples);
}

KTEST(random_secure_requests_answer_once_seeded)
{
    uint8_t a[64], b[64];
    memset(a, 0, sizeof a);
    memset(b, 0, sizeof b);
    KCHECK_EQ(random_bytes_secure(a, sizeof a, 0), 0);  /* ready: no wait */
    KCHECK_EQ(random_bytes_secure(b, sizeof b, 0), 0);
    KCHECK(memcmp(a, b, sizeof a) != 0);
    KCHECK_EQ(random_bytes_secure(NULL, 0, 0), 0);      /* a readiness check */
}

KTEST(random_output_looks_random)
{
    static uint8_t buf[65536];
    random_bytes(buf, sizeof buf);
    /* Bits: 524288 of them, half set within 6 standard deviations
     * (sigma = 362): a stuck or biased generator fails, a good one
     * practically never does. */
    uint64_t ones = 0;
    for (size_t i = 0; i < sizeof buf; i += 8) {
        uint64_t w;
        memcpy(&w, buf + i, 8);
        ones += popcount64(w);
    }
    KCHECK(ones > 262144 - 2200 && ones < 262144 + 2200);
    /* Bytes: every value turns up (expected 256 times each). */
    static uint32_t counts[256];
    memset(counts, 0, sizeof counts);
    for (size_t i = 0; i < sizeof buf; i++)
        counts[buf[i]]++;
    for (int v = 0; v < 256; v++)
        KCHECK(counts[v] > 128 && counts[v] < 400);
    /* Two requests of the same size never repeat (fast key erasure: a
     * new key each time), nor does a request repeat inside itself. */
    uint8_t x[32], y[32];
    random_bytes(x, sizeof x);
    random_bytes(y, sizeof y);
    KCHECK(memcmp(x, y, sizeof x) != 0);
    KCHECK(memcmp(buf, buf + 32768, 64) != 0);
    /* Odd sizes and sizes over one chunk come out whole. */
    uint8_t odd[77];
    memset(odd, 0, sizeof odd);
    random_bytes(odd, sizeof odd);
    KCHECK(memcmp(odd + 64, "\0\0\0\0\0\0\0\0\0\0\0\0\0", 13) != 0);
}

/* The outside audit of src/lib: before READY, the generator makes a new
 * key only from a pool holding READY_BITS credited bits, and becomes READY
 * from that one reseed. Credit added up over small reseeds once made it
 * READY (each small reseed's few new bits can be guessed against the
 * output given out between them), and a fold every second emptied the
 * pool so it might never get there. */
static bool no_cpu_word(uint64_t *out)
{
    (void)out;
    return false;                       /* a failed read: nothing credited */
}

KTEST(random_becomes_ready_only_from_one_full_reseed)
{
    /* Everything is recorded first and checked after the restore: a
     * check returns at once, and must never leave the generator not ready
     * with the scripted CPU source in place for the tests after it. */
    struct random_test_saved saved;
    random_test_unready(&saved);
    random_cpu_test_source before = random_set_cpu_test_source(no_cpu_word);
    random_test_fold_unlimited(true);
    struct random_stats s0, s_short, s_full;
    random_get_stats(&s0);
    /* Three counted seeds of 16 bytes: 64 bits each, 192 in all. */
    uint8_t seed[16];
    for (int i = 0; i < 3; i++) {
        memset(seed, 0x30 + i, sizeof seed);
        random_add_seed(seed, sizeof seed, true);
    }
    int fold = random_fold_now();       /* the person asks: still not enough */
    random_get_stats(&s_short);
    /* The fourth makes 256 in the one pool: one reseed, and READY. */
    memset(seed, 0x40, sizeof seed);
    random_add_seed(seed, sizeof seed, true);
    random_get_stats(&s_full);
    random_test_fold_unlimited(false);
    random_set_cpu_test_source(before);
    random_test_restore(&saved);

    KCHECK(random_ready());
    KCHECK_EQ(fold, 0);
    KCHECK(!s_short.ready);
    KCHECK_EQ(s_short.reseeds, s0.reseeds);     /* no key from a short pool */
    KCHECK(s_short.pool_bits >= 192 && s_short.pool_bits < 256);   /* kept: HWINFO shows it */
    KCHECK(s_full.ready);
    KCHECK_EQ(s_full.reseeds, s0.reseeds + 1);
    KCHECK_EQ(s_full.pool_bits, 0);
}

/* K887: random_bytes with no event noted since the last fold skips
 * hashing the event slots again (nothing new to add); one new event and
 * the next call folds them. Interrupts are off on this CPU; the other
 * CPUs' events may still come, so "far fewer folds than calls". */
KTEST(random_bytes_folds_events_only_when_there_are_new_ones)
{
    struct random_stats *before = kmalloc(sizeof *before), *after = kmalloc(sizeof *after);
    KCHECK(before != NULL && after != NULL);
    uint8_t out[32];
    random_bytes(out, sizeof out);
    uint64_t flags = irq_save();
    random_get_stats(before);
    for (int i = 0; i < 1000; i++)
        random_bytes(out, sizeof out);
    random_get_stats(after);
    irq_restore(flags);
    uint64_t idle_folds = after->event_folds - before->event_folds;
    uint64_t events = after->events - before->events;
    /* A new event (an unknown source: mixed in, never credited). */
    random_note_event(RANDOM_SOURCES, 0x1234);
    random_get_stats(before);
    random_bytes(out, sizeof out);
    random_get_stats(after);
    uint64_t new_folds = after->event_folds - before->event_folds;
    kfree(before);
    kfree(after);
    KCHECK(idle_folds <= events + 1);   /* one per event that came (+1: one just before) */
    KCHECK(idle_folds < 500);
    KCHECK(new_folds >= 1);
}
