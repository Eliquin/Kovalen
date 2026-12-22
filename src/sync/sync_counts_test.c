/*
 * sync_counts_test.c - the lock counters say exactly what they name
 * (K458; sync_stats.h).
 *
 *   futex_collisions_are_counted_exactly
 *        the bucket's lead-key rule (futex.c) against sequences where
 *        G2c's first-and-last compare missed a collision, and after the
 *        lead's last waiter leaves (a new lead elected)
 *   semaphore_timeouts_are_counted_apart_from_waits_for_a_permit
 *        a timed down that runs out counts as a timeout, not as a wait;
 *        one that sleeps and then gets a permit counts as a wait
 */
#include "test/ktest.h"
#include "sync/futex.h"
#include "sync/semaphore.h"
#include "sync/sync_stats.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "lib/errno.h"

#define OPS(...) ((const int[]){ __VA_ARGS__ }), sizeof((const int[]){ __VA_ARGS__ }) / sizeof(int)

KTEST(futex_collisions_are_counted_exactly)
{
    /* One futex only: never a collision, however many sleep. */
    KCHECK_EQ(futex_collision_model(OPS(1, 1, 1, 1)), 0);
    /* A, B, A, then A again: the last joiner's first and last neighbours
     * are both A - G2c's compare counted 2, the truth is 3 (each of the
     * last three lands beside another futex's waiter). */
    KCHECK_EQ(futex_collision_model(OPS(1, 2, 1, 1)), 3);
    /* B beside A (1). The lead's waiter leaves, B's remains and leads
     * now: another B joins it (none), an A beside them (1); both B's
     * leave, the A leads, and a new B lands beside it (1). */
    KCHECK_EQ(futex_collision_model(OPS(1, 2, -1, 2, 1, -2, -2, 2)), 1 + 0 + 1 + 1);
    /* Emptied, the bucket starts clean: no collision for a lone futex. */
    KCHECK_EQ(futex_collision_model(OPS(1, 2, -1, -2, 3, 3)), 1);
    /* Three futexes, interleaved, leaving in another order: the
     * bookkeeping holds after every step (else -2). Every join of the
     * first six but the first lands beside another futex (5); after the
     * A's go, B leads [B, C, B, C]; one C goes and a B joins [B, B, C]:
     * beside the C (6); the rest leave but one B, and a last B joins it
     * alone (none). */
    KCHECK_EQ(futex_collision_model(OPS(1, 2, 3, 1, 2, 3, -1, -1, -3, 2, -2, -2, -3, 2)), 6);
    /* Wrong sequences are refused, never counted. */
    KCHECK_EQ(futex_collision_model(OPS(1, -2)), -1);
    KCHECK_EQ(futex_collision_model(OPS(0)), -1);
}

static struct semaphore permit;

static int give_permit_later(void *argument)
{
    (void)argument;
    thread_sleep_ms(30);
    semaphore_up(&permit);
    return 0;
}

KTEST(semaphore_timeouts_are_counted_apart_from_waits_for_a_permit)
{
    semaphore_init(&permit, 0, "ktest permit");
    struct sync_stats s0, s1, s2;
    sync_stats_get(&s0);
    /* Nobody gives one: the timed down runs out. Other threads' downs
     * may count meanwhile, so: at least ours. */
    KCHECK_EQ(semaphore_down_timeout(&permit, 300), -ETIMEDOUT);
    sync_stats_get(&s1);
    KCHECK(s1.total.sem_timeouts >= s0.total.sem_timeouts + 1);
    /* Its 300 ms did not go into the waits' longest: the longest is a
     * maximum since boot, so a rise to 300 ms or more in this window
     * would be ours (another down sleeping that long for a permit just
     * now is not what a quiet test machine does). */
    KCHECK(s1.total.sem_wait_ns_max == s0.total.sem_wait_ns_max ||
           s1.total.sem_wait_ns_max < 300000000ull);
    /* A thread gives a permit after 30 ms: this down sleeps, then gets
     * it - a wait. */
    struct thread *t = thread_create("ktest permit", give_permit_later, NULL);
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    KCHECK_EQ(semaphore_down_timeout(&permit, 5000), 0);
    thread_join(t);
    sync_stats_get(&s2);
    KCHECK(s2.total.sem_waits >= s1.total.sem_waits + 1);
    KCHECK(s2.total.sem_wait_ns_max >= 20000000ull);
}
