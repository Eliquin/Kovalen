/*
 * resample_test.c - the capture resampler (resample.c; K662) on its own,
 * without a sound card: tones made here (a whole-number oscillator, the
 * kernel has no FPU) go through it and come out checked - passed when
 * under the new rate's half, stopped when over it (where a straight line
 * would fold them back as a false tone), the count of frames exact, a
 * constant level kept exactly, the channels kept apart, and the cost
 * measured. capture_test.c checks it inside real capture streams.
 */
#include "test/ktest.h"
#include "drivers/audio/resample.h"
#include "drivers/timer.h"
#include "lib/kprintf.h"

/* A sine of amplitude `amp` at frequency f (48 kHz): the resonator
 * y[n] = 2 cos(w) y[n-1] - y[n-2], with cos(w) and sin(w) given in Q30
 * (worked out on the host: round(cos(2 pi f / 48000) * 2^30)). The state
 * is Q16 of a sample, so the rounding stays far below one sample. */
struct tone {
    int64_t c, y1, y2;
};

static void tone_init(struct tone *t, int64_t cos_q30, int64_t sin_q30, int32_t amp)
{
    t->c = cos_q30;
    t->y2 = -(((int64_t)amp << 16) * sin_q30 >> 30);    /* y[-1] = -A sin(w)  */
    t->y1 = 0;                                          /* y[0] = 0           */
}

static int16_t tone_next(struct tone *t)
{
    int64_t y = ((2 * t->c * t->y1) >> 30) - t->y2;
    int16_t out = (int16_t)(t->y1 >> 16);
    t->y2 = t->y1;
    t->y1 = y;
    return out;
}

/* Frequencies the tests use: cos and sin in Q30. */
#define F1000_COS   1064555814
#define F1000_SIN   140151432
#define F6000_CS    759250125               /* cos = sin at 6 kHz (pi / 4)   */
#define F12000_COS  0
#define F12000_SIN  1073741824

struct measured {
    uint32_t frames;        /* output frames                    */
    int32_t  peak;          /* loudest after the first 0.1 s    */
    uint32_t crossings;     /* zero crossings after the first 0.1 s */
};

/* Two seconds of the tone at 48 kHz, mono, resampled to `rate`. */
static struct measured run_tone(uint32_t rate, int64_t c, int64_t s, int32_t amp)
{
    struct resampler r;
    struct tone t;
    struct measured m = { 0, 0, 0 };
    if (!resampler_init(&r, rate, 1))
        return m;
    tone_init(&t, c, s, amp);
    int16_t prev = 0;
    for (uint32_t i = 0; i < 2 * RESAMPLE_IN_RATE; i++) {
        int16_t in = tone_next(&t), out;
        if (!resampler_push(&r, &in, &out))
            continue;
        m.frames++;
        if (m.frames > rate / 10) {
            int32_t v = out < 0 ? -out : out;
            if (v > m.peak)
                m.peak = v;
            if ((prev < 0) != (out < 0))
                m.crossings++;
        }
        prev = out;
    }
    return m;
}

KTEST(resampler_refuses_rates_and_channels_it_cannot_do)
{
    struct resampler r;
    KCHECK(!resampler_init(&r, RESAMPLE_RATE_MIN - 1, 1));
    KCHECK(!resampler_init(&r, RESAMPLE_RATE_MAX + 1, 1));
    KCHECK(!resampler_init(&r, 0, 1));
    KCHECK(!resampler_init(&r, 16000, 0));
    KCHECK(!resampler_init(&r, 16000, 3));
    KCHECK(resampler_init(&r, RESAMPLE_RATE_MIN, 2));
    KCHECK(resampler_taps(&r) <= RESAMPLE_HISTORY);     /* the widest filter fits */
    KCHECK(resampler_init(&r, RESAMPLE_RATE_MAX, 1));
}

/* The band under the new rate's half passes at its level; what is over
 * it is stopped (a straight line, as the mixer's, would give a 12 kHz
 * tone at 16 kHz back as a 4 kHz one at nearly full level). */
KTEST(resampler_passes_the_band_and_stops_what_would_fold_back)
{
    const int32_t amp = 16000;
    /* 1 kHz at 16 kHz: 2000 crossings a second, level kept within 1 %. */
    struct measured m = run_tone(16000, F1000_COS, F1000_SIN, amp);
    kprintf("  16 kHz: 1 kHz in: peak %d, %u crossings in 1.9 s\n", m.peak, m.crossings);
    KCHECK(m.peak >= amp * 99 / 100 && m.peak <= amp * 101 / 100);
    KCHECK(m.crossings >= 3780 && m.crossings <= 3820);
    /* 6 kHz at 16 kHz (0.375 of the rate): still passed. */
    m = run_tone(16000, F6000_CS, F6000_CS, amp);
    kprintf("  16 kHz: 6 kHz in: peak %d\n", m.peak);
    KCHECK(m.peak >= amp * 97 / 100 && m.peak <= amp * 103 / 100);
    /* 12 kHz at 16 kHz: over its 8 kHz half - stopped, at least 60 dB down
     * (16000 / 1000 = 16). */
    m = run_tone(16000, F12000_COS, F12000_SIN, amp);
    kprintf("  16 kHz: 12 kHz in: peak %d (stopped)\n", m.peak);
    KCHECK(m.peak <= 16);
    /* 6 kHz at 8 kHz: over its 4 kHz half - stopped (it would fold to 2 kHz). */
    m = run_tone(8000, F6000_CS, F6000_CS, amp);
    kprintf("  8 kHz: 6 kHz in: peak %d (stopped)\n", m.peak);
    KCHECK(m.peak <= 16);
    /* 1 kHz at 8 kHz and 44.1 kHz: passed. */
    m = run_tone(8000, F1000_COS, F1000_SIN, amp);
    KCHECK(m.peak >= amp * 99 / 100 && m.peak <= amp * 101 / 100);
    KCHECK(m.crossings >= 3780 && m.crossings <= 3820);
    m = run_tone(44100, F1000_COS, F1000_SIN, amp);
    KCHECK(m.peak >= amp * 99 / 100 && m.peak <= amp * 101 / 100);
    KCHECK(m.crossings >= 3780 && m.crossings <= 3820);
}

/* Exactly as many frames as the rates say, after any number (no drift),
 * a constant level kept exactly, and full-scale input never wraps round. */
KTEST(resampler_keeps_the_count_and_the_level_exact)
{
    static const uint32_t rates[] = { 8000, 11025, 16000, 22050, 32000, 44100, 47999 };
    for (size_t k = 0; k < sizeof rates / sizeof rates[0]; k++) {
        struct resampler r;
        KCHECK(resampler_init(&r, rates[k], 1));
        uint64_t outputs = 0;
        bool exact = true;
        const uint64_t inputs = 10ull * RESAMPLE_IN_RATE;      /* ten seconds */
        for (uint64_t i = 0; i < inputs; i++) {
            int16_t in = 12345, out;
            if (!resampler_push(&r, &in, &out))
                continue;
            outputs++;
            if (outputs > rates[k] / 100 && out != 12345)
                exact = false;
        }
        /* Output k is made once input floor(k * 48000 / rate) + half is
         * in: k * 48000 / rate < inputs - half. */
        uint64_t expected = ((inputs - r.half) * rates[k] + RESAMPLE_IN_RATE - 1) /
                            RESAMPLE_IN_RATE;
        if (outputs != expected || !exact)
            kprintf("  %u Hz: %lu frames out (expected %lu), level %s\n", rates[k],
                    (unsigned long)outputs, (unsigned long)expected, exact ? "kept" : "CHANGED");
        KCHECK_EQ(outputs, expected);
        KCHECK(exact);
    }
    /* A full-scale square wave: the sinc's ripple overshoots, the result
     * is clamped to 16 bits (it must never wrap to the other sign). */
    struct resampler r;
    KCHECK(resampler_init(&r, 16000, 1));
    bool wrapped = false;
    for (uint32_t i = 0; i < RESAMPLE_IN_RATE; i++) {
        int16_t in = (i / 24) % 2 ? 32767 : -32768, out;
        if (resampler_push(&r, &in, &out) && i > 1000) {
            /* Just after a rising edge the output must not be very negative. */
            if ((i / 24) % 2 && i % 24 > 12 && out < -16384)
                wrapped = true;
        }
    }
    KCHECK(!wrapped);
}

/* Stereo: each channel filtered on its own, never mixed. */
KTEST(resampler_keeps_the_channels_apart)
{
    struct resampler r;
    struct tone t;
    KCHECK(resampler_init(&r, 22050, 2));
    tone_init(&t, F1000_COS, F1000_SIN, 10000);
    int32_t left = 0, right = 0;
    for (uint32_t i = 0; i < RESAMPLE_IN_RATE; i++) {
        int16_t in[2] = { tone_next(&t), 0 }, out[2];
        if (!resampler_push(&r, in, out) || i < 4800)
            continue;
        int32_t l = out[0] < 0 ? -out[0] : out[0], rr = out[1] < 0 ? -out[1] : out[1];
        if (l > left)
            left = l;
        if (rr > right)
            right = rr;
    }
    KCHECK(left >= 9900 && left <= 10100);
    KCHECK_EQ(right, 0);
}

/* The cost, measured: a second of stereo 48 kHz to each rate. The filter
 * is the same width in output periods at any rate, so the cost is about
 * the same at every rate (docs/AUDIO.md 4 has the numbers). The bound is
 * loose (QEMU without KVM is slow); the figures are printed. */
KTEST(resampler_cost_is_small)
{
    static const uint32_t rates[] = { 8000, 16000, 44100 };
    for (size_t k = 0; k < sizeof rates / sizeof rates[0]; k++) {
        struct resampler r;
        KCHECK(resampler_init(&r, rates[k], 2));
        uint64_t start = timer_uptime_ns();
        int16_t in[2] = { 1000, -1000 }, out[2];
        uint32_t made = 0;
        for (uint32_t i = 0; i < RESAMPLE_IN_RATE; i++) {
            in[0] = (int16_t)(in[0] + 97);
            in[1] = (int16_t)(in[1] - 89);
            made += resampler_push(&r, in, out) ? 1 : 0;
        }
        uint64_t took = timer_uptime_ns() - start;
        kprintf("  resampler: 1 s of 48 kHz stereo to %u Hz: %lu us (%u taps, %u frames)\n",
                rates[k], (unsigned long)(took / 1000), resampler_taps(&r), made);
        KCHECK(took < 500000000ull);
    }
}
