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

/* Rectangles copied in from the program per batch (on the kernel stack). */
#define RECT_CHUNK 32
/* The largest stride we accept, in pixels (a sanity limit). */
#define STRIDE_MAX (1u << 16)

struct display_handle {
    struct kobject object;          /* first: see proc/object.h */
    bool           revoked;         /* taken back by Ctrl+Alt+Backspace */
    char           name[PROGRAM_NAME_MAX];
};

static struct mutex display_lock;
static struct display_handle *owner;    /* no reference: cleared on release */
static struct semaphore revoke_request;
static bool ready;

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

/* Give the screen back to the console (display_lock held). */
static void release_locked(void)
{
    struct display_handle *old = owner;
    __atomic_store_n(&owner, NULL, __ATOMIC_RELEASE);
    console_draw(attach_console, NULL);
    if (old != NULL)
        poll_notify(&old->object);      /* the old owner may be waiting */
}

/* The handle let go (closed, or its program ended): if it owns the
 * screen, give it back. */
static void release(struct display_handle *handle)
{
    mutex_lock(&display_lock);
    bool owned = owner == handle;
    if (owned)
        release_locked();
    mutex_unlock(&display_lock);
    /* Who has the screen is worth a log line: it is the first thing to
     * know when "the screen froze" (and tests/hw-matrix.sh checks it). */
    if (owned && !handle->revoked)
        klog_info("Graphics: screen back to the console (from '%s')", handle->name);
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
        semaphore_down(&revoke_request);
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

bool display_available(void)
{
    return ready;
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
    ready = true;
    klog_ok("Graphics: programs can take over the %lux%lu screen", screen_width(),
            screen_height());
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
    return __atomic_load_n(&owner, __ATOMIC_ACQUIRE) == handle ? 0 : HANDLE_HUNG_UP;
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
    if (a1 != 0)
        return -EINVAL;                 /* no flags defined yet */
    struct display_info info;
    int err = fill_info(&info);
    if (err < 0)
        return err;
    if (a2 != 0 && !user_range_ok(a2, sizeof info))
        return -EFAULT;
    struct process *self = process_current();
    if (!process_in_foreground(self))
        return -EPERM;

    struct display_handle *handle = kzalloc(sizeof *handle);
    if (handle == NULL)
        return -ENOMEM;
    kobject_init(&handle->object, KOBJECT_DISPLAY, &display_handle_ops);
    strlcpy(handle->name, self->name, sizeof handle->name);

    int result;
    mutex_lock(&display_lock);
    if (owner != NULL) {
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
        klog_info("Graphics: screen lent to '%s' (process %ld)", self->name, self->pid);

    /* The info last: if this copy fails, the program has the display but
     * not its size - it can still ask with SYS_DISPLAY_INFO. */
    if (result >= 0 && a2 != 0 && copy_to_user((void *)a2, &info, sizeof info) < 0) {
        handle_close(&self->handles, result);
        result = -EFAULT;
    }
    kobject_put(&handle->object);       /* the handle has its own reference */
    return result;
}

/* Copy rectangle r (already cut to the screen) from the program's frame
 * to the framebuffer. 0 or -EFAULT. */
static int copy_rect(const struct display_frame *frame, struct display_rect r)
{
    for (int32_t y = r.y; y < r.y + r.h; y++) {
        uint32_t *to = screen_framebuffer_row((uint64_t)y);
        const uint32_t *from = frame->pixels + (size_t)y * frame->stride + (size_t)r.x;
        if (to == NULL || copy_from_user(to + r.x, from, (size_t)r.w * 4) < 0)
            return -EFAULT;
    }
    return 0;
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

    const struct display_rect *user_rects = (const struct display_rect *)a3;
    struct display_rect rects[RECT_CHUNK];
    int result = 0;
    mutex_lock(&display_lock);
    if (handle->revoked || owner != handle) {
        result = -EPIPE;
    } else if (count == 0) {
        struct display_rect all = { 0, 0, (int32_t)width, (int32_t)height };
        result = copy_rect(&frame, all);
    } else {
        /*
         * Bounded work under the lock: 256 rectangles could each cover the
         * whole screen - 256 full-screen copies with display_lock held
         * (every other display call, and the console, waiting behind it).
         * So the copied area is counted; once it would pass one screen's
         * worth, the rest is done as ONE full-screen copy instead, which
         * shows exactly the same picture. At most ~2 screens per call.
         * Between chunks, stop early if the handle was revoked or the
         * caller is being killed.
         */
        uint64_t screen_area = (uint64_t)width * height, area = 0;
        bool whole_screen = false;
        for (size_t done = 0; done < count && result == 0 && !whole_screen; ) {
            if (handle->revoked || owner != handle) {
                result = -EPIPE;
                break;
            }
            if (thread_current()->stop_requested) {
                result = -EINTR;
                break;
            }
            size_t n = count - done < RECT_CHUNK ? count - done : RECT_CHUNK;
            if (copy_from_user(rects, user_rects + done, n * sizeof rects[0]) < 0) {
                result = -EFAULT;
                break;
            }
            for (size_t i = 0; i < n && result == 0; i++) {
                struct display_rect r = clip_rect(rects[i], width, height);
                if (r.w <= 0)
                    continue;
                area += (uint64_t)r.w * (uint64_t)r.h;
                if (area > screen_area) {
                    whole_screen = true;
                    break;
                }
                result = copy_rect(&frame, r);
            }
            done += n;
        }
        if (result == 0 && whole_screen) {
            struct display_rect all = { 0, 0, (int32_t)width, (int32_t)height };
            result = copy_rect(&frame, all);
        }
    }
    mutex_unlock(&display_lock);
    kobject_put(object);
    return result;
}
