/*
 * rgroup_test.c - resource groups (sched/rgroup.h), against the criteria
 * agreed with the owner (December 2026): a group's memory limit holds
 * across all its processes; a CPU cap holds within 2 points of the
 * machine over a second; children inherit their parent's group; a member
 * that ends gives everything back; nothing changes outside a group (the
 * last is measured by `make bench`, not here). And (G2b) a cap or limit
 * changed while CPUs charge and commit takes effect as rgroup.h says.
 */
#include <stdint.h>
#include "test/ktest.h"
#include "sched/rgroup.h"
#include "sched/thread.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "mm/user_memory.h"
#include "arch/x86_64/smp.h"
#include "drivers/timer.h"
#include "lib/bits.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "arch/x86_64/cpu.h"
#include "proc/object.h"
#include "mm/pmm.h"
#include "abi/signal.h"
#include "proc/port.h"

static struct process *spawn_in(struct rgroup *g, struct process *parent, const char *mode)
{
    const char *argv[] = { "spin", mode };
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    if (process_spawn_grouped("spin", argv, mode != NULL ? 2 : 1, parent, "/", 0, &root, NULL,
                              NULL, g, &p) < 0)
        return NULL;
    return p;
}

static void end(struct process *p)
{
    if (p == NULL)
        return;
    process_kill(p);
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
}

/* The limit is checked in one step for the whole group, and given back. */
KTEST(rgroup_memory_limit_holds_for_the_whole_group)
{
    struct rgroup *g = rgroup_create("test memory");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_memory_limit(g, 100), 0);
    size_t a = 0, b = 0;
    KCHECK_EQ(user_memory_commit(g, &a, SIZE_MAX, 60), 0);
    KCHECK_EQ(user_memory_commit(g, &b, SIZE_MAX, 41), -ENOMEM);   /* 101 > 100 */
    KCHECK_EQ(b, 0);
    KCHECK_EQ(user_memory_commit(g, &b, SIZE_MAX, 40), 0);         /* exactly 100 */
    struct rgroup_stats st;
    rgroup_get_stats(g, &st);
    KCHECK_EQ(st.committed_pages, 100);
    user_memory_uncommit(g, &a, 60);
    user_memory_uncommit(g, &b, 40);
    rgroup_get_stats(g, &st);
    KCHECK_EQ(st.committed_pages, 0);
    /* A limit below what is promised takes nothing back, refuses more. */
    KCHECK_EQ(user_memory_commit(g, &a, SIZE_MAX, 80), 0);
    KCHECK_EQ(rgroup_set_memory_limit(g, 50), 0);
    KCHECK_EQ(user_memory_commit(g, &b, SIZE_MAX, 1), -ENOMEM);
    user_memory_uncommit(g, &a, 80);
    rgroup_put(g);
}

/* A program too big for its group's limit can't even start; one that
 * fits starts, is counted, and gives every page back when it ends. */
KTEST(rgroup_members_are_counted_and_give_everything_back)
{
    struct rgroup *g = rgroup_create("test members");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_memory_limit(g, 4), 0);     /* 16 KiB: no program fits */
    KCHECK(spawn_in(g, NULL, "sleep") == NULL);
    struct rgroup_stats st;
    rgroup_get_stats(g, &st);
    KCHECK_EQ(st.members, 0);
    KCHECK_EQ(st.committed_pages, 0);

    KCHECK_EQ(rgroup_set_memory_limit(g, 0), 0);     /* no limit */
    struct process *p = spawn_in(g, NULL, "sleep");
    KCHECK(p != NULL);
    rgroup_get_stats(g, &st);
    KCHECK_EQ(st.members, 1);
    KCHECK(st.committed_pages > 0);
    /* Its child, spawned with it as the parent, is in the same group. */
    struct process *child = p != NULL ? spawn_in(NULL, p, "sleep") : NULL;
    KCHECK(child != NULL);
    if (child != NULL)
        KCHECK(child->rgroup == g);
    rgroup_get_stats(g, &st);
    KCHECK_EQ(st.members, 2);
    end(child);
    end(p);
    /* A process's last reference may go a moment after its wait. */
    uint64_t deadline = timer_uptime_ms() + 2000;
    do {
        rgroup_get_stats(g, &st);
        if (st.members == 0 && st.committed_pages == 0)
            break;
        thread_sleep_ms(5);
    } while (timer_uptime_ms() < deadline);
    KCHECK_EQ(st.members, 0);
    KCHECK_EQ(st.committed_pages, 0);
    rgroup_put(g);
}

/* A group capped at 30 % of the machine, with a busy program per CPU,
 * gets 30 % +- 2 points; lifting the cap gives it all.
 * K387: measured over three windows of a second each. The middle one
 * must be within 2 points of the cap and every one within 5: one window
 * that a loaded host disturbed (QEMU's processors held back while agents
 * build: once 32.3 % in a single window) does not fail the test, a cap
 * that does not hold still does (a whole tick's overrun kept in every
 * period on 4 CPUs is +1 point, the old untaxed tick +30). The overrun
 * of each period is carried into the next (rgroup.c), so a window's share
 * no longer creeps up with the number of processors; before K387 the
 * windows read 304-315 permille. */
enum { CAP_WINDOWS = 3 };

static uint64_t window_share(struct rgroup *g, uint32_t n, uint64_t ms)
{
    struct rgroup_stats before, after;
    rgroup_get_stats(g, &before);
    uint64_t start = timer_uptime_ns();
    thread_sleep_ms(ms);
    rgroup_get_stats(g, &after);
    uint64_t elapsed = timer_uptime_ns() - start;
    /* Its share of the machine, in permille. */
    return (after.cpu_ns - before.cpu_ns) * 1000 / (elapsed * n < 1 ? 1 : elapsed * n);
}

KTEST(rgroup_cpu_cap_holds_the_group_to_its_share)
{
    uint32_t cpus = (uint32_t)popcount64(smp_online_cpus());
    if (cpus == 0)
        cpus = 1;
    struct rgroup *g = rgroup_create("test cpu");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_cpu_cap(g, 300), 0);
    KCHECK_EQ(rgroup_set_cpu_cap(g, 1001), -EINVAL);
    struct process *busy[8] = { NULL };
    uint32_t n = cpus < 8 ? cpus : 8;
    for (uint32_t i = 0; i < n; i++) {
        busy[i] = spawn_in(g, NULL, NULL);
        KCHECK(busy[i] != NULL);
    }
    thread_sleep_ms(300);                       /* settle into periods */
    struct rgroup_stats first, last;
    rgroup_get_stats(g, &first);
    uint64_t share[CAP_WINDOWS];
    for (int w = 0; w < CAP_WINDOWS; w++)
        share[w] = window_share(g, n, 1000);
    rgroup_get_stats(g, &last);
    /* The middle one: sort three. */
    uint64_t lo = share[0], mid = share[1], hi = share[2], t;
    if (lo > mid) { t = lo; lo = mid; mid = t; }
    if (mid > hi) { t = mid; mid = hi; hi = t; }
    if (lo > mid) { t = lo; lo = mid; mid = t; }
    kprintf("(capped at 300: %lu, %lu, %lu permille of %u CPUs, %lu periods capped) ", share[0],
            share[1], share[2], n, last.capped_periods - first.capped_periods);
    KCHECK(mid >= 280 && mid <= 320);
    KCHECK(lo >= 250 && hi <= 350);
    KCHECK(last.capped_periods > first.capped_periods);

    /* Uncapped: the busy programs get (nearly) every CPU again. */
    KCHECK_EQ(rgroup_set_cpu_cap(g, 0), 0);
    thread_sleep_ms(200);
    uint64_t free_share = window_share(g, n, 500);
    kprintf("(uncapped: %lu permille) ", free_share);
    KCHECK(free_share >= 600);  /* this test thread and the system share too */
    for (uint32_t i = 0; i < n; i++)
        end(busy[i]);
    rgroup_put(g);
}

/* K387: what a period ran past its budget is taken from the next one, up
 * to one budget; a period that passed without a charge owes nothing. The
 * charges carry their own times, so this is exact, with no timing. */
KTEST(rgroup_a_periods_overrun_is_taken_from_the_next)
{
    struct rgroup *g = rgroup_create("ktcarry");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_cpu_cap(g, 500), 0);
    uint64_t cpus = (uint64_t)popcount64(smp_online_cpus());
    uint64_t budget = RGROUP_PERIOD_NS * (cpus == 0 ? 1 : cpus) * 500 / RGROUP_CPU_CAP_MAX;
    uint64_t t0 = timer_uptime_ns() + RGROUP_PERIOD_NS;     /* a fresh period */
    rgroup_charge(g, 0, t0);
    KCHECK_EQ(__atomic_load_n(&g->period_start_ns, __ATOMIC_RELAXED), t0);
    rgroup_charge(g, budget + budget / 4, t0 + 1000);       /* a quarter over */
    KCHECK(rgroup_throttled(g));
    /* The next period starts with the quarter used, and runs. */
    rgroup_charge(g, 1, t0 + RGROUP_PERIOD_NS);
    KCHECK_EQ(__atomic_load_n(&g->period_used_ns, __ATOMIC_RELAXED), budget / 4 + 1);
    KCHECK(!rgroup_throttled(g));
    /* Three budgets in one period: one is carried, the next period is
     * throttled from its start (and counted as capped). */
    rgroup_charge(g, 3 * budget, t0 + RGROUP_PERIOD_NS + 1000);
    KCHECK(rgroup_throttled(g));
    struct rgroup_stats st;
    rgroup_get_stats(g, &st);
    uint64_t capped = st.capped_periods;
    rgroup_charge(g, 0, t0 + 2 * RGROUP_PERIOD_NS + 1000);
    KCHECK_EQ(__atomic_load_n(&g->period_used_ns, __ATOMIC_RELAXED), budget);
    KCHECK(rgroup_throttled(g));
    rgroup_get_stats(g, &st);
    KCHECK_EQ(st.capped_periods, capped + 1);
    /* Paid: the period after starts empty. */
    rgroup_charge(g, 0, t0 + 3 * RGROUP_PERIOD_NS + 1000);
    KCHECK_EQ(__atomic_load_n(&g->period_used_ns, __ATOMIC_RELAXED), 0);
    KCHECK(!rgroup_throttled(g));
    /* An overrun, then a whole period without a charge: nothing owed. */
    rgroup_charge(g, budget * 2, t0 + 3 * RGROUP_PERIOD_NS + 2000);
    rgroup_charge(g, 5, t0 + 6 * RGROUP_PERIOD_NS);
    KCHECK_EQ(__atomic_load_n(&g->period_used_ns, __ATOMIC_RELAXED), 5);
    KCHECK(!rgroup_throttled(g));
    KCHECK_EQ(rgroup_set_cpu_cap(g, 0), 0);
    rgroup_put(g);
}

/* A killed member of a throttled group ends at once: its wait for the
 * next period is killable. */
KTEST(rgroup_a_throttled_member_can_be_killed)
{
    struct rgroup *g = rgroup_create("test kill");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_cpu_cap(g, 1), 0);     /* 0.1 %: throttled at once */
    struct process *p = spawn_in(g, NULL, NULL);
    KCHECK(p != NULL);
    thread_sleep_ms(250);
    uint64_t start = timer_uptime_ms();
    end(p);
    uint64_t took = timer_uptime_ms() - start;
    kprintf("(ended in %lu ms) ", took);
    KCHECK(took < RGROUP_PERIOD_NS / 1000000 + 100);
    rgroup_put(g);
}

/*
 * Limits changed while several CPUs charge and commit (G2b, from an
 * outside review). Kernel threads charge the group's CPU time and commit
 * its memory directly, as the scheduler and user_memory_commit do, while
 * this thread changes the cap and the memory limit:
 *  - the cap: set to 0.1 % (the group throttles at once), then lifted.
 *    Once the lift has returned, no charge may mark the group throttled
 *    again. Before G2b rgroup_charge read the cap before taking the lock,
 *    so a charge racing with the lift used the old cap and throttled an
 *    uncapped group (its members then waited up to a period).
 *  - the memory limit: once every worker has started a commit after the
 *    change (rgroup.h: a new limit binds the commits that start after
 *    it), the group never holds more than the new limit.
 */
enum { CHARGE_WORKERS_MAX = 4, CAP_ROUNDS = 300 };

static struct {
    struct rgroup *g;
    bool stop;                          /* atomic */
    uint32_t generation;                /* atomic: a new limit is set   */
    struct {
        uint32_t seen;                  /* atomic: the generation its last
                                           finished commit started under */
        uint64_t charges;               /* atomic */
        uint64_t commits, refused;
    } w[CHARGE_WORKERS_MAX];
} race;

static int charge_and_commit(void *argument)
{
    uint32_t me = (uint32_t)(uintptr_t)argument;
    uint64_t seed = 0x9E3779B97F4A7C15ull * (me + 1);
    while (!__atomic_load_n(&race.stop, __ATOMIC_ACQUIRE)) {
        /* 2 ms of "CPU time" a charge: any cap above 0 runs out at once. */
        rgroup_charge(race.g, 2000000, timer_uptime_ns());
        __atomic_add_fetch(&race.w[me].charges, 1, __ATOMIC_RELEASE);
        uint32_t generation = __atomic_load_n(&race.generation, __ATOMIC_ACQUIRE);
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        uint64_t pages = 1 + (seed >> 33) % 3;
        if (rgroup_commit(race.g, pages) == 0) {
            race.w[me].commits++;
            for (int i = 0; i < 32; i++)
                cpu_relax();            /* held a moment */
            rgroup_uncommit(race.g, pages);
        } else {
            race.w[me].refused++;
        }
        __atomic_store_n(&race.w[me].seen, generation, __ATOMIC_RELEASE);
    }
    return 0;
}

/* Wait (up to 2 s) until every worker has charged twice more (the cap),
 * or has finished a commit begun under `generation` (the limit). */
static bool workers_moved_on(uint32_t workers, bool by_generation, uint32_t generation)
{
    uint64_t charges[CHARGE_WORKERS_MAX];
    for (uint32_t i = 0; i < workers; i++)
        charges[i] = __atomic_load_n(&race.w[i].charges, __ATOMIC_ACQUIRE);
    uint64_t deadline = timer_uptime_ns() + 2000000000ull;
    for (uint32_t i = 0; i < workers; i++) {
        for (;;) {
            bool done = by_generation
                ? __atomic_load_n(&race.w[i].seen, __ATOMIC_ACQUIRE) == generation
                : __atomic_load_n(&race.w[i].charges, __ATOMIC_ACQUIRE) >= charges[i] + 2;
            if (done)
                break;
            if (timer_uptime_ns() > deadline)
                return false;
            thread_yield();
        }
    }
    return true;
}

KTEST(rgroup_limits_changed_while_cpus_charge_and_commit)
{
    uint32_t cpus = (uint32_t)popcount64(smp_online_cpus());
    uint32_t workers = cpus > 1 ? cpus - 1 : 1;
    if (workers > CHARGE_WORKERS_MAX)
        workers = CHARGE_WORKERS_MAX;
    memset(&race, 0, sizeof race);
    race.g = rgroup_create("test race");
    KCHECK(race.g != NULL);
    if (race.g == NULL)
        return;
    struct thread *t[CHARGE_WORKERS_MAX] = { NULL };
    bool started = true;
    for (uint32_t i = 0; i < workers; i++) {
        t[i] = thread_create("rgroup charger", charge_and_commit, (void *)(uintptr_t)i);
        started &= t[i] != NULL;
    }

    /* No KCHECK until the workers are joined. */
    uint32_t throttled_after_lift = 0, never_throttled = 0, stalled = 0;
    for (int round = 0; started && round < CAP_ROUNDS; round++) {
        rgroup_set_cpu_cap(race.g, 1);
        /* Up to 200 ms for a worker's next charge (K387: 20 ms was missed
         * once with the host at load 10, its processors held back; the
         * loop ends at the first charge either way). */
        uint64_t deadline = timer_uptime_ns() + 200000000ull;
        while (!__atomic_load_n(&race.g->throttled, __ATOMIC_ACQUIRE) &&
               timer_uptime_ns() < deadline)
            thread_yield();
        if (!__atomic_load_n(&race.g->throttled, __ATOMIC_ACQUIRE))
            never_throttled++;
        rgroup_set_cpu_cap(race.g, 0);
        if (!workers_moved_on(workers, false, 0))
            stalled++;
        if (__atomic_load_n(&race.g->throttled, __ATOMIC_ACQUIRE))
            throttled_after_lift++;
    }

    static const uint64_t limits[] = { 4, 9, 2, 0, 6, 3 };
    uint32_t over_limit = 0;
    uint64_t samples = 0;
    for (int round = 0; started && round < 60; round++) {
        uint64_t limit = limits[round % 6];
        rgroup_set_memory_limit(race.g, limit);
        uint32_t generation = __atomic_add_fetch(&race.generation, 1, __ATOMIC_ACQ_REL);
        if (!workers_moved_on(workers, true, generation)) {
            stalled++;
            continue;
        }
        /* Every commit held now started under `limit`. */
        uint64_t until = timer_uptime_ns() + 2000000ull;
        while (timer_uptime_ns() < until) {
            uint64_t held = __atomic_load_n(&race.g->committed_pages, __ATOMIC_RELAXED);
            if (limit != 0 && held > limit)
                over_limit++;
            samples++;
        }
    }

    __atomic_store_n(&race.stop, true, __ATOMIC_RELEASE);
    uint64_t commits = 0, refused = 0;
    for (uint32_t i = 0; i < workers; i++) {
        if (t[i] != NULL)
            thread_join(t[i]);
        commits += race.w[i].commits;
        refused += race.w[i].refused;
    }
    struct rgroup_stats st;
    rgroup_get_stats(race.g, &st);
    kprintf("(%u workers; %d cap rounds, throttled after the lift %u time(s); %lu commits, "
            "%lu refused, %lu samples) ", workers, CAP_ROUNDS, throttled_after_lift, commits,
            refused, samples);
    KCHECK(started);
    KCHECK_EQ(stalled, 0);
    KCHECK_EQ(never_throttled, 0);
    KCHECK_EQ(throttled_after_lift, 0);
    KCHECK_EQ(over_limit, 0);
    KCHECK(commits > 0 && refused > 0);
    KCHECK_EQ(st.committed_pages, 0);
    KCHECK(st.capped_periods > 0);
    rgroup_put(race.g);
}

/* K868: a charge timed just before the period began (another CPU read the
 * clock, then took the lock after a newer charge) counts in this period;
 * it once restarted the period, dropping the time charged and lifting the
 * throttle. */
KTEST(a_late_charge_with_an_older_time_keeps_the_period)
{
    struct rgroup *g = rgroup_create("ktlate");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_cpu_cap(g, 500), 0);
    uint64_t now = timer_uptime_ns() + RGROUP_PERIOD_NS;    /* a fresh period */
    rgroup_charge(g, 1000, now);
    uint64_t start = __atomic_load_n(&g->period_start_ns, __ATOMIC_RELAXED);
    rgroup_charge(g, 1000, now - 5000);                     /* the late one */
    KCHECK_EQ(__atomic_load_n(&g->period_start_ns, __ATOMIC_RELAXED), start);
    KCHECK_EQ(__atomic_load_n(&g->period_used_ns, __ATOMIC_RELAXED), 2000);
    rgroup_charge(g, RGROUP_PERIOD_NS * 64, now);           /* past any budget */
    KCHECK(rgroup_throttled(g));
    rgroup_charge(g, 1, now - 1);
    KCHECK(rgroup_throttled(g));                            /* still throttled */
    KCHECK_EQ(rgroup_set_cpu_cap(g, 0), 0);
    rgroup_put(g);
}


/* ------------------------------------------------- K1430: more limits -- */

static struct process *spawn_args(struct rgroup *g, const char *a, const char *b)
{
    const char *argv[] = { "spin", a, b };
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    if (process_spawn_grouped("spin", argv, 3, NULL, "/", 0, &root, NULL, NULL, g, &p) < 0)
        return NULL;
    return p;
}

/* Wait (at most `ms`) for p to end by itself; its exit code, or 1 if it
 * is still running (then it is killed). */
static int ended_within(struct process *p, uint64_t ms)
{
    uint64_t deadline = timer_uptime_ms() + ms;
    while (!process_has_ended(p) && timer_uptime_ms() < deadline)
        thread_sleep_ms(10);
    bool ended = process_has_ended(p);
    if (!ended)
        process_kill(p);
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return ended ? code : 1;
}

static bool members_gone(struct rgroup *g)
{
    struct rgroup_stats st;
    uint64_t deadline = timer_uptime_ms() + 3000;
    do {
        rgroup_get_stats(g, &st);
        if (st.members == 0 && st.committed_pages == 0)
            return true;
        thread_sleep_ms(5);
    } while (timer_uptime_ms() < deadline);
    return false;
}

/*
 * K1430: a group's process limit refuses the spawn past it (-EAGAIN) and
 * its handle limit the handle past it (-EMFILE); with END ON LIMIT each
 * refusal - and the memory limit's - ends the whole group (every member
 * killed, children too), says which limit it was, and lets nothing new
 * start in it. Without it the refusal is only the error.
 */
KTEST(rgroup_limits_of_processes_and_handles_and_ending_on_a_limit)
{
    /* Processes, no end: `spin tree 5` gets 2 children (3 members), the
     * rest refused, and it lives on. */
    struct rgroup *g = rgroup_create("test processes");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_process_limit(g, 3), 0);
    struct process *p = spawn_args(g, "tree", "5");
    KCHECK(p != NULL);
    uint64_t deadline = timer_uptime_ms() + 3000;
    while (!(rgroup_passed(g) & RGROUP_PASSED_PROCESSES) && timer_uptime_ms() < deadline)
        thread_sleep_ms(10);
    KCHECK(rgroup_passed(g) & RGROUP_PASSED_PROCESSES);
    struct rgroup_stats st;
    rgroup_get_stats(g, &st);
    KCHECK_EQ(st.members, 3);
    if (p != NULL)
        KCHECK_EQ(ended_within(p, 300), 1);             /* still running: killed */
    struct cred root = CRED_ROOT;
    process_rgroup_kill(g, &root, 0);                   /* its children */
    KCHECK(members_gone(g));
    rgroup_put(g);

    /* Processes, with end: the whole group is killed, nothing starts in
     * it afterwards. */
    g = rgroup_create("test processes end");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_process_limit(g, 3), 0);
    rgroup_set_end_on_limit(g, true);
    p = spawn_args(g, "tree", "5");
    KCHECK(p != NULL);
    if (p != NULL)
        KCHECK_EQ(ended_within(p, 3000), EXIT_KILLED);
    KCHECK(members_gone(g));
    KCHECK_EQ(rgroup_passed(g), RGROUP_PASSED_PROCESSES);
    KCHECK(spawn_in(g, NULL, "sleep") == NULL);         /* ended: -ESRCH */
    rgroup_put(g);

    /* Handles: a limit of 3 or more (and at most the table), and with end
     * `spin handles 20` is ended at its 8th handle. */
    g = rgroup_create("test handles");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_handle_limit(g, 2), -EINVAL);
    KCHECK_EQ(rgroup_set_handle_limit(g, HANDLE_TABLE_SIZE + 1), -EINVAL);
    KCHECK_EQ(rgroup_set_handle_limit(g, 8), 0);
    rgroup_set_end_on_limit(g, true);
    p = spawn_args(g, "handles", "20");
    KCHECK(p != NULL);
    if (p != NULL)
        KCHECK_EQ(ended_within(p, 3000), EXIT_KILLED);
    KCHECK(members_gone(g));
    KCHECK_EQ(rgroup_passed(g), RGROUP_PASSED_HANDLES);
    rgroup_put(g);

    /* Handles, no end: refused at the limit, it lives (and holds 8). */
    g = rgroup_create("test handles keep");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_handle_limit(g, 8), 0);
    p = spawn_args(g, "handles", "20");
    KCHECK(p != NULL);
    deadline = timer_uptime_ms() + 3000;
    while (!(rgroup_passed(g) & RGROUP_PASSED_HANDLES) && timer_uptime_ms() < deadline)
        thread_sleep_ms(10);
    KCHECK(rgroup_passed(g) & RGROUP_PASSED_HANDLES);
    if (p != NULL) {
        thread_sleep_ms(50);
        int held = handle_count(&p->handles);       /* 3 standard + its pipes */
        KCHECK(held >= 7 && held <= 8);
        KCHECK_EQ(ended_within(p, 200), 1);
    }
    KCHECK(members_gone(g));
    rgroup_put(g);

    /* Memory, with end: `spin grow 5` passes 24 MiB within a second or
     * two and is ended. */
    g = rgroup_create("test memory end");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_memory_limit(g, (24u << 20) / PAGE_SIZE), 0);
    rgroup_set_end_on_limit(g, true);
    p = spawn_args(g, "grow", "5");
    KCHECK(p != NULL);
    if (p != NULL)
        KCHECK_EQ(ended_within(p, 5000), EXIT_KILLED);
    KCHECK(members_gone(g));
    KCHECK_EQ(rgroup_passed(g), RGROUP_PASSED_MEMORY);
    rgroup_put(g);
}

/*
 * Review of K1430 (M1): a handle refused at a group's handle limit while a
 * member RECEIVES a message - an attachment someone else sent - is not the
 * group passing its limit. Otherwise anyone who can send to a limited
 * service's port could end it (END ON LIMIT) and, repeated, have initk mark
 * it failed. The member gets the message without the handle (NO_HANDLE),
 * lives on, and the group notes nothing; a refusal it causes itself still
 * counts.
 */
KTEST(rgroup_an_attachment_refused_at_receive_does_not_end_the_group)
{
    struct rgroup *g = rgroup_create("test attach");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_handle_limit(g, 6), 0);
    rgroup_set_end_on_limit(g, true);
    struct process *p = spawn_in(g, NULL, "port");
    KCHECK(p != NULL);
    if (p == NULL) {
        rgroup_put(g);
        return;
    }
    KCHECK_EQ(p->handles.usable, 6u);

    /* Its receive port, once it has made it. */
    struct kobject *object = NULL;
    uint64_t deadline = timer_uptime_ms() + 3000;
    while (object == NULL && timer_uptime_ms() < deadline) {
        for (int h = 0; h < (int)p->handles.usable && object == NULL; h++)
            if (handle_get(&p->handles, h, KOBJECT_PORT, RIGHT_RECEIVE, &object, NULL) < 0)
                object = NULL;
        if (object == NULL)
            thread_sleep_ms(5);
    }
    KCHECK(object != NULL);
    if (object == NULL) {
        end(p);
        rgroup_put(g);
        return;
    }
    struct port *inbox = port_from_object(object);

    /* Fill the rest of its table to the limit (no refusal yet). */
    bool filled = true;
    while (handle_count(&p->handles) < 6 && filled) {
        struct port *filler = port_create();
        filled = filler != NULL && handle_install(&p->handles, &filler->object, RIGHT_SEND) >= 0;
        if (filler != NULL)
            kobject_put(&filler->object);
    }
    KCHECK(filled);
    KCHECK_EQ(rgroup_passed(g), 0u);

    /* Three messages, each with a handle attached: every install is
     * refused at the limit, the messages are still delivered. */
    for (int k = 0; k < 3; k++) {
        struct port *gift = port_create();
        KCHECK(gift != NULL);
        if (gift == NULL)
            break;
        char byte = (char)k;
        int err = port_send(inbox, &byte, 1, 0, &gift->object, RIGHT_SEND);
        KCHECK_EQ(err, 0);
        if (err < 0)
            kobject_put(&gift->object);
    }
    deadline = timer_uptime_ms() + 2000;
    while (__atomic_load_n(&inbox->queued, __ATOMIC_ACQUIRE) != 0 &&
           timer_uptime_ms() < deadline)
        thread_sleep_ms(5);
    KCHECK_EQ(__atomic_load_n(&inbox->queued, __ATOMIC_ACQUIRE), 0u);   /* taken */
    thread_sleep_ms(100);
    KCHECK_EQ(rgroup_passed(g), 0u);
    KCHECK(!process_has_ended(p));
    KCHECK_EQ(handle_count(&p->handles), 6);                           /* none added */

    /* A refusal of its own still counts: the kernel's install here stands
     * for one the member asked for. */
    struct port *own = port_create();
    KCHECK(own != NULL);
    if (own != NULL) {
        KCHECK_EQ(handle_install(&p->handles, &own->object, RIGHT_SEND), -EMFILE);
        kobject_put(&own->object);
        KCHECK_EQ(rgroup_passed(g), RGROUP_PASSED_HANDLES);
        char wake = 'w';                /* back to user mode: ended there */
        KCHECK_EQ(port_send(inbox, &wake, 1, 0, NULL, 0), 0);
        KCHECK_EQ(ended_within(p, 3000), EXIT_KILLED);
    } else {
        end(p);
    }
    kobject_put(object);
    KCHECK(members_gone(g));
    rgroup_put(g);
}

/*
 * Review of K1430 (L4): the kernel never kills process 1 or a protected
 * service, so a group holding one can't end on a limit - else it would say
 * "ended" while that member runs on. END ON LIMIT is refused on such a
 * group, and such a process is refused in a group that has it (-EBUSY
 * both ways, in one step under the group's lock).
 */
KTEST(rgroup_end_on_limit_is_refused_with_an_unkillable_member)
{
    struct rgroup *g = rgroup_create("test unkillable");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_end_on_limit(g, true), 0);
    KCHECK_EQ(rgroup_join_unkillable(g), -EBUSY);
    KCHECK_EQ(rgroup_set_end_on_limit(g, false), 0);
    KCHECK_EQ(rgroup_join_unkillable(g), 0);
    KCHECK_EQ(rgroup_set_end_on_limit(g, true), -EBUSY);
    KCHECK_EQ(rgroup_set_end_on_limit(g, false), 0);        /* off: always */
    rgroup_put(g);

    /* Through a spawn: a would-be account service is refused at the group
     * before anything else (spin is not accountk: -EPERM after it). */
    g = rgroup_create("test unkillable spawn");
    KCHECK(g != NULL);
    if (g == NULL)
        return;
    KCHECK_EQ(rgroup_set_end_on_limit(g, true), 0);
    const char *argv[] = { "spin", "sleep" };
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_grouped("spin", argv, 2, NULL, "/", SPAWN_ACCOUNT_SERVICE, &root,
                                    NULL, NULL, g, &p), -EBUSY);
    KCHECK(p == NULL);
    KCHECK_EQ(rgroup_set_end_on_limit(g, false), 0);
    KCHECK_EQ(process_spawn_grouped("spin", argv, 2, NULL, "/", SPAWN_ACCOUNT_SERVICE, &root,
                                    NULL, NULL, g, &p), -EPERM);
    KCHECK_EQ(rgroup_set_end_on_limit(g, true), -EBUSY);    /* marked for good */
    KCHECK(members_gone(g));
    rgroup_put(g);
}
