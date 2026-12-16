/*
 * entropy_health.h - how much a noise sample is worth, and whether the
 * source it came from still behaves like a noise source (random.c).
 *
 * WHY (owner, 16 December 2026; an outside review): the generator used to
 * credit one bit for every four keyboard or mouse events whatever they
 * looked like. A held key repeating at its fixed rate, a mouse moving at
 * a steady pace, or a scripted USB device sending reports on a timer all
 * counted as much as a person typing - so on a machine without a CPU
 * source it trusts, a device could make the generator say READY with
 * nothing unpredictable in it. Every event is still MIXED into the pool
 * (more input never hurts); only the CREDIT now has to be earned.
 *
 * A SAMPLE is a time-stamp counter reading taken when the event arrived,
 * plus the event's own value (a key and its state, a mouse movement).
 * The entropy is in the timing; the value says only whether this is the
 * same thing again. A sample earns credit only when ALL of these hold:
 *
 *   1. Not the same value as the source's last one (a key's typematic
 *      repeat, a mouse sliding at a steady pace: a machine's rhythm).
 *   2. Not stuck: the gap since the last sample is not 0, not equal to
 *      the gap before, and not a constant step from it (the same test as
 *      the boot's jitter: random_jitter_sample_ok).
 *   3. Not too regular: the smallest of the first, second and third
 *      differences of the arrival times is at least `min_gap` counter
 *      ticks (about a microsecond). Linux's add_timer_randomness takes the
 *      smallest of the same three differences for the same reason: a
 *      source whose timing is a straight line, or a parabola, gives
 *      itself away in one of them. We credit a fixed small amount rather
 *      than log2 of it - the counter runs at GHz while people and USB
 *      frames move in milliseconds, so most of those bits are not noise.
 *   4. The source passes its CONTINUOUS HEALTH TESTS (NIST SP 800-90B
 *      section 4.4), run on the low 8 bits of each gap - where the
 *      jitter is - assuming a conservative 1 bit of min-entropy per
 *      sample and a false alarm rate of 2^-20:
 *        Repetition Count Test: the same low byte ENTROPY_RCT_CUTOFF
 *          times in a row fails it.
 *        Adaptive Proportion Test: in each window of ENTROPY_APT_WINDOW
 *          samples, the window's first low byte seen ENTROPY_APT_CUTOFF
 *          times or more fails it.
 *      A failure takes the source's credit away until it has passed a
 *      whole clean window again, and is counted (and reported by the
 *      caller): a source that fails is broken or being driven.
 *   5. Within the source's RATE CAP: at most `max_bits_per_s` bits a
 *      second, however fast it sends. A device flooding reports can't
 *      buy readiness with volume.
 *
 * A sample that earns credit is worth ENTROPY_EVENT_CREDIT eighths of a
 * bit (a quarter of a bit: the old rate, now for good samples only).
 *
 * Pure code: no locks, no clock, no kernel calls - the caller passes the
 * time and owns the state (random.c keeps one per source under its own
 * lock), so the host tests run it with ASan/UBSan on made-up streams.
 */
#ifndef LIB_ENTROPY_HEALTH_H
#define LIB_ENTROPY_HEALTH_H

#include <stdbool.h>
#include <stdint.h>

#define ENTROPY_RCT_CUTOFF    21u     /* 1 + ceil(20 / H), H = 1 bit       */
#define ENTROPY_APT_WINDOW    512u    /* SP 800-90B, non-binary samples    */
#define ENTROPY_APT_CUTOFF    311u    /* Bin(511, 1/2) tail <= 2^-20, + 1  */
#define ENTROPY_EVENT_CREDIT  2u      /* eighths of a bit per good sample  */

/* Why a sample earned nothing (the counters in entropy_source). */
enum entropy_verdict {
    ENTROPY_CREDITED = 0,
    ENTROPY_FIRST,          /* no earlier sample to compare with          */
    ENTROPY_SAME_VALUE,     /* rule 1                                     */
    ENTROPY_STUCK,          /* rule 2                                     */
    ENTROPY_REGULAR,        /* rule 3                                     */
    ENTROPY_UNHEALTHY,      /* rule 4: the source failed a health test    */
    ENTROPY_RATE_CAPPED,    /* rule 5                                     */
    ENTROPY_VERDICTS
};

struct entropy_limits {
    uint64_t min_gap;           /* counter ticks, rule 3 (>= 1)            */
    uint64_t ticks_per_s;       /* the counter's rate, rule 5 (>= 1)       */
    uint32_t max_bits_per_s;    /* rule 5                                  */
};

struct entropy_source {
    /* Timing history. */
    bool     seen;              /* a first sample has arrived              */
    uint8_t  history;           /* how many gaps are known (0..2)          */
    uint64_t last_time;
    uint64_t last_value;
    uint64_t gap1, gap2;        /* the last two gaps, newest first         */
    /* Repetition Count Test. */
    uint8_t  rct_byte;
    uint32_t rct_run;
    /* Adaptive Proportion Test. */
    uint8_t  apt_byte;
    uint32_t apt_seen;          /* samples in this window so far           */
    uint32_t apt_count;         /* of them, equal to apt_byte              */
    bool     apt_failed_window; /* this window already failed              */
    /* Health: credit suspended until a clean window has passed. */
    bool     unhealthy;
    bool     window_clean;      /* no failure since this window started    */
    /* Rate cap: credit (eighths) in the current one-second period. */
    uint64_t period_start;
    uint64_t period_eighths;
    /* Counters, for random_get_stats and the logs. */
    uint64_t samples;
    uint64_t credited_eighths;
    uint64_t verdicts[ENTROPY_VERDICTS];
    uint64_t rct_failures, apt_failures;
};

/* A source with no history (all zero is the same). */
void entropy_source_init(struct entropy_source *s);

/* One sample: `time` from a counter that only goes up (wrapping is
 * handled as unsigned differences), `value` what the event was. Updates
 * the source's state and counters; returns the credit in eighths of a
 * bit (0 or ENTROPY_EVENT_CREDIT) and, if `why` is not NULL, the verdict.
 * A sample with `time` not after the last one counts as stuck. */
uint32_t entropy_sample(struct entropy_source *s, const struct entropy_limits *limits,
                        uint64_t time, uint64_t value, enum entropy_verdict *why);

/* The health tests alone, on one 8-bit sample (entropy_sample calls this;
 * the boot's jitter collector uses it directly). Returns false if this
 * sample made a test fail. Sets s->unhealthy on a failure and clears it
 * when a whole window has passed with none. */
bool entropy_health_feed(struct entropy_source *s, uint8_t sample);

/* The smallest of |a|, |a - b| and |(a - b) - (b - c)| for the gaps a, b,
 * c (newest first), as unsigned magnitudes (rule 3; exposed for tests). */
uint64_t entropy_min_difference(uint64_t a, uint64_t b, uint64_t c);

/* A short name for a verdict ("credited", "same value", ...). */
const char *entropy_verdict_name(enum entropy_verdict v);

#endif
