/*
 * rootask.h - the system's root dialog (TK5c; wm/protocol.h "ROOT WORK",
 * docs/TOOLKIT.md section 9).
 *
 * A program asked the desktop for one of the system's root jobs (install
 * or remove an app, create or delete an account, a program as root); the
 * desktop starts `portalk root ...` for it, as the person, and this
 * window says who asks for what. ROOT'S PASSWORD IS NOT TYPED HERE
 * (audit 15 r3 F1, owner 31 December 2026, K1400): any full-screen
 * program could draw a perfect copy of this window. Once the window is
 * armed (a new account: once its password is typed twice and OK pressed)
 * the dialog hands the request to the kernel, which shows it on its
 * SECURE SCREEN - the one Ctrl+Alt+Del uses: the desktop and every
 * program hidden, all input to it - with who asks (the kernel's own name
 * for the program, the title it gave, an agent's mark) and what for, and
 * takes root's password there (abi/syscall.h "ROOT'S PASSWORD ON THE
 * SECURE SCREEN", session/rootprompt.c). Meanwhile the dialog is in phase
 * SECURE and asks the kernel again every ROOTASK_POLL_MS. The kernel
 * starts the job as root only for this program started by the desktop
 * (LOGIN_ROOT_RUN, session/rootrun.c); the job's last line of output is
 * shown, and the program hears only "done", "cancelled" or "failed".
 * Wrong passwords are said, and waited out, on the secure screen: this
 * program never sees one. A refusal there (Cancel, Esc) is Cancel here.
 *
 * While the window is up the desktop keeps it on top and focused, ends
 * full screen, and ignores presses outside it (desktop/portal.c, K484).
 * Only the person's own input counts here (KUI_SOURCE_PERSON): no program
 * or agent presses OK. Nothing happens for ROOTASK_ARM_MS after it is
 * really in front of the person - its first frame on the screen, shown
 * and the active window (kui_app_def.shown_msg, K486), however slow the
 * machine - so the person sees which window asked before the screen
 * changes, and typing meant for another window never lands in a new
 * account's password field. Arming is once.
 *
 * AN INSTALL (K487): the dialog reads the package itself, as the person,
 * whole into memory (apppackage.h, kapp_image_load), and shows the app's
 * name, title and version from those bytes; the request it makes carries
 * the app's name and the bytes' SHA-256 (--expect=, --sha256=), and
 * `settings --install-app` and the installer, as root, refuse any other
 * package. A package that can't be read or would be refused is said so,
 * and only Close is left.
 *
 * A PROGRAM AS ROOT (K539, Task Manager's "Create this task with
 * administrative privileges"): the argument is the command line, its
 * program a full path. The dialog reads it as the Task Manager did
 * (startup_parse_command) and shows the exact program and every
 * argument before anything is asked; a program that is not the boot image's
 * own /bin/NAME, or is the session's or a service's own
 * (login_root_program_ok, the kernel's rule), is refused there and then,
 * the rule named, Close only (-EPERM to the program). The kernel checks
 * the text again and the opened file too, and starts it detached: the
 * dialog says it started (its pid) and closes on the person's word; it
 * waits for nothing.
 *
 * Like the other portal windows, the model knows nothing about the
 * kernel call or the window protocol: the job goes through
 * rootask.start/poll, so `portalk --selftest` runs it headless.
 */
#ifndef PORTALK_ROOTASK_H
#define PORTALK_ROOTASK_H

#include "kovalen.h"
#include "security.h"
#include "appconf.h"
#include "startup.h"
#include "kui/kui.h"
#include "wm/protocol.h"

enum {
    ROOT_MSG_OK = 1,
    ROOT_MSG_CANCEL,        /* also the window's X and Esc                   */
    ROOT_MSG_FRESH,         /* create: the new account's password            */
    ROOT_MSG_AGAIN,         /* ... again                                     */
    ROOT_MSG_POLL,          /* the timer: has the secure screen answered (phase
                               SECURE), has the job printed or ended?        */
    ROOT_MSG_FOCUS,         /* the timer: the keys to the first field        */
    ROOT_MSG_CLOSE,         /* after the job: close                          */
    ROOT_MSG_ARM,           /* the timer: ROOTASK_ARM_MS after it showed      */
    ROOT_MSG_KEYS,          /* keys no element took (kui_app_def.keys_msg):
                               Esc is Cancel, or Close when done            */
    ROOT_MSG_SHOWN,         /* kui: the window is in front (1) or not (0)    */
};

#define ROOTASK_WIDTH      520      /* the window, in points                 */
#define ROOTASK_HEIGHT     280
#define ROOTASK_NEW_EXTRA  120      /* create: the two new-password fields    */
#define ROOTASK_POLL_MS    100
#define ROOTASK_ARM_MS     800      /* nothing can be typed in before this   */
#define ROOTASK_SECRET     129      /* ACCOUNT_PASSWORD_MAX + 1               */
#define ROOTASK_FRESH_MAX  71       /* create: what `settings --create-account`
                                       takes (its FIELD_MAX - 1, settingsapp.h) */
#define ROOTASK_OUTPUT     1024     /* what the job printed, the end kept     */
/* The job in words. The longest is a program as root (K539): the line is
 * under FILE_PATH_MAX bytes, and each of its STARTUP_ARGS_MAX arguments
 * adds at most 15 (`\nArgument N: "..."`), the program 13 + 15 - well
 * under this; a text that still didn't fit would be refused, never cut. */
#define ROOTASK_WHAT       (FILE_PATH_MAX * 2)
/* A program as root shows at most this many lines (wrapped as the dialog
 * draws them, at the usual text size): a longer one is refused, so the
 * person always sees the whole command before anything is asked. */
#define ROOTASK_WHAT_LINES 12
#define ROOTASK_WHAT_W     448      /* the job's text: 520 - 2 * 24 - 2 * 12  */

/* ASKING: the window shows the job (a new account: its password fields);
 * SECURE: the kernel's secure screen asks for root's password (K1400);
 * WORKING: the job runs as root; DONE: its answer, Close only. */
enum rootask_phase { ROOTASK_ASKING, ROOTASK_SECURE, ROOTASK_WORKING, ROOTASK_DONE };

/* What the window says about root's password (K1400). */
#define ROOTASK_SECURE_NOTE                                                         \
    "Root's password is asked for on Kovalen's secure screen: the screen changes " \
    "and only Kovalen draws there. A password box in a window is never the real one."

struct rootask {
    uint8_t  action;                    /* WM_ROOT_*                        */
    uint8_t  option;                    /* WM_ROOT_OPTION_DELETE or 0       */
    char     who[160];                  /* who asks ("Settings (settings)") */
    char     argument[FILE_PATH_MAX];   /* the file or the name             */
    char     what[ROOTASK_WHAT];        /* the job in plain words           */
    const char *ok_label;               /* "Install", "Remove", ...         */
    /* An install (K487): the app read from the package, and its SHA-256
     * as 64 hex digits; both go into the request. */
    char     app_name[APPCONF_NAME_MAX + 1];
    char     sha256[65];
    /* A program as root (K539): the command line as read, and the pid it
     * got (main.c's start sets it). */
    struct startup_entry run;
    int64_t  started_pid;
    /* K1400: the asking program and its window's title as the desktop
     * named them (the kernel checks the pid and shows its own name for
     * it), and the person's look, read from kui when the request starts:
     * the secure screen shows it in the same theme and text size. */
    struct login_root_ask ask;
    bool     auto_started;              /* the secure screen was asked once */
    char     fresh[ROOTASK_SECRET];     /* create: the new account's        */
    char     again[ROOTASK_SECRET];
    enum rootask_phase phase;
    int      status;                    /* the answer: 0, -ECANCELED, -EIO  */
    char     info[240];                 /* the last problem or the result   */
    enum kui_color_token info_color;
    char     output[ROOTASK_OUTPUT];    /* the job's output (its end)       */
    size_t   output_length;
    bool     armed;                     /* ROOT_MSG_ARM came: typing allowed */
    int      arm_timer;                 /* its id while counting, else 0    */
    int      focus_tries;
    int      poll_timer;                /* its id while working, else 0     */
    /* The job (main.c's, or the selftest's). start: hand the request and
     * r->ask to the kernel; called again every ROOTASK_POLL_MS while the
     * secure screen asks, with the same request -> 0 started,
     * -EINPROGRESS still asking, or the kernel's answer (-ECANCELED
     * refused there, -ETIMEDOUT, -ENOKEY root has its built-in password,
     * -EBUSY, -EPERM ...; abi/syscall.h). After any answer but
     * -EINPROGRESS the next call is a new request. poll:
     * append what it printed (rootask_output) -> 0 running, 1 ended with
     * *exit_code, or an error (it can't be followed any more). */
    int  (*start)(struct rootask *r);
    int  (*poll)(struct rootask *r, int *exit_code);
    /* A command line refused up front (phase DONE, -EPERM, before any
     * question): told to the kernel for the security log (K539). Called
     * once, when the window is first shown - the desktop has named this
     * portalk as the root dialog to the kernel by then (it does so right
     * after starting it, before it handles any window of ours; K488).
     * Called earlier, the kernel could refuse it as "not the portalk
     * named for the dialog" and the refusal would be lost. May be NULL. */
    void (*refused)(struct rootask *r);
    bool refusal_told;
    void *job;
};

/* The refusal not told yet (the window never showed): tell it now. */
void rootask_tell_refusal(struct rootask *r);

/* Ready the dialog. False for arguments the desktop never sends. */
bool rootask_init(struct rootask *r, uint32_t action, uint32_t option, const char *who,
                  const char *argument);
/* K1400: the asking program's pid and window title, as the desktop sent
 * them (shown on the secure screen; the kernel checks the pid). False for
 * a pid that is no pid or a title too long - the desktop never sends one. */
bool rootask_asker(struct rootask *r, const char *pid, const char *title);
/* K539: read r->argument as a command line into r->run and describe it,
 * or refuse it (rootask_init does this for WM_ROOT_RUN_PROGRAM). */
void rootask_read_command(struct rootask *r);
/* The job's line's height in the window (a long one wraps whole; at
 * least the 60 points a long path always had). */
int32_t rootask_what_height(const struct rootask *r);
/* An install: the package the dialog read (rootask_package) - its app.conf
 * and SHA-256 (hex) are shown and asked for - or why it can't be
 * installed (rootask_package_refused: said, Close only, -EIO). */
void rootask_package(struct rootask *r, const struct appconf *conf, const char *sha256_hex);
void rootask_package_refused(struct rootask *r, const char *why);
/* The job printed `length` bytes: kept, the oldest dropped past
 * ROOTASK_OUTPUT. */
void rootask_output(struct rootask *r, const char *bytes, size_t length);
/* The job's last non-empty line of output ("" if none) into out. */
void rootask_last_line(const struct rootask *r, char *out, size_t size);
/* Wipe the new account's password (the only one the dialog holds). */
void rootask_wipe(struct rootask *r);
/* The keys to the first field (a timer, after the first frame; a new
 * account's password - the only fields there are): 0, or -ENOENT before
 * there is one or for another job. */
int  rootask_focus(kui_ui *ui, const struct rootask *r);
void rootask_view(kui_ui *ui, const void *state, void *user);
void rootask_update(kui_app *app, void *state, const struct kui_msg *m, void *user);

#endif
