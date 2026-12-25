/*
 * semaphore.c - see semaphore.h (FAIRNESS).
 *
 * THE WAITERS
 * Each sleeping thread has a struct sem_waiter on its own stack, in the
 * semaphore's list in arrival order, with a wait queue of its own to
 * sleep on (as mutex.c and futex.c do). up() takes the first one out of
 * the list, marks it `handed` and wakes it, all under s->lock; the waiter
 * looks at `handed` only under s->lock, so it can't return (and its stack
 * entry go away) before up() is done with it. A waiter whose time runs
 * out takes itself out of the list, unless it was handed a permit first.
 */
#include "sync/semaphore.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "lib/errno.h"
#include "lib/panic.h"

struct sem_waiter {
    struct list_node  node;         /* in s->waiters                       */
    struct wait_queue queue;        /* only this waiter sleeps on it       */
    bool              handed;       /* up() gave it a permit (FAIRNESS)    */
};

void semaphore_init(struct semaphore *s, uint64_t initial_count, const char *name)
{
    s->lock = (struct spinlock)SPINLOCK_INIT(name);
    s->count = initial_count;
    list_init(&s->waiters);
    s->name = name;
}

/* A down that slept and then got a permit: counted with its time
 * (sync_stats.h), interrupts off. */
static void count_wait(uint64_t since_ns)
{
    uint64_t now = timer_uptime_ns();
    uint64_t waited = now > since_ns ? now - since_ns : 0;
    this_cpu_add_u64(sync.sem_waits, 1);
    this_cpu_add_u64(sync.sem_wait_ns, waited);
    this_cpu_max_u64(sync.sem_wait_ns_max, waited);
}

/* A timed down that ran out (K458): counted apart, without its time - a
 * thread that waits "for news, at most N s" and hears none is not held
 * up by anyone, and its N s would swamp the mean and the longest. */
static void count_timeout(void)
{
    this_cpu_add_u64(sync.sem_timeouts, 1);
}

static int down_until(struct semaphore *s, uint64_t deadline, bool idle)
{
    sched_assert_may_block();
    uint64_t flags = spin_lock_irqsave(&s->lock);
    if (s->count > 0) {
        /* The fast path. A permit is counted only while nobody waits. */
        KASSERT(list_empty(&s->waiters));
        /* Atomic stores: semaphore_count reads it without the lock. */
        __atomic_store_n(&s->count, s->count - 1, __ATOMIC_RELAXED);
        spin_unlock_irqrestore(&s->lock, flags);
        return 0;
    }
    /* For the counters (sync_stats.h): contention, so not an idle wait -
     * a worker sleeping until there is work may sleep for hours. */
    uint64_t wait_start = idle ? 0 : timer_uptime_ns();
    struct sem_waiter w = { .handed = false };
    list_node_init(&w.node);
    wait_queue_init(&w.queue, s->name);
    list_push_back(&s->waiters, &w.node);
    /*
     * A loop only as a safety net: nothing but up() (which hands a permit
     * first) or the deadline wakes this queue. Always the SAME deadline,
     * so the total wait never exceeds the timeout.
     */
    while (!w.handed) {
        int result = idle ? wait_queue_wait_idle(&w.queue, &s->lock, deadline)
                          : wait_queue_wait(&w.queue, &s->lock, deadline);
        /* Uninterruptible waits end only woken (0) or timed out: anything
         * else would loop here forever unseen (outside review, G2). */
        KASSERT(result == 0 || result == -ETIMEDOUT);
        if (result == -ETIMEDOUT && !w.handed) {
            list_remove(&w.node);
            if (wait_start != 0)
                count_timeout();
            spin_unlock_irqrestore(&s->lock, flags);
            return -ETIMEDOUT;
        }
    }
    /* up() took us out of the list and did not count the permit. */
    KASSERT(!list_node_linked(&w.node));
    if (wait_start != 0)
        count_wait(wait_start);
    spin_unlock_irqrestore(&s->lock, flags);
    return 0;
}

void semaphore_down(struct semaphore *s)
{
    down_until(s, WAIT_FOREVER, false);
}

void semaphore_down_idle(struct semaphore *s)
{
    down_until(s, WAIT_FOREVER, true);
}

int semaphore_down_timeout(struct semaphore *s, uint64_t timeout_ms)
{
    return down_until(s, timer_deadline_ms(timeout_ms), false);
}

bool semaphore_trydown(struct semaphore *s)
{
    uint64_t flags = spin_lock_irqsave(&s->lock);
    bool taken = s->count > 0;
    if (taken)
        __atomic_store_n(&s->count, s->count - 1, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&s->lock, flags);
    return taken;
}

void semaphore_up(struct semaphore *s)
{
    uint64_t flags = spin_lock_irqsave(&s->lock);
    if (list_empty(&s->waiters)) {
        KASSERT(s->count != UINT64_MAX);
        __atomic_store_n(&s->count, s->count + 1, __ATOMIC_RELAXED);
    } else {
        /* Straight to the thread that has waited longest (FAIRNESS). */
        KASSERT(s->count == 0);
        struct sem_waiter *first = list_entry(s->waiters.next, struct sem_waiter, node);
        list_remove(&first->node);
        first->handed = true;
        wait_queue_wake_one(&first->queue);
    }
    spin_unlock_irqrestore(&s->lock, flags);
}

uint64_t semaphore_count(struct semaphore *s)
{
    return __atomic_load_n(&s->count, __ATOMIC_RELAXED);
}
