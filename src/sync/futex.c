/*
 * futex.c - see futex.h.
 *
 * HOW IT WORKS
 * Sleepers are kept in a small hash table: FUTEX_BUCKETS lists, each with
 * its own spinlock, chosen by hashing the futex's KEY. A sleeper is a
 * `struct futex_waiter` on its own kernel stack, holding a private wait
 * queue it sleeps on. futex_wake walks the bucket, unlinks up to `count`
 * matching waiters, marks them woken and wakes each one's queue - all
 * under the bucket lock, so a waiter never returns (and its stack frame
 * never disappears) while a waker still touches it.
 *
 * THE KEY (debt K42)
 * What makes two FUTEX_WAIT/FUTEX_WAKE calls "the same futex":
 *   - a word in PRIVATE memory: (the address space, the address). Another
 *     program's word at the same address is another futex.
 *   - a word in SHARED memory (a shared memory object, or a shared mapping
 *     of a file): (the object, the byte offset in it). Two programs that
 *     map the object - at any addresses - meet on the same futex, so a
 *     lock in shared memory works between programs. The key holds a
 *     reference to the object while it is in use, so it can't be freed
 *     and its address reused by another object meanwhile.
 * process_futex_key (proc/process_memory.c) decides which, from the
 * region the address lies in. It needs the process's memory mutex, so the
 * key is found before any spinlock is taken.
 *
 * NO LOST WAKE-UPS
 * The value check in futex_wait is done with the bucket lock held, and
 * the waiter is queued before the lock is dropped (inside
 * wait_queue_wait). A program's unlock does "store 0, then FUTEX_WAKE";
 * the wake takes the same bucket lock, so it happens either before our
 * check (we then see the new value and return -EAGAIN) or after we are
 * queued (and it finds us). There is no moment in between.
 *
 * READING THE WORD UNDER THE LOCK
 * Program memory is given on demand, and a fault that would need RAM may
 * not sleep while we hold the bucket spinlock. So the word is read with
 * copy_from_user_atomic, which fails (-EFAULT) for a page that isn't
 * present yet instead of sleeping. Then the lock is dropped, the word is
 * read with an ordinary copy_from_user - which faults the page in, or
 * tells us the address is really bad - and the check starts again.
 */
#include "sync/futex.h"
#include "sync/spinlock.h"
#include "sched/wait.h"
#include "sched/thread.h"
#include "proc/uaccess.h"
#include "proc/process.h"
#include "drivers/timer.h"
#include "lib/list.h"
#include "lib/errno.h"

#define FUTEX_BUCKETS 64

/* Tries of the locked read before giving up with -EAGAIN (the page was
 * taken away again each time between faulting it in and the locked
 * read: possible only under heavy memory pressure; the program's lock
 * just loops and asks again). */
#define FUTEX_READ_TRIES 16

struct futex_key {
    const void *object;     /* the address space, or the shared object  */
    uint64_t    offset;     /* the address, or the offset in the object */
};

struct futex_waiter {
    struct list_node      node;         /* in its bucket                  */
    struct futex_key      key;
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

static struct futex_bucket *bucket_for(const struct futex_key *key)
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
    /* Words are 4-byte aligned: drop those bits, mix in the object. */
    uint64_t h = (key->offset >> 2) ^ ((uintptr_t)key->object >> 6);
    h *= 0x9e3779b97f4a7c15ull;         /* Fibonacci hashing */
    return &buckets[h >> 58];           /* the top 6 bits: 0..63 */
}

static bool address_ok(uintptr_t address)
{
    return (address & 3) == 0 && user_range_ok(address, sizeof(uint32_t));
}

/* The key of (space, address), and what must be released afterwards. */
struct key_holder {
    struct futex_key    key;
    enum futex_key_kind kind;
    void               *object;
};

static void key_find(struct address_space *space, uintptr_t address, struct key_holder *h)
{
    struct process *p = process_current();
    h->kind = FUTEX_KEY_PRIVATE;
    h->object = NULL;
    uint64_t offset = 0;
    /* Shared keys only for the caller's own memory (always the case for
     * SYS_FUTEX; kernel tests may name other spaces: private keys). */
    if (p != NULL && process_address_space(p) == space)
        h->kind = process_futex_key(p, address, &h->object, &offset);
    if (h->kind == FUTEX_KEY_PRIVATE) {
        h->key.object = space;
        h->key.offset = address;
    } else {
        h->key.object = h->object;
        h->key.offset = offset;
    }
}

static void key_release(struct key_holder *h)
{
    process_futex_key_put(h->kind, h->object);
}

static bool same_key(const struct futex_key *a, const struct futex_key *b)
{
    return a->object == b->object && a->offset == b->offset;
}

int futex_wait(struct address_space *space, uintptr_t address, uint32_t expected,
               uint64_t deadline)
{
    if (!address_ok(address))
        return -EINVAL;
    struct key_holder holder;
    key_find(space, address, &holder);
    struct futex_bucket *b = bucket_for(&holder.key);
    struct futex_waiter w = { .key = holder.key, .woken = false };
    list_node_init(&w.node);
    wait_queue_init(&w.queue, "futex");

    uint64_t flags;
    uint32_t value;
    int result = -EAGAIN;
    for (int tries = 0;; tries++) {
        flags = spin_lock_irqsave(&b->lock);
        if (copy_from_user_atomic(&value, (const void *)address, sizeof value) == 0)
            break;                      /* read under the lock: go on */
        spin_unlock_irqrestore(&b->lock, flags);
        /* Not present, or a bad address: find out without the lock. */
        if (copy_from_user(&value, (const void *)address, sizeof value) < 0) {
            key_release(&holder);
            return -EFAULT;
        }
        if (tries + 1 >= FUTEX_READ_TRIES) {
            key_release(&holder);
            return -EAGAIN;
        }
    }
    if (value != expected) {
        spin_unlock_irqrestore(&b->lock, flags);
        key_release(&holder);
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
    key_release(&holder);
    return w.woken ? 0 : result;
}

int futex_wake(struct address_space *space, uintptr_t address, uint32_t count)
{
    if (!address_ok(address))
        return -EINVAL;
    struct key_holder holder;
    key_find(space, address, &holder);
    struct futex_bucket *b = bucket_for(&holder.key);
    int woken = 0;
    uint64_t flags = spin_lock_irqsave(&b->lock);
    struct list_node *node = b->waiters.next;
    while (node != &b->waiters && (uint32_t)woken < count) {
        struct list_node *next = node->next;
        struct futex_waiter *w = list_entry(node, struct futex_waiter, node);
        if (same_key(&w->key, &holder.key)) {
            list_remove(&w->node);
            w->woken = true;
            wait_queue_wake_all(&w->queue);
            woken++;
        }
        node = next;
    }
    spin_unlock_irqrestore(&b->lock, flags);
    key_release(&holder);
    return woken;
}

uint32_t futex_waiters(void)
{
    return __atomic_load_n(&waiting, __ATOMIC_RELAXED);
}
