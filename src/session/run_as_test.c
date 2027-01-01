/*
 * run_as_test.c - PROCESS_SPAWN_AS (abi/process.h), the kernel call
 * behind `su` and `sudo` (G8d stage 4), driven by user/programs/
 * runastest the way they use it:
 *
 *   run_as_needs_the_foreground_and_no_agent      the "may I?" probe in
 *                                                 and out of the foreground,
 *                                                 and as an agent
 *   run_as_starts_the_program_as_the_account      the right password: the
 *                                                 child is that account,
 *                                                 with its own environment
 *   run_as_refuses_wrong_builtin_and_service      wrong password, no such
 *                                                 account, the built-in
 *                                                 password, a service account
 *   run_as_refuses_malformed_requests             numbers, environment,
 *                                                 flags, reserved bytes,
 *                                                 strings without an end
 *
 * And SYS_ACCOUNT (the `users` and `passwd NAME` call, session/
 * account_sys.c), through runastest's `account` modes:
 *
 *   account_call_is_roots_and_never_an_agents
 *   account_call_creates_changes_and_deletes_an_account
 *   account_delete_and_a_login_of_it_never_overlap   (K496)
 *   account_call_refuses_malformed_requests
 *
 * Each runs runastest as the test's account (or as root, which types no
 * password), with or without SPAWN_FOREGROUND.
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/accounts.h"
#include "proc/cred.h"
#include "security/agents.h"
#include "session/homes.h"
#include "session/session.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "security/security.h"
#include "abi/security.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "lib/panic.h"
#include "sched/thread.h"

/* runastest's exit codes for refusals (user/programs/runastest.c). */
#define CODE_EACCES    10
#define CODE_ENOKEY    12
#define CODE_EPERM     13
#define CODE_EINVAL    14
#define CODE_EFAULT    15

#define OTHER          "ktrunas"
#define OTHER_PASSWORD "run as test password 1"

/* runastest with `argv` (after its name), as `cred` (agent: `agent`), in
 * the foreground or not; its exit code. */
static int run(const struct cred *cred, uint32_t agent, bool foreground,
               const char *const *args, size_t count)
{
    const char *argv[12] = { "runastest" };
    if (count > 11)
        return -E2BIG;
    for (size_t i = 0; i < count; i++)
        argv[i + 1] = args[i];
    struct process *p = NULL;
    int err = process_spawn_agent("runastest", argv, count + 1, NULL, "/",
                                  foreground ? SPAWN_FOREGROUND : 0, cred,
                                  NULL, NULL, NULL, agent == 0 ? AGENT_INHERIT : agent, &p);
    if (err < 0)
        return err;
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    if (foreground)
        process_set_foreground(0);
    return code;
}

#define RUN(cred, foreground, ...) ({                                         \
    const char *args_[] = { __VA_ARGS__ };                                    \
    run((cred), 0, (foreground), args_, sizeof args_ / sizeof args_[0]);      \
})

static const struct cred ktuser = CRED_USER;

/* A second person with a known password (made once, kept: tests rerun). */
static bool other_account(uint32_t *uid)
{
    struct account_entry e;
    if (account_by_name(OTHER, &e)) {
        *uid = e.uid;
        return account_check_password(OTHER, OTHER_PASSWORD, NULL) == 0;
    }
    if (account_create(OTHER, OTHER_PASSWORD, uid) < 0)
        return false;
    homes_create(OTHER, *uid);
    return true;
}

KTEST(run_as_needs_the_foreground_and_no_agent)
{
    /* -EFAULT for the request at 0 is "yes, you may ask". */
    KCHECK_EQ(RUN(&ktuser, true, "probe"), CODE_EFAULT);
    KCHECK_EQ(RUN(&ktuser, false, "probe"), CODE_EPERM);
    /* With a request, from the background: refused before the password
     * is read (the right one changes nothing). */
    KCHECK_EQ(RUN(&ktuser, false, "as", "ktuser", KTUSER_PASSWORD, "true"), CODE_EPERM);

    /* An agent of ktuser, even in the foreground. */
    uint32_t agent = 0;
    struct account_entry e;
    KCHECK(account_by_name("ktuser", &e));
    if (agent_create("ktrunas-agent", e.uid, UID_ROOT, &agent) == 0) {
        const char *probe[] = { "probe" };
        KCHECK_EQ(run(&ktuser, agent, true, probe, 1), CODE_EACCES);
        const char *as[] = { "as", "ktuser", KTUSER_PASSWORD, "true" };
        KCHECK_EQ(run(&ktuser, agent, true, as, 4), CODE_EACCES);
        agent_remove(agent, UID_ROOT);
    } else {
        KCHECK(!"could not make the test's agent");
    }
}

KTEST(run_as_starts_the_program_as_the_account)
{
    uint32_t uid = 0;
    KCHECK(other_account(&uid));
    /* ktuser runs a program as OTHER with OTHER's password: the child is
     * OTHER, with HOME and USER of OTHER (not ktuser's). */
    KCHECK_EQ(RUN(&ktuser, true, "as", OTHER, OTHER_PASSWORD, "runastest", "whoami", OTHER), 0);
    /* The child's exit code comes back as it is. */
    KCHECK_EQ(RUN(&ktuser, true, "as", OTHER, OTHER_PASSWORD, "runastest", "whoami", "root"),
              1);
    /* Root types none: any password field (here a wrong one) is not
     * looked at, and root reaches a person. */
    struct cred root = CRED_ROOT;
    KCHECK_EQ(RUN(&root, true, "as", OTHER, "", "runastest", "whoami", OTHER), 0);
    /* No such program: the account was right, the start fails. */
    KCHECK_EQ(RUN(&ktuser, true, "as", OTHER, OTHER_PASSWORD, "/bin/no-such-program"), 16);
}

KTEST(run_as_refuses_wrong_builtin_and_service)
{
    uint32_t uid = 0;
    KCHECK(other_account(&uid));
    /* A wrong password, and an account that isn't there: one answer. */
    KCHECK_EQ(RUN(&ktuser, true, "as", OTHER, "not the password", "true"), CODE_EACCES);
    KCHECK_EQ(RUN(&ktuser, true, "as", "ktnobodyhere", "x", "true"), CODE_EACCES);
    /* Root with the built-in password: it opens nothing (sudo, su). */
    if (account_must_change_password("root")) {
        KCHECK_EQ(RUN(&ktuser, true, "as", "root", ACCOUNT_DEFAULT_ROOT_PASSWORD, "true"),
                  CODE_ENOKEY);
    }
    /* A service account: not even root reaches one this way. */
    struct cred root = CRED_ROOT;
    struct account_entry e;
    if (account_by_name("nobody", &e))
        KCHECK_EQ(RUN(&root, true, "as", "nobody", "", "true"), CODE_EPERM);
    for (size_t i = 0; account_at(i, &e); i++) {
        if (e.uid != UID_ROOT && (e.uid < ACCOUNT_FIRST_UID || e.uid == UID_NOBODY)) {
            KCHECK_EQ(RUN(&root, true, "as", e.name, "", "true"), CODE_EPERM);
            break;
        }
    }
}

KTEST(run_as_refuses_malformed_requests)
{
    static const char *const cases[] = { "uid", "env", "flags", "reserved", "name",
                                         "password", "empty" };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        KCHECK_EQ(RUN(&ktuser, true, "raw", cases[i]), CODE_EINVAL);
}

/* ------------------------------------------------------ SYS_ACCOUNT -- */

#define MADE           "ktacctsys"
#define CODE_ENOENT    16
#define CODE_EEXIST    17
#define CODE_EBUSY     18

KTEST(account_call_is_roots_and_never_an_agents)
{
    struct cred root = CRED_ROOT;
    account_delete(MADE);               /* from an earlier, failed run */
    /* Not root: refused, and nothing is made. */
    KCHECK_EQ(RUN(&ktuser, true, "account", "create", MADE, "made pw 1"), CODE_EPERM);
    struct account_entry e;
    KCHECK(!account_by_name(MADE, &e));
    KCHECK_EQ(RUN(&ktuser, true, "account", "password", "ktuser", "x y z w v u"), CODE_EPERM);
    KCHECK_EQ(RUN(&ktuser, true, "account", "delete", "ktuser"), CODE_EPERM);
    /* The status anyone may read; root's built-in password only root. */
    int as_root = RUN(&root, false, "account", "status");
    KCHECK(as_root == 0 || as_root == 1);
    KCHECK_EQ(as_root == 1, account_root_password_is_default());
    KCHECK_EQ(RUN(&ktuser, false, "account", "status"), 0);
    /* An agent: refused by the gate, and by the call itself. */
    KCHECK(account_by_name("ktuser", &e));
    uint32_t agent = 0;
    if (agent_create("ktacct-agent", e.uid, UID_ROOT, &agent) == 0) {
        const char *status[] = { "account", "status" };
        KCHECK_EQ(run(&ktuser, agent, false, status, 2), CODE_EACCES);
        agent_remove(agent, UID_ROOT);
    } else {
        KCHECK(!"could not make the test's agent");
    }
}

KTEST(account_call_creates_changes_and_deletes_an_account)
{
    struct cred root = CRED_ROOT;
    account_delete(MADE);
    KCHECK_EQ(RUN(&root, false, "account", "create", MADE, "made pw 1"), 0);
    struct account_entry e;
    KCHECK(account_by_name(MADE, &e));
    KCHECK_EQ(account_check_password(MADE, "made pw 1", NULL), 0);
    KCHECK_EQ(RUN(&root, false, "account", "create", MADE, "made pw 1"), CODE_EEXIST);
    /* Its password, set by root without the old one. */
    KCHECK_EQ(RUN(&root, false, "account", "password", MADE, "made pw 2"), 0);
    KCHECK_EQ(account_check_password(MADE, "made pw 2", NULL), 0);
    KCHECK_EQ(RUN(&root, false, "account", "password", "ktnosuchacct", "valid password"), CODE_ENOENT);
    /* Root and the person logged in can't be deleted. */
    KCHECK_EQ(RUN(&root, false, "account", "delete", "root"), CODE_EPERM);
    session_test_forget();
    session_test_login(MADE, (struct cred){ e.uid, e.gid, 0 });
    KCHECK_EQ(RUN(&root, false, "account", "delete", MADE), CODE_EBUSY);
    session_test_forget();
    KCHECK(account_by_name(MADE, &e));
    /* Deleted, its home deleted too. */
    KCHECK_EQ(RUN(&root, false, "account", "delete", MADE, "home"), 0);
    KCHECK(!account_by_name(MADE, &e));
    KCHECK_EQ(RUN(&root, false, "account", "delete", MADE), CODE_ENOENT);
}

/*
 * K496: a login whose password was checked races a delete of its account.
 * The delete's hook runs between its "not logged in" check and the
 * delete, and starts the login's commit on a thread of its own: the
 * commit must not log in while the delete is underway (its home would be
 * deleted under it). K501: the delete no longer holds the login gate over
 * its slow part, so the commit is refused AT ONCE (the account is being
 * deleted), never kept waiting - and a login of another account (root
 * here) commits meanwhile: nothing stalls behind a delete.
 */
struct delete_race {
    struct cred who;
    volatile bool done;
    volatile bool committed;
    bool done_while_deleting;
    bool other_committed;               /* root's login, during the delete */
    struct thread *thread;
};
static struct delete_race delete_race;

static int delete_race_login(void *argument)
{
    struct delete_race *race = argument;
    race->committed = session_test_login_commit(MADE, race->who);
    __atomic_store_n(&race->done, true, __ATOMIC_RELEASE);
    return 0;
}

static void delete_race_hook(const char *name)
{
    if (strcmp(name, MADE) != 0)
        return;
    delete_race.thread = thread_create("kt-delete-race", delete_race_login, &delete_race);
    if (delete_race.thread == NULL)
        return;
    /* The refusal comes at once; 2 s is only a bound for a slow host. */
    for (int i = 0; i < 200 && !__atomic_load_n(&delete_race.done, __ATOMIC_ACQUIRE); i++)
        thread_sleep_ms(10);
    delete_race.done_while_deleting = __atomic_load_n(&delete_race.done, __ATOMIC_ACQUIRE);
    /* Another account's login is not held up by the delete. */
    delete_race.other_committed = session_test_login_commit("root", CRED_ROOT);
    session_test_forget();
}

KTEST(account_delete_and_a_login_of_it_never_overlap)
{
    struct cred root = CRED_ROOT;
    session_test_forget();
    account_delete(MADE);
    KCHECK_EQ(RUN(&root, false, "account", "create", MADE, "made pw 1"), 0);
    struct account_entry e;
    KCHECK(account_by_name(MADE, &e));
    struct cred who = { e.uid, e.gid, 0 };
    /* The commit itself: a wrong uid (another account of the name) is
     * refused; the right one logs in. */
    KCHECK(!session_test_login_commit(MADE, (struct cred){ e.uid + 1, e.gid, 0 }));
    KCHECK(!session_user(NULL, 0, NULL));
    KCHECK(session_test_login_commit(MADE, who));
    KCHECK(session_user(NULL, 0, NULL));
    session_test_forget();

    memset(&delete_race, 0, sizeof delete_race);
    delete_race.who = who;
    session_test_delete_hook(delete_race_hook);
    int code = RUN(&root, false, "account", "delete", MADE, "home");
    session_test_delete_hook(NULL);
    KCHECK_EQ(code, 0);
    KCHECK(delete_race.thread != NULL);
    if (delete_race.thread != NULL)
        thread_join(delete_race.thread);
    KCHECK(delete_race.done_while_deleting);    /* refused at once, not waiting */
    KCHECK(!delete_race.committed);
    KCHECK(delete_race.other_committed);
    KCHECK(!session_user(NULL, 0, NULL));
    KCHECK(!account_by_name(MADE, &e));
    /* Deleted after its password was checked: no login either. */
    KCHECK(!session_test_login_commit(MADE, who));
    /* K499: made again with the same name (inside such a login's window),
     * it gets another uid - never the old one - so the login checked
     * against the old account's password is still refused. */
    KCHECK_EQ(RUN(&root, false, "account", "create", MADE, "made pw 2"), 0);
    struct account_entry again;
    KCHECK(account_by_name(MADE, &again));
    KCHECK(again.uid != e.uid && again.uid > e.uid);
    KCHECK(!session_test_login_commit(MADE, who));
    KCHECK(!session_user(NULL, 0, NULL));
    KCHECK_EQ(RUN(&root, false, "account", "delete", MADE, "home"), 0);
    session_test_forget();
}

KTEST(account_call_refuses_malformed_requests)
{
    struct cred root = CRED_ROOT;
    static const char *const cases[] = { "reserved", "name", "password", "flags", "op" };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        KCHECK_EQ(RUN(&root, false, "account", "raw", cases[i]), CODE_EINVAL);
    KCHECK_EQ(RUN(&root, false, "account", "raw", "fault"), CODE_EFAULT);
    struct account_entry e;
    KCHECK(!account_by_name("ktrawacct", &e));
}

/* The whole way: `su` typed into kosh in a terminal window, by termtest
 * running in the foreground as ktuser (the password never shown, the new
 * shell gets the keyboard, `exit` comes back, a wrong one refused). */
KTEST(su_in_a_terminal_window_runs_a_shell_as_the_account)
{
    uint32_t uid = 0;
    KCHECK(other_account(&uid));
    const char *argv[] = { "termtest", "su", OTHER, OTHER_PASSWORD };
    struct process *p = NULL;
    int err = process_spawn_as("termtest", argv, 4, NULL, "/", SPAWN_FOREGROUND, &ktuser, &p);
    KCHECK_EQ(err, 0);
    if (err == 0) {
        int code = -1;
        process_wait(p, &code, false, WAIT_FOREVER);
        process_release(p);
        process_set_foreground(0);
        KCHECK_EQ(code, 0);
    }
}

/* Review fixes (G8d stage 4 review): a desktop program without a
 * terminal is not "in front" for a password; a program the account may
 * not run is not reported as a wrong password; the program's name in a
 * log line can't forge a line. */
#define CODE_ENOEXEC   20
#define CODE_EUNTRUSTED 21

KTEST(run_as_refuses_a_desktop_program_without_a_terminal)
{
    /* A stand-in desktop in the foreground, and runastest as its child. */
    const char *spin[] = { "spin", "sleep" };
    struct process *desktop = NULL;
    KCHECK_EQ(process_spawn_as("spin", spin, 2, NULL, "/", SPAWN_FOREGROUND | SPAWN_HOLD,
                               &ktuser, &desktop), 0);
    if (desktop == NULL)
        return;
    session_test_desktop_pid(process_pid(desktop));
    const char *argv[] = { "runastest", "probe" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_agent("runastest", argv, 2, desktop, "/", 0, &ktuser, NULL, NULL,
                                  NULL, AGENT_INHERIT, &p), 0);
    if (p != NULL) {
        int code = -1;
        process_wait(p, &code, false, WAIT_FOREVER);
        process_release(p);
        KCHECK_EQ(code, CODE_EPERM);
    }
    session_test_desktop_pid(0);
    process_set_foreground(0);
    process_kill(desktop);
    int code = 0;
    process_wait(desktop, &code, false, WAIT_FOREVER);
    process_put(desktop);
    process_release(desktop);
}

KTEST(run_as_a_program_the_account_may_not_run_is_not_a_wrong_password)
{
    uint32_t uid = 0;
    KCHECK(other_account(&uid));
    /* A file outside the trusted places: the exec policy says no, in its
     * own words (-EUNTRUSTED), not as a wrong password. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/tmp/ktrunas-notprog", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f),
              0);
    vfs_close(f);
    vfs_chmod("/tmp/ktrunas-notprog", 0755);
    KCHECK_EQ(RUN(&ktuser, true, "as", OTHER, OTHER_PASSWORD, "/tmp/ktrunas-notprog"),
              CODE_EUNTRUSTED);
    /* A folder is no program: the start's own answer, not the password's. */
    KCHECK_EQ(RUN(&ktuser, true, "as", OTHER, OTHER_PASSWORD, "/bin"), CODE_ENOEXEC);
    vfs_unlink("/tmp/ktrunas-notprog");
}

KTEST(run_as_log_lines_show_no_control_characters)
{
    uint32_t uid = 0;
    KCHECK(other_account(&uid));
    uint64_t before = security_events_last();
    KCHECK_EQ(RUN(&ktuser, true, "as", OTHER, "not it", "a\nforged line"), CODE_EACCES);
    struct security_event *e = kcalloc(16, sizeof *e);
    KASSERT(e != NULL);
    size_t n = security_events_copy(e, 16, before);
    bool seen = false;
    for (size_t i = 0; i < n; i++) {
        if (e[i].kind != SECURITY_EVENT_RUN_AS)
            continue;
        seen = true;
        KCHECK(strchr(e[i].detail, '\n') == NULL);
        KCHECK(strstr(e[i].detail, "a?forged line") != NULL);
    }
    KCHECK(seen);
    kfree(e);
}

/* Audit 13: a program started as another account (su, sudo) is recorded
 * with what it was started with - the path and every argument, from the
 * kernel's own copy - not only "started PROGRAM". */
KTEST(run_as_logs_the_program_and_its_arguments)
{
    uint32_t uid = 0;
    KCHECK(other_account(&uid));
    uint64_t before = security_events_last();
    KCHECK_EQ(RUN(&ktuser, true, "as", OTHER, OTHER_PASSWORD, "runastest", "whoami", OTHER), 0);
    struct security_event *e = kcalloc(32, sizeof *e);
    KASSERT(e != NULL);
    size_t n = security_events_copy(e, 32, before);
    bool header = false, program = false, first = false, second = false;
    for (size_t i = 0; i < n; i++) {
        if (e[i].kind != SECURITY_EVENT_RUN_AS || strcmp(e[i].subject, OTHER) != 0)
            continue;
        header = header || (strstr(e[i].detail, "started as " OTHER " (process ") != NULL &&
                            strstr(e[i].detail, "2 argument(s)") != NULL);
        program = program || strcmp(e[i].detail, "run as program: /bin/runastest") == 0;
        first = first || strcmp(e[i].detail, "run as argument 1: whoami") == 0;
        second = second || strcmp(e[i].detail, "run as argument 2: " OTHER) == 0;
    }
    KCHECK(header);
    KCHECK(program);
    KCHECK(first);
    KCHECK(second);
    kfree(e);
}
