/*
 * audio.c - the audio layer: one sound output, its volume, and the samples
 * on their way to it. The hardware side is a driver behind struct
 * audio_device (audio_device.h); today that is HD Audio (hda.c).
 *
 * THE RING
 * The hardware plays a ring buffer in DMA memory, round and round, as
 * long as its stream runs. We keep three numbers about it:
 *
 *      hw_pos               write_pos
 *        v                     v
 *   ....[ samples not played yet ]..... silence ...........
 *        <------- queued ------>
 *
 * AUDIO_PLAY copies samples in at write_pos (never closer than `margin`
 * behind hw_pos, a lap later: the hardware reads ahead into its FIFO). A
 * thread looks at the hardware's position every 5 ms while it plays: what
 * it has played is overwritten with silence at once, so if the samples run
 * out the hardware plays silence, never old sound again. When nothing has
 * been queued for a quarter of a second the stream is stopped; the next
 * AUDIO_PLAY starts it again from the beginning of the ring.
 *
 * If the samples run out while it plays (an "underrun"), the next ones go
 * `margin` bytes ahead of the hardware, so they are not cut short.
 *
 * FADING OUT (AUDIO_FADE_OUT)
 * A player that pauses or skips can't just throw the queued samples away
 * (AUDIO_STOP): the wave would stop dead in the middle, and a jump to
 * zero is a click. Instead we keep the `margin` the hardware may already
 * have read, fade the next few milliseconds down to nothing, and silence
 * the rest - and tell the program how many bytes it lost, so it can
 * start again from exactly there:
 *
 *        hw_pos   +margin   fade      write_pos
 *          v         v       v           v
 *     ....[ as is   ][ \\\ ][ silence   ]....
 *                            ^ the new write_pos
 *
 * VOLUME
 * 0..100, and mute. With an amplifier on the path the codec does it
 * (hda_volume_to_gain maps the percentage onto its dB steps); without one
 * we scale the samples as they come in (volume squared: our ears hear
 * loudness roughly logarithmically, and a square is a cheap curve that
 * does about the same).
 *
 * The volume starts at AUDIO_DEFAULT_VOLUME at every boot.
 */
#include "drivers/audio/audio.h"
#include "drivers/audio/audio_device.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "sync/mutex.h"
#include "proc/uaccess.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/errno.h"

#define AUDIO_DEFAULT_VOLUME  60
#define IDLE_STOP_MS          250       /* stop the stream after this much silence */
#define JACK_CHECK_MS         500
#define READY_WAIT_MS         2500      /* the first SYS_AUDIO waits for the driver */

enum audio_state { STARTING, NONE, READY, BROKEN };

static struct {
    struct mutex lock;
    int      state;                     /* enum audio_state (read without the lock) */
    struct audio_device *dev;
    unsigned volume;
    bool     muted;
    bool     headphones;
    bool     running;                   /* the stream plays                  */
    size_t   hw_pos;                    /* where the hardware was last seen  */
    size_t   write_pos;                 /* where the next sample goes        */
    size_t   queued;                    /* bytes between them, not played yet */
    uint64_t played;                    /* bytes the stream went through     */
    uint64_t idle_since;                /* uptime when queued became 0       */
} audio = {
    .lock = MUTEX_INIT(audio.lock, "audio"),
    .state = STARTING,
    .volume = AUDIO_DEFAULT_VOLUME,
};

static int state(void)
{
    return __atomic_load_n(&audio.state, __ATOMIC_ACQUIRE);
}

static void set_state(int s)
{
    __atomic_store_n(&audio.state, s, __ATOMIC_RELEASE);
}

/* 0 if the device is ready; else why not. Waits while it starts. */
static int ready(void)
{
    if (state() == STARTING)
        audio_wait_ready(READY_WAIT_MS);
    switch (state()) {
    case READY:  return 0;
    case NONE:   return -ENODEV;
    case BROKEN: return -EIO;
    default:     return -EAGAIN;
    }
}

bool audio_wait_ready(uint64_t timeout_ms)
{
    uint64_t deadline = timer_deadline_ms(timeout_ms);
    while (state() == STARTING && timer_ticks() < deadline)
        thread_sleep_ms(5);
    return state() == READY;
}

/* ---------------------------------------------------- the ring (lock held) -- */

/* Overwrite `bytes` of the ring from `at` (wrapping) with silence. */
static void silence(size_t at, size_t bytes)
{
    struct audio_device *d = audio.dev;
    while (bytes > 0) {
        size_t n = d->ring_bytes - at < bytes ? d->ring_bytes - at : bytes;
        memset(d->ring + at, 0, n);
        bytes -= n;
        at = (at + n) % d->ring_bytes;
    }
}

static void stop_stream(void)
{
    struct audio_device *d = audio.dev;
    if (audio.running)
        d->stop(d);
    memset(d->ring, 0, d->ring_bytes);
    audio.running = false;
    audio.hw_pos = audio.write_pos = audio.queued = 0;
    audio.idle_since = 0;
}

static void broken(const char *why)
{
    klog_warn("Sound: %s; no more sound until the next boot", why);
    set_state(BROKEN);
}

/* Catch up with the hardware: silence what it played, count it. */
static void update(void)
{
    struct audio_device *d = audio.dev;
    if (!audio.running)
        return;
    int64_t position = d->position(d);
    if (position < 0) {
        audio.running = false;
        broken("the device is gone");
        return;
    }
    size_t pos = (size_t)position;
    size_t played = (pos + d->ring_bytes - audio.hw_pos) % d->ring_bytes;
    silence(audio.hw_pos, played);
    audio.hw_pos = pos;
    audio.played += played;
    if (played >= audio.queued) {
        /* Everything was played: new samples go a little ahead. */
        if (audio.queued > 0 || played > 0)
            audio.write_pos = ((pos + d->margin + AUDIO_FRAME_BYTES - 1) &
                               ~(size_t)(AUDIO_FRAME_BYTES - 1)) % d->ring_bytes;
        audio.queued = 0;
    } else {
        audio.queued -= played;
    }
    uint64_t now = timer_uptime_ms();
    if (audio.queued > 0) {
        audio.idle_since = 0;
    } else if (audio.idle_since == 0) {
        audio.idle_since = now;
    } else if (now - audio.idle_since >= IDLE_STOP_MS) {
        stop_stream();
    }
}

/* Scale samples for software volume (or mute). */
static void scale(int16_t *samples, size_t count, bool hw_volume, bool hw_mute)
{
    bool mute = audio.muted && !hw_mute;
    unsigned volume = hw_volume ? 100 : audio.volume;
    if (mute)
        volume = 0;
    if (volume >= 100)
        return;
    int32_t factor = (int32_t)(volume * volume);            /* of 10000 */
    for (size_t i = 0; i < count; i++)
        samples[i] = (int16_t)((int32_t)samples[i] * factor / 10000);
}

static size_t capacity(const struct audio_device *d)
{
    return d->ring_bytes - 2 * d->margin;
}

/* ------------------------------------------------------------- the API -- */

int64_t audio_play(const void *samples, size_t bytes, bool from_user)
{
    if (bytes % AUDIO_FRAME_BYTES != 0)
        return -EINVAL;
    int err = ready();
    if (err < 0)
        return err;
    mutex_lock(&audio.lock);
    if (state() != READY) {
        mutex_unlock(&audio.lock);
        return -EIO;
    }
    struct audio_device *d = audio.dev;
    update();
    if (!audio.running)
        audio.hw_pos = audio.write_pos = audio.queued = 0;
    size_t room = capacity(d) > audio.queued ? capacity(d) - audio.queued : 0;
    size_t take = (bytes < room ? bytes : room) & ~(size_t)(AUDIO_FRAME_BYTES - 1);
    size_t done = 0;
    while (done < take) {
        size_t at = (audio.write_pos + done) % d->ring_bytes;
        size_t n = d->ring_bytes - at < take - done ? d->ring_bytes - at : take - done;
        const uint8_t *from = (const uint8_t *)samples + done;
        if (from_user) {
            if (copy_from_user(d->ring + at, from, n) < 0) {
                silence(audio.write_pos, done + n);      /* keep the ring silent */
                mutex_unlock(&audio.lock);
                return -EFAULT;
            }
        } else {
            memcpy(d->ring + at, from, n);
        }
        scale((int16_t *)(d->ring + at), n / 2, d->hw_volume, d->hw_mute);
        done += n;
    }
    audio.write_pos = (audio.write_pos + take) % d->ring_bytes;
    audio.queued += take;
    if (take > 0) {
        audio.idle_since = 0;
        if (!audio.running) {
            if (!d->start(d)) {
                stop_stream();
                broken("the output stream does not start");
                mutex_unlock(&audio.lock);
                return -EIO;
            }
            audio.running = true;
            audio.hw_pos = 0;
        }
    }
    mutex_unlock(&audio.lock);
    return (int64_t)take;
}

int64_t audio_fade_out(unsigned ms)
{
    if (ms > AUDIO_FADE_MAX_MS)
        return -EINVAL;
    int err = ready();
    if (err < 0)
        return err;
    mutex_lock(&audio.lock);
    if (state() != READY) {
        mutex_unlock(&audio.lock);
        return -EIO;
    }
    struct audio_device *d = audio.dev;
    update();
    size_t keep = (d->margin + AUDIO_FRAME_BYTES - 1) & ~(size_t)(AUDIO_FRAME_BYTES - 1);
    if (!audio.running || audio.queued <= keep) {
        mutex_unlock(&audio.lock);
        return 0;                               /* nothing to take back */
    }
    size_t rest = audio.queued - keep;
    size_t fade = (size_t)ms * (AUDIO_SAMPLE_RATE / 1000) * AUDIO_FRAME_BYTES;
    if (fade > rest)
        fade = rest;
    size_t at = (audio.hw_pos + keep) % d->ring_bytes;
    size_t frames = fade / AUDIO_FRAME_BYTES;
    for (size_t i = 0; i < frames; i++) {
        /* Linear from full to nothing: (frames - i) / (frames + 1). */
        int16_t *s = (int16_t *)(d->ring + (at + i * AUDIO_FRAME_BYTES) % d->ring_bytes);
        int32_t gain = (int32_t)(((uint64_t)(frames - i) << 15) / (frames + 1));
        s[0] = (int16_t)((s[0] * gain) >> 15);
        s[1] = (int16_t)((s[1] * gain) >> 15);
    }
    size_t dropped = rest - fade;
    silence((at + fade) % d->ring_bytes, dropped);
    audio.write_pos = (at + fade) % d->ring_bytes;
    audio.queued = keep + fade;
    mutex_unlock(&audio.lock);
    return (int64_t)dropped;
}

int audio_stop(void)
{
    int err = ready();
    if (err < 0)
        return err;
    mutex_lock(&audio.lock);
    if (state() == READY)
        stop_stream();
    mutex_unlock(&audio.lock);
    return 0;
}

int audio_get_info(struct audio_info *out)
{
    memset(out, 0, sizeof *out);
    int err = ready();
    if (err < 0)
        return err;
    mutex_lock(&audio.lock);
    struct audio_device *d = audio.dev;
    update();
    out->flags = (audio.muted ? AUDIO_FLAG_MUTED : 0) |
                 (audio.running && audio.queued > 0 ? AUDIO_FLAG_PLAYING : 0) |
                 (d->hw_volume ? AUDIO_FLAG_HW_VOLUME : 0) |
                 (audio.headphones ? AUDIO_FLAG_HEADPHONES : 0);
    out->volume = audio.volume;
    out->sample_rate = AUDIO_SAMPLE_RATE;
    out->channels = AUDIO_CHANNELS;
    out->bits = AUDIO_SAMPLE_BITS;
    out->buffer_bytes = (uint32_t)capacity(d);
    out->queued_bytes = (uint32_t)audio.queued;
    out->played_bytes = audio.played;
    strlcpy(out->name, d->name, sizeof out->name);
    d->output_name(d, audio.headphones, out->output, sizeof out->output);
    out->volume_steps = d->volume_steps;
    mutex_unlock(&audio.lock);
    return 0;
}

int audio_set_volume(unsigned volume)
{
    if (volume > AUDIO_VOLUME_MAX)
        return -EINVAL;
    int err = ready();
    if (err < 0)
        return err;
    mutex_lock(&audio.lock);
    audio.volume = volume;
    audio.dev->set_volume(audio.dev, audio.volume, audio.muted);
    mutex_unlock(&audio.lock);
    return 0;
}

int audio_set_mute(bool muted)
{
    int err = ready();
    if (err < 0)
        return err;
    mutex_lock(&audio.lock);
    audio.muted = muted;
    audio.dev->set_volume(audio.dev, audio.volume, audio.muted);
    mutex_unlock(&audio.lock);
    return 0;
}

int audio_read_hw_volume(unsigned *gain, bool *muted, unsigned *steps)
{
    int err = ready();
    if (err < 0)
        return err;
    mutex_lock(&audio.lock);
    struct audio_device *d = audio.dev;
    bool ok = d->hw_volume && d->read_volume_amp(d, gain, muted);
    *steps = d->volume_steps;
    mutex_unlock(&audio.lock);
    return ok ? 0 : -ENOSYS;
}

/* ---------------------------------------------------------- the thread -- */

static int audio_thread(void *argument)
{
    (void)argument;
    struct audio_device *d = hda_probe();
    if (d == NULL) {
        klog_info("No sound device (HD Audio): programs will play nothing");
        set_state(NONE);
        return 0;
    }
    mutex_lock(&audio.lock);
    audio.dev = d;
    d->set_volume(d, audio.volume, audio.muted);
    audio.headphones = d->check_jacks(d);
    set_state(READY);
    mutex_unlock(&audio.lock);

    uint64_t next_jack_check = timer_uptime_ms() + JACK_CHECK_MS;
    for (;;) {
        mutex_lock(&audio.lock);
        if (state() != READY) {
            mutex_unlock(&audio.lock);
            return 1;
        }
        update();
        if (timer_uptime_ms() >= next_jack_check) {
            bool headphones = d->check_jacks(d);
            if (headphones != audio.headphones)
                klog_info("Sound: headphones %s", headphones ? "plugged in" : "unplugged");
            audio.headphones = headphones;
            next_jack_check = timer_uptime_ms() + JACK_CHECK_MS;
        }
        bool running = audio.running;
        mutex_unlock(&audio.lock);
        thread_sleep_ms(running ? 5 : 100);
    }
}

void audio_init(void)
{
    struct thread *t = thread_create("audio", audio_thread, NULL);
    if (t == NULL) {
        klog_warn("Sound: could not start the audio thread");
        set_state(NONE);
        return;
    }
    thread_detach(t);
}
