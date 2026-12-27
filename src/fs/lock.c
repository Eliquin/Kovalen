/*
 * lock.c - advisory file locks. See lock.h, and abi/file.h for the rules.
 *
 * THE RECORDS
 * Each lock is a RECORD: one range [start, end) of one file, of one type,
 * held by one OWNER: an open file, or - for FILE_LOCK_PROCESS, POSIX's
 * fcntl locks (K237) - a program. The owner is a key (owner_key): the
 * open's address, or the program's pid shifted left with the low bit set
 * (pids are never reused; addresses are aligned, so the two never meet).
 * Records of a program are not tied to an open: they go when the program
 * closes any handle to the file (vfs_lock_release_process, from the
 * handle table's close) and, whatever is left, at its end
 * (vfs_lock_release_program). Each still PINS the open it was taken
 * through (a reference, `pin`): a lock call racing a close of the same
 * handle can add a record after the close looked, and the file must stay
 * named until the record goes (WHICH FILE, lock.h). `end` is LOCK_END for "to the end
 * and beyond". The records live in a small hash table chosen by the file
 * (filesystem, identity), all under one spinlock: lock calls are rare and
 * short, and one lock keeps the waits simple.
 *
 * An owner's records on a file never overlap, and two of the same type
 * never touch (they are merged). Locking [s, e) for an owner therefore:
 *   - absorbs the owner's records of the same type that overlap or touch
 *     it (the new range grows to cover them),
 *   - cuts [s, e) out of the owner's records of the other type - which
 *     may split one record in two,
 *   - adds the new record.
 * Unlocking is the cutting alone. So one call adds at most two records
 * (a split and the new one): both are allocated BEFORE the spinlock is
 * taken, so nothing allocates (or sleeps) under it.
 *
 * WHAT A RECORD COSTS
 * Each record is charged to the process that made it (it holds a
 * reference to it, so the count stays valid even when another process
 * that shares the open file outlives it): at most FILE_LOCKS_PER_PROCESS
 * per process, FILE_LOCKS_MAX in the system, -ENOLCK beyond. A program
 * splitting ranges to grow the kernel heap stops there. Closing the open
 * file (the program's end closes all its handles) frees its records.
 *
 * WAITING
 * A waiter is a struct lock_waiter on its own stack, in a list of all
 * waiters, sleeping on its own wait queue (as futex.c does). Whoever
 * removes or changes records of a file wakes every waiter of that file;
 * each looks again. The look and going to sleep happen under the
 * spinlock, so no wake is lost. The wait is interruptible: a signal or a
 * kill ends it with -EINTR, and the waiter leaves the list before it
 * returns - nothing of it stays behind. No filesystem lock is held.
 *
 * DEADLOCKS (-EDEADLK)
 * Before sleeping, a waiter follows the chain "the open in my way is
 * itself waiting for an open that is ...": if the chain comes back to
 * the waiter's own open, sleeping would never end. The chain is over
 * OWNERS, so two threads of one program using two opens of a file wait
 * for each other normally (POSIX locks of one program never wait for
 * each other: they are one owner). Limits: only the first
 * lock in the way and the first waiter of each open are followed, at
 * most LOCK_CHAIN_MAX steps; a program that holds locks through one open
 * and waits through another is not seen. A deadlock missed that way
 * still ends with the timeout, a signal or Ctrl+C.
 */
#include "fs/lock.h"
#include "fs/vfs.h"
#include "proc/process.h"
#include "sched/wait.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/list.h"
#include "lib/errno.h"
#include "lib/panic.h"

#define LOCK_END        UINT64_MAX      /* "to the end and beyond"          */
#define LOCK_BUCKETS    64
#define LOCK_CHAIN_MAX  32              /* steps of the deadlock check      */
#define LOCK_SPARES     2               /* records one call may add         */

struct lock_record {
    struct list_node   node;            /* in its bucket                    */
    struct filesystem *fs;              /* the file: (fs, id)               */
    uint64_t           id;
    uintptr_t          owner;           /* owner_key: an open or a program  */
    struct vfs_file   *open;            /* the owning open, or NULL (POSIX) */
    struct vfs_file   *pin;             /* POSIX: a reference to the open it
                                           was taken through, else NULL     */
    uint64_t           start, end;      /* [start, end)                     */
    uint32_t           type;            /* FILE_LOCK_SHARED / EXCLUSIVE     */
    struct process    *charged;         /* a reference, or NULL (kernel)    */
    int64_t            pid;             /* who took it (0: the kernel)      */
};

struct lock_waiter {
    struct list_node   node;            /* in `waiters`                     */
    struct filesystem *fs;
    uint64_t           id;
    uintptr_t          owner;           /* who wants the lock (owner_key)   */
    uintptr_t          blocker;         /* the owner in its way, last look  */
    struct wait_queue  queue;           /* only this waiter sleeps on it    */
};

static struct spinlock  locks_lock = SPINLOCK_INIT("file locks");
static struct list_node buckets[LOCK_BUCKETS];
static bool             buckets_ready;
static struct list_node waiters = LIST_INIT(waiters);
static size_t           record_count;   /* all records (FILE_LOCKS_MAX)     */
static size_t           posix_records;  /* of those, programs' (K237): read
                                           without the lock by every close */
static uint32_t         waiting;        /* entries in `waiters`             */

/* The owner of a lock taken through `file`: the open itself, or with
 * FILE_LOCK_PROCESS the program `pid` (never 0: the kernel has no
 * program locks). */
static uintptr_t owner_key(const struct vfs_file *file, bool process, int64_t pid)
{
    return process ? ((uintptr_t)pid << 1) | 1u : (uintptr_t)file;
}

uint64_t vfs_file_identity(const struct vfs_file *file)
{
    return file->file_id != 0 ? file->file_id : (uint64_t)(uintptr_t)file->node;
}

/* locks_lock held. */
static struct list_node *bucket_of(const struct filesystem *fs, uint64_t id)
{
    if (!buckets_ready) {
        for (size_t i = 0; i < LOCK_BUCKETS; i++)
            list_init(&buckets[i]);
        buckets_ready = true;
    }
    uint64_t h = ((uint64_t)(uintptr_t)fs >> 4) ^ id;
    h *= 0x9e3779b97f4a7c15ull;             /* Fibonacci hashing */
    return &buckets[h >> 58];               /* the top 6 bits: 0..63 */
}

static bool same_file(const struct lock_record *r, const struct filesystem *fs, uint64_t id)
{
    return r->fs == fs && r->id == id;
}

static bool overlaps(uint64_t s1, uint64_t e1, uint64_t s2, uint64_t e2)
{
    return s1 < e2 && s2 < e1;
}

/* The checked range of `lock`: [*start, *end). */
static int range_of(const struct file_lock *lock, uint64_t *start, uint64_t *end)
{
    if ((lock->reserved & ~FILE_LOCK_PROCESS) != 0 || lock->start > FILE_LOCK_OFFSET_MAX)
        return -EINVAL;
    if (lock->length == 0) {
        *end = LOCK_END;
    } else {
        if (lock->length - 1 > FILE_LOCK_OFFSET_MAX - lock->start)
            return -EINVAL;                 /* past the last byte */
        *end = lock->start + lock->length;
    }
    *start = lock->start;
    return 0;
}

/* The first record of another open that stops `type` on [s, e). Lock held. */
static struct lock_record *find_conflict(struct list_node *bucket, const struct filesystem *fs,
                                         uint64_t id, uintptr_t owner,
                                         uint32_t type, uint64_t s, uint64_t e)
{
    list_for_each(link, bucket) {
        struct lock_record *r = list_entry(link, struct lock_record, node);
        if (same_file(r, fs, id) && r->owner != owner && overlaps(s, e, r->start, r->end) &&
            (type == FILE_LOCK_EXCLUSIVE || r->type == FILE_LOCK_EXCLUSIVE))
            return r;
    }
    return NULL;
}

/* Is r one of owner's records that a change of [s, e) to `type` absorbs
 * (same type, overlapping or touching)? */
static bool absorbs(const struct lock_record *r, uint32_t type, uint64_t s, uint64_t e)
{
    return type != FILE_LOCK_UNLOCK && r->type == type && r->start <= e && s <= r->end;
}

/* Lock held. Can owner change [s, e) to `type` within the limits, with
 * new records charged to `charged`? 0 or -ENOLCK. */
static int check_limits(struct list_node *bucket, const struct filesystem *fs, uint64_t id,
                        uintptr_t owner, uint32_t type, uint64_t s, uint64_t e,
                        const struct process *charged)
{
    size_t adds = type != FILE_LOCK_UNLOCK ? 1 : 0, frees = 0, frees_charged = 0;
    list_for_each(link, bucket) {
        struct lock_record *r = list_entry(link, struct lock_record, node);
        if (!same_file(r, fs, id) || r->owner != owner)
            continue;
        bool gone = false;
        if (absorbs(r, type, s, e))
            gone = true;
        else if (overlaps(s, e, r->start, r->end)) {
            if (r->start < s && r->end > e)
                adds++;                     /* split in two */
            else
                gone = r->start >= s && r->end <= e;
        }
        if (gone) {
            frees++;
            frees_charged += r->charged == charged;
        }
    }
    if (adds > frees && record_count + (adds - frees) > FILE_LOCKS_MAX)
        return -ENOLCK;
    if (charged != NULL && adds > frees_charged &&
        charged->file_locks + (adds - frees_charged) > FILE_LOCKS_PER_PROCESS)
        return -ENOLCK;
    return 0;
}

static void record_add(struct list_node *bucket, struct lock_record *r)
{
    list_push_back(bucket, &r->node);
    record_count++;
    if (r->open != NULL)
        r->open->locks++;
    else {
        r->charged->posix_locks++;          /* a program's: never the kernel */
        __atomic_store_n(&posix_records, posix_records + 1, __ATOMIC_RELAXED);
    }
    if (r->charged != NULL)
        r->charged->file_locks++;
}

/* Take r out; it goes on `freed`, to be given back after the lock. */
static void record_remove(struct lock_record *r, struct list_node *freed)
{
    list_remove(&r->node);
    KASSERT(record_count > 0);
    record_count--;
    if (r->open != NULL) {
        KASSERT(r->open->locks > 0);
        r->open->locks--;
    } else {
        KASSERT(r->charged != NULL && r->charged->posix_locks > 0 && posix_records > 0);
        r->charged->posix_locks--;
        __atomic_store_n(&posix_records, posix_records - 1, __ATOMIC_RELAXED);
    }
    if (r->charged != NULL) {
        KASSERT(r->charged->file_locks > 0);
        r->charged->file_locks--;
    }
    list_push_back(freed, &r->node);
}

/* Wake every waiter of the file (fs, id): its locks changed. Lock held.
 * Until it has looked again, a woken waiter waits for nobody: its old
 * blocker may be gone, and a deadlock check must not follow it. */
static void wake_file(const struct filesystem *fs, uint64_t id)
{
    list_for_each(link, &waiters) {
        struct lock_waiter *w = list_entry(link, struct lock_waiter, node);
        if (w->fs == fs && w->id == id) {
            w->blocker = 0;
            wait_queue_wake_all(&w->queue);
        }
    }
}

/*
 * Lock held, limits checked. Change owner's [s, e) to `type` (see the top
 * of the file), taking new records from spares[] (*used counts them).
 */
static void apply(struct list_node *bucket, struct filesystem *fs, uint64_t id,
                  uintptr_t owner, struct vfs_file *open, struct vfs_file *through,
                  uint32_t type, uint64_t s, uint64_t e, struct lock_record **spares,
                  size_t *used, struct list_node *freed)
{
    list_for_each_safe(link, bucket) {
        struct lock_record *r = list_entry(link, struct lock_record, node);
        if (!same_file(r, fs, id) || r->owner != owner)
            continue;
        if (absorbs(r, type, s, e)) {
            s = r->start < s ? r->start : s;
            e = r->end > e ? r->end : e;
            record_remove(r, freed);
        } else if (overlaps(s, e, r->start, r->end)) {
            if (r->start < s && r->end > e) {
                /* [s, e) in the middle: r keeps the left part, a new
                 * record (charged to this caller) gets the right one. */
                KASSERT(*used < LOCK_SPARES);
                struct lock_record *right = spares[(*used)++];
                right->fs = fs;
                right->id = id;
                right->owner = owner;
                right->open = open;
                if (open == NULL) {
                    right->pin = through;
                    kobject_get(&through->object);
                }
                right->type = r->type;
                right->pid = r->pid;        /* still the same lock's holder */
                right->start = e;
                right->end = r->end;
                r->end = s;
                record_add(bucket, right);
            } else if (r->start < s) {
                r->end = s;
            } else if (r->end > e) {
                r->start = e;
            } else {
                record_remove(r, freed);
            }
        }
    }
    if (type != FILE_LOCK_UNLOCK) {
        KASSERT(*used < LOCK_SPARES);
        struct lock_record *r = spares[(*used)++];
        r->fs = fs;
        r->id = id;
        r->owner = owner;
        r->open = open;
        if (open == NULL) {
            r->pin = through;
            kobject_get(&through->object);
        }
        r->type = type;
        r->start = s;
        r->end = e;
        record_add(bucket, r);
    }
}

/* Give back records taken out (after the spinlock: process_put may free). */
static void free_records(struct list_node *freed)
{
    struct list_node *link;
    while ((link = list_pop_front(freed)) != NULL) {
        struct lock_record *r = list_entry(link, struct lock_record, node);
        if (r->charged != NULL)
            process_put(r->charged);
        if (r->pin != NULL)
            vfs_close(r->pin);              /* may be its last reference */
        kfree(r);
    }
}

/*
 * Lock held. Would `me` wait forever? Follow "the open in my way waits
 * for ..." (see the top of the file).
 */
static bool deadlocks(const struct lock_waiter *me)
{
    uintptr_t target = me->blocker;
    for (int step = 0; step < LOCK_CHAIN_MAX && target != 0; step++) {
        if (target == me->owner)
            return true;
        const struct lock_waiter *next = NULL;
        list_for_each(link, &waiters) {
            const struct lock_waiter *w = list_entry(link, struct lock_waiter, node);
            if (w != me && w->owner == target) {
                next = w;
                break;
            }
        }
        if (next == NULL)
            return false;                   /* the holder is not waiting */
        target = next->blocker;
    }
    return false;
}

int vfs_lock(struct vfs_file *file, uint32_t op, const struct file_lock *lock,
             uint64_t timeout_ms)
{
    if (op != FILE_LOCK_TRY && op != FILE_LOCK_WAIT)
        return -EINVAL;
    uint32_t type = lock->type;
    if (type > FILE_LOCK_EXCLUSIVE)
        return -EINVAL;
    uint64_t s, e;
    int err = range_of(lock, &s, &e);
    if (err < 0)
        return err;
    if (file->type == FILE_TYPE_DIR)
        return -EISDIR;
    if ((type == FILE_LOCK_SHARED && !(file->flags & FILE_READ)) ||
        (type == FILE_LOCK_EXCLUSIVE && !(file->flags & FILE_WRITE)))
        return -EBADF;

    /* The records this call may add, made now (see the top). */
    struct process *self = process_current();
    bool process_owned = (lock->reserved & FILE_LOCK_PROCESS) != 0;
    if (process_owned && self == NULL)
        return -EINVAL;                     /* the kernel has no program locks */
    struct lock_record *spares[LOCK_SPARES] = { NULL, NULL };
    size_t want = type == FILE_LOCK_UNLOCK ? 1 : 2, used = 0;
    for (size_t i = 0; i < want; i++) {
        spares[i] = kzalloc(sizeof *spares[i]);
        if (spares[i] == NULL) {
            for (size_t j = 0; j < i; j++) {
                if (spares[j]->charged != NULL)
                    process_put(spares[j]->charged);
                kfree(spares[j]);
            }
            return -ENOMEM;
        }
        list_node_init(&spares[i]->node);
        if (self != NULL)
            process_get(self);
        spares[i]->charged = self;
        spares[i]->pid = self != NULL ? self->pid : 0;
    }

    struct filesystem *fs = file->fs;
    uint64_t id = vfs_file_identity(file);
    uint64_t deadline = timeout_ms == 0 ? WAIT_FOREVER : timer_deadline_ms(timeout_ms);
    uintptr_t owner = owner_key(file, process_owned, process_owned ? self->pid : 0);
    struct vfs_file *open = process_owned ? NULL : file;
    struct lock_waiter w = { .fs = fs, .id = id, .owner = owner, .blocker = 0 };
    list_node_init(&w.node);
    wait_queue_init(&w.queue, "file lock");
    struct list_node freed = LIST_INIT(freed);

    uint64_t flags = spin_lock_irqsave(&locks_lock);
    struct list_node *bucket = bucket_of(fs, id);
    for (;;) {
        struct lock_record *in_way = type == FILE_LOCK_UNLOCK ? NULL :
            find_conflict(bucket, fs, id, owner, type, s, e);
        if (in_way == NULL) {
            err = check_limits(bucket, fs, id, owner, type, s, e, self);
            if (err == 0) {
                apply(bucket, fs, id, owner, open, file, type, s, e, spares, &used, &freed);
                wake_file(fs, id);
            }
            break;
        }
        if (op == FILE_LOCK_TRY) {
            err = -EAGAIN;
            break;
        }
        if (deadline != WAIT_FOREVER && timer_ticks() >= deadline) {
            err = -ETIMEDOUT;
            break;
        }
        w.blocker = in_way->owner;
        if (!list_node_linked(&w.node)) {
            list_push_back(&waiters, &w.node);
            waiting++;
        }
        if (deadlocks(&w)) {
            err = -EDEADLK;
            break;
        }
        int r = wait_queue_wait_interruptible(&w.queue, &locks_lock, deadline);
        if (r == -EINTR) {
            err = -EINTR;
            break;
        }
    }
    if (list_node_linked(&w.node)) {
        list_remove(&w.node);
        waiting--;
    }
    spin_unlock_irqrestore(&locks_lock, flags);

    for (size_t i = used; i < want; i++) {
        if (spares[i]->charged != NULL)
            process_put(spares[i]->charged);
        kfree(spares[i]);
    }
    free_records(&freed);
    return err;
}

int vfs_lock_query(struct vfs_file *file, struct file_lock *lock)
{
    uint32_t type = lock->type;
    if (type != FILE_LOCK_SHARED && type != FILE_LOCK_EXCLUSIVE)
        return -EINVAL;
    uint64_t s, e;
    int err = range_of(lock, &s, &e);
    if (err < 0)
        return err;
    if (file->type == FILE_TYPE_DIR)
        return -EISDIR;
    struct process *self = process_current();
    bool process_owned = (lock->reserved & FILE_LOCK_PROCESS) != 0;
    if (process_owned && self == NULL)
        return -EINVAL;
    uintptr_t owner = owner_key(file, process_owned, process_owned ? self->pid : 0);
    uint64_t id = vfs_file_identity(file);
    uint64_t flags = spin_lock_irqsave(&locks_lock);
    struct lock_record *r = find_conflict(bucket_of(file->fs, id), file->fs, id, owner,
                                          type, s, e);
    if (r != NULL) {
        lock->type = r->type;
        lock->start = r->start;
        lock->length = r->end == LOCK_END ? 0 : r->end - r->start;
        lock->pid = r->pid;
    } else {
        lock->type = FILE_LOCK_UNLOCK;
        lock->pid = 0;
    }
    spin_unlock_irqrestore(&locks_lock, flags);
    lock->reserved = 0;
    return 0;
}

void vfs_lock_release_file(struct vfs_file *file)
{
    /* The last reference: nobody else can lock with this open now, so
     * its count holds still. Most opens never lock: no global lock. */
    if (__atomic_load_n(&file->locks, __ATOMIC_ACQUIRE) == 0)
        return;
    uint64_t id = vfs_file_identity(file);
    struct list_node freed = LIST_INIT(freed);
    uint64_t flags = spin_lock_irqsave(&locks_lock);
    struct list_node *bucket = bucket_of(file->fs, id);
    list_for_each_safe(link, bucket) {
        struct lock_record *r = list_entry(link, struct lock_record, node);
        if (r->open == file)
            record_remove(r, &freed);
    }
    KASSERT(file->locks == 0);
    wake_file(file->fs, id);
    spin_unlock_irqrestore(&locks_lock, flags);
    free_records(&freed);
}

void vfs_lock_release_process(struct vfs_file *file, int64_t pid)
{
    /* Every close of a file handle comes here: with no program lock in
     * the whole system (the usual case) it costs one load, no global
     * lock. A stale 0 can only miss a record being added right now by
     * another thread - a close racing a lock on the same file, which
     * POSIX leaves undefined too. */
    if (pid == 0 || file->type == FILE_TYPE_DIR ||
        __atomic_load_n(&posix_records, __ATOMIC_RELAXED) == 0)
        return;
    uintptr_t owner = owner_key(file, true, pid);
    uint64_t id = vfs_file_identity(file);
    struct list_node freed = LIST_INIT(freed);
    uint64_t flags = spin_lock_irqsave(&locks_lock);
    {
        struct list_node *bucket = bucket_of(file->fs, id);
        bool any = false;
        list_for_each_safe(link, bucket) {
            struct lock_record *r = list_entry(link, struct lock_record, node);
            if (r->owner == owner && same_file(r, file->fs, id)) {
                record_remove(r, &freed);
                any = true;
            }
        }
        if (any)
            wake_file(file->fs, id);
    }
    spin_unlock_irqrestore(&locks_lock, flags);
    free_records(&freed);
}

void vfs_lock_release_program(struct process *p)
{
    /* Its handles are closed already, which dropped its records file by
     * file; only one added in a race with such a close can be left. */
    if (__atomic_load_n(&p->posix_locks, __ATOMIC_RELAXED) == 0)
        return;
    uintptr_t owner = ((uintptr_t)p->pid << 1) | 1u;
    struct list_node freed = LIST_INIT(freed);
    uint64_t flags = spin_lock_irqsave(&locks_lock);
    if (buckets_ready) {
        for (size_t i = 0; i < LOCK_BUCKETS; i++) {
            list_for_each_safe(link, &buckets[i]) {
                struct lock_record *r = list_entry(link, struct lock_record, node);
                if (r->owner == owner) {
                    wake_file(r->fs, r->id);
                    record_remove(r, &freed);
                }
            }
        }
    }
    KASSERT(p->posix_locks == 0);
    spin_unlock_irqrestore(&locks_lock, flags);
    free_records(&freed);
}

size_t vfs_lock_count(const struct filesystem *fs)
{
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&locks_lock);
    if (fs == NULL) {
        n = record_count;
    } else if (buckets_ready) {
        for (size_t i = 0; i < LOCK_BUCKETS; i++)
            list_for_each(link, &buckets[i])
                n += list_entry(link, struct lock_record, node)->fs == fs;
    }
    spin_unlock_irqrestore(&locks_lock, flags);
    return n;
}

uint32_t vfs_lock_waiters(void)
{
    uint64_t flags = spin_lock_irqsave(&locks_lock);
    uint32_t n = waiting;
    spin_unlock_irqrestore(&locks_lock, flags);
    return n;
}
