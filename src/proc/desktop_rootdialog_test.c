/*
 * desktop_rootdialog_test.c - the system's root dialog on a real desktop
 * (TK5c; wm/protocol.h "ROOT WORK", desktop/portal.c, portalk rootask.c,
 * session/rootrun.c).
 *
 * ktuser is logged in (as the session manager would have it) and the
 * desktop runs as them. `wmtest root ...` asks for root work - a second
 * ask while the first is open must be -EBUSY - and this test is the
 * person at the keyboard. ROOT'S PASSWORD IS TYPED ON THE KERNEL'S SECURE
 * SCREEN (K1400): once the dialog is in front, the kernel starts /bin/login
 * --secure over the desktop (the secure screen becomes the screen's
 * cover: the desktop's frames are dropped) and the keys go to it.
 *
 *   built-in   (only when root still has the built-in password) no secure
 *              screen at all (-ENOKEY, said in the window), then Esc:
 *              cancelled, nothing done.
 *   cancel     the secure screen comes up; Esc on it: the program hears
 *              -ECANCELED, the secure screen is gone.
 *   create     the window has no field (K1401): the secure screen comes
 *              up at once; after Ctrl+Alt+Del the new account's password
 *              twice there - first not the same (refused there, nothing
 *              asked of the kernel, root's wait not raised), then the same
 *              with a wrong root password (refused, the screen stays,
 *              nothing done), the wait after it, then the right one: the
 *              kernel runs `settings --create-account` as root with the
 *              new password as its input and the account exists with it;
 *              Esc closes the finished window; the program hears 0.
 *   delete     the right password on the secure screen: the account is
 *              gone; 0 again.
 *   asker      the asking program ends while the secure screen asks: the
 *              screen goes, the dialog closes, nothing done.
 *
 * desktop_root_dialog_runs_a_system_program_as_root (K539): "/bin/taskmgr"
 * (on the owner's allow-list) with root's password on the secure screen is
 * started as root, detached (nobody's child, working folder /), and the
 * program hears 0 at once; a path trick ("/bin/../tmp/x"), an installed
 * app's program and a test switch ("/bin/files --selftest") are refused in
 * the window before anything is asked (-EPERM, exit 13; no secure screen),
 * nothing started. Each refusal (whole, with its rule, never as a password
 * try) and the start are in the security log. First (K1363) an install of
 * a package that isn't there: the desktop doesn't open it itself; the
 * dialog shows its refusal, asks nothing, and the program hears -EIO. It
 * is the fourth dialog in a row without the work done before the Run
 * step, so that step's ask waits 16 s for the desktop's back-off first
 * (dialog_up waits for it: K1520).
 *
 * Root's password: each test that sets its own puts "toor" back at the
 * end. Not only when root had the built-in one: putting "toor" back makes
 * it an ordinary password, so the second of these tests finds no built-in
 * one, and once kept the test password for every later test (16 failures
 * in the int-842 full run). No portalk is left at the end. The kernel's own rules (who may call,
 * the list) are rootrun_test.c's; the window's are `portalk --selftest`.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/cred.h"
#include "proc/accounts.h"
#include "proc/programs.h"
#include "session/homes.h"
#include "session/session.h"
#include "session/secure.h"
#include "session/rootprompt.h"
#include "proc/syscall_display.h"
#include "security/security.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "test/ktest.h"

#define ROOT_TEST_PASSWORD "kt root dialog"
#define NEW_ACCOUNT        "ktrootdlg"

static void tap(uint16_t code)
{
    input_report_key(code, true);
    thread_sleep_ms(20);
    input_report_key(code, false);
    thread_sleep_ms(40);
}

/* Ctrl+Alt+Del from the keyboard: the kernel's own key path (input.c
 * calls the secure screen's handler; no program sees it). On the root
 * prompt it opens the password field (owner, 31 December 2026). */
static void attention_key(void)
{
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_LEFT_ALT, true);
    tap(KEY_DELETE);
    input_report_key(KEY_LEFT_ALT, false);
    input_report_key(KEY_LEFT_CTRL, false);
    thread_sleep_ms(300);               /* the screen hears it and redraws */
}

/* Lower-case letters and spaces, as typed on the US layout. */
static void type(const char *text)
{
    for (; *text != '\0'; text++) {
        if (*text >= 'a' && *text <= 'z')
            tap((uint16_t)(KEY_A + (*text - 'a')));
        else if (*text == ' ')
            tap(KEY_SPACE);
    }
}

static int portals_alive(void)
{
    static struct process_info list[256];
    size_t n = process_snapshot(list, 256);
    int alive = 0;
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i].name, "portalk") == 0 && list[i].state == PROCESS_ALIVE)
            alive++;
    return alive;
}

/* The pid of the live dialog (portalk), 0 when none. */
static int64_t portal_pid(void)
{
    static struct process_info list[256];
    size_t n = process_snapshot(list, 256);
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i].name, "portalk") == 0 && list[i].state == PROCESS_ALIVE)
            return list[i].pid;
    return 0;
}

/*
 * The security log followed step by step (K810). The ring keeps the last
 * 128 events, and one refusal alone writes several (its header, its rule,
 * the program and each argument, K539); read once at the end, a test
 * lost its first refusal to the ring when other work logged meanwhile
 * (2 of 3 found, once, after 11 other tests). So the events are read
 * after each step, and every seq must follow the last one read: the two
 * rings share one counter, so a gap means events were dropped before
 * they were read - `cut`, which fails the test loudly instead of
 * counting short. Only the root dialog's events are kept.
 */
#define FOLLOW_KEPT 96
struct event_follow {
    uint64_t after;                     /* the last seq read           */
    bool cut;                           /* a gap, or more than kept    */
    size_t count;
    struct security_event kept[FOLLOW_KEPT];
};

static void follow_events(struct event_follow *f)
{
    static struct security_event chunk[32];
    for (;;) {
        size_t n = security_events_copy(chunk, 32, f->after);
        for (size_t i = 0; i < n; i++) {
            if (chunk[i].seq != f->after + 1)
                f->cut = true;
            f->after = chunk[i].seq;
            if (chunk[i].kind != SECURITY_EVENT_ROOT_DIALOG)
                continue;
            if (f->count < FOLLOW_KEPT)
                f->kept[f->count++] = chunk[i];
            else
                f->cut = true;
        }
        if (n < 32)
            return;
    }
}

/* The dialog is up and has had time to draw and give its field the keys.
 * A dialog that ended without the work done makes the next ask wait (the
 * desktop's back-off, portal.c ROOT_QUIET: 2 s, doubled for each one after
 * it - 16 s after four in a row), which wmtest waits out for up to 20 s
 * before the dialog can come; so the wait here is longer than that. Too
 * short, and the test pressed Ctrl+Alt+Del before the dialog existed,
 * which locked the screen instead (K1520: the "secure screen that never
 * came" was this; K1363's refused install made the fourth no). */
static bool dialog_up(void)
{
    for (int waited = 0; waited < 250 && portals_alive() == 0; waited++)
        thread_sleep_ms(100);
    if (portals_alive() == 0)
        return false;
    thread_sleep_ms(2000);
    return true;
}

static int finish(struct process *p, uint64_t ms)
{
    if (p == NULL)
        return -1;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(ms)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -1;
    }
    process_release(p);
    return code;
}

static struct process *start_desktop(void)
{
    static const char *const argv[] = { "desktop" };
    struct process *p = NULL;
    input_reset_state();
    struct cred who = CRED_USER;
    if (process_spawn_as("desktop", argv, 1, NULL, "/", SPAWN_FOREGROUND, &who, &p) < 0)
        return NULL;
    for (int i = 0; i < 200; i++) {
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    thread_sleep_ms(1000);
    return p;
}

static void stop_desktop(struct process *desktop)
{
    if (desktop == NULL)
        return;
    process_kill(desktop);
    int code = -1;
    process_wait(desktop, &code, false, timer_deadline_ms(5000));
    process_set_foreground(0);
    process_release(desktop);
    input_reset_state();
}

/* K1400: the secure screen is up for the root request - it is the
 * screen's cover (the desktop's frames dropped) - within `ms`; its pid. */
static int64_t secure_screen_up(uint64_t ms)
{
    for (uint64_t waited = 0; waited < ms; waited += 100) {
        int64_t pid = session_secure_test_screen_pid();
        if (pid != 0 && display_cover_pid() == pid)
            return pid;
        thread_sleep_ms(100);
    }
    return 0;
}

/* The secure screen is gone (0) within `ms`. */
static bool secure_screen_gone(uint64_t ms)
{
    for (uint64_t waited = 0; waited < ms && session_secure_test_screen_pid() != 0; waited += 100)
        thread_sleep_ms(100);
    return session_secure_test_screen_pid() == 0;
}

/* The secure screen has drawn and taken the keys (it reads the request
 * first, then opens its window). */
static bool secure_screen_ready(void)
{
    if (secure_screen_up(10000) == 0)
        return false;
    thread_sleep_ms(1500);
    return true;
}

/* Wrong root passwords make root wait (the account service's back-off):
 * waited out, then a little more for the screen's own clock. */
static void wait_out_root(void)
{
    for (int i = 0; i < 300 && account_wait_ms("root") > 0; i++)
        thread_sleep_ms(100);
    thread_sleep_ms(500);
}

/* The person's program asking: `wmtest root ACTION NAME [delete]`. The
 * last dialog must be gone first, so dialog_up sees the new one; after a
 * cancel wmtest itself waits out the desktop's back-off. */
static struct process *ask(const char *action, const char *name, bool option)
{
    for (int i = 0; i < 150 && portals_alive() > 0; i++)
        thread_sleep_ms(100);
    const char *argv[] = { "wmtest", "root", action, name, "delete" };
    struct cred who = CRED_USER;
    struct process *p = NULL;
    if (process_spawn_as("wmtest", argv, option ? 5 : 4, NULL, "/", 0, &who, &p) < 0)
        return NULL;
    return p;
}

static bool account_there(const char *name)
{
    struct account_entry e;
    return account_by_name(name, &e);
}

static bool wait_account(const char *name, bool there, uint64_t ms)
{
    for (uint64_t waited = 0; waited < ms; waited += 200) {
        if (account_there(name) == there)
            return true;
        thread_sleep_ms(200);
    }
    return account_there(name) == there;
}

/* The asking program of the step under way (NULL between steps): the
 * KTEST below ends it if a check returned from the body half-way. */
static struct process *step_asking;

static int finish_asking(uint64_t ms)
{
    struct process *p = step_asking;
    step_asking = NULL;
    return finish(p, ms);
}

/* The steps, on a running desktop. A failed KCHECK returns from here;
 * the KTEST puts everything back after it. */
static void create_delete_body(struct ktest_context *ktest_ctx, bool built_in, bool *changed)
{
    /* Root with the built-in password: no secure screen for a password
     * that opens nothing; said in the window, Esc cancels. */
    if (built_in) {
        step_asking = ask("2", "ktnoapp", false);
        KCHECK(step_asking != NULL);
        KCHECK(dialog_up());
        thread_sleep_ms(1000);
        KCHECK_EQ(session_secure_test_screen_pid(), 0);
        KCHECK_EQ(portals_alive(), 1);  /* still there, saying why */
        tap(KEY_ESCAPE);
        KCHECK_EQ(finish_asking(10000), 10);
    }
    /* Root's password for the dialog. Put back at the end whenever this
     * test changed it - not only when it was the built-in one (see the
     * top of this file). */
    if (account_check_password("root", ROOT_TEST_PASSWORD, NULL) != 0) {
        KCHECK_EQ(account_set_password("root", ROOT_TEST_PASSWORD), 0);
        *changed = true;
    }

    /* Cancel on the secure screen: it takes the screen and the keys over
     * the desktop; Esc there refuses. */
    step_asking = ask("4", "ktuser", true);
    KCHECK(step_asking != NULL);
    KCHECK(dialog_up());
    KCHECK(secure_screen_ready());
    /* K1441 (audit 16, R2-4): a secure screen nobody touches sends no
     * frames - it once drew and sent the whole screen every second. The
     * request's own countdown shows only in its last 30 s. */
    uint64_t frames_before, pixels_before, frames_after, pixels_after;
    display_cover_presents(&frames_before, &pixels_before);
    thread_sleep_ms(3500);
    display_cover_presents(&frames_after, &pixels_after);
    kprintf("root dialog test: the quiet secure screen sent %llu frames (%llu pixels) in 3.5 s\n",
            (unsigned long long)(frames_after - frames_before),
            (unsigned long long)(pixels_after - pixels_before));
    KCHECK_EQ(frames_after - frames_before, 0u);
    tap(KEY_ESCAPE);
    KCHECK_EQ(finish_asking(10000), 10);
    KCHECK(secure_screen_gone(5000));
    KCHECK(account_there("ktuser"));

    /* Create (K1401): nothing to type in the window - the new password
     * twice and root's are all typed on the secure screen, after
     * Ctrl+Alt+Del. First the two new ones not the same: refused there,
     * before the kernel is asked anything. */
    step_asking = ask("3", NEW_ACCOUNT, false);
    KCHECK(step_asking != NULL);
    KCHECK(dialog_up());
    KCHECK(secure_screen_ready());      /* at once: no field in the window */
    int64_t screen = session_secure_test_screen_pid();
    /* Root's password reaching accountk, counted by the prompt itself
     * (accountk's waits are off in tests: review 2 N1). */
    uint64_t checks = rootprompt_test_root_checks();
    attention_key();                    /* the keys go to the new password */
    type("sunny day");
    tap(KEY_TAB);
    type("sunny dax");
    tap(KEY_TAB);
    type("not it");
    tap(KEY_ENTER);
    thread_sleep_ms(1500);
    KCHECK(!account_there(NEW_ACCOUNT));
    KCHECK_EQ(session_secure_test_screen_pid(), screen);   /* still asking */
    KCHECK_EQ(rootprompt_test_root_checks(), checks);       /* root's not checked */
    /* The same again (the second field was emptied; Enter goes on to
     * root's, which still holds the wrong one): refused by the kernel. */
    type("sunny day");
    tap(KEY_ENTER);
    tap(KEY_ENTER);
    thread_sleep_ms(1500);              /* checked and refused there */
    KCHECK_EQ(rootprompt_test_root_checks(), checks + 1);   /* now it was */
    KCHECK(!account_there(NEW_ACCOUNT));
    KCHECK_EQ(session_secure_test_screen_pid(), screen);   /* still asking */
    KCHECK_EQ(display_cover_pid(), screen);
    KCHECK_EQ(portals_alive(), 1);
    wait_out_root();
    type(ROOT_TEST_PASSWORD);           /* the field was emptied */
    tap(KEY_ENTER);
    KCHECK(wait_account(NEW_ACCOUNT, true, 30000));
    KCHECK_EQ(account_check_password(NEW_ACCOUNT, "sunny day", NULL), 0);
    KCHECK(secure_screen_gone(5000));
    thread_sleep_ms(1500);              /* the job's end is seen (100 ms polls) */
    tap(KEY_ESCAPE);
    KCHECK_EQ(finish_asking(10000), 0);

    /* Delete it again, its home with it. Root's password typed before
     * Ctrl+Alt+Del goes nowhere: the screen's field is locked, so it
     * never even asks the kernel (whose own refusal, -ENOTREADY, is the
     * KTEST root_prompt_takes_a_password_only_after_ctrl_alt_del's).
     * Nothing happens, the screen stays. Then the key, and the password
     * works. */
    step_asking = ask("4", NEW_ACCOUNT, true);
    KCHECK(step_asking != NULL);
    KCHECK(dialog_up());
    KCHECK(secure_screen_ready());
    screen = session_secure_test_screen_pid();
    checks = rootprompt_test_root_checks();
    type(ROOT_TEST_PASSWORD);
    tap(KEY_ENTER);
    thread_sleep_ms(1500);
    KCHECK(account_there(NEW_ACCOUNT));
    KCHECK_EQ(session_secure_test_screen_pid(), screen);   /* still asking, locked */
    KCHECK_EQ(rootprompt_test_root_checks(), checks);       /* never checked */
    attention_key();
    type(ROOT_TEST_PASSWORD);
    tap(KEY_ENTER);
    KCHECK(wait_account(NEW_ACCOUNT, false, 30000));
    KCHECK(secure_screen_gone(5000));
    thread_sleep_ms(1500);
    tap(KEY_ESCAPE);
    KCHECK_EQ(finish_asking(10000), 0);

    /* The asking program ends while the secure screen asks: the screen
     * goes, the dialog closes by itself, nothing is done. */
    step_asking = ask("4", "ktuser", true);
    KCHECK(step_asking != NULL);
    KCHECK(dialog_up());
    KCHECK(secure_screen_ready());
    process_kill(step_asking);
    finish_asking(10000);
    KCHECK(secure_screen_gone(5000));
    for (int i = 0; i < 100 && portals_alive() > 0; i++)
        thread_sleep_ms(100);
    KCHECK_EQ(portals_alive(), 0);
    KCHECK(account_there("ktuser"));

    for (int i = 0; i < 50 && portals_alive() > 0; i++)
        thread_sleep_ms(100);
    KCHECK_EQ(portals_alive(), 0);
}

KTEST(desktop_root_dialog_creates_and_deletes_an_account_with_roots_password)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    char home[FILE_PATH_MAX];
    KCHECK_EQ(homes_session_begin("ktuser", UID_USER, home), 0);
    session_test_login("ktuser", CRED_USER);
    if (account_there(NEW_ACCOUNT))
        account_delete(NEW_ACCOUNT);
    bool built_in = account_root_password_is_default();
    bool toor_before = account_check_password("root", ACCOUNT_DEFAULT_ROOT_PASSWORD, NULL) == 0;
    bool changed = false;
    step_asking = NULL;
    session_secure_test_program(NULL, 0);   /* the real /bin/login --secure */
    session_secure_start();
    struct process *desktop = start_desktop();
    session_test_desktop_pid(desktop != NULL ? process_pid(desktop) : 0);
    if (desktop != NULL)
        create_delete_body(ktest_ctx, built_in, &changed);

    /* Put back, whatever the body got to. */
    if (step_asking != NULL)
        finish_asking(0);               /* a step a check left half-way */
    for (int i = 0; i < 50 && portals_alive() > 0; i++)
        thread_sleep_ms(100);
    stop_desktop(desktop);
    session_test_desktop_pid(0);
    bool screen_gone = secure_screen_gone(5000);
    if (account_there(NEW_ACCOUNT))
        account_delete(NEW_ACCOUNT);
    int put_back = changed ? account_set_password("root", ACCOUNT_DEFAULT_ROOT_PASSWORD) : 0;
    bool toor_after = account_check_password("root", ACCOUNT_DEFAULT_ROOT_PASSWORD, NULL) == 0;
    session_test_forget();
    homes_session_begin("root", UID_ROOT, home);    /* the tests' own session again */

    KCHECK(desktop != NULL);
    KCHECK(screen_gone);
    KCHECK_EQ(put_back, 0);
    KCHECK(!toor_before || toor_after); /* left as found: later tests log in with "toor" */
}

/* The live Task Managers started as root by nobody (rootrun's detached
 * start), their pids in `pids`. */
static size_t root_started(int64_t *pids, size_t max)
{
    static struct process_info list[256];
    size_t n = process_snapshot(list, 256), found = 0;
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i].name, "taskmgr") == 0 && list[i].state == PROCESS_ALIVE &&
            list[i].uid == UID_ROOT && list[i].parent_pid == 0 && found < max)
            pids[found++] = list[i].pid;
    return found;
}

static void kill_root_started(void)
{
    int64_t pids[16];
    size_t n = root_started(pids, 16);
    for (size_t i = 0; i < n; i++) {
        struct process *p = process_find(pids[i]);
        if (p != NULL) {
            process_kill(p);
            process_put(p);
        }
    }
}

KTEST(desktop_root_dialog_runs_a_system_program_as_root)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    /* What is seen is kept and checked at the end, after the desktop is
     * stopped and root's password put back: a failed check must not leave
     * them behind for the tests after this one. */
    char home[FILE_PATH_MAX];
    KCHECK_EQ(homes_session_begin("ktuser", UID_USER, home), 0);
    session_test_login("ktuser", CRED_USER);
    static struct event_follow followed;
    memset(&followed, 0, sizeof followed);
    followed.after = security_events_last();
    bool toor_before = account_check_password("root", ACCOUNT_DEFAULT_ROOT_PASSWORD, NULL) == 0;
    /* Put back at the end whenever this test changed it (not only when it
     * was the built-in one): see the test above. */
    bool changed = account_check_password("root", ROOT_TEST_PASSWORD, NULL) != 0;
    bool password_set = !changed || account_set_password("root", ROOT_TEST_PASSWORD) == 0;
    kill_root_started();
    session_secure_test_program(NULL, 0);   /* the real /bin/login --secure */
    session_secure_start();
    struct process *desktop = start_desktop();
    session_test_desktop_pid(desktop != NULL ? process_pid(desktop) : 0);
    int64_t pids[16];
    bool missing_shown = false;         /* K1363's step, first (K1520) */
    int64_t missing_screen = 1;
    int missing_code = -1;

    /* K1363, first (K1520): an install of a package the person can't
     * read (none there) is not refused by the desktop at once (it no
     * longer opens the file on its screen's thread): the dialog shows,
     * reads it as the person, says why it can't be installed, asks
     * nothing (no secure screen); Esc closes it and the program hears
     * -EIO (exit 11). It is a no for the desktop's back-off, so the Run
     * step below waits 16 s before its dialog comes (dialog_up). */
    if (desktop != NULL) {
        struct process *asking = ask("1", "/tmp/kt-no-such-package.kapp", false);
        missing_shown = asking != NULL && dialog_up();
        missing_screen = session_secure_test_screen_pid();
        tap(KEY_ESCAPE);
        missing_code = finish(asking, 10000);
        follow_events(&followed);
    }

    /* Refused in the window before anything is asked: a path trick, an
     * installed app's program, an allowed program with a test switch. No
     * secure screen; typing and Enter start nothing; Esc closes it and
     * the program hears -EPERM (exit 13). */
    static const char *const refused[] = { "/bin/../tmp/x", "/InstalledApps/snake/snake",
                                           "/bin/files --selftest" };
    int refused_code[3] = { -1, -1, -1 };
    size_t refused_started[3] = { 99, 99, 99 };
    bool refused_shown[3] = { false, false, false };
    int64_t refused_by[3] = { 0, 0, 0 };    /* the dialog that logged each */
    int64_t refused_screen[3] = { 1, 1, 1 };
    for (size_t i = 0; i < 3 && desktop != NULL; i++) {
        struct process *asking = ask("5", refused[i], false);
        refused_shown[i] = asking != NULL && dialog_up();
        refused_by[i] = portal_pid();
        refused_screen[i] = session_secure_test_screen_pid();
        type(ROOT_TEST_PASSWORD);
        tap(KEY_ENTER);
        thread_sleep_ms(1500);
        tap(KEY_ESCAPE);
        refused_code[i] = finish(asking, 10000);
        refused_started[i] = root_started(pids, 16);
        follow_events(&followed);
    }

    /* Allowed: started as root, detached; the program hears 0 when it has
     * started (the dialog doesn't wait for it to end). */
    bool shown = false;
    size_t started = 0, after = 0;
    struct cred c = { 99, 99, 99 };
    int64_t parent = -1;
    char cwd[FILE_PATH_MAX] = "";
    int code = -1;
    if (desktop != NULL) {
        struct process *asking = ask("5", "/bin/taskmgr", false);
        shown = asking != NULL && dialog_up() && secure_screen_ready();
        attention_key();
        type(ROOT_TEST_PASSWORD);
        tap(KEY_ENTER);
        for (int waited = 0; waited < 100 && started == 0; waited++) {
            started = root_started(pids, 16);
            if (started == 0)
                thread_sleep_ms(100);
        }
        if (started == 1) {
            struct process *p = process_find(pids[0]);
            if (p != NULL) {
                c = process_cred(p);
                parent = process_parent_pid(p);
                process_get_cwd(p, cwd);
                process_put(p);
            }
        }
        thread_sleep_ms(1500);          /* the window shows it started */
        tap(KEY_ESCAPE);
        code = finish(asking, 10000);
        after = root_started(pids, 16);   /* runs on after the dialog */
        follow_events(&followed);
    }
    kill_root_started();

    for (int i = 0; i < 50 && portals_alive() > 0; i++)
        thread_sleep_ms(100);
    int portals = portals_alive();
    stop_desktop(desktop);
    session_test_desktop_pid(0);
    int put_back = changed ? account_set_password("root", ACCOUNT_DEFAULT_ROOT_PASSWORD) : 0;
    bool toor_after = account_check_password("root", ACCOUNT_DEFAULT_ROOT_PASSWORD, NULL) == 0;
    session_test_forget();
    /* The security log: each refusal whole (the dialog hands it to the
     * kernel, LOGIN_ROOT_JOB_REFUSED, which logs it with its rule - the
     * argument's refusal too, K539 final review) and the start. */
    follow_events(&followed);
    int refusals = 0, starts = 0, refusals_of[3] = { 0, 0, 0 };
    bool trick = false, switch_logged = false, switch_rule = false, as_try = false;
    for (size_t i = 0; i < followed.count; i++) {
        const struct security_event *e = &followed.kept[i];
        const char *d = e->detail;
        if (strstr(d, "refused a root task, ") == d) {
            refusals++;
            for (size_t k = 0; k < 3; k++)
                if (refused_by[k] != 0 && e->pid == refused_by[k])
                    refusals_of[k]++;
        }
        /* Not a command line the dialog reads (".."): the whole line. */
        if (strstr(d, "refused argument 1: /bin/../tmp/x") != NULL)
            trick = true;
        if (strstr(d, "refused argument 1: --selftest") != NULL)
            switch_logged = true;
        if (strstr(d, "refused rule (part 1 of") != NULL && strstr(d, "test switches") != NULL)
            switch_rule = true;
        if (strstr(d, "wrong root password") != NULL || strstr(d, "a wrong root password"))
            as_try = true;
        if (strstr(d, "started as root, detached") != NULL)
            starts++;
    }
    homes_session_begin("root", UID_ROOT, home);    /* the tests' own session again */

    KCHECK(password_set);
    KCHECK(desktop != NULL);
    KCHECK(missing_shown);
    KCHECK_EQ(missing_screen, 0);
    KCHECK_EQ(missing_code, 11);
    for (size_t i = 0; i < 3; i++) {
        KCHECK(refused_shown[i]);
        KCHECK_EQ(refused_screen[i], 0);    /* nothing asked */
        KCHECK_EQ(refused_code[i], 13);
        KCHECK_EQ(refused_started[i], 0u);
    }
    KCHECK(shown);
    KCHECK_EQ(started, 1u);
    KCHECK_EQ(c.uid, UID_ROOT);
    KCHECK_EQ(c.agent, 0u);
    KCHECK_EQ(parent, 0);
    KCHECK_EQ(strcmp(cwd, "/"), 0);
    KCHECK_EQ(code, 0);
    KCHECK_EQ(after, 1u);
    KCHECK_EQ(portals, 0);
    KCHECK_EQ(put_back, 0);
    KCHECK(!toor_before || toor_after);  /* left as found */
    if (followed.cut)
        kprintf("    the security log dropped events before they were read (K810)\n    ");
    KCHECK(!followed.cut);
    KCHECK_EQ(refusals, 3);
    for (size_t k = 0; k < 3; k++) {
        KCHECK(refused_by[k] != 0);
        KCHECK_EQ(refusals_of[k], 1);   /* each dialog logged its own */
    }
    KCHECK(trick && switch_logged && switch_rule);
    KCHECK(!as_try);                    /* an up-front refusal is no password try */
    KCHECK_EQ(starts, 1);
}
