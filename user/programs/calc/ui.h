/*
 * ui.h - the calculator's window: layout, drawing and hit testing.
 *
 * main.c owns the event loop and turns keys and clicks into engine key
 * presses; ui.c decides where everything goes and paints it. They share
 * one `struct app` (there is one window, so one global: `app`).
 *
 * THE LOOK (the desktop's dark, flat Pantheon look - see look/look.h -
 * laid out like the Windows and GNOME calculators)
 *
 *     Standard                              [x]  <- close: standalone only
 *    +--------------------------------------+
 *    |                           5 + √(9)    |   <- expression line
 *    |                                  3    |   <- the display: a dark box
 *    +--------------------------------------+
 *     MC   MR   M+   M-   MS                     <- memory row: flat text keys
 *     ( % )( CE )( C )( ⌫ )                      <- the key grid: 6 x 4, round-
 *     (1/x)( x² )(√x )( ÷ )                         cornered flat keys; digits a
 *     ( 7 )( 8 )( 9 )( × )                          shade lighter than operators
 *     ...
 *     (+/-)( 0 )( . )( = )                       <- "=" in the accent colour
 *
 * and, when the window is wide enough (HISTORY_MIN_WIDTH), a history
 * panel on the right. Everything is placed from the window size on every
 * resize: buttons grow and shrink with the window, the fonts pick the
 * size that fits. Below MIN_WIDTH x MIN_HEIGHT nothing gets smaller - the
 * layout keeps its minimum size and the window shows the top-left of it
 * (the desktop has no way for a program to set a minimum window size).
 */
#ifndef CALC_UI_H
#define CALC_UI_H

#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "wm/wm.h"
#include "look/look.h"
#include "calc.h"

#define MIN_WIDTH          280      /* the layout's smallest size        */
#define MIN_HEIGHT         420
#define HISTORY_MIN_WIDTH  560      /* history panel from this width on  */
#define GRID_ROWS          6
#define GRID_COLUMNS       4
#define MEMORY_BUTTONS     5
#define BUTTON_COUNT       (GRID_ROWS * GRID_COLUMNS + MEMORY_BUTTONS)

/* What the pointer can be on. */
enum target_kind {
    TARGET_NONE,
    TARGET_BUTTON,                  /* index: buttons[]                    */
    TARGET_HISTORY,                 /* index: history entry (0 = newest)   */
    TARGET_HISTORY_CLEAR,           /* the "clear history" (bin) button     */
    TARGET_CLOSE,                   /* the close button (standalone only)  */
};

struct target {
    enum target_kind kind;
    int              index;
};

enum button_style {
    STYLE_DIGIT,                    /* digits, point, +/-: the lightest    */
    STYLE_FUNCTION,                 /* operators and functions             */
    STYLE_EQUALS,                   /* accent colour                        */
    STYLE_MEMORY,                   /* flat text buttons                    */
};

struct button {
    enum calc_key     key;
    const char       *label;        /* UTF-8; "√x" and "⌫" are drawn       */
    enum button_style style;
    struct gfx_rect   rect;
};

struct app {
    struct wm_window   *window;
    struct calc         calc;

    /* Layout (layout() fills it in from the window size). */
    int32_t             width, height;      /* the layout's size (>= MIN)  */
    struct button       buttons[BUTTON_COUNT];
    struct gfx_rect     header, expression, display, history_panel;
    struct gfx_rect     history_list, history_clear, close;
    bool                history_shown;
    int32_t             history_item_height;
    int32_t             history_scroll;     /* pixels scrolled down       */

    /* Pointer and keyboard feedback. */
    struct target       hover;
    struct target       pressed;            /* left button went down here  */
    int                 flash_button;       /* keyboard press: -1 or index */
    uint64_t            flash_until;        /* uptime_ms                    */
    bool                focused, visible;
    bool                standalone;         /* no desktop: draw our own close */
};

extern struct app app;

/* Place everything for the current window size. */
void layout(void);
/* The same for a given size (the self-test's reference pictures draw at a
 * fixed size, without a window). */
void layout_for(int32_t width, int32_t height);

/* Paint the part of the window inside `area` (everything outside it is
 * left alone): the whole window, or just a button whose hover state
 * changed. */
void paint(struct gfx_rect area);
/* The same into any surface laid out by layout_for (the self-test's). */
void paint_into(struct gfx_surface *s, struct gfx_rect area);

/* What is at (x, y) in the window. */
struct target hit_test(int32_t x, int32_t y);

/* The rectangle a target occupies (empty for TARGET_NONE). */
struct gfx_rect target_rect(struct target t);

/* The index in buttons[] of the button for `key`, or -1. */
int button_for_key(enum calc_key key);

/* Scroll the history panel by `pixels` (clamped). True if it moved. */
bool scroll_history(int32_t pixels);

static inline bool same_target(struct target a, struct target b)
{
    return a.kind == b.kind && (a.kind == TARGET_NONE || a.index == b.index);
}

#endif
