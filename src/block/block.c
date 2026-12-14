/*
 * block.c - the list of block devices, and the block cache. See block.h.
 *
 * CACHE DESIGN
 * The cache holds BLOCKS of 4 KiB (8 sectors) of a whole disk; block n
 * holds sectors 8n .. 8n+7. Each cached block has:
 *   - a place in a HASH TABLE (find "disk X, block n" quickly)
 *   - a place in the LRU list ("least recently used" at the tail: the
 *     first candidate to be thrown out when the cache is full)
 *   - if dirty, a place in the DIRTY list (what the flusher must write) -
 *     or, if its writes failed, in the FAILED list instead (below)
 *   - a MUTEX: whoever uses the block's data holds it, so a block is
 *     never read from disk twice at once, or changed while being written.
 *   - `users`: how many threads are using or waiting for it. A block with
 *     users is never thrown out.
 *
 * The global `cache_lock` protects the tables, lists and counters, but is
 * never held during disk I/O - only the block's own mutex is. So a slow
 * disk read of one block doesn't stop other threads using other blocks.
 *
 * This is the same design as the "buffer cache" of the classic Unix
 * kernels (and of xv6, the teaching OS), with write-back added.
 *
 * WHICH FIELD IS GUARDED HOW (G5: one method per field)
 *   cache_lock     the hash table, the LRU, dirty and failed lists, every
 *                  cache_block's users / dirty / failed / write_failures,
 *                  the cache counters (block_count, dirty_count, hits, ...),
 *                  a disk's `unflushed`, and the changes of failed_blocks,
 *                  write_failed, write_failed_ro and write_retrying.
 *   block's mutex  its data and `valid`.
 *   atomics        a disk's traffic counters (sectors_read, sectors_written,
 *                  io_errors: atomic adds, read by block_io_snapshot), the
 *                  fields read with no lock by drivers and by transfer
 *                  (lost_writes, failed_blocks, write_failed, read_only as
 *                  this file changes it), the two hooks (release /
 *                  acquire), and
 *                  read_ahead_next (relaxed: only a hint, see transfer).
 *   devices_lock   the device list, references, users, claims.
 *   room_lock      the hard cap's wait queue (THE HARD CAP).
 *
 * WHEN WRITES FAIL (block.h). A block that failed MAX_WRITE_FAILURES
 * times is moved from the dirty list to the FAILED list and off the LRU:
 * no writeback finds it and it is never a victim, yet a lookup still finds
 * it (it stays in the hash table) so its newer data is what is read. Its
 * disk is read-only from then on, so nothing new is dirtied there: the
 * quarantine holds at most what was dirty when the disk failed (plus, at
 * most, one block per writer that was past transfer's check at that
 * moment) - bounded memory without a limit of its own. Failed blocks are
 * outside the cache's budget (max_blocks and the hard cap count the
 * others): otherwise a failed disk with a cache full of its data would
 * stop every other disk.
 *
 * THE HARD CAP
 * When every block is in use (pinned by a reader, a writer or a writeback)
 * the cache grows past max_blocks rather than wait - but only up to twice
 * that. Past the cap a thread waits on `room` until a block is given back
 * (its users reach 0) or freed, and tries again. Waiting is safe because a
 * thread waiting there holds no block: transfer and read_cluster pin one
 * block at a time and give it back before the next. The one exception is
 * a stacked disk's driver (an encrypted volume: crypt_write ->
 * block_write -> here), which runs while its own block - and in a
 * clustered writeback up to CLUSTER_BLOCKS of them - is pinned; if it
 * waited, a cache full of such writebacks would wait for itself. So a
 * request made from inside a stacked disk's driver (thread->block_nesting)
 * is never held at the cap: it pins one block at a time too, so it can add
 * at most one block per such thread.
 *
 * WHO THE DISK TRAFFIC IS CHARGED TO (G5; docs/AI.md FR-08, FR-13)
 * A process's resource group (sched/rgroup.h) is charged as Linux's
 * /proc/PID/io read_bytes and write_bytes count:
 *   - READS when the data is read from the DISK for the thread asking:
 *     its misses and the read-ahead they start, and the reads around the
 *     cache (block_read_device, block_read_uncached). Hits cost the disk
 *     nothing and are not charged. A stacked disk's own driver "reads" are
 *     not charged either: they are reads of the disk under it, charged
 *     there - once.
 *   - WRITES when the process hands the data to the disk layer
 *     (block_write, block_write_own_table), not when the cache writes it
 *     out: writeback happens later, in the flusher (no process at all) or
 *     in whoever needed the room, and charging it there would charge the
 *     wrong one. A stacked disk's driver writing to the disk under it
 *     (thread->block_nesting) is that same data again and is not charged.
 * Kernel threads (no process) and processes in no group are not charged.
 */
#include "block/block.h"
#include "sync/mutex.h"
#include "sync/spinlock.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sched/rgroup.h"
#include "proc/process.h"
#include "drivers/timer.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "lib/string.h"
#include "lib/sha256.h"             /* secure_zero */
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/panic.h"

#define SECTORS_PER_BLOCK   8
#define BLOCK_BYTES         (SECTORS_PER_BLOCK * SECTOR_SIZE)
#define HASH_BUCKETS        1024
#define FLUSH_INTERVAL_MS   5000
#define MAX_WRITE_FAILURES  3
/* Multi-block disk commands (see "CLUSTERED I/O" below): up to 64 KiB. */
#define CLUSTER_BLOCKS      16
/* How long one wait at the hard cap lasts before the thread looks again
 * by itself (a safety net: every block given back wakes it anyway). */
#define ROOM_WAIT_MS        1000

#define FAILED_REASON       "writes failed; unwritten data is kept"
#define LOST_REASON         "writes failed; unwritten data was lost"

struct cache_block {
    struct list_node     hash_node;
    struct list_node     lru_node;       /* unlinked while failed         */
    struct list_node     dirty_node;     /* in dirty_blocks or failed_blocks */
    struct block_device *disk;
    uint64_t             index;          /* block number on the disk      */
    uint8_t             *data;           /* one page of RAM               */
    struct mutex         lock;
    uint32_t             users;          /* protected by cache_lock       */
    bool                 valid;          /* data matches the disk (or newer) */
    bool                 dirty;          /* newer than the disk           */
    bool                 failed;         /* quarantined (WHEN WRITES FAIL) */
    uint8_t              write_failures;
};

static struct mutex     cache_lock = MUTEX_INIT(cache_lock, "block cache");
static struct list_node hash_table[HASH_BUCKETS];
static struct list_node lru = LIST_INIT(lru);        /* head = most recent */
static struct list_node dirty_blocks = LIST_INIT(dirty_blocks);
static struct list_node failed_blocks = LIST_INIT(failed_blocks);
static uint64_t block_count, max_blocks, dirty_count, failed_count;
#define FLUSH_BATCH 32                  /* disks flushed by one block_sync */
static void hold_locked(struct block_device *dev);
static uint64_t hits, misses, writebacks;

/* THE HARD CAP: threads waiting for room. `room_events` moves (under
 * cache_lock) whenever a block is given back or freed while someone
 * waits; a waiter sleeps until it moved from what it saw. */
static struct spinlock   room_lock = SPINLOCK_INIT("block cache room");
static struct wait_queue room = WAIT_QUEUE_INIT(room, "block cache room");
static uint64_t          room_events;       /* written under cache_lock, read atomically */
static uint64_t          room_waiters;      /* cache_lock */
static uint64_t          cap_waits;         /* cache_lock */

/*
 * CLUSTERED I/O
 * The cache works in 4 KiB blocks, but one disk command per 4 KiB is slow:
 * every command is a round trip through the controller (and, under VMware
 * or on a real SATA disk, a fixed cost far larger than moving 4 KiB). So
 *  - READS of several missing consecutive blocks - a large request, or a
 *    file being read front to back - become ONE command (read-ahead);
 *  - WRITES of consecutive dirty blocks (the sync writes in disk order,
 *    so they are adjacent in the list) become one command too.
 * Both go through one staging buffer. It is only ever TRIED (trylock): a
 * thread that finds it busy just does the ordinary block-at-a-time I/O,
 * so clustering can never make anyone wait or deadlock.
 */
static struct mutex staging_lock = MUTEX_INIT(staging_lock, "block staging");
static uint8_t     *staging;        /* CLUSTER_BLOCKS * BLOCK_BYTES, or NULL */
static uint64_t     clustered_reads, clustered_writes;

/* Called by the flusher before its own block_sync (see block.h). Set and
 * read with release / acquire: the function's setup is seen before it. */
static int (*sync_hook)(void);

/* The device list. Disks in registration order, each followed by its
 * partitions. */
static struct mutex     devices_lock = MUTEX_INIT(devices_lock, "block devices");
static struct list_node devices = LIST_INIT(devices);

static struct block_device *disk_of(struct block_device *dev)
{
    return dev->parent ? dev->parent : dev;
}

static struct list_node *bucket(struct block_device *disk, uint64_t index)
{
    uint64_t h = ((uintptr_t)disk >> 4) * 0x9E3779B97F4A7C15ull ^ index * 0xBF58476D1CE4E5B9ull;
    return &hash_table[(h >> 32) % HASH_BUCKETS];
}

static bool is_read_only(const struct block_device *dev)
{
    return __atomic_load_n(&dev->read_only, __ATOMIC_ACQUIRE);
}

/* ------------------------------------------------- charging, nesting -- */

/* The resource group of the process this thread works for, or NULL. A
 * process's group is fixed for its life and outlives its threads
 * (rgroup.h, MEMBERSHIP), so no reference is needed while it runs. */
static struct rgroup *current_rgroup(void)
{
    struct thread *self = thread_current();
    return self != NULL && self->process != NULL ? self->process->rgroup : NULL;
}

static bool nested(void)
{
    struct thread *self = thread_current();
    return self != NULL && self->block_nesting > 0;
}

/* Sectors read from a disk's driver for this thread (see WHO THE DISK
 * TRAFFIC IS CHARGED TO). */
static void charge_read(const struct block_device *disk, uint64_t sectors)
{
    struct rgroup *g = disk->stacked ? NULL : current_rgroup();
    if (g != NULL)
        rgroup_charge_io(g, sectors * SECTOR_SIZE, 0);
}

static void charge_write(uint64_t sectors)
{
    struct rgroup *g = nested() ? NULL : current_rgroup();
    if (g != NULL)
        rgroup_charge_io(g, 0, sectors * SECTOR_SIZE);
}

/* The driver's read / write, with this thread marked as inside a stacked
 * disk's driver for its duration (THE HARD CAP) and the counters kept. */
static int driver_read(struct block_device *disk, uint64_t lba, size_t count, void *buffer)
{
    struct thread *self = thread_current();
    bool nest = disk->stacked && self != NULL;
    if (nest)
        self->block_nesting++;
    int err = disk->ops->read(disk, lba, count, buffer);
    if (nest)
        self->block_nesting--;
    if (err < 0) {
        __atomic_add_fetch(&disk->io_errors, 1, __ATOMIC_RELAXED);
        return err;
    }
    __atomic_add_fetch(&disk->sectors_read, count, __ATOMIC_RELAXED);
    charge_read(disk, count);
    return 0;
}

static int driver_write(struct block_device *disk, uint64_t lba, size_t count,
                        const void *buffer)
{
    struct thread *self = thread_current();
    bool nest = disk->stacked && self != NULL;
    if (nest)
        self->block_nesting++;
    int err = disk->ops->write(disk, lba, count, buffer);
    if (nest)
        self->block_nesting--;
    if (err < 0) {
        __atomic_add_fetch(&disk->io_errors, 1, __ATOMIC_RELAXED);
        return err;
    }
    __atomic_add_fetch(&disk->sectors_written, count, __ATOMIC_RELAXED);
    return 0;
}

/* ------------------------------------------------------------ the room -- */

/* A block was given back or freed (cache_lock held): if anyone waits at
 * the hard cap, say so. True when room_wake must be called (after the
 * lock is dropped - waking needs interrupts off, not a mutex held). */
static bool room_made_locked(void)
{
    if (room_waiters == 0)
        return false;
    __atomic_store_n(&room_events, room_events + 1, __ATOMIC_RELEASE);
    return true;
}

static void room_wake(void)
{
    uint64_t flags = spin_lock_irqsave(&room_lock);
    wait_queue_wake_all(&room);
    spin_unlock_irqrestore(&room_lock, flags);
}

/* Drop a user of `b` (cache_lock held); true if room_wake is due. */
static bool unuse_locked(struct cache_block *b)
{
    KASSERT(b->users > 0);
    return --b->users == 0 && room_made_locked();
}

/* The same, taking the lock. */
static void unuse(struct cache_block *b)
{
    mutex_lock(&cache_lock);
    bool wake = unuse_locked(b);
    mutex_unlock(&cache_lock);
    if (wake)
        room_wake();
}

/* At the hard cap (cache_lock held, given up here): sleep until a block
 * is given back or freed, or ROOM_WAIT_MS passed. The caller looks again. */
static void wait_for_room(void)
{
    room_waiters++;
    cap_waits++;
    uint64_t seen = room_events;
    mutex_unlock(&cache_lock);
    uint64_t deadline = timer_deadline_ms(ROOM_WAIT_MS);
    uint64_t flags = spin_lock_irqsave(&room_lock);
    while (__atomic_load_n(&room_events, __ATOMIC_ACQUIRE) == seen &&
           wait_queue_wait(&room, &room_lock, deadline) == 0)
        ;
    spin_unlock_irqrestore(&room_lock, flags);
    mutex_lock(&cache_lock);
    room_waiters--;
    mutex_unlock(&cache_lock);
}

/* --------------------------------------------------- talking to drivers -- */

/* How many sectors of block `index` exist (the last block of a disk can be
 * shorter than 8). */
static size_t sectors_in_block(struct block_device *disk, uint64_t index)
{
    uint64_t first = index * SECTORS_PER_BLOCK;
    uint64_t left = disk->sectors - first;
    return left < SECTORS_PER_BLOCK ? (size_t)left : SECTORS_PER_BLOCK;
}

static int read_from_disk(struct cache_block *b)
{
    size_t count = sectors_in_block(b->disk, b->index);
    int err = driver_read(b->disk, b->index * SECTORS_PER_BLOCK, count, b->data);
    if (err < 0) {
        klog_warn("%s: read error at sector %lu: %s", b->disk->name,
                b->index * SECTORS_PER_BLOCK, error_name(err));
        return -EIO;
    }
    return 0;
}

/* One write of block `b` (its lock held) to the driver. 0 or -EIO. */
static int write_once(struct cache_block *b)
{
    size_t count = sectors_in_block(b->disk, b->index);
    int err = driver_write(b->disk, b->index * SECTORS_PER_BLOCK, count, b->data);
    if (err < 0) {
        klog_warn("%s: write error at sector %lu: %s", b->disk->name,
                  b->index * SECTORS_PER_BLOCK, error_name(err));
        return -EIO;
    }
    return 0;
}

/* A written block is clean (cache_lock held; it was on a list). */
static void mark_clean_locked(struct cache_block *b)
{
    b->dirty = false;
    b->write_failures = 0;
    list_remove(&b->dirty_node);
    if (b->failed) {
        b->failed = false;
        failed_count--;
        __atomic_store_n(&b->disk->failed_blocks, b->disk->failed_blocks - 1,
                         __ATOMIC_RELAXED);
        list_push_front(&lru, &b->lru_node);    /* in the budget again */
    } else {
        dirty_count--;
    }
    b->disk->unflushed = true;
    writebacks++;
}

/* Hold the disk read-only for its failed blocks (cache_lock held). True
 * the first time (say so then). The reason already there is kept when the
 * disk was read-only before (the boot options, the driver): that one is
 * still why, and stays so after a retry. */
static bool hold_read_only_locked(struct block_device *disk, const char *reason)
{
    if (disk->write_failed)
        return false;
    __atomic_store_n(&disk->write_failed, true, __ATOMIC_RELEASE);
    if (!disk->read_only) {
        disk->write_failed_ro = true;
        strlcpy(disk->read_only_reason, reason, sizeof disk->read_only_reason);
        __atomic_store_n(&disk->read_only, true, __ATOMIC_RELEASE);
    }
    return true;
}

/* Quarantine dirty block `b` (cache_lock held; see WHEN WRITES FAIL). */
static bool quarantine_locked(struct cache_block *b)
{
    KASSERT(b->dirty && !b->failed);
    list_remove(&b->dirty_node);
    dirty_count--;
    list_push_back(&failed_blocks, &b->dirty_node);
    list_remove(&b->lru_node);              /* never a victim */
    b->failed = true;
    failed_count++;
    struct block_device *disk = b->disk;
    __atomic_store_n(&disk->failed_blocks, disk->failed_blocks + 1, __ATOMIC_RELAXED);
    bool first = hold_read_only_locked(disk, FAILED_REASON);
    /* What bounds the quarantine: nothing new is dirtied on this disk. */
    KASSERT(disk->read_only && disk->write_failed);
    return first;
}

/*
 * Write a dirty block back (its lock held; not failed). On failure it
 * stays dirty, to be tried again by the next writeback - up to
 * MAX_WRITE_FAILURES times; then it is kept, quarantined, and its disk
 * turns read-only (WHEN WRITES FAIL). 0 or -EIO.
 */
static int write_to_disk(struct cache_block *b)
{
    KASSERT(b->dirty && !b->failed);
    int err = write_once(b);
    bool first = false, kept = false;
    mutex_lock(&cache_lock);
    if (err == 0) {
        mark_clean_locked(b);
    } else if (++b->write_failures >= MAX_WRITE_FAILURES) {
        kept = true;
        first = quarantine_locked(b);
    }
    mutex_unlock(&cache_lock);
    if (kept)
        klog_warn("%s: sector %lu could not be written %d times; its data is kept in memory",
                  b->disk->name, b->index * SECTORS_PER_BLOCK, MAX_WRITE_FAILURES);
    if (first)
        klog_fail("%s: writes keep failing - the disk is read-only now. What could not be "
                  "written is kept in memory: retry or discard it in Disks (or `disk retry "
                  "%s`, `disk discard %s`)", b->disk->name, b->disk->name, b->disk->name);
    if (kept)
        block_changed();                /* the Disks app shows how much */
    return err;
}

/* ------------------------------------------------------ getting blocks -- */

static struct cache_block *lookup(struct block_device *disk, uint64_t index)
{
    struct list_node *head = bucket(disk, index);
    list_for_each(node, head) {
        struct cache_block *b = list_entry(node, struct cache_block, hash_node);
        if (b->disk == disk && b->index == index)
            return b;
    }
    return NULL;
}

static struct cache_block *new_block(void)
{
    struct cache_block *b = kzalloc(sizeof *b);
    phys_addr_t page = pmm_alloc_page();
    if (b == NULL || page == PHYS_NULL) {
        kfree(b);
        if (page != PHYS_NULL)
            pmm_free_page(page);
        return NULL;
    }
    b->data = phys_to_virt(page);
    mutex_init(&b->lock, "cache block");
    list_node_init(&b->hash_node);
    list_node_init(&b->lru_node);
    list_node_init(&b->dirty_node);
    block_count++;
    return b;
}

static void free_block(struct cache_block *b)
{
    pmm_free_page((phys_addr_t)((uintptr_t)b->data - (uintptr_t)phys_to_virt(0)));
    kfree(b);
    block_count--;
}

/*
 * Get block `index` of `disk`, locked, with users counted. With
 * `will_overwrite` the caller replaces all its data, so it isn't read from
 * disk first. Returns NULL with *error set on failure.
 */
static struct cache_block *get_block(struct block_device *disk, uint64_t index,
                                     bool will_overwrite, int *error, bool *filled)
{
    struct cache_block *b;
    bool counted = false;
    if (filled != NULL)
        *filled = false;
    for (;;) {
        mutex_lock(&cache_lock);
        b = lookup(disk, index);
        if (b != NULL) {
            if (!counted)
                hits++;
            b->users++;
            mutex_unlock(&cache_lock);
            break;
        }
        if (!counted)
            misses++;
        counted = true;

        /* Not cached: take a new block, or reuse the least recently used
         * one that nobody is using. Failed blocks are not in the budget
         * (and not on the LRU list). */
        uint64_t live = block_count - failed_count;
        struct cache_block *victim = NULL;
        if (live < max_blocks)
            victim = new_block();
        if (victim == NULL) {
            /* Not a dirty block of an encrypted volume for a plain disk's
             * room: that disk may be the one under the volume, asked from
             * inside the volume's own write (crypt_write -> block_write ->
             * here), and writing it back would enter that write again. */
            for (struct list_node *n = lru.prev; n != &lru; n = n->prev) {
                struct cache_block *c = list_entry(n, struct cache_block, lru_node);
                if (c->users == 0 && !(c->dirty && c->disk->stacked && !disk->stacked)) {
                    victim = c;
                    break;
                }
            }
        }
        if (victim == NULL) {
            /* All in use: grow past max_blocks, up to THE HARD CAP - past
             * it wait, unless asked from inside a stacked disk's driver. */
            if (live >= 2 * max_blocks && !nested()) {
                wait_for_room();
                continue;
            }
            victim = new_block();
        }
        if (victim == NULL) {
            mutex_unlock(&cache_lock);
            *error = -ENOMEM;
            return NULL;
        }

        /* A dirty victim must reach the disk before its page is reused.
         * Write it (without the cache lock), then start over: the world
         * may have changed meanwhile. A write that fails leaves it dirty;
         * after MAX_WRITE_FAILURES it is quarantined, off the LRU list,
         * so this loop moves on to another victim - it never spins on
         * one that can't be written. */
        if (victim->dirty) {
            victim->users++;
            mutex_unlock(&cache_lock);
            mutex_lock(&victim->lock);
            if (victim->dirty && !victim->failed)
                write_to_disk(victim);
            mutex_unlock(&victim->lock);
            unuse(victim);
            continue;
        }

        /* Reuse it for the new block. */
        if (list_node_linked(&victim->hash_node))
            list_remove(&victim->hash_node);
        if (list_node_linked(&victim->lru_node))
            list_remove(&victim->lru_node);
        victim->disk = disk;
        victim->index = index;
        victim->valid = false;
        victim->users = 1;
        list_push_back(bucket(disk, index), &victim->hash_node);
        list_push_front(&lru, &victim->lru_node);
        mutex_unlock(&cache_lock);
        b = victim;
        break;
    }

    /* We are a user; now get exclusive access. Whoever is first to lock a
     * new block fills it. */
    mutex_lock(&b->lock);
    if (!b->valid) {
        int err = will_overwrite ? 0 : read_from_disk(b);
        if (err < 0) {
            mutex_unlock(&b->lock);
            unuse(b);
            *error = err;
            return NULL;
        }
        if (will_overwrite)
            memset(b->data, 0, BLOCK_BYTES);
        b->valid = true;
        if (filled != NULL)
            *filled = true;
    }
    return b;
}

static void put_block(struct cache_block *b, bool made_dirty)
{
    mutex_lock(&cache_lock);
    if (made_dirty && !b->dirty) {
        b->dirty = true;
        list_push_back(&dirty_blocks, &b->dirty_node);
        dirty_count++;
    }
    /* Most recently used: to the front of the LRU list (a failed block is
     * on none: see WHEN WRITES FAIL). */
    if (!b->failed) {
        list_remove(&b->lru_node);
        list_push_front(&lru, &b->lru_node);
    }
    bool wake = unuse_locked(b);
    mutex_unlock(&cache_lock);
    mutex_unlock(&b->lock);
    if (wake)
        room_wake();
}

/* ------------------------------------------------------- reading/writing -- */

static int check_range(struct block_device *dev, uint64_t lba, size_t count)
{
    if (count == 0)
        return 0;
    if (lba >= dev->sectors || count > dev->sectors - lba)
        return -EINVAL;
    return 0;
}

/*
 * Read-ahead: if block `index` of `disk` is not cached, read it and up to
 * `want - 1` following blocks that are not cached either, with one disk
 * command, and put them in the cache. Best effort: on any obstacle
 * (staging buffer busy, out of memory, a read error) it does nothing, and
 * the caller's ordinary path reads - and reports errors for - the block.
 */
static void read_cluster(struct block_device *disk, uint64_t index, uint64_t want)
{
    uint64_t disk_blocks = (disk->sectors + SECTORS_PER_BLOCK - 1) / SECTORS_PER_BLOCK;
    if (want > CLUSTER_BLOCKS)
        want = CLUSTER_BLOCKS;
    if (want > disk_blocks - index)
        want = disk_blocks - index;
    if (want < 2 || staging == NULL)
        return;

    /* How many of them are missing, in a row? */
    uint64_t run = 0;
    mutex_lock(&cache_lock);
    while (run < want && lookup(disk, index + run) == NULL)
        run++;
    mutex_unlock(&cache_lock);
    if (run < 2 || !mutex_trylock(&staging_lock))
        return;

    uint64_t sectors = (run - 1) * SECTORS_PER_BLOCK + sectors_in_block(disk, index + run - 1);
    int err = driver_read(disk, index * SECTORS_PER_BLOCK, (size_t)sectors, staging);
    if (err == 0) {
        mutex_lock(&cache_lock);
        clustered_reads++;
        mutex_unlock(&cache_lock);
        for (uint64_t i = 0; i < run; i++) {
            bool filled;
            int ignored;
            /* will_overwrite: a block that appears new is not read from
             * disk - we have its data. One that was cached meanwhile (by
             * another thread, possibly with newer, dirty data) is left
             * exactly as it is. */
            struct cache_block *b = get_block(disk, index + i, true, &ignored, &filled);
            if (b == NULL)
                break;
            if (filled)
                memcpy(b->data, staging + i * BLOCK_BYTES, BLOCK_BYTES);
            put_block(b, false);
        }
    }
    mutex_unlock(&staging_lock);
}

/* The one loop behind block_read and block_write: walk the range block by
 * block (the first and last may be partial). */
static int transfer(struct block_device *dev, uint64_t lba, size_t count,
                    void *read_buffer, const void *write_buffer)
{
    sched_assert_may_block();
    int err = check_range(dev, lba, count);
    if (err < 0)
        return err;
    struct block_device *disk = disk_of(dev);
    uint64_t sector = lba + (dev->parent ? dev->start : 0);
    /* A read-only disk is written only in the boot stick's own space
     * (block_own_space: the one exception, K171). */
    if (write_buffer != NULL &&
        ((dev != disk && is_read_only(dev)) ||
         (is_read_only(disk) && !block_own_space(disk, sector, count))))
        return -EROFS;

    /* The boot partitions of the stick Kovalen started from: only a
     * partition table checked to keep them may be written there. */
    if (write_buffer != NULL && sector < disk->boot_end && !disk->table_write_open)
        return -EROFS;
    size_t done = 0;

    /* Reading where the previous read of this disk ended: a file being
     * read front to back. Fetch ahead, so the next requests find their
     * blocks already cached. `read_ahead_next` is only a hint, loaded and
     * stored as relaxed atomics: two readers racing on it cost at most one
     * unneeded or missed read-ahead, never a wrong byte. */
    uint64_t first_index = sector / SECTORS_PER_BLOCK;
    uint64_t last_index = (sector + count - 1) / SECTORS_PER_BLOCK;
    bool sequential = read_buffer != NULL &&
                      first_index == __atomic_load_n(&disk->read_ahead_next, __ATOMIC_RELAXED);
    if (read_buffer != NULL)
        __atomic_store_n(&disk->read_ahead_next, last_index + 1, __ATOMIC_RELAXED);

    while (done < count) {
        uint64_t index = sector / SECTORS_PER_BLOCK;
        if (read_buffer != NULL) {
            uint64_t want = last_index - index + 1;
            if (sequential && want < CLUSTER_BLOCKS)
                want = CLUSTER_BLOCKS;
            if (want > 1)
                read_cluster(disk, index, want);
        }
        size_t offset = (size_t)(sector % SECTORS_PER_BLOCK);
        size_t chunk = SECTORS_PER_BLOCK - offset;
        if (chunk > count - done)
            chunk = count - done;
        bool whole = write_buffer != NULL && offset == 0 &&
                     chunk == sectors_in_block(disk, index);

        struct cache_block *b = get_block(disk, index, whole, &err, NULL);
        if (b == NULL) {
            if (write_buffer != NULL && done > 0)
                charge_write(done);     /* what was handed over before it */
            return err;
        }
        if (write_buffer != NULL)
            memcpy(b->data + offset * SECTOR_SIZE,
                   (const uint8_t *)write_buffer + done * SECTOR_SIZE, chunk * SECTOR_SIZE);
        else
            memcpy((uint8_t *)read_buffer + done * SECTOR_SIZE,
                   b->data + offset * SECTOR_SIZE, chunk * SECTOR_SIZE);
        put_block(b, write_buffer != NULL);

        done += chunk;
        sector += chunk;
    }
    if (write_buffer != NULL && count > 0)
        charge_write(count);
    return 0;
}

int block_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    return transfer(dev, lba, count, buffer, NULL);
}

int block_write(struct block_device *dev, uint64_t lba, size_t count, const void *buffer)
{
    return transfer(dev, lba, count, NULL, buffer);
}
/* ------------------------------------------------------------- syncing -- */

/*
 * Write dirty block `first` (locked, dirty, a user counted) together with
 * the dirty blocks directly after it on the disk, in ONE command. True if
 * that was done (all of them are clean now). False - nothing changed - if
 * there is no dirty neighbour, a neighbour is busy, the staging buffer is
 * busy, or the write failed; the caller then writes `first` alone, which
 * also takes care of retries and error reports.
 *
 * Neighbours are locked with trylock only, in ascending order: whoever
 * holds one may be waiting for something we hold, and we must never wait.
 */
static bool write_cluster(struct cache_block *first)
{
    struct block_device *disk = first->disk;
    struct cache_block *run[CLUSTER_BLOCKS];
    size_t count = 1;
    run[0] = first;
    if (staging == NULL || !mutex_trylock(&staging_lock))
        return false;

    /* Collect: each must be cached, dirty, and lockable right now. */
    while (count < CLUSTER_BLOCKS) {
        mutex_lock(&cache_lock);
        struct cache_block *next = lookup(disk, first->index + count);
        if (next != NULL && next->dirty && !next->failed)
            next->users++;
        else
            next = NULL;
        mutex_unlock(&cache_lock);
        if (next == NULL)
            break;
        bool locked = mutex_trylock(&next->lock);
        if (!locked || !next->dirty || next->failed) {
            if (locked)
                mutex_unlock(&next->lock);
            unuse(next);
            break;
        }
        run[count++] = next;
    }

    bool written = false;
    if (count > 1) {
        for (size_t i = 0; i < count; i++)
            memcpy(staging + i * BLOCK_BYTES, run[i]->data, BLOCK_BYTES);
        uint64_t sectors = (count - 1) * SECTORS_PER_BLOCK +
                           sectors_in_block(disk, first->index + count - 1);
        written = driver_write(disk, first->index * SECTORS_PER_BLOCK, (size_t)sectors,
                               staging) == 0;
        mutex_lock(&cache_lock);
        if (written) {
            clustered_writes++;
            for (size_t i = 0; i < count; i++)
                mark_clean_locked(run[i]);
        }
        mutex_unlock(&cache_lock);
        /* On failure the blocks stay dirty; the caller retries one at a
         * time, which pins the error to the block that has it. */
    }

    /* Release the neighbours (not `first`: the caller holds it). */
    for (size_t i = 1; i < count; i++) {
        mutex_unlock(&run[i]->lock);
        unuse(run[i]);
    }
    mutex_unlock(&staging_lock);
    return written;
}

/* Disk order: by disk, then by block number. */
static bool dirty_before(const struct cache_block *a, const struct cache_block *b)
{
    if (a->disk != b->disk)
        return (uintptr_t)a->disk < (uintptr_t)b->disk;
    return a->index < b->index;
}

/*
 * Sort the dirty list into disk order (cache_lock held). A bottom-up merge
 * sort on the `next` links - O(n log n), no extra memory, stable - after
 * which the `prev` links are rebuilt.
 *
 * WHY THE ORDER MATTERS
 *  - Speed: sequential writes are what disks (and SSD controllers, and
 *    VMware's virtual disks) are fastest at; random order costs a seek or
 *    a read-modify-write per block.
 *  - Safety: a FAT volume keeps its allocation table BEFORE the data area.
 *    Writing in ascending order puts the FAT sectors that make a new
 *    cluster chain valid on disk before the directory entry that points at
 *    them, so a power cut in the middle leaves at worst a lost cluster
 *    (harmless, reclaimed by a check) instead of an entry pointing into
 *    free space (data corruption).
 */
static void sort_dirty_list(void)
{
    if (dirty_count < 2)
        return;
    /* Unlink into a NULL-terminated singly linked chain. */
    struct list_node *chain = dirty_blocks.next;
    dirty_blocks.prev->next = NULL;

    for (size_t run = 1;; run *= 2) {
        struct list_node *result = NULL, **tail = &result;
        struct list_node *p = chain;
        size_t merges = 0;
        while (p != NULL) {
            merges++;
            struct list_node *q = p;
            size_t p_size = 0;
            for (size_t i = 0; i < run && q != NULL; i++, p_size++)
                q = q->next;
            size_t q_size = run;
            while (p_size > 0 || (q_size > 0 && q != NULL)) {
                struct list_node *take;
                if (p_size == 0) {
                    take = q; q = q->next; q_size--;
                } else if (q_size == 0 || q == NULL ||
                           !dirty_before(list_entry(q, struct cache_block, dirty_node),
                                         list_entry(p, struct cache_block, dirty_node))) {
                    take = p; p = p->next; p_size--;
                } else {
                    take = q; q = q->next; q_size--;
                }
                *tail = take;
                tail = &take->next;
            }
            p = q;
        }
        *tail = NULL;
        chain = result;
        if (merges <= 1)
            break;
    }

    /* Rebuild the circular doubly linked list. */
    struct list_node *prev = &dirty_blocks;
    for (struct list_node *n = chain; n != NULL; n = n->next) {
        n->prev = prev;
        prev->next = n;
        prev = n;
    }
    prev->next = &dirty_blocks;
    dirty_blocks.prev = prev;
}

int block_sync(struct block_device *dev)
{
    sched_assert_may_block();
    struct block_device *disk = dev ? disk_of(dev) : NULL;
    int result = 0;

    /* In disk order (see sort_dirty_list). Blocks dirtied while we work
     * join at the back, and failed ones are moved there: the bulk of the
     * work still goes out sorted. */
    mutex_lock(&cache_lock);
    sort_dirty_list();
    mutex_unlock(&cache_lock);

    /* Write dirty blocks one at a time. Each pass takes the first matching
     * dirty block; a block that fails is moved to the back (or, failing
     * for good, to the failed list: WHEN WRITES FAIL). */
    uint64_t attempts = 0;
    for (;;) {
        mutex_lock(&cache_lock);
        struct cache_block *b = NULL;
        list_for_each(node, &dirty_blocks) {
            struct cache_block *c = list_entry(node, struct cache_block, dirty_node);
            if (disk == NULL || c->disk == disk) {
                b = c;
                break;
            }
        }
        /* (The bound: each block is tried at most MAX_WRITE_FAILURES
         * times before it is kept aside; it only guards against a writer
         * dirtying blocks as fast as we write them.) */
        if (b == NULL || attempts > (dirty_count + block_count) * MAX_WRITE_FAILURES) {
            mutex_unlock(&cache_lock);
            break;
        }
        attempts++;
        b->users++;
        mutex_unlock(&cache_lock);

        mutex_lock(&b->lock);
        /* (Another sync may have written it, or given up on it, while we
         * waited for its lock.) */
        bool pending = b->dirty && !b->failed;
        if (pending && write_cluster(b)) {
            /* Written together with the dirty blocks that follow it. */
        } else if (pending && write_to_disk(b) < 0) {
            result = -EIO;
            mutex_lock(&cache_lock);
            if (b->dirty && !b->failed) {   /* retry later: to the back */
                list_remove(&b->dirty_node);
                list_push_back(&dirty_blocks, &b->dirty_node);
            }
            mutex_unlock(&cache_lock);
        }
        mutex_unlock(&b->lock);
        unuse(b);
    }

    /* Then make the disks' own caches permanent - only where something
     * was written since the last flush: a cache flush is a full round trip
     * to the drive (and on real disks can take tens of milliseconds), and
     * the flusher runs every few seconds even on an idle system. The
     * flushes run without the device list's lock, each disk held by a
     * reference: a disk made of another one (an encrypted volume,
     * block/crypt.c) flushes by syncing the disk under it, which takes
     * this lock again. Such a STACKED disk is flushed every time: that
     * sync is how its own sync learns that the disk under it holds
     * unwritten or lost data (WHEN WRITES FAIL) - its data is there. */
    struct block_device *to_flush[FLUSH_BATCH];
    size_t flushes = 0;
    mutex_lock(&devices_lock);
    list_for_each(node, &devices) {
        struct block_device *d = list_entry(node, struct block_device, node);
        if (d->parent != NULL || (disk != NULL && d != disk))
            continue;
        mutex_lock(&cache_lock);
        if (d->lost_writes > 0 || d->failed_blocks > 0)
            result = -EIO;              /* WHEN WRITES FAIL */
        bool needed = d->ops->flush != NULL && flushes < FLUSH_BATCH &&
                      (d->unflushed || d->stacked);
        if (needed)
            d->unflushed = false;       /* writes from now on need another */
        mutex_unlock(&cache_lock);      /* (a full batch: the next sync) */
        if (needed) {
            hold_locked(d);
            to_flush[flushes++] = d;
        }
    }
    mutex_unlock(&devices_lock);
    for (size_t i = 0; i < flushes; i++) {
        struct block_device *d = to_flush[i];
        if (d->ops->flush(d) < 0) {
            result = -EIO;
            mutex_lock(&cache_lock);
            d->unflushed = true;        /* try again next time */
            mutex_unlock(&cache_lock);
        }
        block_put(d);
    }
    return result;
}

int block_shutdown_all(void)
{
    sched_assert_may_block();
    int clean = 0;
    mutex_lock(&devices_lock);
    list_for_each(node, &devices) {
        struct block_device *d = list_entry(node, struct block_device, node);
        if (d->parent == NULL && d->ops->shutdown != NULL && d->ops->shutdown(d) == 0)
            clean++;
    }
    mutex_unlock(&devices_lock);
    return clean;
}

void block_set_sync_hook(int (*hook)(void))
{
    __atomic_store_n(&sync_hook, hook, __ATOMIC_RELEASE);
}

/* The flusher: writes dirty data every few seconds, so a crash or power
 * cut loses at most that much. */
static int flusher_main(void *argument)
{
    (void)argument;
    for (;;) {
        thread_sleep_ms(FLUSH_INTERVAL_MS);
        /* Filesystems first: they move their in-memory state (the FAT
         * window, free counters) into the cache and sync their own disks.
         * Cheap when nothing changed. Then whatever else is dirty (raw
         * writes, partition tables). */
        int (*hook)(void) = __atomic_load_n(&sync_hook, __ATOMIC_ACQUIRE);
        if (hook != NULL)
            hook();
        /* Failed blocks are not in dirty_count: they wait for a person
         * (WHEN WRITES FAIL), not for the flusher. */
        mutex_lock(&cache_lock);
        bool dirty = dirty_count > 0;
        mutex_unlock(&cache_lock);
        if (dirty)
            block_sync(NULL);
    }
    __builtin_unreachable();
}

void block_cache_stats(struct block_cache_stats *out)
{
    mutex_lock(&cache_lock);
    out->blocks = block_count;
    out->max_blocks = max_blocks;
    out->dirty = dirty_count;
    out->hits = hits;
    out->misses = misses;
    out->writebacks = writebacks;
    out->clustered_reads = clustered_reads;
    out->clustered_writes = clustered_writes;
    out->failed = failed_count;
    out->cap_waits = cap_waits;
    out->waiting = room_waiters;
    mutex_unlock(&cache_lock);
}

uint64_t block_cache_set_limit(uint64_t max)
{
    if (max < 4)
        max = 4;
    mutex_lock(&cache_lock);
    uint64_t old = max_blocks;
    max_blocks = max;
    bool wake = room_made_locked();     /* a higher cap: room for waiters */
    mutex_unlock(&cache_lock);
    if (wake)
        room_wake();
    return old;
}

size_t block_cache_drop_clean(void)
{
    size_t freed = 0;
    mutex_lock(&cache_lock);
    list_for_each_safe(node, &lru) {
        struct cache_block *b = list_entry(node, struct cache_block, lru_node);
        if (b->users > 0 || b->dirty)
            continue;
        list_remove(&b->lru_node);
        list_remove(&b->hash_node);
        free_block(b);
        freed++;
    }
    bool wake = freed > 0 && room_made_locked();
    mutex_unlock(&cache_lock);
    if (wake)
        room_wake();
    return freed;
}

/* Free a block nobody uses that is off the LRU and dirty lists already
 * (cache_lock held). What it held leaves no copy in free memory: an
 * encrypted volume's cache is its plain text. */
static void forget_locked(struct cache_block *b)
{
    KASSERT(b->users == 0);
    list_remove(&b->hash_node);
    secure_zero(b->data, BLOCK_BYTES);
    free_block(b);
}

/* Drop failed block `b` (cache_lock held, no users): its data is lost.
 * Returns its sectors. */
static uint64_t drop_failed_locked(struct cache_block *b)
{
    KASSERT(b->failed && b->users == 0);
    struct block_device *disk = b->disk;
    uint64_t sectors = sectors_in_block(disk, b->index);
    list_remove(&b->dirty_node);
    failed_count--;
    __atomic_store_n(&disk->failed_blocks, disk->failed_blocks - 1, __ATOMIC_RELAXED);
    __atomic_store_n(&disk->lost_writes, disk->lost_writes + 1, __ATOMIC_RELAXED);
    forget_locked(b);
    return sectors;
}

/*
 * Throw away every cached block of `disk` (unregistering it). Nobody uses
 * the disk any more (block_unregister checked) - except, possibly, the
 * flusher or a block_sync(NULL) in another thread, which may be writing
 * one of its dirty blocks right now (that block has users). Such a write
 * finishes on its own, so wait for it and look again; a block without
 * users is no longer reachable by anyone once it is off the lists. Its
 * failed blocks (WHEN WRITES FAIL) are lost now: said loudly.
 */
static void discard_disk_blocks(struct block_device *disk)
{
    uint64_t lost = 0;
    for (;;) {
        bool busy = false;
        mutex_lock(&cache_lock);
        list_for_each_safe(node, &lru) {
            struct cache_block *b = list_entry(node, struct cache_block, lru_node);
            if (b->disk != disk)
                continue;
            if (b->users > 0) {
                busy = true;            /* being written back: later */
                continue;
            }
            list_remove(&b->lru_node);
            if (b->dirty) {
                list_remove(&b->dirty_node);
                dirty_count--;
            }
            forget_locked(b);
        }
        list_for_each_safe(node, &failed_blocks) {
            struct cache_block *b = list_entry(node, struct cache_block, dirty_node);
            if (b->disk != disk)
                continue;
            if (b->users > 0) {
                busy = true;            /* being read right now: later */
                continue;
            }
            lost += drop_failed_locked(b);
        }
        bool wake = room_made_locked();
        mutex_unlock(&cache_lock);
        if (wake)
            room_wake();
        if (!busy)
            break;
        thread_sleep_ms(1);
    }
    if (lost > 0)
        klog_fail("%s: removed with %lu sectors (%lu KiB) that could not be written - that "
                  "data is lost", disk->name, lost, lost / 2);
}

/* ------------------------------------------- retrying, discarding (G5) -- */

int block_retry_failed(struct block_device *dev)
{
    sched_assert_may_block();
    struct block_device *disk = disk_of(dev);
    struct list_node todo;
    list_init(&todo);
    mutex_lock(&cache_lock);
    if (disk->write_retrying) {
        mutex_unlock(&cache_lock);
        return -EBUSY;
    }
    if (disk->failed_blocks == 0) {
        mutex_unlock(&cache_lock);
        return 0;
    }
    disk->write_retrying = true;
    list_for_each_safe(node, &failed_blocks) {
        struct cache_block *b = list_entry(node, struct cache_block, dirty_node);
        if (b->disk == disk) {
            list_remove(&b->dirty_node);
            list_push_back(&todo, &b->dirty_node);
        }
    }
    /* Open the gate for these writes: the drivers' own check
     * (block_driver_may_write) refuses a disk held read-only for failed
     * writes, and a disk that was writable before must be writable to its
     * driver again. A disk read-only for another reason stays so. */
    __atomic_store_n(&disk->write_failed, false, __ATOMIC_RELEASE);
    if (disk->write_failed_ro) {
        disk->read_only_reason[0] = '\0';
        __atomic_store_n(&disk->read_only, false, __ATOMIC_RELEASE);
    }
    mutex_unlock(&cache_lock);

    /* Each once, in turn. A block in `todo` is on no list (still in the
     * hash table, so readers find it); the caller's reference keeps the
     * disk from being unregistered meanwhile. */
    uint64_t written = 0, failed = 0;
    for (;;) {
        mutex_lock(&cache_lock);
        if (list_empty(&todo)) {
            mutex_unlock(&cache_lock);
            break;
        }
        struct cache_block *b = list_entry(todo.next, struct cache_block, dirty_node);
        list_remove(&b->dirty_node);
        list_push_back(&failed_blocks, &b->dirty_node);     /* where it stays if it fails */
        b->users++;
        mutex_unlock(&cache_lock);
        mutex_lock(&b->lock);
        int err = write_once(b);
        mutex_lock(&cache_lock);
        if (err == 0) {
            mark_clean_locked(b);
            written++;
        } else {
            failed++;
        }
        bool wake = unuse_locked(b);
        mutex_unlock(&cache_lock);
        mutex_unlock(&b->lock);
        if (wake)
            room_wake();
    }

    mutex_lock(&cache_lock);
    disk->write_retrying = false;
    bool still = disk->failed_blocks > 0;
    if (still || disk->lost_writes > 0) {
        /* Read-only again, as before: blocks still fail (one written by
         * someone while the gate was open may have joined them), or data
         * was lost earlier (block_discard_failed). */
        disk->write_failed = false;
        bool was = disk->write_failed_ro;
        disk->write_failed_ro = false;
        if (was)
            __atomic_store_n(&disk->read_only, false, __ATOMIC_RELEASE);
        hold_read_only_locked(disk, still ? FAILED_REASON : LOST_REASON);
    } else {
        disk->write_failed_ro = false;
    }
    mutex_unlock(&cache_lock);
    block_changed();
    if (still) {
        klog_fail("%s: retried the unwritten data: %lu block(s) written, %lu still fail - "
                  "kept, the disk stays read-only", disk->name, written, failed);
        return -EIO;
    }
    klog_info("%s: the unwritten data was written (%lu block(s))", disk->name, written);
    /* Make it permanent: the disk's own cache too. */
    return block_sync(disk);
}

int64_t block_discard_failed(struct block_device *dev)
{
    sched_assert_may_block();
    struct block_device *disk = disk_of(dev);
    uint64_t lost = 0;
    for (;;) {
        bool busy = false;
        mutex_lock(&cache_lock);
        if (disk->write_retrying) {
            mutex_unlock(&cache_lock);
            return -EBUSY;
        }
        list_for_each_safe(node, &failed_blocks) {
            struct cache_block *b = list_entry(node, struct cache_block, dirty_node);
            if (b->disk != disk)
                continue;
            if (b->users > 0) {
                busy = true;            /* being read right now: later */
                continue;
            }
            lost += drop_failed_locked(b);
        }
        if (!busy && lost > 0 && disk->write_failed_ro)
            strlcpy(disk->read_only_reason, LOST_REASON, sizeof disk->read_only_reason);
        bool wake = lost > 0 && room_made_locked();
        mutex_unlock(&cache_lock);
        if (wake)
            room_wake();
        if (!busy)
            break;
        thread_sleep_ms(1);
    }
    if (lost > 0) {
        klog_fail("%s: %lu sectors (%lu KiB) that could not be written were discarded - that "
                  "data is lost; the disk stays read-only until it is plugged in again or "
                  "Kovalen restarts", disk->name, lost, lost / 2);
        block_changed();
    }
    return (int64_t)lost;
}

/* ------------------------------------------------------- device list -- */

void block_init(void)
{
    for (int i = 0; i < HASH_BUCKETS; i++)
        list_init(&hash_table[i]);
    /* Up to 1/8 of the free RAM, between 1 MiB and 64 MiB. */
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    max_blocks = stats.free_pages / 8;
    if (max_blocks < 256)
        max_blocks = 256;
    if (max_blocks > 16384)
        max_blocks = 16384;
    /* The staging buffer for clustered I/O. Without it (no memory) the
     * cache simply works block by block. */
    staging = kmalloc(CLUSTER_BLOCKS * BLOCK_BYTES);
    if (staging == NULL)
        klog_warn("block cache: no memory for clustered I/O; using single blocks");
    struct thread *t = thread_create("disk flusher", flusher_main, NULL);
    if (t == NULL)
        panic("block_init: can't start the flusher thread");
    thread_detach(t);
}

/* ------------------------------------------------- generation, claims -- */

static uint64_t generation = 1;

uint64_t block_generation(void)
{
    return __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
}

static void (*change_hook)(void);        /* release / acquire */

void block_set_change_hook(void (*hook)(void))
{
    __atomic_store_n(&change_hook, hook, __ATOMIC_RELEASE);
}

void block_changed(void)
{
    __atomic_add_fetch(&generation, 1, __ATOMIC_ACQ_REL);
    void (*hook)(void) = __atomic_load_n(&change_hook, __ATOMIC_ACQUIRE);
    if (hook != NULL)
        hook();                         /* wakes whoever waits for changes */
}

int block_claim(struct block_device *disk)
{
    KASSERT(disk->parent == NULL);
    mutex_lock(&devices_lock);
    int err = disk->claimed ? -EBUSY : 0;
    if (err == 0)
        disk->claimed = true;
    mutex_unlock(&devices_lock);
    if (err == 0)
        block_changed();                /* "busy" shows in the Disks app */
    return err;
}

void block_unclaim(struct block_device *disk)
{
    mutex_lock(&devices_lock);
    KASSERT(disk->claimed);
    disk->claimed = false;
    mutex_unlock(&devices_lock);
    block_changed();
}

bool block_claimed(const struct block_device *dev)
{
    const struct block_device *disk = dev->parent ? dev->parent : dev;
    mutex_lock(&devices_lock);
    bool claimed = disk->claimed;
    mutex_unlock(&devices_lock);
    return claimed;
}

/*
 * Around the cache: whole blocks into a bounce buffer, the wanted sectors
 * copied out. Up to CLUSTER_BLOCKS blocks per driver call (the drivers'
 * transfer limits are at least that).
 */
int block_read_device(struct block_device *disk, uint64_t lba, size_t count, void *buffer)
{
    sched_assert_may_block();
    if (disk->parent != NULL)
        return -EINVAL;
    int err = check_range(disk, lba, count);
    if (err < 0 || count == 0)
        return err;
    uint8_t *bounce = kmalloc(CLUSTER_BLOCKS * BLOCK_BYTES);
    if (bounce == NULL)
        return -ENOMEM;
    uint8_t *out = buffer;
    while (count > 0) {
        uint64_t index = lba / SECTORS_PER_BLOCK;
        size_t offset = (size_t)(lba % SECTORS_PER_BLOCK);
        uint64_t disk_blocks = (disk->sectors + SECTORS_PER_BLOCK - 1) / SECTORS_PER_BLOCK;
        uint64_t blocks = (offset + count + SECTORS_PER_BLOCK - 1) / SECTORS_PER_BLOCK;
        if (blocks > CLUSTER_BLOCKS)
            blocks = CLUSTER_BLOCKS;
        if (blocks > disk_blocks - index)
            blocks = disk_blocks - index;
        uint64_t sectors = (blocks - 1) * SECTORS_PER_BLOCK +
                           sectors_in_block(disk, index + blocks - 1);
        err = driver_read(disk, index * SECTORS_PER_BLOCK, (size_t)sectors, bounce);
        if (err < 0) {
            err = -EIO;
            break;
        }
        size_t usable = (size_t)sectors - offset;
        size_t n = count < usable ? count : usable;
        memcpy(out, bounce + offset * SECTOR_SIZE, n * SECTOR_SIZE);
        out += n * SECTOR_SIZE;
        lba += n;
        count -= n;
    }
    kfree(bounce);
    return err;
}

int block_read_uncached(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    sched_assert_may_block();
    int err = check_range(dev, lba, count);
    if (err < 0 || count == 0)
        return err;
    struct block_device *disk = disk_of(dev);
    uint64_t sector = lba + (dev->parent ? dev->start : 0);
    return driver_read(disk, sector, count, buffer) < 0 ? -EIO : 0;
}

/* -------------------------------------------------- past the cache -- */

/*
 * PAST THE CACHE (block.h: block_read_direct, block_write_direct; K378)
 * An encrypted volume's data is cached once already - as plain text, in
 * the volume's own blocks. Its encrypted copy in the cache of the disk
 * under it only took the room of other data (half the cache, for data
 * read through a volume). So the volume reads and writes its data area
 * through these: whole cache blocks go straight between the caller's
 * buffer and the driver, in commands of up to CLUSTER_BLOCKS blocks, and
 * no clean block of the range stays in the cache.
 *
 * Coherent with the cache all the same - other code may read the
 * partition through it (a probe, a scan), and a cached copy must never
 * be older than the disk, nor an older copy be written over newer data:
 *  - the blocks of the range that ARE cached are pinned and locked before
 *    the command (in ascending order, as block_write_own_table does; the
 *    only other code holding several block mutexes takes them with
 *    trylock, write_cluster) and held across it: no writeback of one of
 *    them can reach the disk while the command runs;
 *  - a read takes their data over the driver's: a cached block is never
 *    older than the disk (a dirty one is newer);
 *  - a write puts the new data into them, and one that was dirty is clean
 *    now (the disk holds exactly what it holds). If the write fails, the
 *    disk may hold part of it: clean ones are marked invalid (read again
 *    by their next user), dirty ones stay dirty;
 *  - a block cached by someone else while a write ran may hold what the
 *    disk had before it: after the command the range is looked up again,
 *    and such a block - clean - gets the new data too;
 *  - afterwards, clean blocks of the range that nobody else uses are
 *    dropped (wiped first, as every dropped block of a disk: forget_locked).
 * A range that isn't whole cache blocks of the disk (a partition not on a
 * 4 KiB boundary) goes through the cache instead, exactly as block_read /
 * block_write: part of a block can't go to a driver of 4 KiB sectors on
 * its own, and the cache's copy of the rest of the block would go stale.
 * Writes pass the same gates as block_write (read-only, the boot stick's
 * own space and its boot partitions) and set the disk's `unflushed`: the
 * next block_sync of the disk flushes the disk's own write cache. So the
 * crash safety is block_sync's, as before: nothing is promised before it
 * returns, and it returns after the flush.
 */

/* May [sector, sector + count) of `disk` be written through `dev`? The
 * gates of transfer (block_write): 0 or -EROFS. */
static int direct_write_allowed(struct block_device *dev, struct block_device *disk,
                                uint64_t sector, size_t count)
{
    if ((dev != disk && is_read_only(dev)) ||
        (is_read_only(disk) && !block_own_space(disk, sector, count)))
        return -EROFS;
    if (sector < disk->boot_end && !disk->table_write_open)
        return -EROFS;
    return 0;
}

/* Pin (users + 1) each cached block of [index, index + blocks) of `disk`
 * that is not among skip[0, skipped), into out[] in ascending order.
 * Returns how many. */
static size_t direct_pin(struct block_device *disk, uint64_t index, size_t blocks,
                         struct cache_block **out, struct cache_block *const *skip,
                         size_t skipped)
{
    size_t n = 0;
    mutex_lock(&cache_lock);
    for (size_t i = 0; i < blocks; i++) {
        struct cache_block *b = lookup(disk, index + i);
        bool seen = false;
        for (size_t j = 0; b != NULL && j < skipped; j++)
            seen = seen || skip[j] == b;
        if (b != NULL && !seen) {
            b->users++;
            out[n++] = b;
        }
    }
    mutex_unlock(&cache_lock);
    return n;
}

/* Give back pinned blocks (unlocked already); a clean one nobody else
 * uses is dropped. `written`: the disk got a write (unflushed). */
static void direct_unpin(struct block_device *disk, struct cache_block **pinned, size_t n,
                         bool written)
{
    bool wake = false;
    mutex_lock(&cache_lock);
    if (written)
        disk->unflushed = true;
    for (size_t i = 0; i < n; i++) {
        struct cache_block *b = pinned[i];
        KASSERT(b->users > 0);
        if (--b->users > 0 || b->dirty || b->failed) {
            wake = (b->users == 0 && room_made_locked()) || wake;
            continue;
        }
        list_remove(&b->lru_node);
        forget_locked(b);
        wake = room_made_locked() || wake;
    }
    mutex_unlock(&cache_lock);
    if (wake)
        room_wake();
}

/* One command: blocks [index, index + blocks) of `disk`, whole, between
 * the driver and `buffer` (see PAST THE CACHE). 0, -EIO or -EROFS (the
 * driver's own gate). */
static int direct_chunk(struct block_device *disk, uint64_t index, size_t blocks,
                        uint8_t *read_buffer, const uint8_t *write_buffer)
{
    struct cache_block *held[CLUSTER_BLOCKS], *late[CLUSTER_BLOCKS];
    KASSERT(blocks >= 1 && blocks <= CLUSTER_BLOCKS);
    size_t n = direct_pin(disk, index, blocks, held, NULL, 0);
    for (size_t i = 0; i < n; i++)
        mutex_lock(&held[i]->lock);
    uint64_t sectors = (blocks - 1) * SECTORS_PER_BLOCK +
                       sectors_in_block(disk, index + blocks - 1);
    int err = write_buffer != NULL
              ? driver_write(disk, index * SECTORS_PER_BLOCK, (size_t)sectors, write_buffer)
              : driver_read(disk, index * SECTORS_PER_BLOCK, (size_t)sectors, read_buffer);
    if (err < 0) {
        klog_warn("%s: %s error at sector %lu: %s", disk->name,
                  write_buffer != NULL ? "write" : "read", index * SECTORS_PER_BLOCK,
                  error_name(err));
        err = err == -EROFS ? -EROFS : -EIO;
    }
    for (size_t i = 0; i < n; i++) {
        struct cache_block *b = held[i];
        size_t at = (size_t)(b->index - index) * BLOCK_BYTES;
        size_t bytes = sectors_in_block(disk, b->index) * SECTOR_SIZE;
        if (write_buffer == NULL) {
            if (err == 0 && b->valid)
                memcpy(read_buffer + at, b->data, bytes);   /* never older */
        } else if (err == 0) {
            memcpy(b->data, write_buffer + at, bytes);
            b->valid = true;
            mutex_lock(&cache_lock);
            if (b->dirty && !b->failed)
                mark_clean_locked(b);   /* the disk holds what it holds */
            mutex_unlock(&cache_lock);
        } else if (!b->dirty) {
            b->valid = false;           /* the disk may hold part of the write */
        }
        mutex_unlock(&b->lock);
    }
    size_t m = 0;
    if (write_buffer != NULL && err == 0) {
        /* Cached meanwhile by someone else: maybe from before the write.
         * One at a time (no order to keep), each after its fill. */
        m = direct_pin(disk, index, blocks, late, held, n);
        for (size_t i = 0; i < m; i++) {
            struct cache_block *b = late[i];
            mutex_lock(&b->lock);
            if (b->valid && !b->dirty)
                memcpy(b->data, write_buffer + (size_t)(b->index - index) * BLOCK_BYTES,
                       sectors_in_block(disk, b->index) * SECTOR_SIZE);
            mutex_unlock(&b->lock);
        }
    }
    direct_unpin(disk, held, n, write_buffer != NULL && err == 0);
    direct_unpin(disk, late, m, false);
    return err;
}

/* Is [sector, sector + count) whole cache blocks of `disk`? */
static bool whole_blocks(const struct block_device *disk, uint64_t sector, size_t count)
{
    return sector % SECTORS_PER_BLOCK == 0 &&
           (count % SECTORS_PER_BLOCK == 0 || sector + count == disk->sectors);
}

static int direct(struct block_device *dev, uint64_t lba, size_t count, void *read_buffer,
                  const void *write_buffer)
{
    sched_assert_may_block();
    int err = check_range(dev, lba, count);
    if (err < 0 || count == 0)
        return err;
    struct block_device *disk = disk_of(dev);
    uint64_t sector = lba + (dev->parent ? dev->start : 0);
    if (!whole_blocks(disk, sector, count))
        return transfer(dev, lba, count, read_buffer, write_buffer);
    if (write_buffer != NULL) {
        err = direct_write_allowed(dev, disk, sector, count);
        if (err < 0)
            return err;
    }
    size_t done = 0;
    while (err == 0 && done < count) {
        size_t chunk = count - done;
        if (chunk > CLUSTER_BLOCKS * SECTORS_PER_BLOCK)
            chunk = CLUSTER_BLOCKS * SECTORS_PER_BLOCK;
        size_t blocks = (chunk + SECTORS_PER_BLOCK - 1) / SECTORS_PER_BLOCK;
        size_t at = done * SECTOR_SIZE;
        err = direct_chunk(disk, (sector + done) / SECTORS_PER_BLOCK, blocks,
                           read_buffer != NULL ? (uint8_t *)read_buffer + at : NULL,
                           write_buffer != NULL ? (const uint8_t *)write_buffer + at : NULL);
        if (err == 0)
            done += chunk;
    }
    if (write_buffer != NULL && done > 0)
        charge_write(done);             /* as block_write: what was handed over */
    return err;
}

int block_read_direct(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    return direct(dev, lba, count, buffer, NULL);
}

int block_write_direct(struct block_device *dev, uint64_t lba, size_t count,
                       const void *buffer)
{
    return direct(dev, lba, count, NULL, buffer);
}

/* ------------------------------------------ the boot stick's own space -- */

bool block_driver_may_write(const struct block_device *disk, uint64_t lba, size_t count)
{
    if (!__atomic_load_n(&disk->read_only, __ATOMIC_ACQUIRE))
        return true;
    /* Writes failed on it (kept or lost): no exception any more. */
    if (__atomic_load_n(&disk->write_failed, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&disk->lost_writes, __ATOMIC_RELAXED) != 0)
        return false;
    if (disk->parent != NULL || !disk->boot_gate || disk->bus != BLOCK_BUS_USB ||
        disk->boot_end == 0 || count == 0 ||
        lba >= disk->sectors || count > disk->sectors - lba)
        return false;
    if (disk->own_start != 0 && disk->own_start >= disk->boot_end && lba >= disk->own_start)
        return true;
    /* The main GPT, while ptable_write adds the partition (never sector 0). */
    return disk->own_table_end != 0 && lba >= 1 && lba + count <= disk->own_table_end;
}

/* No other registered whole disk is marked as the one Kovalen started
 * from (two sticks from one ISO, or a disk with a copy of it: K173). */
static bool only_boot_disk(const struct block_device *disk)
{
    bool only = true;
    mutex_lock(&devices_lock);
    list_for_each(node, &devices) {
        const struct block_device *d = list_entry(node, struct block_device, node);
        if (d != disk && d->parent == NULL && d->boot_end != 0)
            only = false;
    }
    mutex_unlock(&devices_lock);
    return only;
}

bool block_own_space(struct block_device *disk, uint64_t sector, uint64_t count)
{
    if (disk->parent != NULL || disk->own_start == 0 || sector < disk->own_start ||
        count == 0 || count > (uint64_t)SIZE_MAX ||
        !block_driver_may_write(disk, sector, (size_t)count))
        return false;
    return only_boot_disk(disk);
}

bool block_own_space_active(struct block_device *disk)
{
    return disk->parent == NULL && disk->read_only && disk->own_start != 0 &&
           disk->own_start < disk->sectors && block_own_space(disk, disk->own_start, 1);
}

bool block_writable(struct block_device *dev)
{
    struct block_device *disk = disk_of(dev);
    if (dev->read_only)
        return false;
    if (!disk->read_only)
        return true;
    return dev->parent != NULL && block_own_space(disk, dev->start, dev->sectors);
}

int block_write_own_table(struct block_device *disk, uint64_t lba, size_t count,
                          const void *buffer)
{
    sched_assert_may_block();
    if (disk->parent != NULL)
        return -EINVAL;
    int err = check_range(disk, lba, count);
    if (err < 0)
        return err;
    if (count == 0 || lba == 0 || !is_read_only(disk) || disk->own_table_end == 0 ||
        lba + count > disk->own_table_end || !block_driver_may_write(disk, lba, count) ||
        !only_boot_disk(disk))
        return -EROFS;
    /*
     * The cached blocks of these sectors are taken FIRST - each with a
     * user counted and its mutex held, in ascending order, read in if they
     * were not cached - and given back only after the write and the update
     * of their copies. Otherwise a block_sync running meanwhile could
     * write an older cached copy (a dirty block sharing sector 0) over
     * what was just written, and the cache would then hold the new data
     * as clean while the disk had the old. Taking them in index order, as
     * nothing else holds two block mutexes but with trylock (write_cluster),
     * cannot deadlock. The main GPT is at most 34 sectors (128 entries);
     * a larger window is refused.
     */
    uint64_t first = lba / SECTORS_PER_BLOCK, last = (lba + count - 1) / SECTORS_PER_BLOCK;
    struct cache_block *held[CLUSTER_BLOCKS];
    size_t n = 0;
    if (last - first + 1 > CLUSTER_BLOCKS)
        return -EINVAL;
    for (uint64_t index = first; index <= last; index++) {
        struct cache_block *b = get_block(disk, index, false, &err, NULL);
        if (b == NULL)
            break;
        held[n++] = b;
    }
    if (n == last - first + 1) {
        err = driver_write(disk, lba, count, buffer);
        if (err < 0)
            err = err == -EROFS ? -EROFS : -EIO;
        else if (disk->ops->flush != NULL && disk->ops->flush(disk) < 0)
            err = -EIO;
    }
    if (err == 0) {
        charge_write(count);
        /* The cached copies get the new data. They stay as they were:
         * clean, or dirty with other sectors' newer data - written later
         * with these sectors as they are now. */
        const uint8_t *in = buffer;
        for (size_t i = 0; i < n; i++) {
            struct cache_block *b = held[i];
            uint64_t from = b->index * SECTORS_PER_BLOCK, to = from + SECTORS_PER_BLOCK;
            if (from < lba)
                from = lba;
            if (to > lba + count)
                to = lba + count;
            memcpy(b->data + (from % SECTORS_PER_BLOCK) * SECTOR_SIZE,
                   in + (from - lba) * SECTOR_SIZE, (size_t)(to - from) * SECTOR_SIZE);
        }
    }
    for (size_t i = 0; i < n; i++)
        put_block(held[i], false);
    return err;
}

static struct block_device *find_locked(const char *name)
{
    list_for_each(node, &devices) {
        struct block_device *d = list_entry(node, struct block_device, node);
        if (strcmp(d->name, name) == 0)
            return d;
    }
    return NULL;
}

int block_register(struct block_device *dev)
{
    KASSERT(dev->parent != NULL || dev->ops != NULL);
    mutex_lock(&devices_lock);
    int result = 0;
    if (find_locked(dev->name) != NULL) {
        result = -EEXIST;
    } else {
        static uint64_t plugs;
        list_node_init(&dev->node);
        dev->plug = ++plugs;
        dev->last_place[0] = '\0';
        dev->users = 0;
        dev->refs = 0;
        dev->unregistered = false;
        if (dev->parent == NULL) {
            list_push_back(&devices, &dev->node);
        } else {
            /* After the disk and its other partitions. */
            struct list_node *position = &dev->parent->node;
            while (position->next != &devices &&
                   list_entry(position->next, struct block_device, node)->parent == dev->parent)
                position = position->next;
            list_insert_before(position->next, &dev->node);
        }
    }
    mutex_unlock(&devices_lock);
    if (result == 0)
        block_changed();
    return result;
}

/* Take a reference (devices_lock held). A partition's reference also
 * counts on its disk: the disk must outlive anyone using a partition. */
static void hold_locked(struct block_device *dev)
{
    dev->refs++;
    if (dev->parent != NULL)
        dev->parent->refs++;
}

struct block_device *block_get(const char *name)
{
    mutex_lock(&devices_lock);
    struct block_device *d = find_locked(name);
    if (d != NULL)
        hold_locked(d);
    mutex_unlock(&devices_lock);
    return d;
}

void block_hold(struct block_device *dev)
{
    mutex_lock(&devices_lock);
    KASSERT(dev->refs > 0);
    hold_locked(dev);
    mutex_unlock(&devices_lock);
}

void block_put(struct block_device *dev)
{
    if (dev == NULL)
        return;
    mutex_lock(&devices_lock);
    KASSERT(dev->refs > 0);
    dev->refs--;
    if (dev->parent != NULL) {
        KASSERT(dev->parent->refs > 0);
        dev->parent->refs--;
    }
    /* A partition removed while we held it: ours was the last reference.
     * (A whole disk belongs to its driver, which frees it once
     * block_unregister has seen the count reach zero.) */
    bool free_it = dev->parent != NULL && dev->unregistered && dev->refs == 0;
    mutex_unlock(&devices_lock);
    if (free_it)
        kfree(dev);
}

bool block_exists(const char *name)
{
    mutex_lock(&devices_lock);
    bool found = find_locked(name) != NULL;
    mutex_unlock(&devices_lock);
    return found;
}

size_t block_get_all(struct block_device **out, size_t max)
{
    size_t count = 0;
    mutex_lock(&devices_lock);
    list_for_each(node, &devices) {
        if (count == max)
            break;
        struct block_device *d = list_entry(node, struct block_device, node);
        hold_locked(d);
        out[count++] = d;
    }
    mutex_unlock(&devices_lock);
    return count;
}

void block_put_all(struct block_device **list, size_t count)
{
    for (size_t i = 0; i < count; i++)
        block_put(list[i]);
}

size_t block_io_snapshot(struct block_io_info *out, size_t max)
{
    size_t count = 0;
    mutex_lock(&devices_lock);
    list_for_each(node, &devices) {
        const struct block_device *d = list_entry(node, struct block_device, node);
        if (d->parent != NULL)
            continue;                   /* a partition: counted with its disk */
        if (count == max)
            break;
        struct block_io_info *info = &out[count++];
        memset(info, 0, sizeof *info);
        strlcpy(info->name, d->name, sizeof info->name);
        info->sectors = d->sectors;
        /* The counters change with atomic adds, under no lock: read each
         * as one aligned 64-bit load - at worst a moment old. */
        info->sectors_read = __atomic_load_n(&d->sectors_read, __ATOMIC_RELAXED);
        info->sectors_written = __atomic_load_n(&d->sectors_written, __ATOMIC_RELAXED);
        info->io_errors = __atomic_load_n(&d->io_errors, __ATOMIC_RELAXED);
        info->bus = d->bus;
        info->read_only = __atomic_load_n(&d->read_only, __ATOMIC_ACQUIRE);
        info->failed_blocks = __atomic_load_n(&d->failed_blocks, __ATOMIC_RELAXED);
    }
    mutex_unlock(&devices_lock);
    return count;
}

void block_get_user(struct block_device *dev)
{
    mutex_lock(&devices_lock);
    dev->users++;
    mutex_unlock(&devices_lock);
}

void block_put_user(struct block_device *dev)
{
    mutex_lock(&devices_lock);
    KASSERT(dev->users > 0);
    dev->users--;
    mutex_unlock(&devices_lock);
}

static bool in_use_locked(struct block_device *dev)
{
    struct block_device *disk = disk_of(dev);
    list_for_each(node, &devices) {
        struct block_device *d = list_entry(node, struct block_device, node);
        if (d->users > 0 && (d == dev || d == disk || (dev == disk && d->parent == disk)))
            return true;
    }
    return false;
}

bool block_in_use(struct block_device *dev)
{
    mutex_lock(&devices_lock);
    bool result = in_use_locked(dev);
    mutex_unlock(&devices_lock);
    return result;
}

/* Remove (and free) the partition devices of `disk`. devices_lock held. */
static int remove_partitions_locked(struct block_device *disk)
{
    list_for_each(node, &devices) {
        struct block_device *d = list_entry(node, struct block_device, node);
        if (d->parent == disk && d->users > 0)
            return -EBUSY;
    }
    bool removed = false;
    list_for_each_safe(node, &devices) {
        struct block_device *d = list_entry(node, struct block_device, node);
        if (d->parent == disk) {
            list_remove(&d->node);
            d->unregistered = true;
            if (d->refs == 0)
                kfree(d);               /* else the last block_put frees it */
            removed = true;
        }
    }
    if (removed)
        block_changed();
    return 0;
}

int block_remove_partitions(struct block_device *disk)
{
    mutex_lock(&devices_lock);
    int err = remove_partitions_locked(disk);
    mutex_unlock(&devices_lock);
    return err;
}

int block_unregister(struct block_device *dev)
{
    KASSERT(dev->parent == NULL);
    mutex_lock(&devices_lock);
    /* Claimed: the disk manager is changing it right now; the caller (a
     * USB stick's thread) tries again later, as for a disk in use. */
    int err = in_use_locked(dev) || dev->claimed ? -EBUSY : remove_partitions_locked(dev);
    if (err == 0) {
        list_remove(&dev->node);
        dev->unregistered = true;
    }
    mutex_unlock(&devices_lock);
    if (err < 0)
        return err;
    block_changed();
    /* Nobody can find it now; wait for those who already did (a listing
     * being printed, a disk job looking it up). References are held for
     * moments, so a short sleep between looks is enough. Reads they make
     * meanwhile may still fill the cache: it is emptied after. */
    sched_assert_may_block();
    bool told = false;
    for (uint32_t waited = 0;; waited += 10) {
        mutex_lock(&devices_lock);
        uint32_t refs = dev->refs;
        mutex_unlock(&devices_lock);
        if (refs == 0)
            break;
        if (waited >= 2000 && !told) {
            klog_warn("%s: removed; waiting for %u reference(s) to it to be given back",
                      dev->name, refs);
            told = true;
        }
        thread_sleep_ms(10);
    }
    discard_disk_blocks(dev);
    return 0;
}

void block_log_partitions(struct block_device *disk)
{
    struct block_device *devices[32];
    size_t count = block_get_all(devices, 32);
    for (size_t i = 0; i < count; i++) {
        struct block_device *d = devices[i];
        if (d->parent == disk)
            klog_detail("Partition %d: %s, %s, %lu MiB", d->partition_number, d->name,
                        d->partition_type[0] ? d->partition_type : "unknown type",
                        d->sectors / 2048);
    }
    block_put_all(devices, count);
}
