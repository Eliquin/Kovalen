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
 *     every call with one lock, and wakes the waiting thread to get it);
 *   - text a binding must copy (dropped files' paths, a chosen file's
 *     path) handed out one string at a time into the caller's buffer
 *     (kvw_event_path), and the clipboard's contents in memory the caller
 *     frees with kvw_free - never a pointer into the library's own state.
 *
 * Not thread-safe, like wm.h: the caller serialises all calls - except
 * the clipboard's (kvw_clipboard_*, kvw_free), which touch none of the
 * window library's state (the clipboard is the kernel's) and may be
 * called from any thread at any time.
 * Return values: 0 (or a count), or a negative error (-EINVAL, -ENOENT,
 * -EPIPE when the desktop is gone, the library's own errors).
 */
#ifndef WM_WM_FLAT_H
#define WM_WM_FLAT_H

#include <stddef.h>
#include <stdint.h>

/* The version of this interface; a binding refuses any other. 2: the
 * golden pictures (kvw_golden_*). 3: the clipboard (kvw_clipboard_*),
 * drag and drop (KVW_EVENT_DRAG_*, kvw_drag_*), the system file chooser
 * (kvw_choose, KVW_EVENT_CHOSEN / SAVED) and every system-wide choice
 * (kvw_choices); struct kvw_event grew at its end (K611). */
#define KVW_ABI_VERSION 3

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
    KVW_EVENT_SETTINGS,     /* the person's choices changed: kvw_choices   */
    /* Drag and drop (wm.h "DRAG AND DROP"): files dragged over a window.
     * ENTER and OVER ask "what would a drop here do?": answer each with
     * kvw_drag_answer. The paths: kvw_event_path, right after kvw_wait. */
    KVW_EVENT_DRAG_ENTER,   /* drag, x, y, modifiers, actions, count       */
    KVW_EVENT_DRAG_OVER,    /* drag, x, y, modifiers, actions, count       */
    KVW_EVENT_DRAG_LEAVE,   /* drag: gone away, or cancelled               */
    KVW_EVENT_DROP,         /* drag, x, y, modifiers, action (the last
                               answer), count: copy or move them now       */
    KVW_EVENT_DRAG_DONE,    /* a drag this program started is over: drag,
                               action (what the target does), result        */
    /* The system file chooser's answers (window 0). */
    KVW_EVENT_CHOSEN,       /* request, status, mode; with status 0 `file`
                               and the path (kvw_event_path, index 0)       */
    KVW_EVENT_SAVED,        /* request, status: kvw_save_finish's answer    */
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
    /* Version 3. DRAG_*, DROP (x, y, modifiers above too): */
    uint32_t drag;          /* the drag's number (one per drag)            */
    uint32_t actions;       /* what its source allows: KVW_DRAG_COPY|MOVE  */
    uint32_t drag_action;   /* DROP: the last answer; DRAG_DONE: what the
                               target does (0: nothing)                    */
    uint32_t drag_result;   /* DRAG_DONE: KVW_DRAG_DROPPED or _CANCELLED   */
    uint32_t count;         /* DRAG_ENTER, OVER, DROP: how many paths;
                               CHOSEN: 1 with status 0, else 0             */
    /* CHOSEN, SAVED: */
    uint32_t request;       /* the program's number, as asked              */
    int32_t  status;        /* 0, -ECANCELED (the person said no), or an
                               error                                       */
    uint32_t mode;          /* CHOSEN: KVW_CHOOSE_OPEN, _SAVE or _FOLDER   */
    int32_t  file;          /* CHOSEN with status 0: the program's to close
                               - Open: the file, to read; Save: the empty
                               temporary file to write the whole file
                               into, then kvw_save_finish; Folder: the
                               folder. In the musl build a file descriptor
                               (close()), in the native build a Kovalen
                               handle (handle_close). Else -1.              */
    uint32_t reserved3;
};

/* Drag actions (WM_DRAG_COPY, WM_DRAG_MOVE) and a finished drag's result. */
#define KVW_DRAG_COPY       1u
#define KVW_DRAG_MOVE       2u
#define KVW_DRAG_DROPPED    1u
#define KVW_DRAG_CANCELLED  2u

/* The chooser's modes (WM_CHOOSE_OPEN, _SAVE, _FOLDER). */
#define KVW_CHOOSE_OPEN     1u
#define KVW_CHOOSE_SAVE     2u
#define KVW_CHOOSE_FOLDER   3u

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
 * The person's system-wide choices (Settings > Appearance, Accessibility,
 * Region; protocol.h struct system_choices, K481), as the desktop sent
 * them last - or, without a desktop, as saved (system_choices_load).
 * KVW_EVENT_SETTINGS says they changed. `size` is the caller's
 * sizeof(struct kvw_choices): fields only ever join at the end, and a
 * caller with a smaller struct gets the start of it. 0, or -EINVAL.
 */
struct kvw_choices {
    uint32_t serial;        /* grows by one at each change                 */
    uint32_t dark;          /* 1 the dark look, 0 the light one            */
    uint32_t accent;        /* 0 blue, 1 teal, 2 green, 3 orange, 4 red,
                               5 pink, 6 purple, 7 graphite                */
    uint32_t scale;         /* per cent, 100..200 in steps of 25           */
    uint32_t text_size;     /* per cent: 100, 125 or 150                   */
    uint32_t high_contrast; /* 1: "High contrast black" (TK9)              */
    uint32_t reduce_motion; /* 1: no animations                            */
    uint32_t focus_always;  /* 1: show the focus ring always               */
    uint32_t week_start;    /* ISO weekday: 1 Monday, 6 Saturday, 7 Sunday */
    uint32_t date_format;   /* 0 day-month-year, 1 month-day-year,
                               2 year-month-day                            */
    uint32_t temperature;   /* 0 Celsius, 1 Fahrenheit                     */
    uint32_t reserved;
};
int kvw_choices(struct kvw_choices *out, size_t size);

/*
 * The paths of the event kvw_wait gave last: DRAG_ENTER, DRAG_OVER and
 * DROP (event.count of them), CHOSEN with status 0 (one, index 0). Path
 * `index` is copied into out[size], '\0'-terminated: its length, or
 * -ERANGE (out too small: the length + 1 needed is in *needed), -ENOENT
 * (no such path: another event, an index past count, or paths no longer
 * kept), -ENOMEM (no memory was left to keep them). They are copies
 * kept here until the next kvw_wait, so other kvw_ calls in between
 * (kvw_open, kvw_choose, a drag answer...) don't spoil them.
 */
int kvw_event_path(size_t index, char *out, size_t size, size_t *needed);

/*
 * Drag and drop. A drop target answers every DRAG_ENTER and DRAG_OVER of
 * its window with kvw_drag_answer(window, event.drag, action):
 * KVW_DRAG_COPY or KVW_DRAG_MOVE (one the source allows) or 0 (no). A
 * source starts a drag with kvw_drag_start once the left button went down
 * in its window and the pointer moved with it held (absolute, canonical
 * paths; the drag's number in *drag), and is told how it ended with
 * KVW_EVENT_DRAG_DONE; kvw_drag_cancel calls it off. Errors as wm.h's.
 */
int kvw_drag_answer(uint32_t window, uint32_t drag, uint32_t action);
int kvw_drag_start(uint32_t window, const char *const *paths, size_t count, uint32_t actions,
                   uint32_t *drag);
int kvw_drag_cancel(uint32_t window, uint32_t drag);

/*
 * The system file chooser (wm.h "THE SYSTEM FILE CHOOSER"): ask the person
 * for a file to open, a place to save or a folder, over `window` (0: none).
 * `request` is the program's own non-zero number; the answer is
 * KVW_EVENT_CHOSEN with it. `start` (a folder, or Save's old path), `name`
 * (Save's suggested name) and `types` ("txt md": name endings offered)
 * may be NULL. 0 (asked), -EINVAL, -ENOENT (no such window),
 * -ENAMETOOLONG, -EBUSY (too many requests open, or this number is),
 * -ENOSYS (no desktop: the program has the whole screen).
 *
 * A Save answered with status 0: write the whole file into event.file,
 * close it, then kvw_save_finish(request, 1) puts it in place (0 throws
 * it away); KVW_EVENT_SAVED answers. The program never names the file
 * itself, so it needs no right to the folder.
 */
int kvw_choose(uint32_t window, uint32_t request, uint32_t mode, const char *start,
               const char *name, const char *types);
int kvw_save_finish(uint32_t request, int commit);

/*
 * The clipboard (clipboard.h; kept by the kernel, one for the computer).
 * May be called from any thread. The formats: KVW_CLIP_TEXT (UTF-8),
 * KVW_CLIP_FILES (absolute paths, with "cut" or copied), KVW_CLIP_IMAGE
 * (the bytes of a BMP file: decode them as untrusted).
 *
 * The puts replace the clipboard: 0, or -EINVAL (a NUL in the text, a
 * path that isn't absolute, bytes that aren't a BMP), -EFBIG (over
 * KVW_CLIP_ITEM_LIMIT, 64 MB), -ENOMEM (also: the machine hasn't the
 * memory for it now). KVW_CLIP_ITEM_MAX is version 1's 4 MB, kept for
 * apps built against it (abi/clipboard.h). Copying files also stores them as text.
 *
 * The gets give memory from the library in *data (free it with kvw_free)
 * and its size: text with a '\0' after `*size` bytes; files as `*count`
 * '\0'-terminated paths one after the other (`*size` bytes in all) and
 * whether they were cut; an image's BMP bytes. 0, or -ENOENT (nothing of
 * that format), -ENOMEM.
 */
#define KVW_CLIP_TEXT       1u
#define KVW_CLIP_FILES      2u
#define KVW_CLIP_IMAGE      3u
#define KVW_CLIP_ITEM_MAX   (4u << 20)
#define KVW_CLIP_ITEM_LIMIT (64u << 20)

int kvw_clipboard_put_text(const char *text, size_t size);
int kvw_clipboard_get_text(char **data, size_t *size);
int kvw_clipboard_put_files(const char *const *paths, size_t count, int cut);
int kvw_clipboard_get_files(char **data, size_t *size, size_t *count, int *cut);
int kvw_clipboard_put_image(const void *bmp, size_t size);
int kvw_clipboard_get_image(void **data, size_t *size);
/* Is there something of `format` (KVW_CLIP_*)? 1 or 0. */
int kvw_clipboard_has(uint32_t format);
/* Changes whenever the clipboard does (poll it to notice a copy). */
uint64_t kvw_clipboard_sequence(void);
/* Empty it if it still holds clip `sequence` (0: always): 0 or -EAGAIN. */
int kvw_clipboard_clear(uint64_t sequence);
/* Free what a kvw_clipboard_get_* gave (NULL: nothing). */
void kvw_free(void *data);

/*
 * Wait up to timeout_ms (0: just look; UINT64_MAX: no limit) for an
 * event: 1 (in *out), 0 (the time passed), 2 (the wake pipe `wake` was
 * written to: see below), or a negative error (-EPIPE: the desktop went
 * away while windows were open). Events of windows not opened through
 * this layer are passed over. With no window of this layer open and no
 * chooser request open (kvw_choose), nothing can come from the desktop:
 * it waits for the wake pipe or the time only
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
