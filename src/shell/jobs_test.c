/*
 * jobs_test.c - the shell's process commands (jobs.c): kill stops a
 * program politely or with -9 at once, nice changes its priority, suspend
 * and resume pause it - each only for its owner or root, never process 1
 * or the security service, as the kernel's own rules for programs.
 */
#include "test/ktest.h"
#include "lib/panic.h"
#include "shell/jobs.h"
#include "shell/complete.h"
#include "shell/common.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "security/security.h"
#include "shell/shell.h"
#include "input/input.h"
#include "input/tty.h"
#include "abi/input.h"
#include "mm/kheap.h"

/* `spin` (runs until stopped) as `who`; NULL if it couldn't start. */
static struct process *start_spin(struct cred who)
{
    const char *argv[] = { "spin" };
    struct process *p;
    if (process_spawn_as("spin", argv, 1, NULL, "/", 0, &who, &p) != 0)
        return NULL;
    return p;
}

static bool ends_within(struct process *p, uint64_t ms, int *code)
{
    return process_wait(p, code, false, timer_deadline_ms(ms)) == 0;
}

static void stop(struct process *p)
{
    process_kill(p);
    process_wait(p, NULL, false, WAIT_FOREVER);
    process_release(p);
}

static void command(void (*fn)(const char *), int64_t pid, const char *extra)
{
    char line[64];
    ksnprintf(line, sizeof line, "%ld%s", (long)pid, extra);
    fn(line);
}

KTEST(shell_kill_stops_politely_or_at_once)
{
    struct process *a = start_spin(CRED_ROOT), *b = start_spin(CRED_ROOT);
    KCHECK(a != NULL && b != NULL);
    if (a == NULL || b == NULL)
        return;
    int code;
    command(cmd_kill, process_pid(a), "");                  /* SIGTERM */
    KCHECK(ends_within(a, 10000, &code));
    KCHECK(process_ended_by(a) == 0 || process_ended_by(a) == -1 || code != 0);
    process_release(a);
    char line[32], said[160], expected[80];
    ksnprintf(line, sizeof line, "-9 %ld", (long)process_pid(b));
    kprintf_capture(said, sizeof said);
    cmd_kill(line);                                         /* at once */
    kprintf_capture(NULL, 0);
    /* It says which program, and what happened to it. */
    ksnprintf(expected, sizeof expected, "Process %ld (spin) was stopped at once.\n",
              (long)process_pid(b));
    KCHECK_STR_EQ(said, expected);
    KCHECK(ends_within(b, 2000, &code));
    process_release(b);
}

KTEST(shell_process_commands_are_for_the_owner_or_root)
{
    struct process *roots = start_spin(CRED_ROOT), *mine = start_spin(CRED_USER);
    KCHECK(roots != NULL && mine != NULL);
    if (roots == NULL || mine == NULL)
        goto out;
    struct cred before = cred_set_current(CRED_USER);
    /* Root's program: untouched. */
    command(cmd_nice, process_pid(roots), " idle");
    KCHECK_EQ(process_priority(roots), SCHED_PRIORITY_NORMAL);
    command(cmd_suspend, process_pid(roots), "");
    KCHECK(!process_is_suspended(roots));
    command(cmd_kill, process_pid(roots), "");
    int code;
    KCHECK(!ends_within(roots, 300, &code));
    /* Their own: lower, not above normal; pause and run again. */
    command(cmd_nice, process_pid(mine), " low");
    KCHECK_EQ(process_priority(mine), SCHED_PRIORITY_LOW);
    command(cmd_nice, process_pid(mine), " high");
    KCHECK_EQ(process_priority(mine), SCHED_PRIORITY_LOW);
    command(cmd_suspend, process_pid(mine), "");
    KCHECK(process_is_suspended(mine));
    command(cmd_resume, process_pid(mine), "");
    KCHECK(!process_is_suspended(mine));
    /* Process 1 and nonsense: refused, nothing breaks. */
    cmd_kill("1");
    cmd_nice("nosuchprogram low");
    cmd_suspend("");
    cred_set_current(before);
    /* Root may raise it. */
    command(cmd_nice, process_pid(mine), " high");
    KCHECK_EQ(process_priority(mine), SCHED_PRIORITY_HIGH);
out:
    if (roots != NULL)
        stop(roots);
    if (mine != NULL)
        stop(mine);
}

KTEST(shell_run_says_it_started_and_how_it_ended)
{
    static char said[512];
    kprintf_capture(said, sizeof said);
    cmd_run("hello");
    kprintf_capture(NULL, 0);
    KCHECK(strncmp(said, "Started hello (process ", 23) == 0);
    const char *end = strstr(said, "\nhello (process ");
    KCHECK(end != NULL && strstr(end, ") finished\n") != NULL);

    /* A usage error: the exit code, said in words. */
    kprintf_capture(said, sizeof said);
    cmd_run("taskmgr --no-such-option");
    kprintf_capture(NULL, 0);
    KCHECK(strncmp(said, "Started taskmgr (process ", 25) == 0);
    KCHECK(strstr(said, ") ended with exit code 2 (it reports a problem)\n") != NULL);

    /* No such program: nothing started. */
    kprintf_capture(said, sizeof said);
    cmd_run("nosuchprogram");
    kprintf_capture(NULL, 0);
    KCHECK_STR_EQ(said, "run: there is no program 'nosuchprogram' ('programs' lists them)\n");
}

/* K167: `kondensar ...` is a command of its own, run as `run kondensar
 * ...` would (the program prints its help and ends with exit code 0). */
KTEST(shell_kondensar_runs_the_program)
{
    bool listed = false;
    for (size_t i = 0; i < shell_command_count(); i++)
        listed |= strcmp(shell_command_name(i), "kondensar") == 0;
    KCHECK(listed);
    static char said[512];
    kprintf_capture(said, sizeof said);
    cmd_kondensar("help");
    kprintf_capture(NULL, 0);
    KCHECK(strncmp(said, "Started kondensar (process ", 27) == 0);
    const char *end = strstr(said, "\nkondensar (process ");
    KCHECK(end != NULL && strstr(end, ") finished\n") != NULL);
}

/* K655: the kernel shell's words follow kosh's quoting, so a path with
 * spaces reaches a program as one argument however it is quoted. */
KTEST(shell_split_keeps_quoted_words_together)
{
    const char *w[8];
    char line[SHELL_LINE_MAX];
    strlcpy(line, "a \"/disk/My files/x.docx\" 'b c'  d\\ e", sizeof line);
    KCHECK_EQ(shell_split(line, w, 8), 4);
    KCHECK_STR_EQ(w[0], "a");
    KCHECK_STR_EQ(w[1], "/disk/My files/x.docx");
    KCHECK_STR_EQ(w[2], "b c");
    KCHECK_STR_EQ(w[3], "d e");
    /* Quoted and plain parts together are one word; \" inside "". */
    strlcpy(line, "--out=\"/a b\"/c 'it''s' \"say \\\"hi\\\"\" \"\"", sizeof line);
    KCHECK_EQ(shell_split(line, w, 8), 4);
    KCHECK_STR_EQ(w[0], "--out=/a b/c");
    KCHECK_STR_EQ(w[1], "its");
    KCHECK_STR_EQ(w[2], "say \"hi\"");
    KCHECK_STR_EQ(w[3], "");                /* "" is an empty word */
    /* Tabs separate; a lone backslash at the end stays. */
    strlcpy(line, "x\ty \\", sizeof line);
    KCHECK_EQ(shell_split(line, w, 8), 3);
    KCHECK_STR_EQ(w[1], "y");
    KCHECK_STR_EQ(w[2], "\\");
    /* Refused: a quote not closed, too many words. */
    strlcpy(line, "a \"b c", sizeof line);
    KCHECK_EQ(shell_split(line, w, 8), -1);
    strlcpy(line, "a 'b", sizeof line);
    KCHECK_EQ(shell_split(line, w, 8), -1);
    strlcpy(line, "a b c", sizeof line);
    KCHECK_EQ(shell_split(line, w, 2), -1);
    strlcpy(line, "   ", sizeof line);
    KCHECK_EQ(shell_split(line, w, 8), 0);
}

/* K655: `run` with a quoted "&" passes it on; a '&' of its own is the
 * background. A quote not closed is said in words. */
KTEST(shell_run_tells_a_quoted_ampersand_from_the_background)
{
    static char said[512];
    kprintf_capture(said, sizeof said);
    cmd_run("hello \"&\"");
    kprintf_capture(NULL, 0);
    KCHECK(strncmp(said, "Started hello (process ", 23) == 0);
    KCHECK(strstr(said, ") finished\n") != NULL);
    /* An escaped space or \& before the '&' makes it an argument, not
     * the background (security review K721: "a\ &" was one argument
     * "a &", dropped as if it were the '&'). */
    kprintf_capture(said, sizeof said);
    cmd_run("hello a\\ &");
    kprintf_capture(NULL, 0);
    KCHECK(strstr(said, ") finished\n") != NULL);
    kprintf_capture(said, sizeof said);
    cmd_run("hello \\&");
    kprintf_capture(NULL, 0);
    KCHECK(strstr(said, ") finished\n") != NULL);
    {
        const char *w[4];
        char line[64];
        bool plain;
        strlcpy(line, "hello a\\ &", sizeof line);
        KCHECK_EQ(shell_split_plain(line, w, 4, &plain), 2);
        KCHECK_STR_EQ(w[1], "a &");
        KCHECK(!plain);
        strlcpy(line, "hello a &", sizeof line);
        KCHECK_EQ(shell_split_plain(line, w, 4, &plain), 3);
        KCHECK(plain);
        strlcpy(line, "hello '&'", sizeof line);
        KCHECK_EQ(shell_split_plain(line, w, 4, &plain), 2);
        KCHECK(!plain);
    }
    kprintf_capture(said, sizeof said);
    cmd_run("hello 'not closed");
    kprintf_capture(NULL, 0);
    KCHECK_STR_EQ(said, "run: too many arguments, or a quote that is not closed\n");
}

/* Audit 13: root stopping another account's program from the console is
 * in the security log (its own programs are not: nothing to account for). */
KTEST(shell_kill_of_another_accounts_program_is_in_the_security_log)
{
    struct process *theirs = start_spin(CRED_USER), *own = start_spin(CRED_ROOT);
    KCHECK(theirs != NULL && own != NULL);
    if (theirs == NULL || own == NULL) {
        if (theirs != NULL)
            stop(theirs);
        if (own != NULL)
            stop(own);
        return;
    }
    struct cred before = cred_set_current(CRED_ROOT);
    uint64_t last = security_events_last();
    int64_t their_pid = process_pid(theirs), own_pid = process_pid(own);
    command(cmd_kill, their_pid, "");
    char line[32];
    ksnprintf(line, sizeof line, "-9 %ld", (long)own_pid);
    cmd_kill(line);
    cred_set_current(before);
    struct security_event *e = kcalloc(64, sizeof *e);
    KASSERT(e != NULL);
    size_t n = security_events_copy(e, 64, last);
    char theirs_text[64], own_text[64];
    ksnprintf(theirs_text, sizeof theirs_text, "asked to stop process %ld (spin) of ",
              (long)their_pid);
    ksnprintf(own_text, sizeof own_text, "process %ld (spin)", (long)own_pid);
    bool logged = false, own_logged = false;
    for (size_t i = 0; i < n; i++) {
        if (e[i].kind != SECURITY_EVENT_ADMIN)
            continue;
        logged |= strstr(e[i].detail, theirs_text) != NULL;
        own_logged |= strstr(e[i].detail, own_text) != NULL;
    }
    kfree(e);
    KCHECK(logged);
    KCHECK(!own_logged);
    int code;
    KCHECK(ends_within(theirs, 10000, &code));
    process_release(theirs);
    KCHECK(ends_within(own, 2000, &code));
    process_release(own);
}

/* Run /bin/kill as root, in the foreground (its rule), with `args`. */
static int run_bin_kill(const char *a1, const char *a2)
{
    const char *argv[] = { "kill", a1, a2 };
    struct process *p;
    struct cred root = CRED_ROOT;
    if (process_spawn_as("kill", argv, a2 != NULL ? 3 : 2, NULL, "/", SPAWN_FOREGROUND, &root,
                         &p) != 0)
        return -1;
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    process_set_foreground(0);          /* the test owns the console again */
    return code;
}

/* An ADMIN event since `last` holding `text`? */
static bool admin_logged(uint64_t last, const char *text)
{
    struct security_event *e = kcalloc(64, sizeof *e);
    KASSERT(e != NULL);
    size_t n = security_events_copy(e, 64, last);
    bool found = false;
    for (size_t i = 0; i < n && !found; i++)
        found = e[i].kind == SECURITY_EVENT_ADMIN && strstr(e[i].detail, text) != NULL;
    kfree(e);
    return found;
}

/* Review r3, finding 15: only the kernel console's kill was logged; the
 * same act from kosh (/bin/kill: SYS_PROCESS_END, SIGNAL_SEND) left no
 * record. The kernel's own paths log it now, once per act. */
KTEST(bin_kill_of_another_accounts_program_is_in_the_security_log)
{
    struct process *theirs = start_spin(CRED_USER), *hard = start_spin(CRED_USER);
    struct process *own = start_spin(CRED_ROOT);
    KCHECK(theirs != NULL && hard != NULL && own != NULL);
    if (theirs == NULL || hard == NULL || own == NULL) {
        if (theirs != NULL)
            stop(theirs);
        if (hard != NULL)
            stop(hard);
        if (own != NULL)
            stop(own);
        return;
    }
    uint64_t last = security_events_last();
    char pid[24], text[64];
    ksnprintf(pid, sizeof pid, "%ld", (long)process_pid(theirs));
    KCHECK_EQ(run_bin_kill(pid, NULL), 0);
    ksnprintf(text, sizeof text, "root asked to stop process %ld (spin) of ",
              (long)process_pid(theirs));
    KCHECK(admin_logged(last, text));

    ksnprintf(pid, sizeof pid, "%ld", (long)process_pid(hard));
    KCHECK_EQ(run_bin_kill("-9", pid), 0);
    ksnprintf(text, sizeof text, "root killed process %ld (spin) of ", (long)process_pid(hard));
    KCHECK(admin_logged(last, text));

    /* Root's own program: nothing to account for. */
    ksnprintf(pid, sizeof pid, "%ld", (long)process_pid(own));
    KCHECK_EQ(run_bin_kill("-9", pid), 0);
    ksnprintf(text, sizeof text, "process %ld (spin)", (long)process_pid(own));
    KCHECK(!admin_logged(last, text));

    int code;
    KCHECK(ends_within(theirs, 10000, &code));
    process_release(theirs);
    KCHECK(ends_within(hard, 2000, &code));
    process_release(hard);
    KCHECK(ends_within(own, 2000, &code));
    process_release(own);
}

static int sleep_a_minute(void *argument)
{
    (void)argument;
    char line[] = "sleep 60";
    shell_execute(line);
    return 0;
}

/* Audit 13: `sleep` wakes at Ctrl+C (it once held the console for up to a
 * day): pressed 300 ms in, `sleep 60` ends within a second or two. */
KTEST(shell_sleep_wakes_at_ctrl_c)
{
    input_reset_state();
    tty_discard_input();
    uint64_t start = timer_uptime_ms();
    struct thread *t = thread_create("kt sleep", sleep_a_minute, NULL);
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    thread_sleep_ms(300);
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_C, true);
    input_report_key(KEY_C, false);
    input_report_key(KEY_LEFT_CTRL, false);
    thread_join(t);
    KCHECK(timer_uptime_ms() - start < 5000);
    input_reset_state();
    tty_discard_input();
}

/*
 * Audit 13: a shell's jobs[] is reached by more than its own thread (a
 * logout from a program's system call releases the console's jobs; the
 * power thread used to reap them). Two threads reaping the same ended
 * job both released it: "creator's handle released twice", a panic in
 * the middle of a shutdown. Now a job is taken out of its slot under a
 * lock before it is released: many rounds of two reapers racing over one
 * ended job end with the slot empty, and no panic.
 */
static volatile int reap_go;
static volatile int reap_ready;

static int racing_reaper(void *argument)
{
    (void)argument;
    __atomic_add_fetch(&reap_ready, 1, __ATOMIC_ACQ_REL);
    while (!__atomic_load_n(&reap_go, __ATOMIC_ACQUIRE))
        ;
    jobs_reap();
    return 0;
}

KTEST(two_threads_reaping_one_ended_job_release_it_once)
{
    struct shell_session *console = shell_console_session();
    const char *argv[] = { "hello" };
    int rounds = 0;
    bool empty = true;
    for (; rounds < 60; rounds++) {
        struct process *p;
        if (process_spawn("hello", argv, 1, NULL, &p) != 0)
            break;
        process_wait(p, NULL, false, timer_deadline_ms(5000));  /* ended, kept */
        /* A free console slot (the console has no jobs during tests). */
        int slot = -1;
        for (int i = 0; i < SHELL_MAX_JOBS && slot < 0; i++)
            if (console->jobs[i] == NULL)
                slot = i;
        if (slot < 0) {
            process_release(p);
            break;
        }
        console->jobs[slot] = p;
        reap_go = 0;
        reap_ready = 0;
        struct thread *a = thread_create("reaper a", racing_reaper, NULL);
        struct thread *b = thread_create("reaper b", racing_reaper, NULL);
        while (a != NULL && b != NULL && __atomic_load_n(&reap_ready, __ATOMIC_ACQUIRE) < 2)
            thread_sleep_ms(1);
        __atomic_store_n(&reap_go, 1, __ATOMIC_RELEASE);
        if (a != NULL)
            thread_join(a);
        if (b != NULL)
            thread_join(b);
        if (a == NULL || b == NULL)
            jobs_reap();
        empty = empty && console->jobs[slot] == NULL;
    }
    KCHECK_EQ(rounds, 60);
    KCHECK(empty);
}

/* K1081: the console shell waits for its program in front on events - the
 * program's end (poll_notify of the process) and the console's Ctrl+C
 * count (tty_state_key) - not by looking every 50 ms. Its waiting thread's
 * wake-ups over 2 s of `spin` are counted (the old wait: about 40), then a
 * Ctrl+C must still end the program at once. */
static struct process *waited;
static int waited_code;
static bool waited_done;

static int wait_for_spin(void *argument)
{
    (void)argument;
    waited_code = jobs_wait_foreground(waited);     /* releases it */
    __atomic_store_n(&waited_done, true, __ATOMIC_RELEASE);
    return 0;
}

KTEST(shell_waits_for_its_program_without_waking_up)
{
    input_reset_state();
    tty_discard_input();
    waited_done = false;
    waited = start_spin(CRED_ROOT);
    KCHECK(waited != NULL);
    if (waited == NULL)
        return;
    struct thread *t = thread_create("kt waiter", wait_for_spin, NULL);
    KCHECK(t != NULL);
    if (t == NULL) {
        stop(waited);
        return;
    }
    thread_sleep_ms(300);                           /* it waits now */
    uint64_t before = __atomic_load_n(&t->wakeups, __ATOMIC_RELAXED);
    thread_sleep_ms(2000);
    uint64_t after = __atomic_load_n(&t->wakeups, __ATOMIC_RELAXED);
    kprintf("the console shell's wait woke %lu times in 2 s\n", (unsigned long)(after - before));
    KCHECK(after - before <= 5);
    uint64_t pressed = timer_uptime_ms();
    input_report_key(KEY_LEFT_CTRL, true);
    input_report_key(KEY_C, true);
    input_report_key(KEY_C, false);
    input_report_key(KEY_LEFT_CTRL, false);
    while (!__atomic_load_n(&waited_done, __ATOMIC_ACQUIRE) &&
           timer_uptime_ms() - pressed < 3000)
        thread_sleep_ms(10);
    bool woke = __atomic_load_n(&waited_done, __ATOMIC_ACQUIRE);
    KCHECK(woke && timer_uptime_ms() - pressed < 1500);
    if (!woke) {                                    /* never left waiting */
        int64_t pid = process_pid(waited);          /* (still held by the waiter) */
        struct process *p = process_find(pid);
        if (p != NULL) {
            process_kill(p);
            process_put(p);
        }
    }
    thread_join(t);
    KCHECK(waited_code != 0);                       /* ended by SIGINT */
    input_reset_state();
    tty_discard_input();
}
