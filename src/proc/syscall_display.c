/*
 * syscall_display.c - lending the screen to a graphical program.
 *
 * The overview is in abi/display.h. Here is how the kernel side works.
 *
 * OWNERSHIP
 * At most one display handle OWNS the screen (`owner`). Opening one makes
 * it the owner and detaches the console (drivers/screen.c): kernel
 * messages and program output keep being drawn - into the console's back
 * buffer, out of sight. Releasing it (closing the handle, exiting,
 * crashing, or Ctrl+Alt+Backspace) re-attaches the console, which puts
 * that back buffer on the screen.
 *
 * Everything about ownership happens under `display_lock`, a MUTEX (it may
 * be held for a while: presenting a full frame copies megabytes). The
 * important pair: a present copies to the screen only while its handle is
 * still the owner, checked under the lock - so once the console is back,
 * no late present can paint over it.
 *
 * THE SECURE SCREEN (docs/SERVICES.md section 14)
 * The kernel's secure screen opens with DISPLAY_OPEN_SECURE and becomes
 * the `cover`: on top of the owner, who keeps its handle - its presents
 * succeed and are DROPPED until the cover ends (input.c then tells it to
 * draw everything). The console stays detached while either has the
 * screen. Ctrl+Alt+Backspace takes the screen from the owner only, never
 * from the cover; the rescue console takes both (display_take_back).
 *
 * Ctrl+Alt+Backspace is noticed in the keyboard's interrupt handler,
 * where we can't take a mutex. It only wakes the "display" kernel thread
 * (a semaphore), which does the revoking.
 *
 * PRESENTING
 * The frame lives in the program's memory. The kernel copies each
 * rectangle's rows straight from there to the framebuffer with
 * copy_from_user, which checks every address: a bad pointer gives
 * -EFAULT, never a kernel crash. The frame must be exactly the screen's
 * size, so coordinates in it and on the screen are the same.
 *
 * TEARING AND THE ORDER OF THE COPY
 * The screen reads the framebuffer out from top to bottom, refresh after
 * refresh, and a firmware framebuffer gives no signal of where it is (no
 * "vertical blank" interrupt). If the copy of a frame and the read-out
 * cross, the screen shows part old, part new picture: a tear. Copying
 * rectangle after rectangle, each from its top to its bottom, sweeps down
 * the screen once per rectangle - one chance to cross per rectangle. So
 * up to RECT_CHUNK rectangles (what the desktop sends) are copied as ONE
 * downward sweep: row by row, every rectangle's piece of that row
 * (display_sweep). The copy is far faster than the read-out, so the two
 * can cross at most once: a frame tears at most once, never into bands.
 *
 * THE REFRESH RATE
 * Read once at start from the monitor's EDID (boot_info copies it from
 * Limine): the detailed timing of exactly the mode's size gives pixels
 * per second over pixels per picture. Reported in display_info so the
 * desktop can compose once per refresh.
 */
#include "proc/syscall_display.h"
#include "proc/process.h"
#include "proc/object.h"
#include "proc/uaccess.h"
#include "abi/syscall.h"
#include "abi/display.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "sync/mutex.h"
#include "sync/semaphore.h"
#include "sched/thread.h"
#include "sched/poll.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "boot/boot_info.h"
#include "session/session.h"
#include "session/secure.h"
#include "session/rootprompt.h"
#include "test/ktest.h"
#include "lib/panic.h"

/* Rectangles copied in from the program per batch (on the kernel stack). */
#define RECT_CHUNK 32
/* The largest stride we accept, in pixels (a sanity limit). */
#define STRIDE_MAX (1u << 16)

struct display_handle {
    struct kobject object;          /* first: see proc/object.h */
    bool           revoked;         /* taken back by Ctrl+Alt+Backspace */
    bool           secure;          /* opened as the secure screen */
    char           name[PROGRAM_NAME_MAX];
    int64_t        pid;             /* who opened it (K835: the front app
                                     * is told by the screen's owner)  */
};

static struct mutex display_lock;
static struct display_handle *owner;    /* no reference: cleared on release */
static struct display_handle *cover;    /* the secure screen, on top of it  */
/* A locked session: covered even while no secure screen runs (between a
 * crashed one and the next) - the owner is never seen until unlocked. */
static bool hold;
static struct semaphore revoke_request;
static bool ready;
static uint32_t refresh_mhz;            /* from the EDID; 0 = unknown */

/* --------------------------------------------------- console switching -- */

static void detach_console(void *result)
{
    *(bool *)result = screen_console_detach();
}

static void attach_console(void *unused)
{
    (void)unused;
    screen_console_attach();
}

/* The owner lets go (display_lock held): the console comes back - unless
 * the secure screen is on top, which keeps it away. */
static void release_locked(void)
{
    struct display_handle *old = owner;
    __atomic_store_n(&owner, NULL, __ATOMIC_RELEASE);
    /* K835: the front app was the old owner's word; nobody's now (the
     * next owner names its own; process_lock is a leaf under this). */
    process_set_front(0);
    if (cover == NULL && !hold)
        console_draw(attach_console, NULL);
    if (old != NULL)
        poll_notify(&old->object);      /* the old owner may be waiting */
}

/* The secure screen lets go (display_lock held): the owner under it is
 * seen again (it draws everything on input.c's EXPOSE), or the console. */
static void release_cover_locked(void)
{
    struct display_handle *old = cover;
    __atomic_store_n(&cover, NULL, __ATOMIC_RELEASE);
    if (owner == NULL && !hold)
        console_draw(attach_console, NULL);
    if (old != NULL)
        poll_notify(&old->object);
}

/* The handle let go (closed, or its program ended): if it owns the
 * screen, give it back. */
static void release(struct display_handle *handle)
{
    mutex_lock(&display_lock);
    bool owned = owner == handle;
    if (owned)
        release_locked();
    bool covering = cover == handle;
    if (covering)
        release_cover_locked();
    mutex_unlock(&display_lock);
    if (covering && !handle->revoked)
        klog_info("Graphics: the secure screen '%s' ended", handle->name);
    /* Who has the screen is worth a log line: it is the first thing to
     * know when "the screen froze" (and tests/hw-matrix.sh checks it). */
    if (owned && !handle->revoked)
        klog_info("Graphics: screen back to the console (from '%s')", handle->name);
}

/* Frames and pixels the secure screen has put on the screen (K1441): it
 * draws only what changed, so a quiet one sends nothing; tests count. */
static uint64_t cover_presents, cover_pixels;   /* atomic */

void display_cover_presents(uint64_t *frames, uint64_t *pixels)
{
    *frames = __atomic_load_n(&cover_presents, __ATOMIC_RELAXED);
    *pixels = __atomic_load_n(&cover_pixels, __ATOMIC_RELAXED);
}

int64_t display_cover_pid(void)
{
    mutex_lock(&display_lock);
    int64_t pid = cover != NULL ? cover->pid : 0;
    mutex_unlock(&display_lock);
    return pid;
}

bool display_owned_by(int64_t pid)
{
    mutex_lock(&display_lock);
    bool owns = owner != NULL && owner->pid == pid;
    mutex_unlock(&display_lock);
    return owns;
}

/* ----------------------------------------------- the emergency exit -- */

/* Interrupt context: just wake the thread. */
static void emergency(void)
{
    semaphore_up(&revoke_request);
}

static int revoke_thread(void *unused)
{
    (void)unused;
    for (;;) {
        semaphore_down_idle(&revoke_request);
        char name[PROGRAM_NAME_MAX] = "";
        mutex_lock(&display_lock);
        if (owner != NULL) {
            owner->revoked = true;
            strlcpy(name, owner->name, sizeof name);
            release_locked();
        }
        mutex_unlock(&display_lock);
        if (name[0] != '\0')
            klog_info("Graphics: Ctrl+Alt+Backspace took the screen back from '%s'", name);
    }
    return 0;
}

bool display_take_back(const char *why)
{
    char name[PROGRAM_NAME_MAX] = "";
    mutex_lock(&display_lock);
    hold = false;                       /* the rescue console has it now */
    if (cover != NULL) {                /* the rescue console: this too */
        cover->revoked = true;
        strlcpy(name, cover->name, sizeof name);
        release_cover_locked();
    }
    if (owner != NULL) {
        owner->revoked = true;
        strlcpy(name, owner->name, sizeof name);
        release_locked();
    }
    mutex_unlock(&display_lock);
    if (name[0] != '\0')
        klog_info("Graphics: %s took the screen back from '%s'", why, name);
    return name[0] != '\0';
}

void display_hold(bool on)
{
    mutex_lock(&display_lock);
    if (on && !hold) {
        hold = true;
        if (owner == NULL && cover == NULL) {
            bool detached = false;      /* the console must not show either */
            console_draw(detach_console, &detached);
        }
    } else if (!on && hold) {
        hold = false;
        if (owner == NULL && cover == NULL)
            console_draw(attach_console, NULL);
    }
    mutex_unlock(&display_lock);
}

bool display_available(void)
{
    return ready;
}

/* -------------------------------------------------------- the EDID -- */

uint32_t display_edid_refresh_mhz(const uint8_t edid[128], uint32_t width, uint32_t height)
{
    static const uint8_t header[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    if (edid == NULL || memcmp(edid, header, sizeof header) != 0)
        return 0;
    uint8_t sum = 0;
    for (int i = 0; i < 128; i++)
        sum = (uint8_t)(sum + edid[i]);
    if (sum != 0)
        return 0;                       /* damaged: trust nothing in it */
    /* Four 18-byte descriptors at 54; a detailed timing has a non-zero
     * pixel clock (in 10 kHz units) in its first two bytes. */
    for (int d = 0; d < 4; d++) {
        const uint8_t *t = edid + 54 + d * 18;
        uint64_t clock = (uint64_t)(t[0] | (t[1] << 8)) * 10000;
        if (clock == 0)
            continue;                   /* a text or range descriptor */
        uint32_t h_active = t[2] | ((uint32_t)(t[4] & 0xF0) << 4);
        uint32_t h_blank = t[3] | ((uint32_t)(t[4] & 0x0F) << 8);
        uint32_t v_active = t[5] | ((uint32_t)(t[7] & 0xF0) << 4);
        uint32_t v_blank = t[6] | ((uint32_t)(t[7] & 0x0F) << 8);
        bool interlaced = (t[17] & 0x80) != 0;
        if (interlaced || h_active != width || v_active != height)
            continue;
        uint64_t total = (uint64_t)(h_active + h_blank) * (v_active + v_blank);
        if (total == 0)
            continue;
        uint64_t mhz = (clock * 1000 + total / 2) / total;
        if (mhz < 20000 || mhz > 500000)
            continue;
        return (uint32_t)mhz;
    }
    return 0;
}

/* ------------------------------------------------- the copy's order -- */

int display_sweep(const struct display_rect *rects, size_t count,
                  int (*copy_row)(void *context, int32_t y, int32_t x, int32_t w),
                  int (*check)(void *context), void *context)
{
    if (count == 0)
        return 0;
    int32_t top = rects[0].y, bottom = rects[0].y + rects[0].h;
    for (size_t i = 1; i < count; i++) {
        if (rects[i].y < top)
            top = rects[i].y;
        if (rects[i].y + rects[i].h > bottom)
            bottom = rects[i].y + rects[i].h;
    }
    /* Left to right on each row: the order of the rectangles by x. A
     * small insertion sort of indexes (count <= RECT_CHUNK). */
    size_t order[RECT_CHUNK];
    size_t n = count < RECT_CHUNK ? count : RECT_CHUNK;
    for (size_t i = 0; i < n; i++) {
        size_t j = i;
        for (; j > 0 && rects[order[j - 1]].x > rects[i].x; j--)
            order[j] = order[j - 1];
        order[j] = i;
    }
    for (int32_t y = top; y < bottom; y++) {
        if (check != NULL && ((y - top) & 63) == 0) {
            int stop = check(context);
            if (stop != 0)
                return stop;
        }
        for (size_t k = 0; k < n; k++) {
            const struct display_rect *r = &rects[order[k]];
            if (y < r->y || y >= r->y + r->h)
                continue;
            int err = copy_row(context, y, r->x, r->w);
            if (err != 0)
                return err;
        }
    }
    return 0;
}

void display_init(void)
{
    mutex_init(&display_lock, "display");
    semaphore_init(&revoke_request, 0, "display revoke");
    if (screen_width() == 0) {
        klog_info("Graphics: no screen, graphical programs can't run");
        return;
    }
    if (!screen_can_detach()) {
        /* Lending the screen needs somewhere for the console to draw in
         * the meantime (the back buffer, allocated earlier in the boot). */
        klog_warn("Graphics: no memory for the console's back buffer; "
                  "graphical programs can't run");
        return;
    }
    struct thread *t = thread_create("display", revoke_thread, NULL);
    if (t == NULL) {
        klog_fail("Graphics: can't start the display thread; graphical programs disabled");
        return;
    }
    thread_detach(t);
    input_set_emergency_handler(emergency);
    const struct boot_info *boot = boot_info();
    if (boot->framebuffer_edid_present)
        refresh_mhz = display_edid_refresh_mhz(boot->framebuffer_edid,
                                               (uint32_t)screen_width(),
                                               (uint32_t)screen_height());
    ready = true;
    klog_ok("Graphics: programs can take over the %lux%lu screen", screen_width(),
            screen_height());
    if (refresh_mhz != 0)
        klog_detail("It shows %u.%02u pictures a second (the monitor's EDID)",
                    refresh_mhz / 1000, refresh_mhz % 1000 / 10);
    else
        klog_detail("Its refresh rate is unknown (%s): programs pace frames at 60 Hz",
                    boot->framebuffer_edid_present ? "no EDID timing for this mode"
                                                   : "no EDID");
    klog_detail("Ctrl+Alt+Backspace takes the screen back from a stuck program");
}

/* ------------------------------------------------------ the handle -- */

static void display_handle_destroy(struct kobject *object)
{
    struct display_handle *handle = (struct display_handle *)object;
    release(handle);                    /* in case it still owns it */
    kfree(handle);
}

static void display_handle_closed(struct kobject *object, uint32_t rights)
{
    (void)rights;
    release((struct display_handle *)object);
}

/* SYS_HANDLE_WAIT: hung up once the handle no longer owns the screen.
 * A lock-free look (no mutex in here: polling must not sleep); release
 * calls poll_notify() after changing `owner`, so a waiter re-checks. */
static uint32_t display_handle_poll(struct kobject *object, uint32_t rights)
{
    (void)rights;
    struct display_handle *handle = (struct display_handle *)object;
    return __atomic_load_n(&owner, __ATOMIC_ACQUIRE) == handle ||
           __atomic_load_n(&cover, __ATOMIC_ACQUIRE) == handle ? 0 : HANDLE_HUNG_UP;
}

static const struct kobject_ops display_handle_ops = {
    .destroy = display_handle_destroy,
    .handle_closed = display_handle_closed,
    .poll = display_handle_poll,
};

static int fill_info(struct display_info *info)
{
    if (!ready)
        return -ENODEV;
    memset(info, 0, sizeof *info);
    info->width = (uint32_t)screen_width();
    info->height = (uint32_t)screen_height();
    info->format = DISPLAY_FORMAT_XRGB8888;
    info->refresh_mhz = refresh_mhz;
    return 0;
}

/* ---------------------------------------------------- system calls -- */

DISPLAY_SYSCALL(sys_display_info)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct display_info info;
    int err = fill_info(&info);
    if (err < 0)
        return err;
    return copy_to_user((void *)a1, &info, sizeof info);
}

DISPLAY_SYSCALL(sys_display_open)
{
    (void)a3; (void)a4; (void)a5;
    if ((a1 & ~(uint64_t)DISPLAY_OPEN_SECURE) != 0)
        return -EINVAL;
    bool on_top = (a1 & DISPLAY_OPEN_SECURE) != 0;
    struct display_info info;
    int err = fill_info(&info);
    if (err < 0)
        return err;
    if (a2 != 0 && !user_range_ok(a2, sizeof info))
        return -EFAULT;
    struct process *self = process_current();
    /* The secure screen isn't in the foreground (the desktop under it
     * is): the kernel started it as the secure screen, and that is all
     * that lets it in. */
    if (on_top ? !session_is_secure_screen(process_pid(self)) : !process_in_foreground(self))
        return -EPERM;

    struct display_handle *handle = kzalloc(sizeof *handle);
    if (handle == NULL)
        return -ENOMEM;
    kobject_init(&handle->object, KOBJECT_DISPLAY, &display_handle_ops);
    strlcpy(handle->name, self->name, sizeof handle->name);
    handle->pid = process_pid(self);
    handle->secure = on_top;

    int result;
    mutex_lock(&display_lock);
    if (on_top) {
        if (cover != NULL) {
            result = -EBUSY;
        } else {
            bool detached = owner != NULL || hold;  /* already detached */
            if (!detached)
                console_draw(detach_console, &detached);
            if (!detached) {
                result = -ENODEV;
            } else {
                __atomic_store_n(&cover, handle, __ATOMIC_RELEASE);
                result = handle_install(&self->handles, &handle->object, RIGHT_WRITE);
                if (result < 0)
                    release_cover_locked();
            }
        }
    } else if (owner != NULL) {
        result = -EBUSY;
    } else {
        bool detached = false;
        console_draw(detach_console, &detached);
        if (!detached) {
            result = -ENODEV;           /* no back buffer for the console */
        } else {
            __atomic_store_n(&owner, handle, __ATOMIC_RELEASE);
            result = handle_install(&self->handles, &handle->object, RIGHT_WRITE);
            if (result < 0)
                release_locked();
        }
    }
    mutex_unlock(&display_lock);
    if (result >= 0)
        klog_info(on_top ? "Graphics: the secure screen '%s' (process %ld) is on top"
                         : "Graphics: screen lent to '%s' (process %ld)", self->name, self->pid);

    /* The info last: if this copy fails, the program has the display but
     * not its size - it can still ask with SYS_DISPLAY_INFO. */
    if (result >= 0 && a2 != 0 && copy_to_user((void *)a2, &info, sizeof info) < 0) {
        handle_close_if(&self->handles, result, &handle->object);
        result = -EFAULT;
    }
    kobject_put(&handle->object);       /* the handle has its own reference */
    return result;
}

/* Where a present stands, display_lock held: 0 go on, -EPIPE the handle
 * lost the screen, 1 covered now (stop; the frame is dropped), -EINTR the
 * caller is being killed. */
static int present_state(const struct display_handle *handle)
{
    if (handle->revoked || (owner != handle && cover != handle))
        return -EPIPE;
    if ((cover != NULL || hold) && cover != handle)
        return 1;
    if (thread_current()->stop_requested)
        return -EINTR;
    return 0;
}

/* Tests only (audit 7): called while a present brings its pixels in,
 * with display_lock NOT held. */
static void (*present_fault_hook)(void);

void display_test_present_fault_hook(void (*hook)(void))
{
    KASSERT(ktest_is_running());
    __atomic_store_n(&present_fault_hook, hook, __ATOMIC_RELEASE);
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool display_test_present_fault_hook_disarm(void)
{
    return __atomic_exchange_n(&present_fault_hook, NULL, __ATOMIC_ACQ_REL) != NULL;
}

bool display_test_lock_is_free(void)
{
    if (!mutex_trylock(&display_lock))
        return false;
    mutex_unlock(&display_lock);
    return true;
}

/*
 * One row piece of the program's frame to the screen, display_lock held.
 * The copy never sleeps under the lock (audit 7, K962): a page not in RAM
 * yet - on-touch memory, a compressed page, a file mapping on a slow or
 * pulled stick - is brought in with the lock DROPPED, so the emergency
 * exit (revoke_thread, Ctrl+Alt+Backspace) and every other display call
 * go on meanwhile; then whatever may have changed is checked again. A
 * page that keeps going away between the fault-in and the copy (memory
 * that short) fails the present after a few rounds rather than loop.
 */
#define PRESENT_FAULT_TRIES 4

static int present_row(struct display_handle *handle, const struct display_frame *frame,
                       int32_t y, int32_t x, int32_t w)
{
    const uint32_t *from = frame->pixels + (size_t)y * frame->stride + (size_t)x;
    size_t bytes = (size_t)w * 4;
    for (int tries = 0; ; tries++) {
        uint32_t *to = screen_framebuffer_row((uint64_t)y);
        if (to == NULL)
            return -EFAULT;
        if (copy_from_user_nosleep(to + x, from, bytes) == 0)
            return 0;
        if (tries == PRESENT_FAULT_TRIES)
            return -EFAULT;
        mutex_unlock(&display_lock);
        void (*hook)(void) = __atomic_load_n(&present_fault_hook, __ATOMIC_ACQUIRE);
        if (hook != NULL)
            hook();
        int err = user_fault_in_readable(from, bytes);
        mutex_lock(&display_lock);
        if (err < 0)
            return err;                 /* really not the program's memory */
        int stop = present_state(handle);
        if (stop != 0)
            return stop;
    }
}

/* Rectangle r (already cut to the screen), row by row. 0, 1 (covered
 * meanwhile) or an error. */
static int copy_rect(struct display_handle *handle, const struct display_frame *frame,
                     struct display_rect r)
{
    for (int32_t y = r.y; y < r.y + r.h; y++) {
        int err = present_row(handle, frame, y, r.x, r.w);
        if (err != 0)
            return err;
    }
    return 0;
}

/* display_sweep's helpers for a present: one row piece, and "should we
 * stop" (the handle was revoked, or the caller is being killed). */
struct sweep_context {
    const struct display_frame *frame;
    struct display_handle *handle;
};

static int sweep_copy_row(void *context, int32_t y, int32_t x, int32_t w)
{
    const struct sweep_context *c = context;
    return present_row(c->handle, c->frame, y, x, w);
}

static int sweep_check(void *context)
{
    const struct sweep_context *c = context;
    return present_state(c->handle);
}

/* r cut to the screen (w = 0 if nothing is left). 64-bit: no overflow. */
static struct display_rect clip_rect(struct display_rect r, uint32_t width, uint32_t height)
{
    int64_t x0 = r.x, y0 = r.y;
    int64_t x1 = x0 + (r.w > 0 ? r.w : 0), y1 = y0 + (r.h > 0 ? r.h : 0);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > width) x1 = width;
    if (y1 > height) y1 = height;
    struct display_rect out = { 0, 0, 0, 0 };
    if (x1 > x0 && y1 > y0) {
        out.x = (int32_t)x0;
        out.y = (int32_t)y0;
        out.w = (int32_t)(x1 - x0);
        out.h = (int32_t)(y1 - y0);
    }
    return out;
}

DISPLAY_SYSCALL(sys_display_present)
{
    (void)a5;
    size_t count = (size_t)a4;
    if (count > DISPLAY_PRESENT_MAX_RECTS)
        return -EINVAL;
    if (count > 0 && !user_range_ok(a3, count * sizeof(struct display_rect)))
        return -EFAULT;

    struct display_frame frame;
    if (copy_from_user(&frame, (const void *)a2, sizeof frame) < 0)
        return -EFAULT;
    uint32_t width = (uint32_t)screen_width(), height = (uint32_t)screen_height();
    if (frame.width != width || frame.height != height || frame.stride < width ||
        frame.stride > STRIDE_MAX || frame.reserved != 0)
        return -EINVAL;
    /* The whole frame must be user memory (each row is checked again by
     * copy_from_user; this catches a nonsense pointer up front). */
    uint64_t frame_bytes = ((uint64_t)frame.stride * (height - 1) + width) * 4;
    if (!user_range_ok((uintptr_t)frame.pixels, (size_t)frame_bytes))
        return -EFAULT;

    struct kobject *object;
    int err = handle_get(&process_current()->handles, handle_from_user(a1), KOBJECT_DISPLAY,
                         RIGHT_WRITE, &object, NULL);
    if (err < 0)
        return err;
    struct display_handle *handle = (struct display_handle *)object;
    bool secure_screen = handle->secure;    /* read while referenced */

    /* The rectangles are read BEFORE the lock (audit 7, K962): no copy
     * from the program sleeps with display_lock held. The desktop's few
     * on the stack; more (at most 256, 4 KiB) on the heap. */
    struct display_rect stack_rects[RECT_CHUNK];
    struct display_rect *rects = stack_rects;
    if (count > RECT_CHUNK) {
        rects = kmalloc(count * sizeof *rects);
        if (rects == NULL) {
            kobject_put(object);
            return -ENOMEM;
        }
    }
    if (count > 0 && copy_from_user(rects, (const void *)a3, count * sizeof *rects) < 0) {
        if (rects != stack_rects)
            kfree(rects);
        kobject_put(object);
        return -EFAULT;
    }
    /* Cut to the screen; empty ones dropped; the area counted. */
    size_t kept = 0;
    uint64_t area = 0, screen_area = (uint64_t)width * height;
    for (size_t i = 0; i < count; i++) {
        struct display_rect r = clip_rect(rects[i], width, height);
        if (r.w <= 0)
            continue;
        area += (uint64_t)r.w * (uint64_t)r.h;
        rects[kept++] = r;
    }
    struct display_rect all = { 0, 0, (int32_t)width, (int32_t)height };
    int result = 0;
    mutex_lock(&display_lock);
    bool covered = false;
    int state = present_state(handle);
    if (state == -EPIPE) {
        result = -EPIPE;
    } else if (state == 1) {
        /* Under the secure screen: accepted and dropped - the owner keeps
         * running and draws everything again when it is uncovered. */
        covered = true;
    } else if (count == 0 || area > screen_area) {
        /* All of it - or, bounded work under the lock: 256 rectangles
         * could each cover the whole screen, so over one screen's worth
         * of area it is ONE full-screen copy instead, which shows exactly
         * the same picture. */
        result = copy_rect(handle, &frame, all);
    } else if (kept <= RECT_CHUNK) {
        /* The desktop's case: one downward sweep over all of them (see
         * TEARING above). */
        struct sweep_context context = { &frame, handle };
        result = display_sweep(rects, kept, sweep_copy_row, sweep_check, &context);
    } else {
        /* Many small ones: each in turn, checking between them whether
         * the handle was revoked or the caller is being killed. */
        for (size_t i = 0; i < kept && result == 0; i++) {
            if ((i % RECT_CHUNK) == 0)
                result = present_state(handle);
            if (result == 0)
                result = copy_rect(handle, &frame, rects[i]);
        }
    }
    if (result == 1)
        result = 0;                     /* covered meanwhile: dropped */
    if (rects != stack_rects)
        kfree(rects);
    mutex_unlock(&display_lock);
    kobject_put(object);
    /* The login screen's and the desktop's first frames are boot steps
     * (boot/boot_timing.h). */
    if (result == 0 && !covered) {
        session_frame_shown(process_pid(process_current()));
        /* A root request is on the display from the secure screen's first
         * frame: Ctrl+Alt+Del counts from then (K1400 review 2 N2). */
        if (secure_screen) {
            rootprompt_presented(process_pid(process_current()));
            __atomic_add_fetch(&cover_presents, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&cover_pixels, count == 0 || area > screen_area ? screen_area
                                                                               : area,
                               __ATOMIC_RELAXED);
        }
    }
    return result;
}
