/*
 * snip.h - Snip: take a picture of a part of the screen, copy it, save it
 * (the owner's request of 25 December 2026: "a simple snipping tool,
 * similar to what Windows 11 has, nothing fancy"; snip, copy and save
 * only; docs/SNIP.md).
 *
 *   +------------------------------------------------------------------+
 *   | [+ New] [Rectangle|Window|Screen] [No delay|3 s|5 s|10 s]  Copy Save |
 *   |------------------------------------------------------------------|
 *   |                                                                  |
 *   |                   the snip, scaled to fit                        |
 *   |                                                                  |
 *   |------------------------------------------------------------------|
 *   | 700 x 300   Copied to the clipboard   Not saved                  |
 *   +------------------------------------------------------------------+
 *
 * THE PICTURE IS THE DESKTOP'S. Snip never reads the screen: New asks the
 * desktop (kui 1.9 kui_snip, wm/protocol.h "SNIP"), which freezes the
 * screen without Snip's own window, lets the person drag a rectangle,
 * click a window or take the whole screen, and sends only that part. The
 * desktop listens only to this program, started from the desktop and run
 * by the person. Super+Shift+S starts `snip --new` from anywhere.
 *
 * A new snip goes to the clipboard at once (as Windows does), when it
 * fits there (the clipboard holds a BMP of at most 64 MB -
 * CLIPBOARD_ITEM_LIMIT, K795; a bigger snip says so and can still be
 * saved). Save writes a PNG
 * through the system's Save dialog (a safe save: the old file stays
 * whole until the new one is complete).
 *
 * THE PIECES
 *   model.c     the state, the desktop's answers, Copy, the PNG; no window
 *   view.c      the window (kui): view and update
 *   selftest.c  `snip --selftest`, with golden pictures
 *
 * AGENTS. Every control is named; the status line says honestly what the
 * snip is and whether it was copied or saved. New is the person's alone
 * (KUI_PERSON_ONLY, checked again in update): an agent can't make the
 * screen freeze, and the desktop takes nothing without the person's own
 * drag or click anyway. Copy and Save are open to agents (Save still goes
 * through the person's Save dialog).
 *
 * SETTINGS ("snip": /config/snip.conf): [snip] mode, delay - the way and
 * delay last chosen.
 */
#ifndef SNIP_H
#define SNIP_H

#include "kovalen.h"
#include "settings.h"
#include "kui/kui.h"
#include "gfx/gfx.h"

#define SNIP_WIDTH        860       /* the window at the start             */
#define SNIP_HEIGHT       520
#define SNIP_DELAYS       4
#define SNIP_TEXT_MAX     192

extern const uint32_t snip_delays[SNIP_DELAYS];    /* 0, 3, 5, 10 seconds */

enum {
    MSG_NEW = 1,
    MSG_MODE,                       /* + 0..2: the way (KUI_SNIP_*)        */
    MSG_DELAY = MSG_MODE + 3,       /* + 0..3: snip_delays[]               */
    MSG_COPY = MSG_DELAY + SNIP_DELAYS,
    MSG_SAVE,
    MSG_CHOOSER,                    /* the Save dialog's answers           */
    MSG_SNIP,                       /* the desktop's answer (KUI_WHAT_SNIP) */
    MSG_KEYS,                       /* Ctrl+N, Ctrl+C, Ctrl+S              */
    MSG_CHOICES,
    MSG_SUMMON,                     /* Super+Shift+S with Snip running     */
    MSG_WAIT,                       /* audit 17 L3: no answer in time      */
};

/* Audit 17 L3: how long New waits for the desktop's answer past the delay
 * (the person's time to choose): after it `taking` ends with a notice, so
 * a desktop that restarted or never answered can't leave New disabled. A
 * late answer is still taken. */
#define SNIP_ANSWER_WAIT_S 120u

struct snip {
    kui_app           *app;         /* NULL in the self-test's model tests */
    uint32_t           mode;        /* KUI_SNIP_RECTANGLE .. SCREEN        */
    uint32_t           delay;       /* index into snip_delays              */
    bool               taking;      /* asked the desktop; no answer yet    */
    int                wait_timer;  /* MSG_WAIT's timer while taking, or 0 */
    bool               have;        /* `picture` holds a snip              */
    struct gfx_surface picture;     /* our own copy (gfx_surface_alloc)    */
    uint64_t           version;     /* KUI_IMAGE's: grows with each snip   */
    bool               copied;      /* this snip is on the clipboard       */
    bool               saved;       /* ... and was saved                   */
    char               saved_name[64];
    bool               settings_dirty;
    uint32_t           choose_request;
    bool               notice_bad;  /* the notice is a problem             */
    char               notice[SNIP_TEXT_MAX];
};

/* model.c */
void        snip_init(struct snip *s, struct settings *prefs);
int         snip_save_settings(struct snip *s, struct settings *prefs);
void        snip_free(struct snip *s);
void        snip_set_mode(struct snip *s, uint32_t mode);
void        snip_set_delay(struct snip *s, uint32_t index);
int         snip_ask(struct snip *s);
void        snip_answer(struct snip *s, uint32_t result, const uint32_t *pixels, int32_t width,
                        int32_t height, const char *text);
/* The ask never reached the desktop (kui's negative .value, audit 17 L3)
 * or no answer came in time: `taking` ends, the notice says why. */
void        snip_unsent(struct snip *s, int err);
void        snip_timed_out(struct snip *s);
void        snip_copy_notice(struct snip *s, int err);
int         snip_copy(struct snip *s);
int         snip_write_png(const struct snip *s, int handle);
void        snip_status(const struct snip *s, char *out, size_t size);
void        snip_notice(struct snip *s, bool bad, const char *format, ...)
            __attribute__((format(printf, 3, 4)));

/* view.c */
void snip_view(kui_ui *ui, const void *state, void *user);
void snip_update(kui_app *app, void *state, const struct kui_msg *msg, void *user);

/* selftest.c */
int snip_selftest(void);

#endif
