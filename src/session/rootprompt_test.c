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
 *   - only the secure screen may read the request or answer it, and
 *     only the request it was started for, by number; never an agent's
 *     program (K1400 review F4, and the gate's own agent check);
 *   - who asks, as the kernel names it: another account's or an ended
 *     program refused, an agent's marked, a path that could add lines or
 *     turn text around written with \xNN (review F2);
 *   - no request begins while the session is locked; a lock, the asker
 *     ending or the desktop changing drop even a grant (F6, F7); a lock
 *     while the screen shows it refuses it and unbinds the screen;
 *   - a job too long to show whole is refused (F8);
 *   - root's password only after Ctrl+Alt+Del on the screen, through the
 *     kernel's key path, armed, once per request (owner's decision, F1).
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
#include "proc/accounts.h"
#include "input/input.h"
#include "abi/input.h"
#include "proc/cred.h"
#include "abi/syscall.h"
#include "abi/security.h"
#include "security/security.h"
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
static struct process *live_as(struct cred who)
{
    const char *argv[] = { "spin", "sleep" };
    struct process *p = NULL;
    if (process_spawn_as("spin", argv, 2, NULL, "/", SPAWN_HOLD, &who, &p) < 0)
        return NULL;
    return p;
}

static struct process *live(void)
{
    return live_as((struct cred){ 1000, 1000, 0 });
}

/* A held program of the person as if started for agent `agent`: spawning
 * takes the agent from the parent, and a real agent needs grants, so the
 * test sets it on the program that never runs - and puts it back to 0
 * before ending it (as_agent(p, 0)), so the account's counts, taken
 * without an agent, are given back the same way. */
static void as_agent(struct process *p, uint32_t agent)
{
    if (p != NULL)
        p->cred.agent = agent;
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
                                "Remove", false, NULL, 0 };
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
    uint64_t before = security_events_last();
    KCHECK_EQ(rootprompt_test_collect(dialog, &changed), -EINVAL);
    KCHECK_EQ(rootprompt_test_phase(), ROOTPROMPT_NONE);
    KCHECK_EQ(rootprompt_test_collect(dialog, &job), -ENOENT);
    /* ...and only a bug or tampering gets there: the security log says
     * so, with the rule (audit 16, R2-7). */
    static struct security_event events[64];
    size_t n = security_events_copy(events, 64, before);
    bool logged = false;
    for (size_t i = 0; i < n; i++)
        if (events[i].kind == SECURITY_EVENT_ROOT_DIALOG &&
            strstr(events[i].detail, "the request changed while it was asked") != NULL)
            logged = true;
    KCHECK(logged);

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
        answer = rootprompt_answer(process_pid(p), "toor", 1);
        cancel = rootprompt_answer(process_pid(p), NULL, 1);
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
    KCHECK_EQ(rootprompt_answer(0, NULL, 1), -EPERM);
}

/* Who asks (review F2 and the test gap): the kernel's own name for the
 * program, through the shown-text rule; never another account's or an
 * ended program; an agent's marked. */
KTEST(root_prompt_names_the_asker_as_the_kernel_knows_it)
{
    /* The rule itself. */
    char out[64];
    KCHECK(rootprompt_shown_or_escaped("/home/sam/tool", out, sizeof out));
    KCHECK_EQ(strcmp(out, "/home/sam/tool"), 0);
    KCHECK(rootprompt_shown_or_escaped("/tmp/x\nSystem program", out, sizeof out));
    KCHECK_EQ(strcmp(out, "/tmp/x\\x0aSystem program"), 0);
    KCHECK(rootprompt_shown_or_escaped("/tmp/a\xE2\x80\xAEgpj", out, sizeof out));
    KCHECK_EQ(strcmp(out, "/tmp/a\\xe2\\x80\\xaegpj"), 0);
    KCHECK(rootprompt_shown_or_escaped("/tmp/a\\x0a", out, sizeof out));   /* looks escaped */
    KCHECK_EQ(strcmp(out, "/tmp/a\\\\x0a"), 0);
    KCHECK(rootprompt_shown_or_escaped("caf\xC3\xA9", out, sizeof out));    /* fine as it is */
    KCHECK_EQ(strcmp(out, "caf\xC3\xA9"), 0);
    KCHECK(!rootprompt_shown_or_escaped("\x01\x01\x01\x01\x01\x01\x01\x01\x01\x01\x01\x01"
                                        "\x01\x01\x01\x01", out, sizeof out));  /* never cut */
    KCHECK(!rootprompt_shown_or_escaped("0123456789", out, 10));

    struct process *p = live();
    struct process *agent = live();
    as_agent(agent, 77);
    bool was_system = p != NULL && p->system_program;
    if (p != NULL)
        p->system_program = false;      /* `spin` is in /bin: named by its path here */
    static struct login_secure_root d;
    int plain = 1, other = 1, newline = 1, bidi = 1, too_long = 1, agent_r = 1, gone = 1;
    bool plain_ok = false, newline_ok = false, bidi_ok = false, agent_ok = false;
    if (p != NULL && agent != NULL) {
        memset(&d, 0, sizeof d);
        plain = rootprompt_describe_asker(process_pid(p), 1000, &d);
        plain_ok = d.asker == process_pid(p) && (d.flags & LOGIN_SECURE_ROOT_SYSTEM) == 0 &&
                   (d.flags & LOGIN_SECURE_ROOT_AGENT) == 0 && strcmp(d.program, p->path) == 0 &&
                   d.agent[0] == '\0';
        memset(&d, 0, sizeof d);
        other = rootprompt_describe_asker(process_pid(p), 1001, &d);    /* not the person's */

        /* A file may be named with any byte but '/' and NUL: a path that
         * would add a line that looks like the kernel's own mark... */
        char saved[sizeof p->path];
        strlcpy(saved, p->path, sizeof saved);
        strlcpy(p->path, "/tmp/x\nSystem program: part of Kovalen\n", sizeof p->path);
        memset(&d, 0, sizeof d);
        newline = rootprompt_describe_asker(process_pid(p), 1000, &d);
        newline_ok = strchr(d.program, '\n') == NULL &&
                     strcmp(d.program, "/tmp/x\\x0aSystem program: part of Kovalen\\x0a") == 0;
        /* ...or turn its own name around. */
        strlcpy(p->path, "/tmp/annexe\xE2\x80\xAEgpj.kapp", sizeof p->path);
        memset(&d, 0, sizeof d);
        bidi = rootprompt_describe_asker(process_pid(p), 1000, &d);
        bidi_ok = strcmp(d.program, "/tmp/annexe\\xe2\\x80\\xaegpj.kapp") == 0;
        /* Escaped, it would not fit: refused, never cut. */
        memset(p->path, '\x7f', sizeof p->path - 1);
        p->path[0] = '/';
        p->path[sizeof p->path - 1] = '\0';
        memset(&d, 0, sizeof d);
        too_long = rootprompt_describe_asker(process_pid(p), 1000, &d);
        strlcpy(p->path, saved, sizeof p->path);

        /* An agent's program: marked, with the agent's name (no such
         * agent here: its number). */
        memset(&d, 0, sizeof d);
        agent_r = rootprompt_describe_asker(process_pid(agent), 1000, &d);
        agent_ok = (d.flags & LOGIN_SECURE_ROOT_AGENT) != 0 && strcmp(d.agent, "agent 77") == 0;

        /* An ended program asks for nothing. */
        process_kill(p);
        if (ended(p)) {
            memset(&d, 0, sizeof d);
            gone = rootprompt_describe_asker(process_pid(p), 1000, &d);
        }
    }
    if (p != NULL)
        p->system_program = was_system;
    as_agent(agent, 0);
    end_live(p);
    end_live(agent);
    KCHECK(p != NULL && agent != NULL);
    KCHECK_EQ(plain, 0);
    KCHECK(plain_ok);
    KCHECK_EQ(other, -ESRCH);
    KCHECK_EQ(newline, 0);
    KCHECK(newline_ok);
    KCHECK_EQ(bidi, 0);
    KCHECK(bidi_ok);
    KCHECK_EQ(too_long, -E2BIG);
    KCHECK_EQ(agent_r, 0);
    KCHECK(agent_ok);
    KCHECK_EQ(gone, -ESRCH);
    KCHECK_EQ(rootprompt_describe_asker(999999999, 1000, &d), -ESRCH);
}

/* A job the secure screen can't show whole is refused (review F8). */
KTEST(root_prompt_refuses_a_job_too_long_to_show)
{
    static char what[LOGIN_SECURE_ROOT_WHAT_MAX];
    /* Twelve short lines: shown; thirteen: not. */
    size_t at = strlcpy(what, "Run as root: /bin/x", sizeof what);
    for (int i = 1; i < 12; i++)
        at += strlcpy(what + at, "\nArgument: \"a\"", sizeof what - at);
    KCHECK(rootprompt_job_shows_whole(what));
    strlcpy(what + at, "\nArgument: \"b\"", sizeof what - at);
    KCHECK(!rootprompt_job_shows_whole(what));
    /* One long line counts a row per LOGIN_SECURE_ROOT_ROW_BYTES. */
    size_t n = LOGIN_SECURE_ROOT_ROW_BYTES * LOGIN_SECURE_ROOT_WHAT_ROWS;
    memset(what, 'a', n);
    what[n] = '\0';
    KCHECK(rootprompt_job_shows_whole(what));
    what[n] = 'a';
    what[n + 1] = '\0';
    KCHECK(!rootprompt_job_shows_whole(what));
    /* Empty lines count too. */
    memset(what, '\n', LOGIN_SECURE_ROOT_WHAT_ROWS);
    what[LOGIN_SECURE_ROOT_WHAT_ROWS] = '\0';
    KCHECK(!rootprompt_job_shows_whole(what));          /* 13 empty lines */
    KCHECK(!rootprompt_job_shows_whole(NULL));
    /* Every job the kernel describes today fits. */
    const char *install[] = { "settings", "--install-app",
                              "/home/sam/Downloads/a-rather-long-folder-name/and-another-one/"
                              "the-app-with-a-long-name-1.2.3.kapp",
                              "--expect=the-app-with-a-long-name", "--sha256=00" };
    const char *action = NULL;
    KCHECK_EQ(rootrun_describe_list(install, 5, what, sizeof what, &action), 0);
    KCHECK(rootprompt_job_shows_whole(what));
}

/* No request begins while the session is locked (review F6), and a grant
 * is dropped by a lock, the asker ending or the desktop changing before
 * its job starts (F7). */
KTEST(root_prompt_waits_for_no_lock_and_drops_stale_grants)
{
    struct process *dialog = live(), *asker = live();
    hold_thread();
    struct request req;
    memset(&req, 0, sizeof req);
    strlcpy(req.bytes, "uninstall paint", sizeof req.bytes);
    struct rootprompt_job job = job_of(&req);
    struct login_root_ask a = good_ask();
    int64_t while_locked = 1, granted_locked = 1, granted_refused = 1, granted_gone = 1,
            granted_desktop = 1, phase_locked = -1, late_lock = 1, phase_late_lock = -1;
    bool was_locked = false;
    int64_t desktop = session_desktop_pid();
    if (dialog != NULL && asker != NULL) {
        int64_t d = process_pid(dialog), k = process_pid(asker);
        a.asker = k;
        /* Granted, then the lock (secure.c's lock_now refuses through
         * rootprompt_refuse): dropped, -ECANCELED. */
        rootprompt_test_begin(d, desktop, k, &job);
        KCHECK_EQ(rootprompt_test_verdict(0), 0);
        rootprompt_refuse(-ECANCELED, "the session was locked (test)");
        granted_refused = rootprompt_test_collect(d, &job);
        /* Granted, then the desktop that named the dialog changed. */
        rootprompt_test_begin(d, desktop + 1000000, k, &job);
        KCHECK_EQ(rootprompt_test_verdict(0), 0);
        granted_desktop = rootprompt_test_collect(d, &job);

        /* Locked: no request begins (and none is left waiting). A grant
         * still held is not started either. */
        session_secure_test_lock();
        was_locked = session_locked();
        while_locked = rootprompt_gate(dialog, &a, &job);
        phase_locked = rootprompt_test_phase();
        rootprompt_test_begin(d, desktop, k, &job);
        KCHECK_EQ(rootprompt_test_verdict(0), 0);
        granted_locked = rootprompt_test_collect(d, &job);
        /* A lock that landed inside begin, after its check (review 2 N5):
         * the request is left waiting behind the lock; the tick refuses
         * it, so it never asks right after an unlock. */
        (void)rootprompt_test_wait(d, desktop, k, &job);
        rootprompt_tick();
        phase_late_lock = rootprompt_test_phase();
        late_lock = rootprompt_test_collect(d, &job);
        session_test_forget();          /* the lock goes with the session */

        /* Granted, then the program that asked ended. */
        rootprompt_test_begin(d, desktop, k, &job);
        KCHECK_EQ(rootprompt_test_verdict(0), 0);
        process_kill(asker);
        if (ended(asker))
            granted_gone = rootprompt_test_collect(d, &job);
    }
    let_thread_go();
    end_live(dialog);
    end_live(asker);
    KCHECK(dialog != NULL && asker != NULL);
    KCHECK(was_locked);
    KCHECK_EQ(phase_late_lock, ROOTPROMPT_REFUSED);
    KCHECK_EQ(late_lock, -ECANCELED);
    KCHECK(!session_locked());
    KCHECK_EQ(while_locked, -ECANCELED);
    KCHECK_EQ(phase_locked, ROOTPROMPT_NONE);
    KCHECK_EQ(granted_refused, -ECANCELED);
    KCHECK_EQ(granted_desktop, -EPIPE);
    KCHECK_EQ(granted_locked, -ECANCELED);
    KCHECK_EQ(granted_gone, -ECANCELED);
}

/* One screen, one request (review F4): a secure screen reads and answers
 * only the request it was started for, by number - never one begun after
 * its own ended. A lock while it shows it refuses it and unbinds the
 * screen. An agent's program is refused by this gate itself, even posing
 * as the screen. (A live program poses as the secure screen through the
 * test door; the thread is held still meanwhile.) */
KTEST(root_prompt_screen_answers_only_its_own_request)
{
    struct process *dialog = live(), *asker = live(), *screen = live();
    struct process *agent = live();
    as_agent(agent, 77);
    hold_thread();
    struct request ra, rb;
    memset(&ra, 0, sizeof ra);
    strlcpy(ra.bytes, "request A", sizeof ra.bytes);
    rb = ra;
    rb.bytes[8] = 'B';
    struct rootprompt_job ja = job_of(&ra), jb = job_of(&rb);
    int64_t desktop = session_desktop_pid();
    int64_t wrong_info = 1, a_info = 1, a_wrong_answer = 1, a_no_number = 1, a_collect = 1,
            b_info = 1, b_answer = 1, locked_collect = 1, locked_answer = 1, agent_info = 1,
            agent_answer = 1;
    int64_t phase_wrong = -1, phase_a = -1, phase_a_after = -1, phase_b = -1, phase_agent = -1;
    bool posed = false, a_ends_screen = false, b_shown = false, unbound = false;
    if (dialog != NULL && asker != NULL && screen != NULL && agent != NULL) {
        int64_t d = process_pid(dialog), k = process_pid(asker), sp = process_pid(screen);
        uint64_t a = rootprompt_test_wait(d, desktop, k, &ja);
        /* A screen started for another request takes nothing. */
        posed = session_secure_test_pose(screen, a + 1000);
        wrong_info = rootprompt_info(sp, NULL);
        phase_wrong = rootprompt_test_phase();
        /* Its own: bound (the copy to a NULL buffer then faults). */
        session_secure_test_pose(screen, a);
        a_info = rootprompt_info(sp, NULL);
        phase_a = rootprompt_test_phase();
        /* An answer for another number, or none, changes nothing. */
        a_wrong_answer = rootprompt_answer(sp, NULL, a + 1);
        a_no_number = rootprompt_answer(sp, NULL, 0);
        phase_a_after = rootprompt_test_phase();
        /* A ends; B begins. The screen that showed A never takes B, and
         * the thread would end it. */
        rootprompt_refuse(-ECANCELED, "the person refused (test)");
        a_collect = rootprompt_test_collect(d, &ja);
        uint64_t b = rootprompt_test_wait(d, desktop, k, &jb);
        a_ends_screen = !rootprompt_showing(a) && rootprompt_showing(b);
        b_info = rootprompt_info(sp, NULL);
        b_answer = rootprompt_answer(sp, NULL, b);
        phase_b = rootprompt_test_phase();

        /* A screen started for B shows it; then the session is locked:
         * refused, and the screen no longer answers it. */
        session_secure_test_pose(screen, b);
        b_shown = rootprompt_info(sp, NULL) == -EFAULT &&
                  rootprompt_test_phase() == ROOTPROMPT_SHOWN;
        session_test_login("ktuser", (struct cred){ 1000, 1000, 0 });
        session_secure_start();         /* lock_now needs the thread (held) */
        KCHECK_EQ(session_lock_for(&(struct cred){ 1000, 1000, 0 }), 0);
        unbound = session_secure_root_request(sp) == 0;
        locked_answer = rootprompt_answer(sp, NULL, b);
        locked_collect = rootprompt_test_collect(d, &jb);
        session_secure_test_pose(NULL, 0);
        session_test_forget();

        /* An agent's program posing as the screen: refused here too. */
        uint64_t c = rootprompt_test_wait(d, desktop, k, &ja);
        session_secure_test_pose(agent, c);
        agent_info = rootprompt_info(process_pid(agent), NULL);
        agent_answer = rootprompt_answer(process_pid(agent), NULL, c);
        phase_agent = rootprompt_test_phase();
        session_secure_test_pose(NULL, 0);
    }
    let_thread_go();
    end_live(dialog);
    end_live(asker);
    end_live(screen);
    as_agent(agent, 0);
    end_live(agent);
    KCHECK(dialog != NULL && asker != NULL && screen != NULL && agent != NULL);
    KCHECK(posed);
    KCHECK_EQ(wrong_info, -ENOENT);
    KCHECK_EQ(phase_wrong, ROOTPROMPT_WAITING);
    KCHECK_EQ(a_info, -EFAULT);
    KCHECK_EQ(phase_a, ROOTPROMPT_SHOWN);
    KCHECK_EQ(a_wrong_answer, -ENOENT);
    KCHECK_EQ(a_no_number, -ENOENT);
    KCHECK_EQ(phase_a_after, ROOTPROMPT_SHOWN);
    KCHECK_EQ(a_collect, -ECANCELED);
    KCHECK(a_ends_screen);
    KCHECK_EQ(b_info, -ENOENT);
    KCHECK_EQ(b_answer, -ENOENT);
    KCHECK_EQ(phase_b, ROOTPROMPT_WAITING);
    KCHECK(b_shown);
    KCHECK(unbound);
    KCHECK_EQ(locked_answer, -ENOENT);
    KCHECK_EQ(locked_collect, -ECANCELED);
    KCHECK_EQ(agent_info, -EPERM);
    KCHECK_EQ(agent_answer, -EPERM);
    KCHECK_EQ(phase_agent, ROOTPROMPT_WAITING);
    KCHECK(!session_locked());
}

/* Ctrl+Alt+Del from the keyboard, through the kernel's own key path
 * (input.c calls the secure screen's handler; no program receives it). */
static void ctrl_alt_del(void)
{
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_LEFT_ALT, true);
    input_report_key(KEY_DELETE, true);
    input_report_key(KEY_DELETE, false);
    input_report_key(KEY_LEFT_ALT, false);
    input_report_key(KEY_LEFT_CTRL, false);
}

/* Root's password only after Ctrl+Alt+Del on the screen showing the
 * request (owner, 31 December 2026: "Require Ctrl Alt Del"; K1400 review
 * F1): a password before it is refused unchecked (-ENOTREADY: no wrong
 * try counted); a press before the request was shown, or in the screen's
 * first LOGIN_SECURE_ROOT_ARM_MS, doesn't count; the screen's own calls
 * never open it; each new request needs a new press. Refusing (NULL)
 * needs none. */
KTEST(root_prompt_takes_a_password_only_after_ctrl_alt_del)
{
    struct process *dialog = live(), *asker = live(), *screen = live();
    session_secure_start();             /* its handler takes the key (once) */
    hold_thread();
    struct request ra, rb;
    memset(&ra, 0, sizeof ra);
    strlcpy(ra.bytes, "request A", sizeof ra.bytes);
    rb = ra;
    rb.bytes[8] = 'B';
    struct rootprompt_job ja = job_of(&ra), jb = job_of(&rb);
    static const char wrong[] = "not root's password, ktest";
    bool waiting_press = true, early_press = true, info_opens = true, armed_press = false,
         second_fresh = true, posed = false, unseen_press = true;
    int64_t before = 1, second_before = 1, cancel = 1, phase_before = -1, phase_cancel = -1;
    uint64_t root_wait_before = rootprompt_test_root_checks(), root_wait_after = 1;
    if (dialog != NULL && asker != NULL && screen != NULL) {
        int64_t d = process_pid(dialog), k = process_pid(asker), sp = process_pid(screen);
        int64_t desktop = session_desktop_pid();
        uint64_t a = rootprompt_test_wait(d, desktop, k, &ja);
        /* Pressed before any screen shows it: nothing. */
        ctrl_alt_del();
        waiting_press = rootprompt_test_attended();
        posed = session_secure_test_pose(screen, a);
        (void)rootprompt_info(sp, NULL);        /* shown now (the copy faults) */
        /* Pressed in its first moment (typed into the screen as it came
         * up): nothing either. */
        ctrl_alt_del();
        early_press = rootprompt_test_attended();
        /* A password now: refused, never checked or counted (in kernel
         * memory, so a check placed before the gate would really run). */
        before = rootprompt_test_answer_new(sp, NULL, wrong, a);
        phase_before = rootprompt_test_phase();
        root_wait_after = rootprompt_test_root_checks();
        /* Long after the screen took it, but before its first frame is
         * on the display (review 2 N2: a press on a program's copy while
         * the real screen starts): nothing. */
        thread_sleep_ms(LOGIN_SECURE_ROOT_ARM_MS + 100);
        ctrl_alt_del();
        unseen_press = rootprompt_test_attended();
        /* Its first frame; nothing the screen itself calls opens it. */
        rootprompt_presented(sp);
        rootprompt_presented(d);       /* not the screen: nothing */
        thread_sleep_ms(LOGIN_SECURE_ROOT_ARM_MS + 100);
        (void)rootprompt_info(sp, NULL);
        info_opens = rootprompt_test_attended();
        /* Armed, then the key: open. */
        ctrl_alt_del();
        armed_press = rootprompt_test_attended();

        /* A new request needs a new press. */
        rootprompt_refuse(-ECANCELED, "the person refused (test)");
        (void)rootprompt_test_collect(d, &ja);
        uint64_t b = rootprompt_test_wait(d, desktop, k, &jb);
        session_secure_test_pose(screen, b);
        (void)rootprompt_info(sp, NULL);
        rootprompt_presented(sp);
        thread_sleep_ms(LOGIN_SECURE_ROOT_ARM_MS + 100);
        second_fresh = rootprompt_test_attended();
        second_before = rootprompt_test_answer_new(sp, NULL, wrong, b);
        /* Refusing needs no press. */
        cancel = rootprompt_answer(sp, NULL, b);
        phase_cancel = rootprompt_test_phase();
        session_secure_test_pose(NULL, 0);
    }
    let_thread_go();
    end_live(dialog);
    end_live(asker);
    end_live(screen);
    KCHECK(dialog != NULL && asker != NULL && screen != NULL);
    KCHECK(posed);
    KCHECK(!waiting_press);
    KCHECK(!early_press);
    KCHECK_EQ(before, -ENOTREADY);
    KCHECK_EQ(phase_before, ROOTPROMPT_SHOWN);
    KCHECK_EQ(root_wait_after, root_wait_before);  /* no wrong try counted */
    KCHECK(!unseen_press);
    KCHECK(!info_opens);
    KCHECK(armed_press);
    KCHECK(!second_fresh);
    KCHECK_EQ(second_before, -ENOTREADY);
    KCHECK_EQ(rootprompt_test_root_checks(), root_wait_before);
    KCHECK_EQ(cancel, 0);
    KCHECK_EQ(phase_cancel, ROOTPROMPT_REFUSED);
}

/* A new account's password on the secure screen (owner, 31 December
 * 2026, K1401): the rules (the same twice, at least
 * PASSWORD_MIN_CHARACTERS characters, not a most common one, ended
 * inside its field); a request that creates
 * an account must bring it with root's and any other must not; a grant
 * hands it to the job's starter once, and nothing of it stays after. */
KTEST(root_prompt_takes_a_new_accounts_password_on_the_screen)
{
    static struct login_root_new_password n;
    memset(&n, 0, sizeof n);
    strlcpy(n.password, "sunny day", sizeof n.password);
    strlcpy(n.again, "sunny day", sizeof n.again);
    KCHECK_EQ(rootprompt_new_password_ok(&n), 0);
    strlcpy(n.again, "sunny dax", sizeof n.again);
    KCHECK_EQ(rootprompt_new_password_ok(&n), -EINVAL);    /* not the same */
    strlcpy(n.password, "abc", sizeof n.password);
    strlcpy(n.again, "abc", sizeof n.again);
    KCHECK_EQ(rootprompt_new_password_ok(&n), -ERANGE);    /* too short */
    /* The accounts' own rule and characters, not bytes (review 2 N6). */
    static const char *const refused[] = {
        "\xC3\xA9\xC3\xA9",                 /* two characters in four bytes */
        "toor",                             /* root's built-in password */
        "\xC3\xA9t\xC3\xA9s\xC3\xA9t\xC3\xA9", /* 7 characters in 11 bytes (K1435) */
        "Password", "12345678",             /* most common ones (K1435) */
        "tab\there", "line\nbreak",          /* control bytes: a newline would
                                             * cut the job's input line */
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        strlcpy(n.password, refused[i], sizeof n.password);
        strlcpy(n.again, refused[i], sizeof n.again);
        KCHECK_EQ(rootprompt_new_password_ok(&n), -ERANGE);
    }
    strlcpy(n.password, "\xC3\xA9t\xC3\xA9s\xC3\xA9t\xC3\xA9s", sizeof n.password); /* 8 characters */
    strlcpy(n.again, n.password, sizeof n.again);
    KCHECK_EQ(rootprompt_new_password_ok(&n), 0);
    memset(n.password, 'a', sizeof n.password);            /* not ended */
    memcpy(n.again, n.password, sizeof n.again);
    KCHECK_EQ(rootprompt_new_password_ok(&n), -EINVAL);

    struct process *dialog = live(), *asker = live(), *screen = live();
    session_secure_start();
    hold_thread();
    struct request req;
    memset(&req, 0, sizeof req);
    strlcpy(req.bytes, "create sam", sizeof req.bytes);
    char got[LOGIN_ROOT_NEW_PASSWORD_MAX + 1];
    memset(got, 'x', sizeof got);
    struct rootprompt_job job = { &req, sizeof req, "Create the account \"sam\"", "Create", true,
                                  got, sizeof got };
    int64_t without = 1, with_on_other = 1, collected = 1, after = 1, mismatch = 1, granted = 1;
    uint64_t root_wait_before = rootprompt_test_root_checks(), root_wait_after = 1;
    bool handed = false, gone = false, kept_while_granted = false, dropped_wiped = false;
    if (dialog != NULL && asker != NULL && screen != NULL) {
        int64_t d = process_pid(dialog), k = process_pid(asker), sp = process_pid(screen);
        int64_t desktop = session_desktop_pid();
        uint64_t a = rootprompt_test_wait(d, desktop, k, &job);
        session_secure_test_pose(screen, a);
        (void)rootprompt_info(sp, NULL);
        rootprompt_presented(sp);
        thread_sleep_ms(LOGIN_SECURE_ROOT_ARM_MS + 100);
        ctrl_alt_del();
        /* Root's password without the new account's: refused unchecked. */
        without = rootprompt_test_answer_new(sp, NULL, "not root's password, ktest", a);
        /* Not the same twice: refused there, before root's is checked -
         * root's wait is not raised. */
        static struct login_root_new_password slip;
        memset(&slip, 0, sizeof slip);
        strlcpy(slip.password, "sunny day", sizeof slip.password);
        strlcpy(slip.again, "sunny dax", sizeof slip.again);
        mismatch = rootprompt_test_answer_new(sp, &slip, "not root's password, ktest", a);
        root_wait_after = rootprompt_test_root_checks();
        /* As if the screen's answer was right: kept, then handed over once
         * with the grant, and wiped. */
        granted = rootprompt_test_verdict_new(0, "sunny day");
        collected = rootprompt_test_collect(d, &job);
        handed = strcmp(got, "sunny day") == 0;
        memset(got, 'x', sizeof got);
        after = rootprompt_test_collect(d, &job);
        gone = got[0] == 'x' && rootprompt_test_fresh_empty();  /* nothing kept or given */
        /* A grant dropped (a lock before the dialog collected it): the
         * password goes at once, not when the refusal is collected
         * (review 2 N4). */
        rootprompt_test_begin(d, desktop, k, &job);     /* shown, no screen */
        kept_while_granted = rootprompt_test_verdict_new(0, "sunny day") == 0 &&
                             !rootprompt_test_fresh_empty();
        rootprompt_refuse(-ECANCELED, "the session was locked (test)");
        dropped_wiped = rootprompt_test_fresh_empty();
        (void)rootprompt_test_collect(d, &job);

        /* Another request: a new account's password is no part of it. */
        struct rootprompt_job plain = job_of(&req);
        uint64_t b = rootprompt_test_wait(d, desktop, k, &plain);
        session_secure_test_pose(screen, b);
        (void)rootprompt_info(sp, NULL);
        rootprompt_presented(sp);
        thread_sleep_ms(LOGIN_SECURE_ROOT_ARM_MS + 100);
        ctrl_alt_del();
        with_on_other = rootprompt_test_answer_new(sp, &n, "not root's password, ktest", b);
        session_secure_test_pose(NULL, 0);
        rootprompt_test_reset();
    }
    let_thread_go();
    end_live(dialog);
    end_live(asker);
    end_live(screen);
    KCHECK(dialog != NULL && asker != NULL && screen != NULL);
    KCHECK_EQ(without, -EINVAL);
    KCHECK_EQ(mismatch, -EINVAL);
    KCHECK_EQ(root_wait_after, root_wait_before);
    KCHECK_EQ(granted, 0);
    KCHECK_EQ(collected, 0);
    KCHECK(handed);
    KCHECK_EQ(after, -ENOENT);
    KCHECK(gone);
    KCHECK(kept_while_granted);
    KCHECK(dropped_wiped);
    KCHECK_EQ(with_on_other, -EINVAL);
}
