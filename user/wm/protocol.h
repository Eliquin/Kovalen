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
 *     events, "please close", "you were resized"... A hello it refuses
 *     is answered there too, with WM_EV_FAILED for request 0 and the
 *     reason (-EMFILE: this program file already has its share of
 *     connections, desktop.h CLIENTS_PER_PROGRAM; -ENFILE: only the places
 *     kept for the system's own programs are left - the file chooser and
 *     questions (/bin/portalk), the on-screen keyboard, Snip and the
 *     Magnifier, and only when the desktop started them itself; audit 15,
 *     desktop/gates.c gates_client_admit), and the port is let go.
 *   - The desktop judges every request by the KERNEL's word on who sent
 *     it, never by a name a program claims. A program run for an agent
 *     may send only what is labelled for agents (docs/AGENTS.md 2.5); the
 *     rest is refused with -EACCES where the request has an answer.
 *   - Window contents travel through SHARED MEMORY, not messages (a
 *     window is megabytes; a message is at most 256 bytes). The DESKTOP
 *     makes each window's buffer - so it knows the size is right and a
 *     program can't trick it into reading past the end - maps it itself
 *     (read-only) and hands the program a read/write handle.
 *   - The program draws into the buffer and sends WM_PRESENT with the
 *     rectangles that changed. The desktop puts them on the screen and
 *     answers WM_EV_PRESENTED; the library sends nothing new until then,
 *     so a fast program can never flood the desktop (FRAME PACING).
 *   - The desktop composes on a steady clock: at most one frame per
 *     refresh of the screen (60 Hz unless the display mode says otherwise:
 *     wm_ev_welcome.refresh_mhz). A program that animates asks for a
 *     FRAME CALLBACK (WM_FRAME) and draws when WM_EV_FRAME comes: "your
 *     frame N went to the screen at time T; the next one is at about
 *     T + period". One callback per request, only for windows that asked,
 *     never for a minimized or covered window - so an idle program costs
 *     nothing and an animating one draws exactly at the screen's rate.
 *   - The WINDOW LIST (WM_LIST_WINDOWS, WM_WATCH_WINDOWS,
 *     WM_WINDOW_ACTION) lets a task manager, a dock or a switcher see
 *     every top-level window and ask for one to be activated, minimized
 *     or (politely) closed. The permission rule is below, at the messages.
 *   - DRAG AND DROP (WM_DRAG_*, WM_EV_DRAG_*): a program starts a drag of
 *     a list of files; the desktop carries it under the pointer to
 *     whichever window it is dropped on. Below, at the messages.
 *   - WHOLE FRAMES (WM_FLAG_FLIP, WM_FLIP): a video player or a game
 *     that redraws everything each frame gets TWO frames in its buffer
 *     and draws straight into the one the desktop is not showing, then
 *     flips: no copy in the program, no half-drawn frame. Below, at
 *     WM_FLIP.
 *   - MOVING BY THE BODY (WM_MOVE_START; December 2026): a program asks
 *     the desktop to move its window with the person's pointer while
 *     they hold the button in it. Below, at "MOVING BY THE BODY".
 *   - THE ON-SCREEN KEYBOARD (WM_FLAG_NO_FOCUS, WM_KEY_SEND, WM_DOCK,
 *     WM_KEYBOARD_START; December 2026): a window that never takes the
 *     keys, and the one program - the system's /bin/vkeyboard, started
 *     by the desktop - whose keys the desktop types into the window
 *     that has them. Below, at "THE ON-SCREEN KEYBOARD".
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

#include <stddef.h>
#include <stdint.h>
#include "abi/syscall.h"
#include "abi/input.h"
#include "abi/file.h"

#define WM_PORT_NAME        "desktop"
#define WM_PROTOCOL_VERSION 1

/*
 * MESSAGE NUMBERS are a shared name (PLAN.md section 2): requests count
 * up from 1, events from 101. Taken so far: requests 1-35, events
 * 101-133. Add new ones at the end of each list, never reuse a number.
 */

#define WM_TITLE_MAX        64      /* bytes, UTF-8, including the '\0'      */
#define WM_ICON_MAX         48      /* an icon's name: "image" = /res/image.bmp */
#define WM_WINDOW_MIN_SIDE  64      /* smallest window contents               */
#define WM_WINDOW_MAX_SIDE  4096    /* biggest (also never bigger than the screen) */
#define WM_PRESENT_RECTS    14      /* rectangles per WM_PRESENT              */
/*
 * A PROGRAM'S WINDOWS. At most WM_WINDOWS_PER_PROGRAM open at once
 * (WM_CREATE answers -EMFILE beyond), and their buffers together hold at
 * most WM_PROGRAM_SCREENS screens' worth of pixels - both frames of a
 * WM_FLAG_FLIP window, and a resize's new buffer until the old one goes
 * (-EDQUOT for a WM_CREATE beyond; a WM_SET_SIZE or WM_FULLSCREEN beyond
 * is not carried out, and the desktop's log says so once per program).
 * The buffers are shared memory the DESKTOP makes and maps, so their
 * memory is the desktop's: the budget keeps one program from making it
 * run out for everybody (8 screens was the most 8 maximized windows
 * could hold before December 2026, when the count went from 8 to 32 for
 * document editors: a window per document, dialogs, tool windows). What
 * the person does with a frame - maximize, snap, an edge dragged - is
 * never refused. A window's own cost apart from its pixels is small: a
 * slot in the desktop's table (MAX_WINDOWS for the whole session) and
 * in the library's. The table keeps a few slots for the system's own
 * windows (the desktop's dialogs, the file chooser, the root dialog):
 * when only those are left, a program's WM_CREATE is -ENFILE.
 */
#define WM_WINDOWS_PER_PROGRAM 32
#define WM_PROGRAM_SCREENS  8
/*
 * AN ACCOUNT'S WINDOWS (owner, 25 December 2026). Every program of one
 * account (the uid the kernel gives the desktop, never the program's
 * word) shares a second budget: their buffers together at most
 * WM_ACCOUNT_SCREENS screens' worth, counted the same way. A WM_CREATE
 * past it is -EDQUOT too, and a WM_SET_SIZE or WM_FULLSCREEN past it is
 * not carried out (the desktop's log says so once per account). Without
 * it one account could hold a program's budget once per program it runs
 * (the desktop takes 24). 12 screens: one program at its full 8 and room
 * for the account's other apps beside it - four screens of ordinary
 * windows is far more than a session uses (a full-screen 1920 x 1080
 * window is 8 MB; 12 screens at that size, 95 MB). The system's own
 * windows (the desktop's dialogs, the file chooser, the root dialog)
 * count against no account.
 */
#define WM_ACCOUNT_SCREENS  12

/* Window flags (WM_CREATE). Others are refused (-EINVAL). */
#define WM_FLAG_RESIZABLE   (1u << 0)   /* the user may resize/maximize it   */
#define WM_FLAG_FLIP        (1u << 1)   /* two frames per buffer: WM_FLIP    */
#define WM_FLAG_NO_FOCUS    (1u << 2)   /* a click never makes it active: the
                                           keys stay where they are (an
                                           on-screen keyboard; below)       */
#define WM_FLAGS_KNOWN      (WM_FLAG_RESIZABLE | WM_FLAG_FLIP)  /* version 1's */
#define WM_FLAGS_ALL        (WM_FLAGS_KNOWN | WM_FLAG_NO_FOCUS) /* today's   */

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
    WM_LOCK,            /* lock the screen now (a bare header; no hello).
                         * Taken only from the person's own program (or
                         * root's), never an agent's, whose window has the
                         * keys, right after the person pressed a key or a
                         * button (desktop/gates.h GATES_LOCK_ASK_MS); not
                         * within GATES_LOCK_GAP_MS of an unlock or of the
                         * same program's last lock. The rest is refused,
                         * in the desktop's log with the rule (audit 15). */
    WM_TRAY_SET,        /* put an icon in the panel's tray, or change it  */
    WM_TRAY_REMOVE,     /* take one of our tray icons away                */
    /* v0.3 Foundation (K9): frame pacing and the window list. */
    WM_FRAME = 10,      /* one WM_EV_FRAME after the next frame (a bare header) */
    WM_LIST_WINDOWS,    /* 11: every window we may see: WM_EV_WINDOW... END */
    WM_WATCH_WINDOWS,   /* 12: tell us (or stop telling us) of changes      */
    WM_WINDOW_ACTION,   /* 13: activate / minimize / close another window   */
    WM_GET_STATS,       /* 14: the compositor's frame statistics            */
    WM_TRAY_MENU,       /* 15: the right-click menu of one of our tray icons */
    WM_SET_CURSOR,      /* 16: the pointer's shape over our window's contents */
    /* Drag and drop (December 2026). */
    WM_DRAG_START,      /* 17: start dragging files out of our window       */
    WM_DRAG_DATA,       /* 18: ... a piece of their paths                   */
    WM_DRAG_ANSWER,     /* 19: a drop here would copy / move / be refused   */
    WM_DRAG_CANCEL,     /* 20: the drag we started is off                   */
    /* Whole frames (December 2026). */
    WM_FLIP,            /* 21: show the other frame (WM_FLAG_FLIP windows)  */
    WM_FULLSCREEN,      /* 22: the whole screen for our window, or back     */
    /* Big drags (December 2026, K263). */
    WM_DRAG_START_SHARED, /* 23: WM_DRAG_START with its paths in shared memory */
    /* A window's contents at a new size (December 2026, K481). */
    WM_SET_SIZE,        /* 24: struct wm_set_size                          */
    /* The system file chooser (December 2026, TK5a; below, at WM_CHOOSE). */
    WM_CHOOSE_PATH,     /* 25: a piece of the start path (struct wm_path_piece) */
    WM_CHOOSE,          /* 26: show the chooser (struct wm_choose)          */
    WM_SAVE_FINISH,     /* 27: keep or drop a chosen save (struct wm_save_finish) */
    /* ... and from the chooser itself, /bin/portalk (only from a portal
     * the desktop started; anyone else's are ignored). */
    WM_PORTAL_PATH,     /* 28: a piece of the chosen path (struct wm_path_piece) */
    WM_PORTAL_ANSWER,   /* 29: the choice (struct wm_portal_answer; attach: the
                           file or folder)                                 */
    WM_PORTAL_PORT,     /* 30: attach: SEND to the portal's own port, where
                           a save's WM_EV_PORTAL_FINISH goes              */
    WM_PORTAL_SAVED,    /* 31: a save was finished (struct wm_portal_saved) */
    WM_MENUBAR,         /* 32: our window's menu bar titles (struct wm_menubar):
                           the panel may show them (KOVALEN LOOK, below) */
    /* The on-screen keyboard (December 2026; "THE ON-SCREEN KEYBOARD"). */
    WM_KEY_SEND,        /* 33: type a key into the window that has the keys
                           (struct wm_key_send; /bin/vkeyboard only)       */
    WM_DOCK,            /* 34: keep the screen's bottom edge for our keyboard
                           window, or give it back (struct wm_dock)        */
    WM_KEYBOARD_START,  /* 35: start (or bring up) the system's on-screen
                           keyboard (struct wm_keyboard_start; no hello)   */
    /* The Magnifier (December 2026; "THE MAGNIFIER", below). */
    WM_MAGNIFY,         /* 36: the lens on or off, its size and zoom
                           (struct wm_magnify; /bin/magnifier only)        */
    /* Snip (December 2026; "SNIP", below). */
    WM_SNIP,            /* 37: let the person snip a part of the screen
                           (struct wm_snip; /bin/snip only)                */
    /* Transfers (December 2026; "TRANSFERS", below). */
    WM_TRANSFER_PORT,   /* 38: transferk's port (attach: SEND|TRANSFER;
                           only from the transferk this desktop started)   */
    WM_TRANSFER_CONNECT,/* 39: where is transferk? (attach: the asker's
                           port, SEND; no hello needed)                    */
    WM_TRANSFER_SHOW,   /* 40: open the Transfers window, or bring it to
                           the front (struct wm_transfer_connect; no hello
                           needed; TR4)                                    */
    /* Moving a window by its body (December 2026, K786; below, at
     * "MOVING BY THE BODY"). */
    WM_MOVE_START,      /* 41: move our window with the person's pointer
                           from here (a bare header; window = ours)        */
    /* Live notification islands (December 2026, K1310 step 2; below, at
     * "LIVE ISLANDS"). */
    WM_ISLAND_SET,      /* 42: make or update one of our islands
                           (struct wm_island_set; hello first)             */
    WM_ISLAND_CLEAR,    /* 43: take one of our islands away
                           (struct wm_island_clear)                        */
    /* Media sessions (December 2026, K1310 step 3; below, at "MEDIA
     * SESSIONS"). */
    WM_MEDIA_SET,       /* 44: what we play now (struct wm_media_set; hello
                           first)                                         */
    WM_MEDIA_CLEAR,     /* 45: our session is over (struct wm_media_clear) */
    WM_MEDIA_ART,       /* 46: the track's artwork (struct wm_media_art;
                           attach: shared memory with its pixels, READ)   */
};

/*
 * MOVING BY THE BODY (K786). A window moves by its title bar; a program
 * whose window has other places to hold it by - the Virtual Keyboard's
 * gaps and grip, a window that draws its own title bar - sends
 * WM_MOVE_START while the person's LEFT button is held after a press in
 * that window's contents (the program saw the press and the pointer
 * move: its own threshold). The desktop then moves the window with the
 * pointer exactly as a drag of the title bar would - from where the press
 * was, so the window catches up with the pointer; snapping and pulling a
 * maximized window off included - until the button is let go. The window
 * first gets the button's release (a pointer event, buttons 0) at once:
 * the rest of the drag is the desktop's. At any other time - no press,
 * the press in another window or on a frame, the button already up, the
 * window full screen or docked, someone else's window - the message is
 * ignored: there is no answer either way, and nothing a program can
 * move without the person's hand on the pointer.
 */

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
/* WM_NOTIFY may carry a port (RIGHT_SEND): once the desktop has named
 * the sender (by the subject the kernel checked: Settings > Notifications
 * switches per app), it sends one bare header back on it (type
 * WM_NOTIFY) and closes it. wm_notify waits for that, up to
 * WM_NOTIFY_ANSWER_MS, so a program that ends right after notifying is
 * still named; a sender that is gone before it could be named is refused
 * (it could be a switched-off app's child slipping past its switch). */
#define WM_NOTIFY_ANSWER_MS 2000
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
 * connection or dies. A click on one is sent back as WM_EV_TRAY.
 * Only the person's own programs (or root's) may have icons, never an
 * agent's (-EPERM); the tray holds 32 and keeps its last 8 for programs
 * that have none yet, so a few programs can't fill it (-ENOSPC, said in
 * the desktop's log once per program). The tooltip is shown after the
 * program's name ("music: Playing"), with control, invisible and
 * direction-changing characters taken out, as titles are (audit 15). */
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

/*
 * LIVE ISLANDS (K1310 step 2; docs/NOTIFICATIONS.md section 9). WM_NOTIFY
 * is fire and forget; a program that said hello may instead keep up to
 * WM_ISLANDS_PER_PROGRAM notifications of its own LIVE, each named by its
 * own small `id`, and change them in place: a copy's progress, a
 * reminder with buttons, something that stays until it is over.
 *
 *   WM_ISLAND_SET    makes island `id`, or - if the program has one by
 *                    that id - changes it IN PLACE: the same entry in the
 *                    bell's list, the same place in the stack, no new
 *                    slide, no new pop-up (only its end pops up again:
 *                    below). Updates are shown at most WM_ISLAND_REDRAW_HZ
 *                    times a second (the newest wins), so a copy loop
 *                    may send one per block without flooding anything.
 *   WM_ISLAND_CLEAR  takes it off the screen at once; the bell's list
 *                    keeps its last state. Clearing an id that has no
 *                    island is not an error.
 *
 * Its kind:
 *   WM_ISLAND_MESSAGE   a title and a line, like WM_NOTIFY
 *   WM_ISLAND_PROGRESS  a ring: `progress` per mille (0..1000), or
 *                       WM_ISLAND_BUSY (no known amount: a turning ring);
 *                       the line says "64% · 3 min left" from
 *                       `seconds_left` (WM_ISLAND_NO_TIME: none)
 *   WM_ISLAND_REMINDER  a title and a line, usually with buttons
 * `buttons`: up to WM_ISLAND_BUTTONS labels ("" none; the first before
 * the second). A press on one comes back as WM_EV_ISLAND (what
 * WM_ISLAND_EV_BUTTON, `button` 0 or 1). Only the person's pointer
 * presses them (no agent, no other program; K680).
 *
 * `flags`:
 *   WM_ISLAND_ONGOING  stays up until the program clears it or sets it
 *                      again without this flag (its end: "Done"), not
 *                      for the person's pop-up time. An ongoing PROGRESS
 *                      island the person closes with X is only hidden:
 *                      it is still the program's, its updates go to the
 *                      bell's list, and its end pops up again.
 *   WM_ISLAND_URGENT   ahead of other programs' islands in the stack, and
 *                      it stays until closed - but never before the
 *                      privacy island or the desktop's own live islands
 *                      (Transfers, Calendar), and only one urgent island
 *                      of a program at a time is put ahead (a second one
 *                      queues as usual). It does NOT pass Do Not Disturb
 *                      or "pop-ups off": those are the person's rules, and
 *                      any program could call itself urgent (a per-app
 *                      "may break through" switch is PLAN.md K1320).
 *
 * WHAT ENDS AN ISLAND (WM_EV_ISLAND says which; then the id is free, and
 * a new SET is a new notification): X (WM_ISLAND_EV_CLOSED; an ongoing
 * progress island is HIDDEN instead, above), a button press on a message
 * or reminder (the press itself says so; a progress island stays, the
 * program answers with an update: Stop -> "Stopped"), its pop-up time
 * running out, the bell opened or cleared, pop-ups or Do Not Disturb
 * keeping a non-ongoing one off the screen (WM_ISLAND_EV_ENDED). All of
 * a program's islands go when it closes its connection or dies (as its
 * tray icons do).
 *
 * GENERATIONS. `generation` is the program's own number for this
 * island's life (any value; the library counts up each time an id is
 * made anew). The desktop keeps the one the island was made with - an
 * update of a living island leaves it - and every WM_EV_ISLAND about the
 * island carries it (a refusal carries the refused message's), so an
 * event that was on its way about an island already ended - a CLOSED
 * crossing the program's new SET of that id - is told from one about the
 * new island and ignored. The other way round too: a SET for an id with
 * no island that carries the generation that id's last island ended with
 * was sent before the program heard of the end, and is dropped without
 * an answer (the end event is on its way). So each new life of an id
 * needs a new generation; 0 means "no generations" (nothing is dropped).
 *
 * LIMITS ON A PROGRAM. A program makes at most WM_ISLAND_NEW_MAX new
 * islands in WM_ISLAND_NEW_WINDOW_MS (WM_ISLAND_RULE_RATE, -EAGAIN;
 * updates don't count). After the person closes one of its islands with
 * X, its new islands for WM_ISLAND_QUIET_MS go to the bell's list only
 * (no pop-up: ongoing ones hidden, the rest ENDED at once) - an island
 * closed can't come straight back.
 *
 * The rules, as for WM_NOTIFY: the sender is named by the subject the
 * kernel checked, the person's per-app switch (Settings > Notifications)
 * applies, an agent's program is labelled as an agent's, and double-click
 * opens the sender. Every field is checked (wm_island_check, the same
 * code in the library and the desktop): a refused SET changes nothing
 * and comes back as WM_EV_ISLAND (WM_ISLAND_EV_REFUSED, `error` and the
 * rule that decided in `rule`, enum wm_island_rule).
 */
#define WM_ISLANDS_PER_PROGRAM  4
#define WM_ISLAND_TITLE_MAX     48
#define WM_ISLAND_BODY_MAX      96
#define WM_ISLAND_BUTTONS       2
#define WM_ISLAND_BUTTON_MAX    20
#define WM_ISLAND_REDRAW_HZ     4
#define WM_ISLAND_MESSAGE       1u
#define WM_ISLAND_PROGRESS      2u
#define WM_ISLAND_REMINDER      3u
#define WM_ISLAND_ONGOING       (1u << 0)
#define WM_ISLAND_URGENT        (1u << 1)
#define WM_ISLAND_FLAGS_KNOWN   (WM_ISLAND_ONGOING | WM_ISLAND_URGENT)
#define WM_ISLAND_PER_MILLE     1000u   /* progress: 0 .. this             */
#define WM_ISLAND_BUSY          0xFFFEu /* progress: an unknown amount     */
#define WM_ISLAND_NO_PROGRESS   0xFFFFu /* a message or a reminder         */
#define WM_ISLAND_NO_TIME       0xFFFFFFFFu     /* seconds_left: unknown   */
#define WM_ISLAND_SECONDS_MAX   (7u * 24u * 3600u)  /* a week              */
#define WM_ISLAND_NEW_MAX       4       /* new islands of a program ...    */
#define WM_ISLAND_NEW_WINDOW_MS 10000u  /* ... in this many ms             */
#define WM_ISLAND_QUIET_MS      30000u  /* after X: new ones bell-only     */
struct wm_island_set {
    struct wm_header header;        /* window = 0                            */
    uint32_t id;                    /* 0 .. WM_ISLANDS_PER_PROGRAM - 1       */
    uint8_t  kind;                  /* WM_ISLAND_MESSAGE / PROGRESS / REMINDER */
    uint8_t  flags;                 /* WM_ISLAND_ONGOING | WM_ISLAND_URGENT  */
    uint16_t progress;              /* PROGRESS: 0..1000 or WM_ISLAND_BUSY;
                                       else WM_ISLAND_NO_PROGRESS            */
    uint32_t seconds_left;          /* PROGRESS: 0..WM_ISLAND_SECONDS_MAX or
                                       WM_ISLAND_NO_TIME; else NO_TIME       */
    uint32_t generation;            /* the program's: echoed in its events   */
    /* Texts: UTF-8, '\0'-ended in the field and zero after it, no control
     * characters. The title must not be empty. */
    char     title[WM_ISLAND_TITLE_MAX];
    char     body[WM_ISLAND_BODY_MAX];
    char     icon[WM_ICON_MAX];     /* a picture in /res: a-z 0-9 - _ ("" =
                                       the information icon)               */
    char     buttons[WM_ISLAND_BUTTONS][WM_ISLAND_BUTTON_MAX];
};
_Static_assert(sizeof(struct wm_island_set) <= 256, "an island is one port message");
struct wm_island_clear {
    struct wm_header header;        /* window = 0                            */
    uint32_t id;
    uint32_t reserved;              /* 0                                     */
};
/* Why a SET was refused (WM_EV_ISLAND's `rule`; wm_island_rule_text says
 * it in words). */
enum wm_island_rule {
    WM_ISLAND_RULE_NONE = 0,
    WM_ISLAND_RULE_SIZE,            /* not the message's size                */
    WM_ISLAND_RULE_ID,              /* id past WM_ISLANDS_PER_PROGRAM - 1    */
    WM_ISLAND_RULE_KIND,            /* not a kind                            */
    WM_ISLAND_RULE_FLAGS,           /* an unknown flag                       */
    WM_ISLAND_RULE_PROGRESS,        /* progress out of range, or on a kind
                                       that has none                       */
    WM_ISLAND_RULE_TIME,            /* seconds_left out of range, or on a
                                       kind that has no progress            */
    WM_ISLAND_RULE_TITLE,           /* empty, unended, not clean UTF-8       */
    WM_ISLAND_RULE_BODY,            /* unended, not clean UTF-8              */
    WM_ISLAND_RULE_ICON,            /* not a picture's name                  */
    WM_ISLAND_RULE_BUTTONS,         /* unended, unclean, or a second without
                                       a first                              */
    WM_ISLAND_RULE_RESERVED,        /* a reserved field not 0                */
    WM_ISLAND_RULE_LIMIT,           /* the desktop holds as many live
                                       islands as it keeps                  */
    WM_ISLAND_RULE_SWITCHED_OFF,    /* the person switched this app's
                                       notifications off                    */
    WM_ISLAND_RULE_UNNAMED,         /* the sender could not be named         */
    WM_ISLAND_RULE_RATE,            /* too many new islands too fast         */
    WM_ISLAND_RULE_LAST = WM_ISLAND_RULE_RATE,
};
/* Check a SET as it arrived (`size` bytes): WM_ISLAND_RULE_NONE or the
 * first rule it breaks. Pure (user/wm/island.c): the library checks
 * before sending, the desktop again on arrival. */
uint32_t wm_island_check(const struct wm_island_set *m, size_t size);
/* The rule in words ("The title is empty or not clean text."). */
const char *wm_island_rule_text(uint32_t rule);

/*
 * MEDIA SESSIONS (K1310 step 3; docs/NOTIFICATIONS.md section 10). A
 * program that plays sound - a music player, a video player - may tell
 * the desktop what it plays, and the desktop shows it as the MEDIA
 * ISLAND (a compact island while it plays that opens on hover with
 * previous, play/pause, next and a progress line) and sends the media
 * keys of the person's keyboard to it. One session per program (it said
 * hello first); it is the program's view, never its sound: the desktop
 * never pauses, mutes or ends anything itself.
 *
 *   WM_MEDIA_SET    what plays now (struct wm_media_set): the session is
 *                   made by the first SET and changed by each one after.
 *                   Shown at most WM_MEDIA_REDRAW_HZ times a second (the
 *                   newest wins), so sending one per change is fine; while
 *                   PLAYING the desktop moves the position on by itself
 *                   from the last SET's, so a program sends the position
 *                   only when it jumps (a seek, a new track) or the state
 *                   changes - never as a clock.
 *   WM_MEDIA_ART    the artwork of track `track` (struct wm_media_art): a
 *                   picture of at most WM_MEDIA_ART_MAX x WM_MEDIA_ART_MAX
 *                   pixels (0xAARRGGBB, alpha ignored: drawn opaque), rows
 *                   of `stride` pixels, in the shared memory attached
 *                   (READ is enough; at least stride * height * 4 bytes).
 *                   The desktop copies it (and checks the copy) and closes
 *                   the handle; it is shown only while the session's
 *                   `track` is the art's, so a new track's old cover never
 *                   shows. width = height = 0 and nothing attached: no
 *                   artwork (the icon, else the app's, is drawn instead).
 *                   Copied at most WM_MEDIA_REDRAW_HZ times a second: one
 *                   that comes sooner waits (a newer one replaces it).
 *   WM_MEDIA_CLEAR  the session is over (nothing plays any more). It is
 *                   over too when the program closes its connection or
 *                   dies.
 *
 * Fields of the SET:
 *   state       WM_MEDIA_PLAYING, WM_MEDIA_PAUSED or WM_MEDIA_STOPPED
 *   controls    what the program does when asked (WM_MEDIA_CAN_*): only
 *               these buttons are offered and only these keys sent
 *   track       the program's number for what plays: a new number is a
 *               new track (any value; the island's X lasts until it)
 *   position_ms where it is; at most length_ms when that is known, and at
 *               most WM_MEDIA_TIME_MAX
 *   length_ms   how long the track is, 0 unknown (a stream: no line, the
 *               time played only); at most WM_MEDIA_TIME_MAX
 *   title       1-63 bytes; artist, album 0-47 bytes: strict UTF-8 without
 *               control characters, zero after the end
 *   icon        a picture in /res, [a-z0-9_-] ("" the app's own icon)
 *   reserved, header.window: 0
 *
 * WHAT COMES BACK: WM_EV_MEDIA (struct wm_ev_media). `what`:
 *   WM_MEDIA_EV_PLAY_PAUSE, _NEXT, _PREVIOUS, _STOP   the person pressed
 *               that control on the island or that media key (`origin`
 *               says which); only for controls the session offers
 *   WM_MEDIA_EV_SEEK  the person let go of the progress line at
 *               `position_ms` (WM_MEDIA_CAN_SEEK and a known length only)
 *   WM_MEDIA_EV_REFUSED  a SET or ART was refused and changed nothing:
 *               `error` (-EINVAL, -ENOSPC the limit, -ESRCH not named,
 *               -ENOENT an ART without a session, -EPERM switched off,
 *               -EAGAIN too fast) and `rule`
 *               (enum wm_media_rule)
 * The program does what it is asked and sends its new state (a SET):
 * the island shows what the program says, never what was asked. Only the
 * person's pointer on the island and the person's own keyboard press
 * these (no agent, no other program; K680), and a press never reaches a
 * program that is not the one shown.
 *
 * WHICH SESSION. The island shows one session - the one that last started
 * playing (else the newest) - and the media keys go to that one. It shows
 * while that session plays, and for WM_MEDIA_PAUSED_KEEP_MS after it
 * paused; a STOPPED one is not shown. The person's X hides the program's
 * island until the next track (a new `track`) or until the person presses
 * play on it themselves (a media key); it is the program's, so a CLEAR
 * and a new SET don't undo it, nor does the program's own PLAYING.
 * Settings > Notifications > "Show what is playing" turns the island off
 * (the keys still work), and the app's own switch there (the per-app
 * notification switch) refuses its sessions (WM_MEDIA_RULE_SWITCHED_OFF,
 * -EPERM; one that exists ends within a couple of seconds). At most
 * WM_MEDIA_SESSIONS_MAX sessions in all (WM_MEDIA_RULE_LIMIT), and a
 * program starts at most WM_MEDIA_NEW_MAX sessions in
 * WM_MEDIA_NEW_WINDOW_MS (WM_MEDIA_RULE_RATE, -EAGAIN); within the same
 * budget a session's start takes the island from another program's
 * (past it, it plays on behind). The sender is named by the subject the
 * kernel checked (its app's name on the island, compact or open; a
 * double-click opens that app's window, or starts it), never by what the
 * message says. An agent's program (docs/AGENTS.md) may publish a
 * session: its island says "Agent", it is never shown over a person's
 * program's session, and the person's media keys never go to it (the
 * person may still press its island's own buttons).
 */
#define WM_MEDIA_TITLE_MAX      64
#define WM_MEDIA_ARTIST_MAX     48
#define WM_MEDIA_ALBUM_MAX      48
#define WM_MEDIA_PLAYING        1u
#define WM_MEDIA_PAUSED         2u
#define WM_MEDIA_STOPPED        3u
#define WM_MEDIA_CAN_PREVIOUS   (1u << 0)
#define WM_MEDIA_CAN_PLAY_PAUSE (1u << 1)
#define WM_MEDIA_CAN_NEXT       (1u << 2)
#define WM_MEDIA_CAN_SEEK       (1u << 3)
#define WM_MEDIA_CAN_STOP       (1u << 4)
#define WM_MEDIA_CAN_KNOWN      (WM_MEDIA_CAN_PREVIOUS | WM_MEDIA_CAN_PLAY_PAUSE | \
                                 WM_MEDIA_CAN_NEXT | WM_MEDIA_CAN_SEEK | WM_MEDIA_CAN_STOP)
#define WM_MEDIA_TIME_MAX       (7u * 24u * 3600u * 1000u)  /* a week, in ms  */
#define WM_MEDIA_REDRAW_HZ      4
#define WM_MEDIA_ART_MAX        128     /* pixels a side                     */
#define WM_MEDIA_SESSIONS_MAX   16
#define WM_MEDIA_PAUSED_KEEP_MS 120000u /* a paused session's island stays   */
#define WM_MEDIA_NEW_MAX        4       /* new sessions (and takings) of a  */
#define WM_MEDIA_NEW_WINDOW_MS  10000u  /* ... program in this many ms      */
struct wm_media_set {
    struct wm_header header;        /* window = 0                            */
    uint8_t  state;                 /* WM_MEDIA_PLAYING / PAUSED / STOPPED   */
    uint8_t  controls;              /* WM_MEDIA_CAN_*                        */
    uint16_t reserved;              /* 0                                     */
    uint32_t track;                 /* the program's number for the track    */
    uint32_t position_ms;
    uint32_t length_ms;             /* 0: unknown                            */
    char     title[WM_MEDIA_TITLE_MAX];
    char     artist[WM_MEDIA_ARTIST_MAX];
    char     album[WM_MEDIA_ALBUM_MAX];
    char     icon[WM_ICON_MAX];     /* "" = the app's icon                   */
};
_Static_assert(sizeof(struct wm_media_set) == 232, "a media session is one port message");
struct wm_media_clear {
    struct wm_header header;        /* window = 0                            */
    uint32_t reserved[2];           /* 0                                     */
};
struct wm_media_art {
    struct wm_header header;        /* window = 0                            */
    uint32_t track;                 /* shown while the session's track is this */
    uint16_t width, height;         /* 1..WM_MEDIA_ART_MAX each, or both 0   */
    uint32_t stride;                /* pixels a row: width..WM_MEDIA_ART_MAX (0 with none) */
    uint32_t reserved;              /* 0                                     */
};
/* Why a SET or ART was refused (WM_EV_MEDIA's `rule`). */
enum wm_media_rule {
    WM_MEDIA_RULE_NONE = 0,
    WM_MEDIA_RULE_SIZE,             /* not the message's size                */
    WM_MEDIA_RULE_STATE,            /* not playing, paused or stopped        */
    WM_MEDIA_RULE_CONTROLS,         /* an unknown control                    */
    WM_MEDIA_RULE_TIME,             /* past WM_MEDIA_TIME_MAX, or the position
                                       past a known length                  */
    WM_MEDIA_RULE_TITLE,            /* empty, unended, not clean UTF-8       */
    WM_MEDIA_RULE_ARTIST,           /* unended, not clean UTF-8              */
    WM_MEDIA_RULE_ALBUM,            /* unended, not clean UTF-8              */
    WM_MEDIA_RULE_ICON,             /* not a picture's name                  */
    WM_MEDIA_RULE_RESERVED,         /* a reserved field (or the window) not 0 */
    WM_MEDIA_RULE_ART,              /* an artwork's size, stride or memory   */
    WM_MEDIA_RULE_LIMIT,            /* the desktop holds as many sessions as
                                       it keeps                            */
    WM_MEDIA_RULE_UNNAMED,          /* the sender could not be named         */
    WM_MEDIA_RULE_NO_SESSION,       /* an artwork before any SET             */
    WM_MEDIA_RULE_SWITCHED_OFF,     /* the person switched this app's
                                       notifications off                    */
    WM_MEDIA_RULE_RATE,             /* too many new sessions too fast        */
    WM_MEDIA_RULE_LAST = WM_MEDIA_RULE_RATE,
};
/* Check a SET / an ART's numbers as they arrived (`size` bytes): NONE or
 * the first rule broken. Pure (user/wm/island.c); the desktop checks the
 * ART's memory itself (its size, that it is shared memory). */
uint32_t wm_media_check(const struct wm_media_set *m, size_t size);
uint32_t wm_media_art_check(const struct wm_media_art *m, size_t size);
/* The rule in words. */
const char *wm_media_rule_text(uint32_t rule);
/* `text` fitted into a text field of `size` bytes (size >= 1) as
 * wm_media_build does: anything not clean UTF-8, or a control, becomes
 * U+FFFD, and it is cut at a character's start; the result always passes
 * the check (empty for NULL). */
void wm_media_fit(char *field, size_t size, const char *text);

/* WM_TRAY_MENU: what a RIGHT click on one of our tray icons shows - a
 * menu the desktop draws (the program may have no window then), up to
 * WM_TRAY_MENU_ITEMS items. Choosing one sends WM_EV_TRAY_MENU with its
 * index; a program that set no menu (count 0) gets the right click as
 * WM_EV_TRAY, as before. Sending it again replaces the menu (a progress
 * line kept up to date); a menu already open shows what it had. */
#define WM_TRAY_MENU_ITEMS     6
#define WM_TRAY_LABEL_MAX      39
#define WM_TRAY_ITEM_DISABLED  (1u << 0)    /* greyed: a line of information */
#define WM_TRAY_ITEM_BOLD      (1u << 1)    /* what a left click does         */
#define WM_TRAY_ITEM_SEPARATOR (1u << 2)    /* a line between groups          */
struct wm_tray_menu_item {
    uint8_t flags;                  /* WM_TRAY_ITEM_*                        */
    char    label[WM_TRAY_LABEL_MAX];
};
struct wm_tray_menu {
    struct wm_header header;        /* window = 0                            */
    uint32_t id;                    /* the tray icon (set with WM_TRAY_SET)  */
    uint32_t count;                 /* 0 .. WM_TRAY_MENU_ITEMS                */
    struct wm_tray_menu_item items[WM_TRAY_MENU_ITEMS];
};
_Static_assert(sizeof(struct wm_tray_menu) <= 256, "a tray menu is one port message");

/* WM_SET_CURSOR: the pointer's shape while it is over the contents of
 * window `header.window` - a value of enum wm_cursor (user/wm/cursor.h:
 * 0 arrow, 1 left-right, 2 up-down, 3 and 4 the diagonals, 5 text, 6 none).
 * A column's edge in a list shows the left-right arrows. 6 hides the
 * pointer while it is over the contents (K343: a film in full screen hides
 * it with its controls after 2 s still, and sets the arrow again when the
 * mouse moves); the frame's edges, other windows, the panel and the
 * taskbar keep theirs. The frame's edges keep their own shapes; an
 * unknown value is the arrow (so 6 on an older desktop is the arrow). */
struct wm_set_cursor {
    struct wm_header header;        /* window = one of ours                  */
    uint32_t cursor;
    uint32_t reserved;
};

/*
 * WM_FRAME (a bare wm_header naming one of our windows): "tell me when
 * my next frame is on the screen". The desktop answers with exactly one
 * WM_EV_FRAME, after the next frame it composes in which the window can
 * be seen - whether or not the window presented anything for it. Asking
 * again before the answer changes nothing (still one answer). A window
 * that is minimized, entirely covered by another window, or behind the
 * lock screen gets its answer only once it can be seen again: hidden
 * windows don't animate.
 *
 * The usual loop ("draw on frame callback"): ask, draw when the answer
 * comes, present, ask again. wm.h's wm_window_animate() does the asking.
 */

/*
 * WHOLE FRAMES: WM_FLAG_FLIP AND WM_FLIP
 *
 * A window made with WM_FLAG_FLIP gets buffers (the first, and each one a
 * resize brings) twice as tall as the contents: FRAME 0 is the first
 * height x stride pixels, FRAME 1 the next. The desktop shows one of them
 * - frame 0 of a new buffer, until told otherwise - and reads only that
 * one. The program draws a whole picture into the other and sends
 * WM_FLIP naming it (and the buffer's serial): from the next frame it
 * composes, the desktop shows that one, all of it, and answers
 * WM_EV_PRESENTED as for WM_PRESENT. From the moment that answer comes,
 * the frame shown before is the program's to draw in; until then it must
 * touch neither (the desktop may still be reading the old one). So
 * pictures go from the program's drawing straight to the screen with no
 * copy in between, and the screen never shows half of one.
 *
 * The first WM_FLIP with a new buffer's serial (after WM_EV_RESIZE)
 * switches to that buffer, at the frame it names. A WM_PRESENT on such a
 * window still works: it repaints those rectangles of the frame shown
 * (useful only to a program that keeps drawing into it, which flips are
 * there to avoid). The memory is twice that of a plain window; a window
 * that changes a little at a time (most programs) is better off without
 * the flag.
 */
struct wm_flip {
    struct wm_header header;        /* window = one of ours, made with the flag */
    uint32_t serial;                /* of the buffer drawn in                */
    uint32_t frame;                 /* 0 or 1: the frame to show now         */
};

/*
 * FULL SCREEN: WM_FULLSCREEN (on = 1, or 0 to come back)
 *
 * A resizable window of ours (WM_FLAG_RESIZABLE) gets the whole screen:
 * no title bar, no border, nothing of the panel or taskbar while it is
 * the topmost window - a film, a slide show, a game. Its contents become
 * the screen's size, so it gets WM_EV_RESIZE (and a new buffer) as for
 * any resize; on = 0 puts it back where it was (maximized, if it was).
 * Everything else stays: Alt+Tab, Super, Ctrl+Alt+Del and notifications
 * work over it, another window raised over it shows the panel again,
 * and Super+Down minimizes it. Leaving is the program's job (Esc, F11, a
 * double click), as on other systems. Ignored for a window that is not
 * resizable, or not ours; standalone the window is the screen already.
 * The window list shows it as WM_STATE_FULLSCREEN.
 */
/*
 * WM_SET_SIZE: our window's contents at this size (pixels) - when the
 * person's scale changes (K481), a window keeps its size in points. The
 * desktop keeps the top left where it is, and holds the window inside
 * the screen as it does a new one; a maximized, snapped or full-screen
 * window keeps the size it has. The answer is a WM_EV_RESIZE (as for any
 * resize), or nothing if the size did not change.
 */
struct wm_set_size {
    struct wm_header header;        /* window = one of ours                  */
    int32_t width, height;          /* the contents, WM_WINDOW_MIN_SIDE..    */
};

/*
 * THE SYSTEM FILE CHOOSER (TK5a; docs/TOOLKIT.md section 9). The system
 * owns Open and Save: a program asks, the person chooses in a window
 * that only the system draws, and the program gets back the path and an
 * open handle - nothing else.
 *
 *   program                        desktop                    /bin/portalk
 *   WM_CHOOSE_PATH x 0-2 -->   collects the start path
 *   WM_CHOOSE ------------->   checks it; starts a portal  ->  (its argv)
 *                              for this request alone
 *                              <------ WM_PORTAL_PORT (Save: its own port,
 *                                      before the window; K485)
 *                              (as the person)                 the chooser
 *                                                              window, with
 *                                                              the system mark
 *                              <------ WM_PORTAL_PATH x 1-2, WM_PORTAL_ANSWER
 *   <- WM_EV_CHOSEN_PATH x 1-2, WM_EV_CHOSEN (attach: the file)
 *   Save only - the program writes the file, then:
 *   WM_SAVE_FINISH -------->   -------------------->  WM_EV_PORTAL_FINISH
 *                              <------------------------  WM_PORTAL_SAVED
 *   <-------------- WM_EV_SAVED
 *
 * WM_CHOOSE: `request` is the program's own number for it (not 0; not
 * one of its requests still open). `mode` WM_CHOOSE_OPEN (a file to
 * read), _SAVE (a file to write, maybe new) or _FOLDER. `name`: Save's
 * suggested file name ("" for none; no '/', not "." or ".."); `types`:
 * the file name endings offered first, space-separated without dots
 * ("txt md"; "" for any).
 * `path_length` bytes of a start path came before in WM_CHOOSE_PATH
 * pieces with the same request (a folder, or with Save the file's old
 * path; 0: the portal starts where this program last chose). `window` is
 * the program's window it is for (or 0): the chooser opens over it. A
 * program may have WM_CHOOSE_OPEN_MAX requests open; the desktop
 * WM_CHOOSE_TOTAL_MAX. Every WM_CHOOSE is answered once with
 * WM_EV_CHOSEN: status 0 with the path and the handle, -ECANCELED (the
 * person said no), -EINVAL (a bad request), -EBUSY (too many open),
 * -EPIPE (the chooser failed), or another error from opening the file.
 * A program without a hello gets nothing.
 *
 * WM_EV_CHOSEN's handle: Open - the file, READ; Folder - the folder
 * (FILE_DIRECTORY), READ; Save - the safe-save temporary file beside the
 * chosen one (docs/SAFE_SAVING.md), WRITE only, empty. The program
 * writes all of it, closes the handle (an open file can't be put in
 * place: the commit would fail with -EBUSY) and sends WM_SAVE_FINISH
 * (commit 1: the portal syncs
 * it and puts it in the chosen file's place; 0: it is thrown away), and
 * gets WM_EV_SAVED with the status. A save the program never finishes is
 * thrown away when the program goes. The path comes first, in
 * WM_EV_CHOSEN_PATH pieces (`path_length` bytes in all, no '\0').
 */
#define WM_CHOOSE_OPEN        1u
#define WM_CHOOSE_SAVE        2u
#define WM_CHOOSE_FOLDER      3u
#define WM_CHOOSE_ROOT        4u    /* root work, below (TK5c)               */
#define WM_CHOOSE_NAME_MAX    96    /* bytes with the '\0'                   */
#define WM_CHOOSE_TYPES_MAX   64
#define WM_CHOOSE_OPEN_MAX    2     /* open requests per program             */
#define WM_CHOOSE_TOTAL_MAX   8     /* ... and in all                        */
#define WM_PATH_PIECE         232   /* bytes of a path per piece             */

/*
 * ROOT WORK (TK5c; docs/TOOLKIT.md section 9). A program that needs root
 * for one of the system's root jobs asks the desktop with WM_CHOOSE, mode
 * WM_CHOOSE_ROOT, and the system's root dialog (a portalk window with the
 * system mark) shows the job; root's password is asked for only on the
 * kernel's secure screen, never in a window (K1400; abi/syscall.h "ROOT'S
 * PASSWORD ON THE SECURE SCREEN"). The kernel then starts that one job as
 * root, and only a job on its list (LOGIN_ROOT_RUN). `action`:
 *   WM_ROOT_INSTALL_APP     the start path is the .kapp file (one the
 *                           person can read: the dialog reads it as the
 *                           person, and one it can't read is refused there
 *                           with its reason, the answer -EIO; K1363);
 *                           name ""
 *   WM_ROOT_UNINSTALL_APP   name: the app (option WM_ROOT_OPTION_DELETE:
 *                           its data too)
 *   WM_ROOT_CREATE_ACCOUNT  name: the new account (the dialog asks for its
 *                           password too)
 *   WM_ROOT_DELETE_ACCOUNT  name: the account (option WM_ROOT_OPTION_DELETE:
 *                           its home too)
 *   WM_ROOT_RUN_PROGRAM     (K539) the start path is the command line to
 *                           run as root, its program already as a full
 *                           path ("/bin/spin sleep"; words as
 *                           startup_parse_command reads them); name "".
 *                           Only a program of the boot image, /bin/NAME,
 *                           and not the session's or the services' own
 *                           (abi/syscall.h login_root_program_ok): the
 *                           dialog says so before asking, the kernel
 *                           refuses anything else. It starts detached: 0
 *                           means "started", not "finished".
 * `types` is "". The answer is WM_EV_CHOSEN with no path and no handle:
 * status 0 (done), -ECANCELED (the person said no), -EIO (the job ran and
 * failed; the dialog showed the person why), -EPERM (WM_ROOT_RUN_PROGRAM:
 * refused by a rule, named in the dialog), -EINVAL, -EBUSY or -EPIPE as
 * for a file. The program then looks again at what changed (the apps,
 * the accounts) - it is told nothing else.
 */
#define WM_ROOT_INSTALL_APP     1u
#define WM_ROOT_UNINSTALL_APP   2u
#define WM_ROOT_CREATE_ACCOUNT  3u
#define WM_ROOT_DELETE_ACCOUNT  4u
#define WM_ROOT_RUN_PROGRAM     5u    /* K539 */
#define WM_ROOT_OPTION_DELETE   1u

struct wm_path_piece {
    struct wm_header header;        /* window = 0                            */
    uint32_t request;               /* the program's request, or the ticket  */
    uint16_t offset, length;        /* where these bytes go in the path      */
    char     bytes[WM_PATH_PIECE];
};

struct wm_choose {
    struct wm_header header;        /* window = ours it is for, or 0         */
    uint32_t request;
    uint8_t  mode;                  /* WM_CHOOSE_*                            */
    uint8_t  action;                /* WM_CHOOSE_ROOT: WM_ROOT_*; else 0     */
    uint8_t  option;                /* WM_CHOOSE_ROOT: WM_ROOT_OPTION_*; or 0 */
    uint8_t  reserved;              /* 0                                     */
    uint32_t path_length;           /* of the start path sent before, or 0   */
    char     name[WM_CHOOSE_NAME_MAX];
    char     types[WM_CHOOSE_TYPES_MAX];
};

struct wm_ev_chosen {
    struct wm_header header;        /* window = 0                            */
    uint32_t request;
    int32_t  status;                /* 0, or a negative error (above)        */
    uint8_t  mode;
    uint8_t  reserved[3];
    uint32_t path_length;           /* bytes sent in WM_EV_CHOSEN_PATH       */
};

struct wm_save_finish {
    struct wm_header header;        /* window = 0                            */
    uint32_t request;               /* a Save answered with status 0         */
    uint32_t commit;                /* 1: put it in place; 0: throw it away  */
};

struct wm_ev_saved {
    struct wm_header header;
    uint32_t request;
    int32_t  status;                /* 0, or why the file was not saved      */
};

/* The portal's side. A ticket is the desktop's number for one request;
 * the portal gets it in its argv. */
struct wm_portal_answer {
    struct wm_header header;
    uint32_t ticket;
    int32_t  status;                /* as wm_ev_chosen.status                */
    uint32_t path_length;           /* sent before in WM_PORTAL_PATH         */
    uint32_t reserved;              /* 0                                     */
};

struct wm_portal_port {
    struct wm_header header;
    uint32_t ticket;
    uint32_t reserved;
};

struct wm_portal_finish {           /* WM_EV_PORTAL_FINISH, to the portal    */
    struct wm_header header;
    uint32_t ticket;
    uint32_t commit;
};

struct wm_portal_saved {
    struct wm_header header;
    uint32_t ticket;
    int32_t  status;
};

struct wm_fullscreen {
    struct wm_header header;        /* window = one of ours                  */
    uint32_t on;                    /* 1: full screen; 0: back               */
    uint32_t reserved;              /* 0                                     */
};

/*
 * THE WINDOW LIST
 *
 * WM_LIST_WINDOWS: the desktop answers with one WM_EV_WINDOW per window
 * the asker may see whose id is above `after`, oldest first, at most
 * WM_LIST_PAGE of them, then WM_EV_WINDOW_LIST_END with the same
 * `request`, the count and `more` = 1 if there are others: ask again
 * with `after` = the last id received. (Pages keep an answer well inside
 * a program's message queue.)
 *
 * WM_WATCH_WINDOWS (on = 1): from now on, a WM_EV_WINDOW_CHANGED for each
 * change to a window the asker may see: created, closed, title, active,
 * minimized, restored, maximized, unmaximized. (on = 0 stops it.) Like
 * every message from the desktop, they wait for a busy program (main.c's
 * backlog); a program that reads nothing for long can lose some. Then
 * the desktop remembers it, and as soon as the program takes messages
 * again it sends ONE WM_EV_WINDOW_LIST_OVERFLOW (however many were lost;
 * `lost` counts them), in order: the changes before it may be
 * incomplete, so the watcher lists the windows again, and the changes
 * after it are complete again. (A program older than this message
 * ignores it, as every unknown event.)
 *
 * WM_WINDOW_ACTION: activate (raise, restore, focus), minimize, restore
 * or close another window. CLOSE is the polite kind: the window's program
 * gets WM_EV_CLOSE, exactly as if the user had clicked X, and may ask to
 * save, or say no. (Ending a program by force is the Task Manager's job,
 * through SYS_PROCESS_END, not the window protocol's.) The answer is
 * WM_EV_ACTION_DONE with 0 or an error: -ENOENT (no such window), -EPERM
 * (see below), -EINVAL (unknown action, or one the window can't do: the
 * desktop's own dialogs can't be minimized). A SYSTEM window - the file
 * chooser, the root dialog, a question from the system's own /bin/portalk
 * - and the desktop's own are the person's to answer: a program may bring
 * one forward (ACTIVATE, RESTORE) but never close or minimize it (-EPERM;
 * audit 15).
 *
 * WHO MAY SEE AND CONTROL WHICH WINDOWS
 * A program may list, watch and act on a window if it runs as the SAME
 * USER as the window's program - or as root (the system's own services:
 * the session's desktop, a shell started by root). The desktop's own
 * windows (Run, About, messages) belong to the user the desktop runs as.
 * The kernel tells the desktop who each program is (the sender's pid in
 * every message, its user from SYS_STATS), so the rule cannot be lied
 * around. Everyone else's windows are simply not in the list.
 * Asking needs a connection (WM_HELLO), because the answers go to the
 * program's event port.
 */
#define WM_PROGRAM_MAX      32      /* a program's name: "files"             */
#define WM_LIST_PAGE        16      /* windows per WM_LIST_WINDOWS answer     */
#define WM_APP_NAME_MAX     32      /* the catalog's name for it: "Files"    */

/* wm_window_entry.state */
#define WM_STATE_ACTIVE     (1u << 0)   /* has the keyboard focus            */
#define WM_STATE_MINIMIZED  (1u << 1)
#define WM_STATE_MAXIMIZED  (1u << 2)
#define WM_STATE_RESIZABLE  (1u << 3)
#define WM_STATE_DESKTOP    (1u << 4)   /* one of the desktop's own windows  */
#define WM_STATE_HIDDEN     (1u << 5)   /* can't be seen now: minimized,
                                           covered, or behind the lock     */
#define WM_STATE_FULLSCREEN (1u << 6)   /* has the whole screen (WM_FULLSCREEN) */

struct wm_window_entry {
    uint32_t id;                    /* the window (as in wm_header.window)   */
    uint32_t state;                 /* WM_STATE_*                            */
    int64_t  pid;                   /* its program                           */
    uint32_t uid;                   /* ... and the user that runs as         */
    uint32_t workspace;             /* 0: Kovalen has one workspace so far   */
    char     title[WM_TITLE_MAX];
    char     program[WM_PROGRAM_MAX];   /* "files"; "desktop" for its own    */
    char     app[WM_APP_NAME_MAX];  /* "Files" if it is in the app list, or "" */
    char     icon[WM_ICON_MAX];     /* its icon's name in /res               */
};

struct wm_list_windows {
    struct wm_header header;        /* window = 0                            */
    uint32_t request;               /* echoed in the answers                 */
    uint32_t after;                 /* only windows with a larger id (0: all) */
};

struct wm_watch_windows {
    struct wm_header header;        /* window = 0                            */
    uint32_t on;
    uint32_t reserved;
};

enum wm_window_action_kind {
    WM_ACTION_ACTIVATE = 1,
    WM_ACTION_MINIMIZE = 2,
    WM_ACTION_RESTORE  = 3,         /* un-minimize without taking the focus  */
    WM_ACTION_CLOSE    = 4,         /* polite: the program gets WM_EV_CLOSE  */
};

struct wm_window_action {
    struct wm_header header;        /* window = the window to act on         */
    uint32_t action;                /* enum wm_window_action_kind            */
    uint32_t request;               /* echoed in WM_EV_ACTION_DONE           */
};

struct wm_get_stats {
    struct wm_header header;        /* window = 0                            */
    uint32_t request;
    uint32_t reserved;
};

/*
 * DRAG AND DROP
 *
 * What travels is a list of FILE PATHS, nothing else: no file contents,
 * no handles to files. The program the files are dropped on reads,
 * copies or moves them itself, with its own rights - so a drop can never
 * give a program anything it couldn't already open. The desktop owns the
 * drag: it checks the list, draws it under the pointer, finds the window
 * below and tells it, and decides when it ends.
 *
 *   source                     desktop                       target
 *   (button down in its window, pointer moved a few pixels)
 *   WM_DRAG_START ---------->  checks the source owns the window the
 *   WM_DRAG_DATA x n ------->  button went down in; collects the paths,
 *                              checks them all
 *               <----------- WM_EV_DRAG_STARTED (0 + drag id, or error)
 *                              the pointer comes over a window:
 *                              WM_EV_DRAG_ENTER (+ the paths) -------->
 *                              WM_EV_DRAG_OVER (moves, Ctrl/Shift) --->
 *                                  <--------------- WM_DRAG_ANSWER (copy,
 *                                                   move, or 0: refused)
 *                              button up over it, last answer not 0:
 *               <----------- WM_EV_DRAG_DONE      WM_EV_DROP --------->
 *                              (dropped, action)      the target copies
 *                                                     or moves the files
 *
 * WM_DRAG_START: `window` is one of the source's windows, and it must be
 * the window the left button went down in, with the button still held
 * (-EPERM otherwise: a program can't start a drag the person didn't
 * make, nor take over another program's press); one drag at a time
 * (-EBUSY). `count` paths of `bytes` bytes in all follow in WM_DRAG_DATA
 * pieces, in order, each naming the same `request`: the paths one after
 * the other, each ending with its '\0'. At most WM_DRAG_PATHS_MAX paths
 * and WM_DRAG_BYTES_MAX bytes this way (-E2BIG). Only the program and window that
 * sent the START may send its pieces (anyone else's are ignored, and a
 * piece out of order ends it with -EINVAL). When the last piece is in,
 * every path is checked (wm_drag_paths_check in wm.h, the same function
 * the library uses on the way in): absolute and canonical ("/a/b", no
 * "." or ".." parts, no "//", no '/' at the end, not "/" itself),
 * shorter than FILE_PATH_MAX (-ENAMETOOLONG), no control characters,
 * exactly `count` of them filling exactly `bytes` (-EINVAL). The answer
 * is WM_EV_DRAG_STARTED with `error` 0 and the drag's id, or the error;
 * a button released before the last piece came is -ECANCELED. From then
 * on the source's window gets no pointer input until the drag ends.
 *
 * WM_DRAG_START_SHARED: a bigger list (K263) - the same struct and the
 * same rules, but no pieces follow: the paths are in the shared memory
 * attached (READ is enough), at its start, `bytes` of them. At most
 * WM_DRAG_SHARED_PATHS_MAX paths and WM_DRAG_SHARED_BYTES_MAX bytes
 * (-E2BIG). The desktop asks the kernel how big the memory really is
 * (MEMORY_SHM_SIZE, abi/memory.h) before it maps it: nothing attached,
 * something that is not shared memory, or less of it than `bytes`:
 * -EINVAL. It copies the list out at once and checks its copy, so the
 * source writing to the memory afterwards changes nothing. The library
 * sends a list this way only when it is too big for pieces; the answer
 * is WM_EV_DRAG_STARTED as for pieces.
 *
 * `actions` says what the source allows: WM_DRAG_COPY, WM_DRAG_MOVE (not
 * out of a folder it can't change). The target chooses within it. A move
 * may go to the Trash: Files' sidebar Trash place answers WM_DRAG_MOVE
 * whatever the keys, and on the drop moves the files there as Delete
 * does (fileops' trash_drop_decide, trash_put).
 *
 * WHO SEES THE PATHS
 * Only the window under the pointer, and only if its program runs as the
 * same user as the source's (wm_drag_may_see): a drag never shows one
 * user's file names to another user's program, and never reaches a
 * window run as root from a person's program (K539 final review: root
 * Files would copy or move what a person's program named, with root's
 * rights - a confused deputy). A root window's drags go to root windows. The
 * desktop's background is a target too (its icons: ~/Desktop).
 * WM_EV_DRAG_ENTER attaches a READ-only shared memory copy of the list,
 * made for that window alone; its `bytes` and `count` say what is in it
 * (the library checks it again before handing it on). However the source
 * sent it, the list can be as big as WM_DRAG_SHARED_*_MAX; a program
 * built before K263 sees such a drag without its paths (its library
 * refuses lists over WM_DRAG_PATHS_MAX / WM_DRAG_BYTES_MAX).
 *
 * WM_DRAG_ANSWER: from the program of the window the drag is over (now),
 * for the current drag id, else ignored: what a drop at the last
 * position would do - WM_DRAG_COPY, WM_DRAG_MOVE, or 0 (refused: a
 * folder into itself, a read-only folder, a part of the window that
 * takes nothing). The pointer shows it. A window that never answers
 * refuses.
 *
 * Ending: the button goes up over a window whose last answer was not 0:
 * WM_EV_DROP there (`action` = that answer; `modifiers` as they are now)
 * and WM_EV_DRAG_DONE to the source with WM_DRAG_DROPPED. Anywhere else
 * (a refusing window, the panel, a frame), Esc, the source's
 * WM_DRAG_CANCEL, or the source or its window going away: the target
 * gets WM_EV_DRAG_LEAVE and the source WM_EV_DRAG_DONE with
 * WM_DRAG_CANCELLED. Every drag that started ends with exactly one
 * WM_EV_DRAG_DONE.
 */
#define WM_DRAG_PATHS_MAX   256         /* paths in one drag sent in pieces    */
#define WM_DRAG_BYTES_MAX   16384       /* all of them, each with its '\0'     */
/* WM_DRAG_START_SHARED's limits (K263): what any drag may carry. 8 MiB
 * holds 65536 paths of 128 bytes; the desktop keeps one copy, and each
 * window the drag goes over gets its own while it is over it. */
#define WM_DRAG_SHARED_PATHS_MAX  65536
#define WM_DRAG_SHARED_BYTES_MAX  (8 * 1024 * 1024)
#define WM_DRAG_PIECE_MAX   224         /* bytes of paths per WM_DRAG_DATA     */
#define WM_DRAG_COPY        1u          /* actions: the target copies them     */
#define WM_DRAG_MOVE        2u          /* ... moves them                      */
#define WM_DRAG_DROPPED     1u          /* wm_ev_drag_done.result              */
#define WM_DRAG_CANCELLED   2u

struct wm_drag_start {
    struct wm_header header;        /* window = ours, where the press was    */
    uint32_t request;               /* echoed in WM_EV_DRAG_STARTED          */
    uint32_t actions;               /* WM_DRAG_COPY | WM_DRAG_MOVE           */
    uint32_t count;                 /* paths                                 */
    uint32_t bytes;                 /* all of them, '\0's included           */
};

struct wm_drag_data {
    struct wm_header header;        /* window = the same                     */
    uint32_t request;               /* the START's                           */
    uint32_t offset;                /* where this piece goes: the bytes sent
                                       so far                              */
    uint32_t length;                /* 1 .. WM_DRAG_PIECE_MAX                */
    uint32_t reserved;
    char     data[WM_DRAG_PIECE_MAX];
};

struct wm_drag_answer {
    struct wm_header header;        /* window = ours, the one it is over     */
    uint32_t drag;                  /* the id from WM_EV_DRAG_ENTER          */
    uint32_t action;                /* WM_DRAG_COPY, WM_DRAG_MOVE or 0       */
};

struct wm_drag_cancel {
    struct wm_header header;        /* window = the source window            */
    uint32_t drag;
    uint32_t reserved;
};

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
    /* v0.3 Foundation (K9). */
    WM_EV_FRAME = 111,      /* your frame is on the screen (WM_FRAME)      */
    WM_EV_WINDOW,           /* 112: one window of a WM_LIST_WINDOWS answer */
    WM_EV_WINDOW_LIST_END,  /* 113: ... and the end of it                  */
    WM_EV_WINDOW_CHANGED,   /* 114: a window we watch changed              */
    WM_EV_ACTION_DONE,      /* 115: the answer to WM_WINDOW_ACTION         */
    WM_EV_STATS,            /* 116: the answer to WM_GET_STATS             */
    WM_EV_TRAY_MENU,        /* 117: an item of a tray icon's menu was chosen */
    WM_EV_SUMMON,           /* 118: the person asked for this program      */
    /* Drag and drop (December 2026). */
    WM_EV_DRAG_STARTED,     /* 119: the answer to WM_DRAG_START + DATA     */
    WM_EV_DRAG_ENTER,       /* 120: a drag came over this window (attach:
                               its paths, shm READ)                        */
    WM_EV_DRAG_OVER,        /* 121: ... moved, or the keys changed         */
    WM_EV_DRAG_LEAVE,       /* 122: ... went away, or was cancelled        */
    WM_EV_DROP,             /* 123: ... was dropped here: do it            */
    WM_EV_DRAG_DONE,        /* 124: the drag we started ended              */
    /* Window-list overflow marker (December 2026, K123). */
    WM_EV_WINDOW_LIST_OVERFLOW, /* 125: change events we watch were lost:
                                   list the windows again              */
    /* The person's system-wide choices (December 2026, K481). */
    WM_EV_SETTINGS,         /* 126: they changed (struct wm_ev_settings) */
    /* The system file chooser (December 2026, TK5a). */
    WM_EV_CHOSEN_PATH,      /* 127: a piece of the chosen path             */
    WM_EV_CHOSEN,           /* 128: the answer to WM_CHOOSE (attach: the
                               file or folder)                             */
    WM_EV_SAVED,            /* 129: the answer to WM_SAVE_FINISH           */
    WM_EV_PORTAL_FINISH,    /* 130: to a portal's own port: finish a save   */
    WM_EV_MENUBAR,          /* 131: the panel shows your menu bar, or stops
                               (struct wm_ev_menubar)                      */
    WM_EV_MENU_OPEN,        /* 132: open (or close) one of its menus
                               (struct wm_ev_menu_open)                    */
    WM_EV_KEY_TARGET,       /* 133: where the on-screen keyboard's keys go
                               now, or why they don't (struct
                               wm_ev_key_target)                          */
    WM_EV_MAGNIFIER,        /* 134: the lens as the desktop shows it, or why
                               not (struct wm_ev_magnifier)               */
    WM_EV_SNIP,             /* 135: the snip the person took, or why none
                               (struct wm_ev_snip; attach: its pixels,
                               shm READ, when result is WM_SNIP_OK)       */
    WM_EV_TRANSFER_PORT,    /* 136: answer to WM_TRANSFER_CONNECT (struct
                               wm_ev_transfer_port; attach: transferk's
                               port, SEND only, when status is 0)         */
    WM_EV_ISLAND,           /* 137: one of our live islands: a button
                               pressed, closed, ended, or a SET refused
                               (struct wm_ev_island; K1310 step 2)       */
    WM_EV_MEDIA,            /* 138: a control of our media session pressed,
                               or a SET/ART refused (struct wm_ev_media;
                               K1310 step 3)                              */
};

struct wm_ev_welcome {
    struct wm_header header;
    uint32_t version;
    int32_t  screen_width, screen_height;
    int32_t  work_height;           /* the screen above the taskbar          */
    uint32_t refresh_mhz;           /* the screen's refresh rate, in 1/1000 Hz
                                       (60000 = 60 Hz): the desktop composes
                                       at most this often                  */
};

/*
 * The person's system-wide choices as programs follow them (K481; the
 * keys and what they mean are in user/include/system_prefs.h): the
 * desktop reads the "system" settings, settles "automatic" into dark or
 * light by the hour, and sends this. `serial` grows by one at each
 * change, so a program can tell a new value from a repeat. `reserved`
 * is zero.
 */
struct system_choices {
    uint32_t serial;
    uint8_t  dark;                  /* 1 dark, 0 light                   */
    uint8_t  accent;                /* 0 blue ... 7 graphite             */
    uint16_t scale;                 /* 100..200 per cent, steps of 25    */
    uint16_t text_size;             /* 100, 125 or 150 per cent          */
    uint8_t  reduce_motion, focus_always;
    uint8_t  week_start;            /* ISO weekday: 1 Monday, 6, 7 Sunday */
    uint8_t  date_format;           /* 0 dmy, 1 mdy, 2 ymd               */
    uint8_t  temperature;           /* 0 Celsius, 1 Fahrenheit           */
    uint8_t  agent_requests;        /* 0 ask, 1 never                    */
    uint8_t  high_contrast;         /* 1: "High contrast black" (TK9)    */
    uint8_t  reserved[3];
};
_Static_assert(sizeof(struct system_choices) == 20, "the choices are part of the protocol");

/*
 * WM_EV_SETTINGS: the person's choices. Sent right after WM_EV_WELCOME
 * (so the first window is already drawn their way: the library waits
 * for it while connecting), and again when the person changes one (in Settings,
 * or "automatic" turned dark or light at its hour). Sent to every
 * connected program, once per change (choices.serial grows); a program
 * whose port is full misses it and gets the next one, which carries
 * everything, so nothing is lost but a step. A program refuses choices
 * that are not system_choices_valid and keeps what it had.
 */
struct wm_ev_settings {
    struct wm_header      header;
    struct system_choices choices;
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
    int32_t  error;                 /* -EINVAL, -ENOMEM, -EMFILE, -EDQUOT
                                       (the program's or its account's),
                                       -ENFILE (the desktop's table is
                                       full but for the system's own)...  */
};

/* Pointer coordinates (x, y) are relative to the window's contents;
 * they can be outside it while a button is held (dragging). */
struct wm_ev_input {
    struct wm_header header;
    struct input_event event;
};

/* Since December 2026 (the on-screen keyboard): a WM_EV_INPUT that says
 * where the event came from. The desktop sends it only for a key the
 * on-screen keyboard typed; the person's own devices still send the
 * plain wm_ev_input above, and a message that short means
 * WM_INPUT_FROM_DEVICE. A program built before reads only the first
 * part (its library takes messages at least that long), so the app
 * interface's version 1 is unchanged. */
struct wm_ev_input_from {
    struct wm_ev_input input;
    uint32_t origin;                /* WM_INPUT_FROM_*                       */
    uint32_t reserved;              /* 0                                     */
};
#define WM_INPUT_FROM_DEVICE    0u  /* the person's keyboard or mouse        */
#define WM_INPUT_FROM_KEYBOARD  1u  /* the system's on-screen keyboard
                                       (/bin/vkeyboard; WM_KEY_SEND): a key
                                       the person clicked on the screen     */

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

/* WM_EV_ISLAND (LIVE ISLANDS, above): `what` happened to island `id`.
 * BUTTON: `button` (0 or 1) was pressed by the person. CLOSED: the
 * person closed it with X. HIDDEN: an ongoing progress island was taken
 * off the screen (X, or the bell opened); it is still ours. ENDED: its
 * time ran out, the bell opened or was cleared, or pop-ups are off; the
 * id is free. REFUSED: a SET was refused and changed nothing: `error`
 * (-EINVAL, -ENOSPC, -EPERM, -ESRCH) and `rule` (enum wm_island_rule). */
#define WM_ISLAND_EV_BUTTON   1u
#define WM_ISLAND_EV_CLOSED   2u
#define WM_ISLAND_EV_HIDDEN   3u
#define WM_ISLAND_EV_ENDED    4u
#define WM_ISLAND_EV_REFUSED  5u
struct wm_ev_island {
    struct wm_header header;        /* window = 0                            */
    uint32_t id;
    uint32_t what;                  /* WM_ISLAND_EV_*                        */
    uint32_t button;                /* BUTTON: 0 .. WM_ISLAND_BUTTONS - 1    */
    int32_t  error;                 /* REFUSED: a negative errno; else 0     */
    uint32_t rule;                  /* REFUSED: enum wm_island_rule; else 0  */
    uint32_t generation;            /* the island's (LIVE ISLANDS, GENERATIONS) */
};

/* WM_EV_MEDIA (MEDIA SESSIONS, above). */
#define WM_MEDIA_EV_PLAY_PAUSE  1u
#define WM_MEDIA_EV_NEXT        2u
#define WM_MEDIA_EV_PREVIOUS    3u
#define WM_MEDIA_EV_SEEK        4u
#define WM_MEDIA_EV_STOP        5u
#define WM_MEDIA_EV_REFUSED     6u
#define WM_MEDIA_FROM_ISLAND    1u      /* the person's pointer on the island */
#define WM_MEDIA_FROM_KEY       2u      /* the person's media key            */
struct wm_ev_media {
    struct wm_header header;        /* window = 0                            */
    uint32_t what;                  /* WM_MEDIA_EV_*                         */
    uint32_t origin;                /* WM_MEDIA_FROM_*; REFUSED: 0           */
    uint32_t position_ms;           /* SEEK: where to; else 0                */
    int32_t  error;                 /* REFUSED: a negative errno; else 0     */
    uint32_t rule;                  /* REFUSED: enum wm_media_rule; else 0   */
    uint32_t reserved;              /* 0                                     */
};
_Static_assert(sizeof(struct wm_ev_media) == 32, "message layout");
_Static_assert(sizeof(struct wm_media_art) == 24, "message layout");
_Static_assert(sizeof(struct wm_media_clear) == 16, "message layout");

/* WM_EV_TRAY_MENU: item `item` (an index into what WM_TRAY_MENU sent)
 * of tray icon `id`'s menu was chosen. */
struct wm_ev_tray_menu {
    struct wm_header header;        /* window = 0                            */
    uint32_t id;
    uint32_t item;
};

/* WM_EV_SUMMON: the person asked for this program with a desktop-wide
 * shortcut (`reason`): show your window and put the keyboard where they
 * will type. Only the program the shortcut belongs to gets it - Search,
 * for Ctrl+Space (user/include/search_prefs.h) - and the desktop has
 * already raised and focused its window, if it has one. */
#define WM_SUMMON_SHORTCUT  1u
/*
 * KOVALEN LOOK (the owner's design, PLAN.md K570). With the panel's
 * "Kovalen Look" on, the focused, maximized window has no title bar: its
 * menu bar's titles are shown in the panel, after the open-apps button,
 * and the panel's Applications text becomes the app's name.
 *
 *   - A program that has a menu bar says what its titles are with
 *     WM_MENUBAR whenever they change (text, enabled, open): count 0 for
 *     none. The desktop keeps the last one per window and uses it only
 *     while the window is in the look; a program that never sends one
 *     keeps its own title bar and menu bar (Paint, Photos).
 *   - WM_EV_MENUBAR tells the window it has entered the look (count > 0:
 *     x[i] is where title i's menu opens, in the window's pixels - under
 *     its title in the panel, or under the panel's "..." for a title that
 *     didn't fit; `top` how far down they hang) or left it (count 0). Meanwhile the program hides its
 *     own menu bar; the window's size changes with WM_EV_RESIZE as usual.
 *   - WM_EV_MENU_OPEN: the person clicked title `index` in the panel (or
 *     moved onto it with another menu open): open that menu at x[index]
 *     and `top` in the window, right under the panel. -1: close the
 *     window's menus (a click elsewhere on the panel).
 *   - The keyboard is unchanged: Alt, F10 and Alt+letter are the
 *     program's, which opens the menus itself; WM_MENU_FOCUSED shows the
 *     panel where the keys are.
 *
 * The texts are the program's: the panel shows them in its own theme,
 * cut to fit, and only ever beside the app's name - an app can't pass
 * its menus off as the system's.
 */
#define WM_MENUBAR_MAX      10      /* titles                                */
#define WM_MENU_TEXT_MAX    20      /* bytes of a title, UTF-8, with the '\0' */
#define WM_MENU_ENABLED     (1u << 0)
#define WM_MENU_OPEN        (1u << 1)   /* its menu is open now               */
#define WM_MENU_FOCUSED     (1u << 2)   /* the keys are on it (F10, Alt)      */
#define WM_MENU_FLAGS_KNOWN (WM_MENU_ENABLED | WM_MENU_OPEN | WM_MENU_FOCUSED)
#define WM_MENU_NO_ACCESS   0xFF        /* access_at: no access key           */

struct wm_menu_title {
    char    text[WM_MENU_TEXT_MAX];     /* without its access key's '&'      */
    uint8_t flags;                      /* WM_MENU_*                         */
    uint8_t access_at;                  /* the byte of its Alt+letter in text
                                           (underlined while the keys are on
                                           the bar), or WM_MENU_NO_ACCESS     */
    uint8_t reserved[2];                /* zero                              */
};
_Static_assert(sizeof(struct wm_menu_title) == 24, "a menu title is part of the protocol");

struct wm_menubar {                     /* WM_MENUBAR                        */
    struct wm_header     header;
    uint32_t             count;         /* 0..WM_MENUBAR_MAX                 */
    uint32_t             reserved;      /* zero                              */
    struct wm_menu_title titles[WM_MENUBAR_MAX];
};
_Static_assert(sizeof(struct wm_menubar) <= 256, "one message");

struct wm_ev_menubar {                  /* WM_EV_MENUBAR                     */
    struct wm_header header;
    uint32_t         count;             /* 0: out of the look                */
    int32_t          top;               /* where the menus hang from: 0, or
                                           below an auto-hiding panel that
                                           covers the window's top          */
    int32_t          x[WM_MENUBAR_MAX]; /* where each title's menu opens     */
};
_Static_assert(sizeof(struct wm_ev_menubar) <= 256, "one message");

struct wm_ev_menu_open {                /* WM_EV_MENU_OPEN                   */
    struct wm_header header;
    int32_t          index;             /* a title, or -1: close the menus   */
    uint32_t         reserved;
};

struct wm_ev_summon {
    struct wm_header header;        /* window = 0                            */
    uint32_t reason;                /* WM_SUMMON_*                           */
    uint32_t reserved;
};

/*
 * WM_EV_FRAME: the answer to WM_FRAME. All times are CLOCK_ID_MONOTONIC
 * nanoseconds (clock_get_ns), the clock a sound player's position can be
 * compared with.
 *   frame      the desktop's frame counter (grows by one per frame
 *              composed; a gap means frames in which the window was not
 *              due a callback)
 *   time_ns    when that frame was put on the screen: the moment the
 *              copy to the framebuffer finished. There is no "vertical
 *              blank" signal from a firmware framebuffer, so the picture
 *              actually lights up during the screen's next refresh - at
 *              most one period later.
 *   period_ns  the time between frames (16 666 667 at 60 Hz)
 *   next_ns    when the desktop will compose its next frame: a program
 *              that presents before then is shown in it. A video player
 *              picks the picture that is due at next_ns + period_ns / 2.
 */
struct wm_ev_frame {
    struct wm_header header;
    uint64_t frame;
    uint64_t time_ns;
    uint64_t period_ns;
    uint64_t next_ns;
};

struct wm_ev_window {               /* WM_EV_WINDOW and WM_EV_WINDOW_CHANGED */
    struct wm_header header;        /* window = entry.id                     */
    uint32_t request;               /* WM_EV_WINDOW: the list's request      */
    uint32_t change;                /* WM_EV_WINDOW_CHANGED: WM_CHANGE_*     */
    struct wm_window_entry entry;   /* as it is now (CLOSED: as it was)      */
};

enum wm_window_change {
    WM_CHANGE_CREATED = 1,
    WM_CHANGE_CLOSED,
    WM_CHANGE_TITLE,
    WM_CHANGE_ACTIVATED,            /* became the active window              */
    WM_CHANGE_MINIMIZED,
    WM_CHANGE_RESTORED,             /* shown again after being minimized     */
    WM_CHANGE_MAXIMIZED,
    WM_CHANGE_UNMAXIMIZED,
    WM_CHANGE_FULLSCREEN,           /* took, or gave back, the whole screen  */
    /* Never sent by the desktop: the wm library's WM_EVENT_WINDOW_LIST
     * for a WM_EV_WINDOW_LIST_OVERFLOW (entry empty): list again. */
    WM_CHANGE_LIST_AGAIN = 10,
};

struct wm_ev_window_list_end {
    struct wm_header header;        /* window = 0                            */
    uint32_t request;
    uint32_t count;                 /* WM_EV_WINDOW messages sent before it  */
    uint32_t more;                  /* 1: ask again with `after` = last id   */
    uint32_t reserved;
};

struct wm_ev_window_list_overflow {
    struct wm_header header;        /* window = 0                            */
    uint32_t lost;                  /* WM_EV_WINDOW_CHANGED dropped since the
                                       last marker (at least 1)             */
    uint32_t reserved;              /* 0                                     */
};

struct wm_ev_action_done {
    struct wm_header header;        /* window = the window acted on          */
    uint32_t request;
    int32_t  error;                 /* 0, -ENOENT, -EPERM, -EINVAL           */
};

/*
 * WM_EV_STATS: how smoothly the desktop composes (also shown on the
 * screen by Super+F, or `desktop --stats`). Anyone connected may ask.
 * Frame times are nanoseconds; "missed" counts refresh slots in which a
 * frame was due but none was made (the desktop was late).
 */
struct wm_ev_stats {
    struct wm_header header;        /* window = 0                            */
    uint32_t request;
    uint32_t refresh_mhz;
    uint64_t period_ns;
    uint64_t frames;                /* composed since the desktop started    */
    uint64_t missed;                /* refresh slots missed                  */
    uint64_t last_frame;            /* the number of the last frame...       */
    uint64_t last_time_ns;          /* ... when it reached the screen        */
    uint64_t last_pixels;           /* ... and how many pixels it repainted
                                       and copied to the screen            */
    uint64_t pixels;                /* all frames together                   */
    uint64_t screen_pixels;         /* width x height                        */
    uint64_t compose_ns_avg;        /* drawing + copying a frame, recent ones */
    uint64_t compose_ns_max;        /* ... the slowest of the recent ones    */
    uint64_t copy_ns_avg;           /* of which copying to the framebuffer   */
    uint64_t late_ns_max;           /* how late after its slot a recent frame
                                       started (the wake-up's precision)   */
    uint64_t callbacks;             /* WM_EV_FRAME sent, all windows         */
};

/* WM_EV_DRAG_STARTED: the answer to a WM_DRAG_START and its pieces. */
struct wm_ev_drag_started {
    struct wm_header header;        /* window = the source window            */
    uint32_t request;
    int32_t  error;                 /* 0, -EPERM, -EBUSY, -E2BIG, -EINVAL... */
    uint32_t drag;                  /* the drag's id (error 0)               */
    uint32_t reserved;
};

/* WM_EV_DRAG_ENTER / OVER / LEAVE and WM_EV_DROP, to the window under
 * the pointer. ENTER attaches the paths (shm, READ only): `count` paths
 * of `bytes` bytes, as WM_DRAG_DATA carried them. */
struct wm_ev_drag {
    struct wm_header header;        /* window = the target window            */
    uint32_t drag;
    int32_t  x, y;                  /* the pointer, in the window's contents */
    uint32_t modifiers;             /* MOD_* now (Ctrl copies, Shift moves)  */
    uint32_t actions;               /* what the source allows                */
    uint32_t action;                /* DROP: the target's last answer        */
    uint32_t count;                 /* ENTER: paths in the attachment        */
    uint32_t bytes;                 /* ENTER: their size                     */
};

/* WM_EV_DRAG_DONE: the drag this program started is over. */
struct wm_ev_drag_done {
    struct wm_header header;        /* window = the source window            */
    uint32_t drag;
    uint32_t result;                /* WM_DRAG_DROPPED or WM_DRAG_CANCELLED  */
    uint32_t action;                /* DROPPED: what the target said it does */
    uint32_t reserved;
};

/*
 * THE ON-SCREEN KEYBOARD (December 2026; the Virtual Keyboard app,
 * user/programs/vkeyboard, docs/VKEYBOARD.md; desktop/vkeys.c)
 *
 * WM_FLAG_NO_FOCUS: a window that a click never makes active. It is
 * raised and gets the pointer as any window does, but the keyboard focus
 * stays with the window that had it - so a person can click keys on the
 * screen while the text they type into keeps its caret. Only the
 * system's on-screen keyboard may open one (rules 1 and 2 below; anyone
 * else's WM_CREATE with it fails -EPERM): a window that takes clicks
 * without moving the focus is what a fake keyboard needs to catch what a
 * person types, so nothing else gets it (no other program needs it).
 *
 * WM_KEY_SEND: a key of the on-screen keyboard, pressed, repeated or let
 * go. The desktop types it into the window that has the keys as an
 * ordinary key event (WM_EV_INPUT, as a struct wm_ev_input_from with
 * origin WM_INPUT_FROM_KEYBOARD),
 * working out its character itself with the person's keyboard layout
 * (the kernel's keymap, the one the hardware keyboard's keys go
 * through), with the on-screen keyboard's own Shift, Ctrl, Alt, AltGr
 * and Win held as it pressed them and its own Caps, Num and Scroll Lock.
 * Nothing goes through the kernel's input: a key sent so is never Ctrl+
 * Alt+Del, never the agents' stop key, never a desktop shortcut (Super,
 * Alt+Tab, Alt+F4) - it reaches the active window and nothing else.
 *
 * The desktop takes a key only when ALL of these hold, and otherwise
 * refuses it (docs/AI.md 3.1: the refusal says which rule decided):
 *   1. the sender is the system's on-screen keyboard: /bin/vkeyboard from
 *      the boot image (a system program), started by this desktop itself
 *      (its child: the Applications menu, Run, WM_KEYBOARD_START) - the
 *      way the desktop knows its portalk (portal.c). One started any
 *      other way (from a terminal, by another program) is refused;
 *   2. it runs as the person the desktop runs as (logged in) - so never
 *      root on another account's desktop (on root's own desktop the person is root; owner, 25 December 2026) -
 *      and it is not an agent (docs/AGENTS.md: an agent has no screen and
 *      no keyboard; PROCESS_DETAIL_AGENT says so);
 *   3. `header.window` is its own WM_FLAG_NO_FOCUS window, shown (not
 *      minimized);
 *   4. the person's own pointer - the hardware's, which no program and
 *      no agent can move - is on that window, or left it less than
 *      WM_KEYS_POINTER_GRACE_MS ago: a key is sent because a person
 *      clicked or hovered there, never by a program on its own; and the
 *      keyboard has been where it is, as it is, for WM_KEYS_SETTLE_MS:
 *      not just shown, raised, moved, docked, or uncovered by a window
 *      over it going (WM_KEYS_JUST_SHOWN) - so a program can't bring the
 *      keyboard up under a click the person meant for something else;
 *   5. a window of a program of the person's own account has the keys:
 *      not a program run as root (`sudo files`) or as another account
 *      (`su`) (WM_KEYS_OTHER_ACCOUNT), not the desktop's own (Run,
 *      its dialogs, the panel's pop-ups), not a system window (the file
 *      chooser, an agent's question); while the root dialog is up every
 *      key is refused ("Keys off: the system's password dialog is open"),
 *      and while any other portalk window is up too ("system windows
 *      take only real keys"); and never while the screen is locked or a
 *      lock is on its way (WM_KEYS_LOCKED);
 *   6. at most WM_KEYS_BURST keys at once, then WM_KEYS_PER_SECOND a
 *      second (a stuck program can't flood a window).
 * A refused key is answered with WM_EV_KEY_TARGET (below); a taken one
 * is not answered. Keys the on-screen keyboard holds down are let go
 * (released to the window that got them) when the keys move to another
 * window, when a rule stops holding, and when the keyboard goes.
 *
 * WM_EV_KEY_TARGET: where the keys go now - the active window's title -
 * or the rule that stops them, in the person's words. Sent to the
 * on-screen keyboard when it opens its no-focus window, whenever the
 * answer changes (another window takes the keys, its title changes, the
 * root dialog comes up), after each refused key, and as the answer to
 * WM_DOCK. Its `modifiers` are the on-screen keyboard's modifiers and
 * locks as the desktop holds them (what its next key types with).
 *
 * WM_DOCK: keep the bottom `height` pixels of the work area for the
 * sender's no-focus window (the same rules 1-3 as a key): the window
 * becomes as wide as the screen, without a frame, along the bottom, and
 * maximized windows fit above it (the work area shrinks). height 0 gives
 * it back: the window gets a frame again, where it was before. At most
 * half the work area; one dock at a time. The dock goes when the window
 * closes or its program ends. Answered with WM_EV_KEY_TARGET
 * (dock_height: what is kept now; a WM_EV_RESIZE follows for the size).
 *
 * WM_KEYBOARD_START: a program of the person's (Settings > Accessibility)
 * asks the desktop to start the system's on-screen keyboard - as its own
 * child, which is what rule 1 needs - or, when it runs, to show it.
 * `how` WM_KEYBOARD_AS_SAVED, _DOCKED or _FLOATING. Needs no hello; not
 * answered. Taken only when the person asked, through that program:
 *   - the sender runs as the person the desktop runs as (never root on
 *     another account's desktop), not as an agent and not as a root task (PROCESS_DETAIL_ROOT_TASK);
 *   - it owns the window that has the keys, and the person pressed a key
 *     or a button in the last WM_KEYBOARD_ASK_MS (a background program,
 *     or an agent driving a program's controls, can't pop the keyboard
 *     up under the person's pointer, nor bring back one they closed);
 *   - at most one start taken per WM_KEYBOARD_START_GAP_MS.
 * A refused start is written to the desktop's log with the rule's words.
 * The desktop's own ways (the Applications menu, Run, a program icon)
 * go through the same start without the first two rules - the person
 * is using the desktop itself. However it is asked, at most one keyboard
 * is ever being started: while one started earlier is still running
 * without its window, no other is started.
 */
#define WM_KEYBOARD_PROGRAM       "/bin/vkeyboard"
#define WM_KEYS_POINTER_GRACE_MS  750u
#define WM_KEYS_BURST             32u
#define WM_KEYS_PER_SECOND        40u
#define WM_KEYS_TEXT_MAX          96u   /* bytes of a reason, with the '\0'  */
#define WM_KEYS_SETTLE_MS         500u  /* rule 4: still this long first     */
#define WM_KEYBOARD_ASK_MS        2000u /* WM_KEYBOARD_START: the person's
                                           press in the sender's window     */
#define WM_KEYBOARD_START_GAP_MS  1000u /* one start taken per this long     */

struct wm_key_send {
    struct wm_header header;        /* window = the keyboard's own window    */
    uint32_t key;                   /* enum key_code (abi/input.h)           */
    uint32_t action;                /* KEY_ACTION_PRESS, _REPEAT, _RELEASE   */
};

struct wm_dock {
    struct wm_header header;        /* window = the keyboard's own window    */
    int32_t  height;                /* contents' height to keep, pixels; 0:
                                       give it back                         */
    uint32_t reserved;              /* 0                                     */
};

#define WM_KEYBOARD_AS_SAVED  0u
#define WM_KEYBOARD_DOCKED    1u
#define WM_KEYBOARD_FLOATING  2u
struct wm_keyboard_start {
    struct wm_header header;        /* window = 0                            */
    uint32_t how;                   /* WM_KEYBOARD_*                         */
    uint32_t reserved;              /* 0                                     */
};

/* Why keys are not typed (wm_ev_key_target.reason). */
enum wm_keys_reason {
    WM_KEYS_ON = 0,                 /* they go to `title`                    */
    WM_KEYS_NOT_KEYBOARD,           /* rule 1: not the system's keyboard     */
    WM_KEYS_NOT_PERSON,             /* rule 2: another account, an agent     */
    WM_KEYS_NO_WINDOW,              /* rule 3: not its own shown no-focus window */
    WM_KEYS_NOT_PRESENT,            /* rule 4: the person's pointer isn't on it */
    WM_KEYS_NO_TARGET,              /* rule 5: no window has the keys        */
    WM_KEYS_DESKTOP,                /* rule 5: the desktop's own window has them */
    WM_KEYS_SYSTEM,                 /* rule 5: a system window has them      */
    WM_KEYS_PASSWORD,               /* rule 5: the password dialog is up     */
    WM_KEYS_TOO_FAST,               /* rule 6                                */
    WM_KEYS_BAD_KEY,                /* a key code or action it can't type    */
    WM_KEYS_LOCKED,                 /* the screen is locked                  */
    WM_KEYS_OTHER_ACCOUNT,          /* rule 5: another account's window has
                                       them (root's, on a person's desktop) */
    WM_KEYS_JUST_SHOWN,             /* rule 4: just shown, raised or moved   */
    WM_KEYS_REASON_COUNT
};

struct wm_ev_key_target {
    struct wm_header header;        /* window = the keyboard's window        */
    uint32_t reason;                /* enum wm_keys_reason                   */
    uint32_t modifiers;             /* MOD_*: the keyboard's, as held now    */
    uint32_t refused_key;           /* the key a refusal was for, or 0       */
    int32_t  dock_height;           /* the bottom edge kept for it (0: none) */
    char     title[WM_TITLE_MAX];   /* WM_KEYS_ON: the window keys go to     */
    char     text[WM_KEYS_TEXT_MAX];/* the reason in words ("" when on)      */
};

/*
 * THE MAGNIFIER (December 2026; docs/MAGNIFIER.md). A lens that follows
 * the person's pointer and shows what is under it larger, drawn by the
 * desktop itself as the last thing of every frame (under the pointer
 * only): the picture it magnifies is the desktop's own, so no program
 * ever reads the screen - the Magnifier app only says on or off, the
 * lens's size and its zoom. Its outline is 2 px in the person's accent
 * colour, with the zoom ("4x") at its bottom right.
 *
 * WM_MAGNIFY: `on` 1 shows the lens (0 takes it away) with a view of
 * `width` x `height` pixels at `zoom_pct` (100 = 1x .. 3200 = 32x). The
 * desktop takes it only from the system's Magnifier: /bin/magnifier from
 * the boot image, started by this desktop (its child), run as the person
 * the desktop runs as (root only on root's own desktop), not an agent (an agent has no screen;
 * docs/AGENTS.md) - the same rules 1 and 2 as the on-screen keyboard's.
 * Sizes and zoom out of range are refused, never adjusted silently.
 *
 * WM_EV_MAGNIFIER: the answer to every WM_MAGNIFY, and sent by itself
 * whenever the lens goes away without being asked: the person pressed
 * Super+Esc (always the way to take it away at once). While the screen is
 * locked the secure screen covers the desktop, lens and all; it is back
 * after the unlock. `on` and the sizes are what is shown now; `reason` is
 * WM_MAG_OK or the rule that refused, with `text` in the person's words.
 * The lens also goes when the program that turned it on ends.
 *
 * THE PERSON'S KEYS (K792). While the lens is shown, the desktop takes
 * these keys whatever window has them (and they reach no window):
 *   Super+Plus / Super+Minus (= and -, or the keypad's + and -), and
 *   Super+wheel: the zoom one step up or down (the Magnifier's own steps,
 *   user/include/magnifier_zoom.h);
 *   Super+Alt+Right / Left: the lens WM_MAG_KEY_STEP pixels wider /
 *   narrower; Super+Alt+Down / Up: taller / shorter (within the limits).
 * It changes the lens at once and tells the Magnifier with a
 * WM_EV_MAGNIFIER whose reason is WM_MAG_PERSON_KEYS and whose sizes and
 * zoom are the new ones, so its sliders follow and it keeps them. While
 * the lens is off these keys are not the desktop's.
 */
#define WM_MAGNIFIER_PROGRAM   "/bin/magnifier"
#define WM_MAG_ZOOM_MIN        100u
#define WM_MAG_ZOOM_MAX        3200u
#define WM_MAG_WIDTH_MIN       100
#define WM_MAG_WIDTH_MAX       1200
#define WM_MAG_HEIGHT_MIN      60
#define WM_MAG_HEIGHT_MAX      900
#define WM_MAG_TEXT_MAX        96u   /* bytes of a reason, with the '\0'     */

struct wm_magnify {
    struct wm_header header;        /* window = 0                            */
    uint32_t on;                    /* 1 show, 0 take away                   */
    int32_t  width, height;         /* the view, pixels (outline outside)    */
    uint32_t zoom_pct;              /* 100 .. 3200                           */
};

/* Why the lens isn't as asked (wm_ev_magnifier.reason). */
enum wm_mag_reason {
    WM_MAG_OK = 0,                  /* as asked                              */
    WM_MAG_NOT_MAGNIFIER,           /* not the system's Magnifier            */
    WM_MAG_NOT_PERSON,              /* another account, an agent             */
    WM_MAG_BAD_SIZE,                /* a size or zoom out of range           */
    WM_MAG_NO_MEMORY,               /* the desktop couldn't keep its copy    */
    WM_MAG_PERSON_OFF,              /* the person took it away (Super+Esc)   */
    WM_MAG_REASON_COUNT
};

/* K792 (after the enum, whose WM_MAG_REASON_COUNT v1.1 froze at 6): the
 * lens is shown as the person just changed it with their keys (THE
 * PERSON'S KEYS above) - not a refusal. */
#define WM_MAG_PERSON_KEYS     6u
#define WM_MAG_KEY_STEP        50    /* pixels a size key adds or takes      */

struct wm_ev_magnifier {
    struct wm_header header;        /* window = 0                            */
    uint32_t on;                    /* the lens is shown now                 */
    uint32_t reason;                /* enum wm_mag_reason                    */
    int32_t  width, height;         /* the view as shown (or last asked)     */
    uint32_t zoom_pct;
    uint32_t reserved;              /* 0                                     */
    char     text[WM_MAG_TEXT_MAX]; /* the reason in words ("" when OK)      */
};

_Static_assert(sizeof(struct wm_magnify) == 24, "message layout");
_Static_assert(sizeof(struct wm_ev_magnifier) == 128, "message layout");

/*
 * TRANSFERS (December 2026; docs/TRANSFERS.md section 11). How a program
 * finds the person's transfer service, transferk, without a published
 * port name (a name is first come, first served: any program could take
 * it first and receive every job).
 *
 * The desktop starts /bin/transferk as the person and restarts it if it
 * ends (after 1, 2, 4 ... up to 60 seconds; at once when nothing failed).
 * transferk sends WM_TRANSFER_PORT with its port attached; the desktop
 * keeps it only from the pid it started (from anyone else the message is
 * dropped and the handle closed). A program asks with
 * WM_TRANSFER_CONNECT, its own port attached, and gets one
 * WM_EV_TRANSFER_PORT on that port: status 0 with transferk's port
 * attached (SEND only), or -EAGAIN while transferk is (re)starting.
 * transferk watches the desktop's port for its hang-up (HANDLE_HUNG_UP)
 * and stops at once when the desktop is gone: the session is over. A
 * WM_TRANSFER_PORT without a port is ignored.
 * One transferk per person: a later one of the same account stops (3).
 * WM_TRANSFER_SHOW (TR4): Files' "N wait for you" opens the Transfers
 * window the desktop starts (the window it trusts by pid); it only shows
 * a window the person can close, so any of the person's programs may
 * ask - but not an agent (the kernel's sender agent): a window popping up
 * on its own is the person's to cause (TR4 review).
 * Who may use the service is transferk's own check, per message
 * (port_receive_who: the person's account only; agents may only look,
 * until TR6), so the desktop hands the port to anyone who asks.
 */
#define WM_TRANSFER_PROGRAM "/bin/transferk"
struct wm_transfer_port {
    struct wm_header header;        /* window = 0                            */
    uint32_t version;               /* TX_VERSION (transfer/protocol.h)      */
    uint32_t reserved;              /* 0                                     */
};
struct wm_transfer_connect {
    struct wm_header header;        /* window = 0                            */
    uint32_t reserved[2];           /* 0                                     */
};
struct wm_ev_transfer_port {
    struct wm_header header;        /* window = 0                            */
    int32_t  status;                /* 0, or -EAGAIN (not running yet)       */
    uint32_t version;               /* TX_VERSION transferk said             */
};

/*
 * SNIP (December 2026; docs/SNIP.md). A picture of a part of the screen
 * the PERSON chooses, for the Snip app (/bin/snip) to copy or save.
 *
 * The desktop takes the picture itself, from the scene it composes, so no
 * program can read the screen: WM_SNIP only asks the desktop to let the
 * person choose. The desktop then freezes the screen (the asking
 * program's own windows left out), dims it and shows a small bar with the
 * three ways (a rectangle dragged, a window clicked, the whole screen);
 * all keys and the pointer are the capture's until it ends. Esc, the
 * bar's X, a lock or the root dialog end it with nothing taken. The
 * answer is one WM_EV_SNIP: on WM_SNIP_OK it attaches a READ-only shared
 * memory of width x height pixels (0xAARRGGBB, rows top to bottom, no
 * gaps), the program's to map, copy and close.
 *
 * The rules, checked at every request (pids are never reused):
 *   1. it comes from the system's /bin/snip (PROCESS_DETAIL_SYSTEM),
 *      started by this desktop (WM_SNIP_NOT_SNIP otherwise);
 *   2. run as the person the desktop runs as - not another account
 *      (root, on a person's desktop) or an agent
 *      (WM_SNIP_NOT_PERSON); the app also lets only the person press New;
 *   3. one capture at a time (WM_SNIP_BUSY), never while the screen is
 *      locked or the root dialog is up (WM_SNIP_LOCKED);
 *   4. mode and delay in range (WM_SNIP_BAD_REQUEST).
 * Nothing is ever taken without the person's own drag or click, and
 * Super+Shift+S starts /bin/snip --new from anywhere.
 */
#define WM_SNIP_PROGRAM     "/bin/snip"
#define WM_SNIP_DELAY_MAX   10u             /* seconds before the freeze     */
#define WM_SNIP_TEXT_MAX    96u

enum wm_snip_mode {
    WM_SNIP_RECTANGLE = 0,          /* drag a rectangle                      */
    WM_SNIP_WINDOW    = 1,          /* click a window                        */
    WM_SNIP_SCREEN    = 2,          /* the whole screen, at once             */
    WM_SNIP_MODE_COUNT
};

struct wm_snip {
    struct wm_header header;        /* window = 0                            */
    uint32_t mode;                  /* enum wm_snip_mode: the bar's first    */
    uint32_t delay_s;               /* 0 .. WM_SNIP_DELAY_MAX                */
};

enum wm_snip_result {
    WM_SNIP_OK = 0,                 /* taken: pixels attached                */
    WM_SNIP_CANCELLED,              /* the person ended it (Esc, X)          */
    WM_SNIP_NOT_SNIP,               /* rule 1                                */
    WM_SNIP_NOT_PERSON,             /* rule 2                                */
    WM_SNIP_BUSY,                   /* rule 3: one is going on               */
    WM_SNIP_LOCKED,                 /* rule 3: locked, or the root dialog    */
    WM_SNIP_BAD_REQUEST,            /* rule 4                                */
    WM_SNIP_NO_MEMORY,              /* the desktop couldn't hold the picture */
    WM_SNIP_RESULT_COUNT
};

struct wm_ev_snip {
    struct wm_header header;        /* window = 0                            */
    uint32_t result;                /* enum wm_snip_result                   */
    uint32_t mode;                  /* how it was taken (OK)                 */
    int32_t  width, height;         /* the picture (OK; else 0)              */
    uint32_t reserved[2];           /* 0                                     */
    char     text[WM_SNIP_TEXT_MAX]; /* the result in words ("" when OK)     */
};

_Static_assert(sizeof(struct wm_snip) == 16, "message layout");
_Static_assert(sizeof(struct wm_ev_snip) == 128, "message layout");

/* The checks the desktop and the library make (user/wm/drag.c, in libkovalen): one path of
 * `length` bytes (0 or -EINVAL / -ENAMETOOLONG), and a whole list -
 * `count` paths filling `bytes` bytes of `data`, each with its '\0' (0,
 * with out[i] pointing at path i when `out` is given; or -EINVAL, -E2BIG,
 * -ENAMETOOLONG). */
int wm_drag_path_check(const char *path, size_t length);
/* May a window of `target_uid` see (and take) a drag whose source runs as
 * `source_uid`? Only the same account (WHO SEES THE PATHS). */
bool wm_drag_may_see(uint32_t source_uid, uint32_t target_uid);
int wm_drag_paths_check(const char *data, size_t bytes, size_t count, const char **out);

_Static_assert(sizeof(struct wm_drag_data) <= PORT_MESSAGE_MAX, "message too big");
_Static_assert(sizeof(struct wm_create) <= PORT_MESSAGE_MAX, "message too big");
_Static_assert(sizeof(struct wm_ev_settings) <= PORT_MESSAGE_MAX, "message too big");
_Static_assert(sizeof(struct wm_set_size) == 16, "message layout");
_Static_assert(sizeof(struct wm_path_piece) == 248, "message layout");
_Static_assert(sizeof(struct wm_choose) == 180, "message layout");
_Static_assert(sizeof(struct wm_ev_chosen) == 24, "message layout");
_Static_assert(sizeof(struct wm_save_finish) == 16, "message layout");
_Static_assert(sizeof(struct wm_ev_saved) == 16, "message layout");
_Static_assert(sizeof(struct wm_portal_answer) == 24, "message layout");
_Static_assert(sizeof(struct wm_portal_port) == 16, "message layout");
_Static_assert(sizeof(struct wm_portal_finish) == 16, "message layout");
_Static_assert(sizeof(struct wm_portal_saved) == 16, "message layout");
_Static_assert(WM_PATH_PIECE * 2 >= FILE_PATH_MAX, "two pieces carry any path");
_Static_assert(sizeof(struct wm_ev_window) <= PORT_MESSAGE_MAX, "message too big");
_Static_assert(sizeof(struct wm_ev_stats) <= PORT_MESSAGE_MAX, "message too big");
_Static_assert(sizeof(struct wm_present) <= PORT_MESSAGE_MAX, "message too big");
_Static_assert(sizeof(struct wm_ev_input) <= PORT_MESSAGE_MAX, "message too big");
_Static_assert(sizeof(struct wm_ev_input_from) == sizeof(struct wm_ev_input) + 8,
               "message layout");
_Static_assert(sizeof(struct wm_key_send) == 16, "message layout");
_Static_assert(sizeof(struct wm_dock) == 16, "message layout");
_Static_assert(sizeof(struct wm_keyboard_start) == 16, "message layout");
_Static_assert(sizeof(struct wm_ev_key_target) == 184, "message layout");

#endif
