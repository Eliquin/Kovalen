/*
 * poll.c - see poll.h.
 */
#include <stdint.h>
#include "sched/poll.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "lib/list.h"
#include "lib/errno.h"

/* A thread asleep in poll_wait. Lives on that thread's stack; on the
 * list only while it sleeps (poll_lock protects both). */
struct poller {
    struct list_node  node;
    uint64_t          mask;
    struct wait_queue queue;            /* just this thread */
};

static struct spinlock  poll_lock = SPINLOCK_INIT("poll");
static struct list_node sleepers = LIST_INIT(sleepers);
static uint64_t         generation;

uint64_t poll_mask(const void *key)
{
    /* Objects are heap blocks: the low bits say little. Multiply-shift
     * spreads the address over all 64 positions. */
    uint64_t h = (uint64_t)(uintptr_t)key * 0x9E3779B97F4A7C15ull;
    return 1ull << (h >> 58);
}

void poll_notify(const void *key)
{
    uint64_t bit = key != NULL ? poll_mask(key) : ~0ull;
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    generation++;
    list_for_each(node, &sleepers) {
        struct poller *p = list_entry(node, struct poller, node);
        if (p->mask & bit)
            wait_queue_wake_all(&p->queue);
    }
    spin_unlock_irqrestore(&poll_lock, flags);
}

uint64_t poll_generation(void)
{
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    uint64_t g = generation;
    spin_unlock_irqrestore(&poll_lock, flags);
    return g;
}

int poll_wait(uint64_t seen, uint64_t mask, uint64_t deadline)
{
    struct poller self;
    wait_queue_init(&self.queue, "poll");
    self.mask = mask;
    uint64_t flags = spin_lock_irqsave(&poll_lock);
    int result = 0;
    /* Checked under the lock, and wait_queue_wait releases it only once
     * we are on the queue: a notify can't slip in between. */
    if (generation == seen) {
        list_push_back(&sleepers, &self.node);
        result = wait_queue_wait_interruptible(&self.queue, &poll_lock, deadline);
        list_remove(&self.node);
    }
    spin_unlock_irqrestore(&poll_lock, flags);
    return result;
}
