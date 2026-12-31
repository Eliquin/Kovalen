/*
 * audio.c - small helpers for playing sound (kovalen.h, abi/audio.h):
 * feeding the kernel's buffer, and making tones.
 *
 * THE POSITION (audio_stream_position)
 * The kernel's stream clock says how many frames had been heard
 * (played_frames) when the DMA position was read (time_ns), and how many
 * were thrown away by FLUSH (dropped_frames). Their sum is where the
 * stream's own timeline is - every frame ever written has a place on it -
 * and while the stream plays it moves on at the stream's rate, so the
 * reading is carried forward to the moment of the call. Never past the
 * last frame written: running dry, the sound stops there.
 *
 * MAKING A TONE
 * A tone is a sine wave: sample n of a tone of f Hz is
 *     amplitude * sin(2 * pi * f * n / 48000).
 * We keep the "phase" (where in the wave we are, 0..1) and add f / 48000
 * per sample. A bell-like sound adds a little of the double and triple
 * frequency (its "harmonics") and fades away exponentially: each sample a
 * tiny bit quieter than the one before.
 */
#include "kovalen.h"

/* sin(2 * pi * phase) for phase in [0, 1): range-reduced to [-pi/2, pi/2]
 * and a Taylor polynomial (error < 1e-5, far below what 16 bits hold). */
static float sine_of_phase(float phase)
{
    const float pi = 3.14159265358979f;
    float x = phase * 2.0f * pi;            /* 0 .. 2 pi */
    if (x > pi)
        x -= 2.0f * pi;                     /* -pi .. pi */
    if (x > pi / 2)
        x = pi - x;                         /* sin(pi - x) = sin(x) */
    else if (x < -pi / 2)
        x = -pi - x;
    float x2 = x * x;
    return x * (1.0f - x2 / 6.0f * (1.0f - x2 / 20.0f * (1.0f - x2 / 42.0f *
                (1.0f - x2 / 72.0f))));
}

static int16_t clamp16(float v)
{
    if (v > 32767.0f)
        return 32767;
    if (v < -32768.0f)
        return -32768;
    return (int16_t)v;
}

size_t audio_make_tone(int16_t *out, size_t frames, unsigned frequency, unsigned amplitude)
{
    float phase = 0, step = (float)frequency / AUDIO_SAMPLE_RATE;
    size_t fade = AUDIO_SAMPLE_RATE / 200;              /* 5 ms */
    for (size_t n = 0; n < frames; n++) {
        float gain = 1.0f;
        if (n < fade)
            gain = (float)n / fade;
        else if (frames - n < fade)
            gain = (float)(frames - n) / fade;
        int16_t v = clamp16(sine_of_phase(phase) * (float)amplitude * gain);
        out[2 * n] = out[2 * n + 1] = v;
        phase += step;
        if (phase >= 1.0f)
            phase -= 1.0f;
    }
    return frames;
}

/* One bell note added into `out` from frame `start`. */
static void add_bell(float *out, size_t frames, size_t start, float frequency, float amplitude)
{
    static const float harmonic[3] = { 1.0f, 0.35f, 0.12f };
    float phase[3] = { 0, 0, 0 };
    float envelope = amplitude;
    /* Fall to 1/e in 0.25 s: per sample multiply by e^(-1/12000), whose
     * series 1 - x + x^2/2 is exact enough for so small an x. */
    const float x = 1.0f / (0.25f * AUDIO_SAMPLE_RATE);
    const float decay = 1.0f - x + x * x / 2.0f;
    size_t attack = AUDIO_SAMPLE_RATE / 200;            /* 5 ms, no click */
    for (size_t n = start; n < frames; n++) {
        size_t t = n - start;
        float v = 0;
        for (int h = 0; h < 3; h++) {
            v += sine_of_phase(phase[h]) * harmonic[h];
            phase[h] += frequency * (float)(h + 1) / AUDIO_SAMPLE_RATE;
            while (phase[h] >= 1.0f)
                phase[h] -= 1.0f;
        }
        float gain = t < attack ? envelope * (float)t / attack : envelope;
        out[n] += v * gain;
        envelope *= decay;
    }
}

size_t audio_make_chime(int16_t *out, size_t max_frames)
{
    size_t frames = max_frames < AUDIO_CHIME_FRAMES ? max_frames : AUDIO_CHIME_FRAMES;
    float *mix = calloc(frames, sizeof(float));
    if (mix == NULL)
        return 0;
    add_bell(mix, frames, 0, 659.25f, 9000.0f);                     /* E5 */
    add_bell(mix, frames, AUDIO_SAMPLE_RATE * 3 / 10, 523.25f, 9000.0f);  /* C5 */
    size_t fade = AUDIO_SAMPLE_RATE / 50;                           /* last 20 ms */
    for (size_t n = 0; n < frames; n++) {
        float v = mix[n];
        if (frames - n < fade)
            v = v * (float)(frames - n) / fade;
        out[2 * n] = out[2 * n + 1] = clamp16(v);
    }
    free(mix);
    return frames;
}

static long real_play(const void *samples, size_t bytes)
{
    return audio_play(samples, bytes);
}

static int real_info(struct audio_info *info)
{
    return audio_info(info);
}

int audio_play_all_with(long (*play)(const void *, size_t), int (*info_of)(struct audio_info *),
                        const void *samples, size_t bytes, bool wait_until_played)
{
    const uint8_t *p = samples;
    /* A full buffer drains as it plays; one that stops draining (a
     * stalled controller) must not keep us here for ever (audit 14 L20):
     * with nothing taken for longer than what was queued takes to play
     * (queued / 192 ms: 48000 frames of 4 bytes a second) and a second
     * more, give up. */
    uint64_t last_taken = uptime_ms();
    while (bytes > 0) {
        long taken = play(p, bytes);
        if (taken < 0)
            return (int)taken;
        if (taken > 0) {
            p += taken;
            bytes -= (size_t)taken;
            last_taken = uptime_ms();
        } else {
            struct audio_info now;
            int err = info_of(&now);
            if (err < 0)
                return err;
            if (uptime_ms() - last_taken > now.queued_bytes / 192 + 1000)
                return -ETIMEDOUT;
        }
        if (bytes > 0)
            sleep_ms(20);                   /* full: let some of it play */
    }
    if (!wait_until_played)
        return 0;
    struct audio_info info;
    int err = info_of(&info);
    if (err < 0)
        return err;
    /* What is queued plays in queued / 192 ms (48000 frames of 4 bytes a
     * second); allow a second more before giving up on the hardware. */
    uint64_t deadline = uptime_ms() + info.queued_bytes / 192 + 1000;
    while (info.queued_bytes > 0) {
        if (uptime_ms() > deadline)
            return -ETIMEDOUT;
        sleep_ms(10);
        if ((err = info_of(&info)) < 0)
            return err;
    }
    return 0;
}

int audio_play_all(const void *samples, size_t bytes, bool wait_until_played)
{
    return audio_play_all_with(real_play, real_info, samples, bytes, wait_until_played);
}

int audio_stream_open_simple(unsigned channels, unsigned rate)
{
    struct audio_stream_config config = {
        .format = AUDIO_FORMAT_S16,
        .channels = channels,
        .rate = rate,
        .volume = AUDIO_VOLUME_MAX,
    };
    return audio_stream_open(&config);
}

int audio_stream_position(int stream, uint64_t *frames, uint64_t *now_ns,
                          struct audio_stream_status *status)
{
    struct audio_stream_status st;
    int err = audio_stream_status(stream, &st);
    if (err < 0)
        return err;
    uint64_t now = uptime_ns();
    uint64_t position = st.played_frames + st.dropped_frames;
    if ((st.flags & AUDIO_STREAM_FLAG_PLAYING) && now > st.time_ns && st.rate > 0) {
        uint64_t elapsed = now - st.time_ns;
        if (elapsed > 1000000000ull)
            elapsed = 1000000000ull;    /* (a stale reading: never guess far) */
        position += elapsed * st.rate / 1000000000ull;
        if (position > st.written_frames)
            position = st.written_frames;
    }
    *frames = position;
    if (now_ns != NULL)
        *now_ns = now;
    if (status != NULL)
        *status = st;
    return 0;
}
