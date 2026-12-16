/*
 * poll.c - see poll.h.
 *
 * THE COST OF A NOTIFY (G8b P1). Every input event, message and port
 * change calls poll_notify, often from an interrupt. It used to walk
 * every sleeping poller under poll_lock to find the few whose mask has
 * the key's bit: measured with 64 sleepers on other objects, about
 * 500 ns per event on QEMU (input bench, key_to_grabber_64_pollers).
 * Now a count per bit says how many sleepers want it: a notify for a bit
 * nobody sleeps on (the usual case - the desktop is busy drawing while
 * events arrive, and the 63 other bits belong to other programs) touches
 * one counter and no list. A poller adds its bits when it goes to sleep
 * and takes them off when it wakes (popcount(mask) steps, a handful).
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
/* poll_lock: how many sleepers have bit b in their mask, and how many
 * sleep at all (a NULL notify wakes every one). */
static uint32_t         bit_sleepers[64];
static uint32_t         sleeper_count;

/* Add (+1) or take off (-1) a sleeper's bits (poll_lock held). */
static void count_bits(uint64_t mask, int delta)
{
    while (mask != 0) {
        unsigned b = (unsigned)__builtin_ctzll(mask);
        bit_sleepers[b] += (uint32_t)delta;
        mask &= mask - 1;
    }
    sleeper_count += (uint32_t)delta;
}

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
    bool wanted = key != NULL ? bit_sleepers[__builtin_ctzll(bit)] != 0 : sleeper_count != 0;
    if (!wanted) {
        spin_unlock_irqrestore(&poll_lock, flags);
        return;                         /* nobody sleeps on this bit */
    }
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
        count_bits(mask, +1);
        result = wait_queue_wait_interruptible(&self.queue, &poll_lock, deadline);
        count_bits(mask, -1);
        list_remove(&self.node);
    }
    spin_unlock_irqrestore(&poll_lock, flags);
    return result;
}
