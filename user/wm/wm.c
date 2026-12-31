/*
 * wm.c - windows for graphical programs. See wm.h for how to use it and
 * protocol.h for what travels between a program and the desktop.
 *
 * The library runs in one of two modes, chosen when the first window is
 * opened:
 *
 *   ON_DESKTOP   the `desktop` port exists: talk to it.
 *   STANDALONE   no desktop: own the screen and the input ourselves. The
 *                program draws into its own surface; on present we copy
 *                the changed parts into the display frame and draw the
 *                mouse pointer on top, so programs never handle pointers.
 *
 * FRAME CALLBACKS
 * On the desktop, wm_window_request_frame sends WM_FRAME and the answer
 * (WM_EV_FRAME) becomes WM_EVENT_FRAME. Standalone, there is nobody to
 * ask: the library keeps the same clock itself - slots of one refresh
 * period, at most one frame event per slot, given at the slot's start.
 * wm_window_animate asks again each time the program comes back to
 * wm_wait_event after taking a frame event, i.e. after it has drawn: a
 * program slower than the screen gets every other frame, never a queue
 * of them.
 *
 * WHOLE FRAMES (WM_FLAG_FLIP, protocol.h's WM_FLIP)
 * Such a window has no private copy: its buffer holds two frames, and
 * `surface` is always the one the desktop is NOT showing (`front` is the
 * one it shows, or will once the flip in flight arrives). A present sends
 * WM_FLIP for the back frame and swaps the two; until WM_EV_PRESENTED
 * comes the program must not draw (wm_window_ready says when). A new
 * buffer (after a resize) is not shown at all until its first flip, so
 * its frame 0 is the back one then.
 *
 * THE WINDOW LIST
 * wm_list_windows / wm_window_control / wm_desktop_stats send a request
 * and wait for its answer (matched by a request number), queueing other
 * events meanwhile, like wm_window_open does. They connect to the desktop
 * if no window is open (as the tray does) and disconnect again after,
 * unless something still needs the connection.
 */
#include "kovalen.h"
#include "wm/wm.h"
#include "system_prefs.h"
#include "wm/cursor.h"
#include "wm/choose.h"
#include "wm/evqueue.h"
#include "gfx/system.h"
#include "gfx/damage.h"

/* How long to wait for the desktop's answers before giving up. */
#define ANSWER_TIMEOUT_MS   5000
#define SETTINGS_WAIT_MS    250     /* the choices after the welcome (K481) */
/* If the desktop hasn't confirmed a present after this long, send the
 * next one anyway (it should never happen; this is just insurance). */
#define PRESENT_TIMEOUT_MS  1000
/* After a send found the desktop's queue full, retry this soon. */
#define RETRY_MS            10
/* Events waiting to be handed to the program. */
#define EVENT_QUEUE         64

struct wm_window {
    bool               used;
    uint32_t           id;              /* the desktop's id (0 standalone)  */
    struct gfx_surface surface;         /* what the program draws into      */
    void              *buffer;          /* the shared memory mapping        */
    /* On the desktop the program draws into a private copy (`surface`)
     * and a present copies the changed parts into the shared buffer
     * (`shared`), which the desktop reads whenever it composes: so it
     * never shows a half-drawn frame (that flickered). Without memory
     * for the copy, `surface` is the shared buffer itself, as before. */
    struct gfx_surface shared;
    bool               private_copy;
    bool               flip;            /* WM_FLAG_FLIP: two frames, no copy */
    unsigned           front;           /* ... the frame the desktop shows   */
    uint32_t           serial;          /* of the buffer drawn in           */
    struct gfx_damage  pending;         /* changed, not yet sent            */
    bool               in_flight;       /* a present awaits confirmation    */
    uint64_t           sent_at;         /* uptime of that present           */
    bool               frame_asked;     /* WM_FRAME sent, no answer yet     */
    bool               animating;       /* wm_window_animate(true)          */
    bool               rearm;           /* ask for the next frame on the
                                           next wm_wait_event              */
    uint32_t           cursor;          /* the last WM_SET_CURSOR sent      */
    /* A title or cursor the desktop's full queue refused (-EAGAIN): sent
     * again from wm_wait_event until it goes, newest wins. Before this
     * they were dropped, and the caller (told 0) never sent them again:
     * a playing video's title and its hidden pointer were lost. */
    bool               title_pending;
    char               title_wanted[WM_TITLE_MAX];
    bool               cursor_pending;
    uint32_t           cursor_wanted;
    struct wm_menubar  menubar;         /* the last WM_MENUBAR sent         */
    bool               menubar_sent;
    struct wm_menubar_info menubar_in;  /* the last WM_EV_MENUBAR's places  */
};

enum mode { NOT_CONNECTED, ON_DESKTOP, STANDALONE };

static struct {
    enum mode        mode;
    bool             gone;              /* WM_EVENT_GONE was queued         */
    int32_t          screen_width, screen_height, work_height;
    void            *snip_map;          /* the last snip's pixels (READ)   */
    struct wm_window windows[WM_WINDOWS_PER_PROGRAM];

    struct wm_event  queue[EVENT_QUEUE];/* events for the program           */
    unsigned         head, count;

    /* ON_DESKTOP */
    int              server;            /* SEND handle to the desktop       */
    int              events;            /* our event port (RECEIVE)         */
    int64_t          desktop_pid;       /* only it may send us events       */
    uint32_t         next_request;
    uint32_t         tray;              /* bit i: tray icon i is shown      */
    uint32_t         islands;           /* bit i: live island i is ours (K1310) */
    uint32_t         island_gen[WM_ISLANDS_PER_PROGRAM];    /* each one's life */
    bool             media;             /* our media session is up (K1310 step 3) */
    struct wm_media_set media_sent;     /* ... as last sent                 */
    bool             watching;          /* wm_watch_windows(true)           */
    bool             list_lost;         /* window-list events were lost: a
                                           WM_CHANGE_LIST_AGAIN is due      */
    uint64_t         period_ns;         /* one refresh of the screen        */
    struct system_choices choices;      /* the person's, from the desktop   */

    /* STANDALONE */
    struct gfx_display display;
    int              input;
    int32_t          pointer_x, pointer_y;
    uint64_t         anchor;            /* the frame clock's slot 0          */
    uint64_t         last_slot;         /* the slot of the last frame event  */
    bool             slots_started;
    uint64_t         frames;            /* frame events made                 */
} wm = { .server = -1, .events = -1, .input = -1, .period_ns = 16666666 };

/* ------------------------------------------------------------ helpers -- */

/* Copy UTF-8 text into a fixed buffer, never cutting a character in half. */
static void copy_text(char *dst, const char *src, size_t capacity)
{
    size_t n = 0;
    if (src != NULL)
        while (n + 1 < capacity && src[n] != '\0')
            n++;
    if (src != NULL && src[n] != '\0') {
        /* Cut short: drop a trailing, incomplete character. */
        size_t start = n;
        while (start > 0 && ((uint8_t)src[start - 1] & 0xC0) == 0x80)
            start--;
        if (start > 0) {
            uint8_t lead = (uint8_t)src[start - 1];
            size_t length = lead < 0x80 ? 1 : lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
            if (start - 1 + length > n)
                n = start - 1;
        }
    }
    for (size_t i = 0; i < n; i++)
        dst[i] = src[i];
    for (size_t i = n; i < capacity; i++)
        dst[i] = '\0';
}

static struct wm_window *find_window(uint32_t id)
{
    if (id == 0)
        return NULL;
    for (int i = 0; i < WM_WINDOWS_PER_PROGRAM; i++)
        if (wm.windows[i].used && wm.windows[i].id == id)
            return &wm.windows[i];
    return NULL;
}

static bool any_window_open(void);

/* Still needed: a window, an icon in the tray, or watching the windows. */
static unsigned choose_open_count(void);

/* Still needed: a window, an icon in the tray, watching the windows, or
 * a chooser request not yet answered (or a Save not yet finished). */
static bool in_use(void)
{
    return any_window_open() || wm.tray != 0 || wm.islands != 0 || wm.media || wm.watching ||
           choose_open_count() > 0;
}

/* The refresh period for a rate in millihertz (0: unknown, 60 Hz). */
static uint64_t period_for(uint32_t mhz)
{
    if (mhz < 20000 || mhz > 500000)
        mhz = 60000;
    return 1000000000000ull / mhz;
}

static bool any_window_open(void)
{
    for (int i = 0; i < WM_WINDOWS_PER_PROGRAM; i++)
        if (wm.windows[i].used)
            return true;
    return false;
}

/* Hand an event to the program (later, from wm_wait_event). When the
 * queue is full, the event least worth keeping goes, the oldest of its
 * rank first (evqueue.h: a pointer move before a click, a click before
 * the person's close or a key's release; a chooser's answer never - it may
 * carry a handle and comes only once, and at most 2 * WM_CHOOSE_OPEN_MAX
 * are ever in the queue). A lost window-list change is made good by a
 * WM_CHANGE_LIST_AGAIN (take_event). */
static void push_event(const struct wm_event *e)
{
    if (wm.count == EVENT_QUEUE) {
        uint8_t ranks[EVENT_QUEUE];
        for (unsigned i = 0; i < wm.count; i++)
            ranks[i] = (uint8_t)wm_event_rank(&wm.queue[(wm.head + i) % EVENT_QUEUE]);
        int drop = wm_event_drop_pick(ranks, wm.count, wm_event_rank(e));
        if (drop < 0) {
            if (e->type == WM_EVENT_WINDOW_LIST && wm.watching)
                wm.list_lost = true;
            return;                     /* the new one is worth least */
        }
        if (wm.queue[(wm.head + (unsigned)drop) % EVENT_QUEUE].type == WM_EVENT_WINDOW_LIST &&
            wm.watching)
            wm.list_lost = true;
        /* Close the gap: the events before it move up one place. */
        for (unsigned i = (unsigned)drop; i > 0; i--)
            wm.queue[(wm.head + i) % EVENT_QUEUE] = wm.queue[(wm.head + i - 1) % EVENT_QUEUE];
        wm.head = (wm.head + 1) % EVENT_QUEUE;
        wm.count--;
    }
    wm.queue[(wm.head + wm.count) % EVENT_QUEUE] = *e;
    wm.count++;
}

static void push_gone(void)
{
    if (wm.gone)
        return;
    wm.gone = true;
    wm.tray = 0;                        /* the tray went with the desktop */
    wm.islands = 0;                     /* and the islands */
    wm.media = false;                   /* and the media session */
    struct wm_event e;
    memset(&e, 0, sizeof e);
    e.type = WM_EVENT_GONE;
    push_event(&e);
}

/* Does shared memory `handle` hold at least `need` bytes? 0, -EMSGSIZE,
 * or shm_size's error (not shared memory). */
static int shm_holds(int handle, uint64_t need)
{
    long have = shm_size(handle);
    if (have < 0)
        return (int)have;
    return (uint64_t)have >= need ? 0 : -EMSGSIZE;
}

int wm_buffer_fits(int handle, int32_t width, int32_t height, uint32_t stride, uint32_t frames)
{
    if (width < 1 || height < 1 || width > WM_WINDOW_MAX_SIDE || height > WM_WINDOW_MAX_SIDE ||
        stride < (uint32_t)width || stride > WM_WINDOW_MAX_SIDE || frames < 1 || frames > 2)
        return -EINVAL;
    return shm_holds(handle, (uint64_t)stride * (uint64_t)height * 4u * frames);
}

/* Map a window buffer the desktop sent us (and close the handle: the
 * mapping keeps the memory alive). NULL if it is unusable. `frames`: 2
 * for a flip window (both frames in the one buffer). The shared memory
 * must really hold what the sizes say: the desktop is trusted (its pid is
 * pinned), but a wrong size from it would have us draw past the mapping
 * (audit 15, r2 F9; WM_EV_SNIP has always checked so). */
static void *map_buffer(int handle, int32_t width, int32_t height, uint32_t stride,
                        uint32_t frames, struct gfx_surface *out)
{
    if (handle < 0)
        return NULL;
    if (wm_buffer_fits(handle, width, height, stride, frames) != 0) {
        handle_close(handle);
        return NULL;
    }
    int err;
    void *address = shm_map(handle, MAP_READ | MAP_WRITE, &err);
    handle_close(handle);
    if (address == NULL)
        return NULL;
    if (!gfx_surface_init(out, (uint32_t *)address, width, height, (int32_t)stride)) {
        memory_unmap(address);
        return NULL;
    }
    return address;
}

/* A WM_FLAG_FLIP window draws into the frame not shown: frame 1 - front
 * of the shared buffer (which holds both, one after the other). */
static void use_back_frame(struct wm_window *w)
{
    const struct gfx_surface *f0 = &w->shared;
    gfx_surface_init(&w->surface, f0->pixels + (size_t)(1 - w->front) * (size_t)f0->stride *
                     (size_t)f0->height, f0->width, f0->height, f0->stride);
}

/* Give window w the private surface for its new shared buffer (see
 * struct wm_window); the old private one, if any, is freed. A flip
 * window draws into the shared buffer itself: frame 0 of a buffer the
 * desktop does not show yet. */
static void use_buffer(struct wm_window *w, const struct gfx_surface *shared)
{
    if (w->private_copy)
        gfx_surface_free(&w->surface);
    w->shared = *shared;
    if (w->flip) {
        w->private_copy = false;
        w->front = 1;
        use_back_frame(w);
        return;
    }
    w->private_copy = gfx_surface_alloc(&w->surface, shared->width, shared->height) == 0;
    if (w->private_copy)
        gfx_blit(&w->surface, 0, 0, shared, gfx_surface_rect(shared));
    else
        w->surface = *shared;
}

/* Copy the parts about to be presented into the shared buffer. */
static void publish(struct wm_window *w)
{
    if (!w->private_copy)
        return;
    struct gfx_rect all = gfx_surface_rect(&w->surface);
    for (uint32_t i = 0; i < w->pending.count; i++) {
        struct gfx_rect r = gfx_rect_intersect(w->pending.rects[i], all);
        if (!gfx_rect_empty(r))
            gfx_blit(&w->shared, r.x, r.y, &w->surface, r);
    }
}

/* --------------------------------------------------------- standalone -- */

/* Put rectangle r of the program's surface on the screen, with the
 * pointer on top. */
static void standalone_show(struct wm_window *w, struct gfx_rect r)
{
    struct gfx_surface *frame = &wm.display.frame;
    r = gfx_rect_intersect(r, gfx_surface_rect(frame));
    if (gfx_rect_empty(r))
        return;
    gfx_blit(frame, r.x, r.y, &w->surface, r);
    gfx_set_clip(frame, r);
    wm_cursor_draw(frame, WM_CURSOR_ARROW, wm.pointer_x, wm.pointer_y);
    gfx_reset_clip(frame);
    gfx_damage_add(&wm.display.damage, r);
}

static int standalone_present(void)
{
    int err = gfx_display_present(&wm.display);
    if (err == -EPIPE)
        push_gone();
    return err;
}

static bool secure_mode;

void wm_set_secure(bool on)
{
    secure_mode = on;
}

static int standalone_start(void)
{
    int err = gfx_display_open_flags(&wm.display, secure_mode ? DISPLAY_OPEN_SECURE : 0);
    if (err < 0)
        return err;
    wm.input = input_open_flags(secure_mode ? INPUT_OPEN_SECURE : 0);
    if (wm.input < 0) {
        err = wm.input;
        gfx_display_close(&wm.display);
        return err;
    }
    struct input_state state;
    if (input_state(&state) == 0) {
        wm.pointer_x = state.x;
        wm.pointer_y = state.y;
    }
    wm.screen_width = wm.display.frame.width;
    wm.screen_height = wm.display.frame.height;
    wm.work_height = wm.screen_height;
    struct display_info info;
    wm.period_ns = period_for(display_info(&info) == 0 ? info.refresh_mhz : 0);
    wm.slots_started = false;
    wm.mode = STANDALONE;
    return 0;
}

static void standalone_stop(void)
{
    handle_close(wm.input);
    wm.input = -1;
    gfx_display_close(&wm.display);
}

/* Read input; turn it into events (and move our pointer). */
static int standalone_poll(uint64_t timeout_ms)
{
    struct input_event events[16];
    long n = input_read(wm.input, events, 16, timeout_ms);
    if (n == -EPIPE) {
        push_gone();
        return 0;
    }
    if (n < 0)
        return (int)n;
    struct wm_window *w = &wm.windows[0];
    for (long i = 0; i < n; i++) {
        struct wm_event e;
        memset(&e, 0, sizeof e);
        e.window = w;
        e.input = events[i];
        if (events[i].type == INPUT_EVENT_POINTER) {
            e.type = WM_EVENT_POINTER;
            if (events[i].x != wm.pointer_x || events[i].y != wm.pointer_y) {
                struct gfx_rect old = wm_cursor_rect(WM_CURSOR_ARROW, wm.pointer_x, wm.pointer_y);
                wm.pointer_x = events[i].x;
                wm.pointer_y = events[i].y;
                if (w->used) {
                    standalone_show(w, old);
                    standalone_show(w, wm_cursor_rect(WM_CURSOR_ARROW, wm.pointer_x,
                                                      wm.pointer_y));
                }
            }
        } else if (events[i].type == INPUT_EVENT_KEY) {
            e.type = WM_EVENT_KEY;
        } else if (events[i].type == INPUT_EVENT_ATTENTION) {
            e.type = WM_EVENT_ATTENTION;
        } else if (events[i].type == INPUT_EVENT_EXPOSE) {
            gfx_damage_all(&wm.display.damage);    /* drawn over: show it all again */
            continue;
        } else {
            continue;
        }
        if (w->used)
            push_event(&e);
    }
    if (w->used && !gfx_damage_empty(&wm.display.damage))
        standalone_present();
    return 0;
}

/*
 * Standalone frame events: the earliest moment the next may be given -
 * now, if this refresh slot has had none, else the next slot's start.
 */
static uint64_t standalone_frame_due(uint64_t now)
{
    if (!wm.slots_started)
        return now;
    uint64_t slot = (now - wm.anchor) / wm.period_ns;
    return slot > wm.last_slot ? now : wm.anchor + (wm.last_slot + 1) * wm.period_ns;
}

/* Give the waiting frame event if it is due; else lower *wait_ms to when
 * it will be. */
static void standalone_frames(uint64_t *wait_ms)
{
    struct wm_window *w = &wm.windows[0];
    if (!w->used || !w->frame_asked)
        return;
    uint64_t now = uptime_ns();
    uint64_t due = standalone_frame_due(now);
    if (due > now) {
        uint64_t ms = (due - now + 999999) / 1000000;
        if (*wait_ms > ms)
            *wait_ms = ms;
        return;
    }
    if (!wm.slots_started) {
        wm.slots_started = true;
        wm.anchor = now;
    }
    wm.last_slot = (now - wm.anchor) / wm.period_ns;
    w->frame_asked = false;
    struct wm_event e;
    memset(&e, 0, sizeof e);
    e.type = WM_EVENT_FRAME;
    e.window = w;
    e.frame.frame = ++wm.frames;
    e.frame.time_ns = now;
    e.frame.period_ns = wm.period_ns;
    e.frame.next_ns = wm.anchor + (wm.last_slot + 1) * wm.period_ns;
    push_event(&e);
}

/* --------------------------------------------------------- on the desktop -- */

/* Send the window's pending damage if the desktop is ready for it. */
static int flush(struct wm_window *w)
{
    if (!w->used || gfx_damage_empty(&w->pending))
        return 0;
    if (w->in_flight && uptime_ms() - w->sent_at < PRESENT_TIMEOUT_MS)
        return 0;                       /* wait for WM_EV_PRESENTED */

    if (w->flip) {
        struct wm_flip f = { { WM_FLIP, w->id }, w->serial, 1 - w->front };
        int err = port_send(wm.server, &f, sizeof f, NO_HANDLE, 0);
        if (err == -EAGAIN)
            return 0;                   /* the desktop is busy: retry soon */
        if (err < 0) {
            push_gone();
            return err;
        }
        w->front = 1 - w->front;        /* shown from the next frame on... */
        use_back_frame(w);              /* ...so draw in the other, later  */
        w->in_flight = true;
        w->sent_at = uptime_ms();
        gfx_damage_clear(&w->pending);
        return 0;
    }

    publish(w);
    struct wm_present p;
    memset(&p, 0, sizeof p);
    p.header.type = WM_PRESENT;
    p.header.window = w->id;
    p.serial = w->serial;
    if (w->pending.count <= WM_PRESENT_RECTS) {
        p.count = w->pending.count;
        for (uint32_t i = 0; i < p.count; i++) {
            struct gfx_rect r = w->pending.rects[i];
            p.rects[i] = (struct wm_rect){ r.x, r.y, r.w, r.h };
        }
    } else {
        /* Too many pieces for one message: send the box around them. */
        struct gfx_rect all = w->pending.rects[0];
        for (uint32_t i = 1; i < w->pending.count; i++)
            all = gfx_rect_union(all, w->pending.rects[i]);
        p.count = 1;
        p.rects[0] = (struct wm_rect){ all.x, all.y, all.w, all.h };
    }
    size_t size = sizeof p - sizeof p.rects + p.count * sizeof p.rects[0];
    int err = port_send(wm.server, &p, size, NO_HANDLE, 0);
    if (err == -EAGAIN)
        return 0;                       /* the desktop is busy: retry soon */
    if (err < 0) {
        push_gone();
        return err;
    }
    w->in_flight = true;
    w->sent_at = uptime_ms();
    gfx_damage_clear(&w->pending);
    return 0;
}

/* The desktop gave a window a new size and buffer. */
static void handle_resize(const struct wm_ev_resize *m, int handle)
{
    struct wm_window *w = find_window(m->header.window);
    if (w == NULL) {
        if (handle >= 0)
            handle_close(handle);
        return;
    }
    struct gfx_surface surface;
    void *buffer = map_buffer(handle, m->width, m->height, m->stride, w->flip ? 2 : 1, &surface);
    if (buffer == NULL)
        return;                 /* keep drawing in the old one; the desktop shows it */
    memory_unmap(w->buffer);
    w->buffer = buffer;
    use_buffer(w, &surface);
    w->serial = m->serial;
    w->in_flight = false;       /* presents of the old buffer don't matter now */
    gfx_damage_init(&w->pending, gfx_surface_rect(&w->surface));

    struct wm_event e;
    memset(&e, 0, sizeof e);
    e.type = WM_EVENT_RESIZE;
    e.window = w;
    e.width = m->width;
    e.height = m->height;
    push_event(&e);
}

/* ---------------------------------------------------- drag and drop -- */

/*
 * The paths of the drags we were shown (WM_EV_DRAG_ENTER), kept for the
 * last DRAG_KEEP drags: a program handles a DROP long before two more
 * drags have come over its windows. Each is checked again here
 * (wm_drag_paths_check) - the desktop is trusted, but the check is cheap
 * and keeps a bug there from reaching every program.
 */
#define DRAG_KEEP 2
static struct drag_paths {
    uint32_t     id;                    /* 0: unused                         */
    char        *data;
    const char **paths;
    size_t       count;
} drags[DRAG_KEEP];
static unsigned drag_next;              /* the slot to reuse next            */

static struct drag_paths *drag_find(uint32_t id)
{
    for (int i = 0; i < DRAG_KEEP; i++)
        if (id != 0 && drags[i].id == id)
            return &drags[i];
    return NULL;
}

/* Fill in the paths of drag `id` (or nothing, if we don't have them). */
static void drag_attach(struct wm_drag_info *d)
{
    struct drag_paths *p = drag_find(d->id);
    d->paths = p != NULL ? p->paths : NULL;
    d->count = p != NULL ? p->count : 0;
}

/* Keep the paths of drag `id`, read from the shared memory the desktop
 * attached (`handle`, closed here). False if they are unusable. */
static bool drag_keep(uint32_t id, int handle, uint32_t bytes, uint32_t count)
{
    if (handle < 0)
        return drag_find(id) != NULL;   /* the same drag again: kept already */
    if (drag_find(id) != NULL || bytes == 0 || bytes > WM_DRAG_SHARED_BYTES_MAX ||
        count == 0 || count > WM_DRAG_SHARED_PATHS_MAX) {
        handle_close(handle);
        return drag_find(id) != NULL;
    }
    /* The memory must hold the `bytes` we are told to copy from it. */
    if (shm_holds(handle, bytes) != 0) {
        handle_close(handle);
        return false;
    }
    int err;
    const void *shared = shm_map(handle, MAP_READ, &err);
    handle_close(handle);
    if (shared == NULL)
        return false;
    char *data = malloc(bytes);
    const char **paths = malloc(count * sizeof *paths);
    bool ok = data != NULL && paths != NULL;
    if (ok) {
        memcpy(data, shared, bytes);    /* our copy: checked, then used */
        ok = wm_drag_paths_check(data, bytes, count, paths) == 0;
    }
    memory_unmap((void *)shared);
    if (!ok) {
        free(data);
        free(paths);
        return false;
    }
    /* Reuse the oldest slot. Events still queued for that drag lose their
     * paths rather than point at freed memory. */
    struct drag_paths *slot = &drags[drag_next];
    drag_next = (drag_next + 1) % DRAG_KEEP;
    if (slot->id != 0)
        for (unsigned i = 0; i < wm.count; i++) {
            struct wm_event *e = &wm.queue[(wm.head + i) % EVENT_QUEUE];
            if (e->type >= WM_EVENT_DRAG_ENTER && e->type <= WM_EVENT_DROP &&
                e->drag.id == slot->id) {
                e->drag.paths = NULL;
                e->drag.count = 0;
            }
        }
    free(slot->data);
    free((void *)slot->paths);
    slot->id = id;
    slot->data = data;
    slot->paths = paths;
    slot->count = count;
    return true;
}

/* Empty the event queue (a connection ended): a chooser's answer still
 * in it gives its handle back here. */
static void clear_queue(void)
{
    for (unsigned i = 0; i < wm.count; i++) {
        struct wm_event *e = &wm.queue[(wm.head + i) % EVENT_QUEUE];
        if (e->type == WM_EVENT_CHOSEN && e->choose.handle >= 0)
            handle_close(e->choose.handle);
    }
    wm.head = wm.count = 0;
}

/*
 * THE CHOOSER (TK5a). `open` lists the requests asked and not yet
 * answered (and Saves answered but not yet finished): the connection
 * stays while any is open. `paths` collects the chosen path's pieces for
 * an answer; four slots, so a path handed to the program stays valid
 * until two more answers have been taken (wm.h).
 */
#define CHOOSE_SLOTS (2 * WM_CHOOSE_OPEN_MAX)
static struct {
    uint32_t request;               /* 0: free                             */
    uint32_t mode;
    bool     saving;                /* a Save answered 0, not yet finished */
} choose_open[CHOOSE_SLOTS];
static struct {
    uint32_t request;               /* 0: free                             */
    uint32_t got;                   /* bytes received (pieces in any order:
                                       the end of the furthest one)        */
    uint64_t age;                   /* when it was last used: the oldest
                                       slot is reused                      */
    char     path[FILE_PATH_MAX];
} choose_paths[CHOOSE_SLOTS];
static uint64_t choose_clock;

static unsigned choose_open_count(void)
{
    unsigned n = 0;
    for (int i = 0; i < CHOOSE_SLOTS; i++)
        n += choose_open[i].request != 0;
    return n;
}

static int choose_find(uint32_t request)
{
    for (int i = 0; i < CHOOSE_SLOTS; i++)
        if (request != 0 && choose_open[i].request == request)
            return i;
    return -1;
}

/* The path slot for an answer still arriving, or the oldest to reuse. */
static int choose_path_slot(uint32_t request, bool make)
{
    int oldest = 0;
    for (int i = 0; i < CHOOSE_SLOTS; i++) {
        if (choose_paths[i].request == request)
            return i;
        if (choose_paths[i].age < choose_paths[oldest].age)
            oldest = i;
    }
    if (!make)
        return -1;
    memset(&choose_paths[oldest], 0, sizeof choose_paths[oldest]);
    choose_paths[oldest].request = request;
    choose_paths[oldest].age = ++choose_clock;
    return oldest;
}

/* A piece of an answer's path (WM_EV_CHOSEN_PATH): only for a request we
 * asked, inside the path, and no bigger than the message. */
static void choose_piece(const uint8_t *data, long size)
{
    const struct wm_path_piece *m = (const struct wm_path_piece *)data;
    if (size < (long)offsetof(struct wm_path_piece, bytes) || choose_find(m->request) < 0)
        return;
    int slot = choose_path_slot(m->request, true);
    if (!wm_path_piece_take(m, (size_t)size, choose_paths[slot].path, &choose_paths[slot].got))
        choose_paths[slot].got = FILE_PATH_MAX;     /* spoilt: the answer is -EPROTO */
}

/* WM_EV_CHOSEN into WM_EVENT_CHOSEN: the path must have come whole (an
 * absolute path, no '\0' inside), or the answer is -EPROTO and the
 * handle goes back. True if the handle was taken. */
static bool choose_answer(const uint8_t *data, long size, int handle, struct wm_event *e)
{
    const struct wm_ev_chosen *m = (const struct wm_ev_chosen *)data;
    int open = size >= (long)sizeof *m ? choose_find(m->request) : -1;
    if (open < 0)
        return false;                   /* not ours (or cut short): ignore */
    e->type = WM_EVENT_CHOSEN;
    e->window = NULL;
    e->choose = (struct wm_choose_info){ .request = m->request, .status = m->status,
                                         .mode = choose_open[open].mode, .handle = -1,
                                         .path = "" };
    bool root = choose_open[open].mode == WM_CHOOSE_ROOT;
    if (root) {
        /* Root work: a status, never a path or a handle (protocol.h). */
        if (e->choose.status > 0 || handle >= 0 || m->path_length != 0)
            e->choose.status = -EPROTO;
        choose_open[open].request = 0;
        return false;                   /* a handle sent with it is closed */
    }
    if (e->choose.status > 0 || (e->choose.status == 0 && handle < 0))
        e->choose.status = -EPROTO;
    int slot = choose_path_slot(m->request, false);
    if (e->choose.status == 0) {
        if (slot < 0 ||
            !wm_path_piece_whole(choose_paths[slot].path, choose_paths[slot].got, m->path_length))
            e->choose.status = -EPROTO;
    }
    bool taken = false;
    if (e->choose.status == 0) {
        e->choose.handle = handle;
        e->choose.path = choose_paths[slot].path;
        choose_paths[slot].request = 0;     /* kept, as delivered, until reused */
        choose_paths[slot].age = ++choose_clock;
        taken = true;
    } else if (slot >= 0) {
        choose_paths[slot].request = 0;
    }
    /* Answered: open no longer - unless a Save now waits to be finished. */
    if (e->choose.status == 0 && choose_open[open].mode == WM_CHOOSE_SAVE)
        choose_open[open].saving = true;
    else
        choose_open[open].request = 0;
    return taken;
}

/* One message from the desktop. */
static void dispatch(const uint8_t *data, long size, const struct port_message_info *info)
{
    int handle = info->handle;
    const struct wm_header *h = (const struct wm_header *)data;
    bool handle_used = false;

    if (info->sender_pid != wm.desktop_pid || size < (long)sizeof *h)
        goto done;                      /* not from the desktop: ignore */

    struct wm_window *w = find_window(h->window);
    struct wm_event e;
    memset(&e, 0, sizeof e);
    e.window = w;

    switch (h->type) {
    case WM_EV_INPUT:
        if (w == NULL || size < (long)sizeof(struct wm_ev_input))
            break;
        e.input = ((const struct wm_ev_input *)data)->event;
        /* The origin since December 2026: a key the on-screen keyboard
         * typed (protocol.h); an older desktop's message is the device's. */
        e.input_origin = size >= (long)sizeof(struct wm_ev_input_from)
                       ? ((const struct wm_ev_input_from *)data)->origin
                       : WM_INPUT_FROM_DEVICE;
        if (e.input.type == INPUT_EVENT_KEY)
            e.type = WM_EVENT_KEY;
        else if (e.input.type == INPUT_EVENT_POINTER)
            e.type = WM_EVENT_POINTER;
        else
            break;
        push_event(&e);
        break;
    case WM_EV_FOCUS:
    case WM_EV_VISIBLE:
        if (w == NULL || size < (long)sizeof(struct wm_ev_state))
            break;
        e.type = h->type == WM_EV_FOCUS ? WM_EVENT_FOCUS : WM_EVENT_VISIBLE;
        e.on = ((const struct wm_ev_state *)data)->on != 0;
        push_event(&e);
        break;
    case WM_EV_CLOSE:
        if (w == NULL)
            break;
        e.type = WM_EVENT_CLOSE;
        push_event(&e);
        break;
    case WM_EV_RESIZE:
        if (size < (long)sizeof(struct wm_ev_resize))
            break;
        handle_resize((const struct wm_ev_resize *)data, handle);
        handle_used = true;
        break;
    case WM_EV_TRAY: {
        const struct wm_ev_tray *t = (const struct wm_ev_tray *)data;
        if (size < (long)sizeof *t || t->id >= WM_TRAY_PER_PROGRAM ||
            !(wm.tray & (1u << t->id)))
            break;
        e.type = WM_EVENT_TRAY;
        e.window = NULL;
        e.tray_id = t->id;
        e.button = t->button;
        push_event(&e);
        break;
    }
    case WM_EV_ISLAND: {
        /* Only for an island we set (a desktop is trusted, but a stray
         * event must not name an id we never had); the values in range. */
        const struct wm_ev_island *t = (const struct wm_ev_island *)data;
        if (size < (long)sizeof *t || t->id >= WM_ISLANDS_PER_PROGRAM ||
            t->what < WM_ISLAND_EV_BUTTON || t->what > WM_ISLAND_EV_REFUSED ||
            (t->what == WM_ISLAND_EV_BUTTON && t->button >= WM_ISLAND_BUTTONS))
            break;
        /* About this island's life only: an event about an earlier one of
         * the same id (a CLOSED crossing our new SET) must not end it */
        if (t->generation != wm.island_gen[t->id])
            break;
        if (!(wm.islands & (1u << t->id)) && t->what != WM_ISLAND_EV_REFUSED)
            break;
        e.type = WM_EVENT_ISLAND;
        e.window = NULL;
        e.island.id = t->id;
        e.island.what = t->what;
        e.island.button = t->what == WM_ISLAND_EV_BUTTON ? t->button : 0;
        e.island.error = t->what == WM_ISLAND_EV_REFUSED ? t->error : 0;
        e.island.rule = t->what == WM_ISLAND_EV_REFUSED && t->rule <= WM_ISLAND_RULE_LAST
                            ? t->rule : 0;
        /* Its end frees the id: a new set is a new notification. A refused
         * first set leaves nothing either. */
        if (t->what == WM_ISLAND_EV_CLOSED || t->what == WM_ISLAND_EV_ENDED ||
            t->what == WM_ISLAND_EV_REFUSED)
            wm.islands &= ~(1u << t->id);
        push_event(&e);
        break;
    }
    case WM_EV_MEDIA: {
        /* Only while we have a session (a refusal also after: it ended
         * it), and only what we may be asked. */
        const struct wm_ev_media *t = (const struct wm_ev_media *)data;
        if (size < (long)sizeof *t || t->what < WM_MEDIA_EV_PLAY_PAUSE ||
            t->what > WM_MEDIA_EV_REFUSED || (!wm.media && t->what != WM_MEDIA_EV_REFUSED))
            break;
        e.type = WM_EVENT_MEDIA;
        e.window = NULL;
        bool refused = t->what == WM_MEDIA_EV_REFUSED;
        e.media.what = t->what;
        e.media.origin = refused ? 0 : t->origin;
        e.media.position_ms = t->what == WM_MEDIA_EV_SEEK ? t->position_ms : 0;
        e.media.error = refused ? t->error : 0;
        e.media.rule = refused && t->rule <= WM_MEDIA_RULE_LAST ? t->rule : 0;
        if (refused && (t->rule == WM_MEDIA_RULE_LIMIT || t->rule == WM_MEDIA_RULE_UNNAMED ||
                        t->rule == WM_MEDIA_RULE_SWITCHED_OFF || t->rule == WM_MEDIA_RULE_RATE)) {
            wm.media = false;           /* no session was made (or it was ended) */
            memset(&wm.media_sent, 0, sizeof wm.media_sent);
        }
        push_event(&e);
        break;
    }
    case WM_EV_TRAY_MENU: {
        const struct wm_ev_tray_menu *t = (const struct wm_ev_tray_menu *)data;
        if (size < (long)sizeof *t || t->id >= WM_TRAY_PER_PROGRAM ||
            !(wm.tray & (1u << t->id)) || t->item >= WM_TRAY_MENU_ITEMS)
            break;
        e.type = WM_EVENT_TRAY_MENU;
        e.window = NULL;
        e.tray_id = t->id;
        e.item = t->item;
        push_event(&e);
        break;
    }
    case WM_EV_DRAG_ENTER:
    case WM_EV_DRAG_OVER:
    case WM_EV_DRAG_LEAVE:
    case WM_EV_DROP: {
        const struct wm_ev_drag *m = (const struct wm_ev_drag *)data;
        if (w == NULL || size < (long)sizeof *m || m->drag == 0)
            break;
        if (h->type == WM_EV_DRAG_ENTER) {
            handle_used = true;         /* drag_keep closes it */
            if (!drag_keep(m->drag, handle, m->bytes, m->count))
                break;                  /* unusable: as if it never came */
        }
        e.type = h->type == WM_EV_DRAG_ENTER ? WM_EVENT_DRAG_ENTER
               : h->type == WM_EV_DRAG_OVER  ? WM_EVENT_DRAG_OVER
               : h->type == WM_EV_DRAG_LEAVE ? WM_EVENT_DRAG_LEAVE : WM_EVENT_DROP;
        e.drag.id = m->drag;
        e.drag.x = m->x;
        e.drag.y = m->y;
        e.drag.modifiers = m->modifiers;
        e.drag.actions = m->actions & (WM_DRAG_COPY | WM_DRAG_MOVE);
        e.drag.action = m->action & (WM_DRAG_COPY | WM_DRAG_MOVE);
        drag_attach(&e.drag);
        push_event(&e);
        break;
    }
    case WM_EV_DRAG_DONE: {
        const struct wm_ev_drag_done *m = (const struct wm_ev_drag_done *)data;
        if (w == NULL || size < (long)sizeof *m)
            break;
        e.type = WM_EVENT_DRAG_DONE;
        e.drag.id = m->drag;
        e.drag.result = m->result;
        e.drag.action = m->action & (WM_DRAG_COPY | WM_DRAG_MOVE);
        push_event(&e);
        break;
    }
    case WM_EV_MENUBAR: {
        const struct wm_ev_menubar *m = (const struct wm_ev_menubar *)data;
        if (w == NULL || size < (long)sizeof *m || m->count > WM_MENUBAR_MAX)
            break;
        memset(&w->menubar_in, 0, sizeof w->menubar_in);
        w->menubar_in.count = m->count;
        w->menubar_in.index = -1;
        w->menubar_in.top = m->count > 0 && m->top > 0 ? m->top : 0;
        for (uint32_t i = 0; i < m->count; i++)
            w->menubar_in.x[i] = m->x[i];
        e.type = WM_EVENT_MENUBAR;
        e.menubar = w->menubar_in;
        push_event(&e);
        break;
    }
    case WM_EV_MENU_OPEN: {
        const struct wm_ev_menu_open *m = (const struct wm_ev_menu_open *)data;
        if (w == NULL || size < (long)sizeof *m || m->index < -1 ||
            m->index >= (int32_t)w->menubar_in.count)
            break;                      /* out of the look, or no such title */
        e.type = WM_EVENT_MENU_OPEN;
        e.menubar = w->menubar_in;
        e.menubar.index = m->index;
        push_event(&e);
        break;
    }
    case WM_EV_SUMMON:
        if (size < (long)sizeof(struct wm_ev_summon))
            break;
        e.type = WM_EVENT_SUMMON;
        e.window = NULL;
        push_event(&e);
        break;
    case WM_EV_PRESENTED:
        if (w != NULL) {
            w->in_flight = false;
            flush(w);                   /* anything new since? send it now */
        }
        break;
    case WM_EV_FRAME: {
        const struct wm_ev_frame *f = (const struct wm_ev_frame *)data;
        if (w == NULL || size < (long)sizeof *f || !w->frame_asked)
            break;
        w->frame_asked = false;
        e.type = WM_EVENT_FRAME;
        e.frame.frame = f->frame;
        e.frame.time_ns = f->time_ns;
        e.frame.period_ns = f->period_ns;
        e.frame.next_ns = f->next_ns;
        push_event(&e);
        break;
    }
    case WM_EV_SETTINGS: {
        /* Kept here first, so a program that lost the event in a full
         * queue still finds the new choices (wm_system_choices). */
        const struct wm_ev_settings *m = (const struct wm_ev_settings *)data;
        if (size < (long)sizeof *m || !system_choices_valid(&m->choices) ||
            m->choices.serial == wm.choices.serial)
            break;
        wm.choices = m->choices;
        e.type = WM_EVENT_SETTINGS;
        e.window = NULL;
        push_event(&e);
        break;
    }
    case WM_EV_CHOSEN_PATH:
        choose_piece(data, size);
        break;
    case WM_EV_CHOSEN:
        handle_used = choose_answer(data, size, handle, &e);
        if (e.type == WM_EVENT_CHOSEN)
            push_event(&e);
        break;
    case WM_EV_SAVED: {
        const struct wm_ev_saved *m = (const struct wm_ev_saved *)data;
        int open = size >= (long)sizeof *m ? choose_find(m->request) : -1;
        if (open < 0 || !choose_open[open].saving)
            break;
        choose_open[open].request = 0;
        e.type = WM_EVENT_SAVED;
        e.window = NULL;
        e.choose = (struct wm_choose_info){ .request = m->request, .status = m->status,
                                            .mode = WM_CHOOSE_SAVE, .handle = -1, .path = "" };
        if (e.choose.status > 0)
            e.choose.status = -EPROTO;
        push_event(&e);
        break;
    }
    case WM_EV_KEY_TARGET: {
        /* The on-screen keyboard's answer (protocol.h): where its keys go,
         * or why not. Only for one of our windows; texts made safe. */
        const struct wm_ev_key_target *m = (const struct wm_ev_key_target *)data;
        if (w == NULL || size < (long)sizeof *m)
            break;
        e.type = WM_EVENT_KEY_TARGET;
        e.keys.reason = m->reason < WM_KEYS_REASON_COUNT ? m->reason : WM_KEYS_NOT_KEYBOARD;
        e.keys.modifiers = m->modifiers;
        e.keys.refused_key = m->refused_key < KEY_COUNT ? m->refused_key : 0;
        e.keys.dock_height = m->dock_height > 0 ? m->dock_height : 0;
        copy_text(e.keys.title, m->title, sizeof e.keys.title);
        copy_text(e.keys.text, m->text, sizeof e.keys.text);
        push_event(&e);
        break;
    }
    case WM_EV_MAGNIFIER: {
        /* The Magnifier's answer (protocol.h): the lens as shown, or why
         * not. Not about a window; texts made safe, values held. */
        const struct wm_ev_magnifier *m = (const struct wm_ev_magnifier *)data;
        if (size < (long)sizeof *m)
            break;
        e.type = WM_EVENT_MAGNIFIER;
        e.window = NULL;
        e.magnifier.on = m->on != 0;
        e.magnifier.reason = m->reason < WM_MAG_REASON_COUNT || m->reason == WM_MAG_PERSON_KEYS
                                 ? m->reason : WM_MAG_NOT_MAGNIFIER;
        e.magnifier.width = m->width;
        e.magnifier.height = m->height;
        e.magnifier.zoom_pct = m->zoom_pct;
        copy_text(e.magnifier.text, m->text, sizeof e.magnifier.text);
        push_event(&e);
        break;
    }
    case WM_EV_SNIP: {
        /* Snip's answer (protocol.h, SNIP). The pixels are used only
         * after the kernel said the memory holds them all; the previous
         * snip's mapping goes (one kept, so a lost event leaks nothing). */
        const struct wm_ev_snip *m = (const struct wm_ev_snip *)data;
        if (size < (long)sizeof *m)
            break;
        e.type = WM_EVENT_SNIP;
        e.window = NULL;
        e.snip.result = m->result < WM_SNIP_RESULT_COUNT ? m->result : WM_SNIP_NOT_SNIP;
        e.snip.mode = m->mode < WM_SNIP_MODE_COUNT ? m->mode : WM_SNIP_RECTANGLE;
        copy_text(e.snip.text, m->text, sizeof e.snip.text);
        if (e.snip.result == WM_SNIP_OK) {
            wm_snip_release();
            void *pixels = NULL;
            if (handle >= 0 && m->width >= 1 && m->width <= WM_SNIP_SIDE_MAX &&
                m->height >= 1 && m->height <= WM_SNIP_SIDE_MAX) {
                uint64_t bytes = (uint64_t)m->width * (uint64_t)m->height * 4u;
                long have = shm_size(handle);
                int err;
                if (have > 0 && (uint64_t)have >= bytes)
                    pixels = shm_map(handle, MAP_READ, &err);
            }
            if (pixels == NULL) {
                e.snip.result = WM_SNIP_NO_MEMORY;  /* unusable: as none taken */
                copy_text(e.snip.text, "the picture couldn't be read", sizeof e.snip.text);
            } else {
                wm.snip_map = pixels;
                e.snip.pixels = pixels;
                e.snip.width = m->width;
                e.snip.height = m->height;
            }
        }
        push_event(&e);
        break;
    }
    case WM_EV_WINDOW_LIST_OVERFLOW:
        /* The desktop lost change events for us: the program lists the
         * windows again (take_event hands it WM_CHANGE_LIST_AGAIN). */
        if (wm.watching && size >= (long)sizeof(struct wm_ev_window_list_overflow))
            wm.list_lost = true;
        break;
    case WM_EV_WINDOW_CHANGED: {
        const struct wm_ev_window *m = (const struct wm_ev_window *)data;
        if (!wm.watching || size < (long)sizeof *m)
            break;
        e.type = WM_EVENT_WINDOW_LIST;
        e.window = NULL;
        e.change = m->change;
        e.entry = m->entry;
        e.entry.title[WM_TITLE_MAX - 1] = '\0';
        e.entry.program[WM_PROGRAM_MAX - 1] = '\0';
        e.entry.app[WM_APP_NAME_MAX - 1] = '\0';
        e.entry.icon[WM_ICON_MAX - 1] = '\0';
        push_event(&e);
        break;
    }
    case WM_EV_CREATED:
        /* A window nobody waits for: its WM_CREATE timed out here (a busy
         * desktop answered late), or it was never ours to use. The desktop
         * made it all the same - shown blank, counted against our windows
         * and our pixels - so it is closed at once rather than left
         * orphaned until we end (audit 15). Its buffer goes below. */
        if (w == NULL && h->window != 0) {
            struct wm_header d = { WM_DESTROY, h->window };
            (void)port_send(wm.server, &d, sizeof d, NO_HANDLE, 0);
        }
        break;
    default:
        break;                          /* unknown or unexpected: ignore */
    }
done:
    if (!handle_used && handle >= 0)
        handle_close(handle);           /* nothing we wanted: don't leak it */
}

/* Receive and dispatch every waiting message (0) or -EPIPE. */
static int drain_messages(void)
{
    for (;;) {
        uint8_t data[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long n = port_receive(wm.events, data, sizeof data, &info, 0);
        if (n == -ETIMEDOUT)
            return 0;
        if (n < 0)
            return (int)n;
        dispatch(data, n, &info);
    }
}

/* Wait for the next message for up to timeout_ms (it may be one we look
 * for: the caller checks). 1 = a message, 0 = timeout, < 0 error. */
static long receive_one(uint8_t *data, struct port_message_info *info, uint64_t timeout_ms)
{
    long n = port_receive(wm.events, data, PORT_MESSAGE_MAX, info, timeout_ms);
    if (n == -ETIMEDOUT)
        return 0;
    return n < 0 ? n : 1;
}

static void disconnect(void)
{
    if (wm.server >= 0)
        handle_close(wm.server);
    if (wm.events >= 0)
        handle_close(wm.events);
    wm.server = wm.events = -1;
    /* Nobody is left to answer an open request or finish a save (the
     * desktop abandons a save whose program goes; here the desktop is the
     * one that went). */
    memset(choose_open, 0, sizeof choose_open);
}

/*
 * The person's choices (K481) follow the welcome at once: the desktop
 * sends WM_EV_SETTINGS straight after it, before anything else. Waiting
 * for it here means the first window is drawn their way. A desktop that
 * sends none (or bad ones) leaves the defaults; the wait is short, as
 * the message is already on its way.
 */
static void receive_choices(uint64_t deadline)
{
    uint64_t now = uptime_ms(), until = now + SETTINGS_WAIT_MS;
    if (until > deadline)
        until = deadline;
    while (now < until) {
        uint8_t data[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long got = receive_one(data, &info, until - now);
        if (got <= 0)
            return;
        if (info.handle >= 0)
            handle_close(info.handle);
        const struct wm_ev_settings *m = (const struct wm_ev_settings *)data;
        if (info.sender_pid == wm.desktop_pid && info.size >= sizeof *m &&
            m->header.type == WM_EV_SETTINGS) {
            if (system_choices_valid(&m->choices))
                wm.choices = m->choices;
            return;
        }
        now = uptime_ms();
    }
}

static int connect_to_desktop(int server)
{
    wm.server = server;
    wm.events = port_create();
    if (wm.events < 0) {
        int err = wm.events;
        disconnect();
        return err;
    }
    struct wm_hello hello = { { WM_HELLO, 0 }, WM_PROTOCOL_VERSION, 0 };
    int err = port_send(wm.server, &hello, sizeof hello, wm.events, RIGHT_SEND);
    if (err < 0) {
        disconnect();
        return err;
    }
    uint64_t deadline = uptime_ms() + ANSWER_TIMEOUT_MS;
    for (;;) {
        uint64_t now = uptime_ms();
        if (now >= deadline) {
            disconnect();
            return -ETIMEDOUT;
        }
        uint8_t data[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long got = receive_one(data, &info, deadline - now);
        if (got < 0) {
            disconnect();
            return (int)got;
        }
        if (got == 0)
            continue;
        if (info.handle >= 0)
            handle_close(info.handle);
        /* Refused (protocol.h, WM_HELLO): the desktop says why at once -
         * its table is full, or this program has as many connections as
         * one may. Only the desktop holds our new port's handle. */
        const struct wm_ev_failed *no = (const struct wm_ev_failed *)data;
        if (info.size >= sizeof *no && no->header.type == WM_EV_FAILED && no->request == 0) {
            disconnect();
            return no->error < 0 ? no->error : -EIO;
        }
        const struct wm_ev_welcome *w = (const struct wm_ev_welcome *)data;
        if (info.size < sizeof *w || w->header.type != WM_EV_WELCOME)
            continue;
        if (w->version != WM_PROTOCOL_VERSION || w->screen_width < 1 ||
            w->screen_height < 1 || w->work_height < 1 || w->work_height > w->screen_height) {
            disconnect();
            return -EPROTO;
        }
        wm.desktop_pid = info.sender_pid;
        wm.period_ns = period_for(w->refresh_mhz);
        system_choices_defaults(&wm.choices);
        receive_choices(deadline);
        wm.screen_width = w->screen_width;
        wm.screen_height = w->screen_height;
        wm.work_height = w->work_height;
        wm.mode = ON_DESKTOP;
        return 0;
    }
}

/* Connect to the desktop, or go standalone if there is none. */
static int start(void)
{
    wm.gone = false;
    clear_queue();
    if (secure_mode)
        return standalone_start();
    int server = port_lookup(WM_PORT_NAME);
    if (server == -ENOENT)
        return standalone_start();
    if (server < 0)
        return server;
    return connect_to_desktop(server);
}

int wm_connect(void)
{
    if (wm.mode == NOT_CONNECTED) {
        int err = start();
        if (err < 0)
            return err;
    }
    return wm.gone ? -EPIPE : 0;
}

/* Ask the desktop for a window and wait for the answer. Other events
 * arriving meanwhile are kept for the program. */
static int create_on_desktop(struct wm_window *w, const char *title, int32_t width,
                             int32_t height, uint32_t flags, const char *icon)
{
    struct wm_create c;
    memset(&c, 0, sizeof c);
    c.header.type = WM_CREATE;
    c.request = ++wm.next_request;
    c.width = width;
    c.height = height;
    c.flags = flags;
    copy_text(c.title, title, sizeof c.title);
    copy_text(c.icon, icon, sizeof c.icon);
    int err = port_send(wm.server, &c, sizeof c, NO_HANDLE, 0);
    if (err < 0)
        return err;

    uint64_t deadline = uptime_ms() + ANSWER_TIMEOUT_MS;
    for (;;) {
        uint64_t now = uptime_ms();
        if (now >= deadline)
            return -ETIMEDOUT;
        uint8_t data[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long got = receive_one(data, &info, deadline - now);
        if (got < 0)
            return (int)got;
        if (got == 0)
            continue;
        const struct wm_header *h = (const struct wm_header *)data;
        bool ours = info.sender_pid == wm.desktop_pid && info.size >= sizeof *h;
        if (ours && h->type == WM_EV_CREATED && info.size >= sizeof(struct wm_ev_created) &&
            ((const struct wm_ev_created *)data)->request == c.request) {
            const struct wm_ev_created *m = (const struct wm_ev_created *)data;
            struct gfx_surface shared;
            w->buffer = map_buffer(info.handle, m->width, m->height, m->stride,
                                   (flags & WM_FLAG_FLIP) ? 2 : 1, &shared);
            if (w->buffer != NULL) {
                w->private_copy = false;
                w->flip = (flags & WM_FLAG_FLIP) != 0;
                use_buffer(w, &shared);
                if (w->flip) {
                    w->front = 0;       /* the desktop shows frame 0 of it */
                    use_back_frame(w);
                }
            }
            if (w->buffer == NULL) {
                /* The desktop has the window; tell it we can't use it. */
                struct wm_header d = { WM_DESTROY, m->header.window };
                port_send(wm.server, &d, sizeof d, NO_HANDLE, 0);
                return -ENOMEM;
            }
            w->id = m->header.window;
            w->serial = m->serial;
            return 0;
        }
        if (ours && h->type == WM_EV_FAILED && info.size >= sizeof(struct wm_ev_failed) &&
            ((const struct wm_ev_failed *)data)->request == c.request) {
            if (info.handle >= 0)
                handle_close(info.handle);
            int error = ((const struct wm_ev_failed *)data)->error;
            return error < 0 ? error : -EIO;
        }
        dispatch(data, (long)info.size, &info);     /* someone else's event */
    }
}

/* --------------------------------------------------------- the API -- */

struct wm_window *wm_window_open(const char *title, int32_t width, int32_t height,
                                 uint32_t flags, const char *icon, int *error)
{
    int dummy;
    if (error == NULL)
        error = &dummy;
    if (width < 1 || height < 1 || width > WM_WINDOW_MAX_SIDE || height > WM_WINDOW_MAX_SIDE) {
        *error = -EINVAL;
        return NULL;
    }
    if (wm.mode == NOT_CONNECTED) {
        int err = start();
        if (err < 0) {
            *error = err;
            return NULL;
        }
    }
    if (wm.gone) {
        *error = -EPIPE;
        return NULL;
    }

    struct wm_window *w = NULL;
    for (int i = 0; i < WM_WINDOWS_PER_PROGRAM && w == NULL; i++)
        if (!wm.windows[i].used)
            w = &wm.windows[i];
    if (w == NULL || (wm.mode == STANDALONE && w != &wm.windows[0])) {
        *error = wm.mode == STANDALONE ? -EBUSY : -EMFILE;
        return NULL;
    }
    memset(w, 0, sizeof *w);

    if (wm.mode == STANDALONE) {
        int err = gfx_surface_alloc(&w->surface, wm.screen_width, wm.screen_height);
        if (err < 0) {
            *error = err;
            if (!any_window_open()) {
                standalone_stop();
                wm.mode = NOT_CONNECTED;
            }
            return NULL;
        }
        gfx_clear(&w->surface, gfx_rgb(0, 0, 0));
        w->used = true;
        gfx_damage_init(&w->pending, gfx_surface_rect(&w->surface));
        /* Standalone, the window always has the focus. */
        struct wm_event e;
        memset(&e, 0, sizeof e);
        e.type = WM_EVENT_FOCUS;
        e.window = w;
        e.on = true;
        push_event(&e);
        return w;
    }

    int err = create_on_desktop(w, title, width, height, flags, icon);
    if (err < 0) {
        *error = err;
        if (!in_use()) {
            disconnect();
            wm.mode = NOT_CONNECTED;
        }
        return NULL;
    }
    w->used = true;
    gfx_damage_init(&w->pending, gfx_surface_rect(&w->surface));
    return w;
}

void wm_window_close(struct wm_window *w)
{
    if (w == NULL || !w->used)
        return;
    if (wm.mode == STANDALONE) {
        gfx_surface_free(&w->surface);
    } else {
        struct wm_header d = { WM_DESTROY, w->id };
        port_send(wm.server, &d, sizeof d, NO_HANDLE, 0);
        if (w->private_copy)
            gfx_surface_free(&w->surface);
        w->private_copy = false;
        memory_unmap(w->buffer);
    }
    /* Forget its queued events: their window pointer would dangle. */
    unsigned kept = 0;
    for (unsigned i = 0; i < wm.count; i++) {
        struct wm_event e = wm.queue[(wm.head + i) % EVENT_QUEUE];
        if (e.window != w)
            wm.queue[(wm.head + kept++) % EVENT_QUEUE] = e;
    }
    wm.count = kept;
    memset(w, 0, sizeof *w);

    if (!in_use()) {
        if (wm.mode == STANDALONE)
            standalone_stop();
        else if (wm.mode == ON_DESKTOP)
            disconnect();
        wm.mode = NOT_CONNECTED;
        clear_queue();
    }
}

uint32_t wm_window_id(struct wm_window *w)
{
    return w != NULL && w->used ? w->id : 0;
}

struct gfx_surface *wm_window_surface(struct wm_window *w)
{
    return &w->surface;
}

bool wm_window_ready(struct wm_window *w)
{
    if (w == NULL || !w->used || !w->flip || wm.mode != ON_DESKTOP)
        return true;
    if (!gfx_damage_empty(&w->pending))
        return false;                   /* a flip still to be sent */
    return !w->in_flight || uptime_ms() - w->sent_at >= PRESENT_TIMEOUT_MS;
}

int wm_window_present(struct wm_window *w, const struct gfx_rect *rects, size_t count)
{
    if (w == NULL || !w->used)
        return -EINVAL;
    if (wm.gone)
        return -EPIPE;
    if (w->flip && wm.mode == ON_DESKTOP) {
        if (!wm_window_ready(w))
            return -EBUSY;              /* the last frame isn't shown yet */
        gfx_damage_all(&w->pending);    /* (a flip shows all of it) */
        return flush(w);
    }
    struct gfx_rect all = gfx_surface_rect(&w->surface);
    if (wm.mode == STANDALONE) {
        if (rects == NULL || count == 0)
            standalone_show(w, all);
        for (size_t i = 0; rects != NULL && i < count; i++)
            standalone_show(w, gfx_rect_intersect(rects[i], all));
        return standalone_present();
    }
    if (rects == NULL || count == 0)
        gfx_damage_all(&w->pending);
    for (size_t i = 0; rects != NULL && i < count; i++)
        gfx_damage_add(&w->pending, rects[i]);
    return flush(w);
}

static int send_title(struct wm_window *w, const char *title)
{
    struct wm_set_title t;
    memset(&t, 0, sizeof t);
    t.header.type = WM_SET_TITLE;
    t.header.window = w->id;
    copy_text(t.title, title, sizeof t.title);
    return port_send(wm.server, &t, sizeof t, NO_HANDLE, 0);
}

int wm_window_set_title(struct wm_window *w, const char *title)
{
    if (w == NULL || !w->used)
        return -EINVAL;
    if (wm.mode != ON_DESKTOP)
        return 0;                       /* no title bar to show it in */
    int err = send_title(w, title);
    w->title_pending = err == -EAGAIN;  /* the desktop is busy: kept, sent later */
    if (w->title_pending)
        copy_text(w->title_wanted, title, sizeof w->title_wanted);
    return err == -EAGAIN ? 0 : err;
}

int wm_window_set_menubar(struct wm_window *w, const struct wm_menu_title *titles,
                          uint32_t count)
{
    if (w == NULL || !w->used || count > WM_MENUBAR_MAX || (count > 0 && titles == NULL))
        return -EINVAL;
    if (wm.mode != ON_DESKTOP)
        return 0;                       /* no panel to show it in */
    struct wm_menubar m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_MENUBAR;
    m.header.window = w->id;
    m.count = count;
    for (uint32_t i = 0; i < count; i++) {
        copy_text(m.titles[i].text, titles[i].text, sizeof m.titles[i].text);
        m.titles[i].flags = titles[i].flags & WM_MENU_FLAGS_KNOWN;
        size_t len = strlen(m.titles[i].text);
        m.titles[i].access_at = titles[i].access_at < len ? titles[i].access_at
                                                          : WM_MENU_NO_ACCESS;
    }
    if (w->menubar_sent && memcmp(&m, &w->menubar, sizeof m) == 0)
        return 0;                       /* nothing new: no message */
    int err = port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
    if (err == -EAGAIN)
        return 0;                       /* a full queue: sent again next change */
    if (err < 0)
        return err;
    w->menubar = m;
    w->menubar_sent = true;
    return 0;
}

int wm_window_set_fullscreen(struct wm_window *w, bool on)
{
    if (w == NULL || !w->used)
        return -EINVAL;
    if (wm.mode != ON_DESKTOP)
        return 0;                       /* the window is the screen already */
    struct wm_fullscreen f;
    memset(&f, 0, sizeof f);
    f.header.type = WM_FULLSCREEN;
    f.header.window = w->id;
    f.on = on ? 1 : 0;
    return port_send(wm.server, &f, sizeof f, NO_HANDLE, 0);
}

int wm_window_set_size(struct wm_window *w, int32_t width, int32_t height)
{
    if (w == NULL || !w->used || width < WM_WINDOW_MIN_SIDE || height < WM_WINDOW_MIN_SIDE ||
        width > WM_WINDOW_MAX_SIDE || height > WM_WINDOW_MAX_SIDE)
        return -EINVAL;
    if (wm.mode != ON_DESKTOP)
        return 0;                       /* the window is the screen */
    struct wm_set_size m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_SET_SIZE;
    m.header.window = w->id;
    m.width = width;
    m.height = height;
    return port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
}

int wm_notify(const char *title, const char *body, const char *icon)
{
    struct wm_notify n;
    memset(&n, 0, sizeof n);
    n.header.type = WM_NOTIFY;
    copy_text(n.title, title != NULL ? title : "", sizeof n.title);
    copy_text(n.body, body != NULL ? body : "", sizeof n.body);
    copy_text(n.icon, icon != NULL ? icon : "", sizeof n.icon);
    /* Connected: the line we have. Otherwise a one-off message to the
     * desktop's port - no hello needed for this. With it, a port for the
     * desktop's word that we were named (protocol.h, WM_NOTIFY): a
     * program that ends right after this is still named, not refused. */
    int server = wm.mode == ON_DESKTOP ? wm.server : port_lookup(WM_PORT_NAME);
    if (server < 0)
        return server;
    int answer = port_create();
    int err = answer < 0 ? answer
            : port_send(server, &n, sizeof n, answer, RIGHT_SEND | RIGHT_TRANSFER);
    if (server != wm.server)
        handle_close(server);
    if (answer < 0)
        return err;
    if (err == 0) {
        /* The word, or the time-out (an older desktop never answers):
         * the notification was sent either way. */
        uint64_t deadline = uptime_ms() + WM_NOTIFY_ANSWER_MS;
        struct wm_header done;
        struct port_message_info info;
        for (;;) {
            uint64_t now = uptime_ms();
            long got = port_receive(answer, &done, sizeof done, &info,
                                    now < deadline ? deadline - now : 0);
            if (got >= 0 && info.handle >= 0)
                handle_close(info.handle);
            if (got != -EINTR || now >= deadline)
                break;
        }
    }
    handle_close(answer);
    return err;
}

/* Make sure we are connected to the desktop, without opening a window
 * (the tray, the window list): never standalone. 0, -ENOENT (no
 * desktop), -EPIPE (it went away). */
static int connect_only(void)
{
    if (wm.mode == STANDALONE)
        return -ENOENT;                 /* the whole screen is ours */
    if (wm.mode == NOT_CONNECTED) {
        wm.gone = false;
        clear_queue();
        int server = port_lookup(WM_PORT_NAME);
        if (server < 0)
            return server;
        int err = connect_to_desktop(server);
        if (err < 0)
            return err;
    }
    return wm.gone ? -EPIPE : 0;
}

/* Connected only for one request: let go again. */
static void disconnect_if_unused(void)
{
    if (wm.mode == ON_DESKTOP && !in_use()) {
        disconnect();
        wm.mode = NOT_CONNECTED;
        clear_queue();
    }
}

int wm_tray_set(uint32_t id, const char *icon, const char *tooltip)
{
    if (id >= WM_TRAY_PER_PROGRAM)
        return -EINVAL;
    int err = connect_only();
    if (err < 0)
        return err;
    struct wm_tray_set t;
    memset(&t, 0, sizeof t);
    t.header.type = WM_TRAY_SET;
    t.id = id;
    copy_text(t.icon, icon != NULL ? icon : "", sizeof t.icon);
    copy_text(t.tooltip, tooltip != NULL ? tooltip : "", sizeof t.tooltip);
    err = port_send(wm.server, &t, sizeof t, NO_HANDLE, 0);
    if (err < 0) {
        disconnect_if_unused();
        return err;
    }
    wm.tray |= 1u << id;
    return 0;
}

/* Copy `text` into a field of `size` bytes: -E2BIG if it doesn't fit
 * whole (an island's texts are refused, never cut silently). */
static int island_text(char *field, size_t size, const char *text)
{
    if (text == NULL)
        text = "";
    size_t len = strlen(text);
    if (len >= size)
        return -E2BIG;
    memcpy(field, text, len);           /* the rest is zero: memset below */
    return 0;
}

int wm_island_build(uint32_t id, const struct wm_island *island, struct wm_island_set *out,
                    uint32_t *rule)
{
    uint32_t dummy;
    if (rule == NULL)
        rule = &dummy;
    *rule = WM_ISLAND_RULE_NONE;
    if (island == NULL || out == NULL)
        return -EINVAL;
    memset(out, 0, sizeof *out);
    out->header.type = WM_ISLAND_SET;
    out->id = id;
    out->kind = island->kind;
    out->flags = island->flags;
    /* The library's struct is zero-friendly: a message or reminder has no
     * progress whatever the field says, and seconds_left 0 is "unknown"
     * (the wire's values are strict: WM_ISLAND_NO_PROGRESS, _NO_TIME). */
    bool progress = island->kind == WM_ISLAND_PROGRESS;
    out->progress = progress ? island->progress : WM_ISLAND_NO_PROGRESS;
    out->seconds_left = progress && island->seconds_left != 0 ? island->seconds_left
                                                               : WM_ISLAND_NO_TIME;
    int err = island_text(out->title, sizeof out->title, island->title);
    if (err == 0)
        err = island_text(out->body, sizeof out->body, island->body);
    if (err == 0)
        err = island_text(out->icon, sizeof out->icon, island->icon);
    for (int b = 0; b < WM_ISLAND_BUTTONS && err == 0; b++)
        err = island_text(out->buttons[b], sizeof out->buttons[b], island->buttons[b]);
    if (err < 0)
        return err;
    *rule = wm_island_check(out, sizeof *out);
    return *rule == WM_ISLAND_RULE_NONE ? 0 : -EINVAL;
}

int wm_island_set(uint32_t id, const struct wm_island *island)
{
    struct wm_island_set m;
    int err = wm_island_build(id, island, &m, NULL);
    if (err < 0)
        return err;
    err = connect_only();
    if (err < 0)
        return err;
    /* a new life for the id: a new generation (an update keeps it) */
    uint32_t gen = wm.island_gen[id];
    if (!(wm.islands & (1u << id)))
        gen = gen + 1 != 0 ? gen + 1 : 1;
    m.generation = gen;
    err = port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
    if (err < 0) {
        disconnect_if_unused();
        return err;
    }
    wm.island_gen[id] = gen;
    wm.islands |= 1u << id;
    return 0;
}

int wm_island_clear(uint32_t id)
{
    if (id >= WM_ISLANDS_PER_PROGRAM)
        return -EINVAL;
    if (wm.mode != ON_DESKTOP || !(wm.islands & (1u << id)))
        return 0;
    struct wm_island_clear m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_ISLAND_CLEAR;
    m.id = id;
    int err = port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
    wm.islands &= ~(1u << id);
    disconnect_if_unused();
    return err;
}

int wm_media_build(const struct wm_media *media, struct wm_media_set *out, uint32_t *rule)
{
    uint32_t dummy;
    if (rule == NULL)
        rule = &dummy;
    *rule = WM_MEDIA_RULE_NONE;
    if (media == NULL || out == NULL)
        return -EINVAL;
    memset(out, 0, sizeof *out);
    out->header.type = WM_MEDIA_SET;
    out->state = media->state;
    out->controls = media->controls;
    out->track = media->track;
    out->position_ms = media->position_ms;
    out->length_ms = media->length_ms;
    wm_media_fit(out->title, sizeof out->title, media->title);
    wm_media_fit(out->artist, sizeof out->artist, media->artist);
    wm_media_fit(out->album, sizeof out->album, media->album);
    int err = island_text(out->icon, sizeof out->icon, media->icon);
    if (err < 0)
        return err;
    *rule = wm_media_check(out, sizeof *out);
    return *rule == WM_MEDIA_RULE_NONE ? 0 : -EINVAL;
}

int wm_media_set(const struct wm_media *media)
{
    struct wm_media_set m;
    int err = wm_media_build(media, &m, NULL);
    if (err < 0)
        return err;
    if (wm.media && wm.mode == ON_DESKTOP && !wm.gone &&
        memcmp(&m, &wm.media_sent, sizeof m) == 0)
        return 0;                       /* nothing new: not sent again */
    err = connect_only();
    if (err < 0)
        return err;
    /* never waited on: a player's sound comes first; a busy desktop
     * (-EAGAIN) gets the next change */
    err = port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
    if (err < 0) {
        disconnect_if_unused();
        return err;
    }
    wm.media = true;
    wm.media_sent = m;
    return 0;
}

int wm_media_art(uint32_t track, const uint32_t *pixels, int32_t width, int32_t height,
                 int32_t stride)
{
    struct wm_media_art a;
    memset(&a, 0, sizeof a);
    a.header.type = WM_MEDIA_ART;
    a.track = track;
    bool none = pixels == NULL;
    if (!none) {
        if (width < 1 || height < 1 || width > WM_MEDIA_ART_MAX || height > WM_MEDIA_ART_MAX ||
            stride < width)
            return -EINVAL;
        a.width = (uint16_t)width;
        a.height = (uint16_t)height;
        a.stride = (uint32_t)width;     /* sent packed, whatever the source's rows */
    }
    if (wm_media_art_check(&a, sizeof a) != WM_MEDIA_RULE_NONE)
        return -EINVAL;
    if (!wm.media || wm.mode != ON_DESKTOP || wm.gone)
        return -ENOENT;                 /* a SET first: the art is the session's */
    int handle = NO_HANDLE;
    if (!none) {
        size_t bytes = (size_t)width * (size_t)height * sizeof(uint32_t);
        handle = shm_create(bytes);
        if (handle < 0)
            return handle;
        int err;
        uint32_t *shared = shm_map(handle, MAP_READ | MAP_WRITE, &err);
        if (shared == NULL) {
            handle_close(handle);
            return err;
        }
        for (int32_t y = 0; y < height; y++)
            memcpy(shared + (size_t)y * (size_t)width, pixels + (size_t)y * (size_t)stride,
                   (size_t)width * sizeof(uint32_t));
        memory_unmap(shared);
    }
    int err = port_send(wm.server, &a, sizeof a, handle, handle == NO_HANDLE ? 0 : RIGHT_READ);
    if (handle != NO_HANDLE)
        handle_close(handle);           /* the message holds its own */
    return err;
}

int wm_media_clear(void)
{
    if (wm.mode != ON_DESKTOP || !wm.media)
        return 0;
    struct wm_media_clear m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_MEDIA_CLEAR;
    int err = wm.gone ? 0 : port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
    if (err < 0)
        return err;                     /* the session stands: call again (-EAGAIN: busy) */
    wm.media = false;
    memset(&wm.media_sent, 0, sizeof wm.media_sent);
    disconnect_if_unused();
    return 0;
}

int wm_tray_remove(uint32_t id)
{
    if (id >= WM_TRAY_PER_PROGRAM)
        return -EINVAL;
    if (wm.mode != ON_DESKTOP || !(wm.tray & (1u << id)))
        return 0;
    struct wm_tray_remove t;
    memset(&t, 0, sizeof t);
    t.header.type = WM_TRAY_REMOVE;
    t.id = id;
    int err = port_send(wm.server, &t, sizeof t, NO_HANDLE, 0);
    wm.tray &= ~(1u << id);
    if (!in_use()) {
        disconnect();
        wm.mode = NOT_CONNECTED;
        clear_queue();
    }
    return err;
}

int wm_tray_menu(uint32_t id, const struct wm_tray_menu_item *items, size_t count)
{
    if (id >= WM_TRAY_PER_PROGRAM || count > WM_TRAY_MENU_ITEMS || (count > 0 && items == NULL))
        return -EINVAL;
    if (wm.mode != ON_DESKTOP || !(wm.tray & (1u << id)))
        return -ENOENT;                 /* set the icon first */
    struct wm_tray_menu m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_TRAY_MENU;
    m.id = id;
    m.count = (uint32_t)count;
    for (size_t i = 0; i < count; i++) {
        m.items[i].flags = items[i].flags;
        copy_text(m.items[i].label, items[i].label, sizeof m.items[i].label);
    }
    return port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
}

static int send_cursor(struct wm_window *w, uint32_t cursor)
{
    struct wm_set_cursor m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_SET_CURSOR;
    m.header.window = w->id;
    m.cursor = cursor;
    int err = port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
    if (err == 0)
        w->cursor = cursor;
    return err;
}

int wm_window_set_cursor(struct wm_window *w, uint32_t cursor)
{
    if (w == NULL || !w->used)
        return -EINVAL;
    if (wm.mode != ON_DESKTOP)
        return 0;                       /* standalone: the library draws an arrow */
    if (w->cursor == cursor) {
        w->cursor_pending = false;      /* back to what the desktop has */
        return 0;
    }
    int err = send_cursor(w, cursor);
    w->cursor_pending = err == -EAGAIN; /* kept, sent from wm_wait_event */
    w->cursor_wanted = cursor;
    return err == -EAGAIN ? 0 : err;
}

/* What a full queue refused: sent again, from wm_wait_event. Returns true
 * while something still waits (the wait is kept short then). */
static bool send_kept(struct wm_window *w)
{
    if (!w->used)
        return false;
    if (w->title_pending && send_title(w, w->title_wanted) != -EAGAIN)
        w->title_pending = false;       /* sent, or failed for good */
    if (w->cursor_pending && send_cursor(w, w->cursor_wanted) != -EAGAIN)
        w->cursor_pending = false;
    return w->title_pending || w->cursor_pending;
}

int wm_lock_screen(void)
{
    struct wm_header h = { .type = WM_LOCK, .window = 0 };
    if (wm.mode == ON_DESKTOP)
        return port_send(wm.server, &h, sizeof h, NO_HANDLE, 0);
    int server = port_lookup(WM_PORT_NAME);
    if (server < 0)
        return server;
    int err = port_send(server, &h, sizeof h, NO_HANDLE, 0);
    handle_close(server);
    return err;
}

/* ------------------------------------------- the on-screen keyboard -- */

int wm_key_send(struct wm_window *w, uint32_t key, uint32_t action)
{
    if (w == NULL || !w->used || key == KEY_NONE || key >= KEY_COUNT ||
        (action != KEY_ACTION_PRESS && action != KEY_ACTION_REPEAT &&
         action != KEY_ACTION_RELEASE))
        return -EINVAL;
    if (wm.mode != ON_DESKTOP)
        return -ENOSYS;                 /* the whole screen: no window to type into */
    if (wm.gone)
        return -EPIPE;
    struct wm_key_send m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_KEY_SEND;
    m.header.window = w->id;
    m.key = key;
    m.action = action;
    return port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
}

int wm_window_dock(struct wm_window *w, int32_t height)
{
    if (w == NULL || !w->used || height < 0 || height > WM_WINDOW_MAX_SIDE ||
        (height > 0 && height < WM_WINDOW_MIN_SIDE))
        return -EINVAL;
    if (wm.mode != ON_DESKTOP)
        return -ENOSYS;
    if (wm.gone)
        return -EPIPE;
    struct wm_dock m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_DOCK;
    m.header.window = w->id;
    m.height = height;
    return port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
}

int wm_window_move_start(struct wm_window *w)
{
    if (w == NULL || !w->used)
        return -EINVAL;
    if (wm.mode != ON_DESKTOP)
        return -ENOSYS;
    if (wm.gone)
        return -EPIPE;
    struct wm_header m = { WM_MOVE_START, w->id };
    return port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
}

int wm_keyboard_start(uint32_t how)
{
    if (how > WM_KEYBOARD_FLOATING)
        return -EINVAL;
    struct wm_keyboard_start m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_KEYBOARD_START;
    m.how = how;
    if (wm.mode == ON_DESKTOP)
        return port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
    int server = port_lookup(WM_PORT_NAME);
    if (server < 0)
        return server;
    int err = port_send(server, &m, sizeof m, NO_HANDLE, 0);
    handle_close(server);
    return err;
}

/* ------------------------------------------------------ the Magnifier -- */

int wm_magnify(uint32_t on, int32_t width, int32_t height, uint32_t zoom_pct)
{
    if (on > 1 || (on == 1 && (width < WM_MAG_WIDTH_MIN || width > WM_MAG_WIDTH_MAX ||
                               height < WM_MAG_HEIGHT_MIN || height > WM_MAG_HEIGHT_MAX ||
                               zoom_pct < WM_MAG_ZOOM_MIN || zoom_pct > WM_MAG_ZOOM_MAX)))
        return -EINVAL;
    if (wm.mode != ON_DESKTOP)
        return -ENOSYS;
    if (wm.gone)
        return -EPIPE;
    struct wm_magnify m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_MAGNIFY;
    m.on = on;
    m.width = width;
    m.height = height;
    m.zoom_pct = zoom_pct;
    return port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
}

int wm_snip(uint32_t mode, uint32_t delay_s)
{
    if (mode >= WM_SNIP_MODE_COUNT || delay_s > WM_SNIP_DELAY_MAX)
        return -EINVAL;
    if (wm.mode != ON_DESKTOP)
        return -ENOSYS;
    if (wm.gone)
        return -EPIPE;
    struct wm_snip m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_SNIP;
    m.mode = mode;
    m.delay_s = delay_s;
    return port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
}

void wm_snip_release(void)
{
    if (wm.snip_map != NULL)
        memory_unmap(wm.snip_map);
    wm.snip_map = NULL;
}

/* A pure pointer MOVE: no button changed, no wheel. */
static bool is_plain_move(const struct wm_event *e)
{
    return e->type == WM_EVENT_POINTER && e->input.changed == 0 &&
           e->input.wheel == 0 && e->input.hwheel == 0;
}

/* Forget the window-list events still queued. */
static void forget_list_events(void)
{
    unsigned kept = 0;
    for (unsigned i = 0; i < wm.count; i++) {
        struct wm_event e = wm.queue[(wm.head + i) % EVENT_QUEUE];
        if (e.type != WM_EVENT_WINDOW_LIST)
            wm.queue[(wm.head + kept++) % EVENT_QUEUE] = e;
    }
    wm.count = kept;
}

/*
 * Window-list changes were lost (by the desktop, which said so with
 * WM_EV_WINDOW_LIST_OVERFLOW, or here, in a full queue): one
 * WM_CHANGE_LIST_AGAIN, however many. The program lists the windows when
 * it takes it - so the list is as new as any change still queued, and
 * those are dropped: one list replaces them all, and a stale one applied
 * after it could only make the program's view wrong again.
 */
static void take_list_again(struct wm_event *out)
{
    wm.list_lost = false;
    forget_list_events();
    memset(out, 0, sizeof *out);
    out->type = WM_EVENT_WINDOW_LIST;
    out->window = NULL;
    out->change = WM_CHANGE_LIST_AGAIN;
}

/*
 * Take the next event from the queue. Consecutive plain pointer moves for
 * the same window (same buttons held) are merged into the LAST one, with
 * their distances added up: a program busy for a moment (drawing a big
 * frame) would otherwise answer every queued intermediate position in
 * turn, and lag ever further behind the real pointer. Clicks, wheel steps
 * and keys are never merged or reordered.
 */
static void take_event(struct wm_event *out)
{
    if (wm.list_lost) {
        take_list_again(out);
        return;
    }
    *out = wm.queue[wm.head];
    wm.head = (wm.head + 1) % EVENT_QUEUE;
    wm.count--;
    /* Animating: the next frame is asked for when the program comes back
     * for more events - after it has drawn this one. */
    if (out->type == WM_EVENT_FRAME && out->window != NULL && out->window->animating)
        out->window->rearm = true;
    while (wm.count > 0 && is_plain_move(out)) {
        const struct wm_event *next = &wm.queue[wm.head];
        if (!is_plain_move(next) || next->window != out->window ||
            next->input.buttons != out->input.buttons)
            break;
        int32_t dx = out->input.dx + next->input.dx;
        int32_t dy = out->input.dy + next->input.dy;
        *out = *next;
        out->input.dx = dx;
        out->input.dy = dy;
        wm.head = (wm.head + 1) % EVENT_QUEUE;
        wm.count--;
    }
}

int wm_wait_event(struct wm_event *out, uint64_t timeout_ms)
{
    return wm_wait_event_or(out, timeout_ms, -1, NULL);
}

int wm_wait_event_or(struct wm_event *out, uint64_t timeout_ms, int extra,
                     uint32_t *extra_ready)
{
    uint32_t ready = 0;
    int r = wm_wait_event_any(out, timeout_ms, &extra, extra >= 0 ? 1 : 0, &ready);
    if (extra_ready != NULL)
        *extra_ready = ready;
    return r;
}

int wm_wait_event_any(struct wm_event *out, uint64_t timeout_ms, const int *extras,
                      size_t count, uint32_t *extra_ready)
{
    if (count > WM_WAIT_EXTRA_MAX)
        count = WM_WAIT_EXTRA_MAX;
    for (size_t i = 0; i < count; i++)
        if (extra_ready != NULL)
            extra_ready[i] = 0;
    for (int i = 0; i < WM_WINDOWS_PER_PROGRAM; i++) {
        struct wm_window *w = &wm.windows[i];
        if (w->used && w->rearm) {
            w->rearm = false;
            if (w->animating)
                wm_window_request_frame(w);
        }
    }
    uint64_t start = uptime_ms();
    for (;;) {
        if (wm.count > 0 || wm.list_lost) {
            take_event(out);
            return 1;
        }
        if (wm.mode == NOT_CONNECTED || wm.gone)
            return -EPIPE;

        uint64_t elapsed = uptime_ms() - start;
        if (timeout_ms != TIMEOUT_FOREVER && elapsed >= timeout_ms && timeout_ms != 0)
            return 0;
        uint64_t wait = timeout_ms == TIMEOUT_FOREVER ? TIMEOUT_FOREVER
                      : timeout_ms == 0 ? 0 : timeout_ms - elapsed;

        if (wm.mode == STANDALONE) {
            standalone_frames(&wait);
            if (wm.count > 0)
                continue;               /* a frame event is due now */
            int err = standalone_poll(wait);
            if (err < 0)
                return err;
            standalone_frames(&wait);
        } else {
            /* Send what is waiting; if a send must be retried, don't
             * sleep long. */
            for (int i = 0; i < WM_WINDOWS_PER_PROGRAM; i++) {
                struct wm_window *w = &wm.windows[i];
                if (send_kept(w) && wait > RETRY_MS)
                    wait = RETRY_MS;
                if (flush(w) == 0 && w->used && !gfx_damage_empty(&w->pending)) {
                    uint64_t retry = w->in_flight ? PRESENT_TIMEOUT_MS : RETRY_MS;
                    if (wait > retry)
                        wait = retry;
                }
            }
            struct handle_wait items[2 + WM_WAIT_EXTRA_MAX] = {
                { .handle = wm.events, .wanted = HANDLE_READABLE },
                { .handle = wm.server, .wanted = 0 },
            };
            for (size_t i = 0; i < count; i++)
                items[2 + i] = (struct handle_wait){ .handle = extras[i],
                                                     .wanted = HANDLE_READABLE };
            long ready = handle_wait(items, 2 + count, wait);
            if (ready < 0)
                return (int)ready;
            bool extra = false;
            for (size_t i = 0; i < count; i++) {
                if (items[2 + i].ready != 0)
                    extra = true;
                if (extra_ready != NULL)
                    extra_ready[i] = items[2 + i].ready;
            }
            if (extra) {
                /* Window events that came at the same time are queued
                 * now and returned first by the next call. */
                if (items[0].ready & HANDLE_READABLE && drain_messages() < 0)
                    push_gone();
                return 2;
            }
            if (items[0].ready & HANDLE_READABLE) {
                int err = drain_messages();
                if (err < 0)
                    push_gone();
            }
            if (items[1].ready & (HANDLE_HUNG_UP | HANDLE_INVALID))
                push_gone();
        }
        if (timeout_ms == 0 && wm.count == 0 && !wm.list_lost)
            return 0;
    }
}

bool wm_standalone(void)
{
    return wm.mode == STANDALONE;
}

void wm_screen_size(int32_t *width, int32_t *height, int32_t *work_height)
{
    if (width != NULL)
        *width = wm.screen_width;
    if (height != NULL)
        *height = wm.screen_height;
    if (work_height != NULL)
        *work_height = wm.work_height;
}

bool wm_system_choices(struct system_choices *out)
{
    if (wm.mode != ON_DESKTOP)
        return false;
    *out = wm.choices;
    return true;
}

/* ------------------------------------------------- frame callbacks -- */

int wm_window_request_frame(struct wm_window *w)
{
    if (w == NULL || !w->used)
        return -EINVAL;
    if (wm.gone)
        return -EPIPE;
    if (w->frame_asked)
        return 0;                       /* one answer is on its way */
    if (wm.mode == ON_DESKTOP) {
        struct wm_header h = { WM_FRAME, w->id };
        int err = port_send(wm.server, &h, sizeof h, NO_HANDLE, 0);
        if (err == -EAGAIN) {
            w->rearm = true;            /* the desktop is busy: next time */
            return 0;
        }
        if (err < 0) {
            push_gone();
            return err;
        }
    }
    w->frame_asked = true;              /* standalone: standalone_frames() */
    return 0;
}

int wm_window_animate(struct wm_window *w, bool on)
{
    if (w == NULL || !w->used)
        return -EINVAL;
    w->animating = on;
    w->rearm = false;
    return on ? wm_window_request_frame(w) : 0;
}

uint64_t wm_frame_period_ns(void)
{
    return wm.period_ns;
}

/* ------------------------------------------------- the window list -- */

/*
 * Wait for the desktop's answer of `type` to request `request` (every
 * answer has its request number right after the header). WM_EV_WINDOW
 * messages of the same request are copied into collect[] on the way (up
 * to `max`; *collected counts them). Everything else is dispatched as
 * usual. The answer's size, or a negative error.
 */
static long await_answer(uint32_t type, uint32_t request, void *answer, size_t answer_size,
                         struct wm_window_entry *collect, size_t max, size_t *collected)
{
    uint64_t deadline = uptime_ms() + ANSWER_TIMEOUT_MS;
    for (;;) {
        uint64_t now = uptime_ms();
        if (now >= deadline)
            return -ETIMEDOUT;
        _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long got = receive_one(data, &info, deadline - now);
        if (got < 0) {
            push_gone();
            return got;
        }
        if (got == 0)
            continue;
        const struct wm_header *h = (const struct wm_header *)data;
        bool ours = info.sender_pid == wm.desktop_pid && info.size >= sizeof *h + 4 &&
                    *(const uint32_t *)(data + sizeof *h) == request;
        if (ours && h->type == WM_EV_WINDOW && info.size >= sizeof(struct wm_ev_window)) {
            if (info.handle >= 0)
                handle_close(info.handle);
            if (collect != NULL && *collected < max) {
                struct wm_window_entry *e = &collect[(*collected)++];
                *e = ((const struct wm_ev_window *)data)->entry;
                e->title[WM_TITLE_MAX - 1] = '\0';
                e->program[WM_PROGRAM_MAX - 1] = '\0';
                e->app[WM_APP_NAME_MAX - 1] = '\0';
                e->icon[WM_ICON_MAX - 1] = '\0';
            }
            continue;
        }
        if (ours && h->type == type && info.size >= answer_size) {
            if (info.handle >= 0)
                handle_close(info.handle);
            memcpy(answer, data, answer_size);
            return (long)info.size;
        }
        dispatch(data, (long)info.size, &info);
    }
}

long wm_list_windows(struct wm_window_entry *out, size_t max)
{
    if (out == NULL && max > 0)
        return -EINVAL;
    int err = connect_only();
    if (err < 0)
        return err;
    size_t collected = 0;
    uint32_t after = 0;
    long result = 0;
    for (int page = 0; page < 64; page++) {
        struct wm_list_windows m;
        memset(&m, 0, sizeof m);
        m.header.type = WM_LIST_WINDOWS;
        m.request = ++wm.next_request;
        m.after = after;
        err = port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
        if (err < 0) {
            result = err;
            break;
        }
        size_t before = collected;
        struct wm_ev_window_list_end end;
        long got = await_answer(WM_EV_WINDOW_LIST_END, m.request, &end, sizeof end, out, max,
                                &collected);
        if (got < 0) {
            result = got;
            break;
        }
        result = (long)collected;
        if (!end.more || collected == before || collected >= max)
            break;
        after = out[collected - 1].id;
    }
    disconnect_if_unused();
    return result;
}

int wm_watch_windows(bool on)
{
    if (!on && !wm.watching)
        return 0;
    int err = connect_only();
    if (err < 0)
        return err;
    struct wm_watch_windows m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_WATCH_WINDOWS;
    m.on = on ? 1 : 0;
    err = port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
    if (err == 0)
        wm.watching = on;
    /* Off: nobody wants the changes still queued. On: the program lists
     * the windows now, as it must anyway. */
    wm.list_lost = false;
    if (!on)
        forget_list_events();
    disconnect_if_unused();
    return err;
}

int wm_window_control(uint32_t id, uint32_t action)
{
    int err = connect_only();
    if (err < 0)
        return err;
    struct wm_window_action m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_WINDOW_ACTION;
    m.header.window = id;
    m.action = action;
    m.request = ++wm.next_request;
    err = port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
    if (err == 0) {
        struct wm_ev_action_done done;
        long got = await_answer(WM_EV_ACTION_DONE, m.request, &done, sizeof done, NULL, 0, NULL);
        err = got < 0 ? (int)got : done.error;
    }
    disconnect_if_unused();
    return err;
}

int wm_desktop_stats(struct wm_ev_stats *out)
{
    if (out == NULL)
        return -EINVAL;
    int err = connect_only();
    if (err < 0)
        return err;
    struct wm_get_stats m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_GET_STATS;
    m.request = ++wm.next_request;
    err = port_send(wm.server, &m, sizeof m, NO_HANDLE, 0);
    if (err == 0) {
        long got = await_answer(WM_EV_STATS, m.request, out, sizeof *out, NULL, 0, NULL);
        err = got < 0 ? (int)got : 0;
    }
    disconnect_if_unused();
    return err;
}

/* ------------------------------------------------- drag and drop -- */

/* Send a request the desktop must get (a piece of a drag), with `attach`
 * (a handle, RIGHT_READ only; NO_HANDLE: none): if its queue is full,
 * wait a moment and try again, for up to ANSWER_TIMEOUT_MS. */
static int send_surely(const void *message, size_t size, int attach)
{
    uint64_t deadline = uptime_ms() + ANSWER_TIMEOUT_MS;
    for (;;) {
        int err = port_send(wm.server, message, size, attach,
                            attach == NO_HANDLE ? 0 : RIGHT_READ);
        if (err != -EAGAIN)
            return err;
        if (uptime_ms() >= deadline)
            return -ETIMEDOUT;
        sleep_ms(RETRY_MS);
    }
}

/* A small list: WM_DRAG_START, then the paths in WM_DRAG_DATA pieces. */
static int drag_send_pieces(struct wm_drag_start *s, const char *data, size_t bytes)
{
    s->header.type = WM_DRAG_START;
    int err = send_surely(s, sizeof *s, NO_HANDLE);
    for (size_t offset = 0; err == 0 && offset < bytes; offset += WM_DRAG_PIECE_MAX) {
        struct wm_drag_data d;
        memset(&d, 0, sizeof d);
        d.header.type = WM_DRAG_DATA;
        d.header.window = s->header.window;
        d.request = s->request;
        d.offset = (uint32_t)offset;
        d.length = (uint32_t)(bytes - offset < WM_DRAG_PIECE_MAX ? bytes - offset
                                                                 : WM_DRAG_PIECE_MAX);
        memcpy(d.data, data + offset, d.length);
        err = send_surely(&d, sizeof d - WM_DRAG_PIECE_MAX + d.length, NO_HANDLE);
    }
    return err;
}

/* A big list (K263): WM_DRAG_START_SHARED with the paths in shared
 * memory, which the desktop copies out at once. *made_here: the error is
 * ours (no memory for it), not the desktop's. */
static int drag_send_shared(struct wm_drag_start *s, const char *data, size_t bytes,
                            bool *made_here)
{
    *made_here = true;
    int handle = shm_create(bytes);
    if (handle < 0)
        return handle;
    int err;
    void *shared = shm_map(handle, MAP_READ | MAP_WRITE, &err);
    if (shared == NULL) {
        handle_close(handle);
        return err;
    }
    *made_here = false;
    memcpy(shared, data, bytes);
    memory_unmap(shared);
    s->header.type = WM_DRAG_START_SHARED;
    err = send_surely(s, sizeof *s, handle);
    handle_close(handle);               /* the message holds its own */
    return err;
}

int wm_drag_start(struct wm_window *w, const char *const *paths, size_t count,
                  uint32_t actions, uint32_t *drag_id)
{
    if (w == NULL || !w->used || paths == NULL || count == 0 ||
        (actions & ~(WM_DRAG_COPY | WM_DRAG_MOVE)) != 0 || actions == 0)
        return -EINVAL;
    if (wm.mode != ON_DESKTOP)
        return -ENOENT;                 /* standalone: nowhere to drop */
    if (wm.gone)
        return -EPIPE;
    if (count > WM_DRAG_SHARED_PATHS_MAX)
        return -E2BIG;
    /* The list as it travels: each path with its '\0', one after the
     * other. Checked here first, with the desktop's own check, so a bad
     * path is the caller's error at once. */
    size_t bytes = 0;
    for (size_t i = 0; i < count; i++) {
        size_t n = strlen(paths[i]);
        int err = wm_drag_path_check(paths[i], n);
        if (err < 0)
            return err;
        bytes += n + 1;
        if (bytes > WM_DRAG_SHARED_BYTES_MAX)
            return -E2BIG;
    }
    char *data = malloc(bytes);
    if (data == NULL)
        return -ENOMEM;
    size_t at = 0;
    for (size_t i = 0; i < count; i++) {
        size_t n = strlen(paths[i]) + 1;
        memcpy(data + at, paths[i], n);
        at += n;
    }

    struct wm_drag_start s;
    memset(&s, 0, sizeof s);
    s.header.window = w->id;
    s.request = ++wm.next_request;
    s.actions = actions;
    s.count = (uint32_t)count;
    s.bytes = (uint32_t)bytes;
    /* Small drags in pieces, as always; bigger ones in shared memory. */
    bool small = count <= WM_DRAG_PATHS_MAX && bytes <= WM_DRAG_BYTES_MAX;
    bool made_here = false;
    int err = small ? drag_send_pieces(&s, data, bytes)
                    : drag_send_shared(&s, data, bytes, &made_here);
    free(data);
    if (err < 0) {
        if (err != -ETIMEDOUT && !made_here)
            push_gone();
        return err;
    }
    struct wm_ev_drag_started answer;
    long got = await_answer(WM_EV_DRAG_STARTED, s.request, &answer, sizeof answer, NULL, 0,
                            NULL);
    if (got < 0)
        return (int)got;
    if (answer.error < 0)
        return answer.error;
    if (drag_id != NULL)
        *drag_id = answer.drag;
    return 0;
}

int wm_drag_cancel(struct wm_window *w, uint32_t drag_id)
{
    if (w == NULL || !w->used)
        return -EINVAL;
    if (wm.mode != ON_DESKTOP)
        return 0;
    struct wm_drag_cancel m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_DRAG_CANCEL;
    m.header.window = w->id;
    m.drag = drag_id;
    return send_surely(&m, sizeof m, NO_HANDLE);
}

int wm_drag_answer(struct wm_window *w, uint32_t drag_id, uint32_t action)
{
    if (w == NULL || !w->used || (action & ~(WM_DRAG_COPY | WM_DRAG_MOVE)) != 0 ||
        action == (WM_DRAG_COPY | WM_DRAG_MOVE))
        return -EINVAL;
    if (wm.mode != ON_DESKTOP)
        return 0;
    struct wm_drag_answer m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_DRAG_ANSWER;
    m.header.window = w->id;
    m.drag = drag_id;
    m.action = action;
    return send_surely(&m, sizeof m, NO_HANDLE);
}

/* ------------------------------------------------ the file chooser -- */

/* Text for a fixed field: shorter than `capacity`, or -ENAMETOOLONG
 * (cut, it would name another file). */
static int field_copy(char *dst, const char *src, size_t capacity)
{
    size_t n = src != NULL ? strlen(src) : 0;
    if (n >= capacity)
        return -ENAMETOOLONG;
    if (n > 0)
        memcpy(dst, src, n);
    dst[n] = '\0';
    return 0;
}

/* `path` (`length` bytes) to the desktop in pieces of `type`. */
static int send_path_pieces(int port, uint32_t type, uint32_t request, const char *path,
                            size_t length)
{
    for (size_t offset = 0; offset < length; offset += WM_PATH_PIECE) {
        struct wm_path_piece p;
        memset(&p, 0, sizeof p);
        p.header.type = type;
        p.request = request;
        p.offset = (uint16_t)offset;
        p.length = (uint16_t)(length - offset < WM_PATH_PIECE ? length - offset : WM_PATH_PIECE);
        memcpy(p.bytes, path + offset, p.length);
        int err;
        uint64_t deadline = uptime_ms() + ANSWER_TIMEOUT_MS;
        while ((err = port_send(port, &p, offsetof(struct wm_path_piece, bytes) + p.length,
                                NO_HANDLE, 0)) == -EAGAIN && uptime_ms() < deadline)
            sleep_ms(RETRY_MS);
        if (err < 0)
            return err;
    }
    return 0;
}

int wm_choose(struct wm_window *window, uint32_t request, unsigned mode, const char *start,
              const char *name, const char *types)
{
    if (request == 0 || mode < WM_CHOOSE_OPEN || mode > WM_CHOOSE_FOLDER ||
        (window != NULL && !window->used))
        return -EINVAL;
    size_t start_length = start != NULL ? strlen(start) : 0;
    if (start_length >= FILE_PATH_MAX)
        return -ENAMETOOLONG;
    if (start_length > 0 && start[0] != '/')
        return -EINVAL;                 /* the portal would not know from where */
    struct wm_choose m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_CHOOSE;
    m.header.window = window != NULL ? window->id : 0;
    m.request = request;
    m.mode = (uint8_t)mode;
    m.path_length = (uint32_t)start_length;
    int err = field_copy(m.name, name, sizeof m.name);
    if (err == 0)
        err = field_copy(m.types, types, sizeof m.types);
    if (err < 0)
        return err;
    if (!wm_choose_fields_ok(&m))
        return -EINVAL;                 /* the desktop would refuse it too */
    if (choose_find(request) >= 0)
        return -EBUSY;
    int slot = -1;
    for (int i = 0; i < CHOOSE_SLOTS && slot < 0; i++)
        if (choose_open[i].request == 0)
            slot = i;
    if (slot < 0 || choose_open_count() >= WM_CHOOSE_OPEN_MAX)
        return -EBUSY;
    err = connect_only();
    if (err == -ENOENT && wm.mode == STANDALONE)
        return -ENOSYS;
    if (err < 0)
        return err;
    err = send_path_pieces(wm.server, WM_CHOOSE_PATH, request, start, start_length);
    if (err == 0)
        err = send_surely(&m, sizeof m, NO_HANDLE);
    if (err < 0) {
        disconnect_if_unused();
        return err;
    }
    choose_open[slot].request = request;
    choose_open[slot].mode = mode;
    choose_open[slot].saving = false;
    return 0;
}

int wm_ask_root(struct wm_window *window, uint32_t request, unsigned action,
                const char *argument, bool option)
{
    if (request == 0 || argument == NULL || (window != NULL && !window->used))
        return -EINVAL;
    /* An install's .kapp and a program's command line (K539) go as the
     * start path; the other jobs' names in `name`. */
    bool install = action == WM_ROOT_INSTALL_APP || action == WM_ROOT_RUN_PROGRAM;
    size_t length = install ? strlen(argument) : 0;
    if (length >= FILE_PATH_MAX)
        return -ENAMETOOLONG;
    if (install && argument[0] != '/')
        return -EINVAL;                 /* the dialog shows the whole path */
    struct wm_choose m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_CHOOSE;
    m.header.window = window != NULL ? window->id : 0;
    m.request = request;
    m.mode = WM_CHOOSE_ROOT;
    m.action = (uint8_t)(action <= 0xFF ? action : 0);
    m.option = option ? WM_ROOT_OPTION_DELETE : 0;
    m.path_length = (uint32_t)length;
    int err = field_copy(m.name, install ? "" : argument, sizeof m.name);
    if (err < 0)
        return err;
    if (!wm_choose_fields_ok(&m))
        return -EINVAL;                 /* the desktop would refuse it too */
    if (choose_find(request) >= 0)
        return -EBUSY;
    int slot = -1;
    for (int i = 0; i < CHOOSE_SLOTS && slot < 0; i++)
        if (choose_open[i].request == 0)
            slot = i;
    if (slot < 0 || choose_open_count() >= WM_CHOOSE_OPEN_MAX)
        return -EBUSY;
    err = connect_only();
    if (err == -ENOENT && wm.mode == STANDALONE)
        return -ENOSYS;
    if (err < 0)
        return err;
    err = send_path_pieces(wm.server, WM_CHOOSE_PATH, request, argument, length);
    if (err == 0)
        err = send_surely(&m, sizeof m, NO_HANDLE);
    if (err < 0) {
        disconnect_if_unused();
        return err;
    }
    choose_open[slot].request = request;
    choose_open[slot].mode = WM_CHOOSE_ROOT;
    choose_open[slot].saving = false;
    return 0;
}

int wm_save_finish(uint32_t request, bool commit)
{
    int open = choose_find(request);
    if (open < 0 || !choose_open[open].saving)
        return -EINVAL;
    if (wm.mode != ON_DESKTOP || wm.gone)
        return -EPIPE;
    struct wm_save_finish m = { { WM_SAVE_FINISH, 0 }, request, commit ? 1u : 0u };
    return send_surely(&m, sizeof m, NO_HANDLE);
}

/* One message from the portal to the desktop, on the connection if there
 * is one, else on a line opened for it (like wm_notify). */
static int portal_send(const void *message, size_t size, int attach, uint32_t rights)
{
    int server = wm.mode == ON_DESKTOP ? wm.server : port_lookup(WM_PORT_NAME);
    if (server < 0)
        return server;
    int err;
    uint64_t deadline = uptime_ms() + ANSWER_TIMEOUT_MS;
    while ((err = port_send(server, message, size, attach, attach == NO_HANDLE ? 0 : rights)) ==
               -EAGAIN && uptime_ms() < deadline)
        sleep_ms(RETRY_MS);
    if (server != wm.server)
        handle_close(server);
    return err;
}

int wm_portal_port(uint32_t ticket, int port)
{
    if (port < 0)
        return -EINVAL;
    struct wm_portal_port m = { { WM_PORTAL_PORT, 0 }, ticket, 0 };
    return portal_send(&m, sizeof m, port, RIGHT_SEND);
}

int wm_portal_answer(uint32_t ticket, int status, const char *path, int handle,
                     uint32_t rights)
{
    size_t length = 0;
    if (status == 0) {
        if (path == NULL || path[0] != '/' || handle < 0)
            return -EINVAL;
        length = strlen(path);
        if (length >= FILE_PATH_MAX)
            return -ENAMETOOLONG;
    } else if (status > 0) {
        return -EINVAL;
    }
    int server = wm.mode == ON_DESKTOP ? wm.server : port_lookup(WM_PORT_NAME);
    if (server < 0)
        return server;
    int err = send_path_pieces(server, WM_PORTAL_PATH, ticket, path, length);
    if (server != wm.server)
        handle_close(server);
    if (err < 0)
        return err;
    struct wm_portal_answer m = { { WM_PORTAL_ANSWER, 0 }, ticket, status, (uint32_t)length, 0 };
    return portal_send(&m, sizeof m, status == 0 ? handle : NO_HANDLE, rights);
}

int wm_portal_root_answer(uint32_t ticket, int status)
{
    if (status > 0)
        return -EINVAL;
    struct wm_portal_answer m = { { WM_PORTAL_ANSWER, 0 }, ticket, status, 0, 0 };
    return portal_send(&m, sizeof m, NO_HANDLE, 0);
}

int wm_portal_saved(uint32_t ticket, int status)
{
    struct wm_portal_saved m = { { WM_PORTAL_SAVED, 0 }, ticket, status > 0 ? -EPROTO : status };
    return portal_send(&m, sizeof m, NO_HANDLE, 0);
}
