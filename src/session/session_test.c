/*
 * session_test.c - the session (session/session.h): SYS_SESSION's rules,
 * and sessionk - the session manager itself - driving small programs that
 * stand in for the desktop (session_test_desktop): crashing after
 * "ready", crashing before it, never saying it, ended from a task
 * manager. sessionk runs with --once: it ends when it hands the person to
 * the console, which here is the test's runner (the test kernel has no
 * console thread), so the test sees exactly what the person would read.
 */
#include "test/ktest.h"
#include "session/session.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "abi/syscall.h"
#include "abi/session.h"
#include "abi/memory.h"
#include "abi/hwinfo.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"

KTEST(session_finds_the_desktop_on_the_test_machine)
{
    /* The test machine has a screen and the desktop on its boot disk:
     * nothing should stop the session from starting it. */
    KCHECK(session_desktop_unavailable() == NULL);
    KCHECK_STR_EQ(session_desktop_program(), "desktop");
}

KTEST(sessionk_passes_its_selftest)
{
    /* Every way a desktop or a login screen ends, through the policy
     * (user/programs/sessionk/policy.c). */
    const char *argv[] = { "sessionk", "--selftest" };
    struct process *p;
    KCHECK_EQ(process_spawn_flags("sessionk", argv, 2, NULL, "/", 0, &p), 0);
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    KCHECK_EQ(code, 0);
}

/* K462: SYS_SESSION's refusals, asked by the session manager itself
 * (sessionk --check-calls, started as one): unknown operations and
 * modes, high bits, a message too long or out of reach, a bad pointer;
 * none of them changes the session. */
KTEST(the_session_manager_s_calls_refuse_what_is_not_defined)
{
    session_test_forget();
    const char *argv[] = { "sessionk", "--check-calls" };
    struct process *p;
    KCHECK_EQ(process_spawn_flags("sessionk", argv, 2, NULL, "/", SPAWN_SESSION_MANAGER, &p), 0);
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    KCHECK_EQ(code, 0);
    session_test_forget();
}

KTEST(only_the_session_manager_may_ask_for_sessions)
{
    /* Not a process at all (this test thread), and a program that was not
     * started as the session manager - sessionk itself, by hand. */
    struct session_info info;
    KCHECK_EQ(session_syscall(SESSION_INFO, (uint64_t)&info, 0, 0, 0), -EPERM);
    const char *argv[] = { "sessionk" };
    struct process *p;
    KCHECK_EQ(process_spawn_flags("sessionk", argv, 1, NULL, "/", 0, &p), 0);
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    KCHECK_EQ(code, 2);
    /* Only the session's own desktop may say ready. */
    KCHECK_EQ(session_sys_login(LOGIN_READY, NULL, NULL, NULL), -EPERM);
}

/* ---------------------------------------------- sessionk, end to end -- */

static uint32_t console_mode;
static char console_text[SESSION_MESSAGE_MAX + 1];
static int console_calls;

static int record_console(uint32_t mode, const char *message)
{
    console_mode = mode;
    strlcpy(console_text, message != NULL ? message : "", sizeof console_text);
    console_calls++;
    return SESSION_CONSOLE_LOGGED_OUT;
}

struct run {
    int      exit_code;         /* sessionk's                          */
    uint64_t took_ms;
    int64_t  pid;
};

/* sessionk as the session manager, with ktuser logged in and `desktop`
 * standing in for the desktop, until it hands the person to the console
 * (or `limit_ms`). `poke`, if not NULL, runs meanwhile in this thread. */
static struct run run_manager(bool logged_in, const char *const *desktop, size_t desktop_argc,
                              const char *const *login, size_t login_argc,
                              const char *deadline, void (*poke)(struct run *))
{
    struct run r = { -1, 0, 0 };
    console_mode = 0;
    console_text[0] = '\0';
    console_calls = 0;
    session_test_forget();
    if (logged_in)
        session_test_login("ktuser", (struct cred){ UID_USER, UID_USER, 0 });
    session_test_desktop(desktop, desktop_argc);
    session_test_login_program(login, login_argc);
    session_test_console_runner(record_console);

    const char *argv[] = { "sessionk", "--once", "--ready-deadline", deadline };
    size_t argc = deadline != NULL ? 4 : 2;
    struct process *p;
    uint64_t start = timer_uptime_ms();
    int err = process_spawn_flags("sessionk", argv, argc, NULL, "/", SPAWN_SESSION_MANAGER, &p);
    if (err == 0) {
        r.pid = process_pid(p);
        if (poke != NULL)
            poke(&r);
        if (process_wait(p, &r.exit_code, false, timer_deadline_ms(40000)) < 0) {
            process_kill(p);            /* a hang: the checks fail, nothing is left */
            process_wait(p, NULL, false, WAIT_FOREVER);
        }
        process_release(p);
    }
    r.took_ms = timer_uptime_ms() - start;

    session_test_console_runner(NULL);
    session_test_desktop(NULL, 0);
    session_test_login_program(NULL, 0);
    session_test_forget();
    process_set_foreground(0);
    return r;
}

static struct run run_sessionk(const char *const *desktop, size_t desktop_argc,
                               const char *deadline, void (*poke)(struct run *))
{
    return run_manager(true, desktop, desktop_argc, NULL, 0, deadline, poke);
}

KTEST(sessionk_ends_a_login_screen_that_never_shows_itself)
{
    /* spin never draws: a login screen hung before its first frame
     * leaves a blank screen. Ended at the deadline, tried again, and
     * after the third the login is at the console. */
    static const char *const hang[] = { "spin" };
    struct run r = run_manager(false, NULL, 0, hang, 1, "300", NULL);
    KCHECK_EQ(r.exit_code, 0);
    KCHECK_EQ(console_calls, 1);
    KCHECK_EQ(console_mode, SESSION_CONSOLE_LOGIN);
    KCHECK(r.took_ms >= 300 * 3);
    KCHECK(r.took_ms < 15000);
}

static bool running(int64_t pid)
{
    static struct process_entry list[64];
    size_t count = process_list(list, 64, 0);
    for (size_t i = 0; i < count; i++)
        if (list[i].pid == pid)
            return list[i].state == PROCESS_ENTRY_RUNNING;
    return false;
}

static int64_t shown_pid;
static bool shown_kept;

/* The real login screen: once shown it may wait past the deadline. */
static void watch_the_login(struct run *r)
{
    uint64_t start = timer_uptime_ms();
    for (int i = 0; i < 1000 && (shown_pid = session_test_login_shown()) == 0; i++)
        thread_sleep_ms(10);
    while (timer_uptime_ms() - start < 3000)
        thread_sleep_ms(50);
    shown_kept = shown_pid != 0 && running(shown_pid) && session_test_login_shown() == shown_pid;
    process_end(NULL, r->pid);          /* sessionk; then the login screen */
    if (shown_pid != 0)
        process_end(NULL, shown_pid);
}

KTEST(sessionk_lets_a_shown_login_screen_wait)
{
    shown_pid = 0;
    shown_kept = false;
    run_manager(false, NULL, 0, NULL, 0, "1500", watch_the_login);
    KCHECK(shown_pid > 0);
    KCHECK(shown_kept);
}

KTEST(sessionk_gives_up_on_a_desktop_that_keeps_crashing)
{
    /* It says "ready" each time, then crashes: a working desktop that
     * crashes is restarted - but not a 3rd time within a minute. */
    static const char *const crash[] = { "crashme", "ready-null" };
    struct run r = run_sessionk(crash, 2, NULL, NULL);
    KCHECK_EQ(r.exit_code, 0);
    KCHECK_EQ(console_calls, 1);
    KCHECK_EQ(console_mode, SESSION_CONSOLE_CONTINUE);
    KCHECK(strstr(console_text, "crashed too often") != NULL);
    /* Three runs, with a pause before each restart. */
    KCHECK(r.took_ms >= 400 * 2);
    KCHECK(r.took_ms < 30000);
}

KTEST(sessionk_tells_a_failed_start_from_a_crash_after_ready)
{
    /* Crashes before it ever says "ready": a broken start, tried twice
     * and then given up - not restarted as often as a working one. */
    static const char *const crash[] = { "crashme", "null" };
    struct run r = run_sessionk(crash, 2, NULL, NULL);
    KCHECK_EQ(r.exit_code, 0);
    KCHECK_EQ(console_mode, SESSION_CONSOLE_CONTINUE);
    KCHECK(strstr(console_text, "failed while starting") != NULL);
    KCHECK(r.took_ms >= 400);
    KCHECK(r.took_ms < 15000);
}

KTEST(sessionk_ends_a_desktop_that_never_says_ready)
{
    /* spin runs forever and never says "ready": a hang while starting.
     * It is ended at the deadline, tried once more, then given up. */
    static const char *const hang[] = { "spin" };
    struct run r = run_sessionk(hang, 1, "300", NULL);
    KCHECK_EQ(r.exit_code, 0);
    KCHECK_EQ(console_mode, SESSION_CONSOLE_CONTINUE);
    KCHECK(strstr(console_text, "failed while starting") != NULL);
    KCHECK(r.took_ms >= 300 * 2);
    KCHECK(r.took_ms < 15000);
}

/* The running stand-in desktop: a `spin` in the foreground, newer than
 * `after`, not the one `not`; 0 if none within 5 s. */
static int64_t wait_for_desktop(int64_t after)
{
    static struct process_entry list[64];
    for (int tries = 0; tries < 500; tries++) {
        size_t count = process_list(list, 64, 0);
        for (size_t i = 0; i < count; i++)
            if (list[i].pid > after && strcmp(list[i].name, "spin") == 0 &&
                list[i].state == PROCESS_ENTRY_RUNNING &&
                (list[i].flags & PROCESS_ENTRY_FOREGROUND))
                return list[i].pid;
        thread_sleep_ms(10);
    }
    return 0;
}

static int64_t ended_pids[3];

/* "End task" on the desktop three times: started again twice, then
 * given up on - something that ends it over and over is no reason to
 * loop forever. */
static void end_it_from_a_task_manager(struct run *r)
{
    int64_t after = r->pid;
    for (int k = 0; k < 3; k++) {
        int64_t pid = wait_for_desktop(after);
        ended_pids[k] = pid;
        if (pid == 0 || process_end(NULL, pid) != 0)
            return;
        after = pid;
    }
}

KTEST(sessionk_starts_a_desktop_ended_from_a_task_manager_again)
{
    static const char *const sleeper[] = { "spin", "sleep" };
    memset(ended_pids, 0, sizeof ended_pids);
    struct run r = run_sessionk(sleeper, 2, NULL, end_it_from_a_task_manager);
    KCHECK_EQ(r.exit_code, 0);
    KCHECK(ended_pids[0] > 0);
    KCHECK(ended_pids[1] > ended_pids[0]);      /* started again */
    KCHECK(ended_pids[2] > ended_pids[1]);      /* ...and again */
    KCHECK_EQ(console_mode, SESSION_CONSOLE_CONTINUE);
    KCHECK(strstr(console_text, "crashed too often") != NULL);
}

/* Audit 16 M1: the kernel ends the desktop for lack of memory, three
 * times, as its out-of-memory path does (process_kill_because with
 * EXIT_OUT_OF_MEMORY). Each time a new desktop is started - the person
 * is not logged out (which would end every program they run) - and the
 * third within a minute is given up on like a crash. */
static int64_t oom_pids[3];

static void end_it_for_lack_of_memory(struct run *r)
{
    int64_t after = r->pid;
    for (int k = 0; k < 3; k++) {
        int64_t pid = wait_for_desktop(after);
        oom_pids[k] = pid;
        struct process *p = pid != 0 ? process_find(pid) : NULL;
        if (p == NULL)
            return;
        int err = process_kill_because(p, EXIT_OUT_OF_MEMORY);
        process_put(p);
        if (err != 0)
            return;
        after = pid;
    }
}

KTEST(sessionk_starts_a_desktop_the_kernel_ended_for_memory_again)
{
    static const char *const sleeper[] = { "spin", "sleep" };
    memset(oom_pids, 0, sizeof oom_pids);
    struct run r = run_sessionk(sleeper, 2, NULL, end_it_for_lack_of_memory);
    KCHECK_EQ(r.exit_code, 0);
    KCHECK(oom_pids[0] > 0);
    KCHECK(oom_pids[1] > oom_pids[0]);          /* started again, not logged out */
    KCHECK(oom_pids[2] > oom_pids[1]);
    KCHECK_EQ(console_mode, SESSION_CONSOLE_CONTINUE);
    KCHECK(strstr(console_text, "crashed too often") != NULL);
}

/* Audit 16 L3: while the desktop runs, sessionk sleeps - it waits on the
 * desktop's handle with no time-out (it used to wake once a second to
 * collect children it doesn't have). Counted by the kernel's own wake-up
 * counters over 5 s, as desktop_idle_test.c does for the desktop. */
static uint64_t idle_wakeups;
static bool idle_measured;

static bool wakeups_of(int64_t pid, uint64_t *wakeups)
{
    struct hwinfo_app_energy *e = kzalloc(sizeof *e);
    if (e == NULL)
        return false;
    process_energy_snapshot(e, 0, true);
    bool found = false;
    for (uint32_t i = 0; i < e->count; i++)
        if (e->apps[i].pid == pid) {
            *wakeups = e->apps[i].wakeups;
            found = true;
        }
    kfree(e);
    return found;
}

static void measure_sessionk_idle(struct run *r)
{
    int64_t desktop = wait_for_desktop(r->pid);
    if (desktop != 0) {
        thread_sleep_ms(1000);          /* settled: waiting on the desktop */
        uint64_t w0 = 0, w1 = 0;
        bool a = wakeups_of(r->pid, &w0);
        thread_sleep_ms(5000);
        bool b = wakeups_of(r->pid, &w1);
        idle_measured = a && b;
        idle_wakeups = w1 - w0;
    }
    process_end(NULL, r->pid);          /* sessionk; then its desktop */
    if (desktop != 0)
        process_end(NULL, desktop);
}

KTEST(sessionk_sleeps_while_the_desktop_runs)
{
    static const char *const sleeper[] = { "spin", "ready" };   /* says ready */
    idle_wakeups = 0;
    idle_measured = false;
    run_sessionk(sleeper, 2, NULL, measure_sessionk_idle);
    kprintf("    idle sessionk: %llu wake-ups in 5 s\n", (unsigned long long)idle_wakeups);
    KCHECK(idle_measured);
    KCHECK(idle_wakeups <= 1);
}

/* ------------------------------------------------- the logout's /tmp -- */

/* A logout empties /tmp only once every program of the session is gone:
 * one still running could keep adding files, or hold one open, and the
 * next person would find the rest (session.c, empty_tmp). Here a `spin
 * sleep` the logout counts but never tells to end (session_test_
 * unstoppable) - a program that does not end when told: the logout still
 * ends the session, after its wait (END_WAIT_MS), and /tmp keeps its
 * file. Results are taken first; the checks come after the clean-up (a
 * KCHECK returns). */
#define KEPT_FILE "/tmp/ktlogout-kept"
KTEST(logout_keeps_tmp_while_a_program_of_the_session_still_runs)
{
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(KEPT_FILE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f), 0);
    vfs_close(f);
    const char *argv[] = { "spin", "sleep" };
    struct process *p;
    int spawned = process_spawn("spin", argv, 2, NULL, &p);
    if (spawned != 0) {
        vfs_unlink(KEPT_FILE);
        KCHECK_EQ(spawned, 0);
    }
    session_test_unstoppable(p->pid);
    session_test_login("ktlogout", (struct cred){ .uid = 1000, .gid = 1000 });

    uint64_t start = timer_uptime_ms();
    int64_t logged_out = session_test_logout();
    uint64_t took = timer_uptime_ms() - start;
    bool someone_after = session_user(NULL, 0, NULL);
    struct file_info info;
    bool kept = vfs_stat(KEPT_FILE, &info) == 0;
    int status = -1;
    bool still_running = process_wait(p, &status, false, timer_ticks()) == -ETIMEDOUT;

    session_test_unstoppable(0);
    session_test_forget();
    process_kill(p);
    process_wait(p, NULL, false, WAIT_FOREVER);
    process_release(p);
    vfs_unlink(KEPT_FILE);

    KCHECK_EQ(logged_out, 0);
    KCHECK(!someone_after);                 /* the session ended all the same */
    KCHECK(still_running);                  /* (the stand-in really ran on)   */
    KCHECK(took >= 3000);                   /* it waited (END_WAIT_MS, 3 s)    */
    KCHECK(kept);                           /* and /tmp was left as it was    */
}
