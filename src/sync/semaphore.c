/*
 * semaphore.c - see semaphore.h.
 */
#include "sync/semaphore.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "lib/errno.h"
#include "lib/panic.h"

void semaphore_init(struct semaphore *s, uint64_t initial_count, const char *name)
{
    s->lock = (struct spinlock)SPINLOCK_INIT(name);
    s->count = initial_count;
    wait_queue_init(&s->waiters, name);
}

static int down_until(struct semaphore *s, uint64_t deadline, bool idle)
{
    sched_assert_may_block();
    uint64_t flags = spin_lock_irqsave(&s->lock);
    /*
     * A loop, because being woken doesn't guarantee a permit: between
     * semaphore_up() waking us and us actually running, another thread
     * may have taken the permit. Then we simply wait again - with the
     * SAME deadline, so the total wait never exceeds the timeout.
     */
    while (s->count == 0) {
        int result = idle ? wait_queue_wait_idle(&s->waiters, &s->lock, deadline)
                          : wait_queue_wait(&s->waiters, &s->lock, deadline);
        /* Uninterruptible waits end only woken (0) or timed out: anything
         * else would loop here forever unseen (outside review, G2). */
        KASSERT(result == 0 || result == -ETIMEDOUT);
        if (result == -ETIMEDOUT && s->count == 0) {
            spin_unlock_irqrestore(&s->lock, flags);
            return -ETIMEDOUT;
        }
    }
    /* Atomic stores: semaphore_count reads it without the lock. */
    __atomic_store_n(&s->count, s->count - 1, __ATOMIC_RELAXED);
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
    KASSERT(s->count != UINT64_MAX);
    __atomic_store_n(&s->count, s->count + 1, __ATOMIC_RELAXED);
    wait_queue_wake_one(&s->waiters);
    spin_unlock_irqrestore(&s->lock, flags);
}

uint64_t semaphore_count(struct semaphore *s)
{
    return __atomic_load_n(&s->count, __ATOMIC_RELAXED);
}
