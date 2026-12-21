/*
 * lock_logout_test.c - `lock` and `logout` as programs (G8d stage 4):
 * SYS_LOGIN's LOGIN_LOCK and LOGIN_LOGOUT take the person logged in from
 * a program in the foreground, and refuse the same program in the
 * background (the kernel shell's rule for a window in the background).
 *
 * The programs run as the test's person (ktuser), started by the kernel
 * with or without SPAWN_FOREGROUND; what counts is what the session does,
 * not only what the program says.
 */
#include "test/ktest.h"
#include "session/session.h"
#include "session/secure.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "mm/kheap.h"
#include "lib/panic.h"

static const struct cred ktuser = CRED_USER;

/* Run /bin/NAME as ktuser, in the foreground or not; its exit code. */
static int run_as_person(const char *name, bool foreground)
{
    const char *argv[] = { name };
    struct process *p;
    int err = process_spawn_as(name, argv, 1, NULL, "/", foreground ? SPAWN_FOREGROUND : 0,
                               &ktuser, &p);
    if (err < 0)
        return err;
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    if (foreground)
        process_set_foreground(0);
    return code;
}

KTEST(lock_and_logout_programs_refuse_a_program_in_the_background)
{
    session_test_forget();
    session_test_login("ktuser", ktuser);
    process_set_foreground(0);
    KCHECK_EQ(run_as_person("lock", false), 1);
    KCHECK(!session_locked());
    KCHECK_EQ(run_as_person("logout", false), 1);
    KCHECK(!session_logout_requested());
    KCHECK(session_user(NULL, 0, NULL));
    session_test_forget();
}

KTEST(logout_program_in_the_foreground_ends_the_session)
{
    session_test_forget();
    session_test_login("ktuser", ktuser);
    KCHECK_EQ(run_as_person("logout", true), 0);
    KCHECK(session_logout_requested());
    session_test_forget();
}

/* How many processes named `name` are listed (zombies included). */
static size_t listed_named(const char *name)
{
    enum { MAX = 256 };
    struct process_info *info = kcalloc(MAX, sizeof *info);   /* too big for the stack */
    KASSERT(info != NULL);
    size_t n = process_snapshot(info, MAX);
    size_t found = 0;
    for (size_t i = 0; i < n; i++)
        if (strcmp(info[i].name, name) == 0)
            found++;
    kfree(info);
    return found;
}

KTEST(lock_program_in_the_foreground_locks_the_session)
{
    size_t sleeps_before = listed_named("sleep");
    /* A quiet stand-in for the secure screen: it only has to be there
     * while the lock holds; the session's end stops it. */
    static const char *const quiet[] = { "sleep", "30" };
    session_test_forget();
    session_secure_test_program(quiet, 2);
    session_secure_start();
    session_test_login("ktuser", ktuser);
    KCHECK_EQ(run_as_person("lock", true), 0);
    KCHECK(session_locked());
    /* The session ends: no lock, no hold, the stand-in stopped. */
    session_test_forget();
    uint64_t end = timer_uptime_ms() + 5000;
    while (session_locked() && timer_uptime_ms() < end)
        thread_sleep_ms(20);
    KCHECK(!session_locked());
    /* ...and gone, collected: not still ending while the next test runs
     * (a block test once counted its heap blocks across that end). */
    while (listed_named("sleep") > sleeps_before && timer_uptime_ms() < end)
        thread_sleep_ms(20);
    KCHECK_EQ(listed_named("sleep"), sleeps_before);
    session_secure_test_program(NULL, 0);
}
