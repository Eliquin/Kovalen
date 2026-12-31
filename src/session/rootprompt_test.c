/*
 * rootprompt_test.c - root's password on the secure screen, the kernel's
 * side (K1400; session/rootprompt.c, rootrun.c):
 *   - the dialog's ask is checked (version, look, text size, the title
 *     ending inside its field, a pid), and a title is shown only when the
 *     kernel's rule for shown text passes;
 *   - the job the secure screen shows is the kernel's own words for the
 *     request (never the dialog's), and a password in a request is the
 *     old way, refused;
 *   - the request's state: asking until an answer; a wrong password keeps
 *     it asking; the right one grants exactly one job, for the same bytes
 *     and the same dialog; changed bytes end it; Cancel, -ENOKEY, the
 *     deadline, the asking program ending and the dialog ending each end
 *     it; a second dialog meets -EBUSY;
 *   - only the secure screen may read the request or answer it.
 * The secure screen itself, drawn over a real desktop with the person
 * typing, is desktop_rootdialog_test.c's. The state tests hold the secure
 * screen's thread still (session_secure_test_pause): once an earlier test
 * has started it, its tick would otherwise judge the test's request too
 * (nobody logged in: forgotten) while the test looks.
 */
#include "test/ktest.h"
#include "session/rootprompt.h"
#include "session/rootrun.h"
#include "session/secure.h"
#include "session/session.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "abi/syscall.h"
#include "abi/security.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "lib/errno.h"
#include "lib/string.h"

static struct login_root_ask good_ask(void)
{
    struct login_root_ask a;
    memset(&a, 0, sizeof a);
    a.version = LOGIN_ROOT_ASK_VERSION;
    a.look = LOGIN_ROOT_LOOK_LIGHT;
    a.asker = 42;
    a.text_size = 125;
    strlcpy(a.title, "Settings", sizeof a.title);
    return a;
}

KTEST(root_prompt_checks_the_dialogs_ask)
{
    struct login_root_ask a = good_ask();
    KCHECK_EQ(rootprompt_ask_ok(&a), 0);
    KCHECK_EQ(rootprompt_ask_ok(NULL), -EINVAL);
    a.version = 2;
    KCHECK_EQ(rootprompt_ask_ok(&a), -EINVAL);
    a = good_ask();
    a.reserved = 1;
    KCHECK_EQ(rootprompt_ask_ok(&a), -EINVAL);
    a = good_ask();
    a.look = LOGIN_ROOT_LOOK_ALL + 1;
    KCHECK_EQ(rootprompt_ask_ok(&a), -EINVAL);
    a = good_ask();
    a.look = LOGIN_ROOT_LOOK_ALL;
    KCHECK_EQ(rootprompt_ask_ok(&a), 0);
    a.text_size = 175;
    KCHECK_EQ(rootprompt_ask_ok(&a), -EINVAL);
    a = good_ask();
    a.asker = 0;
    KCHECK_EQ(rootprompt_ask_ok(&a), -EINVAL);
    a.asker = -3;
    KCHECK_EQ(rootprompt_ask_ok(&a), -EINVAL);
    a = good_ask();
    memset(a.title, 'x', sizeof a.title);           /* no end inside */
    KCHECK_EQ(rootprompt_ask_ok(&a), -EINVAL);

    /* The title: shown as it is, or not at all - never cut, never with
     * a character that hides text or turns it around. */
    char out[LOGIN_ROOT_TITLE_MAX];
    rootprompt_title_shown("Notes", out);
    KCHECK_EQ(strcmp(out, "Notes"), 0);
    rootprompt_title_shown("caf\xC3\xA9", out);
    KCHECK_EQ(strcmp(out, "caf\xC3\xA9"), 0);
    rootprompt_title_shown("Settings\nSystem", out);
    KCHECK_EQ(out[0], '\0');
    rootprompt_title_shown("a\xE2\x80\xAE" "b", out);    /* right-to-left override */
    KCHECK_EQ(out[0], '\0');
    rootprompt_title_shown("a\xE2\x80\x8B" "b", out);    /* zero-width space */
    KCHECK_EQ(out[0], '\0');
    rootprompt_title_shown("a\xC0\xAF", out);            /* overlong */
    KCHECK_EQ(out[0], '\0');
    rootprompt_title_shown(NULL, out);
    KCHECK_EQ(out[0], '\0');
}

KTEST(root_prompt_shows_the_kernels_words_for_the_job)
{
    char what[LOGIN_SECURE_ROOT_WHAT_MAX];
    const char *action = NULL;
    const char *install[] = { "settings", "--install-app", "/home/sam/hello.kapp", "--no-window",
                              "--expect=hello-window", "--sha256=00" };
    KCHECK_EQ(rootrun_describe_list(install, 6, what, sizeof what, &action), 0);
    KCHECK_EQ(strcmp(what, "Install the app \"hello-window\"\nfrom /home/sam/hello.kapp"), 0);
    KCHECK_EQ(strcmp(action, "Install"), 0);
    const char *remove[] = { "settings", "--uninstall-app", "paint", "--delete-data" };
    KCHECK_EQ(rootrun_describe_list(remove, 4, what, sizeof what, &action), 0);
    KCHECK_EQ(strcmp(what, "Remove the app \"paint\", and delete its data"), 0);
    KCHECK_EQ(strcmp(action, "Remove"), 0);
    KCHECK_EQ(rootrun_describe_list(remove, 3, what, sizeof what, &action), 0);
    KCHECK_EQ(strcmp(what, "Remove the app \"paint\" (its data is kept)"), 0);
    const char *create[] = { "settings", "--create-account", "sam" };
    KCHECK_EQ(rootrun_describe_list(create, 3, what, sizeof what, &action), 0);
    KCHECK_EQ(strcmp(what, "Create the account \"sam\""), 0);
    KCHECK_EQ(strcmp(action, "Create"), 0);
    const char *del[] = { "settings", "--delete-account", "sam", "--delete-home" };
    KCHECK_EQ(rootrun_describe_list(del, 4, what, sizeof what, &action), 0);
    KCHECK_EQ(strcmp(what, "Delete the account \"sam\", and its home folder"), 0);
    KCHECK_EQ(strcmp(action, "Delete"), 0);
    const char *other[] = { "settings", "--set-password", "root" };
    KCHECK_EQ(rootrun_describe_list(other, 3, what, sizeof what, &action), -EINVAL);
    KCHECK_EQ(rootrun_describe_list(create, 2, what, sizeof what, &action), -EINVAL);
    KCHECK_EQ(rootrun_describe_list(create, 3, what, 8, &action), -E2BIG);  /* never cut */

    static struct login_root_run2 r;
    memset(&r, 0, sizeof r);
    strlcpy(r.program, "/bin/taskmgr", sizeof r.program);
    KCHECK_EQ(rootrun_describe_program(&r, what, sizeof what), 0);
    KCHECK_EQ(strcmp(what, "Run as root: /bin/taskmgr (no arguments)"), 0);
    strlcpy(r.args[0], "--page", sizeof r.args[0]);
    strlcpy(r.args[1], " x ", sizeof r.args[1]);
    r.argc = 2;
    KCHECK_EQ(rootrun_describe_program(&r, what, sizeof what), 0);
    KCHECK_EQ(strcmp(what, "Run as root: /bin/taskmgr\nArgument 1: \"--page\"\n"
                           "Argument 2: \" x \""), 0);
    KCHECK_EQ(rootrun_describe_program(&r, what, 30), -E2BIG);

    /* Root's password in a request: the old way, refused (K1400). */
    char empty[129] = "";
    KCHECK_EQ(rootrun_password_refused(empty, sizeof empty), 0);
    char typed[129] = "toor";
    KCHECK_EQ(rootrun_password_refused(typed, sizeof typed), -EPERM);
    char unended[4];
    memset(unended, 'p', sizeof unended);
    KCHECK_EQ(rootrun_password_refused(unended, sizeof unended), -EPERM);
}

/* A live program of the person ("spin"), held; NULL on failure. */
static struct process *live(void)
{
    const char *argv[] = { "spin", "sleep" };
    struct cred person = { 1000, 1000, 0 };
    struct process *p = NULL;
    if (process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_HOLD, &person, &p) < 0)
        return NULL;
    return p;
}

static void end_live(struct process *p)
{
    if (p == NULL)
        return;
    process_kill(p);
    int code = 0;
    process_wait(p, &code, false, timer_deadline_ms(5000));
    process_release(p);
    process_put(p);
}

static bool ended(struct process *p)
{
    for (int i = 0; i < 250 && !process_has_ended(p); i++)
        thread_sleep_ms(20);
    return process_has_ended(p);
}

struct request {
    char bytes[64];
};

/* The thread held still and the state forgotten (start), or forgotten
 * and the thread let go (end). */
static void hold_thread(void)
{
    session_secure_test_pause(true);
    rootprompt_test_reset();
}

static void let_thread_go(void)
{
    rootprompt_test_reset();
    session_secure_test_pause(false);
}

static struct rootprompt_job job_of(const struct request *r)
{
    struct rootprompt_job j = { r, sizeof *r, "Remove the app \"paint\" (its data is kept)",
                                "Remove" };
    return j;
}

/* The state machine through its test doors (no screen, no password
 * check: `verdict` is what the account service would have said). */
static void grants_once_body(struct ktest_context *ktest_ctx, int64_t dialog, int64_t desktop,
                             int64_t asker)
{
    struct request req, other;
    memset(&req, 0, sizeof req);
    strlcpy(req.bytes, "uninstall paint", sizeof req.bytes);
    other = req;
    other.bytes[0] = 'U';
    struct rootprompt_job job = job_of(&req), changed = job_of(&other);

    /* Asking: the dialog hears "in progress" until the answer. */
    rootprompt_test_begin(dialog, desktop, asker, &job);
    KCHECK_EQ(rootprompt_test_phase(), ROOTPROMPT_SHOWN);
    KCHECK_EQ(rootprompt_test_collect(dialog, &job), -EINPROGRESS);
    KCHECK_EQ(rootprompt_test_collect(dialog + 1, &job), -ENOENT);  /* not another's */
    /* A wrong password: refused, and the request goes on asking. */
    KCHECK_EQ(rootprompt_test_verdict(-EACCES), -EACCES);
    KCHECK_EQ(rootprompt_test_phase(), ROOTPROMPT_SHOWN);
    KCHECK_EQ(rootprompt_test_collect(dialog, &job), -EINPROGRESS);
    /* The waits after wrong tries are said on the screen; still asking. */
    KCHECK_EQ(rootprompt_test_verdict(-EAGAIN), -EAGAIN);
    KCHECK_EQ(rootprompt_test_phase(), ROOTPROMPT_SHOWN);
    /* The right one: granted - one job, for these bytes, then forgotten. */
    KCHECK_EQ(rootprompt_test_verdict(0), 0);
    KCHECK_EQ(rootprompt_test_phase(), ROOTPROMPT_GRANTED);
    KCHECK_EQ(rootprompt_test_collect(dialog, &job), 0);
    KCHECK_EQ(rootprompt_test_phase(), ROOTPROMPT_NONE);
    KCHECK_EQ(rootprompt_test_collect(dialog, &job), -ENOENT);      /* used up */
    /* A late answer to it changes nothing. */
    KCHECK_EQ(rootprompt_test_verdict(0), -ENOENT);
    KCHECK_EQ(rootprompt_test_phase(), ROOTPROMPT_NONE);

    /* Granted, then other bytes: what was allowed is not what would run.
     * Ended, never started. */
    rootprompt_test_begin(dialog, desktop, asker, &job);
    KCHECK_EQ(rootprompt_test_verdict(0), 0);
    KCHECK_EQ(rootprompt_test_collect(dialog, &changed), -EINVAL);
    KCHECK_EQ(rootprompt_test_phase(), ROOTPROMPT_NONE);
    KCHECK_EQ(rootprompt_test_collect(dialog, &job), -ENOENT);

    /* Cancel (or Esc, or the screen ending): -ECANCELED for the dialog. */
    rootprompt_test_begin(dialog, desktop, asker, &job);
    rootprompt_refuse(-ECANCELED, "the person refused (test)");
    KCHECK_EQ(rootprompt_test_phase(), ROOTPROMPT_REFUSED);
    KCHECK_EQ(rootprompt_test_verdict(0), -ENOENT);                 /* too late */
    KCHECK_EQ(rootprompt_test_collect(dialog, &job), -ECANCELED);
    KCHECK_EQ(rootprompt_test_phase(), ROOTPROMPT_NONE);
    rootprompt_test_begin(dialog, desktop, asker, &job);
    rootprompt_screen_ended();
    KCHECK_EQ(rootprompt_test_collect(dialog, &job), -ECANCELED);

    /* Root has only its built-in password: ended, said as such. */
    rootprompt_test_begin(dialog, desktop, asker, &job);
    KCHECK_EQ(rootprompt_test_verdict(-ENOKEY), -ENOKEY);
    KCHECK_EQ(rootprompt_test_collect(dialog, &job), -ENOKEY);

    /* Not answered in time (the secure screen's thread's tick). */
    rootprompt_test_begin(dialog, desktop, asker, &job);
    rootprompt_test_expire();
    rootprompt_tick();
    KCHECK_EQ(rootprompt_test_collect(dialog, &job), -ETIMEDOUT);

    /* The desktop that named the dialog is gone: -EPIPE. */
    rootprompt_test_begin(dialog, desktop + 1000000, asker, &job);
    rootprompt_tick();
    KCHECK_EQ(rootprompt_test_collect(dialog, &job), -EPIPE);

    /* A granted answer nobody collects is dropped after a while. */
    rootprompt_test_begin(dialog, desktop, asker, &job);
    KCHECK_EQ(rootprompt_test_verdict(0), 0);
    rootprompt_test_expire();
    rootprompt_tick();
    KCHECK_EQ(rootprompt_test_phase(), ROOTPROMPT_NONE);
    KCHECK_EQ(rootprompt_test_collect(dialog, &job), -ENOENT);

    /* Logging out forgets it. */
    rootprompt_test_begin(dialog, desktop, asker, &job);
    rootprompt_logged_out();
    KCHECK_EQ(rootprompt_test_phase(), ROOTPROMPT_NONE);
}

KTEST(root_prompt_grants_one_job_for_the_same_bytes)
{
    struct process *dialog = live(), *asker = live();
    hold_thread();
    int64_t desktop = session_desktop_pid();
    if (dialog != NULL && asker != NULL)
        grants_once_body(ktest_ctx, process_pid(dialog), desktop, process_pid(asker));
    let_thread_go();
    end_live(dialog);
    end_live(asker);
    KCHECK(dialog != NULL && asker != NULL);
}

KTEST(root_prompt_ends_when_the_asker_or_the_dialog_ends)
{
    struct process *dialog = live(), *asker = live();
    hold_thread();
    int64_t desktop = session_desktop_pid();
    struct request req;
    memset(&req, 0, sizeof req);
    struct rootprompt_job job = job_of(&req);
    bool asker_gone = false, dialog_gone = false;
    int64_t after_asker = 1, phase_after_dialog = -1;
    if (dialog != NULL && asker != NULL) {
        /* The program that asked ends: nothing to do it for. */
        rootprompt_test_begin(process_pid(dialog), desktop, process_pid(asker), &job);
        process_kill(asker);
        asker_gone = ended(asker);
        rootprompt_tick();
        after_asker = rootprompt_test_collect(process_pid(dialog), &job);
        /* The dialog ends: dropped (nobody to answer). */
        struct process *asker2 = live();
        rootprompt_test_begin(process_pid(dialog), desktop,
                              asker2 != NULL ? process_pid(asker2) : 1, &job);
        process_kill(dialog);
        dialog_gone = ended(dialog);
        rootprompt_tick();
        phase_after_dialog = rootprompt_test_phase();
        end_live(asker2);
    }
    let_thread_go();
    end_live(dialog);
    end_live(asker);
    KCHECK(dialog != NULL && asker != NULL);
    KCHECK(asker_gone && dialog_gone);
    KCHECK_EQ(after_asker, -ECANCELED);
    KCHECK_EQ(phase_after_dialog, ROOTPROMPT_NONE);
}

KTEST(root_prompt_is_one_request_at_a_time)
{
    struct process *dialog = live(), *second = live(), *asker = live();
    hold_thread();
    struct request req;
    memset(&req, 0, sizeof req);
    struct rootprompt_job job = job_of(&req);
    struct login_root_ask a = good_ask();
    int64_t busy = 1;
    if (dialog != NULL && second != NULL && asker != NULL) {
        a.asker = process_pid(asker);
        rootprompt_test_begin(process_pid(dialog), session_desktop_pid(), process_pid(asker),
                              &job);
        /* Another dialog's request while this one is on the screen. */
        busy = rootprompt_gate(second, &a, &job);
    }
    let_thread_go();
    end_live(dialog);
    end_live(second);
    end_live(asker);
    KCHECK(dialog != NULL && second != NULL && asker != NULL);
    KCHECK_EQ(busy, -EBUSY);
}

/* Only the secure screen reads the request or answers it - and only the
 * one showing it. A program (here: this test, as no screen; a live
 * program's pid) gets -EPERM before anything else is looked at. */
KTEST(root_prompt_answers_only_the_secure_screen)
{
    struct process *p = live();
    hold_thread();
    struct request req;
    memset(&req, 0, sizeof req);
    struct rootprompt_job job = job_of(&req);
    int64_t info = 1, answer = 1, cancel = 1, phase = -1;
    bool screen = true;
    if (p != NULL) {
        rootprompt_test_begin(process_pid(p), session_desktop_pid(), process_pid(p), &job);
        screen = session_is_secure_screen(process_pid(p));
        info = rootprompt_info(process_pid(p), NULL);
        answer = rootprompt_answer(process_pid(p), "toor");
        cancel = rootprompt_answer(process_pid(p), NULL);
        phase = rootprompt_test_phase();
    }
    let_thread_go();
    end_live(p);
    KCHECK(p != NULL);
    KCHECK(!screen);
    KCHECK_EQ(info, -EPERM);
    KCHECK_EQ(answer, -EPERM);
    KCHECK_EQ(cancel, -EPERM);
    KCHECK_EQ(phase, ROOTPROMPT_SHOWN);             /* untouched by any of them */
    KCHECK_EQ(rootprompt_info(0, NULL), -EPERM);
    KCHECK_EQ(rootprompt_answer(0, NULL), -EPERM);
}
