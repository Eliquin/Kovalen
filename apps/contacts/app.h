/*
 * app.h - Contacts' window (TK8b): its state, its messages and the parts
 * main.c, the self-test and the build machine's test share.
 *
 * The window is the usual kui program: contacts_view describes it from
 * the state, contacts_update changes the state for each message. Two
 * pieces of work run off the UI thread as kui tasks: reading the file
 * when the window opens (a person with thousands of contacts must not
 * wait for a frozen window), and each save (file_save_atomic syncs the
 * disk). The file is read once: a file Contacts can't read is shown as
 * such and never saved over, so the person's data is never lost to a
 * program that didn't understand it.
 *
 * Agents (docs/AGENTS.md, TOOLKIT.md "Agents in a window"): an agent may
 * find, choose, add and change a contact, and the status bar says when
 * one did. Deleting is the person's alone (KUI_PERSON_ONLY): an agent's
 * press on Delete is refused by the toolkit with words that say why.
 */
#ifndef CONTACTS_APP_H
#define CONTACTS_APP_H

#include "kui/kui.h"
#include "contacts.h"

enum {
    MSG_FIND = 1, MSG_CHOOSE, MSG_NEW, MSG_EDIT, MSG_DELETE, MSG_LOADED, MSG_SAVED, MSG_CLOSE,
    MSG_DLG, MSG_DLG_NAME, MSG_DLG_PHONE, MSG_DLG_EMAIL, MSG_DLG_SAVE, MSG_DLG_CANCEL,
    MSG_DLG_DELETE, MSG_DLG_CLOSE_ANYWAY,
};

enum contacts_phase { PHASE_LOADING, PHASE_READY, PHASE_BROKEN };
enum contacts_dialog { DLG_NONE, DLG_EDIT, DLG_DELETE, DLG_UNSAVED };

#define CONTACTS_QUERY_MAX 64
#define CONTACTS_PATH_MAX  256

/* A piece of work for a task: given at kui_task_start, the worker's alone
 * until its message comes back (kui.h "TASKS"). */
struct contacts_job {
    char            path[CONTACTS_PATH_MAX];
    struct contacts result;             /* load: what was read                */
    uint32_t        bad_line;           /* load: the line that broke a rule   */
    char           *data;               /* save: the file's bytes (malloc'd)  */
    size_t          length;
};

struct contacts_app {
    char            path[CONTACTS_PATH_MAX];   /* the file                    */
    uint32_t        phase;              /* enum contacts_phase                */
    char            broken[384];        /* PHASE_BROKEN: why, for the person  */
    struct contacts list;               /* everyone, in order of name         */
    uint32_t       *shown;              /* indexes into list matching query   */
    uint32_t        shown_count;
    char            query[CONTACTS_QUERY_MAX + 1];
    int32_t         chosen;             /* index into list, -1 none           */
    int32_t         chosen_row;         /* its place in shown, -1 not shown   */

    uint32_t        dialog;             /* enum contacts_dialog               */
    uint32_t        generation;         /* a new key for each dialog opened   */
    int32_t         editing;            /* DLG_EDIT: the index, -1 a new one  */
    struct contact  draft;
    char            problem[96];        /* why the draft can't be kept        */

    char            status[128];        /* the status bar's words, "" count   */
    bool            status_bad;
    struct contacts_job load, save;
    bool            saving;             /* a save task is running             */
    bool            save_again;         /* changed while it ran               */
    bool            save_failed;        /* the last save failed               */
    bool            quit_after_save;    /* closed while a save ran            */
};

/* Ready a state for path (no file read yet: the setup starts that). */
void contacts_app_init(struct contacts_app *a, const char *path);
/* Free what the state holds (after kui_app_destroy: no task is running). */
void contacts_app_free(struct contacts_app *a);

void contacts_view(kui_ui *ui, const void *state, void *user);
void contacts_update(kui_app *app, void *state, const struct kui_msg *m, void *user);
/* kui_app_def.setup: starts reading the file (user: the state). */
int  contacts_setup(kui_app *app, void *user);
/* The whole definition for a window on a (title, size, messages). */
struct kui_app_def contacts_def(struct contacts_app *a);

/* The file (store.c): read whole (0 and a malloc'd buffer; -ENOENT none,
 * -E2BIG over CONTACTS_FILE_MAX, -EIO, -ENOMEM), and saved safely (the
 * old file stays whole until the new one is on the disk). */
int contacts_store_read(const char *path, char **data, size_t *length);
int contacts_store_save(const char *path, const void *data, size_t length);

/* The self-test (selftest.c): the model, then the window headless. `light`
 * the system's light theme; `picture` checks a drawn frame against its
 * reference hash (golden_check on Kovalen) and returns 0 if it matched.
 * `folder` a folder it may write its test file in. The failures. */
typedef int (*contacts_picture_fn)(const char *name, const struct gfx_surface *s,
                                   uint64_t expected);
int contacts_selftest(const struct kui_theme *light, contacts_picture_fn picture,
                      const char *folder);

#endif
