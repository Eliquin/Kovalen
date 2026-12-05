/*
 * futex.c - see futex.h.
 *
 * HOW IT WORKS
 * Sleepers are kept in a small hash table: FUTEX_BUCKETS lists, each with
 * its own spinlock, chosen by hashing (address space, address). A sleeper
 * is a `struct futex_waiter` on its own kernel stack, holding a private
 * wait queue it sleeps on. futex_wake walks the bucket, unlinks up to
 * `count` matching waiters, marks them woken and wakes each one's queue -
 * all under the bucket lock, so a waiter never returns (and its stack
 * frame never disappears) while a waker still touches it.
 *
 * NO LOST WAKE-UPS
 * The value check in futex_wait is done with the bucket lock held, and
 * the waiter is queued before the lock is dropped (inside
 * wait_queue_wait). A program's unlock does "store 0, then FUTEX_WAKE";
 * the wake takes the same bucket lock, so it happens either before our
 * check (we then see the new value and return -EAGAIN) or after we are
 * queued (and it finds us). There is no moment in between.
 *
 * Reading the word under a spinlock is allowed: copy_from_user never
 * sleeps (program memory is mapped when it is allocated - there is no
 * demand paging), and a bad address just gives -EFAULT through the
 * exception table.
 */
#include "sync/futex.h"
#include "sync/spinlock.h"
#include "sched/wait.h"
#include "sched/thread.h"
#include "proc/uaccess.h"
#include "drivers/timer.h"
#include "lib/list.h"
#include "lib/errno.h"

#define FUTEX_BUCKETS 64

struct futex_waiter {
    struct list_node      node;         /* in its bucket                  */
    struct address_space *space;
    uintptr_t             address;
    struct wait_queue     queue;        /* only this waiter sleeps on it  */
    bool                  woken;        /* set by futex_wake (bucket lock) */
};

struct futex_bucket {
    struct spinlock  lock;
    struct list_node waiters;
};

static struct futex_bucket buckets[FUTEX_BUCKETS];
static bool buckets_ready;
static struct spinlock init_lock = SPINLOCK_INIT("futex init");
static uint32_t waiting;                /* futex_waiters(), atomic */

static struct futex_bucket *bucket_for(struct address_space *space, uintptr_t address)
{
    if (!__atomic_load_n(&buckets_ready, __ATOMIC_ACQUIRE)) {
        uint64_t flags = spin_lock_irqsave(&init_lock);
        if (!buckets_ready) {
            for (int i = 0; i < FUTEX_BUCKETS; i++) {
                buckets[i].lock = (struct spinlock)SPINLOCK_INIT("futex bucket");
                list_init(&buckets[i].waiters);
            }
            __atomic_store_n(&buckets_ready, true, __ATOMIC_RELEASE);
        }
        spin_unlock_irqrestore(&init_lock, flags);
    }
    /* Words are 4-byte aligned: drop those bits, mix in the space. */
    uint64_t h = (address >> 2) ^ ((uintptr_t)space >> 6);
    h *= 0x9e3779b97f4a7c15ull;         /* Fibonacci hashing */
    return &buckets[h >> 58];           /* the top 6 bits: 0..63 */
}

static bool address_ok(uintptr_t address)
{
    return (address & 3) == 0 && user_range_ok(address, sizeof(uint32_t));
}

int futex_wait(struct address_space *space, uintptr_t address, uint32_t expected,
               uint64_t deadline)
{
    if (!address_ok(address))
        return -EINVAL;
    struct futex_bucket *b = bucket_for(space, address);
    struct futex_waiter w = { .space = space, .address = address, .woken = false };
    list_node_init(&w.node);
    wait_queue_init(&w.queue, "futex");

    uint64_t flags = spin_lock_irqsave(&b->lock);
    uint32_t value;
    int result = copy_from_user(&value, (const void *)address, sizeof value);
    if (result < 0) {
        spin_unlock_irqrestore(&b->lock, flags);
        return -EFAULT;
    }
    if (value != expected) {
        spin_unlock_irqrestore(&b->lock, flags);
        return -EAGAIN;
    }
    list_push_back(&b->waiters, &w.node);
    __atomic_add_fetch(&waiting, 1, __ATOMIC_RELAXED);
    result = 0;
    while (!w.woken) {
        if (deadline != WAIT_FOREVER && timer_ticks() >= deadline) {
            result = -ETIMEDOUT;
            break;
        }
        int r = wait_queue_wait_interruptible(&w.queue, &b->lock, deadline);
        if (r == -EINTR && !w.woken) {
            result = -EINTR;
            break;
        }
    }
    /* Timed out or interrupted: still in the list (a waker unlinks only
     * the waiters it wakes). Woken: already unlinked. */
    if (!w.woken)
        list_remove(&w.node);
    __atomic_sub_fetch(&waiting, 1, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&b->lock, flags);
    return w.woken ? 0 : result;
}

int futex_wake(struct address_space *space, uintptr_t address, uint32_t count)
{
    if (!address_ok(address))
        return -EINVAL;
    struct futex_bucket *b = bucket_for(space, address);
    int woken = 0;
    uint64_t flags = spin_lock_irqsave(&b->lock);
    struct list_node *node = b->waiters.next;
    while (node != &b->waiters && (uint32_t)woken < count) {
        struct list_node *next = node->next;
        struct futex_waiter *w = list_entry(node, struct futex_waiter, node);
        if (w->space == space && w->address == address) {
            list_remove(&w->node);
            w->woken = true;
            wait_queue_wake_all(&w->queue);
            woken++;
        }
        node = next;
    }
    spin_unlock_irqrestore(&b->lock, flags);
    return woken;
}

uint32_t futex_waiters(void)
{
    return __atomic_load_n(&waiting, __ATOMIC_RELAXED);
}
