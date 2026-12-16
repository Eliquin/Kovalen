/*
 * entropy_health.c - credit for noise samples, and the continuous health
 * tests of their sources (entropy_health.h says what and why).
 *
 * Sources: NIST SP 800-90B, "Recommendation for the Entropy Sources Used
 * for Random Bit Generation" (2018), section 4.4 (the Repetition Count
 * and Adaptive Proportion Tests and their cutoffs); Linux's
 * drivers/char/random.c, add_timer_randomness, read for the idea of the
 * smallest of three differences (nothing copied: Kovalen is MIT).
 */
#include "lib/entropy_health.h"
#include <stddef.h>

void entropy_source_init(struct entropy_source *s)
{
    *s = (struct entropy_source){ .window_clean = true };
}

static uint64_t magnitude(__int128 v)
{
    if (v < 0)
        v = -v;
    return v > (__int128)UINT64_MAX ? UINT64_MAX : (uint64_t)v;
}

uint64_t entropy_min_difference(uint64_t a, uint64_t b, uint64_t c)
{
    /* In 128 bits: gaps are up to 2^64 - 1, and their differences (and
     * the difference of differences) can't overflow there. */
    __int128 first = (__int128)a - (__int128)b;
    __int128 second = first - ((__int128)b - (__int128)c);
    uint64_t m = a;
    uint64_t d1 = magnitude(first), d2 = magnitude(second);
    if (d1 < m)
        m = d1;
    if (d2 < m)
        m = d2;
    return m;
}

bool entropy_health_feed(struct entropy_source *s, uint8_t sample)
{
    bool failed = false;

    /* Repetition Count Test: a run of the same sample. Counted once per
     * run (when it reaches the cutoff); every sample past that keeps the
     * window unclean. */
    if (s->rct_run > 0 && sample == s->rct_byte) {
        if (s->rct_run < UINT32_MAX)
            s->rct_run++;
    } else {
        s->rct_byte = sample;
        s->rct_run = 1;
    }
    if (s->rct_run >= ENTROPY_RCT_CUTOFF) {
        failed = true;
        if (s->rct_run == ENTROPY_RCT_CUTOFF)
            s->rct_failures++;
    }

    /* Adaptive Proportion Test: how often the window's first sample comes
     * back within the window. Once per window. */
    if (s->apt_seen == 0) {
        s->apt_byte = sample;
        s->apt_count = 1;
        s->apt_failed_window = false;
    } else if (sample == s->apt_byte) {
        s->apt_count++;
        if (s->apt_count >= ENTROPY_APT_CUTOFF && !s->apt_failed_window) {
            s->apt_failed_window = true;
            s->apt_failures++;
        }
    }
    if (s->apt_failed_window)
        failed = true;
    s->apt_seen++;

    if (failed) {
        s->unhealthy = true;
        s->window_clean = false;
    }
    /* A window ends: a source that failed earns credit again only after a
     * whole window with no failure at all. */
    if (s->apt_seen >= ENTROPY_APT_WINDOW) {
        if (s->window_clean)
            s->unhealthy = false;
        s->apt_seen = 0;
        s->window_clean = true;
    }
    return !failed;
}

static enum entropy_verdict judge(struct entropy_source *s, const struct entropy_limits *limits,
                                  uint64_t time, uint64_t value)
{
    if (!s->seen)
        return ENTROPY_FIRST;
    uint64_t gap = time - s->last_time;         /* unsigned: wraps cleanly */

    /* 1. The same event again: a repeat, not a person. Not fed to the
     * health tests either: a key held for a minute is not a fault. */
    if (value == s->last_value)
        return ENTROPY_SAME_VALUE;

    /* 4 first, so every distinct sample drives the health tests, regular
     * ones included - catching a regular source is what they are for. */
    bool healthy_now = entropy_health_feed(s, (uint8_t)gap);

    /* 2. Stuck: no time passed (or the counter went back), the same gap
     * again, or the same step between gaps. */
    if (gap == 0 || gap > (UINT64_MAX >> 1))
        return ENTROPY_STUCK;
    if (s->history >= 1 && gap == s->gap1)
        return ENTROPY_STUCK;
    if (s->history >= 2 && gap - s->gap1 == s->gap1 - s->gap2)
        return ENTROPY_STUCK;

    if (!healthy_now || s->unhealthy)
        return ENTROPY_UNHEALTHY;

    /* 3. Too regular, or too little history to tell. */
    if (s->history < 2)
        return ENTROPY_FIRST;
    uint64_t min_gap = limits->min_gap > 0 ? limits->min_gap : 1;
    if (entropy_min_difference(gap, s->gap1, s->gap2) < min_gap)
        return ENTROPY_REGULAR;

    /* 5. The rate cap, per one-second period of the counter. */
    uint64_t per_s = limits->ticks_per_s > 0 ? limits->ticks_per_s : 1;
    if (time - s->period_start >= per_s) {
        s->period_start = time;
        s->period_eighths = 0;
    }
    if (s->period_eighths + ENTROPY_EVENT_CREDIT > (uint64_t)limits->max_bits_per_s * 8u)
        return ENTROPY_RATE_CAPPED;
    s->period_eighths += ENTROPY_EVENT_CREDIT;
    return ENTROPY_CREDITED;
}

uint32_t entropy_sample(struct entropy_source *s, const struct entropy_limits *limits,
                        uint64_t time, uint64_t value, enum entropy_verdict *why)
{
    enum entropy_verdict v = judge(s, limits, time, value);
    if (s->seen) {
        uint64_t gap = time - s->last_time;
        s->gap2 = s->gap1;
        s->gap1 = gap;
        if (s->history < 2)
            s->history++;
    } else {
        s->seen = true;
        s->period_start = time;
    }
    s->last_time = time;
    s->last_value = value;
    s->samples++;
    s->verdicts[v]++;
    uint32_t credit = v == ENTROPY_CREDITED ? ENTROPY_EVENT_CREDIT : 0;
    s->credited_eighths += credit;
    if (why != NULL)
        *why = v;
    return credit;
}

const char *entropy_verdict_name(enum entropy_verdict v)
{
    static const char *const names[ENTROPY_VERDICTS] = {
        [ENTROPY_CREDITED]    = "credited",
        [ENTROPY_FIRST]       = "too little history",
        [ENTROPY_SAME_VALUE]  = "same value",
        [ENTROPY_STUCK]       = "stuck timing",
        [ENTROPY_REGULAR]     = "regular timing",
        [ENTROPY_UNHEALTHY]   = "source failed a health test",
        [ENTROPY_RATE_CAPPED] = "over the rate cap",
    };
    return (unsigned)v < ENTROPY_VERDICTS ? names[v] : "?";
}
