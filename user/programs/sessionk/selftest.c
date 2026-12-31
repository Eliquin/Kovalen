/*
 * selftest.c - `sessionk --selftest`: every way a desktop or a login
 * screen can end, through the policy (policy.c), on a clock the test
 * moves by itself (src/session/session_test.c runs it).
 */
#include "sessionk.h"

static int checks, failed;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failed++;                 \
        printf("  FAILED line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } \
    } while (0)

#define CRASH(vector) (-1100 - (vector))

static struct sessionk_end end_of(int code, uint64_t now)
{
    struct sessionk_end e;
    memset(&e, 0, sizeof e);
    e.exit_code = code;
    e.now = now;
    e.was_ready = true;
    return e;
}

static void how_programs_end(void)
{
    struct sessionk_desktop d;
    char why[160];
    memset(&d, 0, sizeof d);
    struct sessionk_end e = end_of(0, 1000);
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_LOGOUT,
          "exit 0 is the person leaving");
    e = end_of(EXIT_KILLED, 1000);
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_LOGOUT,
          "a plain kill (Ctrl+C) is leaving too");
    e = end_of(1, 1000);
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_FAILED,
          "an error exit is not restarted");
    CHECK(strstr(why, "exit code 1") != NULL || strstr(why, "1") != NULL, "why: %s", why);
    e = end_of(CRASH(14), 1000);
    e.logout_requested = true;
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_LOGOUT,
          "a logout wins over how it ended");
    CHECK(d.crash_count == 0, "a logout is not a crash");
}

static void crashes_after_ready(void)
{
    struct sessionk_desktop d;
    memset(&d, 0, sizeof d);
    char why[160];
    struct sessionk_end e = end_of(CRASH(14), 1000);
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_RESTART, "1st crash");
    e.now = 2000;
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_RESTART, "2nd crash");
    e.now = 3000;
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_GAVE_UP,
          "the 3rd crash within a minute gives up");
    CHECK(strstr(why, "3 times") != NULL, "why: %s", why);

    /* Spread out over more than the window: never too many. */
    memset(&d, 0, sizeof d);
    for (int k = 0; k < 10; k++) {
        e.now = 1000 + (uint64_t)k * 31000;
        CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_RESTART,
              "crash %d, 31 s apart", k);
    }
    CHECK(d.crash_count <= SESSIONK_MAX_CRASHES, "the history stays bounded");
}

static void ended_by_a_task_manager(void)
{
    struct sessionk_desktop d;
    memset(&d, 0, sizeof d);
    char why[160];
    struct sessionk_end e = end_of(EXIT_KILLED, 1000);
    e.ended_by = 42;
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_RESTART,
          "End task on the desktop starts a new one");
    CHECK(strstr(why, "42") != NULL, "why names who: %s", why);
    e.now = 1500;
    sessionk_desktop_ended(&d, &e, why, sizeof why);
    e.now = 2000;
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_GAVE_UP,
          "...but not over and over");
    e = end_of(EXIT_KILLED, 1000);
    e.ended_by = 0;                     /* nobody asked: a plain kill */
    memset(&d, 0, sizeof d);
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_LOGOUT,
          "a kill nobody asked for through a task manager is leaving");
}

/* Audit 16 M1: the kernel's out-of-memory end is not the person leaving -
 * restarted, counted like a crash, and said as it is. */
static void ended_for_lack_of_memory(void)
{
    struct sessionk_desktop d;
    memset(&d, 0, sizeof d);
    char why[160];
    struct sessionk_end e = end_of(EXIT_OUT_OF_MEMORY, 1000);
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_RESTART,
          "out of memory: started again, not a logout");
    CHECK(strstr(why, "out of memory") != NULL, "why: %s", why);
    e.now = 1500;
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_RESTART, "2nd");
    e.now = 2000;
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_GAVE_UP,
          "the 3rd within a minute gives up");
    CHECK(strstr(why, "memory") != NULL, "why: %s", why);
}

static void failed_starts(void)
{
    struct sessionk_desktop d;
    memset(&d, 0, sizeof d);
    char why[160];
    struct sessionk_end e = end_of(CRASH(13), 1000);
    e.was_ready = false;
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_RESTART,
          "a crash before ready: once more");
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_NEVER_READY,
          "twice in a row: given up");
    CHECK(d.crash_count == 0, "a failed start is not counted as a crash");

    /* A start that works in between resets the count. */
    memset(&d, 0, sizeof d);
    sessionk_desktop_ended(&d, &e, why, sizeof why);
    struct sessionk_end ok = end_of(CRASH(13), 5000);       /* ready, then crashed */
    CHECK(sessionk_desktop_ended(&d, &ok, why, sizeof why) == SESSIONK_RESTART, "ready crash");
    CHECK(d.start_failures == 0, "ready resets the failed starts");
    CHECK(sessionk_desktop_ended(&d, &e, why, sizeof why) == SESSIONK_RESTART,
          "one failed start after a good one: once more");

    /* A hang: no "ready" by the deadline. */
    memset(&d, 0, sizeof d);
    struct sessionk_end hang = end_of(EXIT_KILLED, 1000);
    hang.was_ready = false;
    hang.timed_out = true;
    hang.ended_by = 0;
    CHECK(sessionk_desktop_ended(&d, &hang, why, sizeof why) == SESSIONK_RESTART, "1st hang");
    CHECK(sessionk_desktop_ended(&d, &hang, why, sizeof why) == SESSIONK_NEVER_READY,
          "2nd hang: given up");
    CHECK(strstr(why, "ready") != NULL, "why: %s", why);
}

static void login_screen(void)
{
    struct sessionk_login l;
    memset(&l, 0, sizeof l);
    CHECK(sessionk_login_ended(&l, false, 1000) == SESSIONK_LOGIN_CONSOLE_ONCE,
          "closed on purpose: the console this once");
    CHECK(sessionk_login_ended(&l, true, 1000) == SESSIONK_LOGIN_AGAIN, "1st break");
    CHECK(sessionk_login_ended(&l, true, 2000) == SESSIONK_LOGIN_AGAIN, "2nd break");
    CHECK(sessionk_login_ended(&l, true, 3000) == SESSIONK_LOGIN_CONSOLE,
          "the 3rd within a minute: the console from now on");
    memset(&l, 0, sizeof l);
    for (int k = 0; k < 6; k++)
        CHECK(sessionk_login_ended(&l, true, 1000 + (uint64_t)k * 40000) ==
              SESSIONK_LOGIN_AGAIN, "breaks 40 s apart (%d)", k);
}

static void words(void)
{
    char text[SESSION_MESSAGE_MAX];
    sessionk_console_message(SESSIONK_GAVE_UP, text, sizeof text);
    CHECK(strstr(text, "crashed too often") != NULL, "message: %s", text);
    CHECK(strstr(text, "'desktop'") != NULL, "message says how to try again: %s", text);
    CHECK(strlen(text) < SESSION_MESSAGE_MAX, "fits SESSION_CONSOLE");
    CHECK(strcmp(sessionk_verdict_name(SESSIONK_NEVER_READY), "failed while starting") == 0,
          "names");
    CHECK(strcmp(sessionk_verdict_name(SESSIONK_CANT_START), "could not be started") == 0,
          "names");
}

int sessionk_selftest(void)
{
    how_programs_end();
    crashes_after_ready();
    ended_by_a_task_manager();
    ended_for_lack_of_memory();
    failed_starts();
    login_screen();
    words();
    printf("sessionk selftest: %d checks, %d failed\n", checks, failed);
    return failed == 0 ? 0 : 1;
}

/* ------------------------------------------------- SYS_SESSION's rules -- */

int sessionk_check_calls(void)
{
    checks = failed = 0;
    struct session_info info;
    memset(&info, 0xA5, sizeof info);
    CHECK(syscall2(SYS_SESSION, SESSION_INFO, (uint64_t)&info) == 0, "SESSION_INFO");
    /* The control: the call is ours (not -EPERM), so the refusals below
     * are the checks themselves. */
    CHECK(syscall2(SYS_SESSION, SESSION_INFO, 8) == -EFAULT, "SESSION_INFO into page 0");
    CHECK(syscall3(SYS_SESSION, 0, 0, 0) == -EINVAL, "operation 0");
    CHECK(syscall3(SYS_SESSION, 99, 0, 0) == -EINVAL, "an unknown operation");
    CHECK(syscall3(SYS_SESSION, ((uint64_t)1 << 32) | SESSION_INFO, (uint64_t)&info, 0) == -EINVAL,
          "SESSION_INFO with high bits set");
    /* SESSION_CONSOLE's mode and message are checked before anything
     * else: no console starts, nothing waits. */
    CHECK(syscall3(SYS_SESSION, SESSION_CONSOLE, 0, 0) == -EINVAL, "console mode 0");
    CHECK(syscall3(SYS_SESSION, SESSION_CONSOLE, 4, 0) == -EINVAL, "console mode 4");
    CHECK(syscall3(SYS_SESSION, SESSION_CONSOLE, ((uint64_t)1 << 32) | SESSION_CONSOLE_WAIT, 0) ==
          -EINVAL, "console mode with high bits set");
    static char message[SESSION_MESSAGE_MAX + 2];
    memset(message, 'x', sizeof message - 1);
    CHECK(syscall3(SYS_SESSION, SESSION_CONSOLE, SESSION_CONSOLE_CONTINUE, (uint64_t)message) ==
          -EINVAL, "a message longer than SESSION_MESSAGE_MAX");
    CHECK(syscall3(SYS_SESSION, SESSION_CONSOLE, SESSION_CONSOLE_CONTINUE, 8) == -EFAULT,
          "a message in page 0");
    printf("sessionk: %d of %d call checks held\n", checks - failed, checks);
    return failed == 0 ? 0 : 1;
}
