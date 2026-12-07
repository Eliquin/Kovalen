/*
 * mixer_test.c - tests for the mixer's engine (mixer.c), on mixers of
 * their own that the tests turn by hand: no device, no thread, no
 * timing - so every output sample can be checked exactly against a
 * reference computed here independently (the resampler's straight line,
 * the gain, the clamp).
 */
#include "test/ktest.h"
#include "drivers/audio/mixer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

static int kernel_copy(void *to, const void *from, size_t bytes)
{
    memcpy(to, from, bytes);
    return 0;
}

static struct mixer_stream *new_stream(uint32_t format, uint32_t channels, uint32_t rate,
                                       uint32_t frames)
{
    struct mixer_stream *s = kzalloc(sizeof *s);
    if (s != NULL && mixer_stream_init(s, format, channels, rate, frames) < 0) {
        kfree(s);
        return NULL;
    }
    return s;
}

static void free_stream(struct mixer_stream *s)
{
    if (s == NULL)
        return;
    mixer_remove(s);
    mixer_stream_free(s);
    kfree(s);
}

static void put(struct mixer_stream *s, const void *frames, size_t count)
{
    mixer_stream_put(s, frames, count, kernel_copy);
}

/* The reference resampler: output frame i of a stream of `rate` whose
 * source samples are src[0..n) (one channel), the last one held. */
static int32_t reference(const int16_t *src, size_t n, uint32_t rate, uint64_t i)
{
    uint64_t pos = i * rate;
    uint64_t k = pos / 48000;
    int64_t phase = (int64_t)(pos % 48000);
    int32_t a = src[k];
    int32_t b = k + 1 < n ? src[k + 1] : a;
    int64_t d = (int64_t)(b - a) * phase;
    int64_t q = d >= 0 ? (d + 24000) / 48000 : -((-d + 24000) / 48000);
    return a + (int32_t)q;
}

static int32_t clamp16(int64_t v)
{
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int32_t)v;
}

KTEST(mixer_volume_curve_is_the_square)
{
    KCHECK_EQ(mixer_volume_gain(100), MIXER_GAIN_UNITY);
    KCHECK_EQ(mixer_volume_gain(50), MIXER_GAIN_UNITY / 4);
    KCHECK_EQ(mixer_volume_gain(0), 0);
    KCHECK_EQ(mixer_volume_gain(1000), MIXER_GAIN_UNITY);
}

KTEST(mixer_reads_float_samples_without_the_fpu)
{
    KCHECK_EQ(mixer_f32_to_s16(0x3f800000u), 32767);            /* 1.0 */
    KCHECK_EQ(mixer_f32_to_s16(0xbf800000u), -32768); /* -1.0 */
    KCHECK_EQ(mixer_f32_to_s16(0x3f000000u), 16384);            /* 0.5 */
    KCHECK_EQ(mixer_f32_to_s16(0xbe800000u), -8192);  /* -0.25 */
    KCHECK_EQ(mixer_f32_to_s16(0x00000000u), 0);
    KCHECK_EQ(mixer_f32_to_s16(0x80000000u), 0);                /* -0.0 */
    KCHECK_EQ(mixer_f32_to_s16(0x40000000u), 32767);            /* 2.0: clipped */
    KCHECK_EQ(mixer_f32_to_s16(0x7f800000u), 32767);            /* +inf */
    KCHECK_EQ(mixer_f32_to_s16(0xff800000u), -32768); /* -inf */
    KCHECK_EQ(mixer_f32_to_s16(0x7fc00000u), 0);                /* NaN: silence */
    KCHECK_EQ(mixer_f32_to_s16(0x33800000u), 0);                /* 6e-8: below a step */
    KCHECK_EQ(mixer_f32_to_s16(0x38000000u), 1);                /* 2^-15: one step */
}

KTEST(mixer_two_streams_at_different_rates_mix_to_the_exact_samples)
{
    enum { A_FRAMES = 3000, B_FRAMES = 1000, C_FRAMES = 400, OUT = 2600 };
    struct mixer m;
    mixer_init(&m);
    /* A: 48 kHz stereo, a different ramp on each side. B: 22050 Hz mono,
     * a saw. C: 8000 Hz mono float. */
    struct mixer_stream *a = new_stream(AUDIO_FORMAT_S16, 2, 48000, 4096);
    struct mixer_stream *b = new_stream(AUDIO_FORMAT_S16, 1, 22050, 4096);
    struct mixer_stream *c = new_stream(AUDIO_FORMAT_F32, 1, 8000, 1024);
    int16_t *sa = kmalloc(A_FRAMES * 4), *sb = kmalloc(B_FRAMES * 2), *cref = kmalloc(C_FRAMES * 2);
    uint32_t *sc = kmalloc(C_FRAMES * 4);
    int16_t *out = kmalloc(OUT * 4);
    KCHECK(a && b && c && sa && sb && sc && cref && out);
    if (!(a && b && c && sa && sb && sc && cref && out))
        goto done;
    for (int i = 0; i < A_FRAMES; i++) {
        sa[2 * i] = (int16_t)(i * 7 - 9000);
        sa[2 * i + 1] = (int16_t)(5000 - i * 3);
    }
    for (int i = 0; i < B_FRAMES; i++)
        sb[i] = (int16_t)((i % 50) * 160 - 4000);
    for (int i = 0; i < C_FRAMES; i++) {
        /* +-0.125 and +-0.0625: exact in float and in 16 bits. */
        static const uint32_t values[4] = { 0x3e000000u, 0xbe000000u, 0x3d800000u, 0xbd800000u };
        static const int16_t as16[4] = { 4096, -4096, 2048, -2048 };
        sc[i] = values[i % 4];
        cref[i] = as16[i % 4];
    }
    put(a, sa, A_FRAMES);
    put(b, sb, B_FRAMES);
    put(c, sc, C_FRAMES);
    mixer_add(&m, a);
    mixer_add(&m, b);
    mixer_add(&m, c);
    /* In odd pieces: the result must not depend on how it is cut. */
    size_t done_frames = 0;
    static const size_t pieces[] = { 1, 127, 128, 129, 500, 1000, 715 };
    for (size_t k = 0; k < sizeof pieces / sizeof pieces[0]; k++) {
        KCHECK(mixer_render(&m, out + 2 * done_frames, pieces[k]));
        done_frames += pieces[k];
    }
    KCHECK_EQ(done_frames, OUT);
    KCHECK_EQ(m.frame, OUT);
    int bad = 0;
    for (uint64_t i = 0; i < OUT; i++) {
        int32_t vb = i * 22050 / 48000 < B_FRAMES ? reference(sb, B_FRAMES, 22050, i) : 0;
        int32_t vc = i * 8000 / 48000 < C_FRAMES ? reference(cref, C_FRAMES, 8000, i) : 0;
        int32_t l = clamp16((int64_t)sa[2 * i] + vb + vc);
        int32_t r = clamp16((int64_t)sa[2 * i + 1] + vb + vc);
        if (out[2 * i] != l || out[2 * i + 1] != r) {
            if (bad++ == 0)
                KCHECK_EQ(i, (uint64_t)-1);     /* (names the first wrong frame) */
        }
    }
    KCHECK_EQ(bad, 0);
    /* B ran dry inside: its last frame held, then silence - without a
     * DRAIN that is an underrun. C ran dry too. A has more. */
    KCHECK_EQ(b->underruns, 1);
    KCHECK_EQ(c->underruns, 1);
    KCHECK_EQ(a->underruns, 0);
    KCHECK(!b->have_cur && mixer_stream_queued(b) == 0);
done:
    free_stream(a);
    free_stream(b);
    free_stream(c);
    kfree(sa); kfree(sb); kfree(sc); kfree(cref); kfree(out);
}

KTEST(mixer_saturates_instead_of_wrapping)
{
    struct mixer m;
    mixer_init(&m);
    struct mixer_stream *a = new_stream(AUDIO_FORMAT_S16, 1, 48000, 64);
    struct mixer_stream *b = new_stream(AUDIO_FORMAT_S16, 1, 48000, 64);
    KCHECK(a && b);
    if (!a || !b)
        goto done;
    int16_t loud[8] = { 30000, 30000, -30000, -30000, 32767, -32768, 20000, -20000 };
    int16_t more[8] = { 30000, 2767, -30000, -2768, 32767, -32768, -20000, 20000 };
    put(a, loud, 8);
    put(b, more, 8);
    mixer_add(&m, a);
    mixer_add(&m, b);
    int16_t out[16];
    mixer_render(&m, out, 8);
    static const int16_t expect[8] = { 32767, 32767, -32768, -32768, 32767, -32768, 0, 0 };
    for (int i = 0; i < 8; i++) {
        KCHECK_EQ(out[2 * i], expect[i]);
        KCHECK_EQ(out[2 * i + 1], expect[i]);
    }
done:
    free_stream(a);
    free_stream(b);
}

static int32_t scaled(int32_t x, uint32_t gain)
{
    return (int32_t)(((int64_t)x * gain + 32768) >> 16);
}

KTEST(mixer_stream_volume_mute_and_program_gain)
{
    struct mixer m;
    mixer_init(&m);
    struct mixer_stream *s = new_stream(AUDIO_FORMAT_S16, 2, 48000, 4096);
    KCHECK(s != NULL);
    if (s == NULL)
        return;
    int16_t *in = kmalloc(2000 * 4), *out = kmalloc(2000 * 4);
    KCHECK(in && out);
    if (!in || !out)
        goto done;
    for (int i = 0; i < 2000; i++) {
        in[2 * i] = (int16_t)(12000 - i * 11);
        in[2 * i + 1] = (int16_t)(-7001 + i * 5);
    }
    /* Volume 50 and a program at 50 % before the first frame: from the
     * start at exactly a quarter of a quarter (no glide in). */
    s->volume = 50;
    s->extra_gain = mixer_volume_gain(50);
    put(s, in, 2000);
    mixer_add(&m, s);
    mixer_render(&m, out, 500);
    uint32_t g = (uint32_t)((uint64_t)mixer_volume_gain(50) * mixer_volume_gain(50) >> 16);
    int bad = 0;
    for (int i = 0; i < 500; i++)
        bad += out[2 * i] != scaled(in[2 * i], g) || out[2 * i + 1] != scaled(in[2 * i + 1], g);
    KCHECK_EQ(bad, 0);

    /* Back to full: it glides up over MIXER_RAMP_FRAMES, never jumps,
     * then is exact. */
    s->volume = 100;
    s->extra_gain = MIXER_GAIN_UNITY;
    mixer_render(&m, out, 500);
    int32_t step_max = (int32_t)(MIXER_GAIN_UNITY / MIXER_RAMP_FRAMES);
    for (int i = 0; i < 500; i++) {
        int32_t want = in[2 * (500 + i)];
        if (i >= (int)MIXER_RAMP_FRAMES)
            bad += out[2 * i] != want;
        else
            bad += out[2 * i] > (int32_t)(((int64_t)want * (g + (uint32_t)step_max * (i + 1)) >> 16) + 1);
    }
    KCHECK_EQ(bad, 0);

    /* The master's gain counts too. */
    m.master_gain = MIXER_GAIN_UNITY / 4;
    mixer_render(&m, out, 500);
    for (int i = (int)MIXER_RAMP_FRAMES; i < 500; i++)
        bad += out[2 * i] != scaled(in[2 * (1000 + i)], MIXER_GAIN_UNITY / 4);
    KCHECK_EQ(bad, 0);

    /* Muted: glides down to nothing, and stays exactly nothing, while the
     * stream goes on being played (time does not stop). */
    s->muted = true;
    uint64_t consumed = s->consumed;
    mixer_render(&m, out, 400);
    for (int i = (int)MIXER_RAMP_FRAMES; i < 400; i++)
        bad += out[2 * i] != 0 || out[2 * i + 1] != 0;
    KCHECK_EQ(bad, 0);
    KCHECK_EQ(s->consumed, consumed + 400);
done:
    free_stream(s);
    kfree(in);
    kfree(out);
}

/* For each rate: after n output frames exactly 1 + floor(n * rate /
 * 48000) source frames are taken, and the clock is at n * rate - for as
 * long as it runs (`seconds` of sound, fed and mixed 10 ms at a time). */
static int check_rate_accounting(uint32_t rate, uint32_t seconds)
{
    struct mixer m;
    mixer_init(&m);
    struct mixer_stream *s = new_stream(AUDIO_FORMAT_S16, 1, rate, 2048);
    int16_t *silence = kzalloc(2048 * 2);
    int16_t *out = kmalloc(480 * 4);
    int errors = 0;
    if (s == NULL || silence == NULL || out == NULL) {
        errors = 1;
        goto done;
    }
    mixer_add(&m, s);
    /* (One frame more than is played: the last never runs dry.) */
    uint64_t fed = 0, total = (uint64_t)rate * seconds + 1;
    for (uint64_t n = 480; n <= 48000ull * seconds; n += 480) {
        /* Keep it fed (never dry: that would be an underrun). */
        size_t room = mixer_stream_room(s);
        size_t give = total - fed < room ? (size_t)(total - fed) : room;
        put(s, silence, give);
        fed += give;
        mixer_render(&m, out, 480);
        uint64_t taken = 1 + n * rate / 48000;
        if (taken > total)
            taken = total;
        if (s->consumed != taken || s->play_pos != n * rate) {
            errors++;
            break;
        }
    }
    if (s->underruns != 0)
        errors++;
done:
    free_stream(s);
    kfree(silence);
    kfree(out);
    return errors;
}

KTEST(mixer_resampler_takes_exact_frames_without_drift)
{
    KCHECK_EQ(check_rate_accounting(44100, 60), 0);     /* a minute of CD sound */
    KCHECK_EQ(check_rate_accounting(22050, 5), 0);
    KCHECK_EQ(check_rate_accounting(11025, 5), 0);
    KCHECK_EQ(check_rate_accounting(8000, 5), 0);
    KCHECK_EQ(check_rate_accounting(32000, 5), 0);
    KCHECK_EQ(check_rate_accounting(47999, 5), 0);      /* the nastiest ratio */
    KCHECK_EQ(check_rate_accounting(48000, 5), 0);
}

KTEST(mixer_underrun_gives_silence_and_is_counted)
{
    struct mixer m;
    mixer_init(&m);
    struct mixer_stream *s = new_stream(AUDIO_FORMAT_S16, 2, 48000, 1024);
    KCHECK(s != NULL);
    if (s == NULL)
        return;
    int16_t in[200 * 2], out[300 * 2];
    for (int i = 0; i < 400; i++)
        in[i] = 1000;
    put(s, in, 100);
    mixer_add(&m, s);
    KCHECK(mixer_has_work(&m));
    memset(out, 0x55, sizeof out);                  /* not left over: written */
    mixer_render(&m, out, 300);
    int bad = 0;
    for (int i = 0; i < 300; i++)
        bad += out[2 * i] != (i < 100 ? 1000 : 0) || out[2 * i + 1] != (i < 100 ? 1000 : 0);
    KCHECK_EQ(bad, 0);
    KCHECK_EQ(s->underruns, 1);
    KCHECK(!mixer_has_work(&m));
    /* More comes: it plays at once, and running dry again counts again. */
    put(s, in, 50);
    mixer_render(&m, out, 100);
    KCHECK_EQ(out[0], 1000);
    KCHECK_EQ(out[2 * 49], 1000);
    KCHECK_EQ(out[2 * 50], 0);
    KCHECK_EQ(s->underruns, 2);
    /* Draining: running dry is the end, not an underrun. */
    put(s, in, 50);
    s->draining = true;
    mixer_render(&m, out, 100);
    KCHECK_EQ(s->underruns, 2);
    free_stream(s);
}

KTEST(mixer_pause_resume_and_flush)
{
    struct mixer m;
    mixer_init(&m);
    struct mixer_stream *s = new_stream(AUDIO_FORMAT_S16, 1, 48000, 8192);
    int16_t *in = kmalloc(8000 * 2), *out = kmalloc(2000 * 4);
    KCHECK(s && in && out);
    if (!s || !in || !out)
        goto done;
    for (int i = 0; i < 8000; i++)
        in[i] = 10000;
    put(s, in, 8000);
    mixer_add(&m, s);
    mixer_render(&m, out, 100);
    KCHECK_EQ(out[198], 10000);

    /* Pause: a fade of MIXER_FADE_FRAMES that only goes down, then
     * silence; nothing more is taken and the clock stands still. */
    mixer_stream_pause(s, true);
    mixer_render(&m, out, 1000);
    int bad = 0;
    for (int i = 1; i < (int)MIXER_FADE_FRAMES; i++)
        bad += out[2 * i] > out[2 * (i - 1)];
    for (int i = (int)MIXER_FADE_FRAMES; i < 1000; i++)
        bad += out[2 * i] != 0;
    KCHECK_EQ(bad, 0);
    KCHECK(out[0] < 10000 && out[0] > 9900);
    KCHECK(s->paused);
    uint64_t consumed = s->consumed, pos = s->play_pos;
    KCHECK_EQ(consumed, 100 + MIXER_FADE_FRAMES + 1);
    KCHECK(!mixer_has_work(&m));
    mixer_render(&m, out, 500);
    KCHECK_EQ(s->consumed, consumed);
    KCHECK_EQ(s->play_pos, pos);

    /* Resume: fades back in from silence, then the samples as they are. */
    mixer_stream_pause(s, false);
    mixer_render(&m, out, 500);
    KCHECK(out[0] < 100);
    for (int i = 1; i < (int)MIXER_RAMP_FRAMES; i++)
        bad += out[2 * i] < out[2 * (i - 1)];
    for (int i = (int)MIXER_RAMP_FRAMES; i < 500; i++)
        bad += out[2 * i] != 10000;
    KCHECK_EQ(bad, 0);

    /* Flush with a 48-frame fade: the newest frames are thrown away and
     * counted; the fade plays; then silence; the next write plays at once
     * at full volume. */
    uint64_t queued = mixer_stream_queued(s);
    uint64_t dropped = mixer_stream_flush(s, 48);
    KCHECK_EQ(dropped, queued - 47);
    KCHECK_EQ(s->dropped, dropped);
    mixer_render(&m, out, 200);
    for (int i = 1; i < 48; i++)
        bad += out[2 * i] > out[2 * (i - 1)];
    for (int i = 48; i < 200; i++)
        bad += out[2 * i] != 0;
    KCHECK_EQ(bad, 0);
    KCHECK_EQ(mixer_stream_queued(s), 0);
    put(s, in, 10);
    mixer_render(&m, out, 10);
    KCHECK_EQ(out[0], 10000);
    KCHECK_EQ(out[18], 10000);

    /* A paused stream flushes at once (it is silent anyway). */
    put(s, in, 100);
    mixer_stream_pause(s, true);
    mixer_render(&m, out, 300);
    KCHECK(s->paused);
    KCHECK(mixer_stream_flush(s, 48) > 0);
    KCHECK_EQ(mixer_stream_queued(s), 0);

    /* Closing a silent stream: dead at once; a playing one fades first. */
    mixer_stream_close(s);
    KCHECK(s->dead);
done:
    free_stream(s);
    kfree(in);
    kfree(out);
}

KTEST(mixer_flush_keeps_what_is_written_during_its_fade)
{
    /* A program flushes and at once writes the next sound: the fade plays
     * only the old frames, and the new ones all play after it - none is
     * thrown away with the old (audit 2). */
    struct mixer m;
    mixer_init(&m);
    struct mixer_stream *s = new_stream(AUDIO_FORMAT_S16, 1, 48000, 8192);
    int16_t *in = kmalloc(8000 * 2), *out = kmalloc(2000 * 4);
    KCHECK(s && in && out);
    if (!s || !in || !out)
        goto done;
    for (int i = 0; i < 8000; i++)
        in[i] = 10000;
    put(s, in, 8000);
    mixer_add(&m, s);
    mixer_render(&m, out, 100);
    uint64_t dropped = mixer_stream_flush(s, 48);
    KCHECK(dropped > 0);
    for (int i = 0; i < 20; i++)
        in[i] = 5000;
    put(s, in, 20);                     /* during the fade */
    mixer_render(&m, out, 200);
    /* The fade goes down (old frames only, never the new 5000s)... */
    int start = 1;
    while (start < 180 && out[2 * start] != 5000)
        start++;
    /* (from the next chunk the mixer mixes; silence between) */
    KCHECK(start >= 40 && start <= 180);
    int bad = 0;
    for (int i = 1; i < start; i++)
        bad += out[2 * i] > out[2 * (i - 1)] || out[2 * i] > 10000;
    /* ...then all 20 new frames play, at once at full volume. */
    for (int i = start; i < start + 20 && i < 200; i++)
        bad += out[2 * i] != 5000;
    for (int i = start + 20; i < 200; i++)
        bad += out[2 * i] != 0;
    KCHECK_EQ(bad, 0);
    KCHECK_EQ(mixer_stream_queued(s), 0);
done:
    free_stream(s);
    kfree(in);
    kfree(out);
}

KTEST(mixer_closing_a_playing_stream_fades_it_out)
{
    struct mixer m;
    mixer_init(&m);
    struct mixer_stream *s = new_stream(AUDIO_FORMAT_S16, 1, 24000, 4096);
    KCHECK(s != NULL);
    if (s == NULL)
        return;
    int16_t *in = kmalloc(2000 * 2), *out = kmalloc(1000 * 4);
    KCHECK(in && out);
    if (!in || !out)
        goto done;
    for (int i = 0; i < 2000; i++)
        in[i] = -8000;
    put(s, in, 2000);
    mixer_add(&m, s);
    mixer_render(&m, out, 100);
    mixer_stream_close(s);
    KCHECK(!s->dead && s->closing);
    mixer_render(&m, out, 1000);
    KCHECK(s->dead);
    int bad = 0;
    for (int i = 1; i < (int)MIXER_FADE_FRAMES; i++)
        bad += out[2 * i] < out[2 * (i - 1)];       /* (negative: rising to 0) */
    for (int i = (int)MIXER_FADE_FRAMES; i < 1000; i++)
        bad += out[2 * i] != 0;
    KCHECK_EQ(bad, 0);
    KCHECK(!mixer_has_work(&m));
done:
    free_stream(s);
    kfree(in);
    kfree(out);
}

KTEST(mixer_clock_follows_what_was_played)
{
    struct mixer m;
    mixer_init(&m);
    struct mixer_stream *s = new_stream(AUDIO_FORMAT_S16, 2, 24000, 4096);
    KCHECK(s != NULL);
    if (s == NULL)
        return;
    int16_t *in = kzalloc(1000 * 4), *out = kmalloc(1000 * 4);
    KCHECK(in && out);
    if (!in || !out)
        goto done;
    mixer_add(&m, s);
    mixer_skip(&m, 1000);                           /* the device ran before */
    put(s, in, 1000);
    mixer_render(&m, out, 480);                     /* output frames 1000-1479 */
    KCHECK_EQ(mixer_stream_position(s, 1000), 0);
    KCHECK_EQ(mixer_stream_position(s, 1240), 240ull * 24000);
    KCHECK_EQ(mixer_stream_position(s, 1480), 480ull * 24000);
    KCHECK_EQ(mixer_stream_position(s, 500), 0);    /* before it started */
    /* A gap (an underrun skip) and a pause: the position holds still. */
    mixer_skip(&m, 100);                            /* 1480-1579: not played */
    mixer_render(&m, out, 100);                     /* 1580-1679 */
    KCHECK_EQ(mixer_stream_position(s, 1530), 480ull * 24000);
    KCHECK_EQ(mixer_stream_position(s, 1630), 530ull * 24000);
    mixer_stream_pause(s, true);
    mixer_render(&m, out, 1000);
    uint64_t at_pause = s->play_pos;
    KCHECK_EQ(at_pause, (580ull + MIXER_FADE_FRAMES) * 24000);
    KCHECK_EQ(mixer_stream_position(s, 2600), at_pause);
    /* Played frames in its own rate: position / 48000. */
    KCHECK_EQ(mixer_stream_position(s, 1240) / MIXER_RATE, 120);
done:
    free_stream(s);
    kfree(in);
    kfree(out);
}
