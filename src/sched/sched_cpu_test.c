/*
 * sched_cpu_test.c - tests for the v0.3 scheduler work: run queues per
 * CPU (K4), CPU time measured by the clock (K80), precise sleeps and the
 * clocks of SYS_CLOCK. Run them with TEST_SMP=4 as well: most of what
 * they check only shows with several CPUs.
 *
 * TIMING UNDER EMULATION
 * The tests run in QEMU, often next to other virtual machines on a busy
 * host, which can stop a virtual CPU for milliseconds at any moment. So
 * timing checks use medians of many measurements and bounds that are
 * generous - but still fail on what they guard against (a sleep rounded
 * up to the 1 ms tick, a level that gets the wrong share).
 *
 * As in sched_test.c: every test joins its threads before it checks
 * anything, and the data they share is static.
 */
#include <stdint.h>
#include "sched/thread.h"
#include "sched/wait.h"
#include "sched/clock.h"
#include "sched/sched_internal.h"
#include "sched/preempt.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/lapic.h"
#include "drivers/timer.h"
#include "drivers/rtc.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/cpu.h"
#include "mm/leakcheck.h"
#include "abi/clock.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/time.h"
#include "lib/string.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "test/ktest.h"

#define NS_PER_US ((uint64_t)1000)
#define MAX_TEST_CPUS 8

static uint32_t online_count(void)
{
    uint32_t n = 0;                     /* (no popcount in the kernel build) */
    for (uint64_t online = smp_online_cpus(); online != 0; online &= online - 1)
        n++;
    return n;
}

static void sort_u64(uint64_t *v, size_t n)
{
    for (size_t i = 1; i < n; i++)
        for (size_t j = i; j > 0 && v[j - 1] > v[j]; j--) {
            uint64_t x = v[j];
            v[j] = v[j - 1];
            v[j - 1] = x;
        }
}

/* ----------------------------------------------------- the clocks ---- */

static volatile uint64_t handoff_latest;
static volatile uint32_t handoff_backwards;

/* A fixed number of readings per thread, with a pause between them, not
 * "as fast as possible until told to stop": under emulation the clock may
 * be the HPET, and four CPUs reading it without a break starve the
 * emulator's own timers (its CPUs then went seconds without a tick). */
enum { HANDOFF_READINGS = 4000, HANDOFF_PAUSE = 200 };

/* Each reading must be at least the latest one any CPU published before
 * it (the publication happens-before the reading). */
static int clock_handoff(void *argument)
{
    (void)argument;
    for (int i = 0; i < HANDOFF_READINGS; i++) {
        uint64_t seen = __atomic_load_n(&handoff_latest, __ATOMIC_ACQUIRE);
        uint64_t now;
        if (clock_read(CLOCK_ID_MONOTONIC, &now) != 0 || now < seen)
            __atomic_add_fetch(&handoff_backwards, 1, __ATOMIC_RELAXED);
        while (now > seen && !__atomic_compare_exchange_n(&handoff_latest, &seen, now, false,
                                                         __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
            ;
        for (int j = 0; j < HANDOFF_PAUSE; j++)
            cpu_relax();
    }
    return 0;
}

KTEST(monotonic_clock_never_goes_back_when_cpus_hand_readings_over)
{
    uint32_t count = online_count() < 2 ? 2 : online_count();
    if (count > MAX_TEST_CPUS)
        count = MAX_TEST_CPUS;
    handoff_latest = 0;
    handoff_backwards = 0;
    struct thread *t[MAX_TEST_CPUS];
    for (uint32_t i = 0; i < count; i++)
        t[i] = thread_create("clock handoff", clock_handoff, NULL);
    for (uint32_t i = 0; i < count; i++)
        if (t[i] != NULL)
            thread_join(t[i]);
    for (uint32_t i = 0; i < count; i++)
        KCHECK(t[i] != NULL);
    KCHECK_EQ(handoff_backwards, 0);
    KCHECK(handoff_latest > 0);
}

KTEST(clocks_read_resolution_and_realtime_agree_with_the_date)
{
    uint64_t now = 0, real = 0;
    KCHECK_EQ(clock_read(CLOCK_ID_MONOTONIC, &now), 0);
    KCHECK(now > 0);
    KCHECK_EQ(clock_read(CLOCK_ID_COUNT, &now), -EINVAL);
    KCHECK_EQ(clock_read((uint64_t)-1, &now), -EINVAL);
    /* A kernel thread has no program: no process CPU time. */
    KCHECK_EQ(clock_read(CLOCK_ID_PROCESS_CPU, &now), -EINVAL);
    KCHECK_EQ(clock_read(CLOCK_ID_THREAD_CPU, &now), 0);
    KCHECK(timer_resolution_ns() >= 1 && timer_resolution_ns() <= NS_PER_MS);
    if (clock_realtime_ns(&real)) {
        int64_t seconds = 0;
        KCHECK(time_now(&seconds));
        /* The same second as the date (or the next, if it turned). */
        KCHECK((int64_t)(real / CLOCK_NS_PER_SECOND) <= seconds);
        KCHECK(seconds - (int64_t)(real / CLOCK_NS_PER_SECOND) <= 1);
        /* And it moves with the monotonic clock. */
        uint64_t real2 = 0;
        thread_sleep_ms(30);
        KCHECK(clock_realtime_ns(&real2));
        KCHECK(real2 >= real + 20 * NS_PER_MS);
        KCHECK(real2 <= real + 1200 * NS_PER_MS);   /* may step to the next second */
    }
}

/* ------------------------------------------------- precise sleeps ---- */

/*
 * A 300 us sleep must end after 300 us, never before, and - with one-shot
 * timer events - soon after: the median overshoot of 41 sleeps is below
 * 250 us. Rounded up to the next 1 ms tick, overshoots spread evenly over
 * 0-1000 us (median ~500); that this median comes out below 250 by chance
 * has a probability of about 3 in 10,000 per round. A round can be ruined
 * by a busy host, so up to three rounds are tried.
 */
KTEST(short_sleeps_end_at_their_deadline_not_at_the_next_tick)
{
    enum { SLEEPS = 41, ROUNDS = 3 };
    const uint64_t duration = 300 * NS_PER_US, bound = 250 * NS_PER_US;
    bool precise = true;
    uint64_t online = smp_online_cpus();
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        if ((online >> i) & 1)
            precise = precise && timer_events_precise(i);
    static uint64_t overshoot[SLEEPS];
    uint64_t median = UINT64_MAX, shortest = UINT64_MAX;
    for (int round = 0; round < ROUNDS && median >= bound; round++) {
        for (int i = 0; i < SLEEPS; i++) {
            uint64_t start = timer_uptime_ns();
            thread_sleep_ns(duration);
            uint64_t slept = timer_uptime_ns() - start;
            if (slept < shortest)
                shortest = slept;
            overshoot[i] = slept > duration ? slept - duration : 0;
        }
        sort_u64(overshoot, SLEEPS);
        median = overshoot[SLEEPS / 2];
        kprintf("(%s: median overshoot %lu us, worst %lu us) ", timer_event_mode_name(0),
                median / NS_PER_US, overshoot[SLEEPS - 1] / NS_PER_US);
        if (!precise)
            break;                      /* no events here: only the floor */
    }
    KCHECK(shortest >= duration);       /* never early */
    if (precise)
        KCHECK(median < bound);
    else
        KCHECK(median < 3 * NS_PER_MS); /* rounded to the tick: still bounded */
}

KTEST(a_millisecond_wait_ends_within_its_millisecond)
{
    /* The old millisecond deadlines share the precise timer: a 2 ms wait
     * ends between 2 and 3 ms (plus noise), not at an extra tick. */
    enum { WAITS = 21 };
    static uint64_t took[WAITS];
    for (int i = 0; i < WAITS; i++) {
        uint64_t start = timer_uptime_ns();
        uint64_t flags = irq_save();
        int r = wait_queue_wait(NULL, NULL, timer_deadline_ms(2));
        irq_restore(flags);
        took[i] = timer_uptime_ns() - start;
        KCHECK_EQ(r, -ETIMEDOUT);
    }
    sort_u64(took, WAITS);
    kprintf("(median %lu us) ", took[WAITS / 2] / NS_PER_US);
    KCHECK(took[0] >= 2 * NS_PER_MS);
    KCHECK(took[WAITS / 2] < 5 * NS_PER_MS);
}

KTEST(absolute_deadline_sleeps_wake_at_the_moment)
{
    uint64_t deadline = timer_uptime_ns() + 5 * NS_PER_MS;
    KCHECK_EQ(clock_sleep(CLOCK_ID_MONOTONIC, CLOCK_SLEEP_ABSOLUTE, deadline, NULL), 0);
    uint64_t woke = timer_uptime_ns();
    KCHECK(woke >= deadline);
    KCHECK(woke < deadline + 200 * NS_PER_MS);

    /* A moment in the past: at once. */
    uint64_t start = timer_uptime_ns();
    KCHECK_EQ(clock_sleep(CLOCK_ID_MONOTONIC, CLOCK_SLEEP_ABSOLUTE, 1, NULL), 0);
    KCHECK(timer_uptime_ns() - start < 50 * NS_PER_MS);

    /* The same on the wall clock (if the date is known). */
    uint64_t real = 0;
    if (clock_realtime_ns(&real)) {
        /* The promise is about the wall clock, not the time slept: it
         * steps forward when the RTC's second ticks over (K104), and a
         * step between reading `real` and the sleep shortens the sleep -
         * correctly. So check the wall clock has reached the moment. */
        uint64_t target = real + 4 * NS_PER_MS;
        start = timer_uptime_ns();
        KCHECK_EQ(clock_sleep(CLOCK_ID_REALTIME, CLOCK_SLEEP_ABSOLUTE, target, NULL), 0);
        uint64_t took = timer_uptime_ns() - start;
        uint64_t real_after = 0;
        KCHECK(clock_realtime_ns(&real_after));
        KCHECK(real_after >= target);
        KCHECK(took < 300 * NS_PER_MS);
        KCHECK_EQ(clock_sleep(CLOCK_ID_REALTIME, CLOCK_SLEEP_ABSOLUTE, real / 2, NULL), 0);
    }
    /* Bad clocks and flags. */
    KCHECK_EQ(clock_sleep(CLOCK_ID_THREAD_CPU, 0, 1000, NULL), -EINVAL);
    KCHECK_EQ(clock_sleep(CLOCK_ID_MONOTONIC, 2, 1000, NULL), -EINVAL);
}

/* K156: the wall clock in nanoseconds would overflow in 2262. It is held
 * at its last whole second there, and the clock can't be set anywhere
 * near it: rtc_set checks the seconds before turning them into a date
 * (whose 32-bit year once made a date 4 billion years away look like
 * 2026). None of these reaches the chip. */
KTEST(wall_clock_stops_at_2262_and_far_dates_are_refused)
{
    const int64_t last = CLOCK_REALTIME_MAX_SECONDS * (int64_t)CLOCK_NS_PER_SECOND;
    KCHECK_EQ(clock_realtime_second_ns(0), 0);
    KCHECK_EQ(clock_realtime_second_ns(1700000000), 1700000000ll * 1000000000ll);
    KCHECK_EQ(clock_realtime_second_ns(CLOCK_REALTIME_MAX_SECONDS), last);
    KCHECK_EQ(clock_realtime_second_ns(CLOCK_REALTIME_MAX_SECONDS + 1), last);
    KCHECK_EQ(clock_realtime_second_ns(INT64_MAX), last);
    KCHECK(last <= INT64_MAX - (int64_t)(CLOCK_NS_PER_SECOND - 1));  /* its end fits */

    KCHECK_EQ(rtc_set(CLOCK_SET_MIN_SECONDS - 1), -EINVAL);
    KCHECK_EQ(rtc_set(CLOCK_SET_MAX_SECONDS + 1), -EINVAL);
    KCHECK_EQ(rtc_set(CLOCK_REALTIME_MAX_SECONDS + 1), -EINVAL);
    KCHECK_EQ(rtc_set(135536078581689600ll), -EINVAL);  /* year 2^32 + 2026 */
    KCHECK_EQ(rtc_set(INT64_MAX), -EINVAL);
    KCHECK_EQ(rtc_set(-1), -EINVAL);
    uint64_t now;
    if (clock_realtime_ns(&now))
        KCHECK(now <= (uint64_t)(CLOCK_SET_MAX_SECONDS + 1) * CLOCK_NS_PER_SECOND);
}

static volatile int sleeper_result;
static volatile uint64_t sleeper_left;

static int long_sleeper(void *argument)
{
    (void)argument;
    uint64_t left = 0;
    sleeper_result = clock_sleep(CLOCK_ID_MONOTONIC, 0, 10000 * NS_PER_MS, &left);
    sleeper_left = left;
    return 0;
}

KTEST(an_interrupted_sleep_returns_eintr_with_the_time_left)
{
    sleeper_result = 1;
    sleeper_left = 0;
    struct thread *t = thread_create("long sleeper", long_sleeper, NULL);
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    thread_sleep_ms(30);
    thread_interrupt(t);
    thread_join(t);
    KCHECK_EQ(sleeper_result, -EINTR);
    KCHECK(sleeper_left > 5000 * NS_PER_MS && sleeper_left < 10000 * NS_PER_MS);
}

/* ------------------------------------------- CPU time by the clock ---- */

static volatile uint64_t busy_cpu_ns, busy_wall_ns;

static int busy_for_300ms(void *argument)
{
    (void)argument;
    struct thread *self = thread_current();
    uint64_t cpu0 = thread_cpu_time_ns(self);
    uint64_t start = timer_uptime_ns();
    while (timer_uptime_ns() - start < 300 * NS_PER_MS)
        cpu_relax();
    busy_cpu_ns = thread_cpu_time_ns(self) - cpu0;
    busy_wall_ns = timer_uptime_ns() - start;
    return 0;
}

KTEST(cpu_time_is_measured_with_the_clock)
{
    static struct cpu_sched_info before[MAX_CPUS], after[MAX_CPUS];
    uint64_t wall0 = timer_uptime_ns();
    size_t n = sched_cpu_snapshot(before, MAX_CPUS);

    struct thread *t = thread_create("busy 300 ms", busy_for_300ms, NULL);
    KCHECK(t != NULL);
    if (t != NULL)
        thread_join(t);

    size_t m = sched_cpu_snapshot(after, MAX_CPUS);
    uint64_t wall = timer_uptime_ns() - wall0;
    KCHECK_EQ(m, n);
    kprintf("(busy thread: %lu ms of CPU in %lu ms) ", busy_cpu_ns / NS_PER_MS,
            busy_wall_ns / NS_PER_MS);
    /* A spinning thread with the machine otherwise idle gets most of a
     * CPU, and never more than the time that passed. */
    KCHECK(busy_cpu_ns <= busy_wall_ns + NS_PER_MS);
    KCHECK(busy_cpu_ns >= busy_wall_ns / 2);
    /* Each CPU's busy + idle time is exactly the clock time it was
     * online: the snapshots, taken around the run, differ by the run. */
    for (size_t i = 0; i < n && i < m; i++) {
        uint64_t total = after[i].total_ns - before[i].total_ns;
        uint64_t idle = after[i].idle_ns - before[i].idle_ns;
        KCHECK(after[i].idle_ns <= after[i].total_ns);
        KCHECK(idle <= total);
        KCHECK(total <= wall + NS_PER_MS);
        KCHECK(total + 20 * NS_PER_MS >= wall);
        KCHECK_EQ(after[i].total_ticks, after[i].total_ns / NS_PER_MS);
    }
}

/* ------------------------------------- run queues per CPU (K4) ---- */

static volatile bool share_stop;

static int spin_until_stopped(void *argument)
{
    (void)argument;
    while (!__atomic_load_n(&share_stop, __ATOMIC_ACQUIRE))
        cpu_relax();
    return 0;
}

/*
 * One spinning kernel thread per CPU at each of the four levels. Each CPU
 * should end up running about one of each (balancing evens out the weights),
 * every CPU busy, and the levels sharing in proportion to their weights
 * 1 : 4 : 16 : 32. Over 2 s a CPU gives about 200 slices of 10 ms, of
 * which the idle level gets ~4: so the bounds are wide, but a scheduler
 * without stride sharing (all equal) or without balancing (two high
 * threads fighting on one CPU while another runs idle threads) misses
 * them.
 */
KTEST(every_cpu_runs_threads_and_levels_share_by_weight)
{
    uint32_t cpus = online_count();
    if (cpus > MAX_TEST_CPUS)
        cpus = MAX_TEST_CPUS;
    static struct thread *threads[SCHED_PRIORITY_LEVELS][MAX_TEST_CPUS];
    static uint64_t start_ns[SCHED_PRIORITY_LEVELS][MAX_TEST_CPUS];
    static struct cpu_sched_info before[MAX_CPUS], after[MAX_CPUS];
    share_stop = false;
    /* Heaviest first: then the first placement is already roughly even. */
    for (int level = SCHED_PRIORITY_LEVELS - 1; level >= 0; level--)
        for (uint32_t i = 0; i < cpus; i++)
            threads[level][i] = thread_create_at("share spinner", spin_until_stopped, NULL,
                                                 (uint8_t)level);
    thread_sleep_ms(200);               /* settle */
    for (int level = 0; level < SCHED_PRIORITY_LEVELS; level++)
        for (uint32_t i = 0; i < cpus; i++)
            start_ns[level][i] = threads[level][i] ? thread_cpu_time_ns(threads[level][i]) : 0;
    uint64_t wall0 = timer_uptime_ns();
    size_t n = sched_cpu_snapshot(before, MAX_CPUS);
    thread_sleep_ms(2000);
    size_t m = sched_cpu_snapshot(after, MAX_CPUS);
    uint64_t wall = timer_uptime_ns() - wall0;
    uint64_t used[SCHED_PRIORITY_LEVELS] = { 0 };
    uint32_t starved = 0;
    for (int level = 0; level < SCHED_PRIORITY_LEVELS; level++)
        for (uint32_t i = 0; i < cpus; i++) {
            if (threads[level][i] == NULL)
                continue;
            uint64_t got = thread_cpu_time_ns(threads[level][i]) - start_ns[level][i];
            used[level] += got;
            if (got == 0)
                starved++;
        }
    __atomic_store_n(&share_stop, true, __ATOMIC_RELEASE);
    for (int level = 0; level < SCHED_PRIORITY_LEVELS; level++)
        for (uint32_t i = 0; i < cpus; i++)
            if (threads[level][i] != NULL)
                thread_join(threads[level][i]);

    for (int level = 0; level < SCHED_PRIORITY_LEVELS; level++)
        for (uint32_t i = 0; i < cpus; i++)
            KCHECK(threads[level][i] != NULL);
    kprintf("(%u CPU(s), ms per level idle/low/normal/high: %lu/%lu/%lu/%lu; busy%%:",
            cpus, used[0] / NS_PER_MS, used[1] / NS_PER_MS, used[2] / NS_PER_MS,
            used[3] / NS_PER_MS);
    uint32_t lazy = 0;
    for (size_t i = 0; i < n && i < m; i++) {
        uint64_t total = after[i].total_ns - before[i].total_ns;
        uint64_t idle = after[i].idle_ns - before[i].idle_ns;
        uint64_t busy = total > idle ? (total - idle) * 100 / (total ? total : 1) : 0;
        kprintf(" %lu", busy);
        if (busy < 80)
            lazy++;
    }
    kprintf(") ");
    KCHECK_EQ(starved, 0);              /* nobody starves */
    KCHECK_EQ(lazy, 0);                 /* every CPU did the work */
    KCHECK(wall > 0);
    /* The shares: 32:16 = 2, 16:4 = 4, 4:1 = 4. */
    if (cpus == 1) {
        KCHECK(used[3] * 10 >= used[2] * 14 && used[3] * 10 <= used[2] * 28);
        KCHECK(used[2] * 10 >= used[1] * 25 && used[2] * 10 <= used[1] * 65);
        KCHECK(used[1] * 10 >= used[0] * 20 && used[1] * 10 <= used[0] * 80);
    } else {
        /* Across CPUs the shares are only as even as the threads' spread
         * (debt K101): a CPU that got two low threads gives each less. */
        KCHECK(used[3] * 10 >= used[2] * 13 && used[3] * 10 <= used[2] * 32);
        KCHECK(used[2] * 10 >= used[1] * 20 && used[2] * 10 <= used[1] * 80);
        KCHECK(used[1] * 10 >= used[0] * 12 && used[1] * 10 <= used[0] * 120);
    }
}

/*
 * The same property without timing (K453): the live test below measures
 * CPU shares, which the old rule passed now and then (1 run in 3 at its
 * bound). Here a model run queue runs on the scheduler's own stride
 * arithmetic (sched_join_pass, sched_stride_pick, sched_stride_charge,
 * which sched.c's queues use), so it gives the same answer every time:
 * a LOW thread runs alone for 1.5 s (charged nothing meanwhile, as on a
 * CPU), then an IDLE level joins and the two share 10 ms slices for
 * 200 ms. By the weights (1 : 4) IDLE gets exactly 4 of the 20 slices.
 * The old rule (join at the pass of the last turn given) put IDLE a
 * second of LOW's charge behind, and it got all 20.
 */
KTEST(a_level_joining_after_a_lone_run_joins_at_the_running_levels_time)
{
    const uint64_t slice = (uint64_t)SCHED_SLICE_MS * NS_PER_MS;
    const uint64_t lone_ns = 1500ull * NS_PER_MS;
    uint64_t pass[SCHED_PRIORITY_LEVELS] = { 0 };
    uint64_t pass_now = 12345;              /* any earlier history     */
    pass[SCHED_PRIORITY_LOW] = pass_now;    /* LOW was picked at it     */

    /* Nothing running: a joining level takes the last turn's pass. */
    KCHECK_EQ(sched_join_pass(pass_now, SCHED_PRIORITY_LEVELS, 0, lone_ns), pass_now);
    /* A running level that is behind the last turn never pulls it back. */
    KCHECK_EQ(sched_join_pass(pass_now, SCHED_PRIORITY_LOW, 0, 0), pass_now);

    /* IDLE joins after LOW's lone run: at LOW's pass plus its (capped)
     * run, not at pass_now. */
    uint64_t charged = sched_stride_charge(SCHED_PRIORITY_LOW, lone_ns);
    KCHECK(charged > 0);
    KCHECK_EQ(charged, sched_stride_charge(SCHED_PRIORITY_LOW, 1000ull * NS_PER_MS));  /* cap */
    pass[SCHED_PRIORITY_IDLE] = sched_join_pass(pass_now, SCHED_PRIORITY_LOW,
                                                pass[SCHED_PRIORITY_LOW], lone_ns);
    KCHECK_EQ(pass[SCHED_PRIORITY_IDLE], pass[SCHED_PRIORITY_LOW] + charged);
    /* LOW's slice ends (IDLE waits now) and it pays for the lone run. */
    pass[SCHED_PRIORITY_LOW] += charged;

    uint32_t ready = (1u << SCHED_PRIORITY_IDLE) | (1u << SCHED_PRIORITY_LOW);
    uint32_t idle_turns = 0, turns = 0;
    for (uint64_t t = 0; t < 200ull * NS_PER_MS; t += slice, turns++) {
        int level = sched_stride_pick(pass, ready);
        KCHECK(level == SCHED_PRIORITY_IDLE || level == SCHED_PRIORITY_LOW);
        if (level < 0)
            return;
        if (level == SCHED_PRIORITY_IDLE)
            idle_turns++;
        pass[level] += sched_stride_charge((uint8_t)level, slice);
    }
    KCHECK_EQ(turns, 20);
    KCHECK_EQ(idle_turns, 4);               /* a fifth: no burst, no starving */

    /* The pick: smallest pass, a tie to the higher level, none ready -1. */
    uint64_t tie[SCHED_PRIORITY_LEVELS] = { 7, 7, 9, 7 };
    KCHECK_EQ(sched_stride_pick(tie, 0xF), SCHED_PRIORITY_HIGH);
    KCHECK_EQ(sched_stride_pick(tie, 0x3), SCHED_PRIORITY_LOW);
    KCHECK_EQ(sched_stride_pick(tie, 0x4), SCHED_PRIORITY_NORMAL);
    KCHECK_EQ(sched_stride_pick(tie, 0), -1);
}

/*
 * A newcomer after a long lone run (G2b, from an outside review). A LOW
 * thread runs alone on each CPU for 1.5 s - never switched out for one of
 * its own level, so charged only at the switches other work causes. Then
 * an IDLE-level thread joins on each of those CPUs. Its level must join
 * at the current time: from its first 200 ms on it gets its weight's
 * share, 1 : 4 (a fifth), as in every later stretch. Before G2b it joined
 * at the pass of the last turn given, which a lone run doesn't move:
 * there it started the run's charge behind - up to a second at LOW's
 * stride is 250 ms at IDLE's - and had the CPU to itself meanwhile.
 * (LOW, not NORMAL, runs alone: the kernel's own NORMAL threads waking on
 * that CPU would otherwise move the time on now and then, and hide it.)
 * The thread that times it waits at HIGH, so its own wake-up (which
 * switches the CPU it runs on) doesn't move that CPU's time either.
 */
/* The HIGH thread that times it (the test's own thread is a kernel
 * thread without a process, whose priority is fixed). */
static struct {
    uint32_t newcomers;
    struct thread *late[MAX_TEST_CPUS];
    uint64_t got_ns, wall_ns;
} joining;

static int time_the_newcomers(void *argument)
{
    (void)argument;
    thread_sleep_ms(1500);              /* each spinner runs alone, uncharged */
    for (uint32_t i = 0; i < joining.newcomers; i++)
        joining.late[i] = thread_create_at("newcomer", spin_until_stopped, NULL,
                                           SCHED_PRIORITY_IDLE);
    uint64_t start[MAX_TEST_CPUS] = { 0 };
    for (uint32_t i = 0; i < joining.newcomers; i++)
        start[i] = joining.late[i] != NULL ? thread_cpu_time_ns(joining.late[i]) : 0;
    uint64_t wall0 = timer_uptime_ns();
    thread_sleep_ms(200);
    joining.got_ns = 0;
    for (uint32_t i = 0; i < joining.newcomers; i++)
        if (joining.late[i] != NULL)
            joining.got_ns += thread_cpu_time_ns(joining.late[i]) - start[i];
    joining.wall_ns = timer_uptime_ns() - wall0;
    return 0;
}

KTEST(a_level_joining_after_a_long_lone_run_gets_its_share_at_once)
{
    uint32_t cpus = online_count();
    if (cpus > MAX_TEST_CPUS)
        cpus = MAX_TEST_CPUS;
    /* With several CPUs the timing thread's CPU gets no newcomer (new
     * threads go to the least loaded CPUs, not to one running HIGH). */
    memset(&joining, 0, sizeof joining);
    joining.newcomers = cpus > 1 ? cpus - 1 : 1;
    static struct thread *lone[MAX_TEST_CPUS];
    share_stop = false;
    for (uint32_t i = 0; i < cpus; i++)
        lone[i] = thread_create_at("lone spinner", spin_until_stopped, NULL,
                                   SCHED_PRIORITY_LOW);
    struct thread *timer = thread_create_at("newcomer timing", time_the_newcomers, NULL,
                                            SCHED_PRIORITY_HIGH);
    if (timer != NULL)
        thread_join(timer);             /* (this thread sleeps meanwhile) */
    __atomic_store_n(&share_stop, true, __ATOMIC_RELEASE);
    bool made = timer != NULL;
    for (uint32_t i = 0; i < cpus; i++) {
        made &= lone[i] != NULL;
        if (lone[i] != NULL)
            thread_join(lone[i]);
    }
    for (uint32_t i = 0; i < joining.newcomers; i++) {
        made &= joining.late[i] != NULL;
        if (joining.late[i] != NULL)
            thread_join(joining.late[i]);
    }

    /* Each newcomer's part of its CPU in its first ~200 ms, in percent:
     * 20 by the weights; near 100 with the old burst. */
    uint64_t span = joining.wall_ns * joining.newcomers;
    uint64_t percent = joining.got_ns * 100 / (span > 0 ? span : 1);
    kprintf("(%u CPU(s), %u newcomer(s): %lu%% of their CPUs in the first %lu ms) ", cpus,
            joining.newcomers, percent, joining.wall_ns / NS_PER_MS);
    KCHECK(made);
    KCHECK(percent >= 5);               /* it runs: no starvation         */
    KCHECK(percent <= 30);              /* and no burst (19-22 measured)  */
    /* (This live check is timing-based; the rule itself is checked
     * deterministically by the model test above, K453.) */
}

/* A stress of everything that moves threads around: ping-pong pairs that
 * wake each other through wait queues (with a timeout that would reveal a
 * lost wake-up), threads that yield and sleep for microseconds so they
 * hop between CPUs, and threads that are interrupted ("killed") in the
 * middle of an interruptible wait. Afterwards no memory may be missing. */

enum { PAIRS_MAX = 2 * MAX_TEST_CPUS, ROUND_TRIPS = 1500 };

struct pingpong {
    struct spinlock   lock;
    struct wait_queue queue;
    int               turn;             /* 0: ping's turn, 1: pong's */
    int               done;
};

static struct pingpong pairs[PAIRS_MAX];
static volatile uint32_t lost_wakeups;

static int ping_or_pong(void *argument)
{
    uintptr_t code = (uintptr_t)argument;
    struct pingpong *p = &pairs[code >> 1];
    int me = (int)(code & 1);
    for (int i = 0; i < ROUND_TRIPS; i++) {
        uint64_t flags = spin_lock_irqsave(&p->lock);
        while (p->turn != me) {
            /* 5 s is forever here: only a lost wake-up gets this far. */
            if (wait_queue_wait(&p->queue, &p->lock, timer_deadline_ms(5000)) == -ETIMEDOUT &&
                p->turn != me) {
                __atomic_add_fetch(&lost_wakeups, 1, __ATOMIC_RELAXED);
                break;
            }
        }
        p->turn = !me;
        wait_queue_wake_all(&p->queue);
        spin_unlock_irqrestore(&p->lock, flags);
        if ((i & 15) == 0)
            thread_yield();
        if ((i & 63) == 7)
            thread_sleep_ns(50 * NS_PER_US);
    }
    return 0;
}

static struct wait_queue never_woken = WAIT_QUEUE_INIT(never_woken, "never woken");
static struct spinlock never_lock = SPINLOCK_INIT("never woken");
static volatile uint32_t victims_interrupted, victims_wrong;

static int victim(void *argument)
{
    (void)argument;
    uint64_t flags = spin_lock_irqsave(&never_lock);
    int r = wait_queue_wait_interruptible(&never_woken, &never_lock, WAIT_FOREVER);
    spin_unlock_irqrestore(&never_lock, flags);
    if (r == -EINTR)
        __atomic_add_fetch(&victims_interrupted, 1, __ATOMIC_RELAXED);
    else
        __atomic_add_fetch(&victims_wrong, 1, __ATOMIC_RELAXED);
    return 0;
}

static int killer(void *argument)
{
    int rounds = (int)(uintptr_t)argument;
    for (int i = 0; i < rounds; i++) {
        struct thread *v = thread_create("victim", victim, NULL);
        if (v == NULL)
            continue;
        if (i & 1)
            thread_sleep_ns(20 * NS_PER_US);    /* sometimes asleep, sometimes not yet */
        thread_interrupt(v);
        thread_join(v);
    }
    return 0;
}

KTEST(wake_sleep_migrate_and_interrupt_lose_no_wakeup_and_no_memory)
{
    uint32_t cpus = online_count();
    if (cpus > MAX_TEST_CPUS)
        cpus = MAX_TEST_CPUS;
    uint32_t pair_count = 2 * cpus;
    enum { KILLERS = 2, KILL_ROUNDS = 150 };
    static struct thread *players[2 * PAIRS_MAX], *killers[KILLERS];

    struct mem_snapshot before, after;
    mem_snapshot_now(&before);
    lost_wakeups = 0;
    victims_interrupted = 0;
    victims_wrong = 0;
    for (uint32_t p = 0; p < pair_count; p++) {
        pairs[p].lock = (struct spinlock)SPINLOCK_INIT("ping-pong");
        wait_queue_init(&pairs[p].queue, "ping-pong");
        pairs[p].turn = 0;
    }
    for (uint32_t i = 0; i < 2 * pair_count; i++)
        players[i] = thread_create("ping-pong", ping_or_pong, (void *)(uintptr_t)i);
    for (int k = 0; k < KILLERS; k++)
        killers[k] = thread_create("killer", killer, (void *)(uintptr_t)KILL_ROUNDS);
    for (uint32_t i = 0; i < 2 * pair_count; i++)
        if (players[i] != NULL)
            thread_join(players[i]);
    for (int k = 0; k < KILLERS; k++)
        if (killers[k] != NULL)
            thread_join(killers[k]);

    bool settled = mem_settle_like(&before, 10000, &after);
    for (uint32_t i = 0; i < 2 * pair_count; i++)
        KCHECK(players[i] != NULL);
    for (int k = 0; k < KILLERS; k++)
        KCHECK(killers[k] != NULL);
    KCHECK_EQ(lost_wakeups, 0);
    KCHECK_EQ(victims_wrong, 0);
    KCHECK_EQ(victims_interrupted, KILLERS * KILL_ROUNDS);
    for (uint32_t p = 0; p < pair_count; p++)
        KCHECK(wait_queue_empty(&pairs[p].queue));
    KCHECK(settled);
    KCHECK(after.threads <= before.threads); /* fewer: an earlier test's thread ended; no leak */
    KCHECK_EQ(after.heap_allocations, before.heap_allocations);
    KCHECK_EQ(after.comparable_pages, before.comparable_pages);
}

KTEST(idle_cpus_steal_and_busy_cpus_balance)
{
    /* With several CPUs, threads created on one CPU end up on the others:
     * the counters of stolen and pulled threads move, and every CPU
     * stays able to take work. On one CPU there is nothing to see. */
    uint32_t cpus = online_count();
    if (cpus < 2)
        return;
    static struct cpu_sched_info info[MAX_CPUS];
    share_stop = false;
    enum { N = 3 * MAX_TEST_CPUS };
    static struct thread *t[N];
    uint32_t count = 3 * (cpus > MAX_TEST_CPUS ? MAX_TEST_CPUS : cpus);
    for (uint32_t i = 0; i < count; i++)
        t[i] = thread_create("balance spinner", spin_until_stopped, NULL);
    thread_sleep_ms(300);
    size_t n = sched_cpu_snapshot(info, MAX_CPUS);
    uint32_t loaded = 0;
    for (size_t i = 0; i < n; i++)
        if (info[i].load > 0)
            loaded++;
    __atomic_store_n(&share_stop, true, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < count; i++)
        if (t[i] != NULL)
            thread_join(t[i]);
    uint64_t moved = 0;
    for (size_t i = 0; i < n; i++)
        moved += info[i].stolen + info[i].pulled;
    kprintf("(%u of %lu CPUs loaded; %lu threads moved so far) ", loaded, (uint64_t)n, moved);
    KCHECK_EQ(loaded, (uint32_t)n);
}

/* K104: the clock finds the chip's second boundary soon after boot (QEMU
 * has a real-time clock), so the wall clock stops stepping. */
KTEST(the_clock_lines_up_with_the_real_time_clock)
{
    for (int i = 0; i < 300 && !rtc_aligned(); i++)
        thread_sleep_ms(10);
    KCHECK(rtc_aligned());
}

/* Settings' Date & Time: root sets the clock (the chip follows, read
 * back), a year the chip can't hold is refused, and choosing a time zone
 * moves the clock by the difference and is saved in root's clock.conf.
 * A set keeps the clock lined up with the chip (K104): the chip starts
 * its new second at the write. */
KTEST(the_clock_can_be_set_and_given_a_time_zone)
{
    for (int i = 0; i < 300 && !rtc_aligned(); i++)
        thread_sleep_ms(10);                    /* as the K104 test: it may be early */
    int64_t before, later;
    KCHECK(time_now(&before));
    KCHECK_EQ(rtc_set(before + 3600), 0);
    KCHECK(time_now(&later));
    KCHECK(later >= before + 3600 && later <= before + 3602);
    struct date_time chip;
    KCHECK_EQ(rtc_read(&chip), 0);
    int64_t on_chip = time_to_unix(&chip);
    KCHECK(on_chip >= before + 3599 && on_chip <= before + 3602);
    KCHECK_EQ(rtc_set(before + 1), 0);                  /* back again */
    KCHECK(time_now(&later));
    KCHECK(later >= before && later <= before + 3);     /* it may step back, once */
    KCHECK_EQ(rtc_set(946684799), -EINVAL);             /* 1999-12-31 23:59:59 */
    KCHECK(rtc_aligned());

    clock_forget_zone();
    struct clock_zone z;
    clock_get_zone(&z);
    KCHECK(!(z.flags & CLOCK_ZONE_CHOSEN));
    KCHECK_EQ(z.offset_minutes, 0);
    struct clock_zone berlin = { .offset_minutes = 60 };
    strlcpy(berlin.name, "Berlin, Paris, Rome", sizeof berlin.name);
    berlin.name[sizeof berlin.name - 2] = 'Z';          /* after the '\0': not kept (K889) */
    KCHECK(time_now(&before));
    KCHECK_EQ(clock_set_zone(&berlin), 0);
    KCHECK(time_now(&later));
    KCHECK(later >= before + 3599 && later <= before + 3602);
    clock_get_zone(&z);
    KCHECK(z.flags & CLOCK_ZONE_CHOSEN);
    KCHECK_EQ(z.offset_minutes, 60);
    KCHECK(strcmp(z.name, "Berlin, Paris, Rome") == 0);
    KCHECK_EQ(z.name[sizeof z.name - 2], 0);
    berlin.name[sizeof berlin.name - 2] = '\0';
    struct file_info info;
    if (vfs_stat("/home/root", &info) == 0) {
        void *data = NULL;
        size_t size = 0;
        KCHECK_EQ(vfs_read_whole("/home/root/Settings/clock.conf", 512, &data, &size), 0);
        char text[513] = "";
        if (data != NULL && size < sizeof text)
            memcpy(text, data, size);           /* the file has no '\0' of its own */
        KCHECK(strstr(text, "offset_minutes = 60") != NULL);
        kfree(data);
    }
    struct clock_zone bad = berlin;
    bad.offset_minutes = 61;                            /* not a quarter hour */
    KCHECK_EQ(clock_set_zone(&bad), -EINVAL);
    bad.offset_minutes = 15 * 60;                       /* past +14:00 */
    KCHECK_EQ(clock_set_zone(&bad), -EINVAL);
    bad = berlin;
    bad.flags = CLOCK_ZONE_CHOSEN | 2u;                 /* an unknown flag (audit 6) */
    KCHECK_EQ(clock_set_zone(&bad), -EINVAL);
    /* K860: a zone whose file can't be saved is refused and changes
     * nothing (the RTC once moved first, the zone stayed in memory and the
     * failure was hidden: after a restart the clock was off by the change).
     * The refusal and the unchanged zone prove it; the time can't, as the
     * zone in memory converts it back. */
    struct clock_zone tokyo = { .offset_minutes = 9 * 60 };
    strlcpy(tokyo.name, "Tokyo", sizeof tokyo.name);
    clock_zone_save_fails_for_tests(true);
    KCHECK(time_now(&before));
    int refused = clock_set_zone(&tokyo);
    KCHECK(time_now(&later));
    clock_zone_save_fails_for_tests(false);
    KCHECK(refused < 0);
    KCHECK(later >= before && later <= before + 2);     /* the time is unchanged */
    clock_get_zone(&z);
    KCHECK_EQ(z.offset_minutes, 60);                    /* still Berlin */
    struct clock_zone utc = { .offset_minutes = 0 };
    strlcpy(utc.name, "UTC", sizeof utc.name);
    KCHECK(time_now(&before));
    KCHECK_EQ(clock_set_zone(&utc), 0);                 /* the hour comes back off */
    KCHECK(time_now(&later));
    KCHECK(later >= before - 3601 && later <= before - 3598);
    clock_forget_zone();
}

/*
 * K868: a CPU told to switch (need_resched) gets ONE interrupt for it, not
 * one per wake-up while it hasn't acted yet. A thread holds a CPU with
 * preemption off for 150 ms (the interrupt arrives, but the switch must
 * wait); meanwhile it is told to switch 20 times, as 20 wake-ups onto its
 * queue would. Before, each sent its own interrupt.
 */
static volatile int32_t holder_cpu;
static volatile bool holder_go;

static int hold_a_cpu(void *argument)
{
    (void)argument;
    preempt_disable();
    __atomic_store_n(&holder_cpu, (int32_t)this_cpu_index(), __ATOMIC_RELEASE);
    uint64_t end = timer_uptime_ns() + 150000000ull;
    while (timer_uptime_ns() < end && !__atomic_load_n(&holder_go, __ATOMIC_ACQUIRE))
        cpu_relax();
    preempt_enable();                   /* the switch it was told of, now */
    return 0;
}

KTEST(a_cpu_told_to_switch_is_not_interrupted_again_for_it)
{
    if (online_count() < 2) {
        kprintf("(one CPU: nothing to kick) ");
        return;
    }
    holder_cpu = -1;
    holder_go = false;
    struct thread *t = thread_create("cpu holder", hold_a_cpu, NULL);
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    while (__atomic_load_n(&holder_cpu, __ATOMIC_ACQUIRE) < 0)
        thread_yield();
    uint32_t target = (uint32_t)holder_cpu;
    struct cpu *c = cpu_at(target);
    KCHECK(target != this_cpu_index());   /* it can't run here: it holds its CPU */
    uint64_t kicks = c->kicks_received;
    uint64_t saved = sched_kicks_saved();
    for (int i = 0; i < 20; i++) {
        preempt_disable();              /* not moved onto the target meanwhile */
        if (this_cpu_index() != target)
            sched_test_kick_to_switch(target);
        preempt_enable();
        uint64_t until = timer_uptime_ns() + 1000000ull;     /* 1 ms apart */
        while (timer_uptime_ns() < until)
            cpu_relax();
    }
    uint64_t kicked = c->kicks_received - kicks;
    uint64_t skipped = sched_kicks_saved() - saved;
    __atomic_store_n(&holder_go, true, __ATOMIC_RELEASE);
    thread_join(t);
    kprintf("(%lu interrupts, %lu saved) ", kicked, skipped);
    /* One for the first; other kicks of that CPU (a wake-up, the timer's
     * watchdog) may add a few in 20 ms, never one per call. */
    KCHECK(kicked <= 4);
    KCHECK(skipped >= 16);
}

/*
 * The interrupt that goes with need_resched could not be sent (the ICR
 * stayed busy: lapic_send_ipi gives up). The flag is set all the same, so
 * the next kick must send the interrupt, not skip it as "told already" -
 * else a CPU asleep with its tick stopped sleeps on (review of K868's
 * fix). The ICR's busy bit exists in xAPIC mode only.
 */
KTEST(a_kick_that_could_not_be_sent_is_sent_by_the_next)
{
    if (online_count() < 2 || lapic_x2apic_mode()) {
        kprintf("(one CPU or x2APIC: no busy ICR to test) ");
        return;
    }
    holder_cpu = -1;
    holder_go = false;
    struct thread *t = thread_create("cpu holder", hold_a_cpu, NULL);
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    while (__atomic_load_n(&holder_cpu, __ATOMIC_ACQUIRE) < 0)
        thread_yield();
    uint32_t target = (uint32_t)holder_cpu;
    struct cpu *c = cpu_at(target);
    uint64_t kicks = c->kicks_received;
    uint64_t timeouts = lapic_ipi_timeouts();
    preempt_disable();                  /* the busy ICR is this CPU's */
    bool here = this_cpu_index() != target;
    if (here) {
        lapic_test_icr_busy(true);
        sched_test_kick_to_switch(target);  /* lost: the ICR is busy */
        lapic_test_icr_busy(false);
    }
    preempt_enable();
    uint64_t until = timer_uptime_ns() + 5000000ull;
    while (timer_uptime_ns() < until)
        cpu_relax();
    uint64_t lost = c->kicks_received - kicks;
    uint64_t saved = sched_kicks_saved();
    uint64_t before = c->kicks_received;
    preempt_disable();
    if (here && this_cpu_index() != target)
        sched_test_kick_to_switch(target);  /* must send it now */
    preempt_enable();
    until = timer_uptime_ns() + 20000000ull;
    while (timer_uptime_ns() < until && c->kicks_received == before)
        cpu_relax();
    uint64_t sent = c->kicks_received - before;
    uint64_t skipped = sched_kicks_saved() - saved;
    __atomic_store_n(&holder_go, true, __ATOMIC_RELEASE);
    thread_join(t);
    kprintf("(lost %lu, then %lu interrupt(s), %lu skipped) ", lost, sent, skipped);
    KCHECK(here);
    KCHECK(lapic_ipi_timeouts() > timeouts);    /* the first was not sent */
    KCHECK(sent >= 1);
    KCHECK_EQ(skipped, 0);
}
