/*
 * capture.c - recording: the microphone's streams (abi/audio.h THE
 * MICROPHONE; docs/AUDIO.md). The hardware side is the driver's
 * struct audio_input (audio_device.h; HD Audio's input stream in hda.c);
 * who may record is mic_access.c.
 *
 *    ADC --> the input ring (DMA) --> the pump (here, every 5 ms) --+--> stream ring --> READ
 *                                                                  +--> stream ring --> READ
 *
 * THE PUMP runs in the audio thread (audio.c), with audio.lock held, on
 * every pass while anything records: it reads how far the hardware has
 * written (position), takes the new frames - zeroed while the mic is
 * muted - and copies them into every open stream's ring, converting the
 * channels (mono: the average of left and right; stereo from mono: the
 * sample twice) and, for a stream that asked for a lower rate than the
 * microphone's 48 kHz, through its own RESAMPLER (resample.c: a
 * band-limited low-pass, so nothing above the new rate's half folds
 * back; K662). A stream whose program doesn't read fast enough loses
 * what doesn't fit (lost_frames): never anyone else's, never a stall. If
 * the thread itself was held up longer than the input ring lasts
 * (0.34 s), what the hardware wrote over is lost for every stream, and
 * counted the same way.
 *
 * A STREAM RING has one writer (the pump, under audio.lock) and one
 * reader (its program's READ, under the stream's read_lock, which may
 * fault in the program's pages and sleep - so never under audio.lock).
 * Positions are 64-bit frame counts that never wrap: `written` is stored
 * by the pump with release order after the samples, `taken` by the reader
 * after copying them out; each reads the other's with acquire order.
 *
 * WHEN THE INPUT FAILS (the driver's position says AUDIO_POSITION_ERROR:
 * an overrun of its FIFO, a broken buffer list, or no progress for 50 ms)
 * it is stopped and started again once; a second failure within
 * RECOVER_WINDOW_MS means it is broken until the next boot: every stream
 * reads what it had, then -EIO, and new streams are refused with -EIO.
 *
 * THE JACK: while recording, every 500 ms the driver is asked whether a
 * microphone jack has a plug in it; when that changes the input is
 * restarted, so it records from the jack's microphone (plugged in) or
 * the built-in one again (unplugged), and the log says so. The asking -
 * the codec's commands, slow on a slow codec - is done by audio.c's jack
 * thread WITHOUT the audio lock (capture_jack_watch_locked, then
 * capture_jack_sense, then capture_jack_apply_locked; K1301): before, the
 * mixer thread asked holding it, so a slow answer held up the mixing
 * while recording.
 *
 * WHEN THE PUMP DOESN'T COME (the audio thread held up, or the device
 * shut off as faulty, so there is no input any more): a waiting READ
 * never waits longer than CHECK_MS at a time; then it looks. No input:
 * every stream is broken (-EIO). Recording, but no pump for STALL_MS:
 * the input failed (restarted once, as above, then broken). So no reader
 * waits forever for frames that can't come.
 *
 * STOPPED STREAMS leave the list at once (AUDIO_CAPTURE_STOP, a revoke):
 * they no longer count toward AUDIO_CAPTURE_STREAMS_MAX or the
 * program's AUDIO_CAPTURE_PER_PROGRAM - their handles only read what was
 * captured before - so a program that keeps stopped handles open can't
 * keep others from recording.
 *
 * THE INDICATOR must see every recording, however short: a program
 * whose streams ended (closed or stopped) stays in the list for
 * AUDIO_CAPTURE_RECENT_MS (streams = 0; `recent`), longer than the
 * desktop's one-second look, and AUDIO_MIC_INFO counts every stream
 * opened since boot and says when one was last open.
 *
 * A RACE WITH A REVOKE: AUDIO_MIC_SET (the person takes the permission
 * back) first changes the table, then ends the subject's streams under
 * audio.lock. OPEN checks the permission, then - attaching the stream,
 * under audio.lock - checks once more (mic_allowed_now, a leaf lock).
 * Either the revoke's end sees the new stream, or the open's second look
 * sees the revoke: no stream survives a revoke.
 *
 * LOCKS: audio.lock (audio.c) guards the list of streams, the input's
 * state and every call into the driver; a stream's read_lock its reader;
 * wake_lock (a spinlock) the readers' wait. Order: read_lock, then
 * audio.lock; mic_lock (mic_access.c) is a leaf under audio.lock.
 */
#include "drivers/audio/capture.h"
#include "drivers/audio/audio_internal.h"
#include "drivers/audio/audio.h"
#include "drivers/audio/audio_device.h"
#include "drivers/audio/mic_access.h"
#include "drivers/audio/resample.h"
#include "drivers/timer.h"
#include "proc/object.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "sched/wait.h"
#include "sched/poll.h"
#include "sync/mutex.h"
#include "sync/spinlock.h"
#include "mm/kheap.h"
#include "lib/list.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"

#define RECOVER_WINDOW_MS  10000        /* a second failure this soon: broken */
#define PEAK_HOLD_MS       50           /* the level meter's window           */
#define PUMP_BLOCK         512          /* frames converted at once           */
#define FRAMES_PER_MS      (AUDIO_SAMPLE_RATE / 1000)
#define CHECK_MS           1000         /* a waiting reader looks this often  */
#define STALL_MS           3000         /* recording, no pump: the input failed */
#define RECENT_KEPT        AUDIO_CAPTURE_STREAMS_MAX

_Static_assert(AUDIO_CAPTURE_RATE_MIN >= RESAMPLE_RATE_MIN &&
               AUDIO_CAPTURE_RATE_MAX <= RESAMPLE_RATE_MAX &&
               AUDIO_SAMPLE_RATE == RESAMPLE_IN_RATE, "capture: the resampler covers every rate");

struct capture_stream {
    struct kobject   object;            /* first: handles point here         */
    struct list_node node;              /* in cap.streams (audio.lock)       */
    int64_t          pid;
    uint32_t         uid;
    char             subject[AUDIO_MIC_SUBJECT_MAX];
    char             name[40];
    uint32_t         channels;
    uint32_t         rate;              /* frames a second (as asked)        */
    struct resampler *resampler;        /* NULL at 48 kHz; the pump's (lock) */
    int16_t         *ring;              /* ring_frames frames of `channels`  */
    uint32_t         ring_frames;
    uint64_t         written;           /* frames, by the pump (release)     */
    uint64_t         taken;             /* frames, by the reader (release)   */
    uint64_t         lost;              /* audio.lock                        */
    uint64_t         last_ns;           /* when the last frame was taken in  */
    uint64_t         since_ns;
    bool             stopped;           /* the person ended it (atomic)      */
    bool             broken;            /* the input failed for good (atomic) */
    bool             readable;          /* as last told to SYS_HANDLE_WAIT   */
    struct mutex     read_lock;
};

static struct {
    struct list_node streams;           /* every open capture_stream         */
    unsigned  count;                    /* in the list                       */
    bool      running;                  /* the input records                 */
    bool      muted;
    bool      broken;
    bool      jack;                     /* a mic jack had a plug, last look  */
    uint32_t  last_pos;                 /* bytes into the input ring         */
    uint64_t  last_ns;                  /* when it was read                  */
    uint64_t  starts;                   /* input starts and stops: a jack
                                           answer from before one is stale */
    uint64_t  jack_looks;               /* answers applied (tests)           */
    uint64_t  recovered_at;             /* ms, the last restart (0: none)    */
    uint64_t  recoveries;
    unsigned  inject_errors;
    uint64_t  frames;                   /* copied since boot (tests)         */
    uint32_t  peak;
    uint64_t  peak_ms;
    uint64_t  pumped_ms;                /* the last pump (or start)          */
    uint32_t  opened;                   /* streams opened since boot         */
    uint64_t  last_live_ns;             /* when the last live stream ended   */
    bool      hold_pump;                /* tests: as if the pump never came  */
} cap = {
    .streams = { &cap.streams, &cap.streams },
};

/* Programs whose streams ended lately (THE INDICATOR; audio.lock). */
static struct recent {
    bool     used;
    int64_t  pid;
    uint32_t uid;
    uint64_t since_ns;
    uint64_t ended_ns;
    char     name[40];
    char     subject[AUDIO_MIC_SUBJECT_MAX];
} recent[RECENT_KEPT];

static struct spinlock wake_lock = SPINLOCK_INIT("capture wake");
static struct wait_queue readers = WAIT_QUEUE_INIT(readers, "capture readers");
static uint64_t generation;             /* under wake_lock: pumps that delivered */

static void wake_readers(void)
{
    uint64_t flags = spin_lock_irqsave(&wake_lock);
    generation++;
    wait_queue_wake_all(&readers);
    spin_unlock_irqrestore(&wake_lock, flags);
}

static struct capture_stream *stream_of(struct kobject *object)
{
    KASSERT(object->type == KOBJECT_AUDIO_CAPTURE);
    return (struct capture_stream *)object;
}

static struct audio_input *input_of(struct audio_device *d)
{
    return d != NULL ? d->input : NULL;
}

/* ------------------------------------------------- the input (locked) -- */

static bool any_live(void)
{
    list_for_each(node, &cap.streams) {
        const struct capture_stream *s = list_entry(node, struct capture_stream, node);
        if (!__atomic_load_n(&s->stopped, __ATOMIC_RELAXED))
            return true;
    }
    return false;
}

static bool input_start(struct audio_device *d)
{
    struct audio_input *in = input_of(d);
    if (!in->start(d))
        return false;
    in->set_mute(d, cap.muted);
    cap.running = true;
    cap.last_pos = 0;
    cap.last_ns = timer_uptime_ns();
    cap.jack = in->jack_plugged(d);
    cap.starts++;
    cap.pumped_ms = timer_uptime_ms();
    return true;
}

static void input_stop(struct audio_device *d)
{
    if (!cap.running)
        return;
    input_of(d)->stop(d);
    cap.running = false;
    cap.starts++;
}

static void mark_broken(struct audio_device *d, const char *why)
{
    klog_warn("Microphone: %s; no recording until the next boot", why);
    if (input_of(d) != NULL)
        input_stop(d);
    cap.running = false;                /* no input: nothing left to stop */
    cap.broken = true;
    list_for_each(node, &cap.streams) {
        struct capture_stream *s = list_entry(node, struct capture_stream, node);
        __atomic_store_n(&s->broken, true, __ATOMIC_RELEASE);
        poll_notify(&s->object);
    }
    wake_readers();
}

/* The input failed (WHEN THE INPUT FAILS): start it again, or give up. */
static void input_failed(struct audio_device *d, const char *why)
{
    uint64_t now = timer_uptime_ms();
    if (cap.recovered_at != 0 && now - cap.recovered_at < RECOVER_WINDOW_MS) {
        char text[112];
        ksnprintf(text, sizeof text, "%s again, %lu ms after it was restarted", why,
                  (unsigned long)(now - cap.recovered_at));
        mark_broken(d, text);
        return;
    }
    klog_warn("Microphone: %s; restarting it", why);
    cap.recoveries++;
    cap.recovered_at = now;
    input_stop(d);
    if (!input_start(d))
        mark_broken(d, "the input stream does not start again");
}

/* Put `frames` stereo 48 kHz frames (from `block`) into every live
 * stream: its channels, then its resampler if it has one. An output frame
 * that finds the ring full is lost (counted), never anyone else's. */
static void deliver(const int16_t *block, uint32_t frames, uint64_t now_ns)
{
    list_for_each(node, &cap.streams) {
        struct capture_stream *s = list_entry(node, struct capture_stream, node);
        if (__atomic_load_n(&s->stopped, __ATOMIC_RELAXED))
            continue;
        uint64_t taken = __atomic_load_n(&s->taken, __ATOMIC_ACQUIRE);
        uint64_t room = s->ring_frames - (s->written - taken);
        uint64_t n = 0;
        for (uint32_t i = 0; i < frames; i++) {
            int32_t l = block[2 * i], r = block[2 * i + 1];
            int16_t frame[2], out[2];
            if (s->channels == 1) {
                frame[0] = (int16_t)((l + r) / 2);
            } else {
                frame[0] = (int16_t)l;
                frame[1] = (int16_t)r;
            }
            const int16_t *put = frame;
            if (s->resampler != NULL) {
                if (!resampler_push(s->resampler, frame, out))
                    continue;           /* this input made no output frame */
                put = out;
            }
            if (n == room) {
                s->lost++;
                continue;
            }
            uint32_t at = (uint32_t)((s->written + n) % s->ring_frames);
            for (uint32_t k = 0; k < s->channels; k++)
                s->ring[at * s->channels + k] = put[k];
            n++;
        }
        __atomic_store_n(&s->written, s->written + n, __ATOMIC_RELEASE);
        s->last_ns = now_ns;
        if (n > 0 && !s->readable) {
            s->readable = true;
            poll_notify(&s->object);
        }
    }
}

/* Copy what the hardware wrote since the last look. */
static void pump(struct audio_device *d)
{
    struct audio_input *in = input_of(d);
    int64_t position;
    cap.pumped_ms = timer_uptime_ms();
    if (cap.inject_errors > 0) {
        cap.inject_errors--;
        position = AUDIO_POSITION_ERROR;
        in->fault = "the input stream failed (a test's injected error)";
    } else {
        position = in->position(d);
    }
    if (position == AUDIO_POSITION_ERROR) {
        input_failed(d, in->fault != NULL ? in->fault : "the input stream failed");
        return;
    }
    if (position < 0) {
        mark_broken(d, "the input is gone");
        return;
    }
    uint32_t frame = in->channels * 2;
    uint32_t total = (uint32_t)(in->ring_bytes / frame) * frame;
    uint32_t pos = (uint32_t)((uint64_t)position % total) / frame * frame;
    uint64_t now = timer_uptime_ns();
    uint32_t bytes = (pos + total - cap.last_pos) % total;
    /* Held up for longer than the ring lasts: the hardware wrote over
     * frames we never took. They are lost for every stream (counted);
     * what is in the ring now is taken from the oldest still whole. */
    uint64_t elapsed = (now - cap.last_ns) / 1000000ull * FRAMES_PER_MS;
    uint32_t ring_frames = total / frame;
    if (elapsed > ring_frames) {
        uint64_t gone = elapsed - bytes / frame;
        list_for_each(node, &cap.streams) {
            struct capture_stream *s = list_entry(node, struct capture_stream, node);
            s->lost += gone * s->rate / AUDIO_SAMPLE_RATE;      /* in its frames */
        }
    }
    cap.last_ns = now;
    uint64_t now_ms = now / 1000000ull;
    uint32_t peak = 0;
    static int16_t block[PUMP_BLOCK * 2];       /* audio.lock */
    uint32_t at = cap.last_pos;
    while (bytes > 0) {
        uint32_t n = bytes / frame < PUMP_BLOCK ? bytes / frame : PUMP_BLOCK;
        for (uint32_t i = 0; i < n; i++) {
            const int16_t *src = (const int16_t *)(in->ring + at);
            int16_t l = src[0], r = in->channels == 2 ? src[1] : src[0];
            if (cap.muted)
                l = r = 0;
            block[2 * i] = l;
            block[2 * i + 1] = r;
            uint32_t a = (uint32_t)(l < 0 ? -(int32_t)l : l), b = (uint32_t)(r < 0 ? -(int32_t)r : r);
            if (a > peak)
                peak = a;
            if (b > peak)
                peak = b;
            at = (at + frame) % total;
        }
        deliver(block, n, now);
        cap.frames += n;
        bytes -= n * frame;
    }
    cap.last_pos = pos;
    if (peak > 32767)
        peak = 32767;
    if (peak >= cap.peak || now_ms - cap.peak_ms >= PEAK_HOLD_MS) {
        cap.peak = peak;
        cap.peak_ms = now_ms;
    }
    wake_readers();
}

/* WHEN THE PUMP DOESN'T COME (audio.lock): no input with streams open, or
 * recording with no pump for STALL_MS. */
static void check_alive_locked(void)
{
    struct audio_device *d = audio_hardware_locked();
    if (cap.broken || cap.count == 0)
        return;
    if (input_of(d) == NULL) {
        mark_broken(d, "the microphone is gone (its device was shut off)");
        return;
    }
    if (cap.running && timer_uptime_ms() - cap.pumped_ms >= STALL_MS)
        input_failed(d, "no sound was taken from the input for 3 s");
}

bool capture_pass_locked(void)
{
    struct audio_device *d = audio_hardware_locked();
    if (cap.hold_pump)
        return cap.running;                     /* tests: the pump never comes */
    if (input_of(d) == NULL) {
        check_alive_locked();                   /* streams open: they are broken */
        return false;
    }
    if (cap.broken)
        return false;
    if (!cap.running) {
        if (any_live() && !input_start(d))
            mark_broken(d, "the input stream does not start");
        return cap.running;
    }
    if (!any_live()) {
        input_stop(d);                          /* nobody records any more */
        return false;
    }
    pump(d);
    return cap.running;
}

/* ------------------------------------------------- the jack (K1301) -- */

static uint32_t test_slow_mic_jack_ms;  /* tests: a codec this slow to answer */

bool capture_jack_watch_locked(uint64_t *generation)
{
    struct audio_device *d = audio_hardware_locked();
    *generation = cap.starts;
    return !cap.hold_pump && input_of(d) != NULL && !cap.broken && cap.running;
}

/* Without the audio lock: only the codec's commands, which have a lock of
 * their own (hda.c verb_lock); the input's jack list never changes after
 * the probe, and the device is never freed. */
bool capture_jack_sense(struct audio_device *d)
{
    uint32_t slow = __atomic_load_n(&test_slow_mic_jack_ms, __ATOMIC_ACQUIRE);
    if (slow != 0)
        thread_sleep_ms(slow);
    return input_of(d)->jack_plugged(d);
}

void capture_jack_apply_locked(uint64_t generation, bool jack)
{
    struct audio_device *d = audio_hardware_locked();
    /* Stopped, broken or restarted since the look: the answer is stale
     * (the next look, 500 ms on, asks again). */
    if (input_of(d) == NULL || cap.broken || !cap.running || cap.starts != generation)
        return;
    cap.jack_looks++;
    if (jack == cap.jack)
        return;
    cap.jack = jack;
    input_stop(d);
    if (!input_start(d))
        mark_broken(d, "the input stream does not start again");
    else
        klog_info("Microphone: %s %s; now recording from: %s",
                  "a plug in the microphone jack", jack ? "came" : "went",
                  input_of(d)->source);
}

void capture_test_slow_mic_jack(uint32_t ms)
{
    __atomic_store_n(&test_slow_mic_jack_ms, ms, __ATOMIC_RELEASE);
}

bool capture_test_slow_mic_jack_disarm(void)
{
    return __atomic_exchange_n(&test_slow_mic_jack_ms, 0, __ATOMIC_ACQ_REL) != 0;
}

uint64_t capture_test_jack_looks(void)
{
    audio_lock();
    uint64_t n = cap.jack_looks;
    audio_unlock();
    return n;
}

/* ---------------------------------------------------------- streams -- */

static void stream_free(struct capture_stream *s)
{
    kfree(s->resampler);
    kfree(s->ring);
    kfree(s);
}

/* s leaves the list (audio.lock): closed or stopped. Its program stays
 * in the indicator's list for AUDIO_CAPTURE_RECENT_MS (THE INDICATOR). */
static void stream_unlink(struct capture_stream *s)
{
    list_remove(&s->node);
    cap.count--;
    uint64_t now = timer_uptime_ns();
    if (cap.count == 0)
        cap.last_live_ns = now;
    struct recent *r = NULL;
    for (size_t i = 0; i < RECENT_KEPT && r == NULL; i++)
        if (recent[i].used && recent[i].pid == s->pid)
            r = &recent[i];
    for (size_t i = 0; i < RECENT_KEPT && r == NULL; i++)
        if (!recent[i].used)
            r = &recent[i];
    if (r == NULL) {
        r = &recent[0];                         /* the longest ended goes */
        for (size_t i = 1; i < RECENT_KEPT; i++)
            if (recent[i].ended_ns < r->ended_ns)
                r = &recent[i];
    }
    if (!r->used || r->pid != s->pid || s->since_ns < r->since_ns)
        r->since_ns = s->since_ns;
    r->used = true;
    r->pid = s->pid;
    r->uid = s->uid;
    r->ended_ns = now;
    strlcpy(r->name, s->name, sizeof r->name);
    strlcpy(r->subject, s->subject, sizeof r->subject);
}

static void stream_destroy(struct kobject *object)
{
    struct capture_stream *s = stream_of(object);
    audio_lock();
    if (list_node_linked(&s->node))
        stream_unlink(s);
    struct audio_device *d = audio_hardware_locked();
    if (cap.running && !any_live())
        input_stop(d);                          /* the last one: stop at once */
    audio_unlock();
    stream_free(s);
}

static uint32_t stream_poll(struct kobject *object, uint32_t rights)
{
    (void)rights;
    struct capture_stream *s = stream_of(object);
    uint64_t written = __atomic_load_n(&s->written, __ATOMIC_ACQUIRE);
    bool ended = __atomic_load_n(&s->stopped, __ATOMIC_ACQUIRE) ||
                 __atomic_load_n(&s->broken, __ATOMIC_ACQUIRE);
    return written != __atomic_load_n(&s->taken, __ATOMIC_ACQUIRE) || ended ? HANDLE_READABLE : 0;
}

static const struct kobject_ops stream_ops = {
    .destroy = stream_destroy,
    .poll = stream_poll,
};

void capture_who_of(const struct process *p, struct capture_who *out)
{
    memset(out, 0, sizeof *out);
    if (p == NULL) {
        out->kernel = true;
        strlcpy(out->subject, "kernel", sizeof out->subject);
        strlcpy(out->name, "kernel", sizeof out->name);
        return;
    }
    struct cred c = process_cred(p);
    out->pid = process_pid(p);
    out->uid = c.uid;
    strlcpy(out->name, p->name, sizeof out->name);
    out->subject_error = mic_subject_of(p, out->subject);
}

int capture_open(const struct capture_who *who, const struct audio_capture_config *c,
                 struct kobject **out)
{
    uint32_t rate = c->rate != 0 ? c->rate : AUDIO_SAMPLE_RATE;
    if ((c->channels != 1 && c->channels != 2) || c->flags != 0 ||
        rate < AUDIO_CAPTURE_RATE_MIN || rate > AUDIO_CAPTURE_RATE_MAX ||
        (c->buffer_ms != 0 && (c->buffer_ms < AUDIO_CAPTURE_BUFFER_MS_MIN ||
                               c->buffer_ms > AUDIO_CAPTURE_BUFFER_MS_MAX)))
        return -EINVAL;
    for (size_t i = 0; i < sizeof c->reserved / sizeof c->reserved[0]; i++)
        if (c->reserved[i] != 0)
            return -EINVAL;
    int err = audio_started();
    if (err < 0)
        return err;
    if (!who->kernel) {
        if (who->subject_error < 0)
            return -EACCES;
        uint32_t quiet;
        char rule[96];
        if (mic_access(who->uid, who->subject, &quiet, rule, sizeof rule) !=
            AUDIO_MIC_ACCESS_ALLOWED)
            return -EACCES;
    }
    uint32_t ms = c->buffer_ms != 0 ? c->buffer_ms : AUDIO_CAPTURE_BUFFER_MS_DEFAULT;
    struct capture_stream *s = kzalloc(sizeof *s);
    if (s == NULL)
        return -ENOMEM;
    s->rate = rate;
    s->ring_frames = (uint32_t)((uint64_t)ms * rate / 1000);
    s->ring = kmalloc((size_t)s->ring_frames * c->channels * sizeof(int16_t));
    if (s->ring == NULL) {
        kfree(s);
        return -ENOMEM;
    }
    if (rate != AUDIO_SAMPLE_RATE) {
        s->resampler = kmalloc(sizeof *s->resampler);
        if (s->resampler == NULL) {
            stream_free(s);
            return -ENOMEM;
        }
        bool ready = resampler_init(s->resampler, rate, c->channels);
        KASSERT(ready);                 /* rate and channels checked above */
    }
    kobject_init(&s->object, KOBJECT_AUDIO_CAPTURE, &stream_ops);
    list_node_init(&s->node);
    mutex_init(&s->read_lock, "capture stream");
    s->pid = who->pid;
    s->uid = who->uid;
    s->channels = c->channels;
    strlcpy(s->subject, who->subject, sizeof s->subject);
    strlcpy(s->name, who->name, sizeof s->name);
    s->since_ns = timer_uptime_ns();

    audio_lock();
    struct audio_device *d = audio_hardware_locked();
    unsigned mine = 0;
    list_for_each(node, &cap.streams) {
        const struct capture_stream *o = list_entry(node, struct capture_stream, node);
        if (o->pid == who->pid && !__atomic_load_n(&o->stopped, __ATOMIC_RELAXED))
            mine++;
    }
    if (input_of(d) == NULL)
        err = -ENODEV;
    else if (cap.broken)
        err = -EIO;
    else if (!who->kernel && !mic_allowed_now(who->uid, who->subject))
        err = -EACCES;                          /* taken back meanwhile (A RACE) */
    else if (cap.count >= AUDIO_CAPTURE_STREAMS_MAX)
        err = -ENFILE;
    else if (mine >= AUDIO_CAPTURE_PER_PROGRAM)
        err = -EMFILE;
    else if (!cap.running && !input_start(d))
        err = -EIO;
    if (err == 0) {
        list_push_back(&cap.streams, &s->node);
        cap.count++;
        cap.opened++;
    }
    audio_unlock();
    if (err < 0) {
        stream_free(s);
        return err;
    }
    audio_refill_now();                         /* the thread: 5 ms passes now */
    *out = &s->object;
    return 0;
}

int64_t capture_read(struct kobject *stream, void *buffer, size_t bytes, uint32_t flags,
                     bool from_user)
{
    struct capture_stream *s = stream_of(stream);
    size_t frame = s->channels * sizeof(int16_t);
    if ((flags & ~AUDIO_READ_WAIT) || bytes % frame != 0)
        return -EINVAL;
    size_t want = bytes / frame;
    if (want == 0)
        return 0;
    for (;;) {
        uint64_t seen;
        {
            uint64_t f = spin_lock_irqsave(&wake_lock);
            seen = generation;
            spin_unlock_irqrestore(&wake_lock, f);
        }
        mutex_lock(&s->read_lock);
        uint64_t written = __atomic_load_n(&s->written, __ATOMIC_ACQUIRE);
        uint64_t have = written - s->taken;
        size_t n = have < want ? (size_t)have : want;
        size_t done = 0;
        int err = 0;
        while (done < n) {
            uint32_t at = (uint32_t)((s->taken + done) % s->ring_frames);
            size_t run = s->ring_frames - at < n - done ? s->ring_frames - at : n - done;
            const void *from = s->ring + (size_t)at * s->channels;
            uint8_t *to = (uint8_t *)buffer + done * frame;
            if (from_user)
                err = copy_to_user(to, from, run * frame);
            else
                memcpy(to, from, run * frame);
            if (err < 0)
                break;
            done += run;
        }
        __atomic_store_n(&s->taken, s->taken + done, __ATOMIC_RELEASE);
        if (__atomic_load_n(&s->written, __ATOMIC_ACQUIRE) == s->taken)
            __atomic_store_n(&s->readable, false, __ATOMIC_RELAXED);
        mutex_unlock(&s->read_lock);
        if (err < 0)
            return done > 0 ? (int64_t)(done * frame) : -EFAULT;
        if (done > 0)
            return (int64_t)(done * frame);
        /* Nothing there. Ended streams say why once what they had is read. */
        if (__atomic_load_n(&s->stopped, __ATOMIC_ACQUIRE))
            return -ECANCELED;
        if (__atomic_load_n(&s->broken, __ATOMIC_ACQUIRE))
            return -EIO;
        if (!(flags & AUDIO_READ_WAIT))
            return 0;
        uint64_t f = spin_lock_irqsave(&wake_lock);
        int w = 0;
        uint64_t deadline = timer_deadline_ms(CHECK_MS);
        while (generation == seen && w == 0)
            w = wait_queue_wait_interruptible(&readers, &wake_lock, deadline);
        spin_unlock_irqrestore(&wake_lock, f);
        if (w == -EINTR)
            return -EINTR;
        if (w == -ETIMEDOUT) {
            audio_lock();
            check_alive_locked();               /* WHEN THE PUMP DOESN'T COME */
            audio_unlock();
        }
    }
}

int capture_status(struct kobject *stream, struct audio_capture_status *out)
{
    struct capture_stream *s = stream_of(stream);
    memset(out, 0, sizeof *out);
    audio_lock();
    struct audio_device *d = audio_hardware_locked();
    uint64_t written = __atomic_load_n(&s->written, __ATOMIC_ACQUIRE);
    uint64_t taken = __atomic_load_n(&s->taken, __ATOMIC_ACQUIRE);
    bool stopped = __atomic_load_n(&s->stopped, __ATOMIC_ACQUIRE);
    bool broken = __atomic_load_n(&s->broken, __ATOMIC_ACQUIRE);
    out->captured_frames = written;
    out->read_frames = taken;
    out->lost_frames = s->lost;
    out->time_ns = s->last_ns;
    out->queued_frames = (uint32_t)(written - taken);
    out->buffer_frames = s->ring_frames;
    out->flags = (cap.running && !stopped && !broken ? AUDIO_CAPTURE_FLAG_RUNNING : 0) |
                 (cap.muted ? AUDIO_CAPTURE_FLAG_MUTED : 0) |
                 (stopped ? AUDIO_CAPTURE_FLAG_STOPPED : 0) |
                 (broken ? AUDIO_CAPTURE_FLAG_BROKEN : 0) |
                 (cap.jack ? AUDIO_CAPTURE_FLAG_JACK : 0);
    out->channels = s->channels;
    out->rate = s->rate;
    out->peak = timer_uptime_ms() - cap.peak_ms < 4 * PEAK_HOLD_MS && !stopped ? cap.peak : 0;
    if (input_of(d) != NULL)
        strlcpy(out->source, input_of(d)->source, sizeof out->source);
    audio_unlock();
    return 0;
}

size_t capture_list(struct audio_capture_entry *out, size_t max)
{
    size_t count = 0;
    audio_lock();
    list_for_each(node, &cap.streams) {
        const struct capture_stream *s = list_entry(node, struct capture_stream, node);
        if (__atomic_load_n(&s->broken, __ATOMIC_RELAXED))
            continue;
        size_t i = 0;
        while (i < count && i < max && out[i].pid != s->pid)
            i++;
        if (i < count && i < max) {
            out[i].streams++;
            if (s->since_ns < out[i].since_ns)
                out[i].since_ns = s->since_ns;
            continue;
        }
        if (count < max) {
            struct audio_capture_entry *e = &out[count];
            memset(e, 0, sizeof *e);
            e->pid = s->pid;
            e->uid = s->uid;
            e->streams = 1;
            e->since_ns = s->since_ns;
            strlcpy(e->name, s->name, sizeof e->name);
            strlcpy(e->subject, s->subject, sizeof e->subject);
        }
        count++;
    }
    /* Then the programs whose recording ended lately (THE INDICATOR),
     * unless they record again. */
    uint64_t now = timer_uptime_ns();
    for (size_t r = 0; r < RECENT_KEPT; r++) {
        const struct recent *e = &recent[r];
        if (!e->used || now - e->ended_ns >= AUDIO_CAPTURE_RECENT_MS * 1000000ull)
            continue;
        bool recording = false;
        list_for_each(node, &cap.streams) {
            const struct capture_stream *s = list_entry(node, struct capture_stream, node);
            recording |= s->pid == e->pid && !__atomic_load_n(&s->broken, __ATOMIC_RELAXED);
        }
        if (recording)
            continue;
        if (count < max) {
            struct audio_capture_entry *o = &out[count];
            memset(o, 0, sizeof *o);
            o->pid = e->pid;
            o->uid = e->uid;
            o->streams = 0;
            o->since_ns = e->since_ns;
            strlcpy(o->name, e->name, sizeof o->name);
            strlcpy(o->subject, e->subject, sizeof o->subject);
        }
        count++;
    }
    audio_unlock();
    return count;
}

/* End the streams `match` says (audio.lock held): how many. */
static int stop_where(bool (*match)(const struct capture_stream *, const void *),
                      const void *arg)
{
    int n = 0;
    list_for_each_safe(node, &cap.streams) {
        struct capture_stream *s = list_entry(node, struct capture_stream, node);
        if (__atomic_load_n(&s->stopped, __ATOMIC_RELAXED) || !match(s, arg))
            continue;
        __atomic_store_n(&s->stopped, true, __ATOMIC_RELEASE);
        stream_unlink(s);                       /* STOPPED STREAMS: off the limits */
        poll_notify(&s->object);
        n++;
    }
    if (n > 0) {
        if (cap.running && !any_live())
            input_stop(audio_hardware_locked());
        wake_readers();
    }
    return n;
}

static bool match_pid(const struct capture_stream *s, const void *arg)
{
    return s->pid == *(const int64_t *)arg;
}

struct subject_match {
    uint32_t    uid;
    const char *subject;
};

static bool match_subject(const struct capture_stream *s, const void *arg)
{
    const struct subject_match *m = arg;
    return s->uid == m->uid && strcmp(s->subject, m->subject) == 0;
}

int capture_stop_pid(int64_t pid)
{
    audio_lock();
    int n = stop_where(match_pid, &pid);
    audio_unlock();
    if (n > 0)
        klog_info("Microphone: the person stopped pid %ld's recording", (long)pid);
    return n > 0 ? n : -ESRCH;
}

int capture_stop_subject(uint32_t uid, const char *subject)
{
    struct subject_match m = { uid, subject };
    audio_lock();
    int n = stop_where(match_subject, &m);
    audio_unlock();
    return n;
}

bool capture_in_use(uint32_t uid, const char *subject)
{
    bool found = false;
    audio_lock();
    list_for_each(node, &cap.streams) {
        const struct capture_stream *s = list_entry(node, struct capture_stream, node);
        if (s->uid == uid && strcmp(s->subject, subject) == 0 &&
            !__atomic_load_n(&s->stopped, __ATOMIC_RELAXED))
            found = true;
    }
    audio_unlock();
    return found;
}

int capture_set_mute(bool muted)
{
    int err = audio_started();
    if (err < 0)
        return err;
    audio_lock();
    cap.muted = muted;
    struct audio_device *d = audio_hardware_locked();
    if (input_of(d) != NULL && cap.running)
        input_of(d)->set_mute(d, muted);
    audio_unlock();
    return 0;
}

void capture_mic_state(uint32_t *flags, uint32_t *streams, char *source, size_t size)
{
    (void)audio_started();
    audio_lock();
    struct audio_device *d = audio_hardware_locked();
    struct audio_input *in = input_of(d);
    unsigned live = 0;
    list_for_each(node, &cap.streams) {
        const struct capture_stream *s = list_entry(node, struct capture_stream, node);
        if (!__atomic_load_n(&s->stopped, __ATOMIC_RELAXED))
            live++;
    }
    bool jack = in != NULL && !cap.broken && (cap.running ? cap.jack : in->jack_plugged(d));
    *flags = (in != NULL ? AUDIO_MIC_PRESENT : 0) | (cap.muted ? AUDIO_MIC_MUTED : 0) |
             (jack ? AUDIO_MIC_JACK : 0) | (live > 0 ? AUDIO_MIC_IN_USE : 0) |
             (cap.broken ? AUDIO_MIC_BROKEN : 0);
    *streams = live;
    strlcpy(source, in != NULL ? in->source : "", size);
    audio_unlock();
}

void capture_mic_seen(uint32_t *opened, uint64_t *last_ns)
{
    audio_lock();
    *opened = cap.opened;
    *last_ns = cap.count > 0 ? timer_uptime_ns() : cap.last_live_ns;
    audio_unlock();
}

int capture_report(char **out, size_t *length)
{
    char *text = kzalloc(AUDIO_REPORT_MAX);
    if (text == NULL)
        return -ENOMEM;
    (void)audio_started();
    audio_lock();
    struct audio_device *d = audio_hardware_locked();
    if (d != NULL && d->report != NULL)
        d->report(d, text, AUDIO_REPORT_MAX);
    else
        hda_report_boot(text, AUDIO_REPORT_MAX);
    size_t len = strnlen(text, AUDIO_REPORT_MAX);
    ksnprintf(text + len, AUDIO_REPORT_MAX - len,
              "Microphone: %s%s; %u stream%s open; %lu restart%s after a failure\n",
              cap.broken ? "failed (until the next boot)" : cap.running ? "recording" : "idle",
              cap.muted ? ", muted" : "", cap.count, cap.count == 1 ? "" : "s",
              (unsigned long)cap.recoveries, cap.recoveries == 1 ? "" : "s");
    audio_unlock();
    *out = text;
    *length = strnlen(text, AUDIO_REPORT_MAX);
    return 0;
}

/* ------------------------------------------------------------- tests -- */

unsigned capture_test_streams(void)
{
    audio_lock();
    unsigned n = cap.count;
    audio_unlock();
    return n;
}

uint64_t capture_test_recoveries(void)
{
    audio_lock();
    uint64_t n = cap.recoveries;
    audio_unlock();
    return n;
}

void capture_test_inject_errors(unsigned count)
{
    audio_lock();
    cap.inject_errors = count;
    audio_unlock();
    audio_refill_now();
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool capture_test_inject_errors_disarm(void)
{
    audio_lock();
    bool was = cap.inject_errors != 0;
    cap.inject_errors = 0;
    audio_unlock();
    return was;
}

void capture_test_restore(void)
{
    audio_lock();
    cap.broken = false;
    cap.recovered_at = 0;
    cap.inject_errors = 0;
    list_for_each(node, &cap.streams)
        __atomic_store_n(&list_entry(node, struct capture_stream, node)->broken, false,
                         __ATOMIC_RELEASE);
    audio_unlock();
    audio_refill_now();
}

uint64_t capture_test_frames(void)
{
    audio_lock();
    uint64_t n = cap.frames;
    audio_unlock();
    return n;
}

void capture_test_hold_pump(bool hold)
{
    audio_lock();
    cap.hold_pump = hold;
    if (!hold)
        cap.pumped_ms = timer_uptime_ms();
    audio_unlock();
    audio_refill_now();
}

bool capture_test_running(void)
{
    audio_lock();
    bool r = cap.running;
    audio_unlock();
    return r;
}
