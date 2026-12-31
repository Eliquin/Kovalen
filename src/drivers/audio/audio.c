/*
 * audio.c - the audio layer: one sound output, its volume, and the mixer
 * that lets every program play on it at once. The hardware side is a
 * driver behind struct audio_device (audio_device.h); today that is HD
 * Audio (hda.c). The samples themselves are mixed by mixer.c.
 *
 *    program ---> stream ring --.
 *    program ---> stream ring ---+--> mixer.c --> the device's ring --> DAC
 *    AUDIO_PLAY -> its stream --'     (here, every 5 ms)
 *
 * STREAMS AND PROGRAMS
 * A stream (struct audio_stream) is a kernel object behind a handle: a
 * mixer stream (mixer.h) plus a lock for its writers. Each belongs to a
 * PROGRAM (struct sound_program, one per process that makes sound, at
 * most AUDIO_PROGRAMS_MAX): the program's volume and mute apply to all
 * its streams, and it owns the stream the old calls use (AUDIO_PLAY,
 * AUDIO_STOP, AUDIO_FADE_OUT), made on its first AUDIO_PLAY - so programs
 * written before the mixer play together without knowing it. A stream
 * handle that is closed (or whose program ends: its handles are closed)
 * fades out over 5 ms and is freed by the mixer thread when the fade is
 * done. A program's record and its AUDIO_PLAY stream are let go when the
 * mixer thread sees the process is gone (it looks every 250 ms).
 *
 * THE DEVICE'S RING
 * The hardware plays a ring buffer in DMA memory (128 KiB, 0.68 s), round
 * and round, as long as its stream runs. Positions are counted in output
 * frames since boot, 64-bit, never wrapping; frame f lives in the ring at
 * (f - ring_base) % ring_frames, where ring_base is the frame at which
 * the device was last started.
 *
 *            hw_frames      +margin              mixer.frame
 *                v             v                     v
 *   ...silence...[ the FIFO may ][ mixed, not played ]...silence...
 *                [ have it      ]
 *
 * hw_frames is what the hardware has played (from its position register,
 * LPIB, every pass). Everything it has played is overwritten with silence
 * at once, so if the mixer is late the hardware plays silence - never old
 * sound again. The mixer writes only at or beyond hw_frames + margin (the
 * hardware reads ahead into its FIFO).
 *
 * TIMING
 * The mixer thread (high priority) wakes every AUDIO_PERIOD_MS (5 ms,
 * with a precise one-shot timer: wait_queue_wait_ns) - or at once when
 * audio_refill_now() is called, which a driver interrupt may do - reads
 * the hardware's position and mixes until it is `lead` ahead of it:
 * AUDIO_LEAD_MIN_MS (15 ms) normally. If it finds the hardware past what
 * was mixed (it was late - a busy machine), that is an UNDERRUN: counted,
 * the hardware played silence, mixing goes on from where the hardware is
 * now (the streams lose no samples: they were simply not played in the
 * gap), and the lead doubles, up to AUDIO_LEAD_MAX_MS (60 ms), coming
 * back 1 ms at a time after each 5 s without one. So the delay from a
 * write to the speaker is the stream's own buffer + 15 ms (+ the 5 ms
 * period and the FIFO, about 1 ms) on a quiet machine. With nothing to
 * play for 250 ms the device is stopped and the thread sleeps until a
 * write wakes it (or 100 ms, to watch the headphone jack and the
 * programs that ended).
 *
 * THE CLOCK
 * A stream's playback clock (AUDIO_STREAM_STATUS) is the mixer's record
 * of which output frames came from it (mixer.c, THE CLOCK) read at
 * hw_frames, a position just read from the hardware, together with the
 * moment it was read (timer_uptime_ns, the monotonic clock). On HD Audio
 * LPIB counts the bytes sent over the link to the codec, so it is what
 * is being turned into sound, give or take the codec's few samples.
 *
 * WITHOUT A DEVICE
 * The same code runs against a "null output": a ring in ordinary memory
 * whose position is computed from the clock (48 frames a millisecond
 * since it started). Streams play into it at the real rate, their clocks
 * advance, nothing is heard. The old calls still say -ENODEV. If the
 * hardware breaks while playing, the null output takes over.
 *
 * WHEN THE STREAM FAILS
 * The driver's position() says AUDIO_POSITION_ERROR when its stream
 * broke (HD Audio: a FIFO or descriptor error, or the position standing
 * still while it should run - hda.h). The device is then stopped and
 * started again from a clean ring, as after an idle stop: a click, no
 * more. If it fails again within RECOVER_WINDOW_MS of that restart, it
 * is not coming back: the null output takes over until the next boot
 * (programs keep playing, unheard, their clocks right). A failure long
 * after the last restart gets a restart of its own.
 *
 * VOLUME
 * 0..100, and mute. With an amplifier on the path the codec does it
 * (hda_volume_to_gain maps the percentage onto its dB steps); without one
 * the mixer scales the sum (volume squared: our ears hear loudness
 * roughly logarithmically, and a square is a cheap curve that does about
 * the same). A program's volume and a stream's own use the same curve,
 * and multiply.
 *
 * The volume starts at AUDIO_DEFAULT_VOLUME at every boot.
 *
 * LOCKS
 * audio.lock (a mutex) protects everything here and the mixer; the mixer
 * thread holds it for one pass (well under a millisecond). A stream's
 * write_lock is held by its writer while copying samples into its ring -
 * which may fault in the program's pages and sleep - without audio.lock
 * (mixer.c, THE RING). Flushing takes write_lock, then audio.lock.
 * wake_lock (a spinlock) protects the thread's wake-up and the pass
 * counter writers and DRAIN wait on.
 */
#include "drivers/audio/audio.h"
#include "drivers/audio/audio_device.h"
#include "drivers/audio/mixer.h"
#include "drivers/audio/audio_internal.h"
#include "drivers/audio/capture.h"
#include "drivers/timer.h"
#include "proc/object.h"
#include "proc/process.h"
#include "proc/account_limits.h"
#include "proc/uaccess.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sched/poll.h"
#include "sync/mutex.h"
#include "sync/spinlock.h"
#include "mm/kheap.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "drivers/power/power_activity.h"

#define AUDIO_DEFAULT_VOLUME  60
#define IDLE_STOP_MS          250       /* stop the device after this much silence */
#define IDLE_WAKE_MS          100       /* the thread's sleep while it is stopped */
#define JACK_CHECK_MS         500
#define FORGET_CHECK_MS       250       /* look for programs that ended          */
#define READY_WAIT_MS         2500      /* the first SYS_AUDIO waits for the driver */
#define LEAD_RELAX_MS         5000      /* a calm stretch: the lead shrinks 1 ms */
#define STOP_FADE_MS          3         /* AUDIO_STOP and FLUSH 0: no click      */
#define NULL_RING_FRAMES      16384     /* the null output's ring (0.34 s)       */
#define FRAMES_PER_MS         (MIXER_RATE / 1000)
#define OWN_STREAM_FRAMES     (AUDIO_DEFAULT_BUFFER_BYTES / AUDIO_FRAME_BYTES)
#define RECOVER_WINDOW_MS     10000     /* a second failure this soon: broken */

enum audio_state { STARTING, NONE, READY, BROKEN };

struct audio_stream;

struct sound_program {
    bool     used;
    int64_t  pid;                       /* 0: the kernel (its tests)        */
    char     name[40];
    uint32_t uid;                       /* the account it runs as           */
    unsigned volume;
    bool     muted;
    unsigned streams;                   /* open stream handles              */
    struct audio_stream *own;           /* AUDIO_PLAY's stream, or NULL     */
};

/* K116: a volume someone set for a program, kept after it ends and given
 * to the next program of the same name and account that makes sound.
 * Until the machine restarts; only volumes other than "100, not muted". */
struct remembered_volume {
    bool     used;
    char     name[40];
    uint32_t uid;
    unsigned volume;
    bool     muted;
    uint64_t set_at;                    /* remembered_clock when set        */
};

struct audio_stream {
    struct kobject       object;        /* first: handles point here        */
    struct mixer_stream  ms;
    struct sound_program *program;      /* NULL once closed / let go        */
    struct mutex         write_lock;
    bool                 own;           /* a program's AUDIO_PLAY stream    */
    uint32_t             uid;           /* the account it is counted against
                                         * from attach to free (K153)       */
    bool                 writable;      /* as last told to SYS_HANDLE_WAIT  */
};

static struct {
    struct mutex lock;
    int      state;                     /* enum audio_state (read without the lock) */
    struct audio_device *dev;           /* the output: the hardware or null */
    struct audio_device *hardware;      /* the sound device (NULL: none)    */
    unsigned volume;
    bool     muted;
    bool     headphones;
    uint64_t jack_checks;               /* answers applied (tests)          */
    /* K1193 (THE JACK THREAD): changes whenever the output device or the
     * state does, so a jack sensed across such a change is not applied
     * (atomic; read and compared under `lock`). */
    uint64_t jack_generation;
    struct mixer mixer;
    bool     running;                   /* the device's stream plays        */
    uint64_t ring_base;                 /* the frame at ring position 0     */
    uint64_t hw_frames;                 /* frames the device has played     */
    uint64_t hw_read_ns;                /* when hw_frames was read          */
    uint32_t last_pos;                  /* the ring position read then      */
    uint32_t lead;                      /* frames to mix ahead (TIMING)     */
    bool     sounding;                  /* the last pass mixed sound        */
    uint64_t underruns;
    uint64_t skipped;                   /* output frames underruns skipped  */
    uint64_t calm_since;                /* ms: last underrun or lead change */
    uint64_t recoveries;                /* stream restarts (WHEN THE STREAM FAILS) */
    uint64_t recovered_at;              /* ms: the last one (0: none yet)    */
    unsigned inject_errors;             /* tests: position errors to pretend */
    uint64_t idle_since;                /* ms: when it went quiet (0: busy) */
    unsigned streams;                   /* audio_stream structs alive       */
    struct sound_program programs[AUDIO_PROGRAMS_MAX];
    struct remembered_volume remembered[AUDIO_PROGRAMS_MAX];
    uint64_t remembered_clock;          /* for "least recently set"         */
} audio = {
    .lock = MUTEX_INIT(audio.lock, "audio"),
    .state = STARTING,
    .volume = AUDIO_DEFAULT_VOLUME,
    .lead = AUDIO_LEAD_MIN_MS * FRAMES_PER_MS,
};

static struct spinlock wake_lock = SPINLOCK_INIT("audio wake");
static struct wait_queue wake_queue = WAIT_QUEUE_INIT(wake_queue, "audio mixer");
static struct wait_queue progress_queue = WAIT_QUEUE_INIT(progress_queue, "audio progress");
static bool wake_pending;               /* under wake_lock                  */
static uint64_t passes;                 /* under wake_lock: passes finished */

static int state(void)
{
    return __atomic_load_n(&audio.state, __ATOMIC_ACQUIRE);
}

static void set_state(int s)
{
    __atomic_store_n(&audio.state, s, __ATOMIC_RELEASE);
    __atomic_add_fetch(&audio.jack_generation, 1, __ATOMIC_ACQ_REL);
}

/* The output from now on (`lock` held). */
static void use_device(struct audio_device *d)
{
    audio.dev = d;
    __atomic_add_fetch(&audio.jack_generation, 1, __ATOMIC_ACQ_REL);
}

bool audio_wait_ready(uint64_t timeout_ms)
{
    uint64_t deadline = timer_deadline_ms(timeout_ms);
    while (state() == STARTING && timer_ticks() < deadline)
        thread_sleep_ms(5);
    return state() == READY;
}

/* The old calls: 0 if there is a sound device; else why not. */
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

/* Streams: 0 once the driver has started, with or without a device. */
static int started(void)
{
    if (state() == STARTING)
        audio_wait_ready(READY_WAIT_MS);
    return state() == STARTING ? -EAGAIN : 0;
}

void audio_lock(void)
{
    mutex_lock(&audio.lock);
}

void audio_unlock(void)
{
    mutex_unlock(&audio.lock);
}

struct audio_device *audio_hardware_locked(void)
{
    return audio.hardware;
}

int audio_started(void)
{
    return started();
}

void audio_refill_now(void)
{
    uint64_t flags = spin_lock_irqsave(&wake_lock);
    wake_pending = true;
    wait_queue_wake_all(&wake_queue);
    spin_unlock_irqrestore(&wake_lock, flags);
}

static uint64_t ns_to_frames(uint64_t ns)
{
    /* 48000 / 1e9 = 6 / 125000, without overflowing. */
    return ns / 125000 * 6 + ns % 125000 * 6 / 125000;
}

/* ------------------------------------------------------ the null output -- */

static struct {
    struct audio_device dev;
    uint64_t start_ns;
} null_output;

static bool null_start(struct audio_device *d)
{
    (void)d;
    null_output.start_ns = timer_uptime_ns();
    return true;
}

static void null_stop(struct audio_device *d)
{
    (void)d;
}

static int64_t null_position(struct audio_device *d)
{
    uint64_t frames = ns_to_frames(timer_uptime_ns() - null_output.start_ns);
    return (int64_t)(frames % (d->ring_bytes / AUDIO_FRAME_BYTES) * AUDIO_FRAME_BYTES);
}

static void null_set_volume(struct audio_device *d, unsigned volume, bool muted)
{
    (void)d; (void)volume; (void)muted;
}

static bool null_sense_jacks(struct audio_device *d, bool *headphones)
{
    (void)d;
    *headphones = false;
    return false;
}

static void null_apply_jacks(struct audio_device *d, bool headphones)
{
    (void)d; (void)headphones;
}

static void null_output_name(struct audio_device *d, bool headphones, char *out, size_t size)
{
    (void)d; (void)headphones;
    strlcpy(out, "None", size);
}

static bool null_read_volume_amp(struct audio_device *d, unsigned *gain, bool *muted)
{
    (void)d; (void)gain; (void)muted;
    return false;
}

static bool null_output_init(void)
{
    struct audio_device *d = &null_output.dev;
    d->ring_bytes = NULL_RING_FRAMES * AUDIO_FRAME_BYTES;
    d->ring = kzalloc(d->ring_bytes);
    if (d->ring == NULL)
        return false;
    strlcpy(d->name, "No sound device", sizeof d->name);
    d->start = null_start;
    d->stop = null_stop;
    d->position = null_position;
    d->set_volume = null_set_volume;
    d->sense_jacks = null_sense_jacks;
    d->apply_jacks = null_apply_jacks;
    d->output_name = null_output_name;
    d->read_volume_amp = null_read_volume_amp;
    return true;
}

static bool on_null_output(void)
{
    return audio.dev == &null_output.dev;
}

/* ----------------------------------------- the device's ring (lock held) -- */

static uint32_t ring_frames(void)
{
    return (uint32_t)(audio.dev->ring_bytes / AUDIO_FRAME_BYTES);
}

static uint32_t margin_frames(void)
{
    return (uint32_t)((audio.dev->margin + AUDIO_FRAME_BYTES - 1) / AUDIO_FRAME_BYTES);
}

static uint32_t ring_at(uint64_t frame)
{
    return (uint32_t)((frame - audio.ring_base) % ring_frames());
}

/* Silence `frames` frames of the ring from output frame `from`. */
static void ring_silence(uint64_t from, uint64_t frames)
{
    uint32_t total = ring_frames();
    if (frames > total)
        frames = total;
    uint32_t at = ring_at(from);
    while (frames > 0) {
        uint32_t n = total - at < frames ? total - at : (uint32_t)frames;
        memset(audio.dev->ring + (size_t)at * AUDIO_FRAME_BYTES, 0, (size_t)n * AUDIO_FRAME_BYTES);
        frames -= n;
        at = 0;
    }
}

/* The software part of the master volume (VOLUME above). */
static void master_update(void)
{
    struct audio_device *d = audio.dev;
    uint32_t gain;
    if (d->hw_volume)
        gain = audio.muted && !d->hw_mute ? 0 : MIXER_GAIN_UNITY;
    else
        gain = audio.muted ? 0 : mixer_volume_gain(audio.volume);
    audio.mixer.master_gain = gain;
}

static void broken(const char *why)
{
    klog_warn("Sound: %s; no more sound until the next boot (programs play into nothing)",
              why);
    if (audio.running)
        audio.dev->stop(audio.dev);
    audio.running = false;
    use_device(&null_output.dev);
    set_state(BROKEN);
    master_update();
}

static void start_device(void);
static void stop_device(void);

/* The stream broke (WHEN THE STREAM FAILS): restart it, or give up. */
static void stream_failed(const char *why)
{
    uint64_t now = timer_uptime_ms();
    if (audio.recovered_at != 0 && now - audio.recovered_at < RECOVER_WINDOW_MS) {
        char text[112];
        ksnprintf(text, sizeof text, "%s again, %lu ms after it was restarted", why,
                  (unsigned long)(now - audio.recovered_at));
        broken(text);
        return;
    }
    klog_warn("Sound: %s; restarting it", why);
    audio.recoveries++;
    audio.recovered_at = now;
    stop_device();
    start_device();                     /* (broken() if it doesn't start) */
}

/* Read where the hardware is: silence what it played, count it. False:
 * the device is gone or its stream failed (restarted, or the null output
 * took over): nothing more in this pass. */
static bool update_position(void)
{
    struct audio_device *d = audio.dev;
    if (!audio.running)
        return true;
    int64_t position;
    if (audio.inject_errors > 0 && !on_null_output()) {
        audio.inject_errors--;
        position = AUDIO_POSITION_ERROR;
        d->fault = "the output stream failed (a test's injected error)";
    } else {
        position = d->position(d);
    }
    if (position == AUDIO_POSITION_ERROR) {
        stream_failed(d->fault != NULL ? d->fault : "the output stream failed");
        return false;
    }
    if (position < 0) {
        broken("the device is gone");
        return false;
    }
    uint32_t total = ring_frames();
    uint32_t pos = (uint32_t)((uint64_t)position / AUDIO_FRAME_BYTES % total);
    uint64_t now = timer_uptime_ns();
    uint64_t delta = (pos + total - audio.last_pos) % total;
    /* Asleep for more than a whole lap (a stalled machine): the position
     * alone can't say how many laps went by; the clock can. */
    uint64_t elapsed = ns_to_frames(now - audio.hw_read_ns);
    if (elapsed > total)
        delta += (elapsed - delta + total / 2) / total * total;
    ring_silence(audio.hw_frames, delta);
    audio.hw_frames += delta;
    audio.last_pos = pos;
    audio.hw_read_ns = now;
    return true;
}

/* Mix until output frame `target` (into the device's ring). */
static void mix_until(uint64_t target)
{
    uint32_t total = ring_frames();
    while (audio.mixer.frame < target) {
        uint32_t at = ring_at(audio.mixer.frame);
        uint64_t n = target - audio.mixer.frame;
        if (n > total - at)
            n = total - at;
        int16_t *out = (int16_t *)(audio.dev->ring + (size_t)at * AUDIO_FRAME_BYTES);
        if (mixer_render(&audio.mixer, out, (size_t)n))
            audio.sounding = true;
    }
}

static void start_device(void)
{
    struct audio_device *d = audio.dev;
    memset(d->ring, 0, d->ring_bytes);
    uint64_t base = audio.hw_frames > audio.mixer.frame ? audio.hw_frames : audio.mixer.frame;
    mixer_skip(&audio.mixer, base - audio.mixer.frame);
    audio.hw_frames = audio.ring_base = base;
    audio.last_pos = 0;
    audio.sounding = false;
    mix_until(base + margin_frames() + audio.lead);
    if (!d->start(d)) {
        memset(d->ring, 0, d->ring_bytes);
        broken("the output stream does not start");
        return;
    }
    audio.running = true;
    audio.hw_read_ns = timer_uptime_ns();
    audio.idle_since = 0;
    /* Starting told the driver how far its FIFO reads ahead: mix that
     * much more, or the first pass would find it "behind". */
    mix_until(base + margin_frames() + audio.lead);
}

static void stop_device(void)
{
    struct audio_device *d = audio.dev;
    d->stop(d);
    memset(d->ring, 0, d->ring_bytes);
    audio.running = false;
    audio.idle_since = 0;
}

/* One pass of the mixer thread (TIMING). */
static void mix_pass(uint64_t now_ms)
{
    if (!audio.running) {
        if (mixer_has_work(&audio.mixer))
            start_device();
        return;
    }
    if (!update_position())
        return;
    uint64_t ahead = audio.hw_frames + margin_frames();
    if (ahead > audio.mixer.frame) {
        uint64_t behind = ahead - audio.mixer.frame;
        if (audio.sounding || mixer_has_work(&audio.mixer)) {
            audio.underruns++;
            audio.skipped += behind;
            audio.calm_since = now_ms;
            uint32_t lead = audio.lead * 2;
            audio.lead = lead < AUDIO_LEAD_MAX_MS * FRAMES_PER_MS ? lead
                                                                 : AUDIO_LEAD_MAX_MS * FRAMES_PER_MS;
        }
        mixer_skip(&audio.mixer, behind);
    }
    audio.sounding = false;
    mix_until(ahead + audio.lead);
    if (audio.lead > AUDIO_LEAD_MIN_MS * FRAMES_PER_MS && now_ms - audio.calm_since >= LEAD_RELAX_MS) {
        audio.lead -= FRAMES_PER_MS;
        audio.calm_since = now_ms;
    }
    if (audio.sounding || mixer_has_work(&audio.mixer))
        audio.idle_since = 0;
    else if (audio.idle_since == 0)
        audio.idle_since = now_ms;
    else if (now_ms - audio.idle_since >= IDLE_STOP_MS)
        stop_device();
}

/* ------------------------------------------------- streams (lock held) -- */

static struct audio_stream *stream_of(struct kobject *object)
{
    KASSERT(object->type == KOBJECT_AUDIO_STREAM);
    return (struct audio_stream *)object;
}

static struct audio_stream *stream_of_ms(struct mixer_stream *ms)
{
    return (struct audio_stream *)((char *)ms - offsetof(struct audio_stream, ms));
}

static uint32_t program_gain(const struct sound_program *p)
{
    return p == NULL || p->muted ? 0 : mixer_volume_gain(p->volume);
}

static size_t writable_threshold(const struct audio_stream *s)
{
    return s->ms.ring_frames / 4 > 0 ? s->ms.ring_frames / 4 : 1;
}

static void stream_free(struct audio_stream *s)
{
    mixer_remove(&s->ms);
    mixer_stream_free(&s->ms);
    account_release(s->uid, ACCOUNT_AUDIO_STREAMS, 1);
    kfree(s);
    audio.streams--;
}

/* Frames of the stream given and not heard yet (in its rate). */
static uint64_t unheard(const struct audio_stream *s)
{
    const struct mixer_stream *ms = &s->ms;
    uint64_t heard = mixer_stream_position(ms, audio.hw_frames);
    uint64_t mixed = ms->play_pos > heard ? (ms->play_pos - heard) / MIXER_RATE : 0;
    return mixer_stream_queued(ms) + (ms->have_cur ? 1 : 0) + mixed;
}

static bool drained(const struct audio_stream *s)
{
    const struct mixer_stream *ms = &s->ms;
    return mixer_stream_queued(ms) == 0 && !ms->have_cur && ms->fade_left == 0 &&
           audio.hw_frames >= ms->last_out;
}

static bool stream_sounds(const struct audio_stream *s)
{
    return !s->ms.paused && !s->ms.dead && (mixer_stream_playing(&s->ms) || unheard(s) > 0);
}

/* After a pass: free what has faded out, tell writers there is room. */
static void sweep(void)
{
    list_for_each_safe(node, &audio.mixer.streams) {
        struct audio_stream *s = stream_of_ms(list_entry(node, struct mixer_stream, node));
        if (s->ms.dead) {
            stream_free(s);
            continue;
        }
        if (!s->own && !s->ms.closing && !__atomic_load_n(&s->writable, __ATOMIC_RELAXED) &&
            mixer_stream_room(&s->ms) >= writable_threshold(s)) {
            __atomic_store_n(&s->writable, true, __ATOMIC_RELAXED);
            poll_notify(&s->object);
        }
    }
}

static struct sound_program *find_program(int64_t pid)
{
    for (unsigned i = 0; i < AUDIO_PROGRAMS_MAX; i++)
        if (audio.programs[i].used && audio.programs[i].pid == pid)
            return &audio.programs[i];
    return NULL;
}

static struct remembered_volume *find_remembered(const char *name, uint32_t uid)
{
    for (unsigned i = 0; i < AUDIO_PROGRAMS_MAX; i++) {
        struct remembered_volume *r = &audio.remembered[i];
        if (r->used && r->uid == uid && strcmp(r->name, name) == 0)
            return r;
    }
    return NULL;
}

/* Keep (or, for 100 and not muted, forget) a's volume under its name. */
static void remember_volume(const struct sound_program *a)
{
    if (a->pid == 0)
        return;                         /* the kernel's own tests */
    struct remembered_volume *r = find_remembered(a->name, a->uid);
    if (a->volume == AUDIO_VOLUME_MAX && !a->muted) {
        if (r != NULL)
            r->used = false;
        return;
    }
    if (r == NULL) {
        r = &audio.remembered[0];       /* full: the least recently set goes */
        for (unsigned i = 0; i < AUDIO_PROGRAMS_MAX; i++) {
            struct remembered_volume *c = &audio.remembered[i];
            if (!c->used) {
                r = c;
                break;
            }
            if (c->set_at < r->set_at)
                r = c;
        }
    }
    r->used = true;
    strlcpy(r->name, a->name, sizeof r->name);
    r->uid = a->uid;
    r->volume = a->volume;
    r->muted = a->muted;
    r->set_at = ++audio.remembered_clock;
}

/* The calling program's record; made if `create` (NULL: no room). */
static struct sound_program *caller_program(bool create)
{
    struct process *p = process_current();
    int64_t pid = p != NULL ? process_pid(p) : 0;
    struct sound_program *found = find_program(pid);
    if (found != NULL || !create)
        return found;
    for (unsigned i = 0; i < AUDIO_PROGRAMS_MAX; i++) {
        struct sound_program *a = &audio.programs[i];
        if (a->used)
            continue;
        memset(a, 0, sizeof *a);
        a->used = true;
        a->pid = pid;
        strlcpy(a->name, p != NULL ? p->name : "kernel", sizeof a->name);
        a->uid = p != NULL ? p->cred.uid : 0;
        a->volume = AUDIO_VOLUME_MAX;
        const struct remembered_volume *r = p != NULL ? find_remembered(a->name, a->uid) : NULL;
        if (r != NULL) {
            a->volume = r->volume;
            a->muted = r->muted;
        }
        return a;
    }
    return NULL;
}

/* Programs that have ended: their AUDIO_PLAY stream fades out, and the
 * record goes once no stream of theirs is left. Returns how many records
 * of ended programs are still kept (streams still closing). */
static unsigned forget_ended_programs(void)
{
    unsigned kept = 0;
    for (unsigned i = 0; i < AUDIO_PROGRAMS_MAX; i++) {
        struct sound_program *a = &audio.programs[i];
        if (!a->used || a->pid == 0)
            continue;
        /* Gone, or a zombie: every thread of it has left (none can be
         * writing into its stream any more) and its handles are closed. */
        struct process *p = process_find(a->pid);
        bool alive = p != NULL && p->state == PROCESS_ALIVE;
        if (p != NULL)
            process_put(p);
        if (alive)
            continue;
        if (a->own != NULL) {
            a->own->program = NULL;
            mixer_stream_close(&a->own->ms);
            a->own = NULL;
        }
        if (a->streams == 0)
            a->used = false;
        else
            kept++;
    }
    return kept;
}

/* ------------------------------------------------- the stream object -- */

static void stream_destroy(struct kobject *object)
{
    struct audio_stream *s = stream_of(object);
    mutex_lock(&audio.lock);
    if (s->program != NULL) {
        KASSERT(s->program->streams > 0);
        s->program->streams--;
        s->program = NULL;
    }
    mixer_stream_close(&s->ms);
    if (s->ms.dead)
        stream_free(s);
    mutex_unlock(&audio.lock);
    audio_refill_now();
}

static uint32_t stream_poll(struct kobject *object, uint32_t rights)
{
    (void)rights;
    struct audio_stream *s = stream_of(object);
    return mixer_stream_room(&s->ms) >= writable_threshold(s) ? HANDLE_WRITABLE : 0;
}

static const struct kobject_ops stream_ops = {
    .destroy = stream_destroy,
    .poll = stream_poll,
};

/* A new stream, not attached to anything yet (no lock needed). */
static int stream_new(uint32_t format, uint32_t channels, uint32_t rate, uint32_t frames,
                      struct audio_stream **out)
{
    struct audio_stream *s = kzalloc(sizeof *s);
    if (s == NULL)
        return -ENOMEM;
    int err = mixer_stream_init(&s->ms, format, channels, rate, frames);
    if (err < 0) {
        kfree(s);
        return err;
    }
    mutex_init(&s->write_lock, "audio stream");
    s->writable = true;
    *out = s;
    return 0;
}

static void stream_discard(struct audio_stream *s)
{
    mixer_stream_free(&s->ms);
    kfree(s);
}

/* Attach a new stream to program `a` and the mixer, already counted
 * against a's account (account_charge). Lock held. */
static void stream_attach(struct audio_stream *s, struct sound_program *a)
{
    s->program = a;
    s->uid = a->uid;
    s->ms.extra_gain = program_gain(a);
    mixer_add(&audio.mixer, &s->ms);
    audio.streams++;
}

static int kernel_copy(void *to, const void *from, size_t bytes)
{
    memcpy(to, from, bytes);
    return 0;
}

static uint64_t pass_count(void)
{
    uint64_t flags = spin_lock_irqsave(&wake_lock);
    uint64_t n = passes;
    spin_unlock_irqrestore(&wake_lock, flags);
    return n;
}

/* Sleep until the mixer has made a pass after `seen` (pass_count), or the
 * tick `deadline`: 0, -ETIMEDOUT, -EINTR. */
static int wait_for_pass(uint64_t seen, uint64_t deadline)
{
    uint64_t flags = spin_lock_irqsave(&wake_lock);
    int err = 0;
    while (passes == seen && err == 0)
        err = wait_queue_wait_interruptible(&progress_queue, &wake_lock, deadline);
    spin_unlock_irqrestore(&wake_lock, flags);
    return err;
}

/* Write whole frames into the stream's ring (THE RING, mixer.c). */
static int64_t stream_put(struct audio_stream *s, const void *data, size_t bytes, bool wait,
                          bool from_user)
{
    struct mixer_stream *ms = &s->ms;
    size_t frames = bytes / ms->frame_bytes, done = 0;
    while (done < frames) {
        uint64_t seen = pass_count();
        mutex_lock(&s->write_lock);
        size_t room = mixer_stream_room(ms);
        size_t n = frames - done < room ? frames - done : room;
        bool was_empty = mixer_stream_queued(ms) == 0;
        int err = 0;
        if (n > 0) {
            __atomic_store_n(&ms->draining, false, __ATOMIC_RELAXED);
            err = mixer_stream_put(ms, (const uint8_t *)data + done * ms->frame_bytes, n,
                                   from_user ? copy_from_user : kernel_copy);
            if (err == 0) {
                done += n;
                if (room - n < writable_threshold(s))
                    __atomic_store_n(&s->writable, false, __ATOMIC_RELAXED);
            }
        }
        mutex_unlock(&s->write_lock);
        if (err < 0)
            return done > 0 ? (int64_t)(done * ms->frame_bytes) : -EFAULT;
        if (n > 0 && (was_empty || !__atomic_load_n(&audio.running, __ATOMIC_RELAXED)))
            audio_refill_now();             /* start (or restart) at once */
        if (done == frames || !wait)
            break;
        err = wait_for_pass(seen, WAIT_FOREVER);
        if (err < 0)
            return done > 0 ? (int64_t)(done * ms->frame_bytes) : err;
    }
    return (int64_t)(done * ms->frame_bytes);
}

static uint64_t stream_flush(struct audio_stream *s, uint32_t fade_frames)
{
    mutex_lock(&s->write_lock);
    mutex_lock(&audio.lock);
    uint64_t dropped = mixer_stream_flush(&s->ms, fade_frames);
    mutex_unlock(&audio.lock);
    mutex_unlock(&s->write_lock);
    audio_refill_now();
    return dropped;
}

/* -------------------------------------------------------- stream calls -- */

int audio_stream_open(const struct audio_stream_config *c, struct kobject **out)
{
    if ((c->format != AUDIO_FORMAT_S16 && c->format != AUDIO_FORMAT_F32) ||
        (c->channels != 1 && c->channels != 2) ||
        c->rate < AUDIO_STREAM_RATE_MIN || c->rate > AUDIO_STREAM_RATE_MAX ||
        (c->buffer_ms != 0 && (c->buffer_ms < AUDIO_STREAM_BUFFER_MS_MIN ||
                               c->buffer_ms > AUDIO_STREAM_BUFFER_MS_MAX)) ||
        c->volume > AUDIO_VOLUME_MAX || (c->flags & ~AUDIO_STREAM_CONFIG_FLAGS) ||
        c->reserved[0] != 0 || c->reserved[1] != 0)
        return -EINVAL;
    int err = started();
    if (err < 0)
        return err;
    uint32_t frame_bytes = (c->format == AUDIO_FORMAT_F32 ? 4 : 2) * c->channels;
    uint32_t ms = c->buffer_ms != 0 ? c->buffer_ms : AUDIO_STREAM_BUFFER_MS_DEFAULT;
    uint32_t frames = (uint32_t)((uint64_t)ms * c->rate / 1000);
    if ((uint64_t)frames * frame_bytes > AUDIO_STREAM_BUFFER_BYTES_MAX)
        frames = AUDIO_STREAM_BUFFER_BYTES_MAX / frame_bytes;
    struct audio_stream *s;
    err = stream_new(c->format, c->channels, c->rate, frames, &s);
    if (err < 0)
        return err;
    kobject_init(&s->object, KOBJECT_AUDIO_STREAM, &stream_ops);
    s->ms.volume = c->volume;
    s->ms.muted = (c->flags & AUDIO_STREAM_START_MUTED) != 0;
    s->ms.paused = (c->flags & AUDIO_STREAM_START_PAUSED) != 0;

    mutex_lock(&audio.lock);
    struct sound_program *a = caller_program(true);
    if (a == NULL || audio.streams >= AUDIO_STREAMS_MAX)
        err = -ENFILE;
    else if (a->streams >= AUDIO_STREAMS_PER_PROGRAM)
        err = -EMFILE;
    else if (!account_charge(a->uid, ACCOUNT_AUDIO_STREAMS, 1))
        err = -ENFILE;                      /* the account's share (K153) */
    if (err == 0) {
        a->streams++;
        stream_attach(s, a);
    } else if (a != NULL && a->streams == 0 && a->own == NULL) {
        a->used = false;                    /* (made just now, for nothing) */
    }
    mutex_unlock(&audio.lock);
    if (err < 0) {
        stream_discard(s);
        return err;
    }
    *out = &s->object;
    return 0;
}

int64_t audio_stream_write(struct kobject *stream, const void *data, size_t bytes,
                           uint32_t flags, bool from_user)
{
    struct audio_stream *s = stream_of(stream);
    if ((flags & ~AUDIO_WRITE_WAIT) || bytes % s->ms.frame_bytes != 0)
        return -EINVAL;
    return stream_put(s, data, bytes, (flags & AUDIO_WRITE_WAIT) != 0, from_user);
}

int audio_stream_pause(struct kobject *stream, bool pause)
{
    struct audio_stream *s = stream_of(stream);
    mutex_lock(&audio.lock);
    mixer_stream_pause(&s->ms, pause);
    mutex_unlock(&audio.lock);
    audio_refill_now();
    return 0;
}

int64_t audio_stream_flush(struct kobject *stream, unsigned fade_ms)
{
    if (fade_ms > AUDIO_FADE_MAX_MS)
        return -EINVAL;
    struct audio_stream *s = stream_of(stream);
    uint32_t fade = (fade_ms != 0 ? fade_ms : STOP_FADE_MS) * FRAMES_PER_MS;
    return (int64_t)(stream_flush(s, fade) * s->ms.frame_bytes);
}

int audio_stream_drain(struct kobject *stream, uint64_t timeout_ms)
{
    if (timeout_ms > AUDIO_DRAIN_MAX_MS)
        return -EINVAL;
    struct audio_stream *s = stream_of(stream);
    __atomic_store_n(&s->ms.draining, true, __ATOMIC_RELAXED);
    audio_refill_now();
    uint64_t deadline = timer_deadline_ms(timeout_ms);
    for (;;) {
        uint64_t seen = pass_count();
        mutex_lock(&audio.lock);
        update_position();
        bool done = drained(s);
        mutex_unlock(&audio.lock);
        if (done)
            return 0;
        if (timeout_ms == 0 || timer_ticks() >= deadline)
            return -ETIMEDOUT;
        int err = wait_for_pass(seen, deadline);
        if (err == -EINTR)
            return err;
    }
}

int audio_stream_set_volume(struct kobject *stream, unsigned volume, bool muted)
{
    if (volume > AUDIO_VOLUME_MAX)
        return -EINVAL;
    struct audio_stream *s = stream_of(stream);
    mutex_lock(&audio.lock);
    s->ms.volume = volume;
    s->ms.muted = muted;
    mutex_unlock(&audio.lock);
    return 0;
}

int audio_stream_status(struct kobject *stream, struct audio_stream_status *out)
{
    struct audio_stream *s = stream_of(stream);
    const struct mixer_stream *ms = &s->ms;
    memset(out, 0, sizeof *out);
    mutex_lock(&audio.lock);
    update_position();
    uint64_t heard = mixer_stream_position(ms, audio.hw_frames);
    uint64_t waiting = unheard(s);
    uint64_t lead = audio.running ? audio.mixer.frame - audio.hw_frames
                                  : margin_frames() + audio.lead;
    out->played_frames = heard / MIXER_RATE;
    out->time_ns = audio.running ? audio.hw_read_ns : timer_uptime_ns();
    out->latency_ns = mixer_stream_queued(ms) * 1000000000ull / ms->rate +
                      lead * 1000000000ull / MIXER_RATE;
    out->written_frames = __atomic_load_n(&ms->accepted, __ATOMIC_RELAXED);
    out->dropped_frames = ms->dropped;
    out->queued_frames = (uint32_t)waiting;
    out->buffer_frames = ms->ring_frames;
    out->room_frames = (uint32_t)mixer_stream_room(ms);
    out->underruns = ms->underruns;
    out->flags = (stream_sounds(s) ? AUDIO_STREAM_FLAG_PLAYING : 0) |
                 (ms->paused ? AUDIO_STREAM_FLAG_PAUSED : 0) |
                 (ms->muted ? AUDIO_STREAM_FLAG_MUTED : 0) |
                 (drained(s) ? AUDIO_STREAM_FLAG_DRAINED : 0) |
                 (on_null_output() ? AUDIO_STREAM_FLAG_NO_DEVICE : 0);
    out->rate = ms->rate;
    out->volume = ms->volume;
    mutex_unlock(&audio.lock);
    return 0;
}

/* ------------------------------------------------------------ programs -- */

size_t audio_list_programs(struct audio_program *out, size_t max)
{
    size_t count = 0;
    mutex_lock(&audio.lock);
    update_position();
    for (unsigned i = 0; i < AUDIO_PROGRAMS_MAX; i++) {
        const struct sound_program *a = &audio.programs[i];
        if (!a->used)
            continue;
        if (count < max) {
            struct audio_program *e = &out[count];
            memset(e, 0, sizeof *e);
            e->pid = a->pid;
            e->volume = a->volume;
            e->streams = a->streams + (a->own != NULL ? 1 : 0);
            e->flags = a->muted ? AUDIO_PROGRAM_MUTED : 0;
            strlcpy(e->name, a->name, sizeof e->name);
            list_for_each(node, &audio.mixer.streams) {
                struct audio_stream *s = stream_of_ms(list_entry(node, struct mixer_stream, node));
                if (s->program == a && stream_sounds(s))
                    e->flags |= AUDIO_PROGRAM_PLAYING;
            }
        }
        count++;
    }
    mutex_unlock(&audio.lock);
    return count;
}

void audio_forget_volumes(void)
{
    mutex_lock(&audio.lock);
    memset(audio.remembered, 0, sizeof audio.remembered);
    mutex_unlock(&audio.lock);
}

int audio_set_program_volume(int64_t pid, unsigned volume, bool muted)
{
    if (volume > AUDIO_VOLUME_MAX)
        return -EINVAL;
    mutex_lock(&audio.lock);
    struct sound_program *a = find_program(pid);
    if (a != NULL) {
        a->volume = volume;
        a->muted = muted;
        remember_volume(a);
        list_for_each(node, &audio.mixer.streams) {
            struct audio_stream *s = stream_of_ms(list_entry(node, struct mixer_stream, node));
            if (s->program == a)
                s->ms.extra_gain = program_gain(a);
        }
    }
    mutex_unlock(&audio.lock);
    return a != NULL ? 0 : -ESRCH;
}

/* ------------------------------------------------------- the old calls -- */

/* The calling program's AUDIO_PLAY stream (made if `create`): 0, or
 * -ENFILE / -ENOMEM; *out NULL if there is none and none was made. */
static int own_stream(bool create, struct audio_stream **out)
{
    mutex_lock(&audio.lock);
    struct sound_program *a = caller_program(false);
    *out = a != NULL ? a->own : NULL;
    mutex_unlock(&audio.lock);
    if (*out != NULL || !create)
        return 0;
    struct audio_stream *s;
    int err = stream_new(AUDIO_FORMAT_S16, AUDIO_CHANNELS, AUDIO_SAMPLE_RATE, OWN_STREAM_FRAMES, &s);
    if (err < 0)
        return err;
    s->own = true;
    s->ms.count_underruns = false;      /* (no DRAIN: running dry is the end) */
    mutex_lock(&audio.lock);
    a = caller_program(true);
    if (a == NULL || (a->own == NULL && (audio.streams >= AUDIO_STREAMS_MAX ||
                                         !account_charge(a->uid, ACCOUNT_AUDIO_STREAMS, 1)))) {
        err = -ENFILE;
    } else if (a->own == NULL) {
        stream_attach(s, a);
        a->own = s;
        s = NULL;
    }
    *out = a != NULL ? a->own : NULL;
    mutex_unlock(&audio.lock);
    if (s != NULL)
        stream_discard(s);              /* another thread was quicker, or no room */
    return err;
}

int64_t audio_play(const void *samples, size_t bytes, bool from_user)
{
    if (bytes % AUDIO_FRAME_BYTES != 0)
        return -EINVAL;
    int err = ready();
    if (err < 0)
        return err;
    if (bytes == 0)
        return 0;
    struct audio_stream *s;
    err = own_stream(true, &s);
    if (err < 0)
        return err;
    return stream_put(s, samples, bytes, false, from_user);
}

int64_t audio_fade_out(unsigned ms)
{
    if (ms > AUDIO_FADE_MAX_MS)
        return -EINVAL;
    int err = ready();
    if (err < 0)
        return err;
    struct audio_stream *s;
    own_stream(false, &s);
    if (s == NULL)
        return 0;
    return (int64_t)(stream_flush(s, ms * FRAMES_PER_MS) * AUDIO_FRAME_BYTES);
}

int audio_stop(void)
{
    int err = ready();
    if (err < 0)
        return err;
    struct audio_stream *s;
    own_stream(false, &s);
    if (s != NULL)
        stream_flush(s, STOP_FADE_MS * FRAMES_PER_MS);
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
    update_position();
    bool playing = false;
    list_for_each(node, &audio.mixer.streams) {
        if (stream_sounds(stream_of_ms(list_entry(node, struct mixer_stream, node))))
            playing = true;
    }
    struct sound_program *a = caller_program(false);
    out->flags = (audio.muted ? AUDIO_FLAG_MUTED : 0) |
                 (playing ? AUDIO_FLAG_PLAYING : 0) |
                 (d->hw_volume ? AUDIO_FLAG_HW_VOLUME : 0) |
                 (audio.headphones ? AUDIO_FLAG_HEADPHONES : 0);
    out->volume = audio.volume;
    out->sample_rate = AUDIO_SAMPLE_RATE;
    out->channels = AUDIO_CHANNELS;
    out->bits = AUDIO_SAMPLE_BITS;
    out->buffer_bytes = AUDIO_DEFAULT_BUFFER_BYTES;
    out->queued_bytes = a != NULL && a->own != NULL
                        ? (uint32_t)(unheard(a->own) * AUDIO_FRAME_BYTES) : 0;
    out->played_bytes = audio.hw_frames * AUDIO_FRAME_BYTES;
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
    master_update();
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
    master_update();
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

/* ---------------------------------------------------------- for tests -- */

uint64_t audio_device_underruns(uint64_t *skipped_frames)
{
    mutex_lock(&audio.lock);
    uint64_t n = audio.underruns;
    if (skipped_frames != NULL)
        *skipped_frames = audio.skipped;
    mutex_unlock(&audio.lock);
    return n;
}

unsigned audio_stream_count(void)
{
    mutex_lock(&audio.lock);
    unsigned n = audio.streams;
    mutex_unlock(&audio.lock);
    return n;
}

bool audio_uses_null_output(void)
{
    started();
    mutex_lock(&audio.lock);
    bool null = audio.dev == NULL || on_null_output();
    mutex_unlock(&audio.lock);
    return null;
}

bool audio_buffer_is_clean(void)
{
    if (started() < 0)
        return false;
    mutex_lock(&audio.lock);
    update_position();
    struct audio_device *d = audio.dev;
    uint32_t total = ring_frames();
    uint64_t mixed = audio.running ? audio.mixer.frame - audio.hw_frames : 0;
    bool clean = true;
    for (uint64_t f = mixed; f < total && clean; f++) {
        const uint32_t *frame = (const uint32_t *)(d->ring +
                                (size_t)ring_at(audio.hw_frames + f) * AUDIO_FRAME_BYTES);
        clean = *frame == 0;
    }
    mutex_unlock(&audio.lock);
    return clean;
}

void audio_force_null_output(bool on)
{
    if (started() < 0)
        return;
    mutex_lock(&audio.lock);
    struct audio_device *want = on || audio.hardware == NULL || state() == BROKEN
                                ? &null_output.dev : audio.hardware;
    if (audio.dev != want) {
        if (audio.running)
            stop_device();
        use_device(want);
        master_update();
    }
    mutex_unlock(&audio.lock);
    audio_refill_now();
}

void audio_test_inject_stream_errors(unsigned count)
{
    mutex_lock(&audio.lock);
    audio.inject_errors = count;
    mutex_unlock(&audio.lock);
    audio_refill_now();
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool audio_test_inject_stream_errors_disarm(void)
{
    mutex_lock(&audio.lock);
    bool was = audio.inject_errors != 0;
    audio.inject_errors = 0;
    mutex_unlock(&audio.lock);
    return was;
}

uint64_t audio_stream_recoveries(void)
{
    mutex_lock(&audio.lock);
    uint64_t n = audio.recoveries;
    mutex_unlock(&audio.lock);
    return n;
}

bool audio_test_restore_hardware(void)
{
    if (started() < 0)
        return false;
    mutex_lock(&audio.lock);
    bool ok = audio.hardware != NULL;
    if (ok && state() == BROKEN) {
        if (audio.running)
            stop_device();
        use_device(audio.hardware);
        audio.recovered_at = 0;
        audio.inject_errors = 0;
        set_state(READY);
        audio.dev->set_volume(audio.dev, audio.volume, audio.muted);
        master_update();
    }
    mutex_unlock(&audio.lock);
    audio_refill_now();
    return ok;
}

void audio_hold_mixer_ms(unsigned ms)
{
    mutex_lock(&audio.lock);
    thread_sleep_ms(ms);
    mutex_unlock(&audio.lock);
}

/*
 * A program's sound outlives it on purpose: its AUDIO_PLAY stream is
 * closed when the thread next looks for ended programs (FORGET_CHECK_MS)
 * and then fades out, and a closed stream handle fades out too; only the
 * pass after the fade frees the stream (sweep). So up to ~250 ms after a
 * program that played has ended, its stream (the 120 KiB ring and the
 * record) is still there - a leak test measuring the whole system then
 * counted it as "2 heap objects fewer after" (K510: the ABI probe's
 * AUDIO_PLAY before many_processes_and_threads_give_back_all_kernel_memory).
 * This looks for ended programs now and waits until no stream is
 * closing any more.
 */
void audio_test_settle(uint32_t timeout_ms)
{
    for (uint32_t waited = 0;; waited += 5) {
        mutex_lock(&audio.lock);
        bool closing = forget_ended_programs() > 0;     /* K1020: their records too */
        list_for_each(node, &audio.mixer.streams) {
            if (list_entry(node, struct mixer_stream, node)->closing)
                closing = true;
        }
        mutex_unlock(&audio.lock);
        if (!closing || waited >= timeout_ms)
            return;
        audio_refill_now();             /* the thread fades and sweeps them */
        thread_sleep_ms(5);
    }
}

/* ------------------------------------------------------ for benchmarks -- */

/*
 * How late the mixer thread woke for its timed passes (netaudio_bench.c,
 * drivers.audio): the 5 ms period is a deadline, and the lateness of each
 * wake-up past it is the jitter the lead (TIMING) has to cover. Only
 * passes with the device running and a wait that ran to its deadline (not
 * woken early by a write) count. Under wake_lock.
 */
static struct {
    bool     on;
    uint32_t count;
    uint32_t late_ns[AUDIO_BENCH_SAMPLES];
} bench;

void audio_bench_lateness_start(void)
{
    uint64_t flags = spin_lock_irqsave(&wake_lock);
    bench.count = 0;
    bench.on = true;
    spin_unlock_irqrestore(&wake_lock, flags);
}

size_t audio_bench_lateness_take(uint64_t *out, size_t max)
{
    uint64_t flags = spin_lock_irqsave(&wake_lock);
    bench.on = false;
    size_t n = bench.count < max ? bench.count : max;
    for (size_t i = 0; i < n; i++)
        out[i] = bench.late_ns[i];
    spin_unlock_irqrestore(&wake_lock, flags);
    return n;
}

/* ------------------------------------------------------ the jack thread -- */

/*
 * THE JACK THREAD (K1193, audit 10 drivers)
 * Whether headphones are plugged in is asked of the codec every
 * JACK_CHECK_MS. A codec answers in microseconds - but a slow or dying
 * one takes up to its time limit per command (hda.c VERB_TIMEOUT_MS, two
 * commands per headphone jack). Before K1193 the mixer thread asked,
 * holding the audio lock: a slow answer held up the mixing (an underrun:
 * the lead is 15 ms) and every program writing sound. Now a thread of
 * its own asks, without the lock: it notes the output device and the
 * generation (jack_generation) under the lock, lets it go, senses (the
 * driver's codec commands have their own lock, hda.c `verb_lock`), and takes
 * the lock again only to apply the answer - switching the speakers - if
 * the device and generation are still the same (else the answer is
 * dropped and asked again next time). While recording it looks at the
 * microphone jack the same way (capture.c, K1301). The mixer thread sends
 * no codec command in its steady state, recording or not, so its passes
 * never wait behind a slow jack answer on `verb_lock` either (only a
 * stream's start and stop, and a volume change, send commands under the
 * audio lock: K1302). Normal priority: it is not urgent.
 */
static uint32_t test_slow_jack_ms;      /* tests: a codec this slow to answer */

static int jack_thread(void *argument)
{
    (void)argument;
    for (;;) {
        thread_sleep_ms(JACK_CHECK_MS);
        mutex_lock(&audio.lock);
        struct audio_device *d = audio.dev;
        uint64_t generation = __atomic_load_n(&audio.jack_generation, __ATOMIC_ACQUIRE);
        bool ready = state() == READY && d == audio.hardware;
        if (state() == READY && d != audio.hardware)
            audio.headphones = false;   /* the null output has no jack */
        /* The microphone jack too, while recording (K1301). */
        struct audio_device *hw = audio.hardware;
        uint64_t mic_generation = 0;
        bool mic = hw != NULL && capture_jack_watch_locked(&mic_generation);
        mutex_unlock(&audio.lock);
        if (mic) {
            bool jack = capture_jack_sense(hw);
            mutex_lock(&audio.lock);
            capture_jack_apply_locked(mic_generation, jack);
            mutex_unlock(&audio.lock);
        }
        if (!ready)
            continue;
        uint32_t slow = __atomic_load_n(&test_slow_jack_ms, __ATOMIC_ACQUIRE);
        if (slow != 0)
            thread_sleep_ms(slow);
        bool headphones = false;
        bool can_tell = d->sense_jacks(d, &headphones);
        mutex_lock(&audio.lock);
        if (audio.dev == d && state() == READY &&
            __atomic_load_n(&audio.jack_generation, __ATOMIC_ACQUIRE) == generation) {
            if (can_tell)
                d->apply_jacks(d, headphones);
            else
                headphones = false;
            if (headphones != audio.headphones)
                klog_info("Sound: headphones %s", headphones ? "plugged in" : "unplugged");
            audio.headphones = headphones;
            audio.jack_checks++;
        }
        mutex_unlock(&audio.lock);
    }
    return 0;
}

void audio_test_slow_jack_sense(uint32_t ms)
{
    __atomic_store_n(&test_slow_jack_ms, ms, __ATOMIC_RELEASE);
}

bool audio_test_slow_jack_sense_disarm(void)
{
    return __atomic_exchange_n(&test_slow_jack_ms, 0, __ATOMIC_ACQ_REL) != 0;
}

struct audio_device *audio_test_hardware(void)
{
    mutex_lock(&audio.lock);
    struct audio_device *d = audio.hardware;
    mutex_unlock(&audio.lock);
    return d;
}

uint64_t audio_test_passes(void)
{
    return pass_count();
}

uint64_t audio_test_jack_checks(void)
{
    mutex_lock(&audio.lock);
    uint64_t n = audio.jack_checks;
    mutex_unlock(&audio.lock);
    return n;
}

/* ---------------------------------------------------------- the thread -- */

static int audio_thread(void *argument)
{
    (void)argument;
    struct audio_device *d = hda_probe();
    mutex_lock(&audio.lock);
    if (d != NULL) {
        audio.hardware = d;
        use_device(d);
        d->set_volume(d, audio.volume, audio.muted);
        /* The first look at the jack before any sound (nothing else runs
         * yet); later ones by the jack thread, without the lock. */
        bool headphones = false;
        if (d->sense_jacks(d, &headphones))
            d->apply_jacks(d, headphones);
        else
            headphones = false;
        audio.headphones = headphones;
        set_state(READY);
    } else {
        klog_info("No sound device (HD Audio): programs play into nothing");
        use_device(&null_output.dev);
        set_state(NONE);
    }
    master_update();
    mutex_unlock(&audio.lock);
    if (d != NULL) {
        struct thread *jacks = thread_create("audio jack", jack_thread, NULL);
        if (jacks != NULL)
            thread_detach(jacks);
        else
            klog_warn("Sound: could not start the headphone jack's thread; the speakers "
                      "stay as they are when headphones are plugged in or out");
    }

    uint64_t next_forget = timer_uptime_ms() + FORGET_CHECK_MS;
    for (;;) {
        uint64_t start_ns = timer_uptime_ns();
        mutex_lock(&audio.lock);
        uint64_t now = timer_uptime_ms();
        mix_pass(now);
        sweep();
        bool capturing = capture_pass_locked();     /* the microphone (capture.c) */
        if (now >= next_forget) {
            forget_ended_programs();
            next_forget = now + FORGET_CHECK_MS;
        }
        bool running = audio.running;
        mutex_unlock(&audio.lock);
        if (running)
            power_activity(HWINFO_ACT_AUDIO_PERIODS, 1);    /* the power kit */

        uint64_t deadline = start_ns + (running || capturing ? AUDIO_PERIOD_MS : IDLE_WAKE_MS) *
                                       1000000ull;
        uint64_t flags = spin_lock_irqsave(&wake_lock);
        passes++;
        if (!wait_queue_empty(&progress_queue))
            wait_queue_wake_all(&progress_queue);
        bool timed_out = false;
        while (!wake_pending)
            if (wait_queue_wait_ns(&wake_queue, &wake_lock, deadline) == -ETIMEDOUT) {
                timed_out = true;
                break;
            }
        wake_pending = false;
        if (bench.on && running && timed_out && bench.count < AUDIO_BENCH_SAMPLES) {
            uint64_t now_ns = timer_uptime_ns();
            uint64_t late = now_ns > deadline ? now_ns - deadline : 0;
            bench.late_ns[bench.count++] = late > UINT32_MAX ? UINT32_MAX : (uint32_t)late;
        }
        spin_unlock_irqrestore(&wake_lock, flags);
    }
    return 0;
}

void audio_init(void)
{
    mixer_init(&audio.mixer);
    if (!null_output_init()) {
        klog_warn("Sound: no memory for the mixer; no sound");
        set_state(NONE);
        return;
    }
    audio.dev = &null_output.dev;           /* until the driver has started */
    master_update();
    struct thread *t = thread_create_at("audio", audio_thread, NULL, SCHED_PRIORITY_HIGH);
    if (t == NULL) {
        klog_warn("Sound: could not start the audio thread");
        set_state(NONE);
        return;
    }
    thread_detach(t);
}
