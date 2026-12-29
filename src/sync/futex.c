/*
 * futex.c - see futex.h.
 *
 * HOW IT WORKS
 * Sleepers are kept in a hash table shared by every program: FUTEX_BUCKETS
 * lists, each with its own spinlock, chosen by hashing the futex's KEY. A sleeper is a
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
 *
 * REQUEUE AND THE WAITER'S BUCKET
 * futex_requeue moves sleepers from one futex to another without waking
 * them (a condition variable's broadcast: one waiter is woken, the rest
 * go to sleep on the mutex). A moved waiter may land in another bucket,
 * so it keeps a pointer to its CURRENT bucket, changed only by a requeue
 * holding both buckets' locks. A waiter always checks `woken` and goes
 * to sleep holding its current bucket's lock; after any return from the
 * sleep it takes that lock again (bucket_relock), so a wake-up can't be
 * lost, whichever bucket the waker found it in.
 *
 * THE TABLE'S SIZE AND LAYOUT (K363)
 * Each bucket has a cache line of its own: two buckets on one line made
 * two CPUs working on unrelated futexes fight over that line (false
 * sharing) at every lock and unlock. FUTEX_BUCKETS is 256 (16 KiB): even
 * with every thread the system allows asleep (THREADS_MAX_TOTAL, 2048) a
 * bucket holds 8 on average, and usually none, so a wake walks almost
 * nothing; and two busy futexes share a lock 1 time in 256 instead of 1
 * in 64. Measured with
 * sched.futex and proc.syscall futex_wake_200_sleepers (docs/BENCHMARKS.md).
 * The table is set up on first use (bucket_for): double-checked under
 * init_lock, published with a release store that the acquire load
 * pairs with, so no CPU sees a bucket before its list is made.
 *
 * COUNTERS (G2c, sync_stats.h)
 * Each bucket keeps its length; a wait counts itself, a collision (it
 * joins a bucket where another futex's waiter sleeps) and the longest
 * bucket; a requeue counts its moves and those to another bucket. All on
 * the sleeping paths: a wake with nobody asleep pays nothing.
 *
 * A COLLISION, EXACTLY (K458)
 * G2c compared a newcomer with the bucket's first and last waiter only
 * (a lower bound). Now each bucket also keeps a LEAD key - the key of
 * some waiter in it - and how many of its waiters have it (lead_count),
 * with the rule "lead_count > 0 whenever the bucket is not empty". Then a
 * newcomer with key K lands beside another futex's waiter exactly when
 * the bucket is not empty and either K is not the lead (a lead waiter is
 * there) or more waiters are there than have the lead key: O(1), two
 * compares. Leaving keeps the rule: when the lead's last waiter goes and
 * others remain, the first remaining waiter's key becomes the lead and
 * its waiters are counted (lead_elect, a walk of the bucket) - which
 * happens only in a bucket that holds two futexes, the case the counter
 * exists to find. A bucket of one futex (the usual) never walks.
 *
 * AN EMPTY WAKE (K865)
 * Most wakes find nobody asleep (a program's unlock wakes whenever the
 * word said "maybe contended"). Such a wake looks at the bucket's length
 * WITHOUT its lock and returns 0 when it is 0: no lock, no walk. Why no
 * wake-up is lost (Linux's futex_hb_waiters_pending does the same):
 *   waiter: takes the lock, joins the list - an atomic add to `length`,
 *           a full barrier on x86 - and only THEN reads the word;
 *   waker:  the program stored the new word; a full fence; then reads
 *           `length`.
 * Each side's write comes before its read, so they can't both miss each
 * other: either the waker sees length > 0 and takes the lock as before,
 * or the waiter's read comes after the program's store and it sees the
 * new value (-EAGAIN). A requeue moving waiters to a bucket raises its
 * `requeuing` (atomically, before it reads the word it compares) and
 * lowers it after the moves; a waker reads `requeuing` before `length`,
 * so it sees one of the two, or the requeue's compare sees the waker's
 * store - as if the waker had taken the lock first, as before K865.
 *
 * BITSETS
 * Each sleeper has a 32-bit mask (all ones for FUTEX_WAIT); a wake with a
 * mask wakes only sleepers whose mask shares a bit with it (Linux's
 * FUTEX_WAIT_BITSET / FUTEX_WAKE_BITSET, which Rust's standard library
 * uses for its deadlines).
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
#include "lib/panic.h"

#define FUTEX_BUCKET_BITS 8
#define FUTEX_BUCKETS     (1u << FUTEX_BUCKET_BITS)   /* 256: see the top */
#define FUTEX_CACHE_LINE  64                          /* x86-64            */

/* Tries of the locked read before giving up with -EAGAIN (the page was
 * taken away again each time between faulting it in and the locked
 * read: possible only under heavy memory pressure; the program's lock
 * just loops and asks again). */
#define FUTEX_READ_TRIES 16

struct futex_key {
    const void *object;     /* the address space, or the shared object  */
    uint64_t    offset;     /* the address, or the offset in the object */
    uint64_t    serial;     /* the shared object's serial (0: private):
                               another object later at the same address
                               has another (K868, futex_wake_name)       */
};

/* Serials for shared objects (futex.h): never 0, never reused. */
static uint64_t next_serial;

uint64_t futex_object_serial(void)
{
    return __atomic_add_fetch(&next_serial, 1, __ATOMIC_RELAXED);
}

/* A bucket's lead (see the top, K458): a key without its serial, to keep
 * the bucket in one cache line. Exact all the same: every waiter holds its
 * key's object, so two waiters with one object pointer are on one live
 * object - with one serial. */
struct futex_lead {
    const void *object;
    uint64_t    offset;
};

static bool same_lead(const struct futex_lead *lead, const struct futex_key *key)
{
    return lead->object == key->object && lead->offset == key->offset;
}

static struct futex_lead lead_of(const struct futex_key *key)
{
    return (struct futex_lead){ .object = key->object, .offset = key->offset };
}

/* The key of (space, address), and what must be released afterwards. */
struct key_holder {
    struct futex_key    key;
    enum futex_key_kind kind;
    void               *object;
};

/* One per cache line (see the top). */
struct futex_bucket {
    struct spinlock  lock;
    struct list_node waiters;
    uint32_t         length;    /* waiters in the list: changed under the
                                   lock, read without it by a wake (AN
                                   EMPTY WAKE, K865)                       */
    uint16_t         lead_count;/* of them, with `lead` (see the top, K458;
                                   at most THREADS_MAX_TOTAL)              */
    uint16_t         requeuing; /* requeues moving waiters here now (lock;
                                   read without it by a wake, K865)        */
    struct futex_lead lead;     /* some waiter's key (lock); any when empty */
} __attribute__((aligned(FUTEX_CACHE_LINE)));

_Static_assert(THREADS_MAX_TOTAL < 65536 && MAX_CPUS < 65536,
               "lead_count and requeuing are 16 bits: every thread asleep in one "
               "bucket, every CPU requeuing onto one");
_Static_assert(sizeof(struct futex_bucket) == FUTEX_CACHE_LINE,
               "a futex bucket must fill exactly one cache line");

struct futex_waiter {
    struct list_node      node;         /* in its bucket                  */
    struct futex_key      key;
    struct wait_queue     queue;        /* only this waiter sleeps on it  */
    bool                  woken;        /* set by futex_wake (bucket lock) */
    uint32_t              mask;         /* FUTEX_WAIT_NS's bitset         */
    struct futex_bucket  *bucket;       /* its bucket now (see the top)   */
};

static struct futex_bucket buckets[FUTEX_BUCKETS] __attribute__((aligned(FUTEX_CACHE_LINE)));
static bool buckets_ready;
static struct spinlock init_lock = SPINLOCK_INIT("futex init");
static uint32_t waiting;                /* futex_waiters(), atomic */

static struct futex_bucket *bucket_for(const struct futex_key *key)
{
    if (!__atomic_load_n(&buckets_ready, __ATOMIC_ACQUIRE)) {
        uint64_t flags = spin_lock_irqsave(&init_lock);
        if (!buckets_ready) {
            for (unsigned i = 0; i < FUTEX_BUCKETS; i++) {
                buckets[i].lock = (struct spinlock)SPINLOCK_INIT("futex bucket");
                list_init(&buckets[i].waiters);
                buckets[i].length = 0;
                buckets[i].lead_count = 0;
                buckets[i].requeuing = 0;
            }
            __atomic_store_n(&buckets_ready, true, __ATOMIC_RELEASE);
        }
        spin_unlock_irqrestore(&init_lock, flags);
    }
    /* Words are 4-byte aligned: drop those bits, mix in the object. */
    uint64_t h = (key->offset >> 2) ^ ((uintptr_t)key->object >> 6);
    h *= 0x9e3779b97f4a7c15ull;         /* Fibonacci hashing */
    return &buckets[h >> (64 - FUTEX_BUCKET_BITS)];   /* its top bits */
}

static bool address_ok(uintptr_t address)
{
    return (address & 3) == 0 && user_range_ok(address, sizeof(uint32_t));
}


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
        h->key.serial = 0;
    } else {
        h->key.object = h->object;
        h->key.offset = offset;
        h->key.serial = process_futex_key_serial(h->kind, h->object);  /* held: alive */
    }
}

static void key_release(struct key_holder *h)
{
    process_futex_key_put(h->kind, h->object);
}

static bool same_key(const struct futex_key *a, const struct futex_key *b)
{
    return a->object == b->object && a->offset == b->offset && a->serial == b->serial;
}

/*
 * Does a waiter with `key` joining b (its lock held) land beside a waiter
 * on another futex (a collision: they share the lock and every wake's
 * walk)? Exact, in O(1) (see the top, K458).
 */
static bool bucket_has_other(const struct futex_bucket *b, const struct futex_key *key)
{
    if (b->length == 0)
        return false;
    return !same_lead(&b->lead, key) || b->length > b->lead_count;
}

/* w joins b's list (its lock held), keeping the lead's count. The length
 * goes up by an atomic add - a full barrier - before the caller reads the
 * word (AN EMPTY WAKE). */
static void bucket_add(struct futex_bucket *b, struct futex_waiter *w)
{
    if (b->length == 0) {
        b->lead = lead_of(&w->key);
        b->lead_count = 1;
    } else if (same_lead(&b->lead, &w->key)) {
        b->lead_count++;
    }
    list_push_back(&b->waiters, &w->node);
    __atomic_add_fetch(&b->length, 1, __ATOMIC_SEQ_CST);
}

/* May b hold a waiter? Without its lock (AN EMPTY WAKE): false only when
 * no waiter can be missed. The fence orders the program's store to the
 * word (before the system call) and our caller's stores before the reads. */
static bool bucket_may_have_waiters(const struct futex_bucket *b)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    /* Acquire: a requeue that has finished (its release store of
     * `requeuing`) has its moved waiters counted in `length` for the load
     * after this one. */
    return __atomic_load_n(&b->requeuing, __ATOMIC_ACQUIRE) != 0 ||
           __atomic_load_n(&b->length, __ATOMIC_RELAXED) != 0;
}

/* The lead's last waiter went but others remain: the first one's key
 * leads now, and its waiters are counted. Only in a bucket that holds
 * more than one futex (the top). */
static void lead_elect(struct futex_bucket *b)
{
    const struct futex_waiter *first =
        list_entry(b->waiters.next, struct futex_waiter, node);
    b->lead = lead_of(&first->key);
    uint32_t n = 0;
    for (struct list_node *node = b->waiters.next; node != &b->waiters; node = node->next)
        if (same_lead(&b->lead, &list_entry(node, struct futex_waiter, node)->key))
            n++;
    b->lead_count = n;
}

/* w leaves b's list (its lock held). */
static void bucket_remove(struct futex_bucket *b, struct futex_waiter *w)
{
    list_remove(&w->node);
    __atomic_store_n(&b->length, b->length - 1, __ATOMIC_RELAXED);  /* (lock held) */
    if (same_lead(&b->lead, &w->key)) {
        b->lead_count--;
        if (b->lead_count == 0 && b->length > 0)
            lead_elect(b);
    }
}

/* The tests' look at the rule above (K458; futex.h): a private bucket
 * driven by `ops`, checked against a full walk after every step. */
int futex_collision_model(const int *ops, size_t n)
{
    enum { MODEL_WAITERS = 16 };
    struct futex_bucket b;
    struct futex_waiter w[MODEL_WAITERS];
    size_t used = 0;
    int collisions = 0;
    list_init(&b.waiters);
    b.length = 0;
    b.lead_count = 0;
    b.requeuing = 0;
    for (size_t i = 0; i < n; i++) {
        int k = ops[i];
        if (k > 0) {
            if (used == MODEL_WAITERS)
                return -1;
            struct futex_waiter *x = &w[used++];
            x->key = (struct futex_key){ .object = NULL, .offset = (uint64_t)k };
            list_node_init(&x->node);
            if (bucket_has_other(&b, &x->key))
                collisions++;
            bucket_add(&b, x);
        } else if (k < 0) {
            struct futex_key key = { .object = NULL, .offset = (uint64_t)-(int64_t)k };
            struct futex_waiter *oldest = NULL;
            for (struct list_node *node = b.waiters.next; node != &b.waiters && oldest == NULL;
                 node = node->next) {
                struct futex_waiter *x = list_entry(node, struct futex_waiter, node);
                if (same_key(&x->key, &key))
                    oldest = x;
            }
            if (oldest == NULL)
                return -1;              /* the sequence is wrong */
            bucket_remove(&b, oldest);
        } else {
            return -1;
        }
        /* The rule, against a walk: the length, the lead's count, and a
         * lead whenever the bucket is not empty. */
        uint32_t length = 0, lead = 0;
        for (struct list_node *node = b.waiters.next; node != &b.waiters; node = node->next) {
            length++;
            if (same_lead(&b.lead, &list_entry(node, struct futex_waiter, node)->key))
                lead++;
        }
        if (length != b.length || (length > 0 && (lead != b.lead_count || lead == 0)))
            return -2;
    }
    return collisions;
}

/* A waiter has just joined b (its lock held) and stays: count it, a
 * collision, and the bucket's length (sync_stats.h). The rule gives the
 * same answer with the newcomer in the list as before it joined: newest,
 * it leads only a bucket that was empty (length == lead_count == 1). */
static void count_queued(struct futex_bucket *b, const struct futex_key *key)
{
    this_cpu_add_u64(sync.futex_waits, 1);
    if (bucket_has_other(b, key))
        this_cpu_add_u64(sync.futex_collisions, 1);
    this_cpu_max_u64(sync.futex_bucket_max, (uint64_t)b->length);
}

/* Take the lock of w's current bucket (w->bucket may change while we
 * hold none, by futex_requeue), having held b's: returns the bucket whose
 * lock is now held, in *flags. */
static struct futex_bucket *bucket_relock(struct futex_waiter *w, struct futex_bucket *b,
                                          uint64_t *flags)
{
    for (;;) {
        struct futex_bucket *now = __atomic_load_n(&w->bucket, __ATOMIC_ACQUIRE);
        if (now == b)
            return b;
        spin_unlock_irqrestore(&b->lock, *flags);
        b = now;
        *flags = spin_lock_irqsave(&b->lock);
    }
}

int futex_wait_ns(struct address_space *space, uintptr_t address, uint32_t expected,
                  uint32_t mask, uint64_t deadline_ns)
{
    if (!address_ok(address) || mask == 0)
        return -EINVAL;
    struct key_holder holder;
    key_find(space, address, &holder);
    struct futex_bucket *b = bucket_for(&holder.key);
    struct futex_waiter w = { .key = holder.key, .woken = false, .mask = mask, .bucket = b };
    list_node_init(&w.node);
    wait_queue_init(&w.queue, "futex");

    uint64_t flags;
    uint32_t value;
    int result = -EAGAIN;
    for (int tries = 0;; tries++) {
        flags = spin_lock_irqsave(&b->lock);
        /* In the list BEFORE the word is read (AN EMPTY WAKE): a wake that
         * finds the bucket empty without the lock then can't be one this
         * read missed. No waker sees us before we let go of the lock. */
        bucket_add(b, &w);
        if (copy_from_user_atomic(&value, (const void *)address, sizeof value) == 0)
            break;                      /* read under the lock: go on */
        bucket_remove(b, &w);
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
        bucket_remove(b, &w);
        spin_unlock_irqrestore(&b->lock, flags);
        key_release(&holder);
        return -EAGAIN;
    }
    count_queued(b, &w.key);
    __atomic_add_fetch(&waiting, 1, __ATOMIC_RELAXED);
    result = 0;
    while (!w.woken) {
        if (deadline_ns != WAIT_FOREVER && timer_uptime_ns() >= deadline_ns) {
            result = -ETIMEDOUT;
            break;
        }
        int r = wait_queue_wait_interruptible_ns(&w.queue, &b->lock, deadline_ns);
        b = bucket_relock(&w, b, &flags);
        if (r == -EINTR && !w.woken) {
            result = -EINTR;
            break;
        }
    }
    /* Timed out or interrupted: still in the list (a waker unlinks only
     * the waiters it wakes). Woken: already unlinked. */
    if (!w.woken)
        bucket_remove(b, &w);
    __atomic_sub_fetch(&waiting, 1, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&b->lock, flags);
    key_release(&holder);
    return w.woken ? 0 : result;
}

int futex_wait(struct address_space *space, uintptr_t address, uint32_t expected,
               uint64_t deadline)
{
    return futex_wait_ns(space, address, expected, FUTEX_BITSET_ALL,
                         timer_tick_deadline_to_ns(deadline));
}

/* Wake up to `count` waiters with `key` (and a mask sharing a bit with
 * `mask`) in b, whose lock is held. */
static int wake_locked(struct futex_bucket *b, const struct futex_key *key, uint32_t count,
                       uint32_t mask)
{
    int woken = 0;
    struct list_node *node = b->waiters.next;
    while (node != &b->waiters && (uint32_t)woken < count) {
        struct list_node *next = node->next;
        struct futex_waiter *w = list_entry(node, struct futex_waiter, node);
        if (same_key(&w->key, key) && (w->mask & mask) != 0) {
            bucket_remove(b, w);
            w->woken = true;
            wait_queue_wake_all(&w->queue);
            woken++;
        }
        node = next;
    }
    return woken;
}

int futex_wake_mask(struct address_space *space, uintptr_t address, uint32_t count,
                    uint32_t mask)
{
    if (!address_ok(address) || mask == 0)
        return -EINVAL;
    struct key_holder holder;
    key_find(space, address, &holder);
    struct futex_bucket *b = bucket_for(&holder.key);
    if (!bucket_may_have_waiters(b)) {
        key_release(&holder);
        return 0;                       /* nobody asleep (AN EMPTY WAKE) */
    }
    uint64_t flags = spin_lock_irqsave(&b->lock);
    int woken = wake_locked(b, &holder.key, count, mask);
    spin_unlock_irqrestore(&b->lock, flags);
    key_release(&holder);
    return woken;
}

int futex_wake(struct address_space *space, uintptr_t address, uint32_t count)
{
    return futex_wake_mask(space, address, count, FUTEX_BITSET_ALL);
}

int futex_name_of(struct address_space *space, uintptr_t address, struct futex_name *out)
{
    out->object = NULL;
    out->offset = 0;
    out->serial = 0;
    out->shared = false;
    if (!address_ok(address))
        return -EINVAL;
    struct key_holder holder;
    key_find(space, address, &holder);
    if (holder.kind != FUTEX_KEY_PRIVATE) {
        out->object = holder.key.object;
        out->offset = holder.key.offset;
        out->serial = holder.key.serial;
        out->shared = true;
    }
    key_release(&holder);               /* the name keeps no reference (futex.h) */
    return 0;
}

int futex_wake_name(const struct futex_name *name, uint32_t count)
{
    if (!name->shared)
        return 0;
    struct futex_key key = { .object = name->object, .offset = name->offset,
                             .serial = name->serial };
    struct futex_bucket *b = bucket_for(&key);
    if (!bucket_may_have_waiters(b))
        return 0;
    uint64_t flags = spin_lock_irqsave(&b->lock);
    int woken = wake_locked(b, &key, count, FUTEX_BITSET_ALL);
    spin_unlock_irqrestore(&b->lock, flags);
    return woken;
}

int futex_requeue(struct address_space *space, uintptr_t from, uint32_t wake,
                  uint32_t requeue, uintptr_t to, bool compare, uint32_t expected)
{
    if (!address_ok(from) || !address_ok(to))
        return -EINVAL;
    struct key_holder a, z;
    key_find(space, from, &a);
    key_find(space, to, &z);
    struct futex_bucket *ba = bucket_for(&a.key), *bz = bucket_for(&z.key);
    /* Both locks, in address order (or one). */
    struct futex_bucket *first = ba < bz ? ba : bz, *second = ba < bz ? bz : ba;
    int result;
    uint64_t flags;
    uint32_t value = expected;
    for (int tries = 0;; tries++) {
        flags = spin_lock_irqsave(&first->lock);
        if (second != first)
            spin_lock(&second->lock);
        /* Raised before the compare, lowered after the moves (AN EMPTY
         * WAKE): an atomic add, a full barrier before the read. */
        __atomic_add_fetch(&bz->requeuing, 1, __ATOMIC_SEQ_CST);
        if (!compare || copy_from_user_atomic(&value, (const void *)from, sizeof value) == 0)
            break;                      /* (read under the locks) */
        __atomic_store_n(&bz->requeuing, (uint16_t)(bz->requeuing - 1), __ATOMIC_RELAXED);
        if (second != first)
            spin_unlock(&second->lock);
        spin_unlock_irqrestore(&first->lock, flags);
        if (copy_from_user(&value, (const void *)from, sizeof value) < 0 ||
            tries + 1 >= FUTEX_READ_TRIES) {
            key_release(&a);
            key_release(&z);
            return tries + 1 >= FUTEX_READ_TRIES ? -EAGAIN : -EFAULT;
        }
    }
    if (compare && value != expected) {
        result = -EAGAIN;
    } else if (z.kind != FUTEX_KEY_PRIVATE || a.kind != FUTEX_KEY_PRIVATE) {
        /* A futex in shared memory holds a reference to its object for as
         * long as a sleeper is known by it, which a move (under these
         * spinlocks) could not take. So for shared memory a requeue is a
         * wake of them all: correct - each woken thread looks at its word
         * again - only less efficient. */
        uint64_t all = (uint64_t)wake + requeue;
        result = wake_locked(ba, &a.key, all > UINT32_MAX ? UINT32_MAX : (uint32_t)all,
                             FUTEX_BITSET_ALL);
    } else if (same_key(&a.key, &z.key)) {
        /* Onto itself (K856): its sleepers stay where they are, counted
         * once each (as Linux's FUTEX_CMP_REQUEUE answers). Moving them
         * would put each at the back of this very list, where the walk
         * below meets it again - until a user's 32-bit count ran out, with
         * interrupts off. */
        result = wake_locked(ba, &a.key, wake, FUTEX_BITSET_ALL);
        uint32_t stay = 0;
        list_for_each(node, &ba->waiters) {
            if (stay >= requeue)
                break;
            if (same_key(&list_entry(node, struct futex_waiter, node)->key, &a.key))
                stay++;
        }
        result += (int)stay;
    } else {
        result = wake_locked(ba, &a.key, wake, FUTEX_BITSET_ALL);
        uint32_t moved = 0;
        struct list_node *node = ba->waiters.next;
        while (node != &ba->waiters && moved < requeue) {
            struct list_node *next = node->next;
            struct futex_waiter *w = list_entry(node, struct futex_waiter, node);
            if (same_key(&w->key, &a.key)) {
                bucket_remove(ba, w);
                w->key = z.key;
                bucket_add(bz, w);
                __atomic_store_n(&w->bucket, bz, __ATOMIC_RELEASE);
                moved++;
            }
            node = next;
        }
        result += (int)moved;
        if (moved != 0) {
            this_cpu_add_u64(sync.futex_requeue_moves, moved);
            if (bz != ba)
                this_cpu_add_u64(sync.futex_requeue_cross, moved);
            this_cpu_max_u64(sync.futex_bucket_max, bz->length);
        }
    }
    /* After the moves: a wake that reads 0 here reads their length. */
    __atomic_store_n(&bz->requeuing, (uint16_t)(bz->requeuing - 1), __ATOMIC_RELEASE);
    if (second != first)
        spin_unlock(&second->lock);
    spin_unlock_irqrestore(&first->lock, flags);
    key_release(&a);
    key_release(&z);
    return result;
}

void futex_hold_bucket_for_tests(struct address_space *space, uintptr_t address, bool hold)
{
    static uint64_t held_flags;
    static struct futex_bucket *held;
    if (hold) {
        KASSERT(held == NULL);
        struct futex_key key = { .object = space, .offset = address, .serial = 0 };
        struct futex_bucket *b = bucket_for(&key);
        held_flags = spin_lock_irqsave(&b->lock);
        held = b;
    } else {
        KASSERT(held != NULL);
        struct futex_bucket *b = held;
        held = NULL;
        spin_unlock_irqrestore(&b->lock, held_flags);
    }
}

uint32_t futex_waiters(void)
{
    return __atomic_load_n(&waiting, __ATOMIC_RELAXED);
}
