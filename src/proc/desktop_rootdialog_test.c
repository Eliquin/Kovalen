/*
 * desktop_rootdialog_test.c - the system's root dialog on a real desktop
 * (TK5c; wm/protocol.h "ROOT WORK", desktop/portal.c, portalk rootask.c,
 * session/rootrun.c).
 *
 * ktuser is logged in (as the session manager would have it) and the
 * desktop runs as them. `wmtest root ...` asks for root work - a second
 * ask while the first is open must be -EBUSY - and this test is the
 * person at the keyboard:
 *
 *   built-in   (only when root still has the built-in password) the
 *              right password is refused (-ENOKEY, said in the window),
 *              then Esc: cancelled, nothing done.
 *   cancel     Esc at once: the program hears -ECANCELED.
 *   create     the new account's password twice, a wrong root password
 *              (refused, the field emptied), then the right one: the
 *              kernel runs `settings --create-account` as root and the
 *              account exists; Esc closes the finished window; the
 *              program hears 0.
 *   delete     the right password: the account is gone; 0 again.
 *
 * No portalk is left at the end. The kernel's own rules (who may call,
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

/* The dialog is up and has had time to draw and give its field the keys. */
static bool dialog_up(void)
{
    for (int waited = 0; waited < 100 && portals_alive() == 0; waited++)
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
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    session_test_desktop_pid(desktop != NULL ? process_pid(desktop) : 0);
    struct process *asking;

    /* Root with the built-in password: the dialog refuses to use it. */
    if (built_in) {
        asking = ask("2", "ktnoapp", false);
        KCHECK(asking != NULL);
        KCHECK(dialog_up());
        type(ACCOUNT_DEFAULT_ROOT_PASSWORD);
        tap(KEY_ENTER);
        thread_sleep_ms(1500);
        KCHECK_EQ(portals_alive(), 1);  /* still asking */
        tap(KEY_ESCAPE);
        KCHECK_EQ(finish(asking, 10000), 10);
        KCHECK_EQ(account_set_password("root", ROOT_TEST_PASSWORD), 0);
    }
    KCHECK_EQ(account_check_password("root", ROOT_TEST_PASSWORD, NULL) == 0 ||
              account_set_password("root", ROOT_TEST_PASSWORD) == 0, true);

    /* Cancel. */
    asking = ask("4", "ktuser", true);
    KCHECK(asking != NULL);
    KCHECK(dialog_up());
    tap(KEY_ESCAPE);
    KCHECK_EQ(finish(asking, 10000), 10);
    KCHECK(account_there("ktuser"));

    /* Create: the new password twice, a wrong root password, the right one. */
    asking = ask("3", NEW_ACCOUNT, false);
    KCHECK(asking != NULL);
    KCHECK(dialog_up());
    type("sunny day");
    tap(KEY_TAB);
    type("sunny day");
    tap(KEY_TAB);
    type("not it");
    tap(KEY_ENTER);
    thread_sleep_ms(3000);              /* checked, refused, and the wait after it */
    KCHECK(!account_there(NEW_ACCOUNT));
    KCHECK_EQ(portals_alive(), 1);
    type(ROOT_TEST_PASSWORD);           /* the field was emptied */
    tap(KEY_ENTER);
    KCHECK(wait_account(NEW_ACCOUNT, true, 30000));
    KCHECK_EQ(account_check_password(NEW_ACCOUNT, "sunny day", NULL), 0);
    thread_sleep_ms(1500);              /* the job's end is seen (100 ms polls) */
    tap(KEY_ESCAPE);
    KCHECK_EQ(finish(asking, 10000), 0);

    /* Delete it again, its home with it. */
    asking = ask("4", NEW_ACCOUNT, true);
    KCHECK(asking != NULL);
    KCHECK(dialog_up());
    type(ROOT_TEST_PASSWORD);
    tap(KEY_ENTER);
    KCHECK(wait_account(NEW_ACCOUNT, false, 30000));
    thread_sleep_ms(1500);
    tap(KEY_ESCAPE);
    KCHECK_EQ(finish(asking, 10000), 0);

    for (int i = 0; i < 50 && portals_alive() > 0; i++)
        thread_sleep_ms(100);
    KCHECK_EQ(portals_alive(), 0);

    stop_desktop(desktop);
    session_test_desktop_pid(0);
    if (account_there(NEW_ACCOUNT))
        account_delete(NEW_ACCOUNT);
    if (built_in)
        KCHECK_EQ(account_set_password("root", ACCOUNT_DEFAULT_ROOT_PASSWORD), 0);
    session_test_forget();
    homes_session_begin("root", UID_ROOT, home);    /* the tests' own session again */
}
