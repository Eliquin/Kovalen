/*
 * magnifier.h - Magnifier: a lens that follows the pointer and shows what
 * is under it larger (the owner's request of 25 December 2026: "a simple
 * magnifier app ... a rectangle to magnify the area under the mouse ...
 * a minimalistic app design ... lens height and width and zoom level ...
 * an on and off button ... the outline thin and coloured as the system's
 * accent"; docs/MAGNIFIER.md).
 *
 *   +----------------------------------+
 *   |  Magnifier is on          ( o)   |
 *   |  ------------------------------  |
 *   |  Width                   400 px  |
 *   |  =======o---------------------   |
 *   |  Height                  250 px  |
 *   |  =========o-------------------   |
 *   |  Zoom                        4x  |
 *   |  ================o------------   |
 *   |  Zoom from 1x to 32x. Super+Esc  |
 *   |  turns it off.                   |
 *   +----------------------------------+
 *
 * THE LENS IS THE DESKTOP'S. The app never sees the screen: it tells the
 * desktop on or off, the view's size and the zoom (kui 1.9 kui_magnify,
 * wm/protocol.h "THE MAGNIFIER"), and the desktop draws the lens from the
 * picture it composes, with a 2 px outline in the person's accent colour
 * and the zoom at its corner. The desktop listens only to this program,
 * started from the desktop and run by the person.
 *
 * THE PIECES
 *   model.c     the state, the zoom steps, the settings, the desktop's
 *               answers; no window (selftest.c drives it directly)
 *   view.c      the window (kui): view and update
 *   selftest.c  `magnifier --selftest`, with golden pictures
 *
 * AGENTS. Every control is named with its value in words ("Zoom, 4x"),
 * and the first line says honestly whether the lens is shown, or why not.
 * Turning the lens on is the person's alone (KUI_PERSON_ONLY); off and
 * the sizes are open to agents too. Super+Esc always takes the lens away.
 *
 * SETTINGS ("magnifier": /config/magnifier.conf in the person's home):
 *   [lens] width, height (pixels), zoom (percent: 100 = 1x)
 * kept 1.5 s after the last change and when the window closes (audit 17
 * L15: a killed Magnifier loses nothing). The lens comes on when the app
 * starts (it is what the person opened it for) and goes when it ends.
 */
#ifndef MAGNIFIER_H
#define MAGNIFIER_H

#include "kovalen.h"
#include "settings.h"
#include "kui/kui.h"
#include "magnifier_zoom.h"

#define MAG_WIDTH           340         /* the window's contents, points   */
#define MAG_HEIGHT          320
#define MAG_DEFAULT_W       400         /* the lens's view, pixels         */
#define MAG_DEFAULT_H       250
#define MAG_DEFAULT_ZOOM    400         /* 4x                              */
#define MAG_SIZE_STEP       10          /* the sliders' step, pixels       */
#define MAG_NOTICE_MAX      120

enum {
    MSG_SWITCH = 1,         /* the on/off switch                           */
    MSG_WIDTH,              /* the sliders: the new value                  */
    MSG_HEIGHT,
    MSG_ZOOM,               /* .value: a zoom step's index                 */
    MSG_LENS,               /* the desktop's answer (KUI_WHAT_MAGNIFIER)   */
    MSG_KEYS,
    MSG_CHOICES,
    MSG_CLOSE,
    MSG_SAVE,               /* audit 17 L15: the sizes kept, a moment after
                               they changed (not only when the window
                               closes: a killed Magnifier kept nothing)    */
};

#define MAG_SAVE_DELAY_MS   1500        /* after the last change           */

/* The zoom steps (percent; magnifier_zoom.h, the desktop's too). */
extern const uint32_t mag_zoom_steps[MAG_ZOOM_STEPS];

struct mag {
    kui_app *app;
    bool     want_on;               /* what the person asked for         */
    bool     shown;                 /* the desktop shows the lens        */
    bool     answered;              /* the desktop has answered at all   */
    int32_t  width, height;         /* the view, pixels                  */
    uint32_t zoom_pct;
    char     notice[MAG_NOTICE_MAX];/* a refusal or a change, in words   */
    bool     dirty;                 /* sizes to save                     */
    bool     save_failed;           /* the last save failed: no new try
                                       until the sizes change again (audit
                                       17 review L-2, K1695)             */
    struct settings *prefs;         /* where they are kept (NULL: nowhere)*/
    int      save_timer;            /* the pending save's timer, or 0     */
};

/* The state from the settings (NULL: the defaults), each value held to
 * the protocol's range and the zoom to the nearest step. */
void mag_init(struct mag *m, struct settings *prefs);
/* The sizes and zoom into prefs and saved (0, or the save's error). */
int  mag_save(struct mag *m, struct settings *prefs);
/* mag_save to m->prefs; a failure is said in the notice (audit 17 L15). */
void mag_keep(struct mag *m);
/* The zoom step nearest to zoom_pct (its index). */
int  mag_zoom_index(uint32_t zoom_pct);
/* "4x", "1.5x", "1.25x" (out >= 8 bytes). */
void mag_zoom_words(uint32_t zoom_pct, char *out, size_t size);
/* The first line: "Magnifier is on" / "Magnifier is off" / "Turning on...". */
const char *mag_title(const struct mag *m);
/* The person's (or an agent's) changes: each asks the desktop again. */
void mag_set_on(struct mag *m, bool on);
void mag_set_width(struct mag *m, int64_t width);
void mag_set_height(struct mag *m, int64_t height);
void mag_set_zoom_index(struct mag *m, int64_t index);
/* Ask the desktop for the lens as the state says (kui_magnify). */
void mag_ask(struct mag *m);
/* The desktop's answer (wm_magnifier_info's fields). */
void mag_answer(struct mag *m, bool on, uint32_t reason, const char *text);
/* The person changed the lens with their keys (K792: Super+Plus, Super+
 * Alt+arrows; the desktop's WM_MAG_PERSON_KEYS): the sliders take the
 * lens as it is now, kept for next time; nothing is asked again. */
void mag_person_keys(struct mag *m, bool on, int32_t width, int32_t height, uint32_t zoom_pct);

void mag_view(kui_ui *ui, const void *state, void *user);
void mag_update(kui_app *app, void *state, const struct kui_msg *msg, void *user);

int mag_selftest(void);

#endif
