/*
 * tickless_test.c - tickless idle (PLAN.md K203; drivers/timer.c
 * "TICKLESS IDLE", sched.c): an idle CPU stops its 1 ms tick and sleeps
 * until its next event. Run them with TEST_SMP=4 as well (the cross-CPU
 * parts need two CPUs or more), with TEST_CPU=max (MWAIT idle), and once
 * with KTEST_CMDLINE=nohz=off (the periodic tick, as before).
 *
 * TIMING UNDER EMULATION (as sched_cpu_test.c): QEMU may stop a virtual
 * CPU for milliseconds at any moment, so bounds are medians and generous
 * - but each still fails on what it guards against: a sleep or wake-up
 * left waiting for a stretched tick is late by up to a second.
 */
#include <stdint.h>
#include "sched/thread.h"
#include "sched/wait.h"
#include "sched/profile.h"
#include "sync/semaphore.h"
#include "drivers/timer.h"
#include "drivers/sensors/sensors.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/cpu_idle.h"
#include "arch/x86_64/cpu_power.h"
#include "boot/boot_info.h"
#include "boot/boot_policy.h"
#include "abi/hwinfo.h"
#include "proc/syscall_hwinfo.h"
#include "sched/preempt.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "test/ktest.h"

#define NS_PER_US ((uint64_t)1000)
#define NS_PER_MS ((uint64_t)1000000)
#define TEST_CPUS 16

static void sort_u64(uint64_t *v, size_t n)
{
    for (size_t i = 1; i < n; i++)
        for (size_t j = i; j > 0 && v[j - 1] > v[j]; j--) {
            uint64_t x = v[j];
            v[j] = v[j - 1];
            v[j - 1] = x;
        }
}

static uint32_t online_count(void)
{
    uint32_t n = 0;
    for (uint64_t online = smp_online_cpus(); online != 0; online &= online - 1)
        n++;
    return n;
}

/* Tickless idle in use on CPU `i` (not nohz=off, one-shot events)? */
static bool tickless_on(uint32_t i)
{
    struct timer_cpu_stats ts;
    timer_cpu_stats(i, &ts);
    return ts.tickless;
}

/* ------------------------------------------------- the measurement -- */

/*
 * The numbers for the record (PLAN.md K203): each CPU's timer interrupts
 * per second, of them ticks, and its average idle sleep, over one second
 * in which the test only sleeps. With tickless idle an idle CPU takes a
 * handful (its own sleepers, the stretched tick once a second); with
 * nohz=off a thousand and more.
 */
KTEST(tickless_idle_cpus_take_few_timer_interrupts)
{
    static struct {
        uint64_t irqs, ticks, sleeps, slept_ns, idle_ns;
    } a[TEST_CPUS], b[TEST_CPUS];
    static struct cpu_sched_info sa[MAX_CPUS], sb[MAX_CPUS];
    thread_sleep_ms(100);               /* let the boot's own work settle */
    uint64_t online = smp_online_cpus();
    size_t na = sched_cpu_snapshot(sa, MAX_CPUS);
    for (uint32_t i = 0; i < TEST_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        struct timer_cpu_stats ts;
        timer_cpu_stats(i, &ts);
        a[i].irqs = c != NULL ? c->timer_ticks : 0;
        a[i].ticks = ts.ticks;
        cpu_idle_cpu_totals(i, &a[i].sleeps, &a[i].slept_ns);
    }
    uint64_t start = timer_uptime_ns();
    thread_sleep_ms(1000);
    uint64_t ms = (timer_uptime_ns() - start) / NS_PER_MS;
    size_t nb = sched_cpu_snapshot(sb, MAX_CPUS);
    KCHECK_EQ(na, nb);
    static uint64_t rates[TEST_CPUS];
    uint32_t counted = 0, tickless = 0;
    for (uint32_t i = 0; i < TEST_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || !((online >> i) & 1))
            continue;
        struct timer_cpu_stats ts;
        timer_cpu_stats(i, &ts);
        b[i].irqs = c->timer_ticks;
        b[i].ticks = ts.ticks;
        cpu_idle_cpu_totals(i, &b[i].sleeps, &b[i].slept_ns);
        uint64_t irqs = (b[i].irqs - a[i].irqs) * 1000 / (ms ? ms : 1);
        uint64_t ticks = (b[i].ticks - a[i].ticks) * 1000 / (ms ? ms : 1);
        uint64_t sleeps = b[i].sleeps - a[i].sleeps;
        uint64_t avg_us = sleeps ? (b[i].slept_ns - a[i].slept_ns) / sleeps / NS_PER_US : 0;
        uint64_t idle_pm = 0;
        for (size_t k = 0; k < na && k < nb; k++)
            if (sa[k].index == i && sb[k].index == i) {
                uint64_t total = sb[k].total_ns - sa[k].total_ns;
                idle_pm = total ? (sb[k].idle_ns - sa[k].idle_ns) * 1000 / total : 0;
            }
        kprintf("\n      cpu%u: %lu timer interrupts/s (%lu ticks/s), %lu sleeps, average "
                "%lu.%03lu ms, idle %lu.%lu%%%s", i, irqs, ticks, sleeps, avg_us / 1000,
                avg_us % 1000, idle_pm / 10, idle_pm % 10,
                ts.tickless ? "" : " (always ticks)");
        rates[counted++] = irqs;
        tickless += ts.tickless;
    }
    kprintf("\n      ");
    KCHECK(counted >= 1);
    sort_u64(rates, counted);
    uint64_t median = rates[counted / 2];
    if (boot_cmdline_has("nohz=off") || !timer_nohz_enabled()) {
        KCHECK_EQ(tickless, 0);
        /* The 1 ms tick on every CPU, as before. */
        if (timer_events_precise(0))
            KCHECK(median >= 800);
        return;
    }
    if (tickless == counted) {
        /* Idle CPUs: their own sleepers and the stretched tick, not 1000.
         * (Generous: kernel threads that poll - the network's, USB's -
         * wake some CPU now and then.) */
        KCHECK(median < 200);
    }
}

/* ---------------------------------------------------- sleeps on time -- */

/*
 * Sleeps of many lengths, each on a CPU that goes idle with its tick
 * stopped meanwhile: never early, and late by little - a stopped tick
 * must not make a 300 us sleep wait for it, and a 1.5 s sleep, longer
 * than the stretched tick, must neither end at it nor miss it.
 */
KTEST(tickless_sleeps_of_many_lengths_wake_on_time)
{
    static const uint64_t lengths_us[] = { 50, 300, 1000, 2000, 5000, 20000, 100000,
                                           300000, 1000000, 1500000 };
    enum { COUNT = sizeof lengths_us / sizeof lengths_us[0] };
    static uint64_t late[COUNT];
    bool precise = timer_events_precise(this_cpu_index());
    uint64_t long_sleep_ticks = UINT64_MAX;
    for (int i = 0; i < COUNT; i++) {
        uint64_t want = lengths_us[i] * NS_PER_US;
        uint64_t flags = irq_save();
        uint32_t cpu = this_cpu_index();
        struct timer_cpu_stats before;
        timer_cpu_stats(cpu, &before);
        irq_restore(flags);
        uint64_t start = timer_uptime_ns();
        thread_sleep_ns(want);
        uint64_t slept = timer_uptime_ns() - start;
        KCHECK(slept >= want);
        late[i] = slept - want;
        if (lengths_us[i] == 1000000) {
            struct timer_cpu_stats after;
            timer_cpu_stats(cpu, &after);
            long_sleep_ticks = after.ticks - before.ticks;
        }
        kprintf("%lu us: +%lu us; ", lengths_us[i], late[i] / NS_PER_US);
    }
    /* Every one ends at its deadline, not at a tick: within 20 ms each
     * (emulation), the median within 2 ms. */
    for (int i = 0; i < COUNT; i++)
        KCHECK(late[i] < (precise ? 20 : 30) * NS_PER_MS);
    sort_u64(late, COUNT);
    KCHECK(late[COUNT / 2] < (precise ? 2 : 3) * NS_PER_MS);
    /* During the one-second sleep this CPU did not tick a thousand times
     * (unless something else ran there meanwhile: then a few dozen). */
    kprintf("(ticks during 1 s: %lu) ", long_sleep_ticks);
    if (tickless_on(this_cpu_index()))
        KCHECK(long_sleep_ticks < 500);
}

/* A semaphore's timeout on an idle CPU: on time, from its own timer list. */
KTEST(tickless_semaphore_timeouts_end_on_time)
{
    static const uint64_t timeouts_ms[] = { 1, 5, 50, 500, 1200 };
    struct semaphore s;
    semaphore_init(&s, 0, "tickless test");
    for (size_t i = 0; i < sizeof timeouts_ms / sizeof timeouts_ms[0]; i++) {
        uint64_t start = timer_uptime_ns();
        int r = semaphore_down_timeout(&s, timeouts_ms[i]);
        uint64_t took = timer_uptime_ns() - start;
        kprintf("%lu ms: %lu us; ", timeouts_ms[i], took / NS_PER_US);
        KCHECK_EQ(r, -ETIMEDOUT);
        KCHECK(took >= timeouts_ms[i] * NS_PER_MS);
        KCHECK(took < (timeouts_ms[i] + 25) * NS_PER_MS);
    }
    /* And one that is given: not a timeout, at once. */
    semaphore_up(&s);
    KCHECK_EQ(semaphore_down_timeout(&s, 1000), 0);
}

/* ------------------------------------------ woken from another CPU -- */

/*
 * WHERE THE WAITER BLOCKS (K360). A round counts only if the waiter is
 * blocked on another CPU than the test's, one that idles tickless, and
 * that CPU's tick has stayed stopped for 50 ms or more. The scheduler
 * decides where the waiter blocks (there is no pinning): a woken thread
 * goes back to its previous CPU while that one is idle (cpu_for_woken).
 * So a waiter that once landed on the boot CPU - which always ticks
 * while the PIT drives it - stayed there for every later round, and a
 * run measured nothing: that, and a busy CPU that never stayed quiet
 * long enough, was the 1 run in 10 that failed with 4 CPUs (measured
 * December 2026: of 15 runs, 3 failed; two had the waiter on CPU 0 for
 * 43 of 45 attempts, one on a CPU that was never quiet).
 *
 * The test now moves the waiter instead of hoping it moves: after a
 * round that could not count because of where the waiter is, the waiter
 * starts its own successor and ends. A new thread starts on an idle CPU,
 * never the busy one that creates it (cpu_for_new) - so the successor
 * leaves the CPU that disqualified the old one, and the test thread's
 * own CPU (busy, spinning). Rounds go on until ROUNDS counted, or
 * ATTEMPTS were made, or TIME_LIMIT_MS passed; only counted rounds are
 * judged, and at least MIN_ROUNDS must count.
 */
enum { ROUNDS = 15, MIN_ROUNDS = 3, ATTEMPTS = 120 };
#define TIME_LIMIT_MS 40000ull
static struct semaphore go;
static volatile uint64_t woke_at[ATTEMPTS];
static volatile int32_t woke_cpu[ATTEMPTS];
static volatile uint64_t short_late[ATTEMPTS];
static volatile int waiter_round;
static volatile int waiter_rounds;      /* how many the test will make */
/* The handover: the test sets waiter_move before waking the waiter; the
 * waiter, after that round, starts its successor (which takes the next
 * round), publishes its handle and ends. The handle passes to the test
 * thread, which joins it like the first. */
static volatile bool waiter_move;
static struct thread *volatile waiter_next;
static volatile bool waiter_handed_over;

/* Blocks (its CPU goes idle, tick stopped); once woken, notes when, then
 * sleeps 2 ms on that CPU, whose event was armed a second away a moment
 * ago: the earlier deadline must be armed. Starts at round `argument`. */
static int waiter(void *argument)
{
    for (int i = (int)(uintptr_t)argument; i < __atomic_load_n(&waiter_rounds, __ATOMIC_ACQUIRE);
         i++) {
        __atomic_store_n(&waiter_round, i, __ATOMIC_RELEASE);
        semaphore_down(&go);
        woke_at[i] = timer_uptime_ns();
        woke_cpu[i] = (int32_t)this_cpu_index();
        uint64_t start = timer_uptime_ns();
        thread_sleep_ns(2 * NS_PER_MS);
        uint64_t took = timer_uptime_ns() - start;
        short_late[i] = took > 2 * NS_PER_MS ? took - 2 * NS_PER_MS : 0;
        if (__atomic_exchange_n(&waiter_move, false, __ATOMIC_ACQ_REL)) {
            /* Created from here, it starts on an idle CPU, not this one. */
            struct thread *next = thread_create("tickless waiter", waiter,
                                                (void *)(uintptr_t)(i + 1));
            __atomic_store_n(&waiter_next, next, __ATOMIC_RELEASE);
            __atomic_store_n(&waiter_handed_over, true, __ATOMIC_RELEASE);
            return 0;
        }
    }
    return 0;
}

enum parking {
    PARKED,             /* blocked on a quiet tickless CPU, not this one */
    PARKED_WRONG_CPU,   /* blocked here, or on a CPU that always ticks  */
    PARKED_NOT_QUIET,   /* its CPU did not stay tick-stopped long enough */
};

/* Is `t` blocked, and its CPU idle with the tick stopped for `settle_ms`
 * on end? (Not when it last ran here, or on a CPU that always ticks: the
 * boot CPU while the PIT ticks it.) Waits at most 500 ms. */
static enum parking parked_tickless(struct thread *t, uint32_t me, uint64_t settle_ms)
{
    uint64_t end = timer_uptime_ms() + 500;
    uint64_t since = 0;
    while (timer_uptime_ms() < end) {
        int32_t cpu = __atomic_load_n(&t->cpu, __ATOMIC_ACQUIRE);
        bool blocked = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_BLOCKED;
        if (blocked && cpu >= 0 && ((uint32_t)cpu == me || !tickless_on((uint32_t)cpu)))
            return PARKED_WRONG_CPU;
        bool parked = blocked && cpu >= 0 && timer_tick_stopped((uint32_t)cpu);
        if (!parked) {
            since = 0;
        } else if (since == 0) {
            since = timer_uptime_ms();
        } else if (timer_uptime_ms() - since >= settle_ms) {
            return PARKED;
        }
        cpu_relax();
    }
    return PARKED_NOT_QUIET;
}

/*
 * A thread made ready from this CPU while its own CPU idles with the
 * tick stopped (for 50 ms or more: long idle): it runs within microseconds
 * (the reschedule IPI), as before tickless - not at the stretched tick.
 * The test thread keeps its CPU (no preemption) so the wake-up really
 * crosses CPUs.
 */
KTEST(tickless_wakeup_from_another_cpu_is_quick)
{
    if (online_count() < 2 || !tickless_on(1)) {
        kprintf("(needs two CPUs with tickless idle) ");
        return;
    }
    semaphore_init(&go, 0, "tickless wake");
    waiter_round = 0;
    waiter_rounds = ATTEMPTS;
    waiter_move = false;
    for (int i = 0; i < ATTEMPTS; i++)
        woke_at[i] = short_late[i] = 0;
    struct thread *t = thread_create("tickless waiter", waiter, (void *)(uintptr_t)0);
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    static uint64_t latency[ATTEMPTS];
    int measured = 0, rounds = 0, moves = 0, not_quiet = 0;
    uint64_t give_up = timer_uptime_ms() + TIME_LIMIT_MS;
    for (int i = 0; i < ATTEMPTS; i++) {
        rounds = i + 1;
        bool last = measured == ROUNDS || i == ATTEMPTS - 1 || timer_uptime_ms() >= give_up;
        if (last)
            __atomic_store_n(&waiter_rounds, rounds, __ATOMIC_RELEASE);
        while (__atomic_load_n(&waiter_round, __ATOMIC_ACQUIRE) < i)
            thread_sleep_ms(1);
        preempt_disable();
        uint32_t me = this_cpu_index();
        /* 50 ms of quiet at least ("long idle"), up to 110 ms: the
         * wake-ups land at different points of the stopped tick. */
        enum parking parking = parked_tickless(t, me, 50 + (uint64_t)(i % 16) * 4);
        /* A waiter on the wrong CPU, or on one that is not quiet twice
         * in a row, hands over to a successor elsewhere (see the top). */
        not_quiet = parking == PARKED_NOT_QUIET ? not_quiet + 1 : 0;
        bool move = !last && (parking == PARKED_WRONG_CPU || not_quiet >= 2);
        if (move) {
            __atomic_store_n(&waiter_handed_over, false, __ATOMIC_RELAXED);
            __atomic_store_n(&waiter_next, NULL, __ATOMIC_RELAXED);
            __atomic_store_n(&waiter_move, true, __ATOMIC_RELEASE);
        }
        uint64_t sent = timer_uptime_ns();
        semaphore_up(&go);
        /* Wait for it here, spinning: this CPU stays busy. */
        uint64_t end = sent + 2000 * NS_PER_MS;
        while (__atomic_load_n(&woke_at[i], __ATOMIC_ACQUIRE) == 0 && timer_uptime_ns() < end)
            cpu_relax();
        preempt_enable();
        uint64_t at = woke_at[i];
        KCHECK(at != 0);
        if (parking == PARKED)
            latency[measured++] = at > sent ? at - sent : 0;
        if (move) {
            /* The old waiter ends after its 2 ms sleep; its successor
             * takes the next round. */
            uint64_t wait_end = timer_uptime_ms() + 2000;
            while (!__atomic_load_n(&waiter_handed_over, __ATOMIC_ACQUIRE) &&
                   timer_uptime_ms() < wait_end)
                thread_sleep_ms(1);
            struct thread *next = __atomic_load_n(&waiter_next, __ATOMIC_ACQUIRE);
            KCHECK(__atomic_load_n(&waiter_handed_over, __ATOMIC_ACQUIRE));
            KCHECK(next != NULL);
            if (next == NULL)
                break;          /* t ends (or ended) on its own: joined below */
            thread_join(t);
            t = next;
            moves++;
            not_quiet = 0;
        }
        if (last)
            break;
    }
    thread_join(t);
    /* Only rounds that found the waiter's CPU long idle are judged. A
     * busy machine (other tests' threads, services starting at boot)
     * skips some; at least MIN_ROUNDS must count. */
    kprintf("(%d of %d rounds counted, %d waiter moves) ", measured, rounds, moves);
    KCHECK(measured >= MIN_ROUNDS);
    if (measured == 0)
        return;
    sort_u64(latency, (size_t)measured);
    kprintf("(%d wake-ups from long idle: median %lu us, worst %lu us) ", measured,
            latency[measured / 2] / NS_PER_US, latency[measured - 1] / NS_PER_US);
    /* An IPI takes microseconds; emulation adds some. The stretched tick
     * would be up to a second. */
    KCHECK(latency[measured / 2] < 2 * NS_PER_MS);
    KCHECK(latency[measured - 1] < 50 * NS_PER_MS);
    /* The 2 ms sleeps right after: the earlier deadline was armed. */
    static uint64_t lates[ATTEMPTS];
    for (int i = 0; i < rounds; i++)
        lates[i] = short_late[i];
    sort_u64(lates, (size_t)rounds);
    kprintf("(2 ms sleeps after: median +%lu us, worst +%lu us) ", lates[rounds / 2] / NS_PER_US,
            lates[rounds - 1] / NS_PER_US);
    KCHECK(lates[rounds / 2] < 2 * NS_PER_MS);
    KCHECK(lates[rounds - 1] < 30 * NS_PER_MS);
}

/*
 * Waiting work must not wait for a stopped tick: two spinning threads
 * made ready on one busy CPU while the others idle tickless get spread
 * (a busy CPU kicks an idle one at its tick: wake_tickless_helper; an idle
 * CPU no longer looks by itself). Each spinner notes when it first ran.
 */
static volatile uint64_t spinner_first[4];
static volatile bool spinners_stop;

static int spinner(void *argument)
{
    int slot = (int)(uintptr_t)argument;
    spinner_first[slot] = timer_uptime_ns();
    while (!__atomic_load_n(&spinners_stop, __ATOMIC_ACQUIRE))
        cpu_relax();
    return 0;
}

KTEST(tickless_waiting_threads_reach_idle_cpus)
{
    uint32_t cpus = online_count();
    if (cpus < 2) {
        kprintf("(needs two CPUs) ");
        return;
    }
    uint32_t n = cpus < 4 ? cpus : 4;
    spinners_stop = false;
    for (uint32_t i = 0; i < 4; i++)
        spinner_first[i] = 0;
    thread_sleep_ms(30);                /* the others go idle */
    uint64_t start = timer_uptime_ns();
    struct thread *t[4] = { NULL };
    for (uint32_t i = 0; i < n; i++)
        t[i] = thread_create("tickless spinner", spinner, (void *)(uintptr_t)i);
    /* All of them run at once, each on a CPU of its own, within a few
     * milliseconds - none waits for a second. */
    uint64_t end = start + 1500 * NS_PER_MS;
    bool all = false;
    while (!all && timer_uptime_ns() < end) {
        all = true;
        for (uint32_t i = 0; i < n; i++)
            all = all && __atomic_load_n(&spinner_first[i], __ATOMIC_ACQUIRE) != 0;
        thread_sleep_ms(1);
    }
    uint64_t worst = 0;
    for (uint32_t i = 0; i < n; i++)
        if (spinner_first[i] > start && spinner_first[i] - start > worst)
            worst = spinner_first[i] - start;
    __atomic_store_n(&spinners_stop, true, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < n; i++)
        if (t[i] != NULL)
            thread_join(t[i]);
    for (uint32_t i = 0; i < n; i++)
        KCHECK(t[i] != NULL);
    kprintf("(%u spinners all ran within %lu us) ", n, worst / NS_PER_US);
    KCHECK(all);
    KCHECK(worst < 200 * NS_PER_MS);
}

/* ------------------------------------------------------- the clock -- */

static volatile uint64_t mono_latest;
static volatile uint32_t mono_backwards;

static int sleep_and_read(void *argument)
{
    uint32_t seed = (uint32_t)(uintptr_t)argument * 2654435761u + 1;
    for (int i = 0; i < 12; i++) {
        seed = seed * 1103515245u + 12345u;
        /* 0 to 400 ms: some sleeps far longer than a tick. */
        thread_sleep_ns((uint64_t)(seed >> 8) % (400 * NS_PER_MS));
        uint64_t seen = __atomic_load_n(&mono_latest, __ATOMIC_ACQUIRE);
        uint64_t now = timer_uptime_ns();
        if (now < seen)
            __atomic_add_fetch(&mono_backwards, 1, __ATOMIC_RELAXED);
        while (now > seen && !__atomic_compare_exchange_n(&mono_latest, &seen, now, false,
                                                         __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
            ;
    }
    return 0;
}

/*
 * Uptime after long idles: never backwards across CPUs, and exact - a
 * second of idle (no tick anywhere for most of it) is a second by
 * another counter too (the HPET or the PM timer, when the clock is a
 * different one), and timer_ticks() follows.
 */
KTEST(tickless_uptime_stays_exact_and_monotonic_after_long_idles)
{
    uint32_t count = online_count() < 2 ? 2 : online_count();
    if (count > 8)
        count = 8;
    mono_latest = 0;
    mono_backwards = 0;
    struct thread *t[8] = { NULL };
    for (uint32_t i = 0; i < count; i++)
        t[i] = thread_create("tickless clock", sleep_and_read, (void *)(uintptr_t)i);
    for (uint32_t i = 0; i < count; i++)
        if (t[i] != NULL)
            thread_join(t[i]);
    for (uint32_t i = 0; i < count; i++)
        KCHECK(t[i] != NULL);
    KCHECK_EQ(mono_backwards, 0);

    /* Against another counter, over 1.2 s of idling. */
    enum timer_clock other = TIMER_CLOCK_COUNT;
    for (enum timer_clock c = TIMER_CLOCK_TSC; c < TIMER_CLOCK_TICKS; c++)
        if (c != timer_clock_kind() && timer_clock_available(c))
            other = c;
    uint64_t flags = irq_save();
    uint64_t clock0 = timer_uptime_ns();
    uint64_t other0 = other != TIMER_CLOCK_COUNT ? timer_clock_read_ns(other) : 0;
    uint64_t ticks0 = timer_ticks();
    irq_restore(flags);
    thread_sleep_ms(1200);
    flags = irq_save();
    uint64_t clock1 = timer_uptime_ns();
    uint64_t other1 = other != TIMER_CLOCK_COUNT ? timer_clock_read_ns(other) : 0;
    uint64_t ticks1 = timer_ticks();
    irq_restore(flags);
    uint64_t passed = clock1 - clock0;
    KCHECK(passed >= 1200 * NS_PER_MS);
    /* timer_ticks() is the clock in milliseconds: no tick is "missed". */
    KCHECK(ticks1 - ticks0 + 1 >= passed / NS_PER_MS && ticks1 - ticks0 <= passed / NS_PER_MS + 1);
    if (other != TIMER_CLOCK_COUNT) {
        uint64_t by_other = other1 - other0;
        uint64_t diff = by_other > passed ? by_other - passed : passed - by_other;
        kprintf("(%s: %lu us, %s: %lu us) ", timer_clock_name(timer_clock_kind()),
                passed / NS_PER_US, timer_clock_name(other), by_other / NS_PER_US);
        /* 0.5 % (calibrations differ a little) plus reading noise. */
        KCHECK(diff < passed / 200 + 2 * NS_PER_MS);
    }
}

/* ------------------------------------------------- CPU time counted -- */

/*
 * Idle time is still counted right (System Monitor, Task Manager): over
 * half a second of mostly idle CPUs, each CPU's busy + idle adds up to
 * the time that passed and most of it is idle; the idle loop's sleeps fit
 * inside the idle time.
 */
KTEST(tickless_idle_time_is_counted)
{
    static struct cpu_sched_info before[MAX_CPUS], after[MAX_CPUS];
    static uint64_t slept0[MAX_CPUS], slept1[MAX_CPUS];
    uint64_t wall0 = timer_uptime_ns();
    size_t n = sched_cpu_snapshot(before, MAX_CPUS);
    for (size_t i = 0; i < n; i++) {
        uint64_t sleeps;
        cpu_idle_cpu_totals(before[i].index, &sleeps, &slept0[i]);
    }
    thread_sleep_ms(500);
    size_t m = sched_cpu_snapshot(after, MAX_CPUS);
    for (size_t i = 0; i < m; i++) {
        uint64_t sleeps;
        cpu_idle_cpu_totals(after[i].index, &sleeps, &slept1[i]);
    }
    uint64_t wall = timer_uptime_ns() - wall0;
    KCHECK_EQ(m, n);
    uint64_t idle_sum = 0, total_sum = 0;
    for (size_t i = 0; i < n; i++) {
        uint64_t total = after[i].total_ns - before[i].total_ns;
        uint64_t idle = after[i].idle_ns - before[i].idle_ns;
        uint64_t slept = slept1[i] - slept0[i];
        kprintf("cpu%u idle %lu of %lu ms (asleep %lu ms); ", after[i].index, idle / NS_PER_MS,
                total / NS_PER_MS, slept / NS_PER_MS);
        KCHECK(idle <= total);
        KCHECK(total <= wall + NS_PER_MS);
        KCHECK(total + 20 * NS_PER_MS >= wall);
        /* A sleep is counted when it ends: one still going at the first
         * snapshot adds up to a stretch (1 s) from before it. */
        KCHECK(slept <= idle + timer_nohz_max_ns() + 20 * NS_PER_MS);
        idle_sum += idle;
        total_sum += total;
    }
    /* The machine idles: at least half of all CPU time is idle. */
    KCHECK(idle_sum * 2 >= total_sum);
}

/* ------------------------------------------- what used to need a tick -- */

/*
 * A new power profile reaches CPUs whose tick is stopped at once (the
 * reschedule IPI), not at their stretched tick up to a second later; a
 * sensor request is answered by all of them too.
 */
KTEST(tickless_profile_change_reaches_idle_cpus)
{
    struct hwinfo_cpu_power p;
    memset(&p, 0, sizeof p);
    cpu_power_report(&p);
    uint32_t chosen = p.profile_chosen;
    uint32_t other = chosen == HWINFO_PROFILE_BALANCED ? HWINFO_PROFILE_PERFORMANCE
                                                       : HWINFO_PROFILE_BALANCED;
    for (int round = 0; round < 2; round++) {
        thread_sleep_ms(50);            /* the others idle, ticks stopped */
        uint32_t stopped = 0;
        for (uint32_t i = 0; i < MAX_CPUS; i++)
            stopped += timer_tick_stopped(i);
        uint64_t start = timer_uptime_ns();
        KCHECK_EQ(cpu_power_set_profile(round == 0 ? other : chosen), 0);
        bool all = false;
        uint64_t took = 0;
        while (!all && timer_uptime_ns() - start < 500 * NS_PER_MS) {
            memset(&p, 0, sizeof p);
            cpu_power_report(&p);
            all = p.cpus_applied == p.cpus_online;
            took = timer_uptime_ns() - start;
            if (!all)
                cpu_relax();
        }
        kprintf("(%u stopped ticks; all %u CPUs within %lu us) ", stopped, p.cpus_online,
                took / NS_PER_US);
        KCHECK(all);
        KCHECK(took < 20 * NS_PER_MS);
    }

    /* Sensors: every CPU answers within the wait (12 ms), idle or not. */
    thread_sleep_ms(50);
    struct hwinfo_cpu *cpu = kzalloc(sizeof *cpu);
    KCHECK(cpu != NULL);
    cpu_sensors_read(cpu);
    kprintf("(sensors: %u of %u answered) ", cpu->answered, cpu->core_count);
    KCHECK_EQ(cpu->answered, cpu->core_count);
    kfree(cpu);
}

/* The profiler samples busy CPUs only; the idle share comes from the
 * measured idle time, so a mostly idle machine still shows mostly idle. */
KTEST(tickless_profiler_counts_idle_from_the_clock)
{
    struct profile_result *r = kzalloc(sizeof *r);
    KCHECK(r != NULL);
    KCHECK_EQ(profile_run(300, r), 0);
    kprintf("(%lu samples, %lu idle, %u cpus, %lu ms) ", r->samples, r->idle, r->cpus, r->ms);
    KCHECK_EQ(r->idle + r->kernel + r->user, r->samples);
    KCHECK(r->cpus >= online_count());
    KCHECK(r->samples <= (r->ms + 20) * r->cpus);
    KCHECK(r->idle * 2 >= r->samples);
    kfree(r);
}

/* ------------------------------------------------------ boot option -- */

/* nohz=off: the periodic tick on every CPU, as before. It makes nothing
 * weaker, so a release build takes it. */
KTEST(tickless_nohz_off_boot_option)
{
    char out[128];
    boot_policy_options_in_effect(BOOT_POLICY_RELEASE, "idle=halt nohwp nohz=off iommu=off", out,
                                  sizeof out);
    KCHECK(boot_cmdline_contains(out, "nohz=off"));
    KCHECK(boot_cmdline_contains(out, "idle=halt"));
    KCHECK(!boot_cmdline_contains(out, "iommu=off"));
    KCHECK(!boot_cmdline_contains("nohz=offx", "nohz=off"));
    struct hwinfo_cpu_power p;
    memset(&p, 0, sizeof p);
    cpu_power_report(&p);
    bool off = boot_cmdline_has("nohz=off");
    KCHECK_EQ((p.flags & HWINFO_CPUPM_NOHZ_OFF) != 0, off);
    KCHECK_EQ(timer_nohz_enabled(), !off && timer_clock_kind() != TIMER_CLOCK_TICKS);
    KCHECK(p.tickless_max_ms >= 1 && p.tickless_max_ms <= 1000);
    if (off) {
        KCHECK(!(p.flags & HWINFO_CPUPM_TICKLESS));
        /* No CPU ever stops its tick. */
        for (int k = 0; k < 50; k++) {
            for (uint32_t i = 0; i < MAX_CPUS; i++)
                KCHECK(!timer_tick_stopped(i));
            thread_sleep_ms(2);
        }
        for (uint32_t i = 0; i < MAX_CPUS; i++) {
            struct timer_cpu_stats ts;
            timer_cpu_stats(i, &ts);
            KCHECK_EQ(ts.nohz_entries, 0);
            KCHECK(!ts.tickless);
        }
    } else if (timer_nohz_somewhere()) {
        KCHECK(p.flags & HWINFO_CPUPM_TICKLESS);
        /* Some CPU stopped its tick by now (this test's own sleeps). */
        uint64_t entries = 0;
        for (uint32_t i = 0; i < MAX_CPUS; i++) {
            struct timer_cpu_stats ts;
            timer_cpu_stats(i, &ts);
            entries += ts.nohz_entries;
        }
        KCHECK(entries > 0);
    }
    /* HWINFO_INTERRUPTS version 3 carries each CPU's part. Root's answer:
     * anyone else's counts are rounded down to 16 (K473) and its idle
     * part is a copy up to a second old (K494), too coarse for the "+ 5"
     * below. */
    struct hwinfo_interrupts *irq = kzalloc(sizeof *irq);
    KCHECK(irq != NULL);
    KCHECK_EQ(hwinfo_fill(HWINFO_INTERRUPTS, 0, true, irq), 0);
    KCHECK_EQ(irq->h.version, 4);
    for (uint32_t i = 0; i < irq->cpu_count && i < HWINFO_CPUS_MAX; i++) {
        KCHECK(irq->cpu_idle[i].ticks <= irq->cpus[i].timer_ticks + 5 ||
               (i == 0 && !timer_uses_lapic()));
        KCHECK_EQ((irq->cpu_idle[i].flags & HWINFO_CPU_IDLE_TICKLESS) != 0,
                  tickless_on(irq->cpu_idle[i].index));
    }
    kfree(irq);
}
