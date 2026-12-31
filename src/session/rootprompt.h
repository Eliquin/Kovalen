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
 * was started for this request.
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
};

/* LOGIN_ROOT_RUN after the caller and the request were checked. `ask` is
 * the kernel's copy of the dialog's struct login_root_ask, or NULL if it
 * passed none. 0: root's password was given on the secure screen for
 * exactly this request - start it now (used up). Otherwise the answer:
 * -EINPROGRESS (asked, or still asking), -ECANCELED, -ETIMEDOUT,
 * -ENOKEY, -EPIPE, -EBUSY, -EINVAL, -ESRCH (abi/syscall.h). */
int64_t rootprompt_gate(struct process *me, const struct login_root_ask *ask,
                        const struct rootprompt_job *job);

/* The secure screen's thread (session/secure.c). */
bool rootprompt_wanted(void);           /* WAITING: start a secure screen  */
bool rootprompt_showing(void);          /* SHOWN                           */
void rootprompt_screen_started(int64_t pid);
/* A secure screen ended: a request it showed without an answer is
 * refused (-ECANCELED): Cancel, a crash, a kill. */
void rootprompt_screen_ended(void);
/* Each tick: the deadlines, and whether the dialog, the asking program
 * and the desktop still live. */
void rootprompt_tick(void);
/* End a waiting or shown request with `err` (the session was locked, the
 * rescue console took over, the secure screen couldn't start). */
void rootprompt_refuse(int err, const char *why);
/* The session ended: nothing is kept. */
void rootprompt_logged_out(void);

/* LOGIN_SECURE_ROOT_INFO and LOGIN_SECURE_ROOT_ANSWER (session.c), for
 * the caller `pid`: only the secure screen started for the request. */
int64_t rootprompt_info(int64_t pid, struct login_secure_root *user_out);
int64_t rootprompt_answer(int64_t pid, const char *user_password);

/* The checks on the dialog's ask, kept apart for the tests: 0 or -EINVAL
 * (a wrong version, reserved word, look bit or text size, or a title not
 * ending inside its field). */
int rootprompt_ask_ok(const struct login_root_ask *ask);
/* The title as shown: kept only if it is text the dialog can show as it
 * is (login_root_text_shown_ok: no controls, no bidi or invisible marks),
 * else "". */
void rootprompt_title_shown(const char *title, char out[LOGIN_ROOT_TITLE_MAX]);

/* Tests. */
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
/* The deadline of the request moved to now (the time-out without waiting). */
void rootprompt_test_expire(void);

#endif
