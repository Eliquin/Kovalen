/*
 * protocol.h - how programs talk to the desktop (the window server).
 *
 * Programs normally don't use this file: they use wm.h, which hides it.
 * It is here to be READ: it is the whole contract between the two sides.
 *
 * THE PIECES
 *   - The desktop owns the screen and the input (SYS_DISPLAY_OPEN,
 *     SYS_INPUT_OPEN) and publishes a port named WM_PORT_NAME.
 *   - Each program makes its own EVENT PORT and sends the desktop a SEND
 *     handle to it in WM_HELLO. The desktop answers there - with input
 *     events, "please close", "you were resized"...
 *   - Window contents travel through SHARED MEMORY, not messages (a
 *     window is megabytes; a message is at most 256 bytes). The DESKTOP
 *     makes each window's buffer - so it knows the size is right and a
 *     program can't trick it into reading past the end - maps it itself
 *     (read-only) and hands the program a read/write handle.
 *   - The program draws into the buffer and sends WM_PRESENT with the
 *     rectangles that changed. The desktop puts them on the screen and
 *     answers WM_EV_PRESENTED; the library sends nothing new until then,
 *     so a fast program can never flood the desktop (FRAME PACING).
 *
 * WHO IS WHO
 * Every message carries its sender's process id, filled in by the kernel
 * (struct port_message_info): a program can't pretend to be another one.
 * Window ids are the desktop's; it checks that each window belongs to the
 * process that names it.
 *
 * WHEN SOMETHING DIES
 *   - The program: its event port dies with it. The desktop waits for
 *     that (HANDLE_HUNG_UP in SYS_HANDLE_WAIT) and removes its windows.
 *   - The desktop: its port dies; the program's sends fail with -EPIPE
 *     and the library reports WM_EVENT_DESKTOP_GONE.
 *
 * All sizes are in pixels; all structures are plain fixed-size C structs,
 * at most PORT_MESSAGE_MAX (256) bytes.
 */
#ifndef WM_PROTOCOL_H
#define WM_PROTOCOL_H

#include <stdint.h>
#include "abi/syscall.h"
#include "abi/input.h"

#define WM_PORT_NAME        "desktop"
#define WM_PROTOCOL_VERSION 1

#define WM_TITLE_MAX        64      /* bytes, UTF-8, including the '\0'      */
#define WM_ICON_MAX         48      /* an icon's name: "image" = /res/image.bmp */
#define WM_WINDOW_MIN_SIDE  64      /* smallest window contents               */
#define WM_WINDOW_MAX_SIDE  4096    /* biggest (also never bigger than the screen) */
#define WM_PRESENT_RECTS    14      /* rectangles per WM_PRESENT              */
#define WM_WINDOWS_PER_PROGRAM 8

/* Window flags (WM_CREATE). */
#define WM_FLAG_RESIZABLE   (1u << 0)   /* the user may resize/maximize it   */

/* Every message starts with this. */
struct wm_header {
    uint32_t type;                  /* enum wm_request or enum wm_event_kind */
    uint32_t window;                /* the window it is about (0: none)      */
};

struct wm_rect {
    int32_t x, y, w, h;
};

/* ------------------------------------------- program -> desktop -- */

enum wm_request {
    WM_HELLO = 1,       /* attach: the program's event port (SEND)        */
    WM_CREATE,          /* make a window                                  */
    WM_DESTROY,         /* close one of our windows                       */
    WM_PRESENT,         /* these rectangles of the buffer changed         */
    WM_SET_TITLE,
    WM_NOTIFY,          /* show a notification (needs no window or hello) */
    WM_LOCK,            /* lock the screen now (a bare header; no hello) */
    WM_TRAY_SET,        /* put an icon in the panel's tray, or change it  */
    WM_TRAY_REMOVE,     /* take one of our tray icons away                */
};

struct wm_hello {
    struct wm_header header;
    uint32_t version;               /* WM_PROTOCOL_VERSION                   */
    uint32_t reserved;
};

struct wm_create {
    struct wm_header header;        /* window = 0                            */
    uint32_t request;               /* echoed in the answer                  */
    int32_t  width, height;         /* of the contents (no frame)            */
    uint32_t flags;                 /* WM_FLAG_*                             */
    char     title[WM_TITLE_MAX];
    char     icon[WM_ICON_MAX];     /* "" = the generic program icon         */
};

struct wm_present {
    struct wm_header header;
    uint32_t serial;                /* of the buffer drawn in (see RESIZE)   */
    uint32_t count;                 /* 0 = the whole window                  */
    struct wm_rect rects[WM_PRESENT_RECTS];
};

struct wm_set_title {
    struct wm_header header;
    char title[WM_TITLE_MAX];
};

/* A toast in the corner, kept in the panel bell's list. Any program of
 * the session may send it, with or without windows. Exactly one message
 * (PORT_MESSAGE_MAX bytes). */
#define WM_NOTIFY_TITLE_MAX 48
#define WM_NOTIFY_BODY_MAX  152
struct wm_notify {
    struct wm_header header;        /* window = 0                            */
    char title[WM_NOTIFY_TITLE_MAX];
    char body[WM_NOTIFY_BODY_MAX];
    char icon[WM_ICON_MAX];         /* "" = the information icon             */
};
_Static_assert(sizeof(struct wm_notify) <= 256, "a notification is one port message");

/* WM_TRAY_SET / WM_TRAY_REMOVE: the tray (the "^" on the panel) holds
 * small icons of programs that keep running in the background - a music
 * player, a download. Only a program that said hello may have them (the
 * clicks come back on its event port), at most WM_TRAY_PER_PROGRAM, each
 * named by the program's own `id`. Setting an id it already has changes
 * the icon and tooltip in place. Its icons go when it closes the
 * connection or dies. A click on one is sent back as WM_EV_TRAY. */
#define WM_TRAY_PER_PROGRAM 4
#define WM_TRAY_TIP_MAX     96
struct wm_tray_set {
    struct wm_header header;        /* window = 0                            */
    uint32_t id;                    /* 0 .. WM_TRAY_PER_PROGRAM - 1          */
    char icon[WM_ICON_MAX];         /* a picture in /res ("" = the app icon) */
    char tooltip[WM_TRAY_TIP_MAX];  /* shown under the pointer               */
};
struct wm_tray_remove {
    struct wm_header header;        /* window = 0                            */
    uint32_t id;
};
_Static_assert(sizeof(struct wm_tray_set) <= 256, "a tray icon is one port message");

/* ------------------------------------------- desktop -> program -- */

enum wm_event_kind {
    WM_EV_WELCOME = 101,    /* answer to WM_HELLO                          */
    WM_EV_CREATED,          /* attach: the window's buffer (shm, READ|WRITE) */
    WM_EV_FAILED,           /* WM_CREATE was refused                       */
    WM_EV_INPUT,            /* a key or the pointer, for this window       */
    WM_EV_FOCUS,            /* the window became active, or stopped being  */
    WM_EV_CLOSE,            /* the user clicked X: please close            */
    WM_EV_RESIZE,           /* attach: the new buffer (shm, READ|WRITE)    */
    WM_EV_VISIBLE,          /* minimized or shown again                    */
    WM_EV_PRESENTED,        /* your WM_PRESENT is on the screen            */
    WM_EV_TRAY,             /* one of your tray icons was clicked          */
};

struct wm_ev_welcome {
    struct wm_header header;
    uint32_t version;
    int32_t  screen_width, screen_height;
    int32_t  work_height;           /* the screen above the taskbar          */
};

struct wm_ev_created {
    struct wm_header header;        /* window = the new window's id          */
    uint32_t request;
    int32_t  width, height;         /* may be smaller than asked (screen)    */
    uint32_t serial;                /* of this first buffer                  */
    uint32_t stride;                /* pixels per row in the buffer          */
};

struct wm_ev_failed {
    struct wm_header header;
    uint32_t request;
    int32_t  error;                 /* -EINVAL, -ENOMEM, -EMFILE...          */
};

/* Pointer coordinates (x, y) are relative to the window's contents;
 * they can be outside it while a button is held (dragging). */
struct wm_ev_input {
    struct wm_header header;
    struct input_event event;
};

struct wm_ev_state {                /* WM_EV_FOCUS and WM_EV_VISIBLE         */
    struct wm_header header;
    uint32_t on;
    uint32_t reserved;
};

/* The window has a new size. Draw ALL of it into the new buffer and
 * present with the new serial; until then the desktop keeps showing the
 * old buffer, so the user never sees a half-drawn window. */
struct wm_ev_resize {
    struct wm_header header;
    uint32_t serial;
    int32_t  width, height;
    uint32_t stride;
};

struct wm_ev_presented {
    struct wm_header header;
    uint32_t serial;
    uint32_t reserved;
};

/* WM_EV_TRAY: `button` is BUTTON_LEFT, BUTTON_RIGHT or BUTTON_MIDDLE (abi/input.h);
 * a left click usually means "show your window". */
struct wm_ev_tray {
    struct wm_header header;        /* window = 0                            */
    uint32_t id;                    /* the program's tray id                 */
    uint32_t button;
};

_Static_assert(sizeof(struct wm_create) <= PORT_MESSAGE_MAX, "message too big");
_Static_assert(sizeof(struct wm_present) <= PORT_MESSAGE_MAX, "message too big");
_Static_assert(sizeof(struct wm_ev_input) <= PORT_MESSAGE_MAX, "message too big");

#endif
