/*
 * mixer.h - the sound mixer's engine: many streams in, one stream of
 * 48 kHz 16-bit stereo frames out. See mixer.c for how; audio.c drives
 * it (the device, the timing, the programs) and the tests drive their
 * own mixers by hand, so they can check every sample exactly.
 *
 * The engine knows nothing about locks, threads, devices or programs. Its
 * caller keeps one rule: everything here is called under the caller's
 * mixer lock, except the producer's side of a stream (mixer_stream_room,
 * mixer_stream_put), which a writer may use without it - the ring is a
 * single-producer, single-consumer ring (mixer.c, THE RING).
 */
#ifndef DRIVERS_AUDIO_MIXER_H
#define DRIVERS_AUDIO_MIXER_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "lib/list.h"
#include "abi/audio.h"

#define MIXER_RATE          48000u      /* the output: frames per second     */
#define MIXER_FADE_FRAMES   240u        /* 5 ms: pause, close                */
#define MIXER_RAMP_FRAMES   240u        /* a volume change glides over 5 ms  */
#define MIXER_GAIN_UNITY    65536u      /* gains are fractions of 65536      */
#define MIXER_SEGMENTS      8           /* clock history per stream          */

/* What happens when a fade-out ends (mixer_stream.fade_actions). */
#define MIXER_FADE_PAUSE    1u          /* hold here; resume continues       */
#define MIXER_FADE_STOP     2u          /* throw away what is left           */
#define MIXER_FADE_CLOSE    4u          /* the stream is over: `dead`        */

/* A stretch of output frames [start, end) during which a stream played
 * without a break; its play position was `pos` at `start` and grows by
 * the stream's rate per output frame (mixer.c, THE CLOCK). */
struct mixer_segment {
    uint64_t start;
    uint64_t end;                   /* the newest segment: see last_out   */
    uint64_t pos;
};

struct mixer_stream {
    struct list_node node;          /* in mixer.streams                    */

    /* The format, fixed when it is made. */
    uint32_t format;                /* AUDIO_FORMAT_S16 / _F32             */
    uint32_t channels;              /* 1 or 2                              */
    uint32_t rate;                  /* 8000..48000 frames a second         */
    uint32_t frame_bytes;

    /* THE RING (mixer.c): frames in the stream's own format. */
    uint8_t *ring;
    uint32_t ring_frames;
    uint64_t written;               /* frames put in, ever: the producer's  */
    uint64_t consumed;              /* frames taken out, ever: the mixer's  */
    uint32_t read_index;            /* consumed % ring_frames               */
    uint64_t accepted;              /* frames ever accepted (statistics)    */
    uint64_t dropped;               /* frames thrown away by flushes        */

    /* The resampler: between frame `cur` (taken) and the next one, at
     * phase / MIXER_RATE of the way. */
    uint32_t phase;
    int32_t  cur[2];
    bool     have_cur;
    bool     fresh;                 /* starts at its volume, no glide      */

    /* Loudness: volume 0..100 (squared, like the master), mute, and a
     * gain the owner sets (audio.c: the program's volume). */
    uint32_t volume;
    bool     muted;
    uint32_t extra_gain;            /* of MIXER_GAIN_UNITY                  */
    uint32_t gain_now;              /* where the glide is                   */

    bool     paused;
    bool     draining;              /* running dry is the end, not an underrun */
    bool     count_underruns;
    bool     closing;               /* fading out for the last time         */
    bool     dead;                  /* closed and faded: the owner frees it */
    uint32_t fade_left, fade_total; /* a fade-out in progress (output frames) */
    uint32_t fade_actions;          /* MIXER_FADE_*                         */
    uint64_t fade_stop_at;          /* FADE_STOP: `written` at the flush    */

    /* THE CLOCK (mixer.c). */
    uint64_t play_pos;              /* source frames played x MIXER_RATE    */
    uint64_t last_out;              /* the output frame after its last one  */
    uint32_t underruns;
    struct mixer_segment seg[MIXER_SEGMENTS];
    unsigned seg_count;
};

struct mixer {
    struct list_node streams;
    uint32_t master_gain;           /* software master volume (unity: none) */
    uint64_t frame;                 /* the output frame render makes next   */
};

/* 0..100 -> a gain: volume squared (as the master volume, audio.c). */
uint32_t mixer_volume_gain(unsigned volume);

void mixer_init(struct mixer *m);

/* Set up `s` (zeroed by the caller) with a ring of `ring_frames` frames.
 * -EINVAL for a format, channel count or rate outside abi/audio.h's;
 * -ENOMEM. The stream starts at volume 100, not muted, not paused. */
int  mixer_stream_init(struct mixer_stream *s, uint32_t format, uint32_t channels,
                       uint32_t rate, uint32_t ring_frames);
void mixer_stream_free(struct mixer_stream *s);         /* the ring */

void mixer_add(struct mixer *m, struct mixer_stream *s);
void mixer_remove(struct mixer_stream *s);

/* ---- the producer's side (no mixer lock needed; one writer at a time) */

/* Free frames in the ring right now. */
size_t mixer_stream_room(const struct mixer_stream *s);
/* Frames in the ring not taken by the mixer yet. */
uint64_t mixer_stream_queued(const struct mixer_stream *s);
/* Put `frames` frames (at most mixer_stream_room) from `source`, copied
 * with `copy` (memcpy-like: 0, or <0 to fail - copy_from_user). On a
 * failed copy nothing is added and its error is returned. */
int  mixer_stream_put(struct mixer_stream *s, const void *source, size_t frames,
                      int (*copy)(void *to, const void *from, size_t bytes));

/* ---- the mixer's side (mixer lock held) */

/* Make the next `frames` output frames into `out` (interleaved stereo)
 * and advance m->frame. True if any stream made sound (was playing). */
bool mixer_render(struct mixer *m, int16_t *out, size_t frames);
/* The output skips `frames` frames (the device played silence there, an
 * underrun): m->frame moves on, no stream plays them. */
void mixer_skip(struct mixer *m, uint64_t frames);
/* Does any stream have something to play (so the device should run)? */
bool mixer_has_work(const struct mixer *m);
/* Is it playing (it has a frame and is not paused)? */
bool mixer_stream_playing(const struct mixer_stream *s);

void mixer_stream_pause(struct mixer_stream *s, bool pause);
/* Fade out over `fade_frames` output frames (at least 1; fewer if less is
 * queued) and throw away everything after. Returns the frames thrown
 * away (in the stream's rate). The producer must not write meanwhile. */
uint64_t mixer_stream_flush(struct mixer_stream *s, uint32_t fade_frames);
/* The stream is closed: a short fade, then `dead` (at once if silent). */
void mixer_stream_close(struct mixer_stream *s);

/* The stream's play position, in source frames x MIXER_RATE, when the
 * output was at frame `frame` (THE CLOCK). */
uint64_t mixer_stream_position(const struct mixer_stream *s, uint64_t frame);

/* For tests: one 32-bit float sample, as the mixer reads it. */
int32_t mixer_f32_to_s16(uint32_t bits);

#endif
