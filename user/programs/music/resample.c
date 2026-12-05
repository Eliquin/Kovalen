/*
 * resample.c - any rate, any number of channels in; 48 kHz 16-bit stereo
 * out (what the sound card plays).
 *
 * CHANGING THE RATE
 * A digital signal is the samples of a smooth wave. To get samples at
 * other moments we rebuild the wave between them: in theory each sample
 * contributes a sinc function, sin(pi x) / (pi x), centred on itself. A
 * real filter keeps a few dozen neighbours ("taps") and tapers the sinc
 * with a window (Kaiser's, beta 9: about -90 dB of leakage) so cutting it
 * off doesn't ring.
 *
 * For 44100 -> 48000: 48000 / 44100 = 160 / 147, so the output positions
 * fall on only 160 different fractions of an input sample, again and
 * again. We compute the filter once for each of those 160 "phases", and
 * every output sample is then one row of multiply-adds. Rates whose ratio
 * has no small fraction (say 44056 Hz) use 1024 phases and blend the two
 * nearest rows.
 *
 * Going DOWN (96 kHz -> 48 kHz) everything above the new Nyquist
 * frequency (24 kHz) must go first, or it folds back as noise: the
 * cut-off follows the lower rate and the filter gets proportionally more
 * taps.
 *
 * FIXED POINT: coefficients are Q28, samples Q23 (clamped to two times
 * full scale first), sums 64 bits: 2^24 * 2^28 * 192 taps < 2^63.
 *
 * CHANNELS: mono goes to both sides. More than two are folded down the
 * usual way: centre and surrounds at -3 dB into both sides, the LFE
 * (bass effects) left out, scaled so the sum can't clip. Channel order
 * is WAV's: FL FR FC LFE BL BR SL SR (fewer channels drop from the end,
 * but 4 = FL FR BL BR).
 */
#include "core.h"

#define TAPS_UP         64          /* 44.1 -> 48 kHz: flat to 20 kHz       */
#define PHASES_ODD      1024
#define EXACT_MAX       1024        /* most phases computed exactly          */
#define KAISER_BETA     9.0
#define SAMPLE_CLAMP    (1 << 24)   /* two times full scale                  */

/* ------------------------------------------------------- table maths -- */

double music_sin(double x)
{
    const double pi = 3.14159265358979323846, two_pi = 2 * pi;
    while (x > pi)
        x -= two_pi;
    while (x < -pi)
        x += two_pi;
    double term = x, sum = x;
    for (int n = 1; n < 14; n++) {
        term *= -x * x / ((2.0 * n) * (2.0 * n + 1));
        sum += term;
    }
    return sum;
}

double music_cos(double x)
{
    return music_sin(x + 1.57079632679489661923);
}

/* The Kaiser window's I0(beta * sqrt(1 - t^2)), computed from t^2 (no
 * square root): I0(z) = sum (z^2/4)^k / (k!)^2. */
static double kaiser(double t2)
{
    if (t2 >= 1.0)
        return 0.0;
    double u = KAISER_BETA * KAISER_BETA * (1.0 - t2) / 4.0;
    double term = 1.0, sum = 1.0;
    for (int k = 1; k < 30; k++) {
        term *= u / ((double)k * k);
        sum += term;
        if (term < sum * 1e-12)
            break;
    }
    return sum;
}

static uint32_t gcd(uint32_t a, uint32_t b)
{
    while (b != 0) {
        uint32_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

/*
 * Fill row p of the filter: the taps for an output that falls `frac`
 * (0..1) of an input sample after input sample i. Tap k multiplies input
 * i + k - (taps/2 - 1). cutoff is in cycles per input sample (0.5 = the
 * input's own Nyquist frequency).
 */
static void make_row(int32_t *row, uint32_t taps, double frac, double cutoff,
                     const double *sin_k, const double *cos_k, double window0)
{
    const double pi = 3.14159265358979323846;
    double w = 2.0 * pi * cutoff;               /* radians per input sample */
    double sf = music_sin(w * frac), cf = music_cos(w * frac);
    double half = (double)taps / 2.0;
    double values[RS_MAX_TAPS + 1];
    double sum = 0;
    for (uint32_t k = 0; k < taps; k++) {
        /* x: distance from the output moment to the input sample. */
        double j = (double)k - (half - 1.0);
        double x = frac - j;
        double v;
        if (x > -1e-9 && x < 1e-9) {
            v = 2.0 * cutoff;
        } else {
            /* sin(w (frac - j)) = sin(w frac) cos(w j) - cos(w frac) sin(w j) */
            double s = sf * cos_k[k] - cf * sin_k[k];
            v = s / (pi * x);
        }
        double t = x / half;
        v *= kaiser(t * t) / window0;
        values[k] = v;
        sum += v;
    }
    /* Each row adds up to exactly 1: no ripple at DC between phases. */
    double scale = sum != 0 ? (double)(1 << 28) / sum : 0;
    for (uint32_t k = 0; k < taps; k++) {
        double c = values[k] * scale;
        row[k] = (int32_t)(c < 0 ? c - 0.5 : c + 0.5);
    }
}

/* ------------------------------------------------------------ set-up -- */

/* The fold-down of `channels` into stereo, as weights of each channel
 * into the left and the right side (Q14). */
static void mix_weights(uint16_t channels, int32_t left[DEC_MAX_CHANNELS], int32_t right[DEC_MAX_CHANNELS])
{
    /* Roles: 0 front left, 1 front right, 2 centre, 3 LFE, 4 left
     * surround, 5 right surround, 6 back centre. */
    static const int8_t roles[9][8] = {
        { 0 }, { 2 }, { 0, 1 }, { 0, 1, 2 }, { 0, 1, 4, 5 }, { 0, 1, 2, 4, 5 },
        { 0, 1, 2, 3, 4, 5 }, { 0, 1, 2, 3, 6, 4, 5 }, { 0, 1, 2, 3, 4, 5, 4, 5 },
    };
    const double c = 0.7071;
    double l[DEC_MAX_CHANNELS] = { 0 }, r[DEC_MAX_CHANNELS] = { 0 };
    for (int ch = 0; ch < channels && ch < DEC_MAX_CHANNELS; ch++) {
        switch (roles[channels][ch]) {
        case 0: l[ch] = 1; break;
        case 1: r[ch] = 1; break;
        case 2: l[ch] = r[ch] = channels == 1 ? 1 : c; break;
        case 3: break;
        case 4: l[ch] = c; break;
        case 5: r[ch] = c; break;
        case 6: l[ch] = r[ch] = c * c; break;
        }
    }
    double sl = 0, sr = 0;
    for (int ch = 0; ch < channels; ch++) {
        sl += l[ch];
        sr += r[ch];
    }
    double norm = channels <= 2 ? 1.0 : 1.0 / (sl > sr ? sl : sr);
    for (int ch = 0; ch < DEC_MAX_CHANNELS; ch++) {
        left[ch] = (int32_t)(l[ch] * norm * 16384 + 0.5);
        right[ch] = (int32_t)(r[ch] * norm * 16384 + 0.5);
    }
}

void resampler_free(struct resampler *rs)
{
    free(rs->coef);
    rs->coef = NULL;
}

void resampler_reset(struct resampler *rs)
{
    /* taps/2 - 1 frames of silence in front, so that output 0 is at the
     * moment of input 0. */
    memset(rs->hist, 0, sizeof rs->hist);
    rs->hist_len = rs->bypass ? 0 : rs->taps / 2 - 1;
    rs->phase = 0;
    rs->pos_frac = 0;
}

int resampler_init(struct resampler *rs, uint32_t in_rate, uint16_t channels)
{
    int32_t *keep = rs->coef;
    bool reuse = keep != NULL && rs->in_rate == in_rate;
    if (!reuse)
        free(keep);
    struct resampler fresh = { 0 };
    if (reuse)
        fresh = *rs;
    *rs = fresh;
    if (in_rate < 1000 || in_rate > 384000 || channels == 0 || channels > DEC_MAX_CHANNELS)
        return -EINVAL;
    rs->in_rate = in_rate;
    rs->channels = channels;
    mix_weights(channels, rs->mix_left, rs->mix_right);
    rs->bypass = in_rate == AUDIO_SAMPLE_RATE;
    if (rs->bypass) {
        resampler_reset(rs);
        return 0;
    }
    uint32_t g = gcd(in_rate, AUDIO_SAMPLE_RATE);
    uint32_t L = AUDIO_SAMPLE_RATE / g, M = in_rate / g;
    rs->exact = L <= EXACT_MAX;
    rs->phases = rs->exact ? L : PHASES_ODD;
    rs->step = M;
    rs->out_per_in = L;
    rs->step_frac = ((uint64_t)in_rate << 32) / AUDIO_SAMPLE_RATE;
    /* Taps and cut-off: going down, both follow the lower rate. */
    uint64_t taps = TAPS_UP;
    double cutoff = 0.5;
    if (in_rate > AUDIO_SAMPLE_RATE) {
        taps = (uint64_t)TAPS_UP * in_rate / AUDIO_SAMPLE_RATE;
        cutoff = 0.5 * AUDIO_SAMPLE_RATE / in_rate;
    }
    taps = (taps + 3) & ~3ull;
    if (taps > RS_MAX_TAPS)
        taps = RS_MAX_TAPS;
    rs->taps = (uint32_t)taps;
    /* The pass band ends a little before the cut-off, the stop band a
     * little after: centre the transition just below Nyquist. */
    cutoff *= in_rate < AUDIO_SAMPLE_RATE ? 0.995 : 0.94;
    if (!reuse) {
        size_t rows = rs->phases + (rs->exact ? 0 : 1);
        rs->coef = malloc(rows * rs->taps * sizeof(int32_t));
        if (rs->coef == NULL)
            return -ENOMEM;
        const double pi = 3.14159265358979323846;
        double sin_k[RS_MAX_TAPS], cos_k[RS_MAX_TAPS];
        double w = 2.0 * pi * cutoff, half = (double)rs->taps / 2.0;
        for (uint32_t k = 0; k < rs->taps; k++) {
            double j = (double)k - (half - 1.0);
            sin_k[k] = music_sin(w * j);
            cos_k[k] = music_cos(w * j);
        }
        double window0 = kaiser(0);
        for (size_t p = 0; p < rows; p++) {
            double frac = (double)p / (rs->exact ? L : PHASES_ODD);
            make_row(rs->coef + p * rs->taps, rs->taps, frac, cutoff, sin_k, cos_k, window0);
        }
    }
    resampler_reset(rs);
    return 0;
}

size_t resampler_out_max(const struct resampler *rs, size_t in_frames)
{
    if (rs->bypass)
        return in_frames;
    return (size_t)(((uint64_t)in_frames + rs->taps) * AUDIO_SAMPLE_RATE / rs->in_rate) + 2;
}

uint32_t resampler_delay(const struct resampler *rs)
{
    if (rs->bypass)
        return 0;
    return (uint32_t)((uint64_t)(rs->taps / 2) * AUDIO_SAMPLE_RATE / rs->in_rate);
}

/* --------------------------------------------------------- the work -- */

static inline int32_t clamp_sample(int64_t v)
{
    return v > SAMPLE_CLAMP ? SAMPLE_CLAMP : v < -SAMPLE_CLAMP ? -SAMPLE_CLAMP : (int32_t)v;
}

/* Q23 to 16 bits, rounded and clipped. */
static inline int16_t to16(int64_t v)
{
    v = (v + 128) >> 8;
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
}

/* One input frame folded to stereo (Q23). */
static inline void fold(const struct resampler *rs, const int32_t *in, int32_t *l, int32_t *r)
{
    if (rs->channels == 2) {
        *l = clamp_sample(in[0]);
        *r = clamp_sample(in[1]);
    } else if (rs->channels == 1) {
        *l = *r = clamp_sample(in[0]);
    } else {
        int64_t a = 0, b = 0;
        for (int ch = 0; ch < rs->channels; ch++) {
            a += (int64_t)in[ch] * rs->mix_left[ch];
            b += (int64_t)in[ch] * rs->mix_right[ch];
        }
        *l = clamp_sample(a >> 14);
        *r = clamp_sample(b >> 14);
    }
}

/* Make every output the history allows; returns how many. */
static size_t run(struct resampler *rs, int16_t *out, size_t out_max)
{
    size_t made = 0;
    uint32_t taps = rs->taps;
    /* Output needs inputs base .. base + taps - 1, where base is the
     * integer input position (counted in hist), so: base + taps <= len. */
    while (made < out_max) {
        uint32_t base;
        const int32_t *c0, *c1 = NULL;
        uint32_t blend = 0;
        if (rs->exact) {
            base = rs->ipos;
            c0 = rs->coef + (size_t)rs->phase * taps;
        } else {
            base = (uint32_t)(rs->pos_frac >> 32);
            uint32_t f = (uint32_t)rs->pos_frac;            /* 0.32 */
            uint32_t p = f >> 22;                           /* 1024 phases */
            blend = (f >> 6) & 0xFFFF;                      /* 0.16 between */
            c0 = rs->coef + (size_t)p * taps;
            c1 = c0 + taps;
        }
        if (base + taps > rs->hist_len)
            break;
        const int32_t *xl = rs->hist[0] + base, *xr = rs->hist[1] + base;
        int64_t sl = 0, sr = 0;
        if (c1 == NULL) {
            for (uint32_t k = 0; k < taps; k++) {
                sl += (int64_t)xl[k] * c0[k];
                sr += (int64_t)xr[k] * c0[k];
            }
        } else {
            for (uint32_t k = 0; k < taps; k++) {
                int32_t c = c0[k] + (int32_t)(((int64_t)(c1[k] - c0[k]) * blend) >> 16);
                sl += (int64_t)xl[k] * c;
                sr += (int64_t)xr[k] * c;
            }
        }
        out[2 * made] = to16(sl >> 28);
        out[2 * made + 1] = to16(sr >> 28);
        made++;
        if (rs->exact) {
            rs->phase += rs->step;
            while (rs->phase >= rs->out_per_in) {
                rs->phase -= rs->out_per_in;
                rs->ipos++;
            }
        } else {
            rs->pos_frac += rs->step_frac;
        }
    }
    return made;
}

/* Drop history no future output needs (keeps the buffer from filling). */
static void compact(struct resampler *rs)
{
    uint32_t base = rs->exact ? rs->ipos : (uint32_t)(rs->pos_frac >> 32);
    if (base == 0)
        return;
    if (base > rs->hist_len)
        base = rs->hist_len;
    uint32_t keep = rs->hist_len - base;
    memmove(rs->hist[0], rs->hist[0] + base, keep * sizeof(int32_t));
    memmove(rs->hist[1], rs->hist[1] + base, keep * sizeof(int32_t));
    rs->hist_len = keep;
    if (rs->exact)
        rs->ipos -= base;
    else
        rs->pos_frac -= (uint64_t)base << 32;
}

size_t resampler_process(struct resampler *rs, const int32_t *in, size_t frames,
                         int16_t *out, size_t out_max)
{
    size_t made = 0;
    if (rs->bypass) {
        size_t n = frames < out_max ? frames : out_max;
        for (size_t i = 0; i < n; i++) {
            int32_t l, r;
            fold(rs, in + i * rs->channels, &l, &r);
            out[2 * i] = to16(l);
            out[2 * i + 1] = to16(r);
        }
        return n;
    }
    size_t used = 0;
    while (used < frames || made < out_max) {
        /* Top up the history from the input. */
        uint32_t room = RS_HISTORY * 2 - rs->hist_len;
        size_t n = frames - used < room ? frames - used : room;
        for (size_t i = 0; i < n; i++)
            fold(rs, in + (used + i) * rs->channels, &rs->hist[0][rs->hist_len + i],
                 &rs->hist[1][rs->hist_len + i]);
        rs->hist_len += (uint32_t)n;
        used += n;
        size_t got = run(rs, out + 2 * made, out_max - made);
        made += got;
        compact(rs);
        if (n == 0 && got == 0)
            break;                              /* needs more input, or out is full */
    }
    return made;
}

size_t resampler_flush(struct resampler *rs, int16_t *out, size_t out_max)
{
    if (rs->bypass)
        return 0;
    /* Silence after the end lets the last real samples out. */
    static const int32_t zeros[RS_MAX_TAPS * DEC_MAX_CHANNELS];
    size_t made = resampler_process(rs, zeros, rs->taps / 2, out, out_max);
    return made;
}
