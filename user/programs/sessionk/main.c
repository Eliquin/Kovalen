/*
 * main.c - the session manager's loop (sessionk.h says what it is).
 *
 *   sessionk                  the session manager: initk starts it
 *                             (res/services/sessionk.conf); started by
 *                             anyone else it says so and exits 2
 *   sessionk --selftest       the policy's self-test (exit 0: all passed)
 *   sessionk --check-calls    SYS_SESSION's refusals, as the session
 *                             manager (K462; session_test.c starts it so)
 *
 * For the kernel tests only (src/session/session_test.c), before nothing
 * else: --ready-deadline MS (a shorter wait for "ready") and --once (exit
 * after the first time the console was asked for).
 *
 * Every decision is one line on its standard output, which initk puts in
 * the kernel log as "sessionk: ...".
 */
#include "sessionk.h"
#include "init_client.h"

static struct session_info info;
static uint64_t ready_deadline_ms = SESSIONK_READY_DEADLINE_MS;
static bool run_once;

/* ------------------------------------------------------------ helpers -- */

static int get_info(void)
{
    int err = (int)session_call(SESSION_INFO, (uint64_t)(uintptr_t)&info, 0);
    if (err < 0)
        memset(&info, 0, sizeof info);
    return err;
}

/* Collect ended children (the login screens and desktops are ours). */
static void reap(void)
{
    int code;
    while (wait_any(&code, WAIT_NO_HANG) > 0) {
    }
}

/* The rescue console has the computer: nothing is ours to do, for as
 * long as it runs. */
__attribute__((noreturn)) static void idle_forever(void)
{
    printf("the rescue console has the screen; the session waits\n");
    if (run_once)
        exit(0);
    for (;;) {
        sleep_ms(60000);
        reap();
    }
}

/* SYS_SESSION's -EBUSY can mean "the rescue console runs". */
static void check_rescue(long err)
{
    if (err == -EBUSY && get_info() == 0 && (info.flags & SESSION_RESCUE))
        idle_forever();
}

/* Wait up to `ms` for the process behind `handle` to end: true if it has. */
static bool ended_within(int handle, uint64_t ms)
{
    struct handle_wait w = { .handle = handle, .wanted = HANDLE_READABLE };
    long n = handle_wait(&w, 1, ms);
    return n > 0 && (w.ready & HANDLE_READABLE);
}

/* Wait for it to end, then collect every ended child. No time-out: the
 * desktop and the login screen are our only children and we wait on
 * their handles, so nothing needs a look in between (audit 16 L3: this
 * was a wake-up a second for as long as the desktop ran). An error
 * other than a signal is never spun on. */
static void wait_ended(int handle)
{
    for (;;) {
        struct handle_wait w = { .handle = handle, .wanted = HANDLE_READABLE };
        long n = handle_wait(&w, 1, TIMEOUT_FOREVER);
        if (n > 0 && (w.ready & HANDLE_READABLE))
            break;
        if (n < 0 && n != -EINTR) {
            printf("waiting for process handle %d failed (%s)\n", handle,
                   error_name((int)-n));
            sleep_ms(1000);
        } else if (n > 0 && (w.ready & HANDLE_INVALID)) {
            sleep_ms(1000);             /* (can't happen: our own handle) */
        }
        reap();
    }
    reap();
}

/*
 * Wait for the login screen behind `handle` (process `pid`, started at
 * `started`) to end. It must draw its first frame within the deadline,
 * like the desktop must say "ready": a login screen that hangs before it
 * shows anything would leave a blank screen nobody can log in from. Then
 * it is ended, and true is returned (a broken start). Once it has shown
 * itself it may wait for a person as long as it takes.
 */
static bool wait_login(int handle, int64_t pid, uint64_t started)
{
    for (;;) {
        if (ended_within(handle, 250))
            return false;
        reap();
        if (get_info() == 0 && (info.flags & SESSION_LOGIN_SHOWN) && info.login_pid == pid)
            break;
        if (uptime_ms() - started >= ready_deadline_ms) {
            printf("the login screen (process %ld) showed nothing within %lu ms; ending it\n",
                   (long)pid, (unsigned long)ready_deadline_ms);
            process_end(pid);
            wait_ended(handle);
            return true;
        }
    }
    wait_ended(handle);
    return false;
}

/* The console, and wait for it (again after a signal). */
static long console(unsigned mode, const char *message)
{
    long r = session_call(SESSION_CONSOLE, mode, (uint64_t)(uintptr_t)message);
    while (r == -EINTR)
        r = session_call(SESSION_CONSOLE, SESSION_CONSOLE_WAIT, 0);
    check_rescue(r);
    if (run_once) {
        printf("done (--once): the console was asked for, result %ld\n", r);
        exit(0);
    }
    return r;
}

/* Tell initk we are up (ready = "notify"). Without initk (the tests):
 * nothing to tell. */
static void say_ready(void)
{
    struct init_request rq;
    struct init_reply reply;
    memset(&rq, 0, sizeof rq);
    rq.op = INIT_MSG_READY;
    (void)init_client_call(&rq, &reply, 1000);
}

/* -------------------------------------------------------- the desktop -- */

/*
 * The person's desktop until it ends for good: started, watched for
 * "ready", started again after a crash. `handle` >= 0: one that already
 * runs (picked up after sessionk was restarted), started at `started`.
 * Returns why it ended for good.
 */
static enum sessionk_verdict desktop_session(int handle, uint64_t started)
{
    struct sessionk_desktop history;
    memset(&history, 0, sizeof history);
    for (;;) {
        if (handle < 0) {
            long h = session_call(SESSION_DESKTOP, 0, 0);
            check_rescue(h);
            if (h < 0) {
                printf("can't start the desktop: %s\n", error_name((int)h));
                return SESSIONK_CANT_START;
            }
            handle = (int)h;
            started = uptime_ms();
        }
        struct process_status st;
        memset(&st, 0, sizeof st);
        process_status(handle, &st);
        int64_t pid = st.pid;

        /* Until it says ready - or the deadline. */
        bool ready = false, timed_out = false, ended = false;
        while (!ready && !ended) {
            ended = ended_within(handle, 250);
            reap();
            if (get_info() == 0 && (info.flags & SESSION_DESKTOP_READY) &&
                info.desktop_pid == pid)
                ready = true;
            if (!ready && !ended && uptime_ms() - started >= ready_deadline_ms) {
                printf("the desktop (process %ld) did not say it was ready within %lu ms; "
                       "ending it\n", (long)pid, (unsigned long)ready_deadline_ms);
                timed_out = true;
                process_end(pid);
                break;
            }
        }
        wait_ended(handle);
        process_status(handle, &st);
        handle_close(handle);
        handle = -1;
        reap();
        get_info();

        struct sessionk_end end = {
            .exit_code = st.exit_code,
            .ended_by = st.ended_by == getpid() ? 0 : st.ended_by,
            .timed_out = timed_out,
            .was_ready = ready || info.desktop_ready_ms != 0,
            .logout_requested = (info.flags & SESSION_LOGOUT_REQUESTED) != 0,
            .now = uptime_ms(),
        };
        char why[160];
        enum sessionk_verdict v = sessionk_desktop_ended(&history, &end, why, sizeof why);
        printf("the desktop (process %ld) %s\n", (long)pid, why);
        if (v != SESSIONK_RESTART)
            return v;
        sleep_ms(SESSIONK_RESTART_DELAY_MS);
    }
}

/* End the session (the kernel ends the person's programs). */
static void end_session(void)
{
    long err = session_call(SESSION_LOGOUT, 0, 0);
    check_rescue(err);
    if (err < 0 && err != -ENOENT)
        printf("can't log out: %s\n", error_name((int)err));
}

/*
 * Someone is logged in: their desktop (or their shell at the console,
 * when the desktop can't run or gave out) until they log out. `handle`
 * as for desktop_session.
 */
static void person_session(int handle, uint64_t started)
{
    for (;;) {
        get_info();
        if (!(info.flags & SESSION_LOGGED_IN)) {
            if (handle >= 0)
                handle_close(handle);
            return;
        }
        char message[SESSION_MESSAGE_MAX];
        enum sessionk_verdict v;
        if (info.desktop_problem[0] != '\0' && handle < 0) {
            v = SESSIONK_CANT_START;
            snprintf(message, sizeof message, "The desktop can't run here: %s.\n"
                     "You are at the console; 'logout' logs you out.", info.desktop_problem);
        } else {
            v = desktop_session(handle, started);
            handle = -1;
            sessionk_console_message(v, message, sizeof message);
        }
        if (v == SESSIONK_LOGOUT) {
            end_session();
            return;
        }
        printf("%s's session goes on at the console (the desktop %s)\n", info.user,
               sessionk_verdict_name(v));
        long r = console(SESSION_CONSOLE_CONTINUE, message);
        if (r == SESSION_CONSOLE_DESKTOP) {
            printf("the desktop was asked for at the console\n");
            continue;
        }
        if (r < 0) {
            printf("the console session failed: %s\n", error_name((int)r));
            sleep_ms(1000);
        }
        return;
    }
}

/* ------------------------------------------------------- the main loop -- */

/* sessionk was started again (it crashed, or was restarted): carry on
 * with what is there. */
static void recover(void)
{
    if (info.flags & SESSION_RESCUE)
        idle_forever();
    if (info.flags & SESSION_CONSOLE_RUNNING) {
        printf("picking up: the console runs\n");
        console(SESSION_CONSOLE_WAIT, NULL);
        return;
    }
    if (info.flags & SESSION_LOGIN_RUNNING) {
        printf("picking up: the login screen (process %ld)\n", (long)info.login_pid);
        int64_t pid = info.login_pid;
        int h = process_open(pid);
        struct process_status st;
        if (h >= 0) {
            uint64_t started = uptime_ms();
            if (process_status(h, &st) == 0)
                started = st.start_ms;
            wait_login(h, pid, started);
            handle_close(h);
        }
        reap();
        session_call(SESSION_LOGIN_RESULT, 0, 0);
        return;
    }
    if (info.flags & SESSION_DESKTOP_RUNNING) {
        printf("picking up: %s's desktop (process %ld)\n", info.user, (long)info.desktop_pid);
        int h = process_open(info.desktop_pid);
        struct process_status st;
        uint64_t started = uptime_ms();
        if (h >= 0 && process_status(h, &st) == 0)
            started = st.start_ms;
        person_session(h, started);
    }
}

__attribute__((noreturn)) static void run(void)
{
    struct sessionk_login login;
    memset(&login, 0, sizeof login);
    bool console_only = false;
    recover();
    for (;;) {
        reap();
        long err = get_info();
        if (err < 0) {
            printf("can't ask the kernel: %s\n", error_name((int)err));
            sleep_ms(1000);
            continue;
        }
        if (info.flags & SESSION_RESCUE)
            idle_forever();
        if (info.flags & SESSION_LOGGED_IN) {
            person_session(-1, 0);
            continue;
        }
        bool graphical = !console_only && info.console_reason[0] == '\0';
        if (graphical) {
            long h = session_call(SESSION_LOGIN_SCREEN, 0, 0);
            check_rescue(h);
            bool broken = true;
            if (h < 0) {
                printf("can't start the login screen: %s\n", error_name((int)h));
            } else {
                struct process_status st;
                memset(&st, 0, sizeof st);
                process_status((int)h, &st);
                uint64_t started = uptime_ms();
                bool hung = wait_login((int)h, st.pid, started);
                memset(&st, 0, sizeof st);
                process_status((int)h, &st);
                handle_close((int)h);
                reap();
                long r = session_call(SESSION_LOGIN_RESULT, 0, 0);
                if (r == 1)
                    continue;           /* their session: above */
                char how[64];
                describe_exit_code(st.exit_code, how, sizeof how);
                broken = hung || EXIT_IS_CRASH(st.exit_code);
                printf("the login screen ended without a login (%s)\n", how);
            }
            switch (sessionk_login_ended(&login, broken, uptime_ms())) {
            case SESSIONK_LOGIN_AGAIN:
                sleep_ms(SESSIONK_RESTART_DELAY_MS);
                continue;
            case SESSIONK_LOGIN_CONSOLE:
                printf("the login screen keeps failing; the login is at the console from now "
                       "on\n");
                console_only = true;
                break;
            case SESSIONK_LOGIN_CONSOLE_ONCE:
                printf("the login is at the console this once\n");
                break;
            }
        } else {
            static bool said;
            if (!said)
                printf("the login is at the console: %s\n",
                       console_only ? "the login screen kept failing" : info.console_reason);
            said = true;
        }
        long r = console(SESSION_CONSOLE_LOGIN, NULL);
        if (r < 0) {
            printf("the console login failed: %s\n", error_name((int)r));
            sleep_ms(1000);
        }
        /* SESSION_CONSOLE_DESKTOP: they are logged in - their desktop, above. */
    }
}

int main(int argc, char **argv)
{
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--selftest") == 0 && argc == 2)
            return sessionk_selftest();
        if (strcmp(argv[i], "--check-calls") == 0 && argc == 2)
            return sessionk_check_calls();
        if (strcmp(argv[i], "--once") == 0) {
            run_once = true;
        } else if (strcmp(argv[i], "--ready-deadline") == 0 && i + 1 < argc) {
            const char *text = argv[++i];
            long ms = 0;
            for (; *text >= '0' && *text <= '9' && ms < 10000000; text++)
                ms = ms * 10 + (*text - '0');
            if (ms <= 0 || *text != '\0') {
                printf("sessionk: --ready-deadline needs milliseconds\n");
                return 2;
            }
            ready_deadline_ms = (uint64_t)ms;
        } else {
            printf("usage: sessionk --selftest   check the session policy\n"
                   "(without arguments it is the session manager, started by initk)\n");
            return 2;
        }
    }
    int err = get_info();
    if (err == -EPERM) {
        printf("sessionk: only the session manager that initk starts runs the sessions; "
               "use --selftest\n");
        return 2;
    }
    if (err < 0) {
        printf("sessionk: can't ask the kernel: %s\n", error_name(err));
        return 1;
    }
    say_ready();
    printf("the session manager runs (%s)\n",
           info.console_reason[0] ? "console login" : "graphical login");
    run();
}
