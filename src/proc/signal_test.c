/*
 * signal_test.c - signals (proc/signal.h, debt K3) and pipes
 * (proc/pipe.h, debt K2).
 *
 * Most checks run inside user/programs/signaltest.c and pipetest.c, the
 * way a program uses them (registers and FPU kept across a handler, the
 * mask, EINTR and restarting, SIGCHLD; pipe ends, atomic writes,
 * HANDLE_WAIT, two programs piped together, threads printing). The tests
 * here run them and check from the kernel side what a program can't see:
 * the grace period of a polite stop, kernel memory, pipes left behind.
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/signal.h"
#include "proc/pipe.h"
#include "proc/object.h"
#include "sync/futex.h"
#include "sched/thread.h"
#include "mm/leakcheck.h"
#include "net/inet.h"
#include "drivers/timer.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "security/security.h"
#include "abi/exceptions.h"

static struct process *start(const char *const *argv, size_t argc)
{
    struct cred user = CRED_USER;
    struct process *p;
    if (process_spawn_as(argv[0], argv, argc, NULL, "/", 0, &user, &p) < 0)
        return NULL;
    return p;
}

/* Wait (at most `ms`) for p to finish; its exit code, or -99999 if it hung
 * (then it is killed). Releases p. */
static int finish(struct process *p, uint64_t ms)
{
    int code = -99999;
    if (process_wait(p, &code, false, timer_deadline_ms(ms)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -99999;
    }
    process_release(p);
    return code;
}

static int run(const char *const *argv, size_t argc)
{
    struct process *p = start(argv, argc);
    return p != NULL ? finish(p, 120000) : -1;
}

/* Has `p` installed a handler for `sig` yet (it is ready to be tested)? */
static bool wait_for_handler(struct process *p, int sig)
{
    uint64_t deadline = timer_deadline_ms(10000);
    while (timer_ticks() < deadline) {
        if (__atomic_load_n(&p->signals.actions[sig].handler, __ATOMIC_ACQUIRE) > SIGNAL_IGNORE)
            return true;
        thread_sleep_ms(5);
    }
    return false;
}

/* ------------------------------------------------------------ signals -- */

KTEST(signaltest_passes)
{
    const char *argv[] = { "signaltest" };
    KCHECK_EQ(run(argv, 1), 0);
    KCHECK_EQ(futex_waiters(), 0);
}

/* Audit 14, M3: a handler that prints, arriving while its own thread gives
 * stdio's output lock back, used to find the depth already 0, wait for the
 * lock its thread still held, and hang the program for good. */
KTEST(a_handler_printing_while_its_thread_releases_stdio_does_not_hang)
{
    const char *argv[] = { "signaltest", "printrelease" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p != NULL)
        KCHECK_EQ(finish(p, 10000), 0);
}

/* A program without a SIGTERM handler ends at once, as before signals. */
KTEST(a_polite_stop_ends_a_program_without_a_handler_at_once)
{
    const char *argv[] = { "spin" };
    struct process *p = start(argv, 1);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    thread_sleep_ms(50);
    uint64_t begun = timer_uptime_ms();
    KCHECK_EQ(process_end(NULL, p->pid), 0);
    KCHECK_EQ(finish(p, 3000), EXIT_KILLED);
    KCHECK(timer_uptime_ms() - begun < 2000);
}

/* One that handles SIGTERM may finish as it likes... */
KTEST(a_polite_stop_lets_a_program_finish_by_itself)
{
    const char *argv[] = { "signaltest", "termclean" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    KCHECK(wait_for_handler(p, SIGTERM));
    KCHECK_EQ(process_end(NULL, p->pid), 0);
    KCHECK(signal_stop_pending(p));
    process_get(p);                     /* look at it after finish() */
    KCHECK_EQ(finish(p, 4000), 42);     /* well before the grace period */
    KCHECK(!signal_stop_pending(p));    /* the kill was called off */
    process_put(p);
}

/* ... but one that ignores it is killed when the grace period is over. */
KTEST(a_polite_stop_kills_after_the_grace_period)
{
    const char *argv[] = { "signaltest", "termignore" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    KCHECK(wait_for_handler(p, SIGTERM));
    uint64_t begun = timer_uptime_ms();
    KCHECK_EQ(process_end(NULL, p->pid), 0);
    /* Still there a second later: it was asked, not killed. */
    int code = 0;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(1000)), -ETIMEDOUT);
    KCHECK(signal_stop_pending(p));
    KCHECK_EQ(finish(p, SIGNAL_GRACE_MS + 5000), EXIT_KILLED);
    uint64_t took = timer_uptime_ms() - begun;
    if (took < SIGNAL_GRACE_MS - 100 || took > SIGNAL_GRACE_MS + 3000)
        kprintf("  killed %lu ms after the polite stop\n", (unsigned long)took);
    KCHECK(took >= SIGNAL_GRACE_MS - 100);
    KCHECK(took <= SIGNAL_GRACE_MS + 3000);
}

/* The kernel's own signals: SIGTERM is caught, SIGKILL is not. */
KTEST(the_kernel_sends_signals_and_sigkill_cannot_be_caught)
{
    const char *clean[] = { "signaltest", "termclean" };
    struct process *p = start(clean, 2);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    KCHECK(wait_for_handler(p, SIGTERM));
    KCHECK_EQ(signal_send_kernel(p, SIGTERM, 0), 0);
    KCHECK_EQ(finish(p, 4000), 42);

    p = start(clean, 2);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    KCHECK(wait_for_handler(p, SIGTERM));
    KCHECK_EQ(signal_send_kernel(p, SIGKILL, 0), 0);
    KCHECK_EQ(finish(p, 4000), EXIT_KILLED);
}

/* Ctrl+C reaches every program of the job, not just the first. */
KTEST(a_signal_to_a_job_reaches_its_children)
{
    const char *argv[] = { "signaltest", "termclean" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    KCHECK(wait_for_handler(p, SIGTERM));
    signal_send_tree(p, SIGTERM);
    KCHECK_EQ(finish(p, 4000), 42);
}

/* K98: the same signal sent five times while blocked comes five times,
 * each with its own sender, oldest first. */
KTEST(queued_signals_keep_each_senders_info_in_order)
{
    const char *argv[] = { "signaltest", "queueorder" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    KCHECK(wait_for_handler(p, SIGUSR2));   /* SIGUSR1 is blocked by now */
    for (int i = 0; i < 5; i++)
        KCHECK_EQ(signal_send_kernel(p, SIGUSR1, 101 + i), 0);
    KCHECK_EQ(signal_queued_count(p), 4);   /* one pending, four behind it */
    KCHECK_EQ(signal_send_kernel(p, SIGUSR2, 0), 0);
    KCHECK_EQ(finish(p, 10000), 5);
}

/* K98: a program's queue stops at SIGNAL_QUEUE_PROCESS and a user's at
 * SIGNAL_QUEUE_USER (then signals merge); all of it goes back when the
 * programs end. */
KTEST(signal_queues_are_capped_per_program_and_per_user)
{
    enum { PROGRAMS = SIGNAL_QUEUE_USER / SIGNAL_QUEUE_PROCESS + 1 };
    struct cred user = CRED_USER;
    size_t before = signal_queued_user_count(user.uid);
    KCHECK_EQ(before, 0);
    const char *argv[] = { "signaltest", "blockall" };
    struct process *p[PROGRAMS];
    for (int i = 0; i < PROGRAMS; i++) {
        p[i] = start(argv, 2);
        KCHECK(p[i] != NULL);
        if (p[i] != NULL)
            KCHECK(wait_for_handler(p[i], SIGUSR2));
    }
    size_t total = 0;
    for (int i = 0; i < PROGRAMS; i++) {
        if (p[i] == NULL)
            continue;
        for (int n = 0; n < SIGNAL_QUEUE_PROCESS + 10; n++)
            KCHECK_EQ(signal_send_kernel(p[i], SIGUSR1, 0), 0);
        size_t queued = signal_queued_count(p[i]);
        KCHECK(queued <= SIGNAL_QUEUE_PROCESS);
        if (i < PROGRAMS - 1)
            KCHECK_EQ(queued, SIGNAL_QUEUE_PROCESS);
        else
            KCHECK_EQ(queued, 0);           /* the user's allowance is used up */
        total += queued;
    }
    KCHECK_EQ(total, SIGNAL_QUEUE_USER);
    KCHECK_EQ(signal_queued_user_count(user.uid), SIGNAL_QUEUE_USER);
    for (int i = 0; i < PROGRAMS; i++) {
        if (p[i] == NULL)
            continue;
        process_kill(p[i]);
        KCHECK_EQ(finish(p[i], 4000), EXIT_KILLED);
    }
    KCHECK_EQ(signal_queued_user_count(user.uid), 0);
}

/* K96: a SIGSEGV handler on the alternate stack catches a real stack
 * overflow, and the program finishes normally; without one, the crash. */
KTEST(a_handler_on_the_alternate_stack_catches_a_stack_overflow)
{
    const char *with[] = { "signaltest", "stackoverflow" };
    KCHECK_EQ(run(with, 2), 0);
    const char *without[] = { "signaltest", "stacknoalt" };
    KCHECK_EQ(run(without, 2), EXIT_CRASHED(EXCEPTION_PAGE_FAULT));
}

/* K280: a child's SIGCHLD is sent before anyone can see the child ended
 * (a wait for it returns), not just after. Sent after, it could reach a
 * parent that had already collected the child and moved on - with SIGCHLD
 * blocked for another reason, it then counted one too many (signaltest's
 * queue check, on several processors). Many rounds, since on one
 * processor the late send nearly always won the race anyway. */
KTEST(a_childs_sigchld_is_sent_before_a_wait_for_it_returns)
{
    const char *argv[] = { "signaltest", "reaporder", "200" };
    KCHECK_EQ(run(argv, 3), 0);
}

KTEST(signals_give_back_all_kernel_memory)
{
    const char *argv[] = { "signaltest" };
    const char *grace[] = { "signaltest", "termclean" };
    struct mem_snapshot idle, before, after;
    tcp_end_time_wait_for_tests();
    mem_snapshot_now(&idle);
    KCHECK_EQ(run(argv, 1), 0);         /* warm-up: caches grow once */
    KCHECK(mem_settle(idle.threads, 10000, &before));
    for (int round = 0; round < 2; round++) {
        KCHECK_EQ(run(argv, 1), 0);
        struct process *p = start(grace, 2);
        KCHECK(p != NULL);
        if (p != NULL) {
            KCHECK(wait_for_handler(p, SIGTERM));
            KCHECK_EQ(process_end(NULL, p->pid), 0);
            KCHECK_EQ(finish(p, 4000), 42);
        }
    }
    tcp_end_time_wait_for_tests();
    KCHECK(mem_settle_like(&before, 10000, &after));
    KCHECK(after.threads <= before.threads); /* fewer: an earlier test's thread ended; no leak */
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
    KCHECK_EQ(after.empty_kernel_tables, 0);
}

/* -------------------------------------------------------------- pipes -- */

KTEST(a_pipe_moves_bytes_in_order_and_ends)
{
    struct kobject *r, *w;
    KCHECK_EQ(pipe_count(), 0);
    KCHECK_EQ(pipe_create(0, &r, &w), 0);
    KCHECK_EQ(pipe_count(), 1);
    KCHECK(pipe_is_end(r) && pipe_is_end(w));
    KCHECK(!pipe_is_write_end(r) && pipe_is_write_end(w));
    KCHECK_EQ(pipe_write(w, "abcdef", 6, false), 6);
    char buffer[8] = { 0 };
    KCHECK_EQ(pipe_read(r, buffer, 4, false, WAIT_FOREVER), 4);
    KCHECK(memcmp(buffer, "abcd", 4) == 0);
    /* The wrong end. */
    KCHECK_EQ(pipe_read(w, buffer, 1, false, WAIT_FOREVER), -EBADF);
    KCHECK_EQ(pipe_write(r, "x", 1, false), -EBADF);
    /* Nothing more coming: a timed read ends with -ETIMEDOUT... */
    KCHECK_EQ(pipe_read(r, buffer, 8, false, WAIT_FOREVER), 2);
    KCHECK_EQ(pipe_read(r, buffer, 8, false, timer_deadline_ms(30)), -ETIMEDOUT);
    /* ... and once the write end is gone, with the end of the stream. */
    kobject_put(w);
    KCHECK_EQ(pipe_read(r, buffer, 8, false, WAIT_FOREVER), 0);
    kobject_put(r);
    KCHECK_EQ(pipe_count(), 0);
}

/* K99: one account's pipes are capped at PIPE_MAX_PER_USER, so it can't
 * take all PIPE_MAX_TOTAL; another account and root still get theirs, and
 * closing gives the allowance back. */
KTEST(one_account_cannot_take_every_pipe)
{
    static struct kobject *ends[PIPE_MAX_PER_USER][2];
    uint32_t live = pipe_count();
    int made = 0;
    while (made < PIPE_MAX_PER_USER &&
           pipe_create_as(1001, 0, &ends[made][0], &ends[made][1]) == 0)
        made++;
    KCHECK_EQ(made, PIPE_MAX_PER_USER);
    struct kobject *r, *w;
    KCHECK_EQ(pipe_create_as(1001, 0, &r, &w), -ENFILE);    /* its limit */
    KCHECK_EQ(pipe_create_as(1002, 0, &r, &w), 0);          /* someone else */
    kobject_put(r);
    kobject_put(w);
    KCHECK_EQ(pipe_create_as(UID_ROOT, 0, &r, &w), 0);      /* root */
    kobject_put(r);
    kobject_put(w);
    /* One closed (both ends): room for exactly one more. */
    kobject_put(ends[0][0]);
    kobject_put(ends[0][1]);
    KCHECK_EQ(pipe_create_as(1001, 0, &ends[0][0], &ends[0][1]), 0);
    KCHECK_EQ(pipe_create_as(1001, 0, &r, &w), -ENFILE);
    for (int i = 0; i < made; i++) {
        kobject_put(ends[i][0]);
        kobject_put(ends[i][1]);
    }
    KCHECK_EQ(pipe_count(), live);
}

KTEST(a_pipe_without_a_reader_refuses_writes)
{
    struct kobject *r, *w;
    KCHECK_EQ(pipe_create(PIPE_NONBLOCK, &r, &w), 0);
    /* Non-blocking: fills up, then -EAGAIN; small writes go in whole. */
    static char block[PIPE_ATOMIC_MAX];
    long total = 0, n;
    while ((n = pipe_write(w, block, sizeof block, false)) > 0) {
        KCHECK_EQ(n, (long)sizeof block);
        total += n;
    }
    KCHECK_EQ(n, -EAGAIN);
    KCHECK_EQ(total, PIPE_BUFFER_SIZE);
    KCHECK_EQ(pipe_read(r, block, 1, false, WAIT_FOREVER), 1);
    KCHECK_EQ(pipe_write(w, block, 2, false), -EAGAIN);   /* 2 don't fit: none go */
    KCHECK_EQ(pipe_write(w, block, 1, false), 1);
    kobject_put(r);
    KCHECK_EQ(pipe_write(w, block, 1, false), -EPIPE);    /* (no SIGPIPE: not a program) */
    kobject_put(w);
    KCHECK_EQ(pipe_create(99, &r, &w), -EINVAL);
    KCHECK_EQ(pipe_count(), 0);
}

KTEST(pipetest_passes)
{
    const char *argv[] = { "pipetest" };
    KCHECK_EQ(run(argv, 1), 0);
    KCHECK_EQ(pipe_count(), 0);
    KCHECK_EQ(futex_waiters(), 0);
}

KTEST(pipes_give_back_all_kernel_memory)
{
    const char *argv[] = { "pipetest" };
    struct mem_snapshot idle, before, after;
    tcp_end_time_wait_for_tests();
    mem_snapshot_now(&idle);
    KCHECK_EQ(run(argv, 1), 0);         /* warm-up */
    KCHECK(mem_settle(idle.threads, 10000, &before));
    KCHECK_EQ(run(argv, 1), 0);
    tcp_end_time_wait_for_tests();
    KCHECK(mem_settle_like(&before, 10000, &after));
    KCHECK(after.threads <= before.threads); /* fewer: an earlier test's thread ended; no leak */
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
    KCHECK_EQ(after.empty_kernel_tables, 0);
    KCHECK_EQ(pipe_count(), 0);
}

/* ------------------------------------------------- who may signal whom -- */

/* `syscalltest signal PID SIG` as `cred`: the error number it got (0 = sent). */
static int signal_from(struct cred cred, int64_t pid, int sig, bool foreground)
{
    char pid_text[24], sig_text[8];
    ksnprintf(pid_text, sizeof pid_text, "%ld", (long)pid);
    ksnprintf(sig_text, sizeof sig_text, "%d", sig);
    const char *argv[] = { "syscalltest", "signal", pid_text, sig_text };
    struct process *p;
    int err = process_spawn_as(argv[0], argv, 4, NULL, "/", foreground ? SPAWN_FOREGROUND : 0,
                               &cred, &p);
    if (err < 0)
        return err;
    int code = finish(p, 30000);
    if (foreground)
        process_set_foreground(0);      /* the tests own the console again */
    return code;
}

KTEST(only_the_same_user_or_root_may_signal_a_program)
{
    const char *argv[] = { "spin", "sleep" };
    struct process *target = start(argv, 2);        /* an ordinary user's */
    KCHECK(target != NULL);
    if (target == NULL)
        return;
    int64_t pid = process_pid(target);
    struct cred other = { UID_USER + 1, GID_USERS, 0 };
    /* Another user: not even "may I" (signal 0). */
    KCHECK_EQ(signal_from(other, pid, 0, true), EPERM);
    KCHECK_EQ(signal_from(other, pid, SIGUSR1, true), EPERM);
    /* The same user, from the background, not its parent: only asking. */
    KCHECK_EQ(signal_from(CRED_USER, pid, 0, false), 0);
    KCHECK_EQ(signal_from(CRED_USER, pid, SIGUSR1, false), EPERM);
    /* Root may ask too; nobody may send nonsense. */
    KCHECK_EQ(signal_from(CRED_ROOT, pid, 0, false), 0);
    KCHECK_EQ(signal_from(CRED_USER, pid, 65, true), EINVAL);
    int code = 0;
    KCHECK_EQ(process_wait(target, &code, false, timer_ticks()), -ETIMEDOUT);   /* untouched */
    /* The same user from the foreground: sent (no handler: it ends). */
    KCHECK_EQ(signal_from(CRED_USER, pid, SIGUSR1, true), 0);
    KCHECK_EQ(finish(target, 5000), EXIT_SIGNALED(SIGUSR1));
}

KTEST(nobody_may_signal_the_protected_security_service)
{
    struct cred own = SECURITY_SERVICE_CRED;     /* as initk starts it (K142) */
    struct process *service;
    const char *argv[] = { SECURITY_SERVICE_PROGRAM };
    int err = process_spawn_as(SECURITY_SERVICE_PROGRAM, argv, 1, NULL, "/", SPAWN_PROTECTED,
                               &own, &service);
    KCHECK_EQ(err, 0);                  /* (-EBUSY: one runs already) */
    if (err < 0)
        return;
    int64_t pid = process_pid(service);
    /* Not root, not from the foreground, not even asking. */
    KCHECK_EQ(signal_from(CRED_ROOT, pid, SIGTERM, true), EPERM);
    KCHECK_EQ(signal_from(CRED_ROOT, pid, SIGKILL, true), EPERM);
    /* Nor its own account: protection is not ownership. */
    KCHECK_EQ(signal_from(SECURITY_SERVICE_CRED, pid, SIGKILL, true), EPERM);
    KCHECK_EQ(signal_from(CRED_ROOT, pid, 0, true), EPERM);
    int code = 0;
    KCHECK_EQ(process_wait(service, &code, false, timer_ticks()), -ETIMEDOUT);  /* untouched */
    /* The kernel may (shutdown does). */
    process_kill(service);
    KCHECK_EQ(process_wait(service, &code, false, timer_deadline_ms(5000)), 0);
    process_release(service);
}

/* --------------------------------------- the screen's foreground, audit 7 -- */

/* K964: only the program holding the screen's foreground passes it on -
 * not any program below it (every desktop app descends from the desktop,
 * and could take the foreground for a child of its own, leaving Task
 * Manager and the rest out of it). signaltest fghand, started as the
 * foreground: its child is refused, it may hand on and take back. */
KTEST(only_the_holder_hands_the_screens_foreground_on)
{
    const char *argv[] = { "signaltest", "fghand" };
    struct cred user = CRED_USER;
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_as(argv[0], argv, 2, NULL, "/", SPAWN_FOREGROUND, &user, &p), 0);
    if (p == NULL)
        return;
    int code = finish(p, 30000);
    process_set_foreground(0);          /* the tests own the console again */
    KCHECK_EQ(code, 0);
}

/* K970: SCHED_SUSPEND follows SIGNAL_SEND's foreground rule - a program of
 * the person outside the foreground, not the target's ancestor (one that
 * left the desktop's tree), can't freeze the person's other programs.
 * signaltest suspendother exits 0 when refused, 1 when it could. */
static int suspend_from(int64_t pid, bool foreground)
{
    char pid_text[24];
    ksnprintf(pid_text, sizeof pid_text, "%ld", (long)pid);
    const char *argv[] = { "signaltest", "suspendother", pid_text };
    struct cred user = CRED_USER;
    struct process *p = NULL;
    int err = process_spawn_as(argv[0], argv, 3, NULL, "/", foreground ? SPAWN_FOREGROUND : 0,
                               &user, &p);
    if (err < 0)
        return err;
    int code = finish(p, 30000);
    if (foreground)
        process_set_foreground(0);
    return code;
}

KTEST(suspending_follows_the_foreground_rule_of_signals)
{
    const char *argv[] = { "spin", "sleep" };
    struct process *target = start(argv, 2);
    KCHECK(target != NULL);
    if (target == NULL)
        return;
    KCHECK_EQ(suspend_from(process_pid(target), false), 0);    /* refused */
    KCHECK_EQ(suspend_from(process_pid(target), true), 1);     /* allowed (and resumed) */
    process_kill(target);
    finish(target, 10000);
}

/* ------------------------------------------------ audit 7: the small ones -- */

/* K967: a thread added but not started (THREAD_CREATE between its add and
 * its start) has id 0 and is not there for SIGNAL_SEND_THREAD; one given
 * its id early (THREAD_CREATE_EX) and then abandoned takes its queued
 * signals with it - they were left keyed by the freed descriptor. */
KTEST(signals_for_a_thread_never_started_go_with_it)
{
    const char *argv[] = { "spin", "sleep" };
    struct process *p = start(argv, 2);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    thread_sleep_ms(50);
    struct thread *t = NULL;
    KCHECK_EQ(process_thread_add(p, 0x401000, 0, 0x10000000, 0, &t), 0);
    if (t != NULL) {
        KCHECK_EQ(signal_test_send_thread(p, 0, SIGUSR1, 1), -ESRCH);   /* id 0 */
        uint64_t id = thread_prepared_id(t);
        size_t before = signal_queued_count(p);
        KCHECK_EQ(signal_test_send_thread(p, id, SIGUSR1, 2), 0);
        KCHECK_EQ(signal_test_send_thread(p, id, SIGUSR1, 3), 0);
        KCHECK(signal_queued_count(p) > before);
        process_thread_abandon(p, t);
        KCHECK_EQ(signal_queued_count(p), before);
    }
    process_kill(p);
    finish(p, 10000);
}

/* K968: a polite stop (End) of a program that is ending already doesn't
 * put it on the stop list - that pinned the finished descriptor, and its
 * account's count, for the grace period. Asked of a finished program
 * whose exit code nobody collected (it went through its exit). */
KTEST(a_polite_stop_of_an_ending_program_is_not_kept)
{
    const char *argv[] = { "signaltest", "exit", "0" };
    struct process *p = start(argv, 3);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    int code = -1;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(10000)), 0);  /* not collected */
    KCHECK_EQ(signal_polite_stop(p, 0), -ESRCH);
    KCHECK(!signal_stop_pending(p));
    finish(p, 10000);
}

/* K966: the account use table refuses when every entry is held instead
 * of asserting. */
KTEST(a_full_account_use_table_refuses_instead_of_asserting)
{
    KCHECK(process_test_use_table_full_refuses());
}
