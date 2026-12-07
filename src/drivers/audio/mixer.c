/*
 * mixer.c - the sound mixer's engine (mixer.h): streams of any rate and
 * format in, one stream of 48 kHz 16-bit stereo frames out.
 *
 * WHAT HAPPENS TO A SAMPLE
 *   program -> its stream's RING (its own format) -> the RESAMPLER (to
 *   48 kHz, two channels, 32-bit integers) -> its GAIN (the stream's
 *   volume, its program's, the master if the device has none of its
 *   own) -> SUMMED with every other stream -> SATURATED to 16 bits -> the
 *   device's buffer (audio.c).
 *
 * THE RING
 * Each stream has a ring of ring_frames frames. Two 64-bit counters that
 * only grow say what is in it: `written` (frames the program put in) and
 * `consumed` (frames the mixer took out); frame n lives at n %
 * ring_frames. The program's thread writes the free part [written,
 * consumed + ring_frames) and then moves `written` on (a release store);
 * the mixer reads [consumed, written) and moves `consumed` on. Each side
 * only reads the other's counter (acquire loads), so a program can copy
 * its samples in - which may fault and sleep on a page of its memory -
 * without holding the mixer up. Flushing is the one change to both: it
 * is done with both the mixer lock and the stream's write lock held.
 *
 * THE RESAMPLER
 * A stream of R frames a second (8000..48000) becomes 48000. Every output
 * frame lies between two source frames, `cur` and the next one in the
 * ring, at phase / 48000 of the way, and is the straight line between
 * them (linear interpolation):
 *
 *      out = cur + (next - cur) * phase / 48000      (rounded to nearest)
 *
 * After each output frame the phase grows by R; when it reaches 48000 we
 * step to the next source frame and subtract 48000. Everything is whole
 * numbers - no running fraction that rounds a little each time - so after
 * any number of output frames n exactly 1 + floor(n * R / 48000) source
 * frames have been taken: no drift, ever (a KTEST runs it for minutes of
 * sound). If the next frame is not there yet (the ring ran dry), the last
 * one is held: the stream finishes what it has, then stops.
 *
 * Upsampling only (all rates are at most 48 kHz), so there is nothing
 * above the old Nyquist frequency to alias; a straight line leaves faint
 * images of the sound above it, which a longer filter would remove. Music
 * resamples with its own better filter and gives 48 kHz.
 *
 * Formats: 16-bit signed (as is) and 32-bit float, read without the FPU
 * (the kernel never uses it): the float's exponent and mantissa are
 * turned into a whole number by shifting (mixer_f32_to_s16). Mono is
 * played on both channels.
 *
 * GAIN
 * In 1/65536ths. A volume v (0..100) is v*v/10000 of full (the master's
 * curve, audio.c): 50 % is a quarter, about -12 dB. A stream's gain is
 * its volume x its program's x the software master. A change of volume
 * does not jump - a jump in loudness is a click - but glides over
 * MIXER_RAMP_FRAMES frames. Pausing, flushing and closing fade out over a
 * few ms first (fade_left / fade_total), and resuming fades in.
 *
 * SUMMING: in 32 bits (16 streams at full scale cannot overflow), then
 * clamped to -32768..32767: too loud becomes flat-topped, never wraps
 * round to the opposite sign (which is a loud crack).
 *
 * THE CLOCK
 * A video player needs to know which frame of its stream is being heard
 * now. play_pos counts what the stream has played, in source frames x
 * 48000 (it grows by R per output frame), and the stream remembers the
 * last few SEGMENTS of output frames during which it played without a
 * break. Given the output frame the device is at (audio.c reads it from
 * the hardware), mixer_stream_position finds its segment and the place
 * in it: pos + (frame - start) * R. Between segments (a pause, running
 * dry, an underrun) the position holds still, as the sound did.
 */
#include "drivers/audio/mixer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"

#define CHUNK 128                   /* output frames summed at a time */

uint32_t mixer_volume_gain(unsigned volume)
{
    if (volume > 100)
        volume = 100;
    return (uint32_t)((uint64_t)volume * volume * MIXER_GAIN_UNITY / 10000);
}

void mixer_init(struct mixer *m)
{
    list_init(&m->streams);
    m->master_gain = MIXER_GAIN_UNITY;
    m->frame = 0;
}

static uint32_t frame_bytes_of(uint32_t format, uint32_t channels)
{
    return (format == AUDIO_FORMAT_F32 ? 4u : 2u) * channels;
}

int mixer_stream_init(struct mixer_stream *s, uint32_t format, uint32_t channels,
                      uint32_t rate, uint32_t ring_frames)
{
    if ((format != AUDIO_FORMAT_S16 && format != AUDIO_FORMAT_F32) ||
        (channels != 1 && channels != 2) ||
        rate < AUDIO_STREAM_RATE_MIN || rate > AUDIO_STREAM_RATE_MAX || ring_frames == 0)
        return -EINVAL;
    s->format = format;
    s->channels = channels;
    s->rate = rate;
    s->frame_bytes = frame_bytes_of(format, channels);
    s->ring = kmalloc((size_t)ring_frames * s->frame_bytes);
    if (s->ring == NULL)
        return -ENOMEM;
    s->ring_frames = ring_frames;
    s->volume = 100;
    s->extra_gain = MIXER_GAIN_UNITY;
    s->fresh = true;
    s->count_underruns = true;
    list_node_init(&s->node);
    return 0;
}

void mixer_stream_free(struct mixer_stream *s)
{
    kfree(s->ring);
    s->ring = NULL;
}

void mixer_add(struct mixer *m, struct mixer_stream *s)
{
    list_push_back(&m->streams, &s->node);
}

void mixer_remove(struct mixer_stream *s)
{
    if (list_node_linked(&s->node))
        list_remove(&s->node);
}

/* ------------------------------------------------- the producer's side -- */

static uint64_t load(const uint64_t *counter)
{
    return __atomic_load_n(counter, __ATOMIC_ACQUIRE);
}

uint64_t mixer_stream_queued(const struct mixer_stream *s)
{
    return load(&s->written) - load(&s->consumed);
}

size_t mixer_stream_room(const struct mixer_stream *s)
{
    uint64_t queued = mixer_stream_queued(s);
    return queued >= s->ring_frames ? 0 : (size_t)(s->ring_frames - queued);
}

int mixer_stream_put(struct mixer_stream *s, const void *source, size_t frames,
                     int (*copy)(void *to, const void *from, size_t bytes))
{
    KASSERT(frames <= mixer_stream_room(s));
    uint64_t at = s->written % s->ring_frames;
    size_t first = s->ring_frames - at < frames ? (size_t)(s->ring_frames - at) : frames;
    const uint8_t *from = source;
    int err = copy(s->ring + at * s->frame_bytes, from, first * s->frame_bytes);
    if (err == 0 && frames > first)
        err = copy(s->ring, from + first * s->frame_bytes, (frames - first) * s->frame_bytes);
    if (err < 0)
        return err;
    __atomic_store_n(&s->written, s->written + frames, __ATOMIC_RELEASE);
    __atomic_store_n(&s->accepted, s->accepted + frames, __ATOMIC_RELAXED);
    return 0;
}

/* ------------------------------------------------------ reading frames -- */

int32_t mixer_f32_to_s16(uint32_t bits)
{
    uint32_t exponent = (bits >> 23) & 0xFF;
    uint32_t mantissa = bits & 0x7FFFFF;
    int32_t magnitude;
    if (exponent == 0xFF)
        magnitude = mantissa != 0 ? 0 : 32768;      /* NaN: silence; inf: full */
    else if (exponent == 0)
        magnitude = 0;                              /* zero, or far below 1 LSB */
    else {
        /* value * 32768 = (1.mantissa << 23) * 2^(exponent - 127 - 23 + 15) */
        int shift = (int)exponent - 135;
        uint32_t m = mantissa | 0x800000;
        if (shift >= 0)
            magnitude = 32768;                      /* >= 256.0: clamp */
        else if (shift < -24)
            magnitude = 0;
        else {
            uint32_t v = (m + (1u << (-shift - 1))) >> -shift;   /* rounded */
            magnitude = v > 32768 ? 32768 : (int32_t)v;
        }
    }
    int32_t value = (bits >> 31) ? -magnitude : magnitude;
    return value > 32767 ? 32767 : value;
}

static void read_frame(const struct mixer_stream *s, uint32_t index, int32_t out[2])
{
    const uint8_t *p = s->ring + (size_t)index * s->frame_bytes;
    if (s->format == AUDIO_FORMAT_S16) {
        int16_t l, r;
        memcpy(&l, p, 2);
        r = l;
        if (s->channels == 2)
            memcpy(&r, p + 2, 2);
        out[0] = l;
        out[1] = r;
    } else {
        uint32_t l, r;
        memcpy(&l, p, 4);
        r = l;
        if (s->channels == 2)
            memcpy(&r, p + 4, 4);
        out[0] = mixer_f32_to_s16(l);
        out[1] = mixer_f32_to_s16(r);
    }
}

/* Take the next frame of the ring as `cur`. False: the ring is empty. */
/* Where the frames this stream may play now end: a flush's fade plays
 * only what was there at the flush - what the owner writes after it is
 * kept for after the fade (audit 2). */
static uint64_t readable_end(const struct mixer_stream *s)
{
    uint64_t written = load(&s->written);
    if ((s->fade_actions & MIXER_FADE_STOP) && written > s->fade_stop_at)
        written = s->fade_stop_at;
    return written;
}

static bool take_next(struct mixer_stream *s)
{
    if (readable_end(s) == s->consumed)
        return false;
    read_frame(s, s->read_index, s->cur);
    s->read_index = s->read_index + 1 == s->ring_frames ? 0 : s->read_index + 1;
    __atomic_store_n(&s->consumed, s->consumed + 1, __ATOMIC_RELEASE);
    return true;
}

/* Throw away everything in the ring (both locks held: mixer.h). */
static uint64_t discard(struct mixer_stream *s)
{
    uint64_t written = load(&s->written);
    uint64_t n = written - s->consumed;
    __atomic_store_n(&s->consumed, written, __ATOMIC_RELEASE);
    s->read_index = (uint32_t)(written % s->ring_frames);
    s->dropped += n;
    return n;
}

/* Throw away what is left of the frames written before a flush - not
 * what came after it (both locks held). */
static void discard_to(struct mixer_stream *s, uint64_t end)
{
    if (end <= s->consumed)
        return;
    s->dropped += end - s->consumed;
    __atomic_store_n(&s->consumed, end, __ATOMIC_RELEASE);
    s->read_index = (uint32_t)(end % s->ring_frames);
}

/* Let go of the frame being played (a flush or close cut it short): it
 * counts as thrown away, not played, and play_pos goes back to the start
 * of it, so played + dropped stays exactly what was written and the next
 * frame starts on a whole frame. The clock never shows the step back:
 * what it reports stays inside that frame (played_frames does not move),
 * and the next output starts a new segment (note_output). */
static void drop_current(struct mixer_stream *s)
{
    if (s->have_cur) {
        s->have_cur = false;
        s->dropped++;
    }
    s->play_pos -= s->play_pos % MIXER_RATE;
    s->phase = 0;
    s->fresh = true;
}

/* ------------------------------------------------------------- mixing -- */

static int32_t interpolate(int32_t a, int32_t b, uint32_t phase)
{
    int64_t d = (int64_t)(b - a) * phase;
    int64_t q = d >= 0 ? (d + MIXER_RATE / 2) / MIXER_RATE : -((-d + MIXER_RATE / 2) / MIXER_RATE);
    return a + (int32_t)q;
}

static int32_t apply_gain(int32_t sample, uint32_t gain)
{
    return (int32_t)(((int64_t)sample * gain + MIXER_GAIN_UNITY / 2) >> 16);
}

static uint32_t target_gain(const struct mixer *m, const struct mixer_stream *s)
{
    if (s->muted)
        return 0;
    uint64_t g = (uint64_t)mixer_volume_gain(s->volume) * s->extra_gain >> 16;
    return (uint32_t)(g * m->master_gain >> 16);
}

/* A fade-out has ended (or the stream ran dry during one): do what it
 * was for. */
static void finish_fade(struct mixer_stream *s)
{
    uint32_t actions = s->fade_actions;
    s->fade_left = s->fade_total = 0;
    s->fade_actions = 0;
    if (actions & MIXER_FADE_CLOSE) {
        discard(s);
        drop_current(s);
    } else if (actions & MIXER_FADE_STOP) {
        discard_to(s, s->fade_stop_at);  /* what came after plays next */
        drop_current(s);
    }
    if (actions & MIXER_FADE_PAUSE)
        s->paused = true;
    if (actions & MIXER_FADE_CLOSE)
        s->dead = true;
}

/* Output frame `frame` comes from this stream: extend its segment or
 * start a new one. */
static void note_output(struct mixer_stream *s, uint64_t frame)
{
    /* A new segment when the output is not continuous, or when the
     * stream's position moved (drop_current). */
    const struct mixer_segment *g = s->seg_count ? &s->seg[s->seg_count - 1] : NULL;
    if (!g || s->last_out != frame || g->pos + (frame - g->start) * s->rate != s->play_pos) {
        if (s->seg_count > 0)
            s->seg[s->seg_count - 1].end = s->last_out;
        if (s->seg_count == MIXER_SEGMENTS) {
            memmove(&s->seg[0], &s->seg[1], (MIXER_SEGMENTS - 1) * sizeof s->seg[0]);
            s->seg_count--;
        }
        s->seg[s->seg_count++] = (struct mixer_segment){ frame, frame, s->play_pos };
    }
    s->last_out = frame + 1;
}

/* Add up to n frames of `s` into acc (output frames from `frame` on).
 * True if it played at all. */
static bool stream_mix(const struct mixer *m, struct mixer_stream *s, int32_t *acc, size_t n,
                       uint64_t frame)
{
    if (s->dead || s->paused)
        return false;
    uint32_t target = target_gain(m, s);
    const uint32_t step = MIXER_GAIN_UNITY / MIXER_RAMP_FRAMES;
    bool played = false;
    for (size_t i = 0; i < n; i++) {
        if (!s->have_cur) {
            if (!take_next(s))
                break;
            s->have_cur = true;
            if (s->fresh) {
                s->gain_now = target;
                s->fresh = false;
            }
        }
        int32_t next[2];
        if (readable_end(s) != s->consumed)
            read_frame(s, s->read_index, next);
        else
            next[0] = s->cur[0], next[1] = s->cur[1];       /* hold the last */

        if (s->gain_now < target)
            s->gain_now = target - s->gain_now > step ? s->gain_now + step : target;
        else if (s->gain_now > target)
            s->gain_now = s->gain_now - target > step ? s->gain_now - step : target;
        uint32_t gain = s->gain_now;
        if (s->fade_left > 0)
            gain = (uint32_t)((uint64_t)gain * s->fade_left / (s->fade_total + 1));

        acc[2 * i] += apply_gain(interpolate(s->cur[0], next[0], s->phase), gain);
        acc[2 * i + 1] += apply_gain(interpolate(s->cur[1], next[1], s->phase), gain);
        note_output(s, frame + i);
        s->play_pos += s->rate;
        played = true;

        s->phase += s->rate;
        if (s->phase >= MIXER_RATE) {
            s->phase -= MIXER_RATE;
            if (!take_next(s)) {
                s->have_cur = false;
                if (s->fade_left == 0 && s->count_underruns &&
                    !__atomic_load_n(&s->draining, __ATOMIC_RELAXED))
                    s->underruns++;
            }
        }
        if (s->fade_left > 0 && (--s->fade_left == 0 || !s->have_cur))
            finish_fade(s);
        if (!s->have_cur || s->paused || s->dead)
            break;
    }
    return played;
}

static int16_t saturate(int32_t v)
{
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
}

bool mixer_render(struct mixer *m, int16_t *out, size_t frames)
{
    bool any = false;
    int32_t acc[CHUNK * 2];
    while (frames > 0) {
        size_t n = frames < CHUNK ? frames : CHUNK;
        memset(acc, 0, n * 2 * sizeof acc[0]);
        list_for_each(node, &m->streams) {
            struct mixer_stream *s = list_entry(node, struct mixer_stream, node);
            if (stream_mix(m, s, acc, n, m->frame))
                any = true;
        }
        for (size_t i = 0; i < 2 * n; i++)
            out[i] = saturate(acc[i]);
        out += 2 * n;
        frames -= n;
        m->frame += n;
    }
    return any;
}

void mixer_skip(struct mixer *m, uint64_t frames)
{
    m->frame += frames;
}

bool mixer_stream_playing(const struct mixer_stream *s)
{
    return s->have_cur && !s->paused && !s->dead;
}

bool mixer_has_work(const struct mixer *m)
{
    list_for_each(node, &m->streams) {
        const struct mixer_stream *s = list_entry(node, struct mixer_stream, node);
        if (s->dead || s->paused)
            continue;
        if (s->have_cur || s->fade_left > 0 || mixer_stream_queued(s) > 0)
            return true;
    }
    return false;
}

/* --------------------------------------------------------- the controls -- */

/* How many output frames the stream can still make from what it has. */
static uint64_t output_left(const struct mixer_stream *s)
{
    if (!s->have_cur)
        return 0;
    uint64_t source = (load(&s->written) - s->consumed + 1) * MIXER_RATE - s->phase;
    return (source + s->rate - 1) / s->rate;
}

/* Start (or shorten) a fade-out of `frames` output frames that ends with
 * `action`. The stream is playing. */
static void fade_out(struct mixer_stream *s, uint32_t frames, uint32_t action)
{
    uint64_t left = output_left(s);
    if (frames > left)
        frames = (uint32_t)left;
    if (frames == 0)
        frames = 1;
    if (s->fade_left > 0) {
        /* Already fading: keep the level where it is going, end no later. */
        if (frames < s->fade_left) {
            s->gain_now = (uint32_t)((uint64_t)s->gain_now * s->fade_left / (s->fade_total + 1));
            s->fade_left = s->fade_total = frames;
        }
    } else {
        s->fade_left = s->fade_total = frames;
    }
    s->fade_actions |= action;
}

void mixer_stream_pause(struct mixer_stream *s, bool pause)
{
    if (pause) {
        if (s->paused || (s->fade_actions & MIXER_FADE_PAUSE))
            return;
        if (mixer_stream_playing(s))
            fade_out(s, MIXER_FADE_FRAMES, MIXER_FADE_PAUSE);
        else
            s->paused = true;
        return;
    }
    if (s->fade_actions & MIXER_FADE_PAUSE) {
        /* Resumed while still fading out: glide back up from here. */
        s->fade_actions &= ~MIXER_FADE_PAUSE;
        if (s->fade_actions == 0) {
            s->gain_now = (uint32_t)((uint64_t)s->gain_now * s->fade_left / (s->fade_total + 1));
            s->fade_left = s->fade_total = 0;
        }
    }
    if (s->paused) {
        s->paused = false;
        if (s->have_cur)
            s->gain_now = 0;                /* fade in from silence */
    }
}

uint64_t mixer_stream_flush(struct mixer_stream *s, uint32_t fade_frames)
{
    /* Playing, or about to (queued and not paused: the next pass starts
     * it), is faded; only a silent stream loses everything at once. */
    bool audible = mixer_stream_playing(s) ||
                   (!s->paused && !s->dead && mixer_stream_queued(s) > 0);
    if (!audible) {
        /* Silent now: nothing to fade, everything goes. */
        s->fade_actions &= ~MIXER_FADE_STOP;
        uint64_t dropped = discard(s) + (s->have_cur ? 1 : 0);
        drop_current(s);
        return dropped;
    }
    if (fade_frames == 0)
        fade_frames = 1;
    /* Keep the source frames the fade needs (the one after the last is
     * held, so it needs one less than it covers), drop the newest rest. */
    uint64_t queued = load(&s->written) - s->consumed;
    uint64_t need = ((uint64_t)fade_frames * s->rate + s->phase + MIXER_RATE - 1) / MIXER_RATE;
    uint64_t keep = need > 0 ? need - 1 : 0;
    if (keep > queued)
        keep = queued;
    uint64_t dropped = queued - keep;
    __atomic_store_n(&s->written, s->consumed + keep, __ATOMIC_RELEASE);
    s->dropped += dropped;
    s->fade_stop_at = s->consumed + keep;
    fade_out(s, fade_frames, MIXER_FADE_STOP);
    return dropped;
}

void mixer_stream_close(struct mixer_stream *s)
{
    s->closing = true;
    if (s->dead)
        return;
    if (mixer_stream_playing(s) || s->fade_left > 0)
        fade_out(s, MIXER_FADE_FRAMES, MIXER_FADE_CLOSE);
    else
        s->dead = true;
}

/* ------------------------------------------------------------ the clock -- */

uint64_t mixer_stream_position(const struct mixer_stream *s, uint64_t frame)
{
    for (unsigned k = s->seg_count; k-- > 0;) {
        const struct mixer_segment *g = &s->seg[k];
        if (g->start > frame)
            continue;
        uint64_t end = k == s->seg_count - 1 ? s->last_out : g->end;
        uint64_t at = frame < end ? frame : end;
        return g->pos + (at - g->start) * s->rate;
    }
    return s->seg_count > 0 ? s->seg[0].pos : 0;
}
