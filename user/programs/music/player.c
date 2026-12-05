/*
 * player.c - the engine: decode ahead, feed the sound card, know what is
 * heard. core.h explains the design; here are the moving parts.
 *
 * THE RING holds 48 kHz stereo frames, counted from the start of time
 * (64-bit, never wrapping); frame n lives at ring[n % RING_FRAMES]. Three
 * counters walk along it:
 *
 *      heard            fed                 written
 *        v               v                    v
 *   .....[ in the driver ][ decoded, waiting  ]..........
 *
 * Decoding writes at `written` as long as written - heard leaves room;
 * feeding hands [fed, written) to the driver; `heard` is fed minus what
 * the driver says it still holds. Frames between heard and fed must stay
 * in the ring: a fade-out (pause, seek) gives some of them back, and
 * `fed` steps back over them.
 *
 * SEGMENTS say where in the ring each track starts. The one heard is the
 * last that starts at or before `heard`; when that changes, the listener
 * has crossed into the next track (PLAYER_EV_TRACK_CHANGED).
 */
#include "core.h"

/* ------------------------------------------------- the real sound card -- */

/*
 * Music plays through a sound stream of its own (abi/audio.h, STREAMS):
 * 48 kHz stereo, as the resampler makes it, with a buffer of the same
 * 0.64 s the old AUDIO_PLAY had - so the engine below is unchanged, and
 * the mixer lists Music by name with a volume of its own. The stream is
 * opened at the first sound and kept until Music ends. Without a sound
 * device a stream would play into nothing; Music says "no sound device"
 * instead, as before.
 */
static int music_stream = -1;

static int stream(void)
{
    if (music_stream >= 0)
        return music_stream;
    struct audio_info info;
    int err = audio_info(&info);
    if (err < 0)
        return err;                         /* -ENODEV: no sound device */
    struct audio_stream_config config = {
        .format = AUDIO_FORMAT_S16,
        .channels = AUDIO_CHANNELS,
        .rate = AUDIO_SAMPLE_RATE,
        .buffer_ms = AUDIO_DEFAULT_BUFFER_BYTES / AUDIO_FRAME_BYTES / (AUDIO_SAMPLE_RATE / 1000),
        .volume = AUDIO_VOLUME_MAX,
    };
    int h = audio_stream_open(&config);
    if (h >= 0)
        music_stream = h;
    return h;
}

static int sys_info(void *context, uint32_t *queued, uint32_t *capacity)
{
    (void)context;
    int h = stream();
    if (h < 0)
        return h;
    struct audio_stream_status status;
    int err = audio_stream_status(h, &status);
    if (err < 0)
        return err;
    if (status.flags & AUDIO_STREAM_FLAG_NO_DEVICE)
        return -ENODEV;                     /* (the device broke meanwhile) */
    *queued = status.queued_frames * AUDIO_FRAME_BYTES;
    *capacity = status.buffer_frames * AUDIO_FRAME_BYTES;
    return 0;
}

static long sys_play(void *context, const void *samples, size_t bytes)
{
    (void)context;
    int h = stream();
    return h < 0 ? h : audio_stream_write(h, samples, bytes, 0);
}

static long sys_fade(void *context, uint32_t ms)
{
    (void)context;
    int h = stream();
    return h < 0 ? h : audio_stream_flush(h, ms);
}

const struct audio_out system_audio_out = { NULL, sys_info, sys_play, sys_fade };

/* ------------------------------------------------------------ set-up -- */

int player_init(struct player *p, const struct audio_out *out, const struct player_next *next)
{
    memset(p, 0, sizeof *p);
    p->out = *out;
    p->next = *next;
    p->decode_buf = malloc(DECODE_CHUNK * DEC_MAX_CHANNELS * sizeof(int32_t));
    /* The most a chunk can become: 8 kHz in, 48 kHz out, plus the filter. */
    p->resample_max = (DECODE_CHUNK + RS_MAX_TAPS) * (AUDIO_SAMPLE_RATE / 8000) + 16;
    p->resample_buf = malloc(p->resample_max * 2 * sizeof(int16_t));
    p->ring = malloc((size_t)RING_FRAMES * 2 * sizeof(int16_t));
    if (p->decode_buf == NULL || p->resample_buf == NULL || p->ring == NULL) {
        player_free(p);
        return -ENOMEM;
    }
    return 0;
}

static void clear_segments(struct player *p)
{
    for (int i = 0; i < p->seg_count; i++)
        free(p->seg[i].path);
    p->seg_count = 0;
}

/* A track opened in memory of its own (a struct track can't be copied:
 * its decoder points at the reader inside it). */
static struct track *open_track(const char *path, int *err)
{
    struct track *t = malloc(sizeof *t);
    if (t == NULL) {
        *err = -ENOMEM;
        return NULL;
    }
    *err = track_open(t, path, NULL);
    if (*err < 0) {
        free(t);
        return NULL;
    }
    return t;
}

static void free_track(struct track *t)
{
    if (t != NULL) {
        track_close(t);
        free(t);
    }
}

static void close_track(struct player *p)
{
    free_track(p->track);
    p->track = NULL;
}

void player_free(struct player *p)
{
    close_track(p);
    clear_segments(p);
    if (p->rs.coef != p->rs_boundary.coef)
        resampler_free(&p->rs_boundary);
    resampler_free(&p->rs);
    free(p->decode_buf);
    free(p->resample_buf);
    free(p->ring);
    memset(p, 0, sizeof *p);
}

/* -------------------------------------------------------------- ring -- */

static void ring_append(struct player *p, const int16_t *frames, size_t n)
{
    while (n > 0) {
        size_t at = (size_t)(p->written % RING_FRAMES);
        size_t k = RING_FRAMES - at < n ? RING_FRAMES - at : n;
        memcpy(p->ring + at * 2, frames, k * 2 * sizeof(int16_t));
        frames += k * 2;
        n -= k;
        p->written += k;
        p->decoded_frames += k;
    }
}

/* Room for one more chunk (and what the resampler may add to it)? */
static bool ring_has_room(const struct player *p)
{
    uint64_t base = p->heard < p->fed ? p->heard : p->fed;
    return p->written - base + p->resample_max <= RING_FRAMES;
}

/* Which segment is heard now (-1: none). */
static int heard_segment(const struct player *p)
{
    if (p->seg_count == 0)
        return -1;
    int s = 0;
    for (int i = 1; i < p->seg_count; i++)
        if (p->seg[i].start <= p->heard)
            s = i;
    return s;
}

static bool add_segment(struct player *p, uint32_t id, const char *path, uint64_t start,
                        uint64_t offset, uint64_t length)
{
    if (p->seg_count == SEGMENTS_MAX)
        return false;
    struct segment *s = &p->seg[p->seg_count];
    size_t n = strlen(path) + 1;
    s->path = malloc(n);
    if (s->path == NULL)
        return false;
    memcpy(s->path, path, n);
    s->id = id;
    s->start = start;
    s->offset = offset;
    s->length = length;
    s->serial = ++p->next_serial;
    p->seg_count++;
    return true;
}

static uint64_t frames48(uint64_t frames, uint32_t rate)
{
    return rate > 0 ? frames * AUDIO_SAMPLE_RATE / rate : 0;
}

/* --------------------------------------------------------- decoding -- */

/* Let what the resampler still holds out into the ring (a stream ends,
 * or the next track has another rate). */
static void flush_resampler(struct player *p)
{
    if (p->rs.in_rate == 0 || p->rs_flushed)
        return;
    size_t n = resampler_flush(&p->rs, p->resample_buf, p->resample_max);
    ring_append(p, p->resample_buf, n);
    p->rs_flushed = true;
}

/* The decoder ran out: open what follows (true), or there is nothing. */
static bool open_next(struct player *p, unsigned *events)
{
    for (int attempt = 0; attempt < 16; attempt++) {
        if (p->seg_count == SEGMENTS_MAX)
            return true;                /* come back when some was heard */
        char path[MUSIC_PATH_MAX];
        uint32_t id = 0;
        if (p->next.next == NULL || !p->next.next(p->next.context, path, sizeof path, &id))
            return false;
        int err;
        struct track *t = open_track(path, &err);
        if (t == NULL) {
            p->last_error = err;
            strlcpy(p->error_path, path, sizeof p->error_path);
            *events |= PLAYER_EV_ERROR;
            continue;                   /* and try the one after it */
        }
        /* Where it starts: right after the last track's last sample. */
        uint64_t start = p->written;
        bool same = p->rs.in_rate == t->info.rate && p->rs.channels == t->info.channels &&
                    !p->rs_flushed && p->seg_count > 0;
        if (same) {
            /* One continuous stream for the resampler: perfectly gapless.
             * Keep its state to take the next track back (requeue). */
            const struct segment *last = &p->seg[p->seg_count - 1];
            start = last->start + frames48(p->track_in, p->rs.in_rate);
            if (p->rs_boundary.coef != NULL && p->rs_boundary.coef != p->rs.coef)
                resampler_free(&p->rs_boundary);
            p->rs_boundary = p->rs;
            p->boundary_valid = true;
            p->boundary_written = p->written;
        } else {
            flush_resampler(p);
            start = p->written;
            if (p->rs_boundary.coef != NULL && p->rs_boundary.coef != p->rs.coef)
                resampler_free(&p->rs_boundary);
            memset(&p->rs_boundary, 0, sizeof p->rs_boundary);
            p->boundary_valid = false;
            p->boundary_written = p->written;
            err = resampler_init(&p->rs, t->info.rate, t->info.channels);
            p->rs_flushed = false;
            if (err < 0) {
                free_track(t);
                p->last_error = err;
                strlcpy(p->error_path, path, sizeof p->error_path);
                *events |= PLAYER_EV_ERROR;
                continue;
            }
        }
        if (!add_segment(p, id, path, start, 0, frames48(t->info.frames, t->info.rate))) {
            free_track(t);
            return false;
        }
        p->track = t;
        p->track_id = id;
        p->track_in = 0;
        strlcpy(p->track_path, path, sizeof p->track_path);
        return true;
    }
    return false;
}

static void decode(struct player *p, uint32_t budget_ms, unsigned *events)
{
    uint64_t start = uptime_ms();
    while (ring_has_room(p)) {
        if (p->track == NULL) {
            if (p->decode_done)
                return;
            /* One track ahead of the one heard is enough (and keeps
             * taking it back simple, see player_requeue). */
            if (p->seg_count == SEGMENTS_MAX || heard_segment(p) < p->seg_count - 1)
                return;
            if (!open_next(p, events)) {
                flush_resampler(p);
                p->decode_done = true;
                p->boundary_valid = false;
                return;
            }
            if (p->track == NULL)
                return;
            continue;
        }
        uint64_t t0 = uptime_ms();
        long n = track_read(p->track, p->decode_buf, DECODE_CHUNK);
        if (n <= 0) {
            if (n < 0) {
                p->last_error = (int)n;
                strlcpy(p->error_path, p->track_path, sizeof p->error_path);
                *events |= PLAYER_EV_ERROR;
            }
            close_track(p);
            continue;
        }
        p->track_in += (uint64_t)n;
        size_t made = resampler_process(&p->rs, p->decode_buf, (size_t)n, p->resample_buf,
                                        p->resample_max);
        ring_append(p, p->resample_buf, made);
        p->decode_us += (uptime_ms() - t0) * 1000;
        if (uptime_ms() - start >= budget_ms)
            return;
    }
}

/* ----------------------------------------------------------- feeding -- */

static void feed(struct player *p, uint32_t queued, uint32_t capacity)
{
    uint64_t room = capacity > queued ? (capacity - queued) / AUDIO_FRAME_BYTES : 0;
    uint64_t n = p->written - p->fed;
    if (n > room)
        n = room;
    while (n > 0) {
        size_t at = (size_t)(p->fed % RING_FRAMES);
        size_t k = RING_FRAMES - at < n ? RING_FRAMES - at : (size_t)n;
        const int16_t *src = p->ring + at * 2;
        int16_t ramped[512 * 2];
        if (p->ramp > 0) {
            /* Fade in: frame i of the ramp at (done + i) / FADE_FRAMES. */
            if (k > 512)
                k = 512;
            if (k > p->ramp)
                k = p->ramp;
            uint32_t done = FADE_FRAMES - p->ramp;
            for (size_t i = 0; i < k; i++) {
                int32_t g = (int32_t)(((done + i) << 15) / FADE_FRAMES);
                ramped[2 * i] = (int16_t)((src[2 * i] * g) >> 15);
                ramped[2 * i + 1] = (int16_t)((src[2 * i + 1] * g) >> 15);
            }
            src = ramped;
        }
        long taken = p->out.play(p->out.context, src, k * AUDIO_FRAME_BYTES);
        if (taken <= 0)
            return;
        size_t frames = (size_t)taken / AUDIO_FRAME_BYTES;
        p->fed += frames;
        n -= frames;
        p->ramp = p->ramp > frames ? p->ramp - (uint32_t)frames : 0;
        if (frames < k)
            return;
    }
}

/* Ask the driver how much it holds; recompute what is heard. */
static int look(struct player *p, uint32_t *queued, uint32_t *capacity)
{
    int err = p->out.info(p->out.context, queued, capacity);
    if (err < 0) {
        p->no_device = true;
        return err;
    }
    uint64_t q = *queued / AUDIO_FRAME_BYTES;
    p->heard = q < p->fed ? p->fed - q : 0;
    p->queued_bytes = *queued;
    return 0;
}

/* Take back what the driver holds, fading it out; `fed` steps back. */
static void fade_out(struct player *p)
{
    long dropped = p->out.fade(p->out.context, FADE_MS);
    if (dropped > 0) {
        uint64_t frames = (uint64_t)dropped / AUDIO_FRAME_BYTES;
        uint64_t floor = p->heard;
        p->fed = p->fed - frames > floor ? p->fed - frames : floor;
    }
    uint32_t queued, capacity;
    look(p, &queued, &capacity);
}

/* ------------------------------------------------------------ the API -- */

unsigned player_pump(struct player *p, uint32_t budget_ms)
{
    if (p->state == PLAYER_STOPPED)
        return 0;
    unsigned events = 0;
    uint32_t queued = 0, capacity = 0;
    uint64_t heard_before = p->heard;
    uint32_t queued_before = p->queued_bytes;
    if (look(p, &queued, &capacity) < 0) {
        p->state = PLAYER_STOPPED;
        return PLAYER_EV_ENDED | PLAYER_EV_ERROR;
    }
    if (p->state == PLAYER_PLAYING) {
        if (queued == 0 && queued_before > 0 && p->written == p->fed && !p->decode_done)
            p->underruns++;
        feed(p, queued, capacity);
    }
    decode(p, budget_ms, &events);
    if (p->state == PLAYER_PLAYING) {
        look(p, &queued, &capacity);
        feed(p, queued, capacity);              /* what was just decoded */
    }
    /* Forget the segments the listener has left behind. */
    while (p->seg_count >= 2 && p->seg[1].start <= p->heard) {
        free(p->seg[0].path);
        memmove(&p->seg[0], &p->seg[1], (size_t)(p->seg_count - 1) * sizeof p->seg[0]);
        p->seg_count--;
    }
    int s = heard_segment(p);
    if (s >= 0 && p->seg[s].serial != p->heard_serial) {
        p->heard_serial = p->seg[s].serial;
        p->heard_id = p->seg[s].id;
        events |= PLAYER_EV_TRACK_CHANGED;
    }
    if (p->heard != heard_before)
        events |= PLAYER_EV_POSITION;
    if (p->state == PLAYER_PLAYING && p->decode_done && p->track == NULL &&
        p->fed == p->written && queued == 0) {
        p->state = PLAYER_STOPPED;
        clear_segments(p);
        p->heard_id = 0;
        p->heard_serial = 0;
        events |= PLAYER_EV_ENDED;
    }
    return events;
}

/* Cut off what plays now and everything decoded ahead. */
static void cut(struct player *p)
{
    if (p->state == PLAYER_PLAYING)
        fade_out(p);
    p->written = p->fed;
    clear_segments(p);
    close_track(p);
    p->decode_done = false;
    p->boundary_valid = false;
    /* (It may share the filter table with rs, which stays.) */
    if (p->rs_boundary.coef != NULL && p->rs_boundary.coef != p->rs.coef)
        resampler_free(&p->rs_boundary);
    memset(&p->rs_boundary, 0, sizeof p->rs_boundary);
}

/* Start decoding track t (opened, at `offset48` of its own) at `fed`. */
static int start_track(struct player *p, struct track *t, const char *path, uint32_t id,
                       uint64_t offset48)
{
    int err = resampler_init(&p->rs, t->info.rate, t->info.channels);
    p->rs_flushed = false;
    if (err < 0)
        return err;
    if (!add_segment(p, id, path, p->written, offset48, frames48(t->info.frames, t->info.rate)))
        return -ENOMEM;
    p->track = t;
    p->track_id = id;
    p->track_in = 0;
    strlcpy(p->track_path, path, sizeof p->track_path);
    p->ramp = FADE_FRAMES;
    p->heard_id = id;
    p->heard_serial = p->seg[0].serial;
    return 0;
}

int player_play(struct player *p, const char *path, uint32_t id, uint64_t start_ms)
{
    uint32_t queued, capacity;
    if (p->out.info(p->out.context, &queued, &capacity) < 0)
        return -ENODEV;
    int err;
    struct track *t = open_track(path, &err);
    if (t == NULL)
        return err;
    uint64_t frame = start_ms * t->info.rate / 1000;
    if (t->info.frames > 0 && frame >= t->info.frames)
        frame = 0;
    if (frame > 0 && track_seek(t, frame) < 0)
        frame = 0;
    char copy[MUSIC_PATH_MAX];
    strlcpy(copy, path, sizeof copy);           /* path may be a segment's */
    cut(p);
    err = start_track(p, t, copy, id, frames48(frame, t->info.rate));
    if (err < 0) {
        if (p->track != t)
            free_track(t);
        p->track = NULL;
        p->state = PLAYER_STOPPED;
        return err;
    }
    p->state = PLAYER_PLAYING;
    return 0;
}

void player_pause(struct player *p)
{
    if (p->state != PLAYER_PLAYING)
        return;
    fade_out(p);
    p->state = PLAYER_PAUSED;
    p->ramp = FADE_FRAMES;                      /* resume softly */
}

void player_resume(struct player *p)
{
    if (p->state == PLAYER_PAUSED)
        p->state = PLAYER_PLAYING;
}

void player_stop(struct player *p)
{
    cut(p);
    p->state = PLAYER_STOPPED;
    p->heard_id = 0;
    p->heard_serial = 0;
}

int player_seek(struct player *p, uint64_t ms)
{
    int s = heard_segment(p);
    if (p->state == PLAYER_STOPPED || s < 0)
        return -EINVAL;
    struct segment *seg = &p->seg[s];
    enum player_state was = p->state;
    if (s == p->seg_count - 1 && p->track != NULL && seg->id == p->track_id) {
        /* Still decoding the track heard: seek the decoder in place. */
        uint32_t rate = p->track->info.rate;
        uint64_t frame = ms * rate / 1000;
        if (p->track->info.frames > 0 && frame > p->track->info.frames)
            frame = p->track->info.frames;
        if (was == PLAYER_PLAYING)
            fade_out(p);
        int64_t got = track_seek(p->track, frame);
        if (got < 0)
            return (int)got;
        p->written = p->fed;
        seg->start = p->fed;
        seg->offset = frames48((uint64_t)got, rate);
        p->track_in = 0;
        p->decode_done = false;
        p->boundary_valid = false;
        resampler_reset(&p->rs);
        p->rs_flushed = false;
        p->ramp = FADE_FRAMES;
        return 0;
    }
    /* Otherwise open it again. */
    char path[MUSIC_PATH_MAX];
    strlcpy(path, seg->path, sizeof path);
    uint32_t id = seg->id;
    int err = player_play(p, path, id, ms);
    if (err == 0 && was == PLAYER_PAUSED)
        p->state = PLAYER_PAUSED;
    return err;
}

bool player_requeue(struct player *p)
{
    if (p->state == PLAYER_STOPPED)
        return false;
    int s = heard_segment(p);
    if (s < 0)
        return false;
    if (s + 1 < p->seg_count) {
        /* A next track is decoded (or decoding): take it back if none of
         * it went to the driver. */
        uint64_t back = p->boundary_valid && s + 1 == p->seg_count - 1 ? p->boundary_written
                                                                       : p->seg[s + 1].start;
        if (s + 1 != p->seg_count - 1 || back < p->fed)
            return false;
        p->written = back;
        free(p->seg[s + 1].path);
        p->seg_count = s + 1;
        close_track(p);
        if (p->boundary_valid) {
            if (p->rs.coef != p->rs_boundary.coef)
                resampler_free(&p->rs);
            p->rs = p->rs_boundary;
            memset(&p->rs_boundary, 0, sizeof p->rs_boundary);
            p->boundary_valid = false;
        }
        /* track_in of the heard track: what it took to reach `back`. */
        p->track_in = p->rs.in_rate > 0
                      ? (back - p->seg[s].start) * p->rs.in_rate / AUDIO_SAMPLE_RATE : 0;
        p->decode_done = false;
        return true;
    }
    if (p->track != NULL)
        return true;                            /* not at the end yet: fine */
    p->decode_done = false;                     /* ended: ask again */
    return true;
}

uint32_t player_heard_id(const struct player *p)
{
    return p->state == PLAYER_STOPPED ? 0 : p->heard_id;
}

uint64_t player_position_ms(const struct player *p)
{
    int s = heard_segment(p);
    if (s < 0)
        return 0;
    const struct segment *seg = &p->seg[s];
    uint64_t f = seg->offset + (p->heard > seg->start ? p->heard - seg->start : 0);
    if (seg->length > 0 && f > seg->length)
        f = seg->length;
    return f * 1000 / AUDIO_SAMPLE_RATE;
}

uint64_t player_length_ms(const struct player *p)
{
    int s = heard_segment(p);
    return s < 0 ? 0 : p->seg[s].length * 1000 / AUDIO_SAMPLE_RATE;
}

uint64_t player_buffered(const struct player *p)
{
    return p->written - p->fed;
}

size_t player_peek_heard(const struct player *p, int16_t *out, size_t frames)
{
    if (p->ring == NULL || p->state == PLAYER_STOPPED)
        return 0;
    uint64_t avail = p->written > p->heard ? p->written - p->heard : 0;
    if (frames > avail)
        frames = (size_t)avail;
    for (size_t i = 0; i < frames; i++) {
        size_t at = (size_t)((p->heard + i) % RING_FRAMES);
        out[2 * i] = p->ring[2 * at];
        out[2 * i + 1] = p->ring[2 * at + 1];
    }
    return frames;
}
