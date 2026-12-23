/*
 * wm_flat.h - the window client (wm.h) as a flat interface for other
 * languages: Rust today (user/rust/lib/kovalen-sys, docs/RUST.md section
 * 8), C# later.
 *
 * wm.h hands out pointers (struct wm_window, struct gfx_surface) and a
 * big event struct with nested parts, which a binding would have to copy
 * field for field and keep in step. This layer gives the same windows
 * with:
 *
 *   - windows named by NUMBER, never by pointer: a number of a window
 *     that was closed (or never was) is refused with -ENOENT, so a stale
 *     or forged number can't reach freed memory;
 *   - one flat event, fixed-width fields only (struct kvw_event), whose
 *     size and version a binding checks at start (kvw_abi);
 *   - pixels copied IN at present time (kvw_present): the program keeps
 *     its own picture, and the window's memory - which the library
 *     replaces when the window is resized, during kvw_wait - never leaves
 *     this file. A binding can hand its own buffer to safe code freely;
 *   - a wake-up pipe (kvw_wake_*), so another thread of the program can
 *     end a kvw_wait early (wm.h is single-threaded: a binding serialises
 *     every call with one lock, and wakes the waiting thread to get it).
 *
 * Not thread-safe, like wm.h: the caller serialises all calls.
 * Return values: 0 (or a count), or a negative error (-EINVAL, -ENOENT,
 * -EPIPE when the desktop is gone, the library's own errors).
 */
#ifndef WM_WM_FLAT_H
#define WM_WM_FLAT_H

#include <stddef.h>
#include <stdint.h>

/* The version of this interface; a binding refuses any other. 2: the
 * golden pictures (kvw_golden_*). */
#define KVW_ABI_VERSION 2

/* kvw_open's flags. */
#define KVW_RESIZABLE   (1u << 0)

/* The events (struct kvw_event.type). The numbers are this interface's,
 * not wm.h's, so wm.h may grow without a binding noticing. */
enum kvw_event_type {
    KVW_EVENT_NONE = 0,
    KVW_EVENT_KEY,          /* key, action, codepoint, accent, modifiers   */
    KVW_EVENT_POINTER,      /* x, y (in the window), dx, dy, buttons,
                               changed, wheel, hwheel, modifiers           */
    KVW_EVENT_FOCUS,        /* on                                          */
    KVW_EVENT_CLOSE,        /* the person asked for the window to close    */
    KVW_EVENT_RESIZE,       /* width, height: the window's new size        */
    KVW_EVENT_VISIBLE,      /* on: shown; off: minimized                   */
    KVW_EVENT_GONE,         /* the desktop is gone: nothing works any more */
    KVW_EVENT_FRAME,        /* a frame callback: frame_next_ns, period_ns  */
    KVW_EVENT_SETTINGS,     /* the person's choices changed: kvw_scale     */
};

struct kvw_event {
    uint32_t type;          /* enum kvw_event_type                         */
    uint32_t window;        /* the window's number (0: no window)          */
    uint64_t time_ms;       /* KEY, POINTER: uptime when it happened       */
    uint32_t key;           /* KEY: enum key_code (abi/input.h)            */
    uint32_t action;        /* KEY: enum key_action                        */
    uint32_t codepoint;     /* KEY: the character typed, or 0              */
    uint32_t accent;        /* KEY: a dead key's accent to type first, or 0 */
    uint32_t modifiers;     /* KEY, POINTER: MOD_* after the event         */
    uint32_t buttons;       /* POINTER: BUTTON_* held after the event      */
    uint32_t changed;       /* POINTER: BUTTON_* that went down or up      */
    int32_t  x, y;          /* POINTER: in the window's contents           */
    int32_t  dx, dy;        /* POINTER: how far it moved                   */
    int32_t  wheel, hwheel; /* POINTER: scroll steps (+ up, + right)       */
    int32_t  width, height; /* RESIZE                                      */
    uint32_t on;            /* FOCUS, VISIBLE: 1 or 0                      */
    uint32_t reserved;
    uint64_t frame_next_ns; /* FRAME: when the next frame is composed      */
    uint64_t frame_period_ns; /* FRAME: one refresh                        */
};

/* A rectangle of a window, in its pixels. */
struct kvw_rect {
    int32_t x, y, width, height;
};

/* KVW_ABI_VERSION, and sizeof(struct kvw_event) in *event_size: a binding
 * built against another layout stops before its first window. */
uint32_t kvw_abi(uint32_t *event_size);
/* KEY_COUNT (abi/input.h): a binding's table of key codes must have as
 * many, or the numbers moved. */
uint32_t kvw_key_count(void);

/* The name of error `code` (positive or negative: "ENOENT"), for messages. */
const char *kvw_error_name(int code);

/* Connect to the desktop now (or take the screen when there is none);
 * the first kvw_open does it anyway. */
int kvw_connect(void);

/* True when there is no desktop and the one window is the whole screen. */
int kvw_standalone(void);

/* Open a window: title (UTF-8, cut to fit), width x height pixels of
 * contents (WM_WINDOW_MIN_SIDE .. WM_WINDOW_MAX_SIDE; a smaller size is
 * raised to the least, a bigger one refused), KVW_* flags. Its number in
 * *window (never 0, never reused while the program runs). */
int kvw_open(const char *title, int32_t width, int32_t height, uint32_t flags,
             uint32_t *window);

/* Close it. Its queued events are forgotten; its number is refused from
 * now on. A number that is not open: nothing happens. */
void kvw_close(uint32_t window);

/* The size of the window's contents now (it changes with KVW_EVENT_RESIZE). */
int kvw_size(uint32_t window, int32_t *width, int32_t *height);

/*
 * Show a picture: `pixels` (0x00RRGGBB, the top byte ignored), width x
 * height of them with `stride` pixels from one row to the next, is copied
 * into the window from its top left corner - cut to the window's size,
 * the rest of the window left as it was - and shown. `rects` (count of
 * them, in the picture's pixels) limit the copy and the update to what
 * changed; NULL or 0 means all of it. Paced as wm_window_present: the
 * desktop is sent the update when it is ready for it (during kvw_wait).
 */
int kvw_present(uint32_t window, const uint32_t *pixels, int32_t width, int32_t height,
                int32_t stride, const struct kvw_rect *rects, size_t count);

int kvw_set_title(uint32_t window, const char *title);
int kvw_set_size(uint32_t window, int32_t width, int32_t height);
int kvw_set_fullscreen(uint32_t window, int on);
/* enum wm_cursor (wm/cursor.h). */
int kvw_set_cursor(uint32_t window, uint32_t cursor);
/* One KVW_EVENT_FRAME after the next frame the window is seen in. */
int kvw_request_frame(uint32_t window);

/* The screen's size and the height above the taskbar (valid once a
 * window is open). */
int kvw_screen(int32_t *width, int32_t *height, int32_t *work_height);
/* The person's scale, in per cent (100..200); 100 without a desktop. And
 * whether they chose the dark look (1) or the light one (0). */
uint32_t kvw_scale(void);
int kvw_dark(void);
/* The screen's refresh period in ns. */
uint64_t kvw_frame_period_ns(void);

/*
 * Wait up to timeout_ms (0: just look; UINT64_MAX: no limit) for an
 * event: 1 (in *out), 0 (the time passed), 2 (the wake pipe `wake` was
 * written to: see below), or a negative error (-EPIPE: the desktop went
 * away while windows were open). Events of windows not opened through
 * this layer are passed over. With no window of this layer open, nothing
 * can come from the desktop: it waits for the wake pipe or the time only
 * (never -EPIPE: closing the last window and opening another is fine;
 * -EINVAL for no pipe and no limit). Without a desktop (the whole screen
 * taken) the wake pipe is not watched (wm.h's rule): the caller waits in
 * short slices then and empties the pipe itself (kvw_wake_drain).
 */
int kvw_wait(struct kvw_event *out, uint64_t timeout_ms, int wake);

/* The wake pipe: kvw_wake_open makes it (two handles, non-blocking);
 * kvw_wake writes one byte (a full pipe is a wake already pending: 0);
 * kvw_wake_drain empties it after kvw_wait returned 2. */
int kvw_wake_open(int *read_end, int *write_end);
int kvw_wake(int write_end);
void kvw_wake_drain(int read_end);

/* Golden pictures (golden.h) of a program's own picture: the hash, and
 * the check against `expected` (also saved as APP-NAME.bmp when an output
 * folder is set; the folder text must stay valid while checks run). */
uint64_t kvw_golden_hash(const uint32_t *pixels, int32_t width, int32_t height, int32_t stride);
int kvw_golden_check(const char *app, const char *name, const uint32_t *pixels, int32_t width,
                     int32_t height, int32_t stride, uint64_t expected);
void kvw_golden_set_output(const char *folder);

#endif
