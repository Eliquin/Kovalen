/*
 * sched_bench.c - benchmarks of the scheduler, its waits and the locks
 * (src/test/kbench.h). `make bench KBENCH=sched` runs them.
 *
 *   sched.switch   giving up the processor with nobody else to run; a
 *                  round trip between two threads through wait queues (a
 *                  wake and a switch each way, often across processors);
 *                  the latency from a wake to the woken thread running -
 *                  each with plain and with sync wake-ups (K364);
 *                  making and joining a thread.
 *   sched.sleep    how late a sleep of 100 us and of 1 ms ends (timer
 *                  precision: the one-shot timers of the tickless clock).
 *   sched.locks    a spinlock, a mutex and a semaphore taken and given
 *                  back with nobody else wanting them.
 *   sched.clock    reading the monotonic and the real-time clock.
 *   sched.report   thread_snapshot (Task Manager's list, with every
 *                  thread's stack scanned for its high-water mark).
 *   sched.parallel the same mutex and the same spinlock from 1, 2 and 4
 *                  threads; 1, 2 and 4 pairs of threads in round trips at
 *                  once (every block and wake takes the one wait_lock:
 *                  the outside review's likely bottleneck); yields. With
 *                  the lock counters of the spinlock and mutex runs as
 *                  values (sync/sync_stats.h, G2c: MUTEX_SPIN_NS).
 *
 *   sched.futex    the futex table (sync/futex.c, K363): FUTEX_WAKE of a
 *                  word nobody sleeps on - the hash, the bucket lock and
 *                  the bucket's walk - from 1, 2 and 4 threads, each on
 *                  words of its own (no sharing in the program's view: any
 *                  slowdown with more threads is the table's, buckets
 *                  sharing a lock or a cache line).
 *
 * Futex sleeps wait on user memory; they are measured with the programs
 * (proc.syscall: futex_wake_200_sleepers).
 */
#include <stdint.h>
#include "test/kbench.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sched/clock.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "sync/semaphore.h"
#include "sync/futex.h"
#include "sync/sync_stats.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "abi/clock.h"
#include "lib/string.h"
#include "lib/bits.h"
#include "sched/rgroup.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "arch/x86_64/smp.h"

/* ------------------------------------------------------ round trips -- */

/*
 * Two threads hand a turn back and forth through two wait queues, the way
 * a request and its answer do between a program and a service. The
 * helper stamps the moment it wakes the main thread, so the main thread
 * can also measure the latency from that wake to running again.
 */
struct pingpong {
    bool sync;                  /* wake with wait_queue_wake_one_sync    */
    struct spinlock lock;
    struct wait_queue main_queue, helper_queue;
    int turn;                   /* 0: main's, 1: the helper's (lock)     */
    bool quit;                  /* (lock)                                */
    uint64_t woken_at;          /* when the helper woke main (lock)      */
    struct thread *helper;
};

static int pingpong_helper(void *argument)
{
    struct pingpong *pp = argument;
    uint64_t flags = spin_lock_irqsave(&pp->lock);
    for (;;) {
        while (pp->turn != 1 && !pp->quit)
            wait_queue_wait(&pp->helper_queue, &pp->lock, WAIT_FOREVER);
        if (pp->quit)
            break;
        pp->turn = 0;
        pp->woken_at = timer_uptime_ns();
        if (pp->sync)
            wait_queue_wake_one_sync(&pp->main_queue);
        else
            wait_queue_wake_one(&pp->main_queue);
    }
    spin_unlock_irqrestore(&pp->lock, flags);
    return 0;
}

static bool pingpong_start(struct pingpong *pp, bool sync)
{
    memset(pp, 0, sizeof *pp);
    pp->sync = sync;
    pp->lock = (struct spinlock)SPINLOCK_INIT("bench pingpong");
    wait_queue_init(&pp->main_queue, "bench main");
    wait_queue_init(&pp->helper_queue, "bench helper");
    pp->helper = thread_create("bench helper", pingpong_helper, pp);
    return pp->helper != NULL;
}

static void pingpong_stop(struct pingpong *pp)
{
    uint64_t flags = spin_lock_irqsave(&pp->lock);
    pp->quit = true;
    wait_queue_wake_all(&pp->helper_queue);
    spin_unlock_irqrestore(&pp->lock, flags);
    thread_join(pp->helper);
}

/* One round trip; returns the wake-to-run latency of its second half. */
static uint64_t pingpong_once(struct pingpong *pp)
{
    uint64_t flags = spin_lock_irqsave(&pp->lock);
    pp->turn = 1;
    if (pp->sync)
        wait_queue_wake_one_sync(&pp->helper_queue);
    else
        wait_queue_wake_one(&pp->helper_queue);
    while (pp->turn != 0)
        wait_queue_wait(&pp->main_queue, &pp->lock, WAIT_FOREVER);
    uint64_t latency = timer_uptime_ns() - pp->woken_at;
    spin_unlock_irqrestore(&pp->lock, flags);
    return latency;
}

static void round_trips(void *arg, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++)
        pingpong_once(arg);
}

static void yields(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++)
        thread_yield();
}

static int nothing(void *argument)
{
    (void)argument;
    return 0;
}

static void create_join(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++) {
        struct thread *t = thread_create("bench short", nothing, NULL);
        if (t != NULL)
            thread_join(t);
    }
}

KBENCH(sched_switch)
{
    kbench_time(kb, "yield_alone", yields, NULL);
    static const char *const trip[] = { "round_trip_two_threads", "round_trip_two_threads_sync" };
    static const char *const wake[] = { "wake_to_run", "wake_to_run_sync" };
    for (int sync = 0; sync < 2; sync++) {
        struct pingpong *pp = kmalloc(sizeof *pp);
        if (pp == NULL || !pingpong_start(pp, sync)) {
            kfree(pp);
            kbench_fail(kb, "no helper thread for the round trips");
            return;
        }
        kbench_time(kb, trip[sync], round_trips, pp);
        kbench_latency_begin(kb);
        for (int i = 0; i < 4000; i++)
            kbench_record(kb, pingpong_once(pp));
        kbench_latency_end(kb, wake[sync]);
        pingpong_stop(pp);
        kfree(pp);
    }
    kbench_time(kb, "thread_create_join", create_join, NULL);
}

/* ------------------------------------------------------------ sleep -- */

KBENCH(sched_sleep)
{
    static const uint64_t lengths[] = { 100000, 1000000 };
    static const char *const labels[] = { "sleep_100us_late_by", "sleep_1ms_late_by" };
    for (int k = 0; k < 2; k++) {
        kbench_latency_begin(kb);
        for (int i = 0; i < 300; i++) {
            uint64_t start = timer_uptime_ns();
            thread_sleep_ns(lengths[k]);
            uint64_t took = timer_uptime_ns() - start;
            kbench_record(kb, took > lengths[k] ? took - lengths[k] : 0);
        }
        kbench_latency_end(kb, labels[k]);
    }
}

/* ------------------------------------------------------------ locks -- */

static struct spinlock bench_spin = SPINLOCK_INIT("bench spin");
static struct mutex bench_mutex = MUTEX_INIT(bench_mutex, "bench mutex");
static uint64_t bench_counter;

static void spin_pairs(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t flags = spin_lock_irqsave(&bench_spin);
        bench_counter++;
        spin_unlock_irqrestore(&bench_spin, flags);
    }
}

static void mutex_pairs(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++) {
        mutex_lock(&bench_mutex);
        bench_counter++;
        mutex_unlock(&bench_mutex);
    }
}

static void semaphore_pairs(void *arg, uint64_t n)
{
    struct semaphore *s = arg;
    for (uint64_t i = 0; i < n; i++) {
        semaphore_down(s);
        semaphore_up(s);
    }
}

KBENCH(sched_locks)
{
    kbench_time(kb, "spinlock_irqsave_uncontended", spin_pairs, NULL);
    kbench_time(kb, "mutex_uncontended", mutex_pairs, NULL);
    struct semaphore s;
    semaphore_init(&s, 1, "bench semaphore");
    kbench_time(kb, "semaphore_uncontended", semaphore_pairs, &s);
}

/* ------------------------------------------------------------ clock -- */

static void read_monotonic(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++)
        (void)timer_uptime_ns();
}

static void read_realtime(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t now;
        (void)clock_realtime_ns(&now);
    }
}

KBENCH(sched_clock)
{
    kbench_time(kb, "monotonic_ns", read_monotonic, NULL);
    kbench_time(kb, "realtime_ns", read_realtime, NULL);
}

/* ----------------------------------------------------------- report -- */

#define SNAPSHOT_MAX 512

static void snapshot(void *arg, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++)
        (void)thread_snapshot(arg, SNAPSHOT_MAX);
}

KBENCH(sched_report)
{
    struct thread_info *infos = kmalloc(SNAPSHOT_MAX * sizeof *infos);
    if (infos == NULL) {
        kbench_fail(kb, "no memory for the snapshot");
        return;
    }
    kbench_value(kb, "threads", "count", thread_snapshot(infos, SNAPSHOT_MAX));
    kbench_time(kb, "thread_snapshot", snapshot, infos);
    kfree(infos);
}

/* --------------------------------------------------------- parallel -- */

static void par_spin(void *arg, unsigned thread, uint64_t n)
{
    (void)thread;
    spin_pairs(arg, n);
}

static void par_mutex(void *arg, unsigned thread, uint64_t n)
{
    (void)thread;
    mutex_pairs(arg, n);
}

static void par_yield(void *arg, unsigned thread, uint64_t n)
{
    (void)thread;
    yields(arg, n);
}

/* Thread i of kbench_parallel ping-pongs with its own helper i. */
static void par_round_trips(void *arg, unsigned thread, uint64_t n)
{
    struct pingpong *pairs = arg;
    round_trips(&pairs[thread], n);
}

KBENCH(sched_parallel)
{
    static const unsigned counts[] = { 1, 2, 4 };
    static const char *const spin[] = { "spinlock_1_thread", "spinlock_2_threads",
                                        "spinlock_4_threads" };
    static const char *const mutex[] = { "mutex_1_thread", "mutex_2_threads",
                                         "mutex_4_threads" };
    static const char *const trips[] = { "round_trips_1_pair", "round_trips_2_pairs",
                                         "round_trips_4_pairs" };
    static const char *const yield[] = { "yield_1_thread", "yield_2_threads",
                                         "yield_4_threads" };
    struct sync_stats s0, s1;
    sync_stats_get(&s0);
    for (int i = 0; i < 3; i++)
        kbench_parallel(kb, spin[i], counts[i], par_spin, NULL);
    sync_stats_get(&s1);
    kbench_value(kb, "spinlock_runs_contended", "count",
                 s1.total.spin_contended - s0.total.spin_contended);
    uint64_t spins = s1.total.spin_timed - s0.total.spin_timed;
    kbench_value(kb, "spinlock_runs_mean_wait", "ns",
                 spins ? (s1.spin_wait_ns - s0.spin_wait_ns) / spins : 0);

    /* What the mutex runs did (sync/sync_stats.h): how often a waiter
     * got it by spinning, how long that took, how often MUTEX_SPIN_NS ran
     * out first, and how often it slept - the numbers MUTEX_SPIN_NS is
     * judged by (G2c). Values, not judged. */
    sync_stats_get(&s0);
    for (int i = 0; i < 3; i++)
        kbench_parallel(kb, mutex[i], counts[i], par_mutex, NULL);
    sync_stats_get(&s1);
    uint64_t timed = s1.total.mutex_spin_timed - s0.total.mutex_spin_timed;
    kbench_value(kb, "mutex_runs_spins", "count",
                 s1.total.mutex_spins - s0.total.mutex_spins);
    kbench_value(kb, "mutex_runs_spin_taken", "count",
                 s1.total.mutex_spin_taken - s0.total.mutex_spin_taken);
    kbench_value(kb, "mutex_runs_spin_mean", "ns",
                 timed ? (s1.mutex_spin_ns - s0.mutex_spin_ns) / timed : 0);
    kbench_value(kb, "mutex_runs_spin_budget_out", "count",
                 s1.total.mutex_spin_budget_out - s0.total.mutex_spin_budget_out);
    kbench_value(kb, "mutex_runs_sleeps", "count",
                 s1.total.mutex_sleeps - s0.total.mutex_sleeps);
    kbench_value(kb, "mutex_runs_handoffs", "count",
                 s1.total.mutex_handoffs - s0.total.mutex_handoffs);

    struct pingpong *pairs = kzalloc(4 * sizeof *pairs);
    int started = 0;
    while (pairs != NULL && started < 4 && pingpong_start(&pairs[started], false))
        started++;
    if (started == 4) {
        for (int i = 0; i < 3; i++)
            kbench_parallel(kb, trips[i], counts[i], par_round_trips, pairs);
    } else {
        kbench_fail(kb, "only %d of 4 round-trip helpers could be made", started);
    }
    for (int i = 0; i < started; i++)
        pingpong_stop(&pairs[i]);
    kfree(pairs);

    for (int i = 0; i < 3; i++)
        kbench_parallel(kb, yield[i], counts[i], par_yield, NULL);
}

/* ---------------------------------------------------------- futexes -- */

/*
 * A kernel thread has no process, so futex.c keys these words as private
 * ones of the "address space" given: any distinct pointer will do, since
 * a wake with nobody asleep never reads the word. Thread t cycles over
 * FUTEX_WORDS words of its own, FUTEX_STRIDE apart, at a user address.
 */
#define FUTEX_WORDS   16
#define FUTEX_STRIDE  64
#define FUTEX_BASE    0x0000100000000000ull
static uint8_t futex_space_tag;
static uint32_t futex_wrong;            /* wakes that woke someone (atomic) */

static void futex_wakes(unsigned thread, uint64_t n)
{
    struct address_space *space = (struct address_space *)&futex_space_tag;
    uintptr_t base = FUTEX_BASE + (uintptr_t)thread * FUTEX_WORDS * FUTEX_STRIDE;
    for (uint64_t i = 0; i < n; i++)
        if (futex_wake(space, base + (i % FUTEX_WORDS) * FUTEX_STRIDE, 1) != 0)
            __atomic_add_fetch(&futex_wrong, 1, __ATOMIC_RELAXED);
}

static void wake_nobody(void *arg, uint64_t n)
{
    (void)arg;
    futex_wakes(0, n);
}

static void par_wake_nobody(void *arg, unsigned thread, uint64_t n)
{
    (void)arg;
    futex_wakes(thread, n);
}

KBENCH(sched_futex)
{
    static const unsigned counts[] = { 1, 2, 4 };
    static const char *const wakes[] = { "wake_nobody_1_thread", "wake_nobody_2_threads",
                                         "wake_nobody_4_threads" };
    kbench_time(kb, "wake_nobody", wake_nobody, NULL);
    for (int i = 0; i < 3; i++)
        kbench_parallel(kb, wakes[i], counts[i], par_wake_nobody, NULL);
    if (__atomic_load_n(&futex_wrong, __ATOMIC_RELAXED) != 0)
        kbench_fail(kb, "%u wakes of unused words did not return 0", futex_wrong);
}

/* ----------------------------------------------------- resource groups -- */

/*
 * sched.rgroup: what resource groups (sched/rgroup.h) cost the scheduler -
 * a charge at every switch of a member's thread, uncapped (one atomic add)
 * and capped (the period under the group's leaf lock) - and how well a
 * cap holds: a group capped at 300 permille with a busy program per CPU,
 * its measured share over a second (as a value; the KTEST checks 280-320).
 * Threads outside any group pay nothing at all (the scheduler checks for a
 * group first): the other sched suites show that, before and after.
 */
static void charge_many(void *arg, uint64_t n)
{
    struct rgroup *g = arg;
    uint64_t now = timer_uptime_ns();
    for (uint64_t i = 0; i < n; i++)
        rgroup_charge(g, 1000, now);
}

KBENCH(sched_rgroup)
{
    struct rgroup *g = rgroup_create("bench");
    if (g == NULL) {
        kbench_fail(kb, "no memory for a resource group");
        return;
    }
    kbench_time(kb, "charge_uncapped", charge_many, g);
    rgroup_set_cpu_cap(g, RGROUP_CPU_CAP_MAX);  /* capped, never reached */
    kbench_time(kb, "charge_capped", charge_many, g);

    uint32_t cpus = (uint32_t)popcount64(smp_online_cpus());
    uint32_t n = cpus == 0 ? 1 : cpus > 8 ? 8 : cpus;
    rgroup_set_cpu_cap(g, 300);
    struct process *busy[8] = { NULL };
    struct cred root = CRED_ROOT;
    const char *argv[] = { "spin" };
    bool ok = true;
    for (uint32_t i = 0; i < n && ok; i++)
        ok = process_spawn_grouped("spin", argv, 1, NULL, "/", 0, &root, NULL, NULL, g,
                                   &busy[i]) == 0;
    if (ok) {
        thread_sleep_ms(300);
        struct rgroup_stats a, b;
        rgroup_get_stats(g, &a);
        uint64_t start = timer_uptime_ns();
        thread_sleep_ms(1000);
        rgroup_get_stats(g, &b);
        uint64_t elapsed = timer_uptime_ns() - start;
        kbench_value(kb, "cap_300_share", "permille",
                     (b.cpu_ns - a.cpu_ns) * 1000 / (elapsed * n));
    } else {
        kbench_fail(kb, "the busy programs could not start");
    }
    for (uint32_t i = 0; i < n; i++) {
        if (busy[i] == NULL)
            continue;
        process_kill(busy[i]);
        int code;
        process_wait(busy[i], &code, false, WAIT_FOREVER);
        process_release(busy[i]);
    }
    rgroup_put(g);
}
