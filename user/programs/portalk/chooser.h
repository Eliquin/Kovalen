/*
 * chooser.h - the system file chooser's model and view (portalk; TK5a).
 *
 * The chooser knows nothing about the window protocol: main.c starts it
 * for one request and answers. So the whole of it - walking folders, the
 * type filter, the name a Save gets, asking before replacing - runs
 * headless in `portalk --selftest`.
 *
 * Opening the chosen thing is the caller's (chooser.accept): Open opens
 * the file for reading, Save starts the safe save, Folder opens the
 * folder. A failure stays in the chooser with its reason, so the person
 * can choose again instead of the program hearing a bare error.
 */
#ifndef PORTALK_CHOOSER_H
#define PORTALK_CHOOSER_H

#include "kovalen.h"
#include "kui/kui.h"
#include "fileops/fileops.h"
#include "wm/protocol.h"
#include "look/look.h"

enum {
    MSG_PLACE = 1,          /* a place in the sidebar (.value its index)    */
    MSG_CRUMB,              /* a crumb of the path (.value its index)        */
    MSG_EDIT_PATH,          /* Ctrl+L or the room after the crumbs           */
    MSG_PATH,               /* the typed path's box                          */
    MSG_UP,
    MSG_PICK,               /* the list                                      */
    MSG_NAME,               /* Save: the name's box                          */
    MSG_ALL,                /* "Show all files"                              */
    MSG_OK,
    MSG_CANCEL,             /* also the window's X and Esc                   */
    MSG_REPLACE_YES,
    MSG_REPLACE_NO,         /* also the dialog's Esc                         */
    MSG_KEYS,
    MSG_INFO_CLOSE,
    MSG_FOCUS,              /* once, after the first frame (main.c)          */
    MSG_SHOWN,              /* the window in front of the person or not (K1442) */
    MSG_ARM,                /* the timer: CHOOSER_ARM_MS after it showed      */
};

/*
 * THE ARMING DELAY (K1442, audit 16 R2-5; as the root dialog's, K486). A
 * chooser comes up while the person may still be typing in the program
 * that asked: an Enter meant for that program must not land on a just-
 * opened Save and create the suggested file. So nothing that ends the
 * chooser with a choice - OK, Enter in the name or path box, a double-
 * click or Enter on a file, "Replace" - counts until CHOOSER_ARM_MS after
 * the window is really in front of the person (kui's shown_msg), and the
 * delay starts over whenever it leaves the front before that. Typing a
 * name, walking folders and Cancel work at once: they choose nothing.
 * And only the person's own input counts for those (KUI_SOURCE_PERSON):
 * no program message and no agent action chooses a file for them, nor
 * types the name or path (docs/AI.md 3.1: the person decides what is
 * opened or written). No timer: never armed - fails closed (Cancel still
 * works).
 */
#define CHOOSER_ARM_MS      500

#define CHOOSER_PLACES      8
#define CHOOSER_TYPES       8       /* extensions in a filter                */
#define CHOOSER_TYPE_MAX    16

struct chooser_place {
    char name[24];
    char path[FILE_PATH_MAX];
};

struct chooser {
    uint8_t  mode;                          /* WM_CHOOSE_*                    */
    char     who[WM_TITLE_MAX];             /* for whom (the asking window)  */
    char     types[CHOOSER_TYPES][CHOOSER_TYPE_MAX];
    int      type_count;
    bool     show_all;                      /* ignore the filter              */

    char     folder[FILE_PATH_MAX];         /* where we are                   */
    struct listing full;                    /* its contents                   */
    struct listing shown;                   /* filtered, sorted (a view)      */
    bool     have_shown;
    int      chosen;                        /* in `shown`, or -1              */
    struct chooser_place places[CHOOSER_PLACES];
    int      place_count;

    char     name[FILE_NAME_MAX];           /* Save: the name's box           */
    bool     typing_path;
    char     typed_path[FILE_PATH_MAX];

    bool     asking_replace;                /* "Replace NAME?" is open        */
    char     result[FILE_PATH_MAX];         /* what was chosen                */
    char     info[200];                     /* a problem to show, or ""       */
    uint32_t generation;                    /* dialogs' keys                  */
    uint32_t focus_tries;                   /* MSG_FOCUS before a frame       */
    bool     armed;                         /* K1442: choices count now       */
    int      arm_timer;                     /* the running delay's timer, 0   */

    /* Open (or start saving) `path`; 0, or a negative error that keeps
     * the chooser open with the reason shown. */
    int    (*accept)(struct chooser *c, const char *path);
    void    *user;
};

/* Ready a chooser: `types` "txt md" (or ""), `name` Save's suggested
 * name (or ""), `start` an absolute folder (or "" for home). Places are
 * found under home. Never fails: a start that can't be read falls back
 * to home, then "/". */
void chooser_init(struct chooser *c, uint8_t mode, const char *who, const char *types,
                  const char *name, const char *start);
void chooser_free(struct chooser *c);
/* Go to `folder` (absolute): 0, or the error (the chooser stays where it
 * was, with the reason in info). */
int  chooser_go(struct chooser *c, const char *folder);
/* What OK does now (the person's choice, as the buttons would). 1: done
 * (result set; the caller quits), 0: still choosing. */
int  chooser_ok(struct chooser *c);
/* Does `name` pass the type filter? (Folders always do.) */
bool chooser_type_matches(const struct chooser *c, const char *name);

/* The keys to Save's name box, or else the list: 0, or -ENOENT before
 * the first frame. */
int  chooser_focus(kui_ui *ui, const struct chooser *c);
kui_id chooser_place_id(int i);
void chooser_view(kui_ui *ui, const void *state, void *user);
void chooser_update(kui_app *app, void *state, const struct kui_msg *m, void *user);
/* K1442: whether `m` may act now (THE ARMING DELAY, above). */
bool chooser_may(const struct chooser *c, const struct kui_msg *m);
/* The window's title for a mode ("Open", "Save As", "Choose a Folder"). */
const char *chooser_title(uint8_t mode);

#endif
