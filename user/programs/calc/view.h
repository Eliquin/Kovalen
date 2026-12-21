/*
 * view.h - the Calculator's window on the toolkit (kui; TOOLKIT.md TK4):
 * its state, its view and its update. main.c runs them in a window,
 * selftest.c without one.
 *
 * THE LOOK is today's (the reference pictures in selftest.c, taken before
 * the move, must come out the same), laid out like the Windows and GNOME
 * calculators:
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
 * panel on the right. Everything follows the window's size: keys grow
 * and shrink, their labels take the size that fits. Below MIN_WIDTH x
 * MIN_HEIGHT nothing gets smaller: the window shows the top-left of it.
 *
 * WHAT THE TOOLKIT DOES that ui.c and main.c used to: the layout (rows,
 * columns and grids that share the room), hit testing, hover and pressed
 * looks, redrawing only what changed, the history's scrolling, the
 * keyboard's focus (Tab now reaches every key), the meaning tree (agents
 * and screen readers see every key and the display). What stays the
 * calculator's: the keys' faces (templates of its own), the display and
 * the few signs the fonts don't have (painters).
 */
#ifndef CALC_VIEW_H
#define CALC_VIEW_H

#include "kovalen.h"
#include "kui/kui.h"
#include "calc.h"

#define MIN_WIDTH          280      /* the layout's smallest size, points */
#define MIN_HEIGHT         420
#define HISTORY_MIN_WIDTH  560      /* history panel from this width on   */
#define FLASH_MS           110      /* a key typed shows its button pressed */

/* Messages (kui_msg.msg). */
enum {
    MSG_KEYS = 1,                   /* typing no element used (keys_msg)   */
    MSG_FLASH_END,                  /* the typed key's flash is over       */
    MSG_CLEAR_HISTORY,
    MSG_CLOSE,                      /* standalone: our own close button    */
    MSG_COPY, MSG_PASTE,
    MSG_KEY = 100,                  /* + enum calc_key: a key's button     */
    MSG_TYPED = 150,                /* + enum calc_key: a key's shortcut   */
    MSG_HISTORY = 200,              /* + index: a history entry, recalled  */
};

/* The app's state: the engine, and what the window adds to it. */
struct calc_app {
    struct calc calc;
    int         flash_key;          /* typed: shown pressed; -1 none       */
    int         flash_timer;        /* its timer's id, or 0                */
    uint32_t    history_generation; /* "=" scrolls the history to the top:
                                       a new generation is a new list     */
    bool        standalone;         /* no desktop: our own close button    */
};

void calc_app_init(struct calc_app *a, bool standalone);
/* Make the calculator's key looks (templates) in ui: once, before the
 * first view. 0 or kui_template_add's error. */
int  calc_templates(kui_ui *ui);
void calc_view(kui_ui *ui, const void *state, void *user);
void calc_update(kui_app *app, void *state, const struct kui_msg *m, void *user);

#endif
