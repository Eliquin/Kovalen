/*
 * wm.h - windows for graphical programs.
 *
 * A program asks for a window, draws into it with the gfx library, says
 * what changed, and handles events. The same program works in two places:
 *
 *   - ON THE DESKTOP (the `desktop` program is running): it gets a real
 *     window with a title bar, a taskbar button, focus, minimize...
 *   - ALONE, from the console: no desktop is running, so the "window" is
 *     the whole screen (the library opens the display and the input
 *     itself, and draws the mouse pointer).
 *
 * The program doesn't need to care which. A typical program:
 *
 *     struct wm_window *w = wm_window_open("Clock", 300, 200, 0, "app", &err);
 *     struct gfx_surface *s = wm_window_surface(w);
 *     draw(s);
 *     wm_window_present(w, NULL, 0);              // show all of it
 *     for (;;) {
 *         struct wm_event e;
 *         if (wm_wait_event(&e, TIMEOUT_FOREVER) <= 0) break;
 *         switch (e.type) {
 *         case WM_EVENT_CLOSE:   goto done;       // the user clicked X
 *         case WM_EVENT_RESIZE:  s = wm_window_surface(w); draw(s);
 *                                wm_window_present(w, NULL, 0); break;
 *         case WM_EVENT_KEY:     ...
 *         }
 *     }
 *   done:
 *     wm_window_close(w);
 *
 * Presenting is PACED: if the desktop hasn't shown the last frame yet,
 * wm_window_present remembers what changed and sends it when the desktop
 * is ready (while you wait for events). Just keep calling wm_wait_event.
 *
 * ANIMATING: DRAW ON THE FRAME CALLBACK
 * The desktop shows at most one frame per refresh of the screen (60 a
 * second, usually). A program that animates or scrolls should draw once
 * per refresh - no more (wasted), no less (stutter) - and move things by
 * the TIME that passed, not by a fixed step:
 *
 *     wm_window_animate(w, true);                 // frames, please
 *     ...
 *         case WM_EVENT_FRAME:                    // a refresh is coming
 *             step(e.frame.next_ns);              // where things are then
 *             draw(s);  wm_window_present(w, &changed, 1);
 *             break;
 *         case WM_EVENT_VISIBLE: ...              // no frames while hidden
 *     ...
 *     wm_window_animate(w, false);                // still again: no cost
 *
 * WM_EVENT_FRAME comes once per frame the desktop composes while the
 * window can be seen (never while minimized or covered), and a program
 * that draws slower than the screen simply gets the next one when it is
 * ready - the frames never pile up. One frame on its own:
 * wm_window_request_frame(). Standalone, the library makes the frames
 * itself at the screen's rate.
 *
 * THE WINDOW LIST
 * wm_list_windows, wm_watch_windows and wm_window_control see and steer
 * every top-level window of the session (a task manager, a dock): the
 * rules are in protocol.h. They need the desktop (-ENOENT standalone).
 *
 * Not thread-safe (Kovalen programs have one thread).
 */
#ifndef WM_WM_H
#define WM_WM_H

#include <stdint.h>
#include <stdbool.h>
#include "gfx/gfx.h"
#include "abi/input.h"
#include "wm/protocol.h"

struct wm_window;

enum wm_event_type {
    WM_EVENT_KEY = 1,       /* input: a key went down, up, or repeated     */
    WM_EVENT_POINTER,       /* input: the pointer moved/clicked/scrolled   */
    WM_EVENT_FOCUS,         /* on: the window is now the active one        */
    WM_EVENT_CLOSE,         /* the user wants the window closed            */
    WM_EVENT_RESIZE,        /* new size: get the surface again, redraw ALL */
    WM_EVENT_VISIBLE,       /* on: shown; off: minimized (stop animating)  */
    WM_EVENT_GONE,          /* the desktop is gone, or the user took the
                               screen back: nothing more will work; exit */
    WM_EVENT_TRAY,          /* a tray icon was clicked: tray_id, button     */
    WM_EVENT_FRAME,         /* a frame callback: draw now (frame)           */
    WM_EVENT_WINDOW_LIST,   /* a watched window changed: change, entry (or
                               WM_CHANGE_LIST_AGAIN: some were lost)       */
    WM_EVENT_ATTENTION,     /* secure screen only: Ctrl+Alt+Del was pressed */
    WM_EVENT_TRAY_MENU,     /* a tray icon's menu item was chosen: tray_id, item */
    WM_EVENT_SUMMON,        /* the person asked for us (Ctrl+Space): show up */
    /* Drag and drop (see "DRAG AND DROP" below): `drag` says more. */
    WM_EVENT_DRAG_ENTER,    /* files are dragged over the window: answer   */
    WM_EVENT_DRAG_OVER,     /* ... they moved, or Ctrl/Shift changed: answer */
    WM_EVENT_DRAG_LEAVE,    /* ... they went away (or the drag was cancelled) */
    WM_EVENT_DROP,          /* ... they were dropped here: copy or move them */
    WM_EVENT_DRAG_DONE,     /* a drag we started is over (drag.result)      */
    WM_EVENT_SETTINGS,      /* the person's system-wide choices changed:
                               wm_system_choices (window NULL)          */
    WM_EVENT_CHOSEN,        /* the answer to wm_choose: choose (window NULL) */
    WM_EVENT_SAVED,         /* the answer to wm_save_finish: choose.request,
                               choose.status (window NULL)               */
    WM_EVENT_MENUBAR,       /* the panel shows our menu bar (menubar.count
                               > 0, menubar.x) or stops (count 0)       */
    WM_EVENT_MENU_OPEN,     /* open menu menubar.index at menubar.x[it]
                               (-1: close our menus)                    */
    WM_EVENT_KEY_TARGET,    /* the on-screen keyboard only: where its keys
                               go now, or why not (keys)                */
    WM_EVENT_MAGNIFIER,     /* the Magnifier only: the lens as shown, or
                               why not (magnifier; window 0)            */
    WM_EVENT_SNIP,          /* Snip only: the person's snip, or why none
                               (snip; window 0)                         */
    WM_EVENT_ISLAND,        /* one of our live islands: a button pressed,
                               closed, hidden, ended or refused (island;
                               window NULL; K1310 step 2)               */
    WM_EVENT_MEDIA,         /* our media session: a control pressed by the
                               person, or a SET/ART refused (media; window
                               NULL; K1310 step 3)                      */
};

/* WM_EVENT_MEDIA (protocol.h, MEDIA SESSIONS): checked by the library. */
struct wm_media_event {
    uint32_t what;                  /* WM_MEDIA_EV_*                        */
    uint32_t origin;                /* WM_MEDIA_FROM_ISLAND / _KEY          */
    uint32_t position_ms;           /* SEEK: where to                       */
    int32_t  error;                 /* REFUSED: a negative errno            */
    uint32_t rule;                  /* REFUSED: enum wm_media_rule          */
};

/* WM_EVENT_ISLAND (protocol.h, LIVE ISLANDS): checked by the library. */
struct wm_island_event {
    uint32_t id;                    /* 0 .. WM_ISLANDS_PER_PROGRAM - 1      */
    uint32_t what;                  /* WM_ISLAND_EV_*                       */
    uint32_t button;                /* BUTTON: 0 or 1                       */
    int32_t  error;                 /* REFUSED: a negative errno            */
    uint32_t rule;                  /* REFUSED: enum wm_island_rule         */
};

/* WM_EVENT_SNIP (protocol.h, SNIP): checked and '\0'-ended by the
 * library. On WM_SNIP_OK `pixels` points to width x height pixels (rows
 * of `width`, top to bottom), mapped READ-only by the library: valid
 * until wm_snip_release() or the next WM_EVENT_SNIP - copy them out. */
#define WM_SNIP_SIDE_MAX  16384
struct wm_snip_info {
    uint32_t        result;         /* enum wm_snip_result                  */
    uint32_t        mode;           /* enum wm_snip_mode (OK)               */
    int32_t         width, height;  /* 1 .. WM_SNIP_SIDE_MAX (OK; else 0)   */
    const uint32_t *pixels;         /* OK only; else NULL                   */
    char            text[WM_SNIP_TEXT_MAX]; /* the result in words          */
};

/* WM_EVENT_MAGNIFIER (protocol.h, THE MAGNIFIER): checked and '\0'-ended
 * by the library. */
struct wm_magnifier_info {
    uint32_t on;                    /* the lens is shown                    */
    uint32_t reason;                /* enum wm_mag_reason (WM_MAG_OK)       */
    int32_t  width, height;         /* the view                             */
    uint32_t zoom_pct;              /* 100 .. 3200                          */
    char     text[WM_MAG_TEXT_MAX]; /* the reason in words                  */
};

/* WM_EVENT_KEY_TARGET (protocol.h, THE ON-SCREEN KEYBOARD): checked and
 * '\0'-ended by the library. */
struct wm_keys_info {
    uint32_t reason;                /* enum wm_keys_reason (WM_KEYS_ON: on) */
    uint32_t modifiers;             /* MOD_* the desktop holds for us       */
    uint32_t refused_key;           /* a refusal's key, or 0                */
    int32_t  dock_height;           /* the bottom edge kept for us (0: none) */
    char     title[WM_TITLE_MAX];   /* WM_KEYS_ON: where keys go            */
    char     text[WM_KEYS_TEXT_MAX];/* the reason in words                  */
};

/* WM_EVENT_MENUBAR / WM_EVENT_MENU_OPEN (Kovalen Look, protocol.h). The
 * x of each title's menu, in the window's pixels, as the last MENUBAR
 * event gave them (kept by the library, so MENU_OPEN has them too). */
struct wm_menubar_info {
    uint32_t count;                 /* 0: the window is out of the look     */
    int32_t  index;                 /* MENU_OPEN: the title, or -1          */
    int32_t  top;                   /* the menus' top, in the window        */
    int32_t  x[WM_MENUBAR_MAX];
};

/* WM_EVENT_CHOSEN / WM_EVENT_SAVED (TK5a; protocol.h WM_CHOOSE). With
 * status 0, CHOSEN gives `path` and `handle`, which is now the program's
 * to close: Open - the file (read); Folder - the folder; Save - the
 * empty temporary file to write the whole file into, then
 * wm_save_finish. `path` belongs to the library and stays valid until
 * two more CHOSEN events have been taken. Answers are never dropped from
 * a full queue. */
struct wm_choose_info {
    uint32_t    request;            /* the program's number, as asked       */
    int32_t     status;             /* 0, -ECANCELED, or another error      */
    uint32_t    mode;               /* WM_CHOOSE_OPEN, _SAVE, _FOLDER or
                                       _ROOT (a status only)               */
    int         handle;             /* CHOSEN with status 0; else -1        */
    const char *path;               /* CHOSEN with status 0; else ""        */
};

/* WM_EVENT_DRAG_*: what is dragged and where. `paths` (count of them,
 * absolute and checked) belong to the library: they stay valid until the
 * program has taken two newer drags' ENTER events - plenty to handle a
 * DROP - and are NULL (count 0) in the rare event that is not so. */
struct wm_drag_info {
    uint32_t           id;              /* the drag (one per drag)          */
    int32_t            x, y;            /* the pointer, in the contents     */
    uint32_t           modifiers;       /* MOD_* now                        */
    uint32_t           actions;         /* what the source allows           */
    uint32_t           action;          /* DROP: the target's last answer;
                                           DRAG_DONE: what the target does */
    uint32_t           result;          /* DRAG_DONE: WM_DRAG_DROPPED or
                                           WM_DRAG_CANCELLED                */
    size_t             count;
    const char *const *paths;
};

/* WM_EVENT_FRAME: see WM_EV_FRAME in protocol.h. Monotonic nanoseconds. */
struct wm_frame_info {
    uint64_t frame;                 /* the desktop's frame number           */
    uint64_t time_ns;               /* when that frame reached the screen   */
    uint64_t period_ns;             /* one refresh                          */
    uint64_t next_ns;               /* when the next frame is composed: draw
                                       for this moment                     */
};

struct wm_event {
    enum wm_event_type type;
    struct wm_window  *window;      /* NULL for WM_EVENT_GONE               */
    /* KEY and POINTER. For the pointer, x and y are relative to the
     * window's contents. */
    struct input_event input;
    bool               on;          /* FOCUS, VISIBLE                       */
    int32_t            width, height;   /* RESIZE                           */
    uint32_t           tray_id;         /* TRAY: which of our icons          */
    uint32_t           button;          /* TRAY: BUTTON_LEFT / RIGHT / MIDDLE */
    uint32_t           item;            /* TRAY_MENU: which item             */
    struct wm_frame_info frame;         /* FRAME                             */
    uint32_t           change;          /* WINDOW_LIST: WM_CHANGE_*          */
    struct wm_window_entry entry;       /* WINDOW_LIST: the window, now      */
    struct wm_drag_info drag;           /* DRAG_*, DROP                      */
    struct wm_choose_info choose;       /* CHOSEN, SAVED                     */
    struct wm_menubar_info menubar;     /* MENUBAR, MENU_OPEN                */
    uint32_t           input_origin;    /* KEY, POINTER: WM_INPUT_FROM_*     */
    struct wm_keys_info keys;           /* KEY_TARGET                        */
    struct wm_magnifier_info magnifier; /* MAGNIFIER                         */
    struct wm_snip_info snip;           /* SNIP                              */
    struct wm_island_event island;      /* ISLAND                            */
    struct wm_media_event media;        /* MEDIA                             */
};

/*
 * Open a window of width x height pixels of contents. `flags` are
 * WM_FLAG_* (RESIZABLE; FLIP: whole frames, below); `icon` names a picture in /res for the taskbar ("image" for
 * /res/image.bmp), or NULL. Returns NULL with *error set on failure
 * (-ENOMEM, -EBUSY: full screen and the screen is taken; -EMFILE: the
 * program has WM_WINDOWS_PER_PROGRAM windows open; -EDQUOT: their
 * pixels would pass its budget, WM_PROGRAM_SCREENS...). Standalone,
 * the window is the whole screen whatever size was asked; only one.
 */
struct wm_window *wm_window_open(const char *title, int32_t width, int32_t height,
                                 uint32_t flags, const char *icon, int *error);

/* Close it (its buffer is freed; the surface pointer becomes invalid).
 * Closing the last window also disconnects from the desktop. */
void wm_window_close(struct wm_window *window);

/* The desktop's id for the window (as in the window list); 0 standalone. */
uint32_t wm_window_id(struct wm_window *window);

/* Where to draw. Changes after WM_EVENT_RESIZE: ask again then. */
struct gfx_surface *wm_window_surface(struct wm_window *window);

/* Show what changed: `count` rectangles, or all of it (rects NULL, count
 * 0). 0, or -EPIPE if the desktop or the screen is gone. */
int wm_window_present(struct wm_window *window, const struct gfx_rect *rects, size_t count);

/*
 * WHOLE FRAMES: WM_FLAG_FLIP (protocol.h, WM_FLIP). For a program that
 * redraws ALL of its window every frame - a video player, a game. Its
 * window has two frames in the shared memory and no private copy: the
 * surface is the frame the desktop is not showing, so the picture goes
 * from the program's drawing to the screen without a copy in the program
 * (a 1920x1080 frame is 8 MB). wm_window_present shows the whole surface
 * (rects are ignored) and hands the program the other frame - but it
 * may draw into it only once wm_window_ready() says so (the desktop
 * has taken the flip; until then it may still be reading that frame).
 * Present returns -EBUSY when it isn't. Drawing on WM_EVENT_FRAME needs no
 * check: the frame's answer comes after the flip was shown. After a
 * present the surface (the same pointer) describes the other frame,
 * which holds the picture before last, not the last one: draw all of
 * it. Standalone the flag changes nothing (ready is always true).
 */
bool wm_window_ready(struct wm_window *window);

/* Full screen (protocol.h, WM_FULLSCREEN) for a WM_FLAG_RESIZABLE window,
 * or (on = false) back to its frame. The answer is a WM_EVENT_RESIZE to
 * the screen's size (and back). Standalone the window is the screen
 * already: 0, nothing changes. */
int wm_window_set_fullscreen(struct wm_window *window, bool on);

/* Change the title bar's text (UTF-8; cut to WM_TITLE_MAX - 1 bytes). */
int wm_window_set_title(struct wm_window *window, const char *title);

/* Kovalen Look: our menu bar's titles, for the panel to show while the
 * window is maximized (protocol.h, KOVALEN LOOK). `count` up to
 * WM_MENUBAR_MAX (0: none); texts are cut to WM_MENU_TEXT_MAX - 1 bytes
 * on a whole letter, unknown flags dropped. Sent only when it differs
 * from the last one sent for the window. 0, -EINVAL, or -EPIPE. */
int wm_window_set_menubar(struct wm_window *window, const struct wm_menu_title *titles,
                          uint32_t count);

/* Ask for the contents at a new size (pixels): a WM_EVENT_RESIZE answers
 * if it changed. The desktop keeps the window on the screen, and leaves a
 * maximized or full-screen one as it is. 0 when standalone (the window is
 * the screen). -EINVAL for a size below WM_WINDOW_MIN_SIDE. */
int wm_window_set_size(struct wm_window *window, int32_t width, int32_t height);

/* Wait up to timeout_ms (0: just look; TIMEOUT_FOREVER) for an event.
 * 1 (an event in *out), 0 (timeout), or a negative error. */
int wm_wait_event(struct wm_event *out, uint64_t timeout_ms);
/* The same, also watching handle `extra` of the program's own (a
 * terminal, a port): 2 when it is ready - readable or hung up, in
 * *extra_ready (HANDLE_*) - before the next event. Window events still
 * waiting are kept for the next call. Only with a desktop (not
 * standalone, where `extra` is not watched). */
int wm_wait_event_or(struct wm_event *out, uint64_t timeout_ms, int extra,
                     uint32_t *extra_ready);
/* The same for several handles (the Terminal's tabs): 2 when any of
 * extras[0..count) is ready; extra_ready[i] (count entries) says which.
 * At most WM_WAIT_EXTRA_MAX handles. */
#define WM_WAIT_EXTRA_MAX 16
int wm_wait_event_any(struct wm_event *out, uint64_t timeout_ms, const int *extras,
                      size_t count, uint32_t *extra_ready);

/* A notification: a toast in the corner of the desktop, kept in the
 * panel bell's list. Needs no window. 0, or -ENOENT when there is no
 * desktop to show it. */
int wm_notify(const char *title, const char *body, const char *icon);

/* Lock the screen now, as Super+L does (Settings' "Lock Now"). Needs no
 * window. 0, or -ENOENT when there is no desktop. */
int wm_lock_screen(void);

/* The secure screen (login --secure) only, before wm_window_open: take
 * the screen and the input over the desktop (DISPLAY_OPEN_SECURE and
 * INPUT_OPEN_SECURE), never as a desktop window. */
void wm_set_secure(bool on);

/*
 * The panel's tray: a small icon for a program that keeps running in the
 * background. `id` is the program's own number for it (0 ..
 * WM_TRAY_PER_PROGRAM - 1); setting it again changes the icon or the
 * tooltip. `icon` names a picture in /res like wm_window_open's. Clicks
 * arrive as WM_EVENT_TRAY (window NULL). A program with tray icons stays
 * connected to the desktop even with no window open, so it can wait for
 * them with wm_wait_event. -ENOENT: there is no desktop (no tray).
 */
int wm_tray_set(uint32_t id, const char *icon, const char *tooltip);

/*
 * LIVE ISLANDS (protocol.h has the rules; docs/NOTIFICATIONS.md 9): a
 * notification the program keeps and changes in place - a copy's
 * progress, a reminder with buttons. `id` is the program's own number
 * (0 .. WM_ISLANDS_PER_PROGRAM - 1); setting it again updates the same
 * island (no new pop-up, the same place; shown at most
 * WM_ISLAND_REDRAW_HZ times a second). Button presses, X and its end come
 * back as WM_EVENT_ISLAND (window NULL); after CLOSED or ENDED the id is
 * free. A program with islands stays connected, like one with tray icons.
 *
 *   struct wm_island i = { .kind = WM_ISLAND_PROGRESS, .flags = WM_ISLAND_ONGOING,
 *                          .progress = 640, .seconds_left = 180,
 *                          .title = "Copying 3 files", .icon = "transfers",
 *                          .buttons = { "Stop" } };
 *   wm_island_set(0, &i);
 *
 * Texts are refused, never cut: -E2BIG for one longer than its field
 * (WM_ISLAND_TITLE_MAX ... less the '\0'), -EINVAL for anything
 * wm_island_check refuses (wm_island_build says which rule), -ENOENT
 * without a desktop. NULL texts are "". The desktop may still refuse
 * (its limit, the person's per-app switch): WM_EVENT_ISLAND, REFUSED.
 * wm_island_clear: off the screen now (the bell's list keeps it); 0 for
 * an id we have no island under.
 */
struct wm_island {
    uint8_t     kind;               /* WM_ISLAND_MESSAGE / PROGRESS / REMINDER */
    uint8_t     flags;              /* WM_ISLAND_ONGOING | WM_ISLAND_URGENT */
    uint16_t    progress;           /* PROGRESS: 0..1000 or WM_ISLAND_BUSY;
                                       ignored for the other kinds          */
    uint32_t    seconds_left;       /* PROGRESS: 1..WM_ISLAND_SECONDS_MAX;
                                       0 = unknown (none shown)             */
    const char *title, *body, *icon;
    const char *buttons[WM_ISLAND_BUTTONS];
};
int wm_island_set(uint32_t id, const struct wm_island *island);
int wm_island_clear(uint32_t id);
/* The message wm_island_set would send, checked: 0, -E2BIG, -EINVAL with
 * *rule (may be NULL) the rule broken. For tools (`notify`) that want to
 * say exactly what is wrong before connecting. */
int wm_island_build(uint32_t id, const struct wm_island *island, struct wm_island_set *out,
                    uint32_t *rule);
/*
 * MEDIA SESSIONS (protocol.h has the rules; docs/NOTIFICATIONS.md 10):
 * what the program plays, shown by the desktop as the media island, with
 * the person's presses of its controls and of the media keys coming back
 * as WM_EVENT_MEDIA (window NULL). Send a SET whenever something in it
 * changes - the state, the track, a seek; the desktop moves the position
 * on by itself while playing, so the position is no reason to send. A SET
 * equal to the last one sent is not sent again. A program with a session
 * stays connected, like one with tray icons.
 *
 *   struct wm_media m = { .state = WM_MEDIA_PLAYING, .track = 7,
 *                         .controls = WM_MEDIA_CAN_PLAY_PAUSE | WM_MEDIA_CAN_NEXT,
 *                         .position_ms = 83000, .length_ms = 214000,
 *                         .title = "Northern Lights", .artist = "The Quiet Hours" };
 *   wm_media_set(&m);
 *
 * The title, artist and album are fitted, never refused for their bytes
 * (they come from a file's tags): cut at a character's start to fit their
 * field, and anything not clean UTF-8, or a control, becomes U+FFFD. The
 * icon is refused, never cut (-E2BIG). -EINVAL for anything
 * wm_media_check refuses (wm_media_build says which rule: an empty title,
 * a bad state or time), -ENOENT without a desktop, or the port's error (-EAGAIN: the
 * desktop is busy - send again at the next change). wm_media_art copies
 * a picture (at most WM_MEDIA_ART_MAX a side; NULL pixels: none) into new
 * shared memory and sends it for `track`. wm_media_clear ends the session
 * (0 if there is none; the port's error, -EAGAIN, if the desktop was too
 * busy: the session still stands - call it again).
 */
struct wm_media {
    uint8_t     state;              /* WM_MEDIA_PLAYING / PAUSED / STOPPED  */
    uint8_t     controls;           /* WM_MEDIA_CAN_*                       */
    uint32_t    track;
    uint32_t    position_ms, length_ms;     /* length 0: unknown            */
    const char *title, *artist, *album, *icon;
};
int wm_media_set(const struct wm_media *media);
int wm_media_build(const struct wm_media *media, struct wm_media_set *out, uint32_t *rule);
int wm_media_art(uint32_t track, const uint32_t *pixels, int32_t width, int32_t height,
                 int32_t stride);
int wm_media_clear(void);
int wm_tray_remove(uint32_t id);
/* The icon's right-click menu, drawn by the desktop (protocol.h,
 * WM_TRAY_MENU): up to WM_TRAY_MENU_ITEMS items; the one chosen comes
 * back as WM_EVENT_TRAY_MENU. Set the icon first. count 0: no menu (the
 * right click is a WM_EVENT_TRAY again). */
int wm_tray_menu(uint32_t id, const struct wm_tray_menu_item *items, size_t count);

/* The pointer's shape over the window's contents (enum wm_cursor in
 * wm/cursor.h): a column edge's left-right arrows, a text field's
 * I-beam. Sent only when it changes. 0, or -EINVAL. */
int wm_window_set_cursor(struct wm_window *window, uint32_t cursor);

/*
 * Frame callbacks. wm_window_request_frame: one WM_EVENT_FRAME after the
 * next frame in which the window can be seen. wm_window_animate(w, true):
 * keep them coming - the next is asked for each time the program comes
 * back to wm_wait_event after handling one (so it never gets frames
 * faster than it draws them); false stops. 0 or -EINVAL / -EPIPE.
 */
int wm_window_request_frame(struct wm_window *window);
int wm_window_animate(struct wm_window *window, bool on);
/* The screen's refresh period in ns (16 666 666 at 60 Hz). Valid once a
 * window is open; a guess of 60 Hz before. */
uint64_t wm_frame_period_ns(void);

/*
 * The window list (protocol.h has the rules: same user, or root).
 * wm_list_windows: up to `max` windows, oldest first; the count, or a
 * negative error. wm_watch_windows(true): WM_EVENT_WINDOW_LIST events
 * (window NULL) for every change from now on; the program stays
 * connected while watching. If some were lost (the program was too busy
 * to read them), one event with change WM_CHANGE_LIST_AGAIN and an empty
 * entry comes instead, and the changes queued before it are dropped:
 * call wm_list_windows then, and apply the changes after it as usual
 * (a watcher starts the same way: watch, then list).
 * wm_window_control: WM_ACTION_ACTIVATE / MINIMIZE / RESTORE / CLOSE
 * (polite) on window `id`; 0, -ENOENT, -EPERM, -EINVAL. All: -ENOENT
 * without a desktop.
 */
long wm_list_windows(struct wm_window_entry *out, size_t max);
int  wm_watch_windows(bool on);
int  wm_window_control(uint32_t id, uint32_t action);
/* The desktop's frame statistics (protocol.h, struct wm_ev_stats). */
int  wm_desktop_stats(struct wm_ev_stats *out);

/*
 * DRAG AND DROP (protocol.h has the whole story): files dragged from one
 * window to another, as paths. The program a drop lands on copies or
 * moves them itself (Files' rules: user/fileops/fileops.h, drop_decide).
 *
 * The source: once the left button went down in its window and the
 * pointer moved a few pixels with it held, wm_drag_start(w, paths, count,
 * WM_DRAG_COPY | WM_DRAG_MOVE, &id). 0 when the desktop took it - from
 * then on the window gets no pointer input until WM_EVENT_DRAG_DONE (so
 * forget the press) - or -EPERM (the button isn't held, or went down in
 * another window), -EBUSY (another drag), -E2BIG (more than
 * WM_DRAG_SHARED_PATHS_MAX paths or WM_DRAG_SHARED_BYTES_MAX bytes; a
 * list over WM_DRAG_PATHS_MAX / WM_DRAG_BYTES_MAX travels in shared
 * memory, a smaller one in pieces), -ENOMEM, -EINVAL /
 * -ENAMETOOLONG (a path that isn't absolute and canonical),
 * -ECANCELED (the button went up meanwhile), -ENOENT (no desktop).
 * wm_drag_cancel() calls it off.
 *
 * The target: WM_EVENT_DRAG_ENTER and WM_EVENT_DRAG_OVER ask "what would
 * a drop here do?": answer each with wm_drag_answer(w, drag.id, action)
 * - WM_DRAG_COPY, WM_DRAG_MOVE or 0 (no) - and show where it would go.
 * WM_EVENT_DRAG_LEAVE: stop showing it. WM_EVENT_DROP: do it (drag.action
 * is the last answer; look again - the files may have changed).
 */
int wm_drag_start(struct wm_window *window, const char *const *paths, size_t count,
                  uint32_t actions, uint32_t *drag_id);
int wm_drag_cancel(struct wm_window *window, uint32_t drag_id);
int wm_drag_answer(struct wm_window *window, uint32_t drag_id, uint32_t action);
/* wm_drag_path_check / wm_drag_paths_check: in protocol.h (the desktop
 * checks with them too). */

/*
 * THE ON-SCREEN KEYBOARD (protocol.h has the rules). wm_key_send: type
 * `key` (enum key_code) - KEY_ACTION_PRESS, _REPEAT or _RELEASE - into
 * the window that has the keys; `window` is the program's own window
 * opened with WM_FLAG_NO_FOCUS. Only the system's /bin/vkeyboard started
 * by the desktop is listened to; a refusal comes back as
 * WM_EVENT_KEY_TARGET. wm_window_dock: keep the bottom `height` pixels of
 * the screen for that window (0: float again); the answer is a
 * WM_EVENT_KEY_TARGET (keys.dock_height) and a WM_EVENT_RESIZE. Both 0
 * when sent, -EINVAL, -ENOSYS (standalone), -EPIPE.
 * wm_keyboard_start: ask the desktop to start the on-screen keyboard (or
 * show it), WM_KEYBOARD_AS_SAVED / _DOCKED / _FLOATING. Needs no window:
 * 0, -EINVAL, or -ENOENT when there is no desktop.
 */
/* MOVING BY THE BODY (protocol.h, WM_MOVE_START; K786): the desktop moves
 * `window` with the person's pointer while the left button stays held -
 * only when the press that holds it was in this window's contents (else
 * ignored, with no answer). 0 when sent, -EINVAL, -ENOSYS, -EPIPE. */
int wm_window_move_start(struct wm_window *window);
int wm_key_send(struct wm_window *window, uint32_t key, uint32_t action);
int wm_window_dock(struct wm_window *window, int32_t height);
int wm_keyboard_start(uint32_t how);

/*
 * THE MAGNIFIER (protocol.h has the rules). wm_magnify: the lens on (1)
 * or off (0), its view width x height pixels and zoom_pct (100 = 1x ..
 * 3200 = 32x). Only the system's /bin/magnifier started by the desktop
 * is listened to; the answer (and any later change, as Super+Esc) comes
 * as WM_EVENT_MAGNIFIER. 0 when sent, -EINVAL (out of range), -ENOSYS
 * (standalone: no desktop to draw a lens), -EPIPE.
 */
int wm_magnify(uint32_t on, int32_t width, int32_t height, uint32_t zoom_pct);

/*
 * SNIP (protocol.h has the rules). wm_snip: ask the desktop to let the
 * person snip, the bar starting at `mode` (enum wm_snip_mode), after
 * delay_s seconds (0 .. WM_SNIP_DELAY_MAX). Only the system's /bin/snip
 * started by the desktop is listened to; the answer comes as
 * WM_EVENT_SNIP. 0 when sent, -EINVAL, -ENOSYS (standalone), -EPIPE.
 * wm_snip_release: unmap the last snip's pixels (safe to call any time).
 */
int  wm_snip(uint32_t mode, uint32_t delay_s);
void wm_snip_release(void);

/* True if running without the desktop (the window is the screen). */
bool wm_standalone(void);

/* The screen's size, and the height above the taskbar (the whole screen
 * when standalone). Valid once a window is open. */
void wm_screen_size(int32_t *width, int32_t *height, int32_t *work_height);

/* The person's system-wide choices (system_prefs.h) as the desktop sent
 * them last; WM_EVENT_SETTINGS says they changed. False when standalone
 * (no desktop to ask): read them with system_choices_load() then. */
bool wm_system_choices(struct system_choices *out);

/* Connect to the desktop now (or take the screen when there is none), as
 * the first wm_window_open would: to know wm_system_choices before
 * working out a window's size. 0, or the error the open would give. */
int wm_connect(void);

/*
 * THE SYSTEM FILE CHOOSER (TK5a; protocol.h WM_CHOOSE). Ask the person
 * for a file to open (WM_CHOOSE_OPEN), one to save (WM_CHOOSE_SAVE) or a
 * folder (WM_CHOOSE_FOLDER), in the system's chooser over `window` (or
 * NULL). `request` is the program's own non-zero number for it; the
 * answer comes later as WM_EVENT_CHOSEN with the same number. `start`: a
 * folder, or Save's old path (NULL: where this program last chose);
 * `name`: Save's suggested name (NULL: none); `types`: name endings to
 * offer, "txt md" (NULL: any). 0 (asked), -EINVAL (a bad argument),
 * -ENAMETOOLONG, -EBUSY (WM_CHOOSE_OPEN_MAX requests open, or this number
 * is open already), -ENOSYS (no desktop: the program has the whole
 * screen), or the desktop's error.
 */
int wm_choose(struct wm_window *window, uint32_t request, unsigned mode, const char *start,
              const char *name, const char *types);
/*
 * ROOT WORK (TK5c; protocol.h "ROOT WORK"). Ask the system's root dialog
 * to do one of the system's root jobs (WM_ROOT_INSTALL_APP with the
 * .kapp's absolute path; WM_ROOT_UNINSTALL_APP, _CREATE_ACCOUNT or
 * _DELETE_ACCOUNT with the name; `option`: delete the app's data or the
 * account's home too; K539: WM_ROOT_RUN_PROGRAM with the command line,
 * its program a full /bin path, started detached). The person types root's password on the
 * kernel's secure screen (K1400) - never in the program or any window. The answer is WM_EVENT_CHOSEN with mode WM_CHOOSE_ROOT and
 * a status only (0 done, -ECANCELED, -EIO the job failed and the dialog
 * said why). Errors as wm_choose's.
 */
int wm_ask_root(struct wm_window *window, uint32_t request, unsigned action,
                const char *argument, bool option);
/* A Save answered with status 0: put the written file in place (commit)
 * or throw it away. Close the save's handle first: the file can't be
 * put in place (or thrown away) while it is open, and a commit then
 * fails with -EBUSY. The answer comes as WM_EVENT_SAVED. 0, -EINVAL (not
 * an open Save), or the desktop's error. */
int wm_save_finish(uint32_t request, bool commit);

/* The chooser's own side (/bin/portalk only: the desktop ignores these
 * from any other program). `ticket` is from the portal's argv. Each
 * sends one message to the desktop, with or without a window open. */
int wm_portal_port(uint32_t ticket, int port);
int wm_portal_answer(uint32_t ticket, int status, const char *path, int handle,
                     uint32_t rights);
int wm_portal_saved(uint32_t ticket, int status);
/* The root dialog's answer: a status only (0, -ECANCELED, -EIO, ...). */
int wm_portal_root_answer(uint32_t ticket, int status);

/* Does shared memory `handle` hold a window buffer of these sizes
 * (frames: 1, or 2 for a flip window)? 0, -EINVAL (sizes out of range),
 * -EMSGSIZE (the memory is smaller) or shm_size's error. The library
 * checks every buffer the desktop sends with this before mapping it;
 * public for its test (wmtest buffer-size). */
int wm_buffer_fits(int handle, int32_t width, int32_t height, uint32_t stride, uint32_t frames);

#endif
