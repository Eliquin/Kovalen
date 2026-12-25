/*
 * resample.c - the capture resampler (resample.h; K662): the microphone
 * records at 48 kHz, a program may ask for any rate from 8000 to 48000.
 *
 * WHY A FILTER, NOT A STRAIGHT LINE: going DOWN in rate, everything above
 * the new rate's Nyquist frequency (half the rate) must be removed first,
 * or it folds back as a false tone (a 12 kHz whistle recorded at 16 kHz
 * comes out as 4 kHz). The mixer's straight line (mixer.c) is fine for
 * playing, which only goes up; here it would alias badly. So each output
 * frame is the band-limited interpolation of the input around it
 * (J. O. Smith, "Digital Audio Resampling"): a weighted sum of the input
 * frames within RESAMPLE_ZEROS zero crossings of a sinc, the weights a
 * Kaiser-windowed sinc whose cutoff is 0.9 of the new Nyquist frequency
 * (resample_table.h; tools/make_resample_table.py works the shape out).
 *
 * THE CLOCK, IN WHOLE NUMBERS: output frame k lies at input time
 * k * 48000 / rate, kept as base + num / rate (0 <= num < rate). After
 * each output frame num grows by 48000 and every whole `rate` in it moves
 * base on by one. Nothing rounds, so after any number of frames exactly
 * as many output frames have come out as the rates say: no drift.
 *
 * THE WEIGHT of input frame i for the output at t = base + num / rate:
 * its distance from t in the filter's zero crossings is
 *     x = |(i - base) * rate - num| * 0.9 / 48000
 * and the table has RESAMPLE_STEPS (128) steps per zero crossing, so the
 * table position is |D| * 0.9 * 128 / 48000 = |D| * 3 / 1250, with
 * D = (i - base) * rate - num: the whole part picks the entry, the rest
 * draws a straight line to the next one. The weights' sum is divided out
 * (rounded to nearest), so silence stays silence and a constant level
 * keeps its exact value whatever the rate; the sinc's ripple can overshoot
 * 16 bits a little, so the result is clamped (never wraps).
 *
 * THE COST: the filter is 2 * RESAMPLE_ZEROS output periods wide whatever
 * the rate, about 2 * 853334 / rate taps per output frame - so about 1.7
 * million multiply-adds a second per channel at any rate (fewer outputs at
 * low rates, each wider). The walk over the taps carries the table
 * position instead of dividing per tap (side()). Measured on the build
 * host (-O2): a second of 48 kHz stereo takes 4.1 ms to 8 kHz, 4.2 ms to
 * 16 kHz, 4.6 ms to 44.1 kHz - under 0.5 % of a core per stream (a first
 * version that divided per tap took 9-10 ms); resample_test.c's
 * resampler_cost_is_small prints the same figures inside Kovalen.
 *
 * Input before the first frame counts as silence (the first few ms rise
 * from it, as the filter fills).
 */
#include "drivers/audio/resample.h"
#include "drivers/audio/resample_table.h"

/* |D| * 3 / 1250 is the table position (above). */
#define POS_MUL   3
#define POS_DIV   1250
/* The largest |D| that still lands inside the table. */
#define D_REACH   ((uint64_t)RESAMPLE_ZEROS * RESAMPLE_STEPS * POS_DIV / POS_MUL + 1)

_Static_assert(2 * (D_REACH / RESAMPLE_RATE_MIN + 1) + 1 <= RESAMPLE_HISTORY,
               "resample: the history holds the widest filter");

bool resampler_init(struct resampler *r, uint32_t rate, uint32_t channels)
{
    if (rate < RESAMPLE_RATE_MIN || rate > RESAMPLE_RATE_MAX || (channels != 1 && channels != 2))
        return false;
    for (uint32_t i = 0; i < RESAMPLE_HISTORY * 2; i++)
        r->history[i] = 0;
    r->rate = rate;
    r->channels = channels;
    r->half = (uint32_t)(D_REACH / rate) + 1;
    r->num = 0;
    r->base = 0;
    r->in_total = 0;
    return true;
}

uint32_t resampler_taps(const struct resampler *r)
{
    return 2 * r->half + 1;
}

/* One side of the filter, walking away from the output's time: input
 * frames i = from, from + step, ... (step +1 or -1) at distances
 * d0, d0 + rate, d0 + 2 rate, ... until the table ends. The table position
 * |d| * 3 / 1250 is carried as a whole part and a remainder, so the walk
 * needs no division per tap. */
static void side(const struct resampler *r, int64_t from, int64_t step, uint64_t d0,
                 int64_t *acc, int64_t *sum)
{
    uint32_t c = r->channels;
    uint64_t v = d0 * POS_MUL;
    uint64_t at = v / POS_DIV, rest = v % POS_DIV;
    uint64_t step_at = (uint64_t)r->rate * POS_MUL / POS_DIV;
    uint64_t step_rest = (uint64_t)r->rate * POS_MUL % POS_DIV;
    for (int64_t i = from; at < RESAMPLE_ZEROS * RESAMPLE_STEPS; i += step) {
        int64_t a = resample_table[at], b = resample_table[at + 1];
        int64_t w = a + (b - a) * (int64_t)rest / POS_DIV;
        *sum += w;
        if (i >= 0) {                   /* before the first frame: silence */
            const int16_t *s = &r->history[(uint64_t)i % RESAMPLE_HISTORY * c];
            acc[0] += w * s[0];
            if (c == 2)
                acc[1] += w * s[1];
        }
        at += step_at;
        rest += step_rest;
        if (rest >= POS_DIV) {
            rest -= POS_DIV;
            at++;
        }
    }
}

static int16_t clamp16(int64_t v)
{
    if (v > 32767)
        return 32767;
    if (v < -32768)
        return -32768;
    return (int16_t)v;
}

/* Divide rounding to nearest (halves away from zero); den > 0. */
static int64_t div_round(int64_t num, int64_t den)
{
    return num >= 0 ? (num + den / 2) / den : -((-num + den / 2) / den);
}

bool resampler_push(struct resampler *r, const int16_t *frame, int16_t *out)
{
    uint32_t c = r->channels;
    uint32_t slot = (uint32_t)(r->in_total % RESAMPLE_HISTORY);
    for (uint32_t k = 0; k < c; k++)
        r->history[slot * c + k] = frame[k];
    r->in_total++;
    /* The output at base needs the input up to base + half. Since base
     * moves on by at least one per output (the rate only goes down), at
     * most one output is ready per input frame. */
    if (r->in_total - 1 < r->base + r->half)
        return false;
    /* The output's time is base + num / rate. Frames at or before base
     * are num, num + rate, ... away from it (in D's units, above); those
     * after it rate - num, 2 rate - num, ... Both sides stop where the
     * table ends, within `half` frames (D_REACH / rate + 1), so every
     * frame read is in the history. */
    int64_t acc[2] = { 0, 0 }, sum = 0;
    side(r, (int64_t)r->base, -1, r->num, acc, &sum);
    side(r, (int64_t)r->base + 1, 1, r->rate - r->num, acc, &sum);
    /* sum is never 0: the centre's weight is close to 1.0 (Q24). */
    for (uint32_t k = 0; k < c; k++)
        out[k] = clamp16(div_round(acc[k], sum));
    r->num += RESAMPLE_IN_RATE;
    r->base += r->num / r->rate;
    r->num %= r->rate;
    return true;
}
