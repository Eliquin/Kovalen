/*
 * poll.c - see poll.h.
 */
#include "sched/poll.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "lib/errno.h"

static struct spinlock   poll_lock = SPINLOCK_INIT("poll");
static struct wait_queue pollers = WAIT_QUEUE_INIT(pollers, "poll");
static uint64_t          generation;

void poll_notify(void)
{
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    generation++;
    if (!wait_queue_empty(&pollers))
        wait_queue_wake_all(&pollers);
    spin_unlock_irqrestore(&poll_lock, flags);
}

uint64_t poll_generation(void)
{
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    uint64_t g = generation;
    spin_unlock_irqrestore(&poll_lock, flags);
    return g;
}

int poll_wait(uint64_t seen, uint64_t deadline)
{
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    int result = 0;
    /* Checked under the lock, and wait_queue_wait releases it only once
     * we are on the queue: a notify can't slip in between. */
    if (generation == seen)
        result = wait_queue_wait_interruptible(&pollers, &poll_lock, deadline);
    spin_unlock_irqrestore(&poll_lock, flags);
    return result;
}
