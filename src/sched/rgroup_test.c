/*
 * rgroup_test.c - resource groups (sched/rgroup.h), against the criteria
 * agreed with the owner (December 2026): a group's memory limit holds
 * across all its processes; a CPU cap holds within 2 points of the
 * machine over a second; children inherit their parent's group; a member
 * that ends gives everything back; nothing changes outside a group (the
 * last is measured by `make bench`, not here).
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
 * gets 30 % +- 2 points over a second; lifting the cap gives it all. */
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
    struct rgroup_stats before, after;
    rgroup_get_stats(g, &before);
    uint64_t start = timer_uptime_ns();
    thread_sleep_ms(1000);
    rgroup_get_stats(g, &after);
    uint64_t elapsed = timer_uptime_ns() - start;
    /* Its share of the machine, in permille. */
    uint64_t share = (after.cpu_ns - before.cpu_ns) * 1000 / (elapsed * n < 1 ? 1 : elapsed * n);
    kprintf("(capped at 300: %lu permille of %u CPUs, %lu periods capped) ", share, n,
            after.capped_periods);
    KCHECK(share >= 280 && share <= 320);
    KCHECK(after.capped_periods > before.capped_periods);

    /* Uncapped: the busy programs get (nearly) every CPU again. */
    KCHECK_EQ(rgroup_set_cpu_cap(g, 0), 0);
    thread_sleep_ms(200);
    rgroup_get_stats(g, &before);
    start = timer_uptime_ns();
    thread_sleep_ms(500);
    rgroup_get_stats(g, &after);
    elapsed = timer_uptime_ns() - start;
    share = (after.cpu_ns - before.cpu_ns) * 1000 / (elapsed * n < 1 ? 1 : elapsed * n);
    kprintf("(uncapped: %lu permille) ", share);
    KCHECK(share >= 600);       /* this test thread and the system share too */
    for (uint32_t i = 0; i < n; i++)
        end(busy[i]);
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
