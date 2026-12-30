/*
 * camera.c - the camera layer: which cameras there are, who looks
 * through one, and the pictures on their way to that program (camera.h
 * says what and why; abi/camera.h is the contract; docs/CAMERA.md).
 *
 *   camera --USB--> xhci.c --payloads--> uvc.c --sink--> the program's slots (shared memory)
 *
 * ONE PROGRAM AT A TIME: a camera is a single picture source, and a
 * person who allowed one app did not allow a second to watch too. OPEN
 * reserves the camera (`opening`), asks the driver for a mode without
 * holding our lock (the driver talks to the device), makes the slots,
 * checks the permission and the switch once more (A RACE, below) and
 * starts the device.
 *
 * THE SLOTS: CAMERA_SLOTS pictures in one shared memory object, mapped
 * read-only by the program. At any moment one slot is being written (by
 * the driver, from the controller's thread), at most one is READY (the
 * newest whole picture, not yet given) and at most one is HELD (given to
 * the program by CAMERA_FRAME, until its next CAMERA_FRAME). The writer
 * only ever writes the slot that is neither ready nor held, so the
 * program reads a whole picture, never a half-written one; a ready
 * picture the program didn't take before the next one is whole is
 * replaced (skipped), so a slow program never stalls the camera. Three
 * slots are exactly enough for that. The slot indexes are guarded by the
 * sink's spinlock; the pixels need no lock (the writer never touches the
 * other two slots).
 *
 * ENDING A STREAM: closed (the handle's last reference), stopped by the
 * person (CAMERA_STOP), the switch turned off, the permission taken back
 * (camera_stop_subject), the camera failed (camera_sink_failed) or went
 * (camera_unregister). The device is stopped - its light goes off - at
 * once wherever the ending runs in a thread that may call the driver
 * (a system call); where it can't (the controller's thread, holding the
 * controller's lock), the stream is marked and: a failed camera's
 * stream is stopped at once by the camera's own thread ("camera-end",
 * THE ENDER), and stays current - so listed for the indicator, with
 * Stop - until its device stopped; an unplugged camera's stream leaves
 * `current` at once (the device is gone; the controller turned its port
 * off if it broke) and the rest is let go by the reader's next call or
 * the handle's end. A stopped stream leaves `current` only once its
 * device stopped, so the next OPEN never finds the device still
 * streaming.
 *
 * THE LAST HANDLE AND `current` (a review found the panic): `current`
 * holds no reference. The handle's last put starts stream_destroy, which
 * stops the device - slow USB work - while the stream is still current,
 * so no other OPEN can start the device meanwhile. Whoever takes the
 * stream from `current` (stop_where, the ender) therefore uses
 * kobject_try_get: at 0 the destroy is ending it already, and its light
 * goes off as that destroy finishes. The memory stays valid as long as
 * cam.lock is held: the destroy clears `current` under it before freeing.
 *
 * THE SWITCH WHILE IT CAN'T BE READ: with a store whose camera switch
 * can't be read (an I/O error, not "no file"), the camera counts as off
 * (CAMERA_OFF | CAMERA_SWITCH_UNREAD) and the read is tried again at the
 * next call: what the person said is never assumed. With no store at all
 * nothing the person said can be on the disk, so the default (on), or
 * what they set since the start, holds.
 *
 * A RACE WITH A REVOKE: as for the microphone (capture.c): OPEN checks
 * the permission, and checks it again (cam_allowed_now) while it makes
 * the stream current, under our lock; the revoke changes the answers
 * first, then ends the subject's stream under our lock. Either the
 * revoke's end sees the new stream, or the open's second look sees the
 * revoke. The switch works the same way.
 *
 * AN OPEN WHILE A STREAM ENDS (K1140): a stream that is ending - marked
 * broken, stopped or gone and being stopped (the ender, a STOP, its
 * reader), or its last handle gone and stream_destroy stopping it
 * (`closing`) - is still `current` until its device stopped (above). An
 * OPEN that finds such a stream waits for it to leave (every clearing of
 * `current` wakes the readers' queue), at most CAMERA_END_WAIT_MS, and
 * only then says -EBUSY: a program that closes its handle and opens the
 * camera again at once (the Camera app changing its picture size, or one
 * whose stream failed) must not be told that another program has it.
 * Before K1140 that OPEN said -EBUSY while the ender was still stopping
 * the failed stream (a full `make test` met it). A stream that runs and
 * is not closing is another program's: -EBUSY at once, as before.
 *
 * THE INDICATOR must see every use, however short: a program whose
 * stream ended stays in CAMERA_LIST for CAMERA_RECENT_MS.
 *
 * LOCKS, in order: a stream's run_lock (start and stop of its device) ->
 * the driver's own locks (uvc.c's, the controller's) -> cam.lock (a
 * mutex: the cameras, `current`, the recent list, the switch) -> a
 * sink's spinlock -> wake_lock. cam.lock is never held while a driver
 * operation runs, so the controller's thread may take it
 * (camera_register, camera_unregister) while holding the controller's
 * lock. The sink calls take only the sink's spinlock and wake_lock.
 */
#include "drivers/camera/camera.h"
#include "drivers/camera/camera_access.h"
#include "drivers/timer.h"
#include "proc/object.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/shm.h"
#include "security/security.h"
#include "sched/wait.h"
#include "sched/thread.h"
#include "sched/poll.h"
#include "sync/mutex.h"
#include "sync/spinlock.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "abi/file.h"

#define CAMERA_DEVICES_MAX  4
#define RECENT_KEPT         CAMERA_LIST_MAX
#define FPS_SAMPLES         16
#define SHUTTER_CACHE_MS    1000
#define SWITCH_FILE         "camera-switch"
/* How long an OPEN waits for an ending stream to let go of the camera (AN
 * OPEN WHILE A STREAM ENDS): longer than a stop takes even when the
 * camera answers nothing (xhci.c: Stop Endpoint and Configure Endpoint at
 * COMMAND_TIMEOUT_MS each, SET_INTERFACE twice), short enough that a
 * stuck one still ends in -EBUSY. */
#define CAMERA_END_WAIT_MS  10000

struct camera_sink {
    struct spinlock lock;
    struct shm *shm;
    uint32_t slot_bytes, frame_bytes;
    int      writing, ready, held;          /* slot indexes; -1: none       */
    bool     writing_bad;                   /* a write fell outside: damaged */
    struct camera_frame ready_info, held_info;
    uint64_t frames, given, skipped, damaged;
    uint32_t skipped_since_given;
    uint64_t last_ns;
    uint64_t times[FPS_SAMPLES];            /* when the last pictures came  */
    uint32_t time_count;
};

enum { STATE_RUNNING = 0, STATE_STOPPED, STATE_BROKEN, STATE_GONE };

struct camera_stream {
    struct kobject object;                  /* first: handles point here    */
    struct camera_device *dev;              /* a reference                  */
    struct camera_mode mode;
    struct camera_sink sink;
    int64_t  pid;
    uint32_t uid;
    char     subject[CAMERA_SUBJECT_MAX];
    char     name[40];
    uint64_t since_ns;
    uint32_t state;                         /* STATE_* (atomic)             */
    bool     readable;
    struct mutex run_lock;                  /* started, and the device calls */
    bool     started;                       /* the device streams for us    */
    bool     closing;                       /* its last handle went (cam.lock) */
};

static struct {
    struct mutex lock;
    struct camera_device *devices[CAMERA_DEVICES_MAX];
    unsigned count;
    struct camera_stream *current;          /* the stream using the camera  */
    bool     opening;                       /* an OPEN is on its way        */
    bool     off, switch_loaded, persist;
    bool     switch_unread;                 /* the store's switch failed to read */
    int      test_read_fault;               /* tests: the switch read fails so  */
    bool     shutter_reading;               /* one shutter read at a time       */
    uint64_t shutter_reads;                 /* how many were made (tests)       */
    bool     broken;                        /* the last camera to go failed */
    uint32_t opened;
    uint64_t last_live_ns;
    bool     shutter_closed;
    uint64_t shutter_ms;
} cam = {
    .lock = MUTEX_INIT(cam.lock, "camera"),
    .persist = true,
};

static struct recent {
    bool     used;
    int64_t  pid;
    uint32_t uid;
    uint64_t since_ns, ended_ns;
    char     name[40];
    char     subject[CAMERA_SUBJECT_MAX];
} recent[RECENT_KEPT];                      /* cam.lock */

static struct spinlock wake_lock = SPINLOCK_INIT("camera wake");
static struct wait_queue readers = WAIT_QUEUE_INIT(readers, "camera readers");
static uint64_t generation;                 /* wake_lock: pictures and endings */

static void wake_readers(void)
{
    uint64_t f = spin_lock_irqsave(&wake_lock);
    generation++;
    wait_queue_wake_all(&readers);
    spin_unlock_irqrestore(&wake_lock, f);
}

static struct camera_stream *stream_of(struct kobject *object)
{
    return (struct camera_stream *)object;
}

static struct camera_stream *stream_of_sink(struct camera_sink *sink)
{
    return (struct camera_stream *)((uint8_t *)sink - __builtin_offsetof(struct camera_stream, sink));
}

/* ------------------------------------------------------- the switch -- */

/* Read the switch from the store once there is one (cam.lock held). A
 * file that can't be read as "on" or "off" fails closed: off. */
static void switch_load_locked(void)
{
    if (cam.switch_loaded || !cam.persist)
        return;
    char path[FILE_PATH_MAX];
    if (!security_store_path(path))
        return;                                 /* asked again later */
    void *data = NULL;
    size_t size = 0;
    int err = cam.test_read_fault != 0 ? cam.test_read_fault
                                       : security_store_read(SWITCH_FILE, 64, &data, &size);
    if (err == 0) {
        if (size == 4 && memcmp(data, "off\n", 4) == 0)
            cam.off = true;
        else if (size == 3 && memcmp(data, "on\n", 3) == 0)
            cam.off = false;
        else {
            cam.off = true;
            klog_warn("Camera: the store's camera switch is damaged; the camera stays off "
                      "until the person turns it on (Settings > Privacy > Camera)");
        }
    } else if (err != -ENOENT) {
        kfree(data);
        /* Fail closed (THE SWITCH WHILE IT CAN'T BE READ). */
        if (!cam.switch_unread)
            klog_warn("Camera: the camera switch can't be read (%s); the camera stays off "
                      "until it can", error_name(err));
        cam.off = true;
        cam.switch_unread = true;
        return;
    } else {
        cam.off = false;                        /* never set: on, the default */
    }
    kfree(data);
    cam.switch_unread = false;
    cam.switch_loaded = true;
}

bool camera_is_off(void)
{
    mutex_lock(&cam.lock);
    switch_load_locked();
    bool off = cam.off;
    mutex_unlock(&cam.lock);
    return off;
}

/* -------------------------------------------------------- the ender -- */

/* THE ENDER: a kernel thread that stops a failed camera's stream at once,
 * since camera_sink_failed runs where the driver can't be called (the
 * controller's lock). Started by the first OPEN; it sleeps (idle) until
 * asked. */
static struct wait_queue ender_queue = WAIT_QUEUE_INIT(ender_queue, "camera ender");
static bool ender_asked;                    /* wake_lock */
static bool ender_started;                  /* ender_lock */
static uint64_t ender_ended;                /* streams it stopped (tests)   */
static uint64_t raced_destroys;             /* cam.lock: stop_where met one at 0 */

static void stream_end(struct camera_stream *s);

static void ender_ask(void)
{
    uint64_t f = spin_lock_irqsave(&wake_lock);
    ender_asked = true;
    wait_queue_wake_all(&ender_queue);
    spin_unlock_irqrestore(&wake_lock, f);
}

static __attribute__((noreturn)) int ender_thread(void *argument)
{
    (void)argument;
    for (;;) {
        uint64_t f = spin_lock_irqsave(&wake_lock);
        while (!ender_asked)
            (void)wait_queue_wait_idle(&ender_queue, &wake_lock, WAIT_FOREVER);
        ender_asked = false;
        spin_unlock_irqrestore(&wake_lock, f);
        mutex_lock(&cam.lock);
        struct camera_stream *s = cam.current;
        bool take = s != NULL &&
                    __atomic_load_n(&s->state, __ATOMIC_ACQUIRE) == STATE_BROKEN &&
                    kobject_try_get(&s->object);
        mutex_unlock(&cam.lock);
        if (!take)
            continue;                           /* ended meanwhile, or being destroyed */
        stream_end(s);                          /* the light goes off now */
        __atomic_fetch_add(&ender_ended, 1, __ATOMIC_RELAXED);
        kobject_put(&s->object);
    }
}

/* Start the ender if it isn't (process context, no lock held). */
static struct mutex ender_lock = MUTEX_INIT(ender_lock, "camera ender start");

static int ender_start(void)
{
    mutex_lock(&ender_lock);
    int err = 0;
    if (!ender_started) {
        struct thread *t = thread_create("camera-end", ender_thread, NULL);
        if (t == NULL) {
            err = -ENOMEM;                      /* the next OPEN tries again */
        } else {
            thread_detach(t);
            ender_started = true;
        }
    }
    mutex_unlock(&ender_lock);
    return err;
}

/* ---------------------------------------------------------- devices -- */

void camera_register(struct camera_device *dev)
{
    mutex_lock(&cam.lock);
    if (cam.count >= CAMERA_DEVICES_MAX) {
        mutex_unlock(&cam.lock);
        klog_warn("Camera: %s is left unused: Kovalen keeps %u cameras", dev->name,
                  CAMERA_DEVICES_MAX);
        return;
    }
    dev->ops->get(dev);
    dev->registered = true;
    dev->gone = false;
    cam.devices[cam.count++] = dev;
    cam.broken = false;
    cam.shutter_ms = 0;
    mutex_unlock(&cam.lock);
}

static void recent_add_locked(const struct camera_stream *s)
{
    uint64_t now = timer_uptime_ns();
    cam.last_live_ns = now;
    struct recent *r = NULL;
    for (size_t i = 0; i < RECENT_KEPT && r == NULL; i++)
        if (recent[i].used && recent[i].pid == s->pid)
            r = &recent[i];
    for (size_t i = 0; i < RECENT_KEPT && r == NULL; i++)
        if (!recent[i].used)
            r = &recent[i];
    if (r == NULL) {
        r = &recent[0];
        for (size_t i = 1; i < RECENT_KEPT; i++)
            if (recent[i].ended_ns < r->ended_ns)
                r = &recent[i];
    }
    r->used = true;
    r->pid = s->pid;
    r->uid = s->uid;
    r->since_ns = s->since_ns;
    r->ended_ns = now;
    strlcpy(r->name, s->name, sizeof r->name);
    strlcpy(r->subject, s->subject, sizeof r->subject);
}

void camera_unregister(struct camera_device *dev, bool broken)
{
    mutex_lock(&cam.lock);
    bool found = false;
    for (unsigned i = 0; i < cam.count; i++) {
        if (cam.devices[i] != dev)
            continue;
        cam.devices[i] = cam.devices[--cam.count];
        cam.devices[cam.count] = NULL;
        found = true;
        break;
    }
    dev->gone = true;
    dev->registered = false;
    if (broken)
        cam.broken = true;
    struct camera_stream *s = cam.current;
    if (s != NULL && s->dev == dev) {
        /* Its device can't be stopped from here (the controller's lock is
         * held): marked, and stopped by the reader (ENDING A STREAM). The
         * device is gone, so nothing else can want it meanwhile. */
        uint32_t running = STATE_RUNNING;
        __atomic_compare_exchange_n(&s->state, &running, broken ? STATE_BROKEN : STATE_GONE,
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        recent_add_locked(s);
        cam.current = NULL;
        poll_notify(&s->object);
    }
    mutex_unlock(&cam.lock);
    wake_readers();
    if (found)
        dev->ops->put(dev);
}

/* ------------------------------------------------------------ sinks -- */

void camera_sink_write(struct camera_sink *sink, uint32_t offset, const void *data,
                       uint32_t length)
{
    if ((uint64_t)offset + length > sink->frame_bytes || sink->writing < 0) {
        sink->writing_bad = true;               /* a driver bug: never outside */
        return;
    }
    uint64_t at = (uint64_t)sink->writing * sink->slot_bytes + offset;
    const uint8_t *from = data;
    while (length > 0) {
        size_t page = (size_t)(at / PAGE_SIZE), within = (size_t)(at % PAGE_SIZE);
        KASSERT(page < sink->shm->pages && shm_page_if_present(sink->shm, page) != PHYS_NULL);
        size_t n = PAGE_SIZE - within < length ? PAGE_SIZE - within : length;
        memcpy((uint8_t *)phys_to_virt(shm_page_if_present(sink->shm, page)) + within, from, n);
        from += n;
        at += n;
        length -= (uint32_t)n;
    }
}

void camera_sink_done(struct camera_sink *sink, uint32_t bytes, bool good)
{
    struct camera_stream *s = stream_of_sink(sink);
    bool bad = !good || sink->writing_bad || bytes == 0 || bytes > sink->frame_bytes ||
               sink->writing < 0;
    sink->writing_bad = false;
    if (bad) {
        uint64_t f = spin_lock_irqsave(&sink->lock);
        sink->damaged++;
        spin_unlock_irqrestore(&sink->lock, f);
        return;                                 /* its slot is written again */
    }
    uint64_t now = timer_uptime_ns();
    uint64_t f = spin_lock_irqsave(&sink->lock);
    if (sink->ready >= 0) {
        sink->skipped++;                        /* replaced before it was taken */
        sink->skipped_since_given++;
    }
    sink->ready = sink->writing;
    sink->frames++;
    struct camera_frame *info = &sink->ready_info;
    memset(info, 0, sizeof *info);
    info->sequence = sink->frames;
    info->time_ns = now;
    info->slot = (uint32_t)sink->ready;
    info->offset = (uint32_t)sink->ready * sink->slot_bytes;
    info->bytes = bytes;
    info->format = s->mode.format;
    info->width = s->mode.width;
    info->height = s->mode.height;
    info->stride = s->mode.stride;
    /* The next slot to write: neither ready nor held (THE SLOTS). */
    int next = -1;
    for (int i = 0; i < CAMERA_SLOTS && next < 0; i++)
        if (i != sink->ready && i != sink->held)
            next = i;
    KASSERT(next >= 0);
    sink->writing = next;
    sink->last_ns = now;
    sink->times[sink->time_count % FPS_SAMPLES] = now;
    sink->time_count++;
    spin_unlock_irqrestore(&sink->lock, f);
    __atomic_store_n(&s->readable, true, __ATOMIC_RELAXED);
    wake_readers();
    poll_notify(&s->object);
}

void camera_sink_failed(struct camera_sink *sink, const char *why)
{
    (void)why;                                  /* the driver logged it */
    struct camera_stream *s = stream_of_sink(sink);
    uint32_t running = STATE_RUNNING;
    __atomic_compare_exchange_n(&s->state, &running, STATE_BROKEN, false, __ATOMIC_ACQ_REL,
                                __ATOMIC_ACQUIRE);
    ender_ask();                                /* its device stopped at once */
    wake_readers();
    poll_notify(&s->object);
}

/* ---------------------------------------------------------- streams -- */

/* Stop s's device if it streams (ENDING A STREAM), then let go of the
 * camera. Never with cam.lock held. */
static void stream_end(struct camera_stream *s)
{
    mutex_lock(&s->run_lock);
    if (s->started) {
        s->dev->ops->stop(s->dev);
        s->started = false;
    }
    mutex_unlock(&s->run_lock);
    mutex_lock(&cam.lock);
    bool left = cam.current == s;
    if (left) {
        recent_add_locked(s);
        cam.current = NULL;
    }
    mutex_unlock(&cam.lock);
    if (left)
        wake_readers();                         /* an OPEN may wait for this */
}

/* Tests: run inside the window a closing stream is in - no reference
 * left, still `current` - so the race test meets it on every close, not
 * only when the scheduler happens to (it depended on code layout). */
static void (*destroy_hook)(void);

void camera_test_set_destroy_hook(void (*hook)(void))
{
    __atomic_store_n(&destroy_hook, hook, __ATOMIC_RELEASE);
}

static void stream_destroy(struct kobject *object)
{
    struct camera_stream *s = stream_of(object);
    void (*hook)(void) = __atomic_load_n(&destroy_hook, __ATOMIC_ACQUIRE);
    /* Ending now (AN OPEN WHILE A STREAM ENDS): an OPEN waits for it. */
    mutex_lock(&cam.lock);
    s->closing = true;
    mutex_unlock(&cam.lock);
    if (hook != NULL)
        hook();
    stream_end(s);
    s->dev->ops->put(s->dev);
    kobject_put(&s->sink.shm->object);
    kfree(s);
}

static uint32_t stream_poll(struct kobject *object, uint32_t rights)
{
    (void)rights;
    struct camera_stream *s = stream_of(object);
    uint64_t f = spin_lock_irqsave(&s->sink.lock);
    bool ready = s->sink.ready >= 0;
    spin_unlock_irqrestore(&s->sink.lock, f);
    return ready || __atomic_load_n(&s->state, __ATOMIC_ACQUIRE) != STATE_RUNNING ?
           HANDLE_READABLE : 0;
}

static const struct kobject_ops stream_ops = {
    .destroy = stream_destroy,
    .poll = stream_poll,
};

void camera_who_of(const struct process *p, struct camera_who *out)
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
    out->subject_error = cam_subject_of(p, out->subject);
}

static bool config_valid(const struct camera_config *c)
{
    if (c->flags != 0 || (c->formats & ~CAMERA_FORMATS_KNOWN) != 0 ||
        c->width > CAMERA_WIDTH_MAX || c->height > CAMERA_HEIGHT_MAX || c->fps > 1000)
        return false;
    for (size_t i = 0; i < sizeof c->reserved / sizeof c->reserved[0]; i++)
        if (c->reserved[i] != 0)
            return false;
    return true;
}

static bool may_use(const struct camera_who *who)
{
    if (who->kernel)
        return true;
    if (who->subject_error < 0)
        return false;
    uint32_t quiet;
    char rule[96];
    return cam_access(who->uid, who->subject, &quiet, rule, sizeof rule) ==
           CAMERA_ACCESS_ALLOWED;
}

int camera_open(const struct camera_who *who, const struct camera_config *config,
                struct kobject **out)
{
    if (!config_valid(config))
        return -EINVAL;
    if (!may_use(who))
        return -EACCES;
    int ender = ender_start();
    if (ender < 0)
        return ender;
    /* Reserve the camera (ONE PROGRAM AT A TIME); a stream that is ending
     * is waited for (AN OPEN WHILE A STREAM ENDS). */
    uint64_t until = timer_deadline_ms(CAMERA_END_WAIT_MS);
    struct camera_device *dev;
    int err;
    for (;;) {
        uint64_t seen;
        {
            uint64_t f = spin_lock_irqsave(&wake_lock);
            seen = generation;
            spin_unlock_irqrestore(&wake_lock, f);
        }
        mutex_lock(&cam.lock);
        switch_load_locked();
        dev = NULL;
        bool any = false;
        for (unsigned i = 0; i < cam.count && dev == NULL; i++) {
            any = true;
            if (cam.devices[i]->usable && !cam.devices[i]->gone)
                dev = cam.devices[i];
        }
        err = 0;
        bool ending = false;
        if (cam.off)
            err = -EACCES;
        else if (dev == NULL)
            err = any ? -ENOSYS : cam.broken ? -EIO : -ENODEV;
        else if (cam.current != NULL || cam.opening) {
            err = -EBUSY;
            /* (The memory is valid while cam.lock is held: THE LAST
             * HANDLE AND `current`.) */
            ending = !cam.opening &&
                     (__atomic_load_n(&cam.current->state, __ATOMIC_ACQUIRE) != STATE_RUNNING ||
                      cam.current->closing);
        }
        if (err == 0) {
            cam.opening = true;
            dev->ops->get(dev);
        }
        mutex_unlock(&cam.lock);
        if (err == 0)
            break;
        if (!ending || timer_ticks() >= until)
            return err;
        uint64_t f = spin_lock_irqsave(&wake_lock);
        int w = 0;
        while (generation == seen && w == 0)
            w = wait_queue_wait_interruptible(&readers, &wake_lock, until);
        spin_unlock_irqrestore(&wake_lock, f);
        if (w == -EINTR)
            return -EINTR;
        /* (Timed out: looked at once more, then -EBUSY.) */
    }

    struct camera_stream *s = NULL;
    struct camera_mode mode;
    err = dev->ops->negotiate(dev, config, &mode);
    if (err == 0 && (mode.frame_bytes == 0 || mode.frame_bytes > CAMERA_FRAME_MAX_BYTES ||
                     mode.width == 0 || mode.height == 0))
        err = -EIO;                             /* a driver bug: refuse it */
    if (err == 0) {
        s = kzalloc(sizeof *s);
        if (s == NULL)
            err = -ENOMEM;
    }
    if (err == 0) {
        s->sink.frame_bytes = mode.frame_bytes;
        s->sink.slot_bytes = (uint32_t)ALIGN_UP((size_t)mode.frame_bytes, PAGE_SIZE);
        /* Every page now: camera_sink_write runs from the USB completion,
         * where no page can be waited for. */
        s->sink.shm = shm_create_resident((size_t)s->sink.slot_bytes * CAMERA_SLOTS, &err);
        if (s->sink.shm == NULL) {
            kfree(s);
            s = NULL;
        }
    }
    if (err < 0) {
        mutex_lock(&cam.lock);
        cam.opening = false;
        mutex_unlock(&cam.lock);
        dev->ops->put(dev);
        return err;
    }
    kobject_init(&s->object, KOBJECT_CAMERA, &stream_ops);
    s->sink.lock = (struct spinlock)SPINLOCK_INIT("camera sink");
    mutex_init(&s->run_lock, "camera stream");
    s->sink.writing = 0;
    s->sink.ready = s->sink.held = -1;
    s->dev = dev;
    s->mode = mode;
    s->pid = who->pid;
    s->uid = who->uid;
    strlcpy(s->subject, who->subject, sizeof s->subject);
    strlcpy(s->name, who->name, sizeof s->name);
    s->since_ns = timer_uptime_ns();

    /* The last look (A RACE WITH A REVOKE), then the device starts. */
    mutex_lock(&s->run_lock);
    mutex_lock(&cam.lock);
    cam.opening = false;
    if (cam.off)
        err = -EACCES;
    else if (!who->kernel && !cam_allowed_now(who->uid, who->subject))
        err = -EACCES;
    else if (dev->gone)
        err = -ENODEV;
    if (err == 0) {
        cam.current = s;
        cam.opened++;
    }
    mutex_unlock(&cam.lock);
    if (err == 0) {
        err = dev->ops->start(dev, &s->sink);
        if (err == 0)
            s->started = true;
    }
    mutex_unlock(&s->run_lock);
    if (err < 0) {
        mutex_lock(&cam.lock);
        bool left = cam.current == s;
        if (left) {
            cam.current = NULL;
            cam.opened--;                       /* it never showed a picture */
        }
        mutex_unlock(&cam.lock);
        if (left)
            wake_readers();
        kobject_put(&s->object);                /* stream_destroy lets go */
        return err;
    }
    /* Ended meanwhile (the person stopped it, the device went): its
     * device is stopped by the reader or the handle's end. */
    *out = &s->object;
    return 0;
}

int camera_buffer(struct kobject *stream, struct kobject **shm)
{
    struct camera_stream *s = stream_of(stream);
    kobject_get(&s->sink.shm->object);
    *shm = &s->sink.shm->object;
    return 0;
}

/* The ending, as the reader sees it (and its device stopped, if the
 * ending couldn't: ENDING A STREAM). 0 while it runs. */
static int ended(struct camera_stream *s)
{
    uint32_t state = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
    if (state == STATE_RUNNING)
        return 0;
    stream_end(s);
    return state == STATE_STOPPED ? -ECANCELED : -EIO;
}

int camera_frame(struct kobject *stream, uint32_t timeout_ms, struct camera_frame *out)
{
    struct camera_stream *s = stream_of(stream);
    if (timeout_ms > CAMERA_FRAME_WAIT_MAX_MS)
        return -EINVAL;
    uint64_t deadline = timer_deadline_ms(timeout_ms);
    for (;;) {
        uint64_t seen;
        {
            uint64_t f = spin_lock_irqsave(&wake_lock);
            seen = generation;
            spin_unlock_irqrestore(&wake_lock, f);
        }
        int err = ended(s);
        uint64_t f = spin_lock_irqsave(&s->sink.lock);
        if (err == 0 && s->sink.ready >= 0) {
            /* The newest picture becomes the program's; the one it held
             * goes back to the writer (THE SLOTS). */
            s->sink.held = s->sink.ready;
            s->sink.ready = -1;
            s->sink.held_info = s->sink.ready_info;
            s->sink.held_info.skipped = s->sink.skipped_since_given;
            s->sink.skipped_since_given = 0;
            s->sink.given++;
            *out = s->sink.held_info;
            __atomic_store_n(&s->readable, false, __ATOMIC_RELAXED);
            spin_unlock_irqrestore(&s->sink.lock, f);
            return 0;
        }
        spin_unlock_irqrestore(&s->sink.lock, f);
        if (err < 0)
            return err;
        if (timeout_ms == 0)
            return -EAGAIN;
        f = spin_lock_irqsave(&wake_lock);
        int w = 0;
        while (generation == seen && w == 0)
            w = wait_queue_wait_interruptible(&readers, &wake_lock, deadline);
        spin_unlock_irqrestore(&wake_lock, f);
        if (w == -EINTR)
            return -EINTR;
        if (w == -ETIMEDOUT)
            return -ETIMEDOUT;
    }
}

static uint32_t fps_x100(const struct camera_sink *sink, uint64_t now)
{
    uint32_t n = sink->time_count < FPS_SAMPLES ? sink->time_count : FPS_SAMPLES;
    if (n < 2)
        return 0;
    uint64_t newest = sink->times[(sink->time_count - 1) % FPS_SAMPLES];
    uint64_t oldest = sink->times[(sink->time_count - n) % FPS_SAMPLES];
    if (now - newest > 2000000000ull || newest == oldest)
        return 0;                               /* nothing lately */
    return (uint32_t)((uint64_t)(n - 1) * 100000000000ull / (newest - oldest));
}

int camera_status(struct kobject *stream, struct camera_status *out)
{
    struct camera_stream *s = stream_of(stream);
    (void)ended(s);
    memset(out, 0, sizeof *out);
    uint32_t state = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
    uint64_t f = spin_lock_irqsave(&s->sink.lock);
    out->frames = s->sink.frames;
    out->given = s->sink.given;
    out->skipped = s->sink.skipped;
    out->damaged = s->sink.damaged;
    out->time_ns = s->sink.last_ns;
    out->fps_x100 = state == STATE_RUNNING ? fps_x100(&s->sink, timer_uptime_ns()) : 0;
    spin_unlock_irqrestore(&s->sink.lock, f);
    out->flags = state == STATE_RUNNING ? CAMERA_STREAM_RUNNING
               : state == STATE_STOPPED ? CAMERA_STREAM_STOPPED
               : state == STATE_BROKEN ? CAMERA_STREAM_BROKEN : CAMERA_STREAM_GONE;
    out->format = s->mode.format;
    out->width = s->mode.width;
    out->height = s->mode.height;
    out->interval_100ns = s->mode.interval_100ns;
    out->slot_bytes = s->sink.slot_bytes;
    out->slots = CAMERA_SLOTS;
    strlcpy(out->device, s->dev->name, sizeof out->device);
    return 0;
}

size_t camera_list(struct camera_entry *out, size_t max)
{
    size_t count = 0;
    mutex_lock(&cam.lock);
    /* Current, whatever its state: a failed stream is listed until its
     * device stopped (THE ENDER), since its light may still be on. */
    const struct camera_stream *s = cam.current;
    if (s != NULL) {
        if (count < max) {
            struct camera_entry *e = &out[count];
            memset(e, 0, sizeof *e);
            e->pid = s->pid;
            e->uid = s->uid;
            e->streams = 1;
            e->since_ns = s->since_ns;
            strlcpy(e->name, s->name, sizeof e->name);
            strlcpy(e->subject, s->subject, sizeof e->subject);
        }
        count++;
    } else {
        s = NULL;
    }
    uint64_t now = timer_uptime_ns();
    for (size_t r = 0; r < RECENT_KEPT; r++) {
        const struct recent *e = &recent[r];
        if (!e->used || now - e->ended_ns >= CAMERA_RECENT_MS * 1000000ull ||
            (s != NULL && s->pid == e->pid))
            continue;
        if (count < max) {
            struct camera_entry *o = &out[count];
            memset(o, 0, sizeof *o);
            o->pid = e->pid;
            o->uid = e->uid;
            o->since_ns = e->since_ns;
            strlcpy(o->name, e->name, sizeof o->name);
            strlcpy(o->subject, e->subject, sizeof o->subject);
        }
        count++;
    }
    mutex_unlock(&cam.lock);
    return count;
}

/* End the current stream if `match` says so: the person's (STOPPED). */
static int stop_where(bool (*match)(const struct camera_stream *, const void *), const void *arg)
{
    mutex_lock(&cam.lock);
    struct camera_stream *s = cam.current;
    if (s == NULL || !match(s, arg)) {
        mutex_unlock(&cam.lock);
        return 0;
    }
    if (!kobject_try_get(&s->object)) {
        /* Its last handle went: stream_destroy is stopping it (THE LAST
         * HANDLE AND `current`). Ended all the same. */
        raced_destroys++;
        mutex_unlock(&cam.lock);
        return 1;
    }
    uint32_t running = STATE_RUNNING;
    __atomic_compare_exchange_n(&s->state, &running, STATE_STOPPED, false, __ATOMIC_ACQ_REL,
                                __ATOMIC_ACQUIRE);
    mutex_unlock(&cam.lock);
    poll_notify(&s->object);
    wake_readers();
    stream_end(s);                              /* the light goes off now */
    kobject_put(&s->object);
    return 1;
}

static bool match_pid(const struct camera_stream *s, const void *arg)
{
    return s->pid == *(const int64_t *)arg;
}

struct subject_match {
    uint32_t    uid;
    const char *subject;
};

static bool match_subject(const struct camera_stream *s, const void *arg)
{
    const struct subject_match *m = arg;
    return s->uid == m->uid && strcmp(s->subject, m->subject) == 0;
}

static bool match_any(const struct camera_stream *s, const void *arg)
{
    (void)s;
    (void)arg;
    return true;
}

int camera_stop_pid(int64_t pid)
{
    int n = stop_where(match_pid, &pid);
    if (n > 0)
        klog_info("Camera: the person stopped pid %ld's camera", (long)pid);
    return n > 0 ? n : -ESRCH;
}

int camera_stop_subject(uint32_t uid, const char *subject)
{
    struct subject_match m = { uid, subject };
    return stop_where(match_subject, &m);
}

bool camera_in_use(uint32_t uid, const char *subject)
{
    mutex_lock(&cam.lock);
    const struct camera_stream *s = cam.current;
    bool found = s != NULL && s->uid == uid && strcmp(s->subject, subject) == 0;
    mutex_unlock(&cam.lock);
    return found;
}

int camera_set_off(bool off)
{
    int err = 0;
    mutex_lock(&cam.lock);
    switch_load_locked();
    cam.off = off;
    if (cam.persist) {
        const char *text = off ? "off\n" : "on\n";
        err = security_store_replace(SWITCH_FILE, text, strlen(text));
        if (err == -ENOENT)
            err = 0;                            /* no store: kept until restart */
        else if (err < 0)
            klog_warn("Camera: the camera switch could not be saved (%s); it is %s until "
                      "the machine restarts", error_name(err), off ? "off" : "on");
        cam.switch_loaded = true;
        cam.switch_unread = false;              /* the person's word decides now */
    }
    mutex_unlock(&cam.lock);
    if (off)
        (void)stop_where(match_any, NULL);      /* off: no picture, at once */
    return err < 0 ? -EIO : 0;
}

void camera_state(struct camera_info *info)
{
    struct camera_device *shutter_dev = NULL;
    mutex_lock(&cam.lock);
    switch_load_locked();
    const struct camera_device *dev = NULL;
    for (unsigned i = 0; i < cam.count && dev == NULL; i++)
        if (cam.devices[i]->usable && !cam.devices[i]->gone)
            dev = cam.devices[i];
    if (dev == NULL && cam.count > 0)
        dev = cam.devices[0];
    const struct camera_stream *s = cam.current;
    bool live = s != NULL;                      /* as camera_list */
    info->flags = (dev != NULL && dev->usable ? CAMERA_PRESENT : 0) |
                  (live ? CAMERA_IN_USE : 0) | (cam.off ? CAMERA_OFF : 0) |
                  (cam.switch_unread ? CAMERA_SWITCH_UNREAD : 0) |
                  (cam.broken && dev == NULL ? CAMERA_BROKEN : 0);
    info->streams = live ? 1 : 0;
    if (dev != NULL) {
        strlcpy(info->device, dev->name, sizeof info->device);
        info->vendor = dev->vendor;
        info->product = dev->product;
    }
    if (live)
        strlcpy(info->user, s->name, sizeof info->user);
    info->opened = cam.opened;
    info->last_ns = live ? timer_uptime_ns() : cam.last_live_ns;
    uint64_t now = timer_uptime_ms();
    bool cached = cam.shutter_ms != 0 && now - cam.shutter_ms < SHUTTER_CACHE_MS;
    /* One read at a time: while one is on its way, others take the last
     * value (a flood of INFO calls must not queue reads in front of the
     * person's stop, which waits for the driver's lock). */
    if ((cached || cam.shutter_reading) && cam.shutter_closed)
        info->flags |= CAMERA_SHUTTER;
    if (!cached && !cam.shutter_reading && dev != NULL && dev->has_shutter) {
        shutter_dev = (struct camera_device *)dev;
        shutter_dev->ops->get(shutter_dev);
        cam.shutter_reading = true;
        cam.shutter_reads++;
    }
    mutex_unlock(&cam.lock);
    if (shutter_dev != NULL) {
        bool closed = false;
        int err = shutter_dev->ops->shutter(shutter_dev, &closed);
        shutter_dev->ops->put(shutter_dev);
        mutex_lock(&cam.lock);
        cam.shutter_closed = err == 0 && closed;
        cam.shutter_ms = timer_uptime_ms();
        cam.shutter_reading = false;
        mutex_unlock(&cam.lock);
        if (err == 0 && closed)
            info->flags |= CAMERA_SHUTTER;
    }
}

int camera_report(char **out, size_t *length)
{
    char *text = kzalloc(CAMERA_REPORT_MAX);
    if (text == NULL)
        return -ENOMEM;
    struct camera_device *devs[CAMERA_DEVICES_MAX];
    unsigned count;
    mutex_lock(&cam.lock);
    switch_load_locked();
    count = cam.count;
    for (unsigned i = 0; i < count; i++) {
        devs[i] = cam.devices[i];
        devs[i]->ops->get(devs[i]);
    }
    bool off = cam.off, broken = cam.broken;
    char user[40] = "";
    int64_t pid = 0;
    if (cam.current != NULL) {
        strlcpy(user, cam.current->name, sizeof user);
        pid = cam.current->pid;
    }
    uint32_t opened = cam.opened;
    mutex_unlock(&cam.lock);

    ksnprintf(text, CAMERA_REPORT_MAX, "Camera report: %u camera%s found\n", count,
              count == 1 ? "" : "s");
    bool usable = false, shutter_closed = false;
    char mode[64] = "";
    for (unsigned i = 0; i < count; i++) {
        devs[i]->ops->report(devs[i], text, CAMERA_REPORT_MAX);
        if (devs[i]->usable && !usable) {
            usable = true;
            strlcpy(mode, devs[i]->mode, sizeof mode);
        }
        bool closed = false;
        if (devs[i]->has_shutter && devs[i]->ops->shutter(devs[i], &closed) == 0 && closed)
            shutter_closed = true;
    }
    for (unsigned i = 0; i < count; i++)
        devs[i]->ops->put(devs[i]);
    size_t len = strnlen(text, CAMERA_REPORT_MAX);
    len += ksnprintf(text + len, CAMERA_REPORT_MAX - len,
                     "Camera switch: %s. %s; %u stream%s opened since boot.\n",
                     off ? "OFF (Settings > Privacy > Camera turns it on)" : "on",
                     pid != 0 || user[0] ? "In use" : "Not in use", opened,
                     opened == 1 ? "" : "s");
    if (user[0] != '\0' && len < CAMERA_REPORT_MAX)
        len += ksnprintf(text + len, CAMERA_REPORT_MAX - len, "In use by %s (pid %ld).\n",
                         user, (long)pid);
    const char *verdict;
    char line[192];
    if (count == 0 && broken)
        verdict = "Verdict: the camera failed and was let go; unplug it (or restart) to try again.\n";
    else if (count == 0)
        verdict = "Verdict: no camera found. On the Legion, check the camera switch on the "
                  "right side: it cuts the camera off the USB bus. A camera behind a USB hub "
                  "is not read yet (PLAN.md K691).\n";
    else if (!usable)
        verdict = "Verdict: a camera was found, but Kovalen can't show its picture (see "
                  "above why).\n";
    else {
        ksnprintf(line, sizeof line, "Verdict: the camera can be used: %s%s%s.\n", mode,
                  shutter_closed ? "; its privacy shutter is CLOSED (the picture is black)" : "",
                  off ? "; the camera switch is off" : "");
        verdict = line;
    }
    if (len < CAMERA_REPORT_MAX)
        ksnprintf(text + len, CAMERA_REPORT_MAX - len, "%s", verdict);
    *out = text;
    *length = strnlen(text, CAMERA_REPORT_MAX);
    return 0;
}

/* ------------------------------------------------------------- tests -- */

unsigned camera_test_devices(void)
{
    mutex_lock(&cam.lock);
    unsigned n = cam.count;
    mutex_unlock(&cam.lock);
    return n;
}

void camera_test_switch_persist(bool persist)
{
    mutex_lock(&cam.lock);
    cam.persist = persist;
    cam.switch_loaded = !persist;
    cam.switch_unread = false;
    if (!persist)
        cam.off = false;
    mutex_unlock(&cam.lock);
}

void camera_test_switch_read_fault(int err)
{
    mutex_lock(&cam.lock);
    cam.test_read_fault = err;
    if (err != 0)
        cam.switch_loaded = false;              /* read again, and fail */
    mutex_unlock(&cam.lock);
}

uint64_t camera_test_ender_ended(void)
{
    return __atomic_load_n(&ender_ended, __ATOMIC_RELAXED);
}

uint64_t camera_test_raced_destroys(void)
{
    mutex_lock(&cam.lock);
    uint64_t n = raced_destroys;
    mutex_unlock(&cam.lock);
    return n;
}

uint64_t camera_test_shutter_reads(void)
{
    mutex_lock(&cam.lock);
    uint64_t n = cam.shutter_reads;
    mutex_unlock(&cam.lock);
    return n;
}

void camera_test_forget_shutter(void)
{
    mutex_lock(&cam.lock);
    cam.shutter_ms = 0;
    mutex_unlock(&cam.lock);
}
