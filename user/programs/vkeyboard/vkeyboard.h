/*
 * vkeyboard.h - the Virtual Keyboard's state, messages and the parts its
 * files share (main.c starts it, view.c is its window on the toolkit,
 * paint.c draws its keys, selftest.c tests it; vk_board.c is the pure
 * part: boards, geometry, labels, what clicks send).
 */
#ifndef VKEYBOARD_H
#define VKEYBOARD_H

#include "kovalen.h"
#include "kui/kui.h"
#include "settings.h"
#include "vk_board.h"

/* The messages of the window's elements and timers. */
enum {
    MSG_NONE = 0,
    MSG_NUMPAD,             /* the Number pad button                         */
    MSG_STICKY,             /* Sticky keys                                   */
    MSG_DOCK,               /* Dock / Float                                  */
    MSG_OPTIONS,            /* Options: the options page, or back            */
    MSG_CLOSE,              /* the docked keyboard's Close, the window's X   */
    MSG_DWELL_ON,           /* Options: hover to type                        */
    MSG_DWELL_MS,           /* Options: how long to hover                    */
    MSG_REPEAT_ON,          /* Options: held keys repeat                     */
    MSG_TARGET,             /* the desktop: where keys go (KUI_WHAT_KEY_TARGET) */
    MSG_DWELL_TICK,         /* hover-to-type's clock                         */
    MSG_REPEAT_TICK,        /* key repeat's clock                            */
    MSG_LAYOUT_TICK,        /* look at the person's layout now and then      */
    MSG_SIZE,               /* the keys' room changed (KUI_WHAT_SIZE)        */
    MSG_STATUS,             /* the status line (a name and a tooltip only)   */
    MSG_DWELL_AGAIN,        /* "Hover to type?": the person turns it back on */
    MSG_GRIP,               /* the grip and the gaps: a drag moves the window (K786) */
    MSG_DOCK_EDGE,          /* the docked keyboard's top edge: a drag sizes it (K786) */
    MSG_KEY_BASE = 1000,    /* key i of the board: MSG_KEY_BASE + i          */
};

/* Hover to type: how long (Options), and the clock's step. */
#define VK_DWELL_MIN_MS      500
#define VK_DWELL_MAX_MS      3000
#define VK_DWELL_DEFAULT_MS  1000
#define VK_DWELL_STEP_MS     50
/* The layout is looked at this often as well: the desktop tells the keyboard
 * at once of a layout it switches (K788); this catches any other change. */
#define VK_LAYOUT_LOOK_MS    2000
/* The floating window: a key's pitch at 100% (points), the room round the
 * keys and the strip above them. */
#define VK_PITCH_PT          46
#define VK_PAD_PT            12
#define VK_STRIP_PT          44
/* The docked keyboard's height: this share of the screen, within limits
 * (pixels). */
#define VK_DOCK_SHARE        38
#define VK_DOCK_MIN_PX       240
#define VK_DOCK_MAX_PX       420
/* The docked keyboard's top edge, held to change its height (K786), and
 * the floating one's grip at the strip's left (points). */
#define VK_EDGE_PT           10
#define VK_GRIP_PT           18

/* What a key looks like now (paint.c draws it from this). */
#define VKF_HELD    (1u << 0)       /* a latched modifier (or Fn)             */
#define VKF_LOCKED  (1u << 1)       /* a locked modifier                      */
#define VKF_LIT     (1u << 2)       /* a lock key whose lock is on            */
#define VKF_DIM     (1u << 3)       /* no use now (Fn on, keys off)           */
#define VKF_DOWN    (1u << 4)       /* the pointer holds it                   */
#define VKF_DWELL   (1u << 5)       /* hover-to-type runs on it               */
#define VKF_OFF     (1u << 6)       /* keys are off: drawn quiet              */

struct vk_app;

struct vk_face {
    struct vk_app *app;
    uint16_t index;                 /* in app->board.keys                     */
    uint32_t flags;                 /* VKF_*                                  */
    uint32_t dwell_permille;        /* VKF_DWELL: how far it has run          */
    char     label[16], small[16];
    char     name[64];              /* the meaning tree's: what it is, its state */
    struct kui_painter painter;
};

struct vk_app {
    kui_app *app;                   /* set in setup                           */
    struct settings *prefs;         /* NULL: nothing is kept                  */
    bool headless;                  /* a self-test: no system calls for the layout */
    const char *test_layout;        /* a self-test's "the system's layout now"  */
    uint32_t looks;                 /* look_at_system's calls (a self-test
                                       counts them: one per message)       */
    /* the person's choices (kept in the settings) */
    bool numpad, docked, sticky, dwell_on, repeat_on;
    uint32_t dwell_ms;
    bool dwell_offer;               /* it was on last time: offered, not on   */
    int32_t float_w, float_h;       /* the floating window, points (0: default) */
    int32_t dock_kept_px;           /* the docked height chosen by its edge,
                                       pixels (0: the screen's share)       */
    /* the keys */
    struct vk_board board;
    struct vk_engine engine;
    const struct keymap *map;
    char layout[16];                /* the layout's name ("us")               */
    uint32_t repeat_delay_ms, repeat_rate;
    /* what the desktop said (WM_EV_KEY_TARGET) */
    bool told;
    uint32_t reason;                /* WM_KEYS_ON (0) or why not              */
    uint32_t modifiers;             /* MOD_* the desktop holds (hardware too) */
    char target[64];                /* where keys go                          */
    char reason_text[96];
    int32_t dock_px;                /* the bottom edge kept for us            */
    /* the pointer on the keys */
    int pressed;                    /* key held by the pointer, -1            */
    int hover;                      /* key under the pointer, -1              */
    int dwell_key, dwell_timer;     /* hover to type                          */
    uint32_t dwell_ticks;
    bool dwell_done;                /* typed: wait until the pointer leaves   */
    int repeat_timer;
    bool repeating;                 /* past the delay                         */
    /* the window */
    bool options;                   /* the options page instead of the keys   */
    int32_t room_w, room_h;         /* the keys' room, points (KUI_TELL_SIZE) */
    uint32_t send_failures;         /* kui_key_send refused (queue full)     */
    bool moving;                    /* a drag of the grip or a gap was handed
                                       to the desktop (kui_begin_move)      */
    bool sizing;                    /* the docked edge is held             */
    int32_t size_grab_y;            /* ... where in it, points             */
    int32_t dock_asked_pt;          /* the docked height last asked, points */
    struct kui_painter grip_painter, edge_painter;  /* paint.c             */
    uint64_t version;               /* bumped when the keys' look changed     */
    char status_name[192];
    struct kui_painter status_painter;  /* the status line (paint.c)          */
    struct vk_face faces[VK_KEYS_MAX];
};

/* view.c */
void vk_app_init(struct vk_app *a, struct settings *prefs, bool headless);
/* Read the person's layout (and key repeat) and build the board for it. */
void vk_app_read_layout(struct vk_app *a, const char *layout_name);
void vk_app_rebuild(struct vk_app *a);
void vk_view(kui_ui *ui, const void *state, void *user);
void vk_update(kui_app *app, void *state, const struct kui_msg *m, void *user);
int  vk_setup(kui_app *app, void *user);
void vk_save(struct vk_app *a);
/* The floating window's size for the board (points). */
void vk_float_size(const struct vk_app *a, int32_t *w, int32_t *h);
/* The docked keyboard's height in points, for the screen and scale. */
int32_t vk_dock_points(uint32_t screen_h, uint32_t scale);
/* The same, or the height the person chose with the edge (K786), held
 * to VK_DOCK_MIN_PX .. VK_DOCK_MAX_PX. */
int32_t vk_dock_height(const struct vk_app *a, uint32_t screen_h, uint32_t scale);
/* The edge held at `grab_y` (points from its top) and now at `y`, the
 * frame `frame_h` points high: the height to ask for, in points, within
 * the limits at `scale` (K786). */
int32_t vk_dock_drag(int32_t frame_h, int32_t grab_y, int32_t y, uint32_t scale);

/* paint.c */
void vk_paint_key(void *user, struct gfx_surface *s, struct gfx_rect r,
                  const struct kui_theme *theme, uint32_t scale, uint32_t state);
void vk_paint_status(void *user, struct gfx_surface *s, struct gfx_rect r,
                     const struct kui_theme *theme, uint32_t scale);
/* K786: the floating keyboard's grip (dots) and the docked one's edge (a
 * short bar in its middle), quiet in the theme's third text colour. */
void vk_paint_grip(void *user, struct gfx_surface *s, struct gfx_rect r,
                   const struct kui_theme *theme, uint32_t scale);
void vk_paint_edge(void *user, struct gfx_surface *s, struct gfx_rect r,
                   const struct kui_theme *theme, uint32_t scale);

/* selftest.c */
int vk_selftest(void);

#endif
