/*
 * session/rootprompt.h - root's password on the kernel's secure screen
 * (audit 15 r3 F1, owner 31 December 2026, K1400; abi/syscall.h "ROOT'S
 * PASSWORD ON THE SECURE SCREEN", docs/TOOLKIT.md section 9).
 *
 * WHY
 * The root dialog used to take root's password in a desktop window. A
 * full-screen program can draw a perfect copy of any desktop window, so
 * nothing the person saw told the real dialog from a fake one, and a fake
 * got root's password. The lock screen moved to the secure screen for the
 * same reason (docs/SERVICES.md section 14). Now the root dialog only
 * prepares the request; the kernel shows it on the secure screen - the
 * desktop and every program hidden, all input to the secure screen - and
 * checks the password there. A password box on the desktop is never the
 * real one, and the secure screen can't be started by a program except
 * through this path (LOGIN_ROOT_RUN from the named root dialog).
 *
 * ONE REQUEST AT A TIME
 * The state here is one request: WAITING (for the secure screen to
 * start), SHOWN (the secure screen shows it), GRANTED (root's password
 * was right: the dialog's next LOGIN_ROOT_RUN with the same request bytes
 * starts the job) or REFUSED (the dialog's next call gets the reason).
 * It is bound to the dialog's pid, the desktop that named it, the asking
 * program and the request's SHA-256; any of them gone or changed ends it.
 * A grant or a refusal not collected within ROOTPROMPT_COLLECT_MS is
 * dropped.
 *
 * Only the person's keys answer: the secure screen is the kernel's own
 * /bin/login --secure (as `nobody`, no agent), and only it may call
 * LOGIN_SECURE_ROOT_INFO and LOGIN_SECURE_ROOT_ANSWER, and only while it
 * was started for this request: each screen is bound to the one request
 * it was started for, by number (K1400 review F4).
 */
#ifndef SESSION_ROOTPROMPT_H
#define SESSION_ROOTPROMPT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "abi/syscall.h"

struct process;

#define ROOTPROMPT_COLLECT_MS 10000u    /* a grant or refusal waits this long */

enum rootprompt_phase {
    ROOTPROMPT_NONE,
    ROOTPROMPT_WAITING,                 /* for the secure screen              */
    ROOTPROMPT_SHOWN,                   /* on the secure screen               */
    ROOTPROMPT_GRANTED,                 /* the right password: collect it     */
    ROOTPROMPT_REFUSED,                 /* collect the reason                 */
};

/* What rootrun.c hands over for a request it has checked (list, rules):
 * its bytes (hashed: the next calls must send the same), the job in
 * words and the button's word. */
struct rootprompt_job {
    const void *request;
    size_t      size;
    const char *what;
    const char *action;
    /* K1401: the job creates an account; its password is typed on the
     * secure screen. On a granted collect it is written here (the
     * kernel's buffer; the caller gives it to the job and wipes it). */
    bool        new_account;
    char       *new_password;
    size_t      new_password_size;
};

/* LOGIN_ROOT_RUN after the caller and the request were checked. `ask` is
 * the kernel's copy of the dialog's struct login_root_ask, or NULL if it
 * passed none. 0: root's password was given on the secure screen for
 * exactly this request - start it now (used up). Otherwise the answer:
 * -EINPROGRESS (asked, or still asking), -ECANCELED, -ETIMEDOUT,
 * -ENOKEY, -EPIPE, -EBUSY, -EINVAL, -ESRCH, -E2BIG (abi/syscall.h). */
int64_t rootprompt_gate(struct process *me, const struct login_root_ask *ask,
                        const struct rootprompt_job *job);

/* The secure screen's thread (session/secure.c). */
/* WAITING: start a secure screen for it; *request its number. */
bool rootprompt_wanted(uint64_t *request);
/* Is the request numbered `request` still on (waiting for its screen, or
 * shown)? A screen started for it ends when not. */
bool rootprompt_showing(uint64_t request);
/* The screen `pid` was started for the request `request`: it shows it
 * (if that request still waits and no screen has it). */
void rootprompt_screen_started(int64_t pid, uint64_t request);
/* A secure screen ended: a request it showed without an answer is
 * refused (-ECANCELED): Cancel, a crash, a kill. */
void rootprompt_screen_ended(void);
/* Each tick: the deadlines, and whether the dialog, the asking program
 * and the desktop still live. */
void rootprompt_tick(void);
/* End a waiting or shown request with `err` (the session was locked, the
 * rescue console took over, the secure screen couldn't start); a grant
 * not yet collected is dropped the same way. */
void rootprompt_refuse(int err, const char *why);
/* The secure screen `pid` presented a frame (proc/syscall_display.c): the
 * request it shows is on the display from now (Ctrl+Alt+Del arms
 * LOGIN_SECURE_ROOT_ARM_MS after the first one). */
void rootprompt_presented(int64_t pid);
/* Ctrl+Alt+Del from the kernel's keyboard path (secure.c's handler): the
 * request on the screen may take root's password now, if the screen has
 * shown it on the display for LOGIN_SECURE_ROOT_ARM_MS (K1400 review F1,
 * review 2 N2: from its first frame, rootprompt_presented). */
void rootprompt_attention(void);
/* The session ended: nothing is kept. */
void rootprompt_logged_out(void);

/* LOGIN_SECURE_ROOT_INFO and LOGIN_SECURE_ROOT_ANSWER (session.c), for
 * the caller `pid`: only the secure screen started for the request. */
int64_t rootprompt_info(int64_t pid, struct login_secure_root *user_out);
int64_t rootprompt_answer(int64_t pid, const char *user_password, uint64_t request);
/* The same with a new account's password, twice (`user_new`, a program's
 * address; NULL for any other request): K1401. */
int64_t rootprompt_answer_new(int64_t pid, const struct login_root_new_password *user_new,
                              const char *user_password, uint64_t request);
/* The rules for it: 0, -EINVAL (unended, not the same twice), -ERANGE. */
int rootprompt_new_password_ok(const struct login_root_new_password *n);

/* The checks on the dialog's ask, kept apart for the tests: 0 or -EINVAL
 * (a wrong version, reserved word, look bit or text size, or a title not
 * ending inside its field). */
int rootprompt_ask_ok(const struct login_root_ask *ask);
/* The title as shown: kept only if it is text the dialog can show as it
 * is (login_root_text_shown_ok: no controls, no bidi or invisible marks),
 * else "". */
void rootprompt_title_shown(const char *title, char out[LOGIN_ROOT_TITLE_MAX]);

/* Who asks, as the secure screen shows it: the live program `pid` of the
 * person `person_uid` (else -ESRCH) - a system program's name, any
 * other's whole path, through rootprompt_shown_or_escaped (-E2BIG if
 * that doesn't fit); an agent's program marked with the agent's name. */
int rootprompt_describe_asker(int64_t pid, uint32_t person_uid, struct login_secure_root *out);
/* `in` as shown: as it is if login_root_text_shown_ok passes and it has
 * no backslash, else bytes outside printable ASCII as \xNN and '\' as
 * \\. False if it doesn't fit in `size` (never cut). */
bool rootprompt_shown_or_escaped(const char *in, char *out, size_t size);
/* At most LOGIN_SECURE_ROOT_WHAT_ROWS rows of LOGIN_SECURE_ROOT_ROW_BYTES? */
bool rootprompt_job_shows_whole(const char *what);

/* Tests only: not in a release kernel (K1400 review F9, rootprompt.c). */
enum rootprompt_phase rootprompt_test_phase(void);
/* Pretend `pid` is the dialog's request, asked by `asker`, as if
 * rootprompt_gate had begun it (no process needed); the job's hash from
 * `request`. */
void rootprompt_test_begin(int64_t dialog, int64_t desktop, int64_t asker,
                           const struct rootprompt_job *job);
/* What the gate would answer the dialog `pid` for `job` now, without
 * starting anything (0: granted, used up). */
int64_t rootprompt_test_collect(int64_t dialog, const struct rootprompt_job *job);
/* As rootprompt_answer's decision after the password check: `verdict` is
 * account_check_password's result for root. */
int64_t rootprompt_test_verdict(int verdict);
void rootprompt_test_reset(void);
/* As rootprompt_test_begin, but WAITING for a secure screen (as the gate
 * leaves it); the request's number. */
/* As rootprompt_test_verdict, with a new account's password kept. */
int64_t rootprompt_test_verdict_new(int verdict, const char *fresh);
/* rootprompt_answer_new with both strings in kernel memory (the tests'). */
int64_t rootprompt_test_answer_new(int64_t pid, const struct login_root_new_password *fresh,
                                   const char *password, uint64_t request);
/* Mark the test request as one that creates an account. */
/* Has Ctrl+Alt+Del opened the request's password field? */
/* Nothing of a new account's password is kept in the prompt's state. */
bool rootprompt_test_fresh_empty(void);
/* How many times root's password was handed to accountk from a secure
 * screen's answer (accountk's back-off is off in the tests). */
uint64_t rootprompt_test_root_checks(void);
bool rootprompt_test_attended(void);
uint64_t rootprompt_test_wait(int64_t dialog, int64_t desktop, int64_t asker,
                              const struct rootprompt_job *job);
/* The deadline of the request moved to now (the time-out without waiting). */
void rootprompt_test_expire(void);

#endif
