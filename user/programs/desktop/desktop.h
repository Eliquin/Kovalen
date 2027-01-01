/*
 * desktop.h - the Kovalen desktop: window manager, compositor and shell.
 *
 * WHAT IT IS
 * One user program that owns the screen and the input, and gives every
 * other graphical program a WINDOW. Two layouts (layout.c): Pantheon, the
 * default - a thin dark panel along the top with an Applications launcher,
 * the open apps in a drop-down, a centred clock and a power menu, like
 * ByteShell's Pantheon layout - or Classic, after Windows 7: a dark glass
 * taskbar with a round Start button, big icon buttons for the programs, a
 * two-line clock and a two-column Start menu. Windows have glass frames
 * and minimize / maximize / close buttons in both.
 *
 * HOW IT WORKS (the files)
 *   main.c       start-up, the main loop, talking to programs (the
 *                protocol in wm/protocol.h), routing input
 *   windows.c    windows: create, move, resize, minimize, maximize, snap,
 *                focus, stacking order, close; drawing their frames
 *   compose.c    building each screen picture from the parts that
 *                changed ("damage"), then presenting it - on a steady
 *                clock at the screen's refresh rate, with frame callbacks
 *                and the statistics overlay (Super+F)
 *   winlist.c    the window list: the one ordered list the panel, the
 *                taskbar, Alt+Tab and other programs (WM_LIST_WINDOWS)
 *                all read; change events; actions on other programs'
 *                windows and who may ask for them
 *   layout.c     the two layouts: which bar, the work area, switching
 *   panel.c      Pantheon: the top panel, the open-apps drop-down, the
 *                power menu
 *   tray.c       Pantheon: the tray - icons of programs running in the
 *                background (WM_TRAY_SET), clicks sent back to them
 *   launcher.c   Pantheon: the Applications launcher
 *   quick.c      Pantheon: the power button's pop-over (brightness,
 *                shortcuts, power)
 *   taskbar.c    Classic: the taskbar, its buttons and thumbnails;
 *                Alt+Tab (both layouts)
 *   calendar.c   the clock's calendar pop-up (both layouts) and the
 *                calendar's reminders
 *   startmenu.c  Classic: the Start menu: programs, search, links, Shut down
 *   apps.c       the programs it can start, their icons, children
 *   dialogs.c    windows the desktop draws itself: Run, About, messages
 *   ui.c         small pieces shared by the rest: glass, buttons, text
 *                boxes, pop-up menus
 *
 * EVERYTHING IS REDRAWN FROM SCRATCH, BUT ONLY WHERE NEEDED
 * The desktop never draws "on top of" what is on the screen. When
 * something changes, it marks that rectangle as damaged; once per loop
 * it repaints each damaged rectangle completely - wallpaper, icons,
 * windows from the bottom up, taskbar, menus, pointer - and presents
 * just those rectangles. Glass (see-through) frames are then free: what
 * is behind them was just painted.
 *
 * ROBUSTNESS
 * Programs are not trusted: every message is checked, every window id
 * must belong to its sender, a program that stops reading its messages
 * can't block the desktop, and a crashed program's windows simply go
 * away. If the desktop itself crashes, the kernel gives the screen back
 * to the console and the programs get WM_EVENT_GONE.
 */
#ifndef DESKTOP_H
#define DESKTOP_H

#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/damage.h"
#include "gfx/system.h"
#include "look/glyphs.h"       /* the panel's icons, shared with the login screen */
#include "wm/protocol.h"
#include "settings.h"
#include "system_prefs.h"
#include "panel_items.h"
#include "desk_icons.h"
#include "clipboard.h"
#include "app_catalog.h"
#include "wm/cursor.h"
#include "fileops/fileops.h"      /* struct op_report (jobs.c) */

/* ------------------------------------------------------------ sizes -- */

#define TASKBAR_HEIGHT      40      /* the Classic layout's bar, at the bottom */
#define PANEL_HEIGHT        28      /* the Pantheon layout's panel, at the top */
#define BORDER              8       /* window frame: left, right, bottom   */
#define TITLE_HEIGHT        30      /* frame top to the contents           */
#define MAX_TITLE_HEIGHT    24      /* a maximized window's title bar      */
#define FRAME_RADIUS        6       /* rounded top corners                 */
#define SHADOW_BLUR         14      /* how far a window's shadow reaches   */
#define SHADOW_OFFSET       3       /* ... shifted down this much          */
#define RESIZE_GIVE_UP_MS   2000    /* an unused resize buffer is dropped  */
#define SNAP_EDGE           2       /* pointer this close to an edge: snap */

/* Programs connected at once (audit 15): of them, CLIENTS_RESERVED are
 * kept for the system's own programs the desktop starts - the file
 * chooser, the root dialog and every question (portalk), the on-screen
 * keyboard, Snip, the Magnifier (gates.h) - so programs filling the table
 * can't keep the person from saving, answering or typing; and one program
 * file (the kernel's path) has at most CLIENTS_PER_PROGRAM, so one
 * program starting copies of itself can't take every place either. */
#define MAX_CLIENTS         64
#define CLIENTS_RESERVED    8
#define CLIENTS_PER_PROGRAM 16
_Static_assert(CLIENTS_PER_PROGRAM < MAX_CLIENTS - CLIENTS_RESERVED, "room for others");
/* Every window of the session, the desktop's own dialogs included: room
 * for a document editor's WM_WINDOWS_PER_PROGRAM and everyone else's.
 * Each costs a struct window here (no pixels: those are the budget's,
 * windows.c) and a turn in the per-frame walks over the stack. */
#define MAX_WINDOWS         128
_Static_assert(MAX_WINDOWS >= 2 * WM_WINDOWS_PER_PROGRAM, "one program can't take every window");
/* Of those, slots only the system's own windows may take: the desktop's
 * dialogs and the portal's (the file chooser, the root dialog). Programs
 * filling the table (four of 32) must not keep the person from saving
 * or from answering a question; a program's window past the rest is
 * refused with -ENFILE. */
#define WINDOWS_RESERVED    8
_Static_assert(WINDOWS_RESERVED < MAX_WINDOWS - WM_WINDOWS_PER_PROGRAM, "room for programs");
#define MAX_CHILDREN        32      /* programs started from the desktop   */
#define BACKLOG             48      /* messages waiting for a busy program */
/* Of them, the last BACKLOG_EDGES (before the chooser's answers, main.c
 * BACKLOG_ANSWERS) only for messages that change a program's state for
 * good - a key's release, the close, a new buffer (gates.h, BACKLOG). */
#define BACKLOG_EDGES       12
#define CLIENT_HUNG_MS      15000   /* reads nothing this long: cut off    */
#define REFRESH_DEFAULT_MHZ 60000   /* 60 Hz, when the mode doesn't say    */
#define CLOSE_GRACE_MS      4000    /* then a second click on X ends it    */

/* Shown in About Kovalen (the kernel says the same at boot). */

/* ----------------------------------------------------------- colours -- */

/* Colours are premultiplied ARGB (gfx.h): gfx_rgba() makes them. */
#define ACCENT              gfx_rgb(0x2D, 0x7D, 0xD2)
#define TEXT_DARK           gfx_rgb(0x1E, 0x1E, 0x1E)
#define TEXT_GREY           gfx_rgb(0x6D, 0x6D, 0x6D)
#define TEXT_LIGHT          gfx_rgb(0xFF, 0xFF, 0xFF)
#define WINDOW_BACKGROUND   gfx_rgb(0xF0, 0xF0, 0xF0)

/* ------------------------------------------------------------- icons -- */

/* The icon called `name` (/res/NAME.bmp), loaded once and kept. Falls
 * back to the generic program icon; never NULL. */
const struct app_icon *icon_get(const char *name);

/* --------------------------------------------------------- programs -- */

/* A program the desktop knows how to start (apps.c). */
struct app {
    const char *program;                /* in /bin, or an installed app's name */
    const char *name;                   /* shown to the user               */
    const char *description;            /* the Start menu's tooltip        */
    const char *icon;
    const char *argument;               /* passed to it, or NULL           */
    bool        pinned;                 /* on the taskbar even when closed */
    void      (*internal)(void);        /* desktop's own window, not a program */
    uint8_t     category;               /* enum app_category: the Open > menu */
};

/* The catalog: the built-in apps, then the installed ones (/InstalledApps,
 * from each one's app.conf; apps.c). An installed app's `program` is its
 * name (spawn finds it) and its icon "@NAME" (its own picture). */
#define APPS_CATALOG_MAX (APP_CATALOG_BUILTIN_MAX + APP_CATALOG_INSTALLED_MAX)
extern struct app apps[];
extern int app_count;
/* The installed apps as the catalog last read them (app_catalog.h): the
 * flyout and the indicator name programs and subjects from it. */
extern struct app_catalog apps_installed;
/* Build it (main, before anything else uses it). */
void apps_catalog_init(void);
/* Look at the installed apps again; true if the catalog changed. */
bool apps_refresh_installed(void);

/* Pinned apps and the launcher's stacks (stacks.c), saved per user. */
#define STACK_MAX       8
#define STACK_APPS_MAX  16
#define STACK_NAME_MAX  32
struct stack {
    char name[STACK_NAME_MAX];
    int  apps[STACK_APPS_MAX];          /* apps[] indexes                  */
    int  count;
};
extern struct stack app_stacks[STACK_MAX];
extern int app_stack_count;
void stacks_load(void);
void stacks_forget(void);               /* read again when next asked (K1037) */
bool app_pinned(int app);
bool app_pinnable(int app);             /* a program, not a desktop window */
void app_set_pinned(int app, bool on);
int  stack_of(int app);                 /* its stack, or -1                */
int  stack_create(int a, int b);        /* b may be -1; the new index or -1 */
bool stack_add(int stack, int app);     /* moves it out of another stack   */
void stack_remove_app(int app);
void stack_delete(int stack);           /* its apps go back to the top     */
void stack_rename(int stack, const char *name);

/* Start app `index` (with an extra argument, e.g. a file, or NULL).
 * Shows a message if it can't. */
void app_launch(int index, const char *argument);
/* The catalogue entry that starts built-in or installed `program` (not a
 * command-line app's Terminal), or -1. */
int  app_index_of(const char *program);
/* Start any program by name with arguments (the Run box): words apart by
 * blanks, a word in double quotes keeps its blanks. 0 or error: -EINVAL
 * a quote not closed, -ENOENT no program name, -E2BIG more than PROGRAM_WORDS_MAX
 * words, -ENAMETOOLONG longer than TEXT_MAX, or the start's. */
#define PROGRAM_WORDS_MAX 8
int  program_launch(const char *command_line);
/* Split `line` in place into argv (PROGRAM_WORDS_MAX entries) by those
 * rules: 0 and *argc, or -EINVAL / -ENOENT / -E2BIG. */
int  command_split(char *line, const char **argv, size_t *argc);
/* The same with the arguments apart (argv[0] is the program's name): file
 * names with spaces. 0 or error. */
int  program_launch_argv(const char *program, const char *const *argv, size_t argc);
int64_t program_launch_argv_pid(const char *program, const char *const *argv, size_t argc);
/* The app a process belongs to (we started it), or -1. */
int  app_of_process(int64_t pid);
/* Collect programs that have finished; report crashes. */
void apps_reap(void);
/* Start the person's startup apps (startup.h); as our children (the
 * session's desktop) or plainly (`desktop --run-startup`). How many
 * started. With `measure_ms`, their startup impact over that long too
 * (startup_measure): on a thread for the session's desktop, waited for
 * plainly. */
int  startup_apps_run(bool as_children, uint64_t measure_ms);
/* Recently started apps, newest first (for the Start menu). */
int  apps_recent(int *out, int max);
/* Pictures in /res, for the Start menu's search: name `index`, or NULL
 * past the end. */
const char *picture_name(int index);

/* ------------------------------------------------------------ programs connected -- */

struct outgoing {                       /* a message a program couldn't take yet */
    uint8_t  data[PORT_MESSAGE_MAX];
    uint32_t size;
    int      handle;                    /* attached handle, or -1          */
    uint32_t rights;                    /* ... passing on these rights     */
};

/* K193: where one of a program's windows was when it closed (windows.c,
 * PLACES BACK). A window it opens later with the same title comes back
 * there - Search out of the tray, a settings window opened again. */
#define WINDOW_PLACES 4
struct window_place {
    bool            used;
    char            title[WM_TITLE_MAX];
    struct gfx_rect frame;              /* not maximized: its outer edge    */
    bool            maximized;
    uint64_t        when;               /* the oldest is replaced first     */
};

struct client {
    bool     used;
    int64_t  pid;
    int      port;                      /* SEND handle to its event port   */
    int      windows;
    struct outgoing backlog[BACKLOG];
    unsigned backlog_head, backlog_count;
    uint64_t dropped;                   /* messages it lost (too slow)     */
    uint64_t stalled_since;             /* when its backlog last went from
                                           empty to non-empty, or 0       */
    uint32_t uid;                       /* the user it runs as (SYS_STATS) */
    char     program[WM_PROGRAM_MAX];   /* its program's name              */
    char     path[PROCESS_DETAIL_TEXT_MAX]; /* ... its file, whole (kernel's) */
    bool     system;                    /* loaded from /bin (the kernel's flag) */
    bool     tray_told;                 /* its tray refusal is in the log  */
    bool     resize_owed;               /* a window's new buffer was lost to a
                                           full backlog: sent again once it
                                           drains (windows_resize_owed)    */
    bool     watching;                  /* WM_WATCH_WINDOWS is on          */
    uint32_t list_lost;                 /* change events dropped, not yet
                                           told (WM_EV_WINDOW_LIST_OVERFLOW) */
    bool     budget_told;               /* its window budget's refusal is in
                                           the log (once per program)      */
    struct window_place places[WINDOW_PLACES];  /* K193, windows.c         */
    /* Its live islands' limits (notify.c, protocol.h LIVE ISLANDS): new
     * ones in the current window, and bell-only until (after an X). */
    uint64_t islands_window_at;
    uint32_t islands_new;
    uint64_t islands_quiet_until;
    /* Its media session's lasting state (media.c, protocol.h MEDIA
     * SESSIONS): kept with the program, not its session, so a CLEAR and a
     * new SET start nothing afresh - the last time a SET was drawn (the
     * 4 a second), the person's X and the track it was pressed on, and
     * the new sessions and takings of the island in the current window. */
    uint64_t media_applied_at;
    bool     media_x_hidden;
    uint32_t media_x_track;
    uint64_t media_window_at;
    uint32_t media_new;
    /* The generation each id's last island ended with (bit i of
     * islands_ended: id i has one): a SET still carrying it crossed the
     * end on its way and is dropped (protocol.h GENERATIONS). */
    uint32_t islands_ended_gen[WM_ISLANDS_PER_PROGRAM];
    uint8_t  islands_ended;
};

/* Every connected program (main.c); unused slots have used = false. */
extern struct client clients[MAX_CLIENTS];
/* The connected program with this pid, or NULL. */
struct client *client_of(int64_t pid);

/* Send a message to a program. Pointer movements are dropped if it is
 * busy; anything else waits in its backlog. `handle` (or -1) is attached
 * and then CLOSED here, sent or not. */
void client_send(struct client *c, const void *message, size_t size, int handle);
/* The same, passing on only `rights` of the handle (a drag's paths go
 * READ-only). client_send gives RIGHT_READ | RIGHT_WRITE (window buffers). */
void client_send_rights(struct client *c, const void *message, size_t size, int handle,
                        uint32_t rights);
/* Set the pointer's shape again for where it is (after a drag). */
void cursor_refresh(void);

/* ------------------------------------------------------------- windows -- */

struct window;

/* For the desktop's own windows (dialogs.c): how to draw and use them. */
struct window_ops {
    void (*draw)(struct window *w);             /* into w->shown           */
    void (*pointer)(struct window *w, const struct input_event *e);  /* local x, y */
    void (*key)(struct window *w, const struct input_event *e);
    void (*close)(struct window *w);            /* X clicked: free w->data */
    /* Optional: does pressing at (x, y) of the contents move the window
     * (a bare window's body, which has no title bar)? */
    bool (*grab)(struct window *w, int32_t x, int32_t y);
};

struct window {
    bool                used;
    uint32_t            id;
    struct client      *client;         /* NULL: one of the desktop's own  */
    const struct window_ops *ops;       /* the desktop's own windows only  */
    void               *data;
    char                title[WM_TITLE_MAX];
    const struct app_icon  *icon;
    uint32_t            flags;          /* WM_FLAG_*                       */
    int                 app;            /* apps[] index, or -1             */

    struct gfx_rect     frame;          /* outer edge, screen coordinates  */
    struct gfx_rect     restore;        /* frame before maximize or snap   */
    bool                maximized, snapped, minimized;
    /* WM_FULLSCREEN: no frame, the whole screen; fs_restore is the frame
     * to go back to (maximized and snapped stay as they were). */
    bool                fullscreen;
    struct gfx_rect     fs_restore;

    /* What is shown: a buffer of the program's (shared memory). During a
     * resize, `next` is the new one until the program has drawn it. A
     * WM_FLAG_FLIP window's buffers hold two frames (wm/protocol.h,
     * WM_FLIP): `shown` is the one shown, shown_memory where frame 0 is. */
    struct gfx_surface  shown;
    void               *shown_memory;
    uint32_t            shown_frame;    /* 0 or 1 (WM_FLAG_FLIP windows)   */
    uint32_t            shown_serial;
    struct gfx_surface  next;
    void               *next_memory;
    uint32_t            next_serial;
    uint64_t            next_sent_at;   /* when `next` went to the program  */
    bool                resize_owed;    /* its WM_EV_RESIZE was lost to a full
                                           backlog: asked again (main.c)    */
    uint32_t            serials;        /* the last serial handed out      */
    bool                drawn;          /* the program presented at least once */

    bool                ack_due;        /* send WM_EV_PRESENTED after compose */
    uint32_t            ack_serial;
    bool                frame_wanted;   /* WM_FRAME: a callback after the next
                                           frame in which it can be seen   */
    uint64_t            close_asked_at; /* 0, or when we sent WM_EV_CLOSE  */
    bool                hung_drawn;     /* "(Not Responding)" is on screen  */
    uint32_t            cursor;         /* WM_SET_CURSOR: over the contents */
    /* A window of the system's file chooser (portal.c): the desktop
     * draws the system mark on it, which no program can. */
    bool                system;
    /* Kovalen Look (klook.c): the program's menu bar titles (WM_MENUBAR,
     * checked and cleaned), and what the window was last told. */
    struct wm_menubar   menubar;
    uint32_t            look_sent;      /* titles it was told the panel has */
    int32_t             look_x[WM_MENUBAR_MAX], look_top;
    bool                scene_program;  /* the shell scene's stand-in app: a
                                           program's window for the look    */
    /* The on-screen keyboard docked at the bottom (vkeys.c, WM_DOCK): no
     * frame, the strip under the work area; dock_restore is the frame to
     * go back to when it floats again. */
    bool                docked;
    struct gfx_rect     dock_restore;
    /* A desktop window that draws its own edge (the Run box, dialogs.c):
     * no frame; its contents are blended, so what is transparent in them
     * is see-through and takes no clicks; a soft shadow under each of
     * the bare_parts (contents' pixels, rounded by bare_radius). */
    bool                bare;
    struct gfx_rect     bare_parts[2];
    int                 bare_part_count;
    int32_t             bare_radius;
};

/* All windows, bottom to top (minimized ones too). */
extern struct window *stack[MAX_WINDOWS];
extern int stack_count;

struct window *window_find(uint32_t id);
/* K193, PLACES BACK (windows.c): keep where window w of program c is as
 * it closes (`now`: for replacing the oldest); and the place for a new
 * window `title` of c, `frame` its outer edge at the size asked: true
 * with `frame` moved there (fitted into `work`) and `maximized` set if
 * it closed maximized - then `frame` is the place to restore to, at the
 * size it had. False: nothing kept for that title. */
void window_place_keep(struct client *c, const struct window *w, uint64_t now);
bool window_place_recall(const struct client *c, const char *title, struct gfx_rect work,
                         struct gfx_rect *frame, bool *maximized);
/* The wallpaper (wallpaper.c): decoded by a worker thread, never on the
 * main loop. show: the gradient now, the picture when ready; tick: take a
 * finished one (ms until the next look, UINT64_MAX when idle); wait: up to
 * ms for it (start-up); stop: cancel and join (shut-down). */
void     wallpaper_show(const char *file, const char *fit);
uint64_t wallpaper_tick(void);
bool     wallpaper_busy(void);
void     wallpaper_wait(uint64_t ms);
void     wallpaper_stop(void);
/* `desktop --selftest wallpaper`. */
int      wallpaper_selftest(void);

/*
 * THE BEAT (audit 15, r4 X8): the desktop's polls (finished programs,
 * the agents', microphone and camera lists, the settings file, the
 * battery, the network, the volume, the Desktop folder) run on one shared
 * beat of DESK_BEAT_MS of uptime, so an idle desktop wakes once a beat,
 * not once per poll on clocks of their own. desk_beat_after(period): the
 * first beat at least period - DESK_BEAT_EARLY_MS from now (absolute,
 * desktop.now's clock): a poll asked again every `period` stays on it.
 */
#define DESK_BEAT_MS        1000
#define DESK_BEAT_EARLY_MS  150
uint64_t desk_beat_after(uint64_t period);
/* ms from now until desk_beat_after(period). */
uint64_t desk_beat_wait(uint64_t period);

/* The desktop's own choices saved off the screen's path (saving.c): a
 * short lock wait on its settings objects; save_soon saves after a burst
 * of changes (tick: ms until then, UINT64_MAX when nothing waits), a
 * failure kept and tried again; flush at shut-down. */
void     desk_settings_init(void);
void     desk_save_soon(void);
uint64_t desk_save_tick(void);
void     desk_save_flush(void);
/* `desktop --selftest saving`. */
int      saving_selftest(void);

/* `desktop --selftest windows`: the places kept and given back. */
int  windows_selftest(void);
/* A new window (not yet shown): contents width x height. NULL if full. */
struct window *window_new(struct client *c, const char *title, int32_t width, int32_t height,
                          uint32_t flags, const char *icon);
/* Give it its first buffer (program windows: answers WM_CREATE number
 * `request`) and show it on top. */
int  window_show_new(struct window *w, uint32_t request);
void window_destroy(struct window *w);

/* The contents' rectangle on the screen. */
struct gfx_rect window_content(const struct window *w);
/* Everything it may draw, shadow included (for damage). */
struct gfx_rect window_bounds(const struct window *w);
void window_damage(const struct window *w);

void window_activate(struct window *w);         /* raise, focus, restore   */
void window_minimize(struct window *w);
void window_toggle_maximize(struct window *w);
void window_ask_close(struct window *w);        /* like clicking X         */
/* Only the polite part of X: WM_EV_CLOSE, no clock towards ending it
 * (another program asked, WM_ACTION_CLOSE). */
void window_request_close(struct window *w);
/* Un-minimize without raising or focusing it. */
void window_restore(struct window *w);
/* Move/resize to `frame` (outer). Program windows get a new buffer. */
void window_set_frame(struct window *w, struct gfx_rect frame);
void window_set_title(struct window *w, const char *title);
/* A full backlog dropped c's WM_EV_RESIZE for window `id` with buffer
 * `serial` (main.c): that buffer is dropped too, and the window is marked
 * to get a new one. True if it was c's window's pending buffer. */
bool windows_resize_lost(struct client *c, uint32_t id, uint32_t serial);
/* c's backlog has room again: every window of c marked above gets a new
 * buffer of its size now. */
void windows_resize_owed(struct client *c);
/* WM_FULLSCREEN: the whole screen for a resizable window of a program's,
 * or back to its frame. */
void window_set_fullscreen(struct window *w, bool on);
/* WM_SET_SIZE: the contents at width x height, held inside the screen;
 * nothing for a maximized, snapped or full-screen window. */
void window_set_content_size(struct window *w, int32_t width, int32_t height);
/* A program's window budget (WM_PROGRAM_SCREENS): the most pixels its
 * window buffers may hold together, what c's hold now, and whether a
 * window of width x height contents (`flags`: WM_FLAG_FLIP counts two
 * frames; full_screen: the screen's size) fits - in place of `replacing`
 * (its buffers given back), or as a new one (NULL). */
uint64_t window_budget_pixels(void);
uint64_t client_window_pixels(const struct client *c);
/* And an account's (WM_ACCOUNT_SCREENS), across every program of that
 * uid: the most, and what they hold now. The desktop's own windows and
 * the portal's are not counted (nor checked). */
uint64_t account_budget_pixels(void);
uint64_t account_window_pixels(uint32_t uid);
enum window_budget {
    BUDGET_FITS,                        /* within both                     */
    BUDGET_PROGRAM,                     /* past the program's own          */
    BUDGET_ACCOUNT,                     /* past its account's              */
};
/* May c (NULL: the desktop) have one more window now? An ordinary
 * program not when only the reserved slots are left (WINDOWS_RESERVED). */
bool window_slot_free(const struct client *c);
enum window_budget window_budget_allows(const struct client *c, const struct window *replacing,
                          int32_t width, int32_t height, uint32_t flags, bool full_screen);
/* The topmost shown window is full screen: no panel or taskbar now. */
bool windows_bar_hidden(void);
/* The window under (x, y), skipping minimized ones; NULL for none. */
struct window *window_at(int32_t x, int32_t y);
/* The active (focused) window, or NULL. */
struct window *window_active(void);
/* Is (x, y) on w, its frame included (and w not minimized)? */
bool window_contains(const struct window *w, int32_t x, int32_t y);
/* The program presented: switch buffers if needed; note the damage. */
void window_presented(struct window *w, uint32_t serial, const struct wm_rect *rects,
                      uint32_t count);
/* WM_FLIP: show frame `frame` (0 or 1) of buffer `serial`, all of it. */
void window_flipped(struct window *w, uint32_t serial, uint32_t frame);

/* Frame parts under a point (window coordinates relative to the frame). */
enum frame_part {
    PART_NONE,
    PART_CONTENT,
    PART_TITLE,
    PART_MINIMIZE, PART_MAXIMIZE, PART_CLOSE,
    PART_LEFT, PART_RIGHT, PART_TOP, PART_BOTTOM,
    PART_TOP_LEFT, PART_TOP_RIGHT, PART_BOTTOM_LEFT, PART_BOTTOM_RIGHT,
};
enum frame_part window_part_at(const struct window *w, int32_t x, int32_t y);
void window_draw(struct gfx_surface *s, const struct window *w);

/* Pointer handling for windows (frame dragging, caption buttons,
 * passing input to the contents). True if it used the event. */
bool windows_pointer(const struct input_event *e);
/* The pointer is elsewhere (taskbar, pop-up): drop hover effects. */
void windows_pointer_away(const struct input_event *e);
/* The cursor shape over (x, y) (resize arrows on edges). */
enum wm_cursor windows_cursor(int32_t x, int32_t y);
/* A drag (move/resize) is in progress. */
bool windows_dragging(void);
/* The Aero Snap preview while dragging, or an empty rectangle. */
struct gfx_rect windows_snap_preview(void);
/* Send a key to the active window. */
void windows_key(const struct input_event *e);
/* Now and then: marks windows that ignored "please close". Returns the
 * milliseconds until it needs calling again. */
uint64_t windows_tick(void);
/* The layout changed: refit the frames (layout.c). `contents`: each
 * window's contents rectangle before, in stack order. */
void windows_refit(const struct gfx_rect *contents);
/* Minimize everything, or bring it all back ("Show desktop"). */
void windows_show_desktop(void);
/* Send a pointer event to a window's contents (x, y made local). */
void window_send_pointer(struct window *w, const struct input_event *e);
/* No window has the keyboard: the desktop's icons do (a click on the
 * wallpaper). */
void windows_focus_desktop(void);
/* The window whose contents the left button went down in, while it is
 * held (its pointer input all goes there), or NULL; and ending that, when
 * a drag takes the press over (dnd.c). */
struct window *windows_content_press(void);
void windows_content_press_end(void);
/* K786, WM_MOVE_START: move w with the pointer from the press that holds
 * the left button now - only a press in w's contents, w neither full
 * screen nor docked. The window gets the button's release first. False:
 * ignored. */
bool windows_move_start(struct window *w);

/* ------------------------------------------------------------ dnd.c -- */

/* Drag and drop (protocol.h, "DRAG AND DROP"): the requests... */
void dnd_start(struct client *c, const struct wm_drag_start *m);
void dnd_data(struct client *c, const struct wm_drag_data *m, size_t size);
/* WM_DRAG_START_SHARED: the list in shared memory `handle` (closed here;
 * -1: none attached). */
void dnd_start_shared(struct client *c, const struct wm_drag_start *m, int handle);
void dnd_answer(struct client *c, const struct wm_drag_answer *m);
void dnd_cancel_request(struct client *c, const struct wm_drag_cancel *m);
/* ... a drag of the desktop's own (its icons): false if one can't start ... */
bool dnd_start_internal(const char *const *paths, size_t count, uint32_t actions);
/* ... and while one is on, all pointer input and keys (Esc cancels). */
bool dnd_active(void);
bool dnd_collecting(void);              /* a program is still sending its list */
void dnd_pointer(const struct input_event *e);
bool dnd_key(const struct input_event *e);
void dnd_check_press(void);             /* the button went up: still collecting? */
void dnd_draw(struct gfx_surface *s);   /* what is dragged, under the pointer */
void dnd_window_gone(struct window *w);
void dnd_client_gone(struct client *c);

/* ---------------------------------------------------------- icons.c -- */

/*
 * The icons on the wallpaper: the person's Desktop folder (~/Desktop,
 * made when missing), in a grid from the top left, as Files shows them,
 * or where the person put them (places.c keeps their cells).
 * They are selected, opened, renamed, deleted (to the Trash) and created
 * here; files are dragged off them and dropped on them (dnd.c).
 */
void     icons_init(void);
/* Look at the folder again when it changed (a cheap stat), and at a copy
 * running in the background; ms until it needs calling again. */
uint64_t icons_tick(void);
void     icons_draw(struct gfx_surface *s);
/* The pointer over the empty desktop (no window, bar or pop-up there):
 * true if it was used (an icon, a rubber band, a menu). */
bool     icons_pointer(const struct input_event *e);
/* A button went down on the wallpaper and is still held (an icon pressed,
 * a rubber band): the icons get the pointer wherever it goes. */
bool     icons_grabbing(void);
/* A key while no window is active. True if used. */
bool     icons_key(const struct input_event *e);
/* The desktop's menu (right-click on the wallpaper): its new items. */
bool     icons_available(void);
void     icons_new_item(bool folder);
void     icons_paste(void);
bool     icons_can_paste(void);
/* The wallpaper as a drop target: the action a drop at (x, y) would take
 * (0: none), the drop itself, and the end of a drag that started here. */
uint32_t icons_drag_over(const char *const *paths, size_t count, int32_t x, int32_t y,
                         uint32_t modifiers, uint32_t allowed);
void     icons_drag_leave(void);
void     icons_drop(const char *const *paths, size_t count, int32_t x, int32_t y,
                    uint32_t action);
void     icons_drag_done(bool dropped, uint32_t action);
/* The wallpaper's menu: "Sort by name" (the saved places are forgotten)
 * and "Align to grid" (the gaps close up, the order stays). */
enum sort_key;
/* Sort the icons by name, date, type or size, and keep that order. */
void     icons_sort(enum sort_key key);
/* The order last chosen (SORT_NAME if none, or the person's own). */
enum sort_key icons_sort_key(void);
/* K1028: the icons are in the person's own order (made by dragging them
 * while Auto arrange is on): no sort is chosen. */
bool     icons_order_custom(void);
/* The desktop's folder (/home/NAME/Desktop), or NULL without icons. */
const char *icons_folder(void);
void icons_scene(bool on);              /* the shell scene's empty Desktop */
void icons_scene_at(const char *folder);    /* ... its icons' layouts (K1023) */
/* K1023: the View menu's switches (written to desktop.conf's
 * [desktop-icons] and applied at once), and what they are now. */
void     icons_set_arrange(bool automatic);
void     icons_set_snap(bool snap);
void     icons_set_size(enum desk_icon_size size);
const struct desk_icon_prefs *icons_prefs(void);
/* desktop.conf was changed by someone else (Settings, `config`): the
 * layout settings ([desktop-icons]) and the saved places again. */
void     icons_settings_changed(void);
/* `desktop --selftest [trash-rename | places | jobs]`: the icons' rules
 * in a folder of /tmp (`only` NULL: all of them; "trash-rename": a drop
 * on the Trash and the rename box; "places": the grid and its saved
 * places; "jobs": the copy queue). */
int      icons_selftest(const char *only);
/* The self-test's checks, counted in icons.c (for places.c and jobs.c
 * too): a line saying what failed, and where. */
void     selftest_result(bool ok, const char *file, int line, const char *condition,
                         const char *format, ...) __attribute__((format(printf, 5, 6)));
/* How many checks have failed so far. */
int      selftest_failures(void);
#define SELFTEST_CHECK(condition, ...) \
    selftest_result((condition), __FILE__, __LINE__, #condition, __VA_ARGS__)
/* The parts in selftest.c, in folder `root`: the grid's places (places.c)
 * and the copy queue (jobs.c). */
void     places_selftest(const char *root);
void     micpill_selftest(void);
void     notify_selftest(const char *root);
void     jobs_selftest(const char *root);

/* --------------------------------------------------------- places.c -- */

/*
 * Where the icons stand (K260): cells of a grid, `columns` x `rows`,
 * numbered column by column from the top left; saved per name in
 * desktop.conf's [icons]. See places.c.
 */
struct icon_cell {
    int16_t column, row;                /* -1: not shown (no room); for a
                                           free one the nearest cell (its
                                           place in the reading order)     */
    bool    free;                       /* K1023: at a pixel, not a cell:  */
    int32_t x, y;                       /* its logical offset at 100 %
                                           (desk_icons.h), saved as such   */
};
struct place_want {
    bool    saved;                      /* a saved place, at:              */
    int32_t column, row;
    bool    free;                       /* K1023: saved at a pixel, x, y   */
    int32_t x, y;                       /* (logical, 100 %) instead        */
};
#define PLACE_KEY_SIZE 18               /* "p" + 16 hex digits + '\0'      */
/* Put `count` icons (in name order) into the grid: saved places first
 * (on the grid and free), the rest in the free cells in reading order.
 * More icons than cells: *more is set, the last cell is kept for "N
 * more", and the icons left over get -1. Returns how many are shown. */
size_t places_arrange(const struct place_want *want, size_t count, int32_t columns,
                      int32_t rows, struct icon_cell *out, bool *more);
/* Move the icons marked `moving` by (dc, dr) cells: `first` (the one
 * pressed) exactly there if it can, each of the others to the same
 * offset, or the nearest free cell where that is off the grid or taken.
 * The others stay. False if nothing moved (no offset, no memory). */
bool   places_move(struct icon_cell *cells, size_t count, const bool *moving, size_t first,
                   int32_t dc, int32_t dr, int32_t columns, int32_t rows, bool more);
/* The saved cell of `name`, if there is one (a free place is not a cell:
 * false). */
bool   places_get(struct settings *s, const char *name, int32_t *column, int32_t *row);
/* The saved place of `name`, a cell or (K1023) a free one: want->saved
 * says if there is one. */
void   places_want(struct settings *s, const char *name, struct place_want *want);
/* Save the shown icons' places - cells, or free ones as "@X,Y,NAME"
 * (`all`: every one, and entries of names not in `names` go; else only
 * names with no entry yet) and save the file.
 * At most PLACES_MAX entries are kept. 0 or the save's error. */
int    places_store(struct settings *s, const char *const *names,
                    const struct icon_cell *cells, size_t count, bool all);
/* A renamed icon keeps its place. */
int    places_rename(struct settings *s, const char *from, const char *to);
/* Forget every saved place. */
int    places_forget(struct settings *s);
/* How many places are saved. */
size_t places_count(struct settings *s);
/* K1028, Auto arrange's own order (places.c): the sequence 0..count-1
 * with the `moving` ones (and `first`, the one pressed) taken out and put
 * back as one block, `first` at position `target` (pulled into range) or
 * as near as the block allows; the others keep their order. `out` gets
 * the new order of the old indexes. True if anything changed. */
bool   places_reorder(size_t count, const bool *moving, size_t first, long target,
                      size_t *out);
/* The rank `name` has in the saved sequence ([icon-sequence]), if any. */
bool   sequence_rank(struct settings *s, const char *name, int32_t *rank);
/* Save `names` as the sequence, in that order (the old one replaced; as
 * many as fit, the rest unranked) and save the file. 0 or an error. */
int    sequence_store(struct settings *s, const char *const *names, size_t count);
/* A renamed icon keeps its rank. */
int    sequence_rename(struct settings *s, const char *from, const char *to);
/* Forget the sequence (a sort chosen), and save. */
int    sequence_forget(struct settings *s);
/* How many ranks are saved. */
size_t sequence_count(struct settings *s);

/* ----------------------------------------------------------- jobs.c -- */

/*
 * Copies and moves into the desktop (K261), done by transferk (TR4): each
 * followed on a thread of its own, JOBS_AT_ONCE at a time, the rest
 * waiting in order. icons.c shows each one's progress box. See jobs.c.
 */
/* One at a time (TR4): every desktop job writes to the desktop's disk,
 * where transferk runs one job at a time anyway - so the queue here says
 * what really happens, and its boxes don't all claim to be copying. */
#define JOBS_AT_ONCE 1
/* Deletes (Trash jobs) at once, beside the copies (audit 15, r3 F12). */
#define TRASH_JOBS_AT_ONCE 2
struct desk_job {
    struct desk_job  *next;
    uint32_t          id;
    bool              started;          /* has (had) a worker              */
    thread_t          thread;
    char            (*paths)[FILE_PATH_MAX];
    size_t            count;
    char              dest[FILE_PATH_MAX];
    bool              move;
    bool              trash;            /* Delete: a Move to Trash (dest "") */
    struct op_report  report;
    volatile uint32_t cancel;           /* main thread -> worker           */
    volatile uint32_t finished;         /* worker -> main thread           */
    volatile uint32_t items_done;       /* transferk's count, every level  */
    volatile uint32_t items_total;
    volatile uint64_t bytes_done;       /* ... and its bytes               */
    volatile uint64_t bytes_total;
    volatile uint32_t counted;          /* the totals are whole (the walk  */
                                        /* is over): the box's bar may use them */
    mutex_t           current_lock;     /* guards `current`                */
    char              current[FILE_NAME_MAX];  /* worked on now ("": unknown) */
    bool              rename_clashes;   /* [files] name_clash = rename     */
    bool              verify_copies;    /* [files] verify_copies (TR6)     */
    uint32_t          waiting;          /* results: set aside for the      */
    bool              paused;           /* person in Transfers; a job      */
    char              paused_why[96];   /* that paused, and why            */
    uint64_t          tx_job;           /* transferk's last job (0: none)  */
    unsigned          start_order, end_order;  /* 1, 2...: the self-test   */
    /* icons.c's: */
    uint64_t          added;            /* uptime when it came             */
    uint32_t          box;              /* its progress box, 0: none (yet) */
    uint64_t          clip_sequence;    /* a paste of Cut files: clear it  */
    bool              clip_clear;
};
/* A new job (copied lists): started at once if fewer than JOBS_AT_ONCE
 * run, else queued. `rename_clashes`: a taken name gets "x (2)" at once
 * (else those files wait for the person); `verify_copies`: a copy is
 * read back (a move always is). NULL only without memory. */
struct desk_job *jobs_add(const char *const *paths, size_t count, const char *dest, bool move,
                          bool rename_clashes, bool verify_copies);
/* Delete: the items to the Trash, by transferk (the Trash's only writer,
 * TR4 review). Started at once, beside a copy: transferk runs Trash jobs
 * beside the disk's other jobs. NULL only without memory. */
struct desk_job *jobs_add_trash(const char *const *paths, size_t count);
/* Stop it: a waiting one at once, a running one at its next file. */
void   jobs_cancel(struct desk_job *j);
/* A finished job (once each; NULL: none now), its worker joined; free it
 * with jobs_free. Also gives waiting jobs the workers that came free. */
struct desk_job *jobs_poll(void);
void   jobs_free(struct desk_job *j);
/* The jobs not yet handed back, in order (->next), and whether any. */
struct desk_job *jobs_first(void);
bool   jobs_busy(void);
/* How many waiting jobs are ahead of `j`. */
size_t jobs_waiting_before(const struct desk_job *j);
/* The name of the file or folder `j` works on now, from transferk ("":
 * not known, or none now). Into out (cut to size). */
void   jobs_current_name(struct desk_job *j, char *out, size_t size);
/* The self-test: workers wait before their first file while held. */
void   jobs_hold(bool hold);
/* The self-test: jobs go to the transferk published as `name`. */
void   jobs_use_service(const char *name);

/* --------------------------------------------------------- the screen -- */

/* The pop-ups (see below). */
enum popup_kind { POPUP_NONE, POPUP_START, POPUP_CALENDAR, POPUP_THUMBNAILS, POPUP_MENU,
                  POPUP_SWITCHER, POPUP_LAUNCHER, POPUP_WINDOWLIST, POPUP_QUICK,
                  POPUP_NOTIFY, POPUP_NETWORK, POPUP_VOLUME, POPUP_TRAY, POPUP_BATTERY };

/* The two looks (layout.c): the panel along the top, or the taskbar. */
enum desktop_layout { LAYOUT_PANTHEON, LAYOUT_CLASSIC };

struct desktop {
    struct gfx_display display;         /* frame = the back buffer         */
    int                input;
    int                port;            /* published as WM_PORT_NAME       */
    uint32_t           sender_agent;    /* the message being handled: its
                                         * sender's agent (0: none), as the
                                         * kernel took it (port_receive_who) */
    int32_t            width, height;   /* the screen                      */
    enum desktop_layout layout;         /* Pantheon (panel) or Classic (taskbar) */
    struct gfx_rect    work;            /* where windows go: the screen less the bar */

    const struct gfx_font *font;        /* UI text (13 px)                 */
    const struct gfx_font *font_bold;
    const struct gfx_font *font_small;  /* 11 px                           */
    const struct gfx_font *font_large;  /* 20 px                           */
    const struct gfx_font *font_huge;   /* 28 px                           */

    struct gfx_surface wallpaper;       /* scaled to the screen            */
    struct settings   *settings;        /* "desktop" (settings.h); may be NULL */
    struct settings   *system;          /* "system" (system_prefs.h); may be NULL */
    struct system_prefs system_prefs;   /* ... as read, made valid          */
    struct system_choices choices;      /* ... as programs follow them now  */
    char               wallpaper_shown[FILE_PATH_MAX]; /* its file and fit, */
    char               wallpaper_fit[16];             /* to see a change   */

    int32_t            pointer_x, pointer_y;
    uint32_t           buttons;
    uint32_t           modifiers;
    enum wm_cursor     cursor;
    /* The person's last press of a real key or button (WM_KEYBOARD_START:
     * a program asks for the keyboard only right after one, vkeys.c). */
    bool               person_pressed;
    uint64_t           person_pressed_at;

    bool               quit;            /* leave the main loop             */
    enum popup_kind    closed_by_press; /* the pop-up this pointer press closed */
    uint32_t           dim;             /* software brightness: 0 = full, else
                                           black of this alpha over everything */
    uint64_t           now;             /* uptime at the top of the loop   */
    uint64_t           now_ns;          /* the same, monotonic nanoseconds  */
    uint32_t           uid;             /* the user the desktop runs as    */
    int64_t            pid;
    uint32_t           refresh_mhz;     /* the screen's refresh rate       */
    bool               stats_overlay;   /* Super+F: frame times on screen  */
    int64_t            fixed_time;      /* the shell scene's clock (shellscene.c):
                                           0 = the real one                 */
};

/* The time now (seconds since 1970) for what the shell shows: the
 * clock's, or the shell scene's fixed one. 0 or the clock's error. */
int desktop_unix_time(int64_t *out);
/* cal_now on that clock (calendar.h's types; calendar.c). */
struct cal_date;
bool desktop_cal_now(struct cal_date *today, int *minute_of_day, int64_t *seconds);
/* `desktop --selftest shell` (shellscene.c): the Pantheon screen, its
 * panel and each drop-down, as pictures. The number that differ. */
int shell_scene(void);
/* The launcher's settings (launcherscene.c, K1030-K1033): checks and
 * pictures with a scratch settings file in `folder`; failures counted. */
int launcher_scene(struct gfx_surface *screen, const char *folder);
/* Open a panel part's drop-down by its name ("apps", "clock" ...;
 * panel.c). False for an unknown name. */
bool panel_open_part(const char *name);
/* The panel's items (shell stage 2, panel_items.h): read [panel] again;
 * the arrangement in use; where a drop-down `w` wide opens under an
 * item (PANEL_ITEM_...). */
void panel_items_reread(void);
/* Use this arrangement until the settings next change (the shell scene). */
void panel_items_use(const struct panel_items *p);
const struct panel_items *panel_arrangement(void);
int32_t panel_anchor_x(int item, int32_t w);
/* (shell stage 3) The panel's shape: position, size, lock, auto-hide,
 * gap ([panel] in desktop.conf; panel_items.h). */
const struct panel_shape *panel_shape_now(void);
struct gfx_rect panel_item_rect(int item);          /* PANEL_ITEM_...: where it is */
void panel_shape_use(const struct panel_shape *s);   /* the shell scene's */
struct gfx_rect panel_work_area(void);
/* A drop-down w x h from the panel part at `anchor`; `x` is where it
 * goes along a top or bottom panel. */
struct gfx_rect panel_flyout(struct gfx_rect anchor, int32_t x, int32_t w, int32_t h);
int32_t panel_flyout_room(void);
int32_t panel_flyout_room_across(void);   /* the widest a drop-down may be */
void panel_autohide_pointer(int32_t x, int32_t y);
bool panel_resizing(void);
void panel_resize_pointer(const struct input_event *e);
enum wm_cursor panel_cursor(int32_t x, int32_t y);
/* layout.c: the panel's shape changed - give the windows the new work
 * area. */
void layout_work_changed(void);
/* Everything a frame draws, into s's clip (compose.c). */
void compose_scene(struct gfx_surface *s);

extern struct desktop desktop;

/* The person's system-wide choices (K481, main.c): read them again if
 * the file changed, settle "automatic" by the hour, and tell every
 * program if anything is different. */
void system_choices_refresh(bool file_changed);

/* Repaint this part of the screen (soon: in the next compose). */
void damage(struct gfx_rect r);
void damage_all(void);
/*
 * THE FRAME CLOCK (compose.c). Time is cut into slots of one refresh
 * period; at most one frame is composed per slot. compose_pending():
 * something to show (damage, or a window waiting for a frame callback).
 * compose_due(now): the moment the next frame may be composed (now, if
 * this slot has had none). compose_frame(): repaint, present, answer
 * presents and frame callbacks.
 */
/* Do w's contents hide all of r beneath them (not minimized, not bare:
 * a bare window's corners are see-through)? */
bool     window_hides(const struct window *w, struct gfx_rect r);
bool     compose_pending(void);
/* Presents that damaged nothing, answered at once (no frame will carry
 * their WM_EV_PRESENTED); true if any was sent. */
bool     compose_ack_idle(void);
uint64_t compose_due(uint64_t now_ns);
void     compose_frame(void);
/* Read the refresh rate and start the clock (start-up). */
void     compose_init(void);
/* The overlay of frame statistics (Super+F, desktop --stats). */
void     stats_overlay_toggle(void);
/* The overlay's twice-a-second refresh: ms until it is due again. */
uint64_t stats_tick(void);
/* WM_GET_STATS: fill in the answer. */
void     compose_stats(struct wm_ev_stats *out);
/* A window asked for a frame callback (WM_FRAME). */
void     compose_frame_wanted(struct window *w);
/* Where windows go: the screen less the panel or taskbar. */
struct gfx_rect work_area(void);

/* ----------------------------------------------------------- winlist.c -- */

/* Every window, oldest first (the open-apps list, the taskbar, and
 * WM_LIST_WINDOWS all show this order). Returns how many (<= max). */
int  winlist_by_age(struct window **out, int max);
/* Every window, most recently used first, the minimized ones last (the
 * Alt+Tab order). */
int  winlist_by_use(struct window **out, int max);
/* What the window list says about w. */
void winlist_entry(const struct window *w, struct wm_window_entry *out);
/* May program c see and control window w? (The rule: protocol.h.) */
bool winlist_may_control(const struct client *c, const struct window *w);
/* Something about w changed (WM_CHANGE_*): tell the watchers, update the
 * bar. windows.c calls it; nothing else needs to. */
void winlist_changed(struct window *w, uint32_t change);
/* The protocol requests. */
void winlist_list(struct client *c, const struct wm_list_windows *m);
void winlist_watch(struct client *c, const struct wm_watch_windows *m);
/* A change event for c had to be dropped (its backlog is full): it gets
 * one WM_EV_WINDOW_LIST_OVERFLOW once there is room (main.c). */
void winlist_lost(struct client *c);
void winlist_action(struct client *c, const struct wm_window_action *m);
/* Can anybody see w right now? (Not minimized, not entirely covered by
 * windows above it, not behind the lock screen.) */
bool window_visible(const struct window *w);

/* ------------------------------------------------------------ taskbar -- */

struct gfx_rect taskbar_rect(void);
struct gfx_rect taskbar_clock_rect(void);
void taskbar_draw(struct gfx_surface *s);
bool taskbar_pointer(const struct input_event *e);
/* Windows were added, removed, renamed or (de)activated. */
void taskbar_changed(void);
/* Once a second or so: the clock. Returns ms until it next needs a tick. */
uint64_t taskbar_tick(void);
/* A window presented a new picture (its thumbnail may be showing). */
void taskbar_window_drawn(const struct window *w);

/* ------------------------------------------------------- the bar (layout.c) -- */

/* Whichever bar the layout shows: the Pantheon panel or the taskbar. */
struct gfx_rect bar_rect(void);
void bar_draw(struct gfx_surface *s);
bool bar_pointer(const struct input_event *e);
void bar_changed(void);
uint64_t bar_tick(void);
void bar_window_drawn(const struct window *w);
/* The clock on the bar (the calendar opens next to it). */
struct gfx_rect bar_clock_rect(void);
/* Where an icon's flyout goes (the tray, the battery): next to the bar. */
struct gfx_rect bar_flyout_rect(struct gfx_rect anchor, int32_t w, int32_t h);
/* The Super key: the Start menu, or the Applications launcher. */
void main_menu_toggle(void);
/* The empty desktop's right-click menu at (x, y) (main.c). */
void desktop_menu_open(int32_t x, int32_t y);
/* Read the layout from the settings (at start, and when they change). */
void layout_load(void);
/* Switch to another layout now, and remember it. */
void layout_choose(enum desktop_layout layout);
/* The "Layout" menu (right-click on the bar). */
void bar_menu_open(int32_t x, int32_t y, bool above);

/* ----------------------------------------------------------- panel.c -- */

/* The Pantheon panel: Applications, open apps, the clock, the user. */
struct gfx_rect panel_rect(void);
struct gfx_rect panel_clock_rect(void);
void panel_draw(struct gfx_surface *s);
bool panel_pointer(const struct input_event *e);
void panel_changed(void);
uint64_t panel_tick(void);
/* The open-apps list's look: icons and titles, or icons only. */
void panel_settings_changed(void);
/* The time as the clocks show it, from [clock] in the settings (24-hour or
 * AM/PM; seconds only where `may_show_seconds` and asked for:
 * desktop_prefs.h). And whether seconds are shown (to tick each second). */
struct date_time;
void desktop_clock_time(const struct date_time *dt, char *out, size_t size,
                        bool may_show_seconds);
bool desktop_clock_seconds(void);

/* Kovalen Look (K570, the owner's design; klook.c): with the panel at the
 * top and the setting on, the topmost window, when it is maximized and
 * has told us its menu bar, loses its title bar; its menu titles sit in
 * the panel after the open-apps button, small window buttons before the
 * end zone, titles that don't fit under a "..." button, and the
 * Applications button shows the app's name. */
void klook_update(void);                         /* the main loop, each round */
bool klook_hides_title(const struct window *w);
const char *klook_app_name(void);                /* NULL: not in the look */
struct window *klook_window(void);
void klook_menubar(struct window *w, const struct wm_menubar *m);  /* WM_MENUBAR */
void klook_draw(struct gfx_surface *s);
/* The pointer on the panel: true if the look used it. `on_part`: over
 * one of the panel's own parts (they keep their clicks). */
bool klook_pointer(const struct input_event *e, bool on_part);
void klook_window_gone(struct window *w);
struct gfx_rect klook_more_rect(void);          /* "...", or empty (the scene) */
/* panel.c: the panel's whole rectangle (out, even while hidden), the
 * free stretch after the start zone (from) up to the centre zone (to),
 * and where the end zone starts (end). */
void panel_look_spans(struct gfx_rect *bar, int32_t *from, int32_t *to, int32_t *end);
/* windows.c: the frame changed for Kovalen Look (no title bar, or back) */
void window_look_changed(struct window *w);
/* windows.c: start moving w as if its title bar were taken at (x, y) */
void windows_begin_move(struct window *w, int32_t x, int32_t y);
/* windows.c: the flat frame's button glyphs, centred at (cx, cy) */
void window_flat_glyph(struct gfx_surface *s, float cx, float cy, enum frame_part part,
                       bool maximized, uint32_t color);

/* ----------------------------------------------------------- quick.c -- */

/* The power button's pop-over: you, brightness, shortcuts, power. Opens
 * under `anchor` (the button), its right edge kept on the screen. */
void quick_toggle(struct gfx_rect anchor);
/* Read display.brightness from the settings (at start and on changes). */
void brightness_load(void);

/* -------------------------------------------------------- launcher.c -- */

void launcher_toggle(void);
/* The settings changed: an open launcher takes the new buttons, spacing
 * and size (K1030-K1033). */
void launcher_settings_changed(void);
/* The scene's and selftest's view of the open launcher: its toolbar
 * buttons (launcher_prefs.h ids, left to right; returns how many), its
 * grid's columns, rows shown, rows in all and rows scrolled past. */
int launcher_shown_tools(int *out, int max);
void launcher_grid_facts(int *columns, int *rows_visible, int *rows_total, int *scroll);
/* K1035: an app dragged near the grid's top or bottom edge scrolls it a
 * row at a time (bounded speed, stopping at the ends). The main loop's
 * timed part: ms until the next row is due, UINT64_MAX when none is. */
uint64_t launcher_tick(void);
/* App tile i's box on the screen now (scrolled; empty if there is none
 * or it is a stack): for the self-test's pointer. */
struct gfx_rect launcher_tile_box(int i);

/* ------------------------------------------------------------ pop-ups -- */

/* At most one pop-up is open: the Start menu or the launcher, the
 * calendar, the thumbnails, the open-apps list, a pop-up menu, or the
 * Alt+Tab switcher. Clicking outside
 * closes it. */
struct popup {
    enum popup_kind kind;
    struct gfx_rect rect;
    void (*draw)(struct gfx_surface *s);
    bool (*pointer)(const struct input_event *e);   /* inside its rect     */
    bool (*key)(const struct input_event *e);
    void (*closed)(void);
    bool grabbed;                       /* a drag in it: all pointer input
                                           goes to it, inside or not      */
};
extern struct popup popup;
void popup_open(const struct popup *p);
void popup_close(void);
void popup_resize(struct gfx_rect rect);

void start_menu_toggle(void);
void calendar_toggle(void);
/* The person's choices changed (week start, date format): the open
 * calendar works out its grid again. */
void calendar_choices_changed(void);
void thumbnails_show(int group);
void switcher_key(const struct input_event *e);    /* Alt+Tab */
/* Windows changed: a window the switcher lists may be gone. */
void switcher_check(void);
/* The calendar shows seconds, and checks reminders once a minute: its
 * part of a tick (calendar.c). */
uint64_t calendar_tick(uint64_t next);
/* K1310 step 2: reminders as live islands (Snooze 10 min, Dismiss). How
 * many occurrences are snoozed; the shell scene's made-up reminder (`e`
 * the only event, shown as of `now`), its snoozes looked at as of `now`,
 * and everything put back. */
struct cal_event;
int  calendar_snoozed(void);
void calendar_scene_remind(struct cal_event *e, int64_t day, int64_t now);
void calendar_scene_snoozes(int64_t now);
void calendar_scene_end(void);
/* K1321: the snoozes kept in desktop.conf - written, read back, late and
 * damaged lines dropped - checked in `set` (`desktop --selftest saving`). */
void calendar_snoozes_selftest(struct settings *set);

/* A pop-up menu: items with a label (NULL = separator); `chosen` gets
 * the item's index. Opens with its corner at (x, y), kept on screen. */
struct menu_item {
    const char *label;                  /* NULL: a separator line            */
    bool        disabled;
    bool        bold;
    /* The right-click menus' redesign (25 December 2026); all zero: a
     * plain item, as before. */
    uint8_t     mark;                   /* enum kui_mark: a line icon in the
                                           leading column (KUI_MARK_NONE)    */
    const char *icon;                   /* or an app's picture (icon_get)    */
    const char *keys;                   /* its shortcut, right-aligned ("F5") */
    bool        checked;                /* a check mark in the leading column */
    bool        chosen;                 /* a dot: the chosen one of a group   */
    const struct menu_item *sub;        /* a submenu (copied at open): a
                                           chevron; pointing at it or Right
                                           opens it, beside the item          */
    int         sub_count;
    int         id;                     /* what `chosen` gets for it: needed
                                           (non-zero) in a submenu; at the top
                                           level 0 means its index            */
};
/* A button of the tool row across a menu's top (Cut, Copy, ...): an icon;
 * its name shows while pointed at. `chosen` gets its id. */
struct menu_tool {
    uint8_t     mark;                   /* enum kui_mark                      */
    const char *name;                   /* "Cut": its tooltip                 */
    bool        disabled;
    int         id;
};
#define MENU_LEVELS 3                   /* a menu, its submenu, and one more */
#define MENU_MAX    32                  /* items in one level                 */
#define MENU_TOOLS  6
/* Open a menu over whatever pop-up is open (it stays, under the menu).
 * Esc or a click outside closes only the menu; choosing an item closes
 * the pop-up too, then calls `chosen`. Labels and icons must outlive the
 * menu (string constants, the catalogue); the item arrays are copied. */
void menu_open(int32_t x, int32_t y, bool above, const struct menu_item *items, int count,
               void (*chosen)(int index, void *context), void *context);
/* The same with a tool row (`tools` may be NULL). */
void menu_open_tools(int32_t x, int32_t y, bool above, const struct menu_tool *tools,
                     int tool_count, const struct menu_item *items, int count,
                     void (*chosen)(int index, void *context), void *context);
void menu_close(void);
bool menu_is_open(void);
void menu_layer_draw(struct gfx_surface *s);
bool menu_layer_pointer(const struct input_event *e);  /* true: used */
bool menu_layer_key(const struct input_event *e);
/* For the self-tests: the open levels and each one's place; -1 if no menu. */
int  menu_levels(struct gfx_rect *rects, int max);
/* For the self-tests: choose what a person would (level, item; item -1 - k
 * for tool k), as a click would. False if there is no such enabled item. */
bool menu_press(int level, int item);

/* --------------------------------------------------------- dialogs -- */

/* A message in a small window with an OK button. */
void message_box(const char *title, const char *text, const char *icon);
void run_dialog_open(void);
void about_open(void);
/* Shut down (POWER_OFF) or restart (POWER_RESTART) now. Like Windows 7,
 * it doesn't ask first: initk stops the services and the kernel saves the
 * disks before power goes. */
void power_action(unsigned action);
/* Log off: the session ends, the login screen comes back. */
void log_off(void);
/* A message box the desktop closes itself later: its window id (0: none
 * could be opened), and closing it by that id. */
uint32_t message_box_kept(const char *title, const char *text, const char *icon);
void dialog_close_id(uint32_t id);
/* A box for a long copy, move or Delete (icons.c): its id (0: none), new
 * contents for it, and dialog_close_id when done. The person closing it
 * (Cancel, X, Esc) means "stop": window_find(id) is NULL then. Its small
 * Transfers button opens the Transfers window (transfers_open_window). */
struct progress_info {
    const char *line;                   /* "Copying report.pdf": the action
                                           and the item worked on (made safe
                                           to show here: names are outside
                                           text)                            */
    const char *detail;                 /* "3 of 12 items - 1.2 MB of 4 MB" */
    int32_t     permille;               /* the bar, 0-1000; -1: not known
                                           yet (an empty bar, said so)      */
};
#define PROGRESS_LINE_MAX 840           /* room for the line, made safe    */
uint32_t progress_box_open(const char *title, const struct progress_info *p);
void progress_box_update(uint32_t id, const struct progress_info *p);
/* The power button's question (battery.c asks): "Shut down?" with Shut
 * down / Restart / Cancel and the seconds the kernel still waits; opens
 * it or updates the seconds. Closing it by hand (X, Esc, Cancel) tells
 * the kernel "Cancel"; power_question_close (the kernel stopped asking)
 * does not. */
void power_question_show(uint32_t seconds);
void power_question_close(void);
bool power_question_open(void);

/* Notifications (notify.c): the islands that pop up (K1310), and the
 * bell's list. */
void notify(const char *title, const char *body, const char *icon);
/* What a double-click on a notification's island opens. A program's
 * always opens its sender (the subject the kernel checked: its window, or
 * its app started); the desktop's own say here: the Transfers window, or
 * a command line (program_launch: "settings power", "calendar"). */
enum notify_open { NOTIFY_OPEN_NONE, NOTIFY_OPEN_SENDER, NOTIFY_OPEN_TRANSFERS,
                   NOTIFY_OPEN_COMMAND };
#define NOTIFY_COMMAND_MAX 64
void notify_open(const char *title, const char *body, const char *icon, enum notify_open open,
                 const char *command);
/*
 * LIVE ISLANDS (K1310 step 2; protocol.h "LIVE ISLANDS"): a notification
 * kept and changed in place - a program's (WM_ISLAND_SET from a client)
 * or the desktop's own (Transfers' progress, Calendar's reminders). The
 * desktop's own are named by their handler and an id of the handler's
 * choosing; what happens to them (a button pressed, X, the end) comes
 * back to the handler as WM_ISLAND_EV_* (button: 0 or 1 for BUTTON).
 */
typedef void (*notify_live_fn)(uint64_t id, uint32_t what, uint32_t button);
/* The desktop's own: m as a program would send it (wm_island_check'ed:
 * a bad one is a bug, logged and refused). 0, or -EINVAL / -ENOSPC. */
int  notify_live_set(notify_live_fn owner, uint64_t id, const struct wm_island_set *m,
                     enum notify_open open, const char *command);
void notify_live_clear(notify_live_fn owner, uint64_t id);
/* Fill a SET for the desktop's own: texts cut on a whole letter, control
 * characters made spaces (job titles come from files' names). */
void notify_live_fill(struct wm_island_set *m, uint8_t kind, uint8_t flags, uint16_t progress,
                      uint32_t seconds_left, const char *title, const char *body,
                      const char *icon, const char *button0, const char *button1);
/* A program's WM_ISLAND_SET / WM_ISLAND_CLEAR (main.c, connected clients
 * only), and its islands going with it (client_remove). */
void notify_island_message(struct client *c, const void *data, size_t size);
void notify_client_gone(struct client *c);
/* The scene's: a program's SET as from client c named `subject` (sent
 * by agent `agent_name`, NULL none); with a hook, events go to it instead
 * of a port, and the per-app rules read `switches` (NULL: all allowed;
 * the scene's to close) with the record kept in memory only. */
void notify_scene_island(struct client *c, const char *subject, const char *agent_name,
                         const void *data, size_t size);
void notify_scene_events(void (*hook)(const struct wm_ev_island *e), struct settings *switches);
/* How many live updates were drawn (applied) so far: the rate limit's
 * check. */
uint64_t notify_live_applied(void);
/* The shell scene's: the island titled `title` (button < 0) or its
 * button's pill, as drawn now; empty when there is none. */
struct gfx_rect notify_scene_island_rect(const char *title, int button);
/* The shell scene's: row `row` (0 the newest) of the bell's open list;
 * empty when the list is closed or the row isn't drawn. */
struct gfx_rect notify_scene_row_rect(int row);
/* [notifications] changed (the main loop's settings look): pop-ups on or
 * off, the position and the distance are followed at once. */
void notify_settings_changed(void);
/* The privacy island came, went or changed size (micpill.c): lay the
 * stack out again. */
void notify_islands_changed(void);
/* Where the privacy island goes (empty: it isn't up): always nearest the
 * anchor, laid out with the others (islands.h). */
struct gfx_rect notify_privacy_rect(void);
/* The islands in words for an agent or a test (docs/AI.md 3.1), one line
 * each: "island slot=N kind=... sender=... title=... body=... time_left=...
 * actions=..." for those up, nearest the anchor first, then "waiting ..."
 * lines. Returns the length written (cut to fit `size`). */
size_t notify_islands_describe(char *out, size_t size);
/* The rounded island surface with its shadow and an edge `width` px in
 * `edge` (the theme's island tokens; the privacy island's red edge). */
void draw_island_surface(struct gfx_surface *s, struct gfx_rect r, uint32_t edge, int32_t width);
/* Everything draw_island_surface can paint for an island at r: r and its
 * shadow (draw_popup_shadow: 10 pixels of blur, 2 down), with a little
 * spare. What an island's damage and its draw test must cover (K1390: the
 * islands used gfx_rect_inset(r, -14), which SHRINKS r - the bottom of a
 * shown island cut off, a gone one left on the screen). */
#define ISLAND_REACH 14
static inline struct gfx_rect island_reach(struct gfx_rect r)
{
    return gfx_rect_empty(r) ? r : gfx_rect_inset(r, ISLAND_REACH);
}
/* The shell scene's (shellscene.c): a program's notification without the
 * per-app record (subject and pid as the kernel would name them); how
 * many the bell's list holds; everything forgotten and the settings read
 * again. */
void notify_scene_from(const char *subject, int64_t pid, const char *title, const char *body,
                       const char *icon);
int  notify_bell_count(void);
void notify_scene_reset(void);
/* islandscene.c: the islands' pictures and behaviour in the shell scene,
 * with a desktop.conf in `folder`; the failures. */
int  islands_scene(struct gfx_surface *screen, const char *folder);
/* A program's notification (WM_NOTIFY from `pid`): shown unless the
 * person switched its sender off; counted either way (notify.c "PER
 * APP"). notify_from_subject is the same for a sender already named (NULL:
 * one that couldn't be): true if it was shown. */
void notify_from(int64_t pid, const char *title, const char *body, const char *icon);
bool notify_from_subject(const char *subject, const char *title, const char *body,
                         const char *icon);
/* The checked subject of a sender (process_subject, or its path's end). */
int notify_sender_subject(int64_t pid, char out[48]);
/* For the media island (media.c): a subject's catalogue app (-1 none), its
 * name in words ("Music"), opening it as a double-click does (its window
 * or its app started; false: nothing to open), an agent's name. */
int  notify_subject_app(const char *subject);
void notify_subject_words(const char *subject, char *out, size_t size);
bool notify_open_program(const char *subject, int64_t pid);
const char *notify_agent_name(uint32_t id, char *out);   /* AGENT_NAME_MAX bytes */
/* The person's per-app notification switch for this subject (true: on, or
 * no switches file); looked at afresh. */
bool notify_subject_allowed(const char *subject);

/* Media sessions and the media island (media.c; K1310 step 3,
 * wm/protocol.h "MEDIA SESSIONS"). A program's SET / CLEAR / ART (main.c;
 * `handle` the ART's memory or -1, closed here), and its session going
 * with it (client_remove). */
void media_message(struct client *c, const void *data, size_t size, int handle);
void media_client_gone(struct client *c);
/* notify.c's: the island's size now (false: not shown), the pointer on it
 * or not, where it was put, drawing it, its controls under the person's
 * pointer (true: the event was the island's), the clock (ms to the next
 * need), the settings read again, and its lines in the islands'
 * description ("island slot=N kind=media ..." when shown, "media ..."
 * for each session not shown). */
bool     media_island_size(int32_t *w, int32_t *h);
void     media_hover(bool on);
void     media_placed(struct gfx_rect r);
void     media_draw(struct gfx_surface *s);
bool     media_pointer(const struct input_event *e);
uint64_t media_tick(void);
void     media_settings_changed(void);
size_t   media_describe(char *out, size_t size, size_t *at, int *slot, bool shown_now);
/* The person's media keys (main.c, from the input hub only): true for the
 * track keys (play/pause, next, previous, stop), used or not. */
bool     media_key(const struct input_event *e);
/* The shell scene's: a message as from client c named `subject` (agent
 * `agent_name`, NULL none); events to `hook` instead of a port; every
 * session forgotten; a part's rect as placed (0 the island, 1 X, 2
 * play/pause, 3 previous, 4 next, 5 the line, 6 the art, 7 the volume
 * track). */
void     media_scene_message(struct client *c, const char *subject, const char *agent_name,
                             const void *data, size_t size, int handle);
void     media_scene_events(void (*hook)(struct client *c, const struct wm_ev_media *e));
void     media_scene_reset(void);
struct gfx_rect media_scene_part(int which);
/* mediascene.c: the media island's pictures and behaviour (islands_scene;
 * its per-app switches in `folder`). */
int      media_scene(struct gfx_surface *screen, const char *folder);
/* The record (for the self-test) and its save now. */
struct notify_record;
const struct notify_record *notify_record_now(uint64_t *unnamed);
void notify_record_flush(void);
void notify_draw(struct gfx_surface *s);
/* The microphone and camera indicators (micpill.c): a pill over every
 * window while any program records, another while any has the camera
 * on, each with a Stop button. */
uint64_t micpill_tick(void);
void micpill_draw(struct gfx_surface *s);
/* K1310: the indicator is the privacy island; its size when up (false:
 * nothing is recording or filming, nor did in the last HOLD_MS). */
bool micpill_island_size(int32_t *w, int32_t *h);
/* Its words for notify_islands_describe ("name=... microphone=... camera=..."):
 * the length, 0 when it isn't up. */
size_t micpill_describe(char *out, size_t size);
/* The shell scene's: show these as if the kernel had listed them (NULL, 0:
 * none), held until the next call; micpill_tick then leaves them alone. */
void micpill_scene(const struct audio_capture_entry *mic, size_t mic_count,
                   const struct audio_capture_entry *camera, size_t camera_count);
bool micpill_pointer(const struct input_event *e);
size_t micpill_programs(void);
size_t campill_programs(void);
/* The pill's memory (pure; the desktop's self-test checks it): the
 * entries to show after a look that found `now` at time `at` - those, or
 * (none found) the ones `shown` until *hold_until, marked ended. Updates
 * *hold_until; returns how many are in `shown`. */
size_t micpill_hold(struct audio_capture_entry *shown, size_t shown_count, uint64_t *hold_until,
                    const struct audio_capture_entry *now, size_t now_count, uint64_t at);
bool notify_pointer(const struct input_event *e);
uint64_t notify_tick(void);
int notify_unseen(void);
/* bootwarn.c: a release stick started without Secure Boot says so, once. */
void boot_warning_once(void);
/* Root's first desktop of a login: `keepfiles --login` (bootwarn.c). */
void keep_files_offer(void);
void notify_center_toggle(struct gfx_rect anchor);
void draw_bell(struct gfx_surface *s, float cx, float cy, uint32_t color);

/* The network on the panel (netstatus.c). */
uint64_t net_status_tick(void);
bool net_icon_shown(void);
void draw_net_glyph(struct gfx_surface *s, float cx, float cy, uint32_t color);
void net_flyout_toggle(struct gfx_rect anchor);
/* The reference pictures (shellscene.c, K1109): from now on the network
 * drop-down shows the machine's cards as they are without an address -
 * nothing a lease, an earlier test's netk or a Wi-Fi adapter left - and
 * the panel's status is never asked; the same picture every time. */
void net_use_fixed(void);

/* The sound volume on the panel (volume.c). */
uint64_t volume_tick(void);
bool volume_icon_shown(void);
void draw_speaker(struct gfx_surface *s, float cx, float cy, uint32_t color);
/* A speaker with 0-3 waves for volume (0-100), or a cross when muted. */
void draw_speaker_for(struct gfx_surface *s, float cx, float cy, uint32_t color, unsigned volume,
                      bool is_muted);
/* The media island's volume slider (K1371): a program's own volume as the
 * sound flyout's Apps list has it (the kernel's AUDIO_PROGRAMS; false when
 * the kernel lists no sound stream of pid), and setting it (the person's
 * slider only; a move unmutes, as the flyout's). */
bool volume_program_get(int64_t pid, unsigned *volume, bool *is_muted);
bool volume_program_set(int64_t pid, unsigned volume);
void volume_wheel(int steps);
/* A media key (K541): the volume keys move or mute the master (true);
 * false for the track keys, which no app gets yet. */
bool volume_media_key(const struct input_event *e);
void volume_flyout_toggle(struct gfx_rect anchor);
/* For the shell's self-test: show `info` and these programs in place of
 * the kernel's (nothing is read from or sent to the kernel while they
 * are used); info NULL goes back to the kernel's. */
void volume_use_fixed(const struct audio_info *info, const struct audio_program *list,
                      int count);
/* ... and what is shown now (list: AUDIO_PROGRAMS_MAX), to put back after
 * a part of the scene that shows its own (the media island's, K1371). */
void volume_fixed_get(struct audio_info *info, struct audio_program *list, int *count);
/* The open flyout's parts, a line each with its name and state
 * ("button name=\"Mute Music\" state=sounding focused"); 0 when closed. */
size_t volume_flyout_describe(char *out, size_t size);

/* The battery on the panel, the low-battery warnings, the power button's
 * question and the lid setting (battery.c). */
uint64_t battery_tick(void);
bool battery_icon_shown(void);
void draw_battery_glyph(struct gfx_surface *s, float cx, float cy, uint32_t color);
void battery_flyout_toggle(struct gfx_rect anchor);
/* "80% - 2 h 05 min left" and the like (the taskbar's tooltip). */
void battery_summary(char *out, size_t size);
/* The settings changed: send [power] lid to the kernel again. */
void battery_settings_changed(void);

/* The tray (tray.c): icons of programs running in the background. */
int  tray_count(void);
void tray_toggle(struct gfx_rect anchor);
void tray_set(struct client *c, const struct wm_tray_set *m);
void tray_remove(struct client *c, uint32_t id);
void tray_client_gone(struct client *c);
void tray_set_menu(struct client *c, const struct wm_tray_menu *m);

/* The system file chooser's go-between (portal.c; wm/protocol.h,
 * WM_CHOOSE). The requests of a connected program: */
void portal_init(void);
void portal_choose_path(struct client *c, const void *data, size_t size);
void portal_choose(struct client *c, const void *data, size_t size);
void portal_save_finish(struct client *c, const void *data, size_t size);
/* A program went: its open requests end (portal stopped, file dropped). */
void portal_client_gone(int64_t pid);
/* THE ON-SCREEN KEYBOARD (vkeys.c; wm/protocol.h). WM_KEY_SEND and
 * WM_DOCK from a client (every rule checked there); WM_KEYBOARD_START
 * (start /bin/vkeyboard as our child, or show the one running). The
 * desktop tells it: a window was made or went, a client ended, the real
 * pointer moved (rule 4), the screen was locked; vkeys_tick after every
 * batch of events tells the keyboard where its keys go and lets go of
 * keys held for a window that lost them. The dock: its height (0: none),
 * whether w is the docked window, and its strip under `base`. */
void vkeys_key_send(struct client *c, const struct wm_key_send *m);
void vkeys_dock(struct client *c, const struct wm_dock *m);
/* `pid` 0: the desktop's own way (menu, Run); else the program that
 * asked (it must be the person's, asking through its window that has
 * the keys). 0, or -EPERM (refused, logged), -EBUSY (one still being
 * started), -EINVAL, or why the program couldn't start. */
int vkeys_keyboard_start(int64_t pid, uint32_t how);
/* May c open a WM_FLAG_NO_FOCUS window? Only the genuine keyboard. */
bool vkeys_may_open_no_focus(struct client *c);
void vkeyboard_open(void);              /* the Applications menu's entry   */
void vkeys_window_created(struct window *w);
/* The keyboard layout changed: tell the on-screen keyboard now (K788). */
void vkeys_layout_changed(void);
void vkeys_window_gone(struct window *w);
void vkeys_client_gone(struct client *c);
void vkeys_pointer(const struct input_event *e);
void vkeys_screen_locked(void);
void vkeys_tick(void);
int32_t vkeys_dock_height(void);
bool vkeys_is_dock(const struct window *w);
struct gfx_rect vkeys_dock_rect(struct gfx_rect base);
/* THE MAGNIFIER (magnify.c, lens.c; wm/protocol.h). WM_MAGNIFY from a
 * client (rules checked there); its program ending takes the lens away;
 * Super+Esc takes it away (true if it was on). Each frame:
 * magnify_frame_start before the damaged rectangles are drawn (damages
 * what the lens needs), draw_scene leaves the pointer out while
 * magnify_drawing, and magnify_frame_draw puts the lens and the pointer
 * on the new frame. magnify_state: what is shown, for the self-test. */
struct magnify_state {
    bool     on;
    int32_t  width, height;
    uint32_t zoom_pct;
    struct gfx_rect frame;              /* on the screen now (empty: none)  */
};
void magnify_request(struct client *c, const struct wm_magnify *m);
void magnify_client_gone(struct client *c);
bool magnify_person_off(void);
/* K792: the person's keys while the lens is on - the zoom a step up
 * (dir > 0) or down, the lens dw x dh pixels bigger (or smaller). True
 * when the key was the lens's (it is on), even at a limit. */
bool magnify_person_zoom(int dir);
bool magnify_person_size(int32_t dw, int32_t dh);
bool magnify_active(void);
bool magnify_drawing(void);
void magnify_frame_start(struct gfx_damage *d);
void magnify_frame_draw(struct gfx_surface *s, const struct gfx_damage *d);
void magnify_state(struct magnify_state *out);

/* transfers.c: starts /bin/transferk and hands out its port (wm/protocol.h
 * "TRANSFERS"). transfers_message takes WM_TRANSFER_PORT/CONNECT (true:
 * handled, handle taken); transfers_tick restarts it when it ended. */
bool     transfers_message(int64_t pid, const void *data, size_t size, int handle);
bool     transfers_show_allowed(uint32_t sender_agent, const void *data, size_t size);
uint64_t transfers_tick(void);
/* K1310 step 2, the shell scene's: a job's progress as if transferk had
 * sent it (the panel's list and the job's island), and the last job the
 * person pressed Stop on (0: none). */
struct tx_progress;
void     transfers_scene_progress(const struct tx_progress *p);
uint64_t transfers_scene_stopped(void);
void     transfers_scene_quiet(void);       /* the 1 s look at quiet jobs */
void     transfers_stop(void);
/* The panel's Transfers item (TR3): the port transferk's events come to
 * (-1 none; the main loop waits on it and calls transfers_read when it is
 * readable), how many jobs are active (queued, running, paused, waiting),
 * whether one waits for the person, and the window (to the front if we
 * started it and it is open, else started). */
int      transfers_port(void);
void     transfers_read(void);
uint32_t transfers_active(void);
bool     transfers_waiting(void);
void     transfers_open_window(void);
/* The shell scene only: show `active` jobs (the first waiting for the
 * person if `waiting`); 0 shows none again. */
void     transfers_scene(uint32_t active, bool waiting);

/* SNIP (snip.c; wm/protocol.h). WM_SNIP from Snip starts a capture: after
 * its delay the scene is frozen (compose_scene while snip_freezing, which
 * leaves out the pointer and snip_hides' windows), then while
 * snip_capturing compose draws snip_draw instead of the scene, and
 * snip_pointer / snip_key take all of the input. snip_tick: when the
 * delay ends (and stops it when locked or the root dialog is up).
 * snip_start: Super+Shift+S. snip_state: for the self-test. */
struct snip_state {
    int             phase;              /* 0 idle, 1 waiting, 2 choosing    */
    uint32_t        mode;
    int64_t         owner_pid;
    struct gfx_rect sel, bar;
};
void     snip_request(struct client *c, const struct wm_snip *m);
void     snip_client_gone(struct client *c);
void     snip_screen_locked(void);
uint64_t snip_tick(void);
bool     snip_capturing(void);
bool     snip_freezing(void);
bool     snip_hides(const struct window *w);
bool     snip_pointer(const struct input_event *e);
bool     snip_key(const struct input_event *e);
void     snip_draw(struct gfx_surface *s);
void     snip_start(void);
void     snip_state(struct snip_state *out);
/* The work area without the dock (what it may take half of), and a
 * refit of every window to the work area as it is now. */
struct gfx_rect layout_base_work(void);
void layout_refresh(void);

/* WM_PORTAL_* from any sender: true if it was one (handle then used or
 * closed here), false if it is some other message. */
bool portal_message(int64_t pid, const void *data, size_t size, int handle);
/* Is pid a portal this desktop started (its windows get the mark)? */
bool portal_is_portal(int64_t pid);
/* A portal's first window: put it over the window it was asked for. */
void portal_place(int64_t pid, struct gfx_rect *frame);
/* The root dialog (TK5c): its window while up (else NULL); is pid its
 * portal; and the guard that keeps it on top, focused and with no full
 * screen under it (K484; after every batch of messages). */
struct window *portal_root_window(void);
bool portal_root_is(int64_t pid);
void portal_root_guard(void);
/* Portals that ended (every REAP_MS). */
void portal_reap(void);
/* A root dialog's finish the portal couldn't take yet (its queue full):
 * retried from the main loop, never slept on. Returns ms until the next
 * try (UINT64_MAX: none queued). */
uint64_t portal_tick(void);
/* Agents' questions to the person (TK5b): show new ones, close ended
 * ones; every REAP_MS. */
void portal_agents(void);
/* Programs asking to record (docs/AUDIO.md) or for the camera (docs/
 * CAMERA.md): show new questions in `portalk mic ID` / `portalk camera
 * ID`, close ended ones; every REAP_MS. */
void portal_mic(void);
void portal_camera(void);
/* Ctrl+Alt+Pause (K434): a notice when the kernel has paused every
 * agent (AGENT_STOP_KEY's count moved); every REAP_MS. */
void portal_stop_key(void);

/* Ctrl+Space (summon.c): show Search, or start it (search_prefs.h). True
 * if the key was the shortcut and was used. */
bool summon_key(const struct input_event *e);

/* Locking (lock.c): the kernel locks the session and covers the desktop
 * with the secure screen (login --secure). 0 or -errno (also shown). */
int  lock_screen(void);
bool lock_requested(void);     /* we locked; the cover hasn't gone yet */
bool lock_possible(void);      /* false: the kernel said we may not    */
void lock_look_send(void);     /* the curtain's look to the kernel (K580) */
void lock_exposed(void);       /* INPUT_EVENT_EXPOSE: the cover is gone */
void lock_unlocked(void);      /* main.c: WM_LOCK waits GATES_LOCK_GAP_MS after it */

/* Small white glyphs shared by the panel's pop-overs and the launcher's
 * toolbar (quick.c, panel.c): a magnifier, a padlock, the power sign,
 * each centred on (cx, cy), about 18 pixels across. */
void draw_magnifier(struct gfx_surface *s, float cx, float cy, uint32_t color);
void draw_padlock(struct gfx_surface *s, float cx, float cy, uint32_t color);
void draw_power_glyph(struct gfx_surface *s, float cx, float cy, uint32_t color);

/* -------------------------------------------------------- shelllook.c -- */

/* The shell's colours, from the person's theme (light, dark, any later
 * one) and accent: the panel, the drop-downs, the title bars. */
struct shell_look {
    bool     dark;                      /* the theme is a dark one          */
    bool     high_contrast;             /* TK9: "High contrast black": solid
                                           faces, no glass, no soft tints    */
    uint32_t text, text_2, text_3;      /* body, secondary, faint text      */
    uint32_t ink;                       /* the text colour, opaque: tints    */
    uint32_t accent, accent_hover, on_accent, link;
    uint32_t flyout, flyout_edge, flyout_shadow, separator;
    uint32_t knob, knob_shadow, slider_track, field, field_border;
    uint32_t good, warning, danger, button_danger, button_danger_pressed;
    uint32_t panel, panel_edge, panel_pill;
    uint32_t title_bar, title_bar_away, window_edge, window_edge_away;
    uint32_t window_shadow, window_shadow_away, toolbar_line;
    uint32_t disabled, hover;           /* TK9: faded text; a solid hover face */
    uint32_t pressed, selected;         /* TK9: the pressed face; a chosen
                                           day's (ROW_SELECTED, ON_ACCENT ink) */
    /* K1310: the notification islands (notify.c, micpill.c) */
    uint32_t island, island_edge, privacy_edge, button_danger_hover;
    int32_t  radius_island;             /* their corners (size.radius-island) */
    uint32_t motion_long;               /* ms a slide takes; 0: reduce motion */
};
extern struct shell_look look;
/* Read the colours again (at start, and when desktop.choices change). */
void shell_look_refresh(void);
/* The text colour at this alpha (0-255): a hover, a faint line - white
 * on a dark theme, dark on a light one. In high contrast nothing is
 * see-through: a faint tint (below 0x60) is the solid hover face, a
 * stronger one (dim text, a mark) the text colour. */
uint32_t shell_tint(uint32_t alpha);
/* A faint dividing line at this alpha; in high contrast the theme's
 * solid separator. */
uint32_t shell_line(uint32_t alpha);
/* A track (a slider's, a switch that is off) at this alpha; in high
 * contrast the theme's slider track (3:1 on black). */
uint32_t shell_track(uint32_t alpha);
/* TK9: a button's or a day's state, each with its own face in high
 * contrast (where a faint tint per state would all be one solid colour):
 * at rest no face (an edge where it is a button), under the pointer the
 * hover face, held the pressed face, chosen the selection with
 * ON_ACCENT ink (shell_state_ink). Elsewhere the text colour at `alpha`,
 * as before. */
enum shell_state { SHELL_REST, SHELL_HOVER, SHELL_PRESSED, SHELL_SELECTED };
/* The state of something under the pointer (hot) and held (down). */
enum shell_state shell_state_of(bool hot, bool down);
/* The face in state st (0 - none - at rest in high contrast). */
uint32_t shell_state_face(enum shell_state st, uint32_t alpha);
/* Text or a mark on that face: ON_ACCENT on a chosen face in high
 * contrast, else `ink`. */
uint32_t shell_state_ink(enum shell_state st, uint32_t ink);
/* The face filled; in high contrast at rest an `edged` button gets a
 * 1-point edge instead, so it still reads as a button. */
void shell_round_state(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                       enum shell_state st, uint32_t alpha, bool edged);
void shell_circle_state(struct gfx_surface *s, float cx, float cy, float radius,
                        enum shell_state st, uint32_t alpha, bool edged);

/* ------------------------------------------------------------- ui.c -- */

/* A rounded rectangle with a vertical gradient. */
void fill_round_gradient(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                         uint32_t top, uint32_t bottom);
/* Dark glass, like the taskbar: see-through, lighter at the top. */
void draw_dark_glass(struct gfx_surface *s, struct gfx_rect r, int32_t radius);
/* The highlight under the mouse on glass (white, faint). */
void draw_glass_hover(struct gfx_surface *s, struct gfx_rect r, bool pressed);
/* A small chevron, pointing up or down (the tray's button). */
void draw_chevron(struct gfx_surface *s, float cx, float cy, bool up, uint32_t color);
/* The light-blue selection of lists and menus. */
void draw_selection(struct gfx_surface *s, struct gfx_rect r);
/* A classic push button (Windows 7 style: light gradient, rounded). */
void draw_button(struct gfx_surface *s, struct gfx_rect r, const char *label, bool hover,
                 bool pressed, bool is_default);
/* Text with a soft light halo, readable on glass (title bars). */
void draw_text_glow(struct gfx_surface *s, const struct gfx_font *font, struct gfx_rect r,
                    const char *text, enum gfx_align align, uint32_t color);
/* The Pantheon look: a dark, rounded flyout (launcher, lists) and the
 * faint pill under the pointer. */
#define FLAT_TEXT           (look.text)
#define FLAT_TEXT_DIM       (look.text_2)
#define FLAT_ACCENT         (look.dark ? gfx_mix(look.accent, gfx_rgb(0xFF, 0xFF, 0xFF), 90) \
                                       : look.link)
void draw_flyout(struct gfx_surface *s, struct gfx_rect r, int32_t radius);
void draw_flat_hover(struct gfx_surface *s, struct gfx_rect r, int32_t radius, bool pressed);
/* A drop shadow for pop-ups. */
void draw_popup_shadow(struct gfx_surface *s, struct gfx_rect r, int32_t radius);

/* A one-line text box. */
#define TEXT_MAX 128
struct text_box {
    char   text[TEXT_MAX];
    size_t length;                      /* bytes                           */
    size_t cursor;                      /* byte offset                     */
};
void text_box_clear(struct text_box *t);
/* `desktop --selftest dialogs` (dialogs.c): the dialogs' checks and
 * pictures; the number that failed. */
int dialogs_selftest(void);
/* The dialogs' time (dialogs.c): the caret, the keys lost. The ms until
 * it wants to be called again. */
uint64_t dialogs_tick(void);
/* The person's choices changed (desktop.choices): the open dialogs take
 * the new theme, accent and text (their size stays until reopened). */
void dialogs_choices_changed(void);
/* Edit with a key press. True if the text or cursor changed. Ctrl+V
 * pastes the clipboard's first line, Ctrl+C copies the whole text,
 * Ctrl+X cuts it (the box has no selection). */
bool text_box_key(struct text_box *t, const struct input_event *e);
/* Draw it in r (white box, border, text, cursor if `focused`). */
void text_box_draw(struct gfx_surface *s, struct gfx_rect r, const struct text_box *t,
                   const char *placeholder, bool focused);

/* Case-insensitive "does `text` contain `word`" (ASCII letters only). */
bool text_contains(const char *text, const char *word);

#endif
