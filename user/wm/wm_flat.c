/*
 * wm_flat.c - the window client as a flat interface for other languages
 * (wm_flat.h has the why; docs/RUST.md section 8 the Rust side).
 *
 * A thin layer over wm.h: a table of the windows opened through it (their
 * numbers and wm.h's pointers), the event translated field by field into
 * struct kvw_event, and pixels copied into the window at present time.
 * It holds no state of wm.h's own; it compiles into libkovalen.a and the
 * musl bridge alike (no C library calls: memcpy, memset and Kovalen's
 * own calls only).
 */
#include "kovalen.h"
#include "wm/wm.h"
#include "wm/wm_flat.h"
#include "wm/cursor.h"
#include "golden.h"

#define WAKE_DRAIN_MAX 64       /* bytes taken per read of the wake pipe    */

/* The windows opened here. A number is never reused while the program
 * runs (32 bits of them: 4 billion opens), so an old number can't name a
 * new window. */
static struct {
    struct wm_window *window;   /* NULL: the slot is free                   */
    uint32_t          number;
} windows[WM_WINDOWS_PER_PROGRAM];
static uint32_t next_number = 1;

static struct wm_window *find(uint32_t number)
{
    if (number == 0)
        return NULL;
    for (size_t i = 0; i < WM_WINDOWS_PER_PROGRAM; i++)
        if (windows[i].window != NULL && windows[i].number == number)
            return windows[i].window;
    return NULL;
}

static uint32_t number_of(const struct wm_window *w)
{
    if (w == NULL)
        return 0;
    for (size_t i = 0; i < WM_WINDOWS_PER_PROGRAM; i++)
        if (windows[i].window == w)
            return windows[i].number;
    return 0;
}

uint32_t kvw_abi(uint32_t *event_size)
{
    if (event_size != NULL)
        *event_size = (uint32_t)sizeof(struct kvw_event);
    return KVW_ABI_VERSION;
}

uint32_t kvw_key_count(void)
{
    return KEY_COUNT;
}

const char *kvw_error_name(int code)
{
    return error_name(code < 0 ? -code : code);
}

int kvw_connect(void)
{
    return wm_connect();
}

int kvw_standalone(void)
{
    return wm_standalone() ? 1 : 0;
}

int kvw_open(const char *title, int32_t width, int32_t height, uint32_t flags,
             uint32_t *window)
{
    if (title == NULL || window == NULL || (flags & ~KVW_RESIZABLE) != 0)
        return -EINVAL;
    *window = 0;
    if (width > WM_WINDOW_MAX_SIDE || height > WM_WINDOW_MAX_SIDE)
        return -EINVAL;
    if (width < WM_WINDOW_MIN_SIDE)
        width = WM_WINDOW_MIN_SIDE;
    if (height < WM_WINDOW_MIN_SIDE)
        height = WM_WINDOW_MIN_SIDE;
    size_t slot = WM_WINDOWS_PER_PROGRAM;
    for (size_t i = 0; i < WM_WINDOWS_PER_PROGRAM && slot == WM_WINDOWS_PER_PROGRAM; i++)
        if (windows[i].window == NULL)
            slot = i;
    if (slot == WM_WINDOWS_PER_PROGRAM)
        return -EMFILE;
    if (next_number == 0)
        return -EMFILE;                 /* every number was used once */
    int err = 0;
    struct wm_window *w = wm_window_open(title, width, height,
                                         (flags & KVW_RESIZABLE) ? WM_FLAG_RESIZABLE : 0,
                                         NULL, &err);
    if (w == NULL)
        return err < 0 ? err : -EIO;
    windows[slot].window = w;
    windows[slot].number = next_number++;
    *window = windows[slot].number;
    return 0;
}

void kvw_close(uint32_t number)
{
    for (size_t i = 0; i < WM_WINDOWS_PER_PROGRAM; i++) {
        if (windows[i].window != NULL && windows[i].number == number) {
            wm_window_close(windows[i].window);
            windows[i].window = NULL;
            windows[i].number = 0;
            return;
        }
    }
}

int kvw_size(uint32_t number, int32_t *width, int32_t *height)
{
    struct wm_window *w = find(number);
    if (w == NULL)
        return -ENOENT;
    const struct gfx_surface *s = wm_window_surface(w);
    if (width != NULL)
        *width = s->width;
    if (height != NULL)
        *height = s->height;
    return 0;
}

/* Copy rectangle r (already inside both) from the picture into s, with
 * the alpha the screen wants (255). */
static void copy_rect(struct gfx_surface *s, const uint32_t *pixels, int32_t stride,
                      struct gfx_rect r)
{
    for (int32_t y = r.y; y < r.y + r.h; y++) {
        const uint32_t *from = pixels + (size_t)y * (size_t)stride + (size_t)r.x;
        uint32_t *to = s->pixels + (size_t)y * (size_t)s->stride + (size_t)r.x;
        for (int32_t x = 0; x < r.w; x++)
            to[x] = from[x] | 0xFF000000u;
    }
}

int kvw_present(uint32_t number, const uint32_t *pixels, int32_t width, int32_t height,
                int32_t stride, const struct kvw_rect *rects, size_t count)
{
    struct wm_window *w = find(number);
    if (w == NULL)
        return -ENOENT;
    if (pixels == NULL || width < 1 || height < 1 || stride < width ||
        width > WM_WINDOW_MAX_SIDE || height > WM_WINDOW_MAX_SIDE ||
        stride > WM_WINDOW_MAX_SIDE || (rects == NULL && count != 0))
        return -EINVAL;
    struct gfx_surface *s = wm_window_surface(w);
    /* What both have: the picture is cut to the window, never stretched. */
    struct gfx_rect common = gfx_rect_make(0, 0, width < s->width ? width : s->width,
                                           height < s->height ? height : s->height);
    if (rects == NULL || count == 0) {
        copy_rect(s, pixels, stride, common);
        return wm_window_present(w, NULL, 0);
    }
    /* Each changed piece, cut to what both have; the present lists them
     * (wm.h merges a long list into the box around it). */
    enum { PIECES = 32 };
    struct gfx_rect pieces[PIECES];
    size_t n = 0;
    struct gfx_rect around = gfx_rect_make(0, 0, 0, 0);
    for (size_t i = 0; i < count; i++) {
        if (rects[i].width <= 0 || rects[i].height <= 0)
            continue;
        struct gfx_rect r = gfx_rect_intersect(
            gfx_rect_make(rects[i].x, rects[i].y, rects[i].width, rects[i].height), common);
        if (gfx_rect_empty(r))
            continue;
        copy_rect(s, pixels, stride, r);
        around = n == 0 ? r : gfx_rect_union(around, r);
        if (n < PIECES)
            pieces[n] = r;
        n++;
    }
    if (n == 0)
        return 0;                       /* nothing of it is in the window */
    if (n > PIECES) {
        pieces[0] = around;             /* too many: the box around them */
        n = 1;
    }
    return wm_window_present(w, pieces, n);
}

int kvw_set_title(uint32_t number, const char *title)
{
    struct wm_window *w = find(number);
    if (w == NULL)
        return -ENOENT;
    if (title == NULL)
        return -EINVAL;
    return wm_window_set_title(w, title);
}

int kvw_set_size(uint32_t number, int32_t width, int32_t height)
{
    struct wm_window *w = find(number);
    if (w == NULL)
        return -ENOENT;
    if (width > WM_WINDOW_MAX_SIDE || height > WM_WINDOW_MAX_SIDE)
        return -EINVAL;
    if (width < WM_WINDOW_MIN_SIDE)
        width = WM_WINDOW_MIN_SIDE;
    if (height < WM_WINDOW_MIN_SIDE)
        height = WM_WINDOW_MIN_SIDE;
    return wm_window_set_size(w, width, height);
}

int kvw_set_fullscreen(uint32_t number, int on)
{
    struct wm_window *w = find(number);
    return w == NULL ? -ENOENT : wm_window_set_fullscreen(w, on != 0);
}

int kvw_set_cursor(uint32_t number, uint32_t cursor)
{
    struct wm_window *w = find(number);
    if (w == NULL)
        return -ENOENT;
    if (cursor >= WM_CURSOR_COUNT)
        return -EINVAL;
    return wm_window_set_cursor(w, cursor);
}

int kvw_request_frame(uint32_t number)
{
    struct wm_window *w = find(number);
    return w == NULL ? -ENOENT : wm_window_request_frame(w);
}

int kvw_screen(int32_t *width, int32_t *height, int32_t *work_height)
{
    int32_t w = 0, h = 0, work = 0;
    wm_screen_size(&w, &h, &work);
    if (width != NULL)
        *width = w;
    if (height != NULL)
        *height = h;
    if (work_height != NULL)
        *work_height = work;
    return w > 0 && h > 0 ? 0 : -ENOENT;
}

uint32_t kvw_scale(void)
{
    struct system_choices c;
    if (!wm_system_choices(&c) || c.scale < 100 || c.scale > 200)
        return 100;
    return c.scale;
}

int kvw_dark(void)
{
    struct system_choices c;
    if (!wm_system_choices(&c))
        return 1;                       /* Kovalen's default look is dark */
    return c.dark ? 1 : 0;
}

uint64_t kvw_frame_period_ns(void)
{
    return wm_frame_period_ns();
}

/* wm.h's event as the flat one; false for one a binding has no use for
 * (tray icons, the window list, drags, the chooser's answers, menus) or
 * of a window not opened here. */
static bool translate(const struct wm_event *e, struct kvw_event *out)
{
    memset(out, 0, sizeof *out);
    out->window = number_of(e->window);
    switch (e->type) {
    case WM_EVENT_KEY:
        out->type = KVW_EVENT_KEY;
        out->time_ms = e->input.time_ms;
        out->key = e->input.key;
        out->action = e->input.action;
        out->codepoint = e->input.codepoint;
        out->accent = e->input.accent;
        out->modifiers = e->input.modifiers;
        break;
    case WM_EVENT_POINTER:
        out->type = KVW_EVENT_POINTER;
        out->time_ms = e->input.time_ms;
        out->modifiers = e->input.modifiers;
        out->buttons = e->input.buttons;
        out->changed = e->input.changed;
        out->x = e->input.x;
        out->y = e->input.y;
        out->dx = e->input.dx;
        out->dy = e->input.dy;
        out->wheel = e->input.wheel;
        out->hwheel = e->input.hwheel;
        break;
    case WM_EVENT_FOCUS:
        out->type = KVW_EVENT_FOCUS;
        out->on = e->on ? 1 : 0;
        break;
    case WM_EVENT_CLOSE:
        out->type = KVW_EVENT_CLOSE;
        break;
    case WM_EVENT_RESIZE:
        out->type = KVW_EVENT_RESIZE;
        out->width = e->width;
        out->height = e->height;
        break;
    case WM_EVENT_VISIBLE:
        out->type = KVW_EVENT_VISIBLE;
        out->on = e->on ? 1 : 0;
        break;
    case WM_EVENT_GONE:
        out->type = KVW_EVENT_GONE;
        out->window = 0;
        return true;
    case WM_EVENT_FRAME:
        out->type = KVW_EVENT_FRAME;
        out->frame_next_ns = e->frame.next_ns;
        out->frame_period_ns = e->frame.period_ns;
        break;
    case WM_EVENT_SETTINGS:
        out->type = KVW_EVENT_SETTINGS;
        out->window = 0;
        return true;
    default:
        return false;
    }
    return out->window != 0;
}

static bool any_window_open(void)
{
    for (size_t i = 0; i < WM_WINDOWS_PER_PROGRAM; i++)
        if (windows[i].window != NULL)
            return true;
    return false;
}

/* No window open: nothing can come from the desktop. wm.h disconnects
 * when a program's last window closes, and its wait would then answer
 * -EPIPE - "the desktop is gone" - for what is only "no windows now" (a
 * program may close its last window and open another). So wait for the
 * wake pipe alone, or the time. */
static int wait_without_windows(uint64_t timeout_ms, int wake)
{
    if (timeout_ms == 0)
        return 0;
    if (wake < 0) {
        if (timeout_ms == TIMEOUT_FOREVER)
            return -EINVAL;             /* forever, for nothing at all */
        int err = sleep_ms(timeout_ms);
        return err < 0 ? err : 0;
    }
    struct handle_wait item = { .handle = wake, .wanted = HANDLE_READABLE };
    long ready = handle_wait(&item, 1, timeout_ms);
    if (ready < 0)
        return (int)ready;
    return ready > 0 ? 2 : 0;
}

int kvw_wait(struct kvw_event *out, uint64_t timeout_ms, int wake)
{
    if (out == NULL)
        return -EINVAL;
    if (!any_window_open())
        return wait_without_windows(timeout_ms, wake);
    uint64_t start = uptime_ms();
    for (;;) {
        uint64_t left = timeout_ms;
        if (timeout_ms != TIMEOUT_FOREVER && timeout_ms != 0) {
            uint64_t spent = uptime_ms() - start;
            if (spent >= timeout_ms)
                return 0;
            left = timeout_ms - spent;
        }
        struct wm_event e;
        uint32_t ready = 0;
        int got = wake >= 0 ? wm_wait_event_or(&e, left, wake, &ready)
                            : wm_wait_event(&e, left);
        if (got <= 0 || got == 2)
            return got;                 /* time, an error, or woken */
        if (translate(&e, out))
            return 1;
        /* Of no use here: look again (with timeout 0, wm.h answers 0
         * once the queue is empty). */
    }
}

int kvw_wake_open(int *read_end, int *write_end)
{
    if (read_end == NULL || write_end == NULL)
        return -EINVAL;
    int ends[2];
    int err = pipe_create(ends, PIPE_NONBLOCK);
    if (err < 0)
        return err;
    *read_end = ends[0];
    *write_end = ends[1];
    return 0;
}

int kvw_wake(int write_end)
{
    uint8_t byte = 1;
    long n = file_write(write_end, &byte, 1);
    if (n == 1 || n == -EAGAIN)
        return 0;                       /* full: a wake is pending anyway */
    return n < 0 ? (int)n : -EIO;
}

void kvw_wake_drain(int read_end)
{
    uint8_t bytes[WAKE_DRAIN_MAX];
    while (file_read(read_end, bytes, sizeof bytes) == (long)sizeof bytes)
        ;
}

static bool picture(struct gfx_surface *s, const uint32_t *pixels, int32_t width,
                    int32_t height, int32_t stride)
{
    if (pixels == NULL || width < 1 || height < 1 || stride < width ||
        width > WM_WINDOW_MAX_SIDE || height > WM_WINDOW_MAX_SIDE || stride > WM_WINDOW_MAX_SIDE)
        return false;
    /* golden.h reads only; gfx_surface's pointer is not const. */
    return gfx_surface_init(s, (uint32_t *)(uintptr_t)pixels, width, height, stride);
}

uint64_t kvw_golden_hash(const uint32_t *pixels, int32_t width, int32_t height, int32_t stride)
{
    struct gfx_surface s;
    return picture(&s, pixels, width, height, stride) ? golden_hash(&s) : 0;
}

int kvw_golden_check(const char *app, const char *name, const uint32_t *pixels, int32_t width,
                     int32_t height, int32_t stride, uint64_t expected)
{
    struct gfx_surface s;
    if (app == NULL || name == NULL || !picture(&s, pixels, width, height, stride))
        return -EINVAL;
    return golden_check(app, name, &s, expected);
}

void kvw_golden_set_output(const char *folder)
{
    golden_set_output(folder);
}
