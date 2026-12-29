/*
 * thread_test.c - programs with several threads (SYS_THREAD, SYS_FUTEX),
 * priorities and suspending (SYS_SCHED), and the memory all of it must
 * give back (debts K1, K4, K6).
 *
 * Most checks run inside user/programs/threadtest.c, the way a program
 * uses threads; the tests here run it, and measure from the kernel side
 * what a program can't see: thread descriptors, kernel memory, how the
 * processor time is shared out.
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/syscall_thread.h"
#include "sched/thread.h"
#include "sync/futex.h"
#include "sync/sync_stats.h"
#include "mm/leakcheck.h"
#include "net/inet.h"
#include "arch/x86_64/smp.h"
#include "drivers/timer.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/string.h"

/* Start `argv[0]` as `cred` (kernel parent); the new process, or NULL. */
static struct process *start_as(const char *const *argv, size_t argc, const struct cred *cred)
{
    struct process *p;
    if (process_spawn_as(argv[0], argv, argc, NULL, "/", 0, cred, &p) < 0)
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

static int run_as(const char *const *argv, size_t argc, const struct cred *cred)
{
    struct process *p = start_as(argv, argc, cred);
    return p != NULL ? finish(p, 300000) : -1;
}

KTEST(threadtest_passes_as_an_ordinary_user_and_as_root)
{
    const char *argv[] = { "threadtest" };
    struct cred user = CRED_USER, root = CRED_ROOT;
    KCHECK_EQ(run_as(argv, 1, &user), 0);
    KCHECK_EQ(run_as(argv, 1, &root), 0);
    KCHECK_EQ(futex_waiters(), 0);      /* nobody left asleep */
}

/* The calls C libraries build pthreads on (abi/thread.h; musl Phase 2):
 * THREAD_CREATE_EX with set and clear ids, THREAD_SET_CLEAR_ID,
 * THREAD_EXIT_RANGE, FUTEX_WAIT_NS with bitsets and deadlines,
 * FUTEX_WAKE_MASK, FUTEX_REQUEUE (with a compare, and with sleepers that
 * time out after being moved). The checks run in threadtest. */
KTEST(the_kernel_calls_pthreads_are_built_on_work)
{
    const char *argv[] = { "threadtest", "pthreadcalls" };
    struct cred user = CRED_USER;
    KCHECK_EQ(run_as(argv, 2, &user), 0);
    KCHECK_EQ(futex_waiters(), 0);
}

/* How many lines of the kernel log since `position` hold both texts. */
static int log_lines_with(uint64_t position, const char *a, const char *b)
{
    static char text[KLOG_STREAM_SIZE + 1];
    size_t n = klog_stream_read(&position, text, KLOG_STREAM_SIZE, NULL);
    text[n] = '\0';
    int count = 0;
    for (char *line = text; *line != '\0';) {
        char *end = strchr(line, '\n');
        if (end != NULL)
            *end = '\0';
        if (strstr(line, a) != NULL && strstr(line, b) != NULL)
            count++;
        if (end == NULL)
            break;
        line = end + 1;
    }
    return count;
}

/*
 * G4b: a thread's clear-ID word (THREAD_CREATE_EX) that can't be written
 * when the thread ends - unmapped, or made read-only - still wakes the
 * joiner sleeping on it, and the log says so once for the program (two
 * such endings, one line). The normal join is checked beside them
 * (threadtest clearid has the details).
 */
KTEST(an_unwritable_clear_id_word_still_wakes_its_joiner)
{
    uint64_t position = klog_stream_position();
    const char *argv[] = { "threadtest", "clearid" };
    struct cred user = CRED_USER;
    KCHECK_EQ(run_as(argv, 2, &user), 0);
    KCHECK_EQ(futex_waiters(), 0);
    KCHECK_EQ(log_lines_with(position, "threadtest", "clear-ID word"), 1);
}

/*
 * K464: a clear-ID word in SHARED memory unmapped while the joiner sleeps
 * on it. The joiner's futex is named by the memory object, not the
 * address; the kernel remembers the object from THREAD_CREATE_EX and
 * wakes it there too, so the joiner wakes at once instead of at its 5 s
 * timeout (threadtest clearidshared checks the time). The word can't be
 * written: one log line, as above.
 */
KTEST(a_clear_id_word_in_unmapped_shared_memory_still_wakes_its_joiner)
{
    uint64_t position = klog_stream_position();
    const char *argv[] = { "threadtest", "clearidshared" };
    struct cred user = CRED_USER;
    KCHECK_EQ(run_as(argv, 2, &user), 0);
    KCHECK_EQ(futex_waiters(), 0);
    KCHECK_EQ(log_lines_with(position, "threadtest", "clear-ID word"), 1);
}

/* K363: more futexes at once than the futex table has buckets for
 * without sharing - every wake reaches only its own futex's sleepers and
 * returns how many it woke (threadtest futexmany has the details). */
KTEST(futexes_sharing_buckets_wake_only_their_own_sleepers)
{
    const char *argv[] = { "threadtest", "futexmany" };
    struct cred user = CRED_USER;
    KCHECK_EQ(run_as(argv, 2, &user), 0);
    KCHECK_EQ(futex_waiters(), 0);
}

/*
 * G2c: one sleeper moved from futex to futex - bucket to bucket - by
 * FUTEX_REQUEUE from six threads at once (on every CPU there is), then
 * woken: after the moves, and again in the middle of them. It must be
 * woken exactly once and leave nothing behind (threadtest requeuestorm).
 * From the kernel's side: the moves really crossed buckets, and no
 * waiter is left in the table.
 */
KTEST(a_futex_sleeper_requeued_across_buckets_from_every_cpu_wakes_once)
{
    struct sync_stats s0, s1;
    sync_stats_get(&s0);
    uint32_t waiters = futex_waiters();
    const char *argv[] = { "threadtest", "requeuestorm", "1500" };
    struct cred user = CRED_USER;
    KCHECK_EQ(run_as(argv, 3, &user), 0);
    sync_stats_get(&s1);
    uint64_t moves = s1.total.futex_requeue_moves - s0.total.futex_requeue_moves;
    uint64_t cross = s1.total.futex_requeue_cross - s0.total.futex_requeue_cross;
    kprintf("(%lu moves, %lu to another bucket) ", moves, cross);
    KCHECK(moves > 0);
    KCHECK(cross > 0);
    KCHECK_EQ(futex_waiters(), waiters);
}

/*
 * The outside review of src/sync: a requeue between two words in ONE
 * bucket (one lock; the waiter goes to the back of the list being
 * walked) moves the sleeper exactly once and loses nobody
 * (threadtest requeuebucket). From the kernel's side: some moves did
 * stay in their bucket, and no waiter is left.
 */
KTEST(a_futex_sleeper_requeued_within_one_bucket_moves_once)
{
    struct sync_stats s0, s1;
    sync_stats_get(&s0);
    uint32_t waiters = futex_waiters();
    const char *argv[] = { "threadtest", "requeuebucket" };
    struct cred user = CRED_USER;
    KCHECK_EQ(run_as(argv, 2, &user), 0);
    sync_stats_get(&s1);
    uint64_t moves = s1.total.futex_requeue_moves - s0.total.futex_requeue_moves;
    uint64_t cross = s1.total.futex_requeue_cross - s0.total.futex_requeue_cross;
    kprintf("(%lu moves, %lu within one bucket) ", moves, moves - cross);
    KCHECK(moves >= 4095);
    KCHECK(moves > cross);
    KCHECK_EQ(futex_waiters(), waiters);
}

/*
 * K44: a crash in a thread made by SYS_THREAD lists the thread's callers
 * up to its start function, and the list ends there cleanly (the start
 * function's frame has rbp = 0 and a zero return address).
 */
KTEST(a_crash_in_a_thread_lists_its_callers)
{
    const char *argv[] = { "threadtest", "deepcrash" };
    struct cred user = CRED_USER;
    struct process *p = start_as(argv, 2, &user);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    int64_t pid = p->pid;
    KCHECK_EQ(finish(p, 10000), EXIT_CRASHED(14));
    char trace[PROCESS_CRASH_TRACE_MAX];
    KCHECK(process_last_crash(pid, trace, sizeof trace));
    /* Innermost first: where it crashed, then each caller. */
    const char *deepest = strstr(trace, "crash_deepest");
    const char *deeper = strstr(trace, "< crash_deeper");
    const char *start = strstr(trace, "< crash_deep+");
    const char *runtime = strstr(trace, "< thread_start");
    bool order = deepest == trace && deeper != NULL && start != NULL && runtime != NULL &&
                 deeper < start && start < runtime;
    /* ... and nothing after the thread's start function. */
    bool ends = runtime != NULL && strchr(runtime + 1, '<') == NULL;
    if (!order || !ends)
        kprintf("  crash trace: %s\n", trace);
    KCHECK(order);
    KCHECK(ends);
}

KTEST(killing_a_program_ends_every_thread_even_blocked_ones)
{
    struct mem_snapshot idle;
    mem_snapshot_now(&idle);
    const char *argv[] = { "threadtest", "blocked" };
    struct cred user = CRED_USER;
    struct process *p = start_as(argv, 2, &user);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    /* main + 10 + one more for each of the two block_join threads. */
    uint64_t deadline = timer_deadline_ms(10000);
    while (process_thread_count(p) < 13 && timer_ticks() < deadline)
        thread_sleep_ms(5);
    KCHECK_EQ(process_thread_count(p), 13);
    thread_sleep_ms(20);                /* let them all reach their waits */
    KCHECK_EQ(process_kill(p), 0);
    KCHECK_EQ(finish(p, 10000), EXIT_KILLED);
    struct mem_snapshot after;
    KCHECK(mem_settle(idle.threads, 10000, &after));
    /* Not more threads than before: an earlier test's thread may end
     * meanwhile (one fewer), which is no leak. The leak checks are the
     * two below. */
    KCHECK(after.threads <= idle.threads);
    KCHECK_EQ(thread_objects_live(), 0);
    KCHECK_EQ(futex_waiters(), 0);
}

/*
 * K6: creating and ending many processes and threads gives back every
 * page and every heap object - kernel stacks, page tables of the kernel
 * area they used, FPU areas, thread handle objects, descriptors.
 */
/* The work of the test below: threadtest's 300 threads, then forty
 * programs alive at the same time - three times. 0 if it all went as it
 * should (KCHECK works only in the test itself). */
static int many_rounds(const struct cred *user)
{
    const char *many[] = { "threadtest", "many", "300" };
    const char *quick[] = { "spin", "1" };
    int bad = 0;
    for (int round = 0; round < 3; round++) {
        if (run_as(many, 3, user) != 0)
            bad++;
        struct process *ps[40];
        for (int i = 0; i < 40; i++) {
            ps[i] = start_as(quick, 2, user);
            if (ps[i] == NULL)
                bad++;
        }
        for (int i = 0; i < 40; i++)
            if (ps[i] != NULL && finish(ps[i], 30000) != 0)
                bad++;
    }
    return bad;
}

KTEST(many_processes_and_threads_give_back_all_kernel_memory)
{
    struct cred user = CRED_USER;
    const char *many[] = { "threadtest", "many", "300" };
    struct mem_snapshot idle, before, after;
    /* Earlier tests leave TCP connections in TIME_WAIT (60 s): ended
     * now, so none is freed in the middle of this measurement (K84). */
    tcp_end_time_wait_for_tests();
    mem_snapshot_now(&idle);
    /* A warm-up round: the heap's caches grow once and stay. */
    KCHECK_EQ(run_as(many, 3, &user), 0);
    KCHECK(mem_settle(idle.threads, 10000, &before));

    /* A thread an earlier test left behind can end in the middle (two
     * full runs saw one fewer thread and 3 fewer heap objects after):
     * that is no leak but spoils the comparison, so measure once more
     * from where things stand then. A real leak shows up both times. */
    bool settled = false;
    for (int attempt = 0; attempt < 2; attempt++) {
        KCHECK_EQ(many_rounds(&user), 0);
        tcp_end_time_wait_for_tests();      /* none of ours, but be sure */
        settled = mem_settle_like(&before, 10000, &after);
        if (attempt == 0 && after.threads < before.threads) {
            kprintf("(an earlier test's thread ended meanwhile: measuring again) ");
            KCHECK(mem_settle(after.threads, 10000, &before));
            continue;
        }
        break;
    }
    KCHECK(settled);
    KCHECK(after.threads <= before.threads); /* fewer: an earlier test's thread ended; no leak */
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
    KCHECK_EQ(after.empty_kernel_tables, 0);
    KCHECK_EQ(thread_objects_live(), 0);
}

/* The CPU time of `p` so far, in ms (from the task manager's list). */
static uint64_t cpu_ms_of(struct process *p)
{
    static struct process_entry list[PROCESS_LIST_MAX];
    size_t n = process_list(list, PROCESS_LIST_MAX, 0);
    for (size_t i = 0; i < n; i++)
        if (list[i].pid == process_pid(p))
            return list[i].cpu_time_ms;
    return 0;
}

/*
 * K4: with every CPU busy, the levels share the processor in proportion
 * to their weights (normal 16 : idle 1 - sched.c), and none starves.
 * One spinning program per CPU at each of the two levels keeps every CPU
 * busy whatever the CPU count.
 */
KTEST(priority_levels_share_the_processor_and_none_starves)
{
    uint32_t cpus = 0;                  /* (no popcount in the kernel build) */
    for (uint64_t online = smp_online_cpus(); online != 0; online &= online - 1)
        cpus++;
    if (cpus > 8)
        cpus = 8;
    struct process *normal[8] = { 0 }, *idle[8] = { 0 };
    const char *argv[] = { "spin" };
    struct cred user = CRED_USER;
    for (uint32_t i = 0; i < cpus; i++) {
        normal[i] = start_as(argv, 1, &user);
        idle[i] = start_as(argv, 1, &user);
        KCHECK(normal[i] != NULL && idle[i] != NULL);
        if (normal[i] == NULL || idle[i] == NULL)
            goto out;
        KCHECK_EQ(process_set_priority(idle[i], SCHED_PRIORITY_IDLE), 0);
        KCHECK_EQ(process_priority(idle[i]), SCHED_PRIORITY_IDLE);
    }
    thread_sleep_ms(50);
    uint64_t n0 = 0, i0 = 0;
    for (uint32_t i = 0; i < cpus; i++) {
        n0 += cpu_ms_of(normal[i]);
        i0 += cpu_ms_of(idle[i]);
    }
    thread_sleep_ms(1500);
    uint64_t n1 = 0, i1 = 0;
    for (uint32_t i = 0; i < cpus; i++) {
        n1 += cpu_ms_of(normal[i]);
        i1 += cpu_ms_of(idle[i]);
    }
    uint64_t normal_ms = n1 - n0, idle_ms = i1 - i0;
    kprintf("(%u CPU(s): normal %lu ms, idle %lu ms) ", cpus, normal_ms, idle_ms);
    KCHECK(idle_ms > 0);                    /* not starved */
    KCHECK(normal_ms > 4 * idle_ms);        /* 16 : 1 in theory */
out:
    for (uint32_t i = 0; i < cpus; i++) {
        if (normal[i] != NULL) {
            process_kill(normal[i]);
            finish(normal[i], 10000);
        }
        if (idle[i] != NULL) {
            process_kill(idle[i]);
            finish(idle[i], 10000);
        }
    }
}

KTEST(a_suspended_program_uses_no_cpu_and_a_kill_still_ends_it)
{
    const char *argv[] = { "threadtest", "spin" };
    struct cred user = CRED_USER;
    struct process *p = start_as(argv, 2, &user);
    KCHECK(p != NULL);
    if (p == NULL)
        return;
    thread_sleep_ms(50);
    KCHECK_EQ(process_thread_count(p), 5);
    KCHECK_EQ(process_set_suspended(p, true), 0);
    KCHECK(process_is_suspended(p));
    thread_sleep_ms(30);
    uint64_t before = cpu_ms_of(p);
    thread_sleep_ms(300);
    KCHECK(cpu_ms_of(p) <= before + 2);
    KCHECK_EQ(process_set_suspended(p, false), 0);
    thread_sleep_ms(100);
    KCHECK(cpu_ms_of(p) > before + 10);
    KCHECK_EQ(process_set_suspended(p, true), 0);
    KCHECK_EQ(process_kill(p), 0);
    KCHECK_EQ(finish(p, 10000), EXIT_KILLED);
}

/* K868: the clear-ID wake of a thread whose word's shared object was
 * freed meanwhile never reaches a sleeper on another object that came to
 * live at the same kernel address: the futex name carries the object's
 * serial (threadtest clearidstranger has the details). */
KTEST(a_clear_id_wake_never_reaches_a_stranger_on_a_reused_object)
{
    const char *argv[] = { "threadtest", "clearidstranger" };
    struct cred user = CRED_USER;
    KCHECK_EQ(run_as(argv, 2, &user), 0);
    KCHECK_EQ(futex_waiters(), 0);
}
