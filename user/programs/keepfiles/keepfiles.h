/*
 * keepfiles.h - "Keep your files on this stick?", on Kovalen UI (TK7)
 *
 * Kovalen keeps nothing between restarts while the homes are in memory.
 * This window offers the cure: an encrypted space (`homes setup`) in a new
 * partition after the boot partitions of the stick Kovalen started from
 * (`disk create`), sized by a slider that starts at all the free space.
 * The kernel does all of it (abi/disk.h, DISK_KEEP_*; session/keepfiles.h)
 * and picks the stick itself: this program names no disk. It asks for
 * root's password, follows the setup, shows the recovery key once, and
 * says what happens next.
 *
 *   main.c      the command line, the kernel's calls, the window
 *   ui.c        the view and the update: the screens and what each does
 *   selftest.c  every screen drawn headless from made-up facts (golden
 *               pictures), and the window driven as a person and as an
 *               agent would, against a made-up kernel
 *
 * FOR THE PERSON ONLY (docs/AGENTS.md, TOOLKIT.md section 9). Setting up a
 * disk and root's password are never an agent's: the whole window is
 * KUI_PERSON_ONLY (kui refuses every agent action in it), the update
 * takes nothing that doesn't come from the person (or, for its own
 * timer, from the program), the password box is kui's system password
 * box (never in the meaning tree, never typed by an agent, wiped by kui),
 * and the recovery key is drawn by a painter, so it is on the screen and
 * nowhere an agent reads. The program's own copies of both are wiped as
 * soon as they are used, and when the window goes. State is never copied
 * for undo (state_size 0), so no copy of the password is made that way.
 */
#ifndef KEEPFILES_H
#define KEEPFILES_H

#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "kui/kui.h"

#define KF_WINDOW_W   560             /* points; the window does not resize */
#define KF_WINDOW_H   460
#define KF_MIB        2048ull         /* sectors                            */
#define KF_POLL_MS    250             /* the setup followed this often      */
#define KF_PASSWORD_MAX 128           /* the kernel's request holds 131     */

/* The kernel's four calls (abi/disk.h). A self-test gives made-up ones,
 * so no test ever asks the kernel to set up a disk. */
struct kf_backend {
    int (*info)(struct disk_keep_info *out, bool at_login);
    int (*choose)(uint32_t choice);
    int (*start)(struct disk_keep_request *req);
    int (*status)(struct disk_keep_status *out);
};

enum kf_screen { KF_ASK, KF_PASSWORD, KF_WORKING, KF_KEY, KF_DONE, KF_FAILED, KF_CANT };

/* The window's messages. */
enum {
    KF_MSG_KEYS = 1,                /* keys no control used (Esc)           */
    KF_MSG_CLOSE,                   /* the window's X                       */
    KF_MSG_SET_UP,                  /* "Set up" / "Finish"                  */
    KF_MSG_NOT_NOW,                 /* "Not now" / "Cancel"                 */
    KF_MSG_NEVER,                   /* "Don't ask again"                    */
    KF_MSG_SIZE,                    /* the slider: .value MiB               */
    KF_MSG_PASSWORD,                /* the password box                     */
    KF_MSG_BACK,
    KF_MSG_START,
    KF_MSG_WROTE,                   /* "I wrote it down"                    */
    KF_MSG_FINISHED,                /* "Close" on the last screens          */
    KF_MSG_RETRY,                   /* "Try again"                          */
    KF_MSG_ASK_AGAIN,               /* "Ask at login again"                 */
    KF_MSG_POLL,                    /* our timer: follow the setup          */
};

struct kf_app {
    kui_app *kui;                   /* the running window (NULL before)     */
    const struct kf_backend *be;
    bool login;                     /* --login                              */
    enum kf_screen screen;
    struct disk_keep_info info;
    uint64_t size;                  /* sectors chosen (whole MiB)           */
    char password[KF_PASSWORD_MAX + 4];
    char error[200];                /* what went wrong, in words            */
    char notice[200];               /* why the X didn't close the window    */
    struct disk_keep_status status;
    char key[48];                   /* the recovery key, while shown        */
    uint64_t key_version;           /* its painter's                        */
    int poll_timer;                 /* 0: none                              */
    bool poll_failed;               /* the timer couldn't start: said, and
                                     * the working screen can be closed     */
    bool key_elsewhere;             /* finished, the key handed out to
                                     * another program                      */
};

extern struct kf_app kf;

/* ui.c */
void kf_view(kui_ui *ui, const void *state, void *user);
void kf_update(kui_app *app, void *state, const struct kui_msg *m, void *user);
int  kf_setup(kui_app *app, void *user);
/* The first screen for what the kernel said (and a key waiting). */
void kf_first_screen(void);
void kf_go(enum kf_screen screen);
void kf_wipe(void *p, size_t n);
/* The kernel's strings, ended with a NUL whatever it handed over. */
void kf_end_info(struct disk_keep_info *info);
void kf_end_status(struct disk_keep_status *st);
/* The window's definition (main.c runs it, selftest.c makes it headless). */
struct kui_app_def kf_app_def(void);
/* Elements the self-test presses: a button by its key, the slider, the
 * password box and the recovery key's painter. */
kui_id kf_button_id(const char *key);
kui_id kf_slider_id(void);
kui_id kf_password_id(void);
kui_id kf_key_id(void);
bool kf_has_slider(void);
uint64_t kf_size_step(void);

/* selftest.c */
int kf_selftest(void);

#endif
