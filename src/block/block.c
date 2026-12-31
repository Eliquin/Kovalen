/*
 * block.c - the list of block devices, and the block cache. See block.h.
 *
 * CACHE DESIGN
 * The cache holds BLOCKS of 4 KiB (8 sectors) of a whole disk; block n
 * holds sectors 8n .. 8n+7. Each cached block has:
 *   - a place in a HASH TABLE (find "disk X, block n" quickly)
 *   - a place in the LRU list, the order in which blocks are considered
 *     for reuse when the cache is full (REUSING BLOCKS, below)
 *   - if dirty, a place in its DISK's dirty list (what a sync of that disk
 *     must write) - or, if its writes failed, in the FAILED list instead
 *   - a MUTEX: whoever uses the block's data holds it, so a block is
 *     never read from disk twice at once, or changed while being written.
 *   - `users`: how many threads are using or waiting for it. A block with
 *     users is never thrown out.
 *
 * No lock is held during disk I/O but the block's own mutex (and, for a
 * sync, its disk's sync lock). So a slow disk read of one block doesn't
 * stop other threads using other blocks.
 *
 * This is the same design as the "buffer cache" of the classic Unix
 * kernels (and of xv6, the teaching OS), with write-back added.
 *
 * THE LOCKS, AND THEIR ORDER (G5 round 2, K376, K379)
 * Until G5 one mutex, cache_lock, guarded everything and every read took
 * it twice: cached 4 KiB reads went from ~400k/s on one thread to ~170k/s
 * on four. Now a read that finds its block (a HIT) takes no global lock:
 * only its hash bucket's spinlock (twice, for a few instructions) and the
 * block's mutex. Outer to inner - a thread holding one of these takes only
 * ones further down the list:
 *   1. a disk's sync lock (block_device.cache_sync): one writeback pass
 *      of that disk at a time (block_sync, K379). Held while that disk's
 *      driver writes. A stacked disk's driver (crypt.c) may sync the disk
 *      under it (its header writes do); nothing under a disk ever syncs
 *      the disk above it - so the order is "stacked disk, then the disk
 *      under it", and it cannot loop.
 *   2. block mutexes (cache_block.lock): its data and `valid`. More than
 *      one is held only on ONE disk in ascending block order:
 *      write_cluster (with trylock) and block_write_own_table.
 *   3. a staging buffer's mutex (CLUSTERED I/O): only ever TRIED.
 *   4. devices_lock: the device list, references, users, claims. Taken
 *      with no block mutex held, except by block_sync's flush list and
 *      by a stacked disk's writeback (an upper block's mutex held, then
 *      crypt_write -> direct_write_allowed -> block_own_space). Nothing
 *      waits for a block mutex while holding it, so this cannot loop.
 *   5. cache_lock (a mutex): the LRU and failed lists, the disks' dirty
 *      lists, a block joining or leaving the hash table, every block's
 *      dirty / failed / write_failures, the counters below it, a disk's
 *      `unflushed` and cache_dirty_blocks, and the changes of
 *      failed_blocks, write_failed, write_failed_ro and write_retrying.
 *   6. a hash bucket's spinlock (struct hash_bucket): its chain, and the
 *      `users` of every block in it. A block's disk and index change only
 *      while it is in no bucket and nobody uses it (with cache_lock).
 *   7. room_lock (a spinlock, interrupts off): the hard cap's wait queue.
 * Lock-free: a block's `referenced` (a relaxed atomic hint), the hit and
 * miss counters (per processor, atomic adds), clustered_reads / _writes,
 * room_waiters / room_events / cap_waits (atomics, THE HARD CAP), a
 * disk's traffic counters (sectors_read, sectors_written, io_errors:
 * atomic adds, read by block_io_snapshot), the fields read with no lock
 * by drivers and by transfer (lost_writes, failed_blocks, write_failed,
 * read_only as this file changes it), the two hooks (release / acquire),
 * and read_ahead_next (relaxed: only a hint, see transfer).
 * `dirty` and `failed` change only with BOTH cache_lock and the block's
 * mutex held (or while nobody can reach the block), so either one is
 * enough to read them.
 *
 * REUSING BLOCKS ("CLOCK", K376)
 * A hit used to move its block to the head of the LRU list - a write to
 * shared memory under the global lock on every read. Now a hit only sets
 * the block's `referenced` flag (if not set already: no cache line is
 * dirtied by a block read again and again). The search for a block to
 * reuse walks from the tail: a referenced block gets a second chance
 * (flag cleared, moved to the head), the first one that is neither
 * referenced nor in use is taken. This is the "second chance" or CLOCK
 * approximation of LRU that most kernels use for their page caches (it
 * is how Linux's "referenced" bit works for pages, mm/swap.c and
 * mm/vmscan.c); each flag cleared was set by a hit, so the walk costs
 * O(1) per hit, amortized. A block read only once (read-ahead, a stream)
 * is never referenced: a stream does not push out what is used again.
 *
 * WHEN WRITES FAIL (block.h). A block that failed MAX_WRITE_FAILURES
 * times is moved from its disk's dirty list to the FAILED list and off
 * the LRU: no writeback finds it and it is never a victim, yet a lookup
 * still finds it (it stays in the hash table) so its newer data is what
 * is read. Its disk is read-only from then on, so nothing new is dirtied
 * there: the quarantine holds at most what was dirty when the disk failed
 * (plus, at most, one block per writer that was past transfer's check at
 * that moment) - bounded memory without a limit of its own. Failed blocks
 * are outside the cache's budget (max_blocks and the hard cap count the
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
 * Giving a block back takes no cache_lock any more, so the wake-up is a
 * handshake of atomics: a thread at the cap first counts itself in
 * room_waiters and notes room_events, THEN looks for a block once more;
 * whoever drops a block's users to 0 does so, then (after a full fence)
 * reads room_waiters and, if anyone waits, moves room_events and wakes the
 * queue. Either the looker sees the block free, or the giver sees the
 * waiter - never neither (the two fences order each side's write before
 * its read). ROOM_WAIT_MS is only a safety net.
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
#include "block/bootdisk.h"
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
    struct list_node     hash_node;      /* its bucket's chain            */
    struct list_node     lru_node;       /* unlinked while failed         */
    struct list_node     dirty_node;     /* its disk's dirty list, or failed_blocks */
    struct block_device *disk;
    uint64_t             index;          /* block number on the disk      */
    uint8_t             *data;           /* one page of RAM               */
    struct mutex         lock;
    uint32_t             users;          /* its hash bucket's lock        */
    bool                 valid;          /* data matches the disk (or newer) */
    bool                 dirty;          /* newer than the disk           */
    bool                 failed;         /* quarantined (WHEN WRITES FAIL) */
    bool                 referenced;     /* hit since the CLOCK last passed
                                          * (relaxed atomic; REUSING BLOCKS) */
    uint8_t              write_failures;
};

/* One chain of the hash table with its own lock (THE LOCKS, 6.). Each on
 * a cache line of its own: two processors reading blocks of different
 * buckets never touch the same line. */
struct hash_bucket {
    struct spinlock  lock;
    struct list_node chain;
} __attribute__((aligned(64)));

static struct mutex       cache_lock = MUTEX_INIT(cache_lock, "block cache");
static struct hash_bucket hash_table[HASH_BUCKETS];
static struct list_node   lru = LIST_INIT(lru);      /* head = most recent */
static struct list_node   failed_blocks = LIST_INIT(failed_blocks);
static uint64_t block_count, max_blocks, dirty_count, failed_count;
static uint64_t writebacks;
#define FLUSH_BATCH 32                  /* disks flushed by one block_sync */
static void hold_locked(struct block_device *dev);

/* Hits and misses, counted per processor (an atomic add to a line that
 * stays in that processor's cache), summed by block_cache_stats. A thread
 * moved to another processor between reading its index and adding still
 * adds to a valid slot: the sum is exact either way. */
static struct {
    uint64_t hits, misses;
} __attribute__((aligned(64))) cpu_counts[MAX_CPUS];

static void count_lookup(bool hit)
{
    uint32_t cpu = this_cpu_index() % MAX_CPUS;
    __atomic_add_fetch(hit ? &cpu_counts[cpu].hits : &cpu_counts[cpu].misses, 1,
                       __ATOMIC_RELAXED);
}

/* THE HARD CAP: threads waiting for room (see there for the handshake). */
static struct spinlock   room_lock = SPINLOCK_INIT("block cache room");
static struct wait_queue room = WAIT_QUEUE_INIT(room, "block cache room");
static uint64_t          room_events;       /* atomic */
static uint64_t          room_waiters;      /* atomic */
static uint64_t          cap_waits;         /* atomic */

/*
 * CLUSTERED I/O
 * The cache works in 4 KiB blocks, but one disk command per 4 KiB is slow:
 * every command is a round trip through the controller (and, under VMware
 * or on a real SATA disk, a fixed cost far larger than moving 4 KiB). So
 *  - READS of several missing consecutive blocks - a large request, or a
 *    file being read front to back - become ONE command (read-ahead);
 *  - WRITES of consecutive dirty blocks (the sync writes in disk order,
 *    so they are adjacent in the list) become one command too.
 * Both go through a STAGING buffer. One is only ever TRIED (trylock): a
 * thread that finds none free just does the ordinary block-at-a-time I/O,
 * so clustering can never make anyone wait or deadlock.
 * There are STAGING_PER_LEVEL buffers for each NESTING LEVEL (K377). An
 * encrypted volume's read-ahead holds a buffer while its driver reads the
 * disk under it (crypt_read -> block_read -> here, one level deeper):
 * with one buffer for everyone, that inner read always found it taken and
 * read the disk 4 KiB at a time - 256 commands a MiB instead of 16. The
 * inner read now takes a buffer of its own level, which an outer request
 * never holds. Deeper than STAGING_LEVELS (a volume on a volume) the
 * cache works block by block.
 */
#define STAGING_LEVELS      2
#define STAGING_PER_LEVEL   4
struct staging {
    struct mutex lock;
    uint8_t     *buffer;            /* CLUSTER_BLOCKS * BLOCK_BYTES, or NULL */
};
static struct staging staging[STAGING_LEVELS][STAGING_PER_LEVEL];
static uint64_t       clustered_reads, clustered_writes;   /* atomic */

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

static struct hash_bucket *bucket(const struct block_device *disk, uint64_t index)
{
    uint64_t h = ((uintptr_t)disk >> 4) * 0x9E3779B97F4A7C15ull ^ index * 0xBF58476D1CE4E5B9ull;
    return &hash_table[(h >> 32) % HASH_BUCKETS];
}

static bool is_read_only(const struct block_device *dev)
{
    return __atomic_load_n(&dev->read_only, __ATOMIC_ACQUIRE);
}

/* The disk's part of the cache (its dirty list and sync lock), set up the
 * first time the disk is used - by block_register, or by a block_read or
 * block_write before that (a disk made and formatted before it is
 * registered, so nothing mounts it half made) - and kept for the disk's
 * life: registering it again later keeps what is there. Drivers allocate
 * their disks zeroed, so `cache_ready` starts false. */
static void cache_part(struct block_device *disk)
{
    if (__atomic_load_n(&disk->cache_ready, __ATOMIC_ACQUIRE))
        return;
    mutex_lock(&cache_lock);
    if (!disk->cache_ready) {
        list_init(&disk->cache_dirty);
        disk->cache_dirty_blocks = 0;
        mutex_init(&disk->cache_sync, "block sync");
        __atomic_store_n(&disk->cache_ready, true, __ATOMIC_RELEASE);
    }
    mutex_unlock(&cache_lock);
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

static uint32_t nesting(void)
{
    struct thread *self = thread_current();
    return self != NULL ? self->block_nesting : 0;
}

static bool nested(void)
{
    return nesting() > 0;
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

/* A free staging buffer of this thread's nesting level, locked; NULL if
 * none (CLUSTERED I/O: the caller then works block by block). */
static struct staging *staging_try(void)
{
    uint32_t level = nesting();
    if (level >= STAGING_LEVELS)
        return NULL;
    for (int i = 0; i < STAGING_PER_LEVEL; i++) {
        struct staging *s = &staging[level][i];
        if (s->buffer != NULL && mutex_trylock(&s->lock))
            return s;
    }
    return NULL;
}

/* ------------------------------------------------------------ the room -- */

static void room_wake(void)
{
    uint64_t flags = spin_lock_irqsave(&room_lock);
    wait_queue_wake_all(&room);
    spin_unlock_irqrestore(&room_lock, flags);
}

/* A block was given back or freed, or the cap went up: if anyone waits at
 * the hard cap, say so. Called with no cache lock held. The fence orders
 * what made the room (a users count dropped, a block freed) before the
 * read of room_waiters - the giver's half of the handshake (THE HARD CAP). */
static void room_made(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&room_waiters, __ATOMIC_RELAXED) == 0)
        return;
    __atomic_add_fetch(&room_events, 1, __ATOMIC_RELEASE);
    room_wake();
}

/* At the hard cap: sleep until room_events moved from `seen` (noted
 * after counting in, before the last look), or ROOM_WAIT_MS passed. The
 * caller looks again either way. room_made moves it before taking
 * room_lock, and it is checked under room_lock: no wake-up is lost. */
static void sleep_for_room(uint64_t seen)
{
    uint64_t deadline = timer_deadline_ms(ROOM_WAIT_MS);
    uint64_t flags = spin_lock_irqsave(&room_lock);
    while (__atomic_load_n(&room_events, __ATOMIC_ACQUIRE) == seen &&
           wait_queue_wait(&room, &room_lock, deadline) == 0)
        ;
    spin_unlock_irqrestore(&room_lock, flags);
}

/* ------------------------------------------------------ users, buckets -- */

static struct cache_block *lookup_locked(struct hash_bucket *hb, const struct block_device *disk,
                                         uint64_t index)
{
    list_for_each(node, &hb->chain) {
        struct cache_block *b = list_entry(node, struct cache_block, hash_node);
        if (b->disk == disk && b->index == index)
            return b;
    }
    return NULL;
}

/* Block `index` of `disk` with a user counted, or NULL if it is not
 * cached. Only the bucket's lock: THE HIT PATH. */
static struct cache_block *find_and_use(struct block_device *disk, uint64_t index)
{
    struct hash_bucket *hb = bucket(disk, index);
    spin_lock(&hb->lock);
    struct cache_block *b = lookup_locked(hb, disk, index);
    if (b != NULL)
        b->users++;
    spin_unlock(&hb->lock);
    return b;
}

/* Is it cached? A hint (it may come or go the moment after). */
static bool is_cached(struct block_device *disk, uint64_t index)
{
    struct hash_bucket *hb = bucket(disk, index);
    spin_lock(&hb->lock);
    bool found = lookup_locked(hb, disk, index) != NULL;
    spin_unlock(&hb->lock);
    return found;
}

/* Count a user of `b`, found on a list (cache_lock held: it can't leave
 * the hash table meanwhile, so its bucket is the one of its disk and
 * index). */
static void use_locked(struct cache_block *b)
{
    struct hash_bucket *hb = bucket(b->disk, b->index);
    spin_lock(&hb->lock);
    b->users++;
    spin_unlock(&hb->lock);
}

/* Give a user back. The block may be reused or freed by someone else the
 * moment its count reaches 0, so it is not touched after that - and its
 * mutex must already be unlocked (unlocking it later would write to a
 * block that may be freed). */
static void unuse(struct cache_block *b)
{
    struct hash_bucket *hb = bucket(b->disk, b->index);
    spin_lock(&hb->lock);
    KASSERT(b->users > 0);
    bool last = --b->users == 0;
    spin_unlock(&hb->lock);
    if (last)
        room_made();
}

/* Take `b` out of the hash table if nobody uses it (cache_lock held): from
 * then on nobody can find it. False (nothing changed) if it has users. */
static bool unhash_if_unused_locked(struct cache_block *b)
{
    struct hash_bucket *hb = bucket(b->disk, b->index);
    spin_lock(&hb->lock);
    bool unused = b->users == 0;
    if (unused)
        list_remove(&b->hash_node);
    spin_unlock(&hb->lock);
    return unused;
}

/* --------------------------------------------------- talking to drivers -- */

/* Blocks on a disk (the last may be partial). */
static uint64_t blocks_of(const struct block_device *disk)
{
    return disk->sectors / SECTORS_PER_BLOCK + (disk->sectors % SECTORS_PER_BLOCK != 0);
}

/* How many sectors of block `index` exist (the last block of a disk can be
 * shorter than 8). `index` must lie on the disk: a block past its end
 * would make the subtraction wrap into a huge count. */
static size_t sectors_in_block(struct block_device *disk, uint64_t index)
{
    KASSERT(index < blocks_of(disk));
    uint64_t left = disk->sectors - index * SECTORS_PER_BLOCK;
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

/* Newly dirty block `b` (its lock and cache_lock held) joins its disk's
 * dirty list. */
static void mark_dirty_locked(struct cache_block *b)
{
    KASSERT(!b->dirty && !b->failed);
    b->dirty = true;
    list_push_back(&b->disk->cache_dirty, &b->dirty_node);
    b->disk->cache_dirty_blocks++;
    dirty_count++;
}

/* A written block is clean (cache_lock and its lock held; it was on a
 * list). */
static void mark_clean_locked(struct cache_block *b)
{
    KASSERT(b->dirty);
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
        KASSERT(dirty_count > 0 && b->disk->cache_dirty_blocks > 0);
        dirty_count--;
        b->disk->cache_dirty_blocks--;
    }
    b->disk->unflushed = true;
    /* After the write reached the driver, under cache_lock: read_cluster
     * compares it (its copy is older than this write). */
    __atomic_store_n(&b->disk->cache_written, b->disk->cache_written + 1, __ATOMIC_RELEASE);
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

/* Quarantine dirty block `b` (cache_lock and its lock held; see WHEN
 * WRITES FAIL). */
static bool quarantine_locked(struct cache_block *b)
{
    KASSERT(b->dirty && !b->failed);
    struct block_device *disk = b->disk;
    list_remove(&b->dirty_node);
    KASSERT(dirty_count > 0 && disk->cache_dirty_blocks > 0);
    dirty_count--;
    disk->cache_dirty_blocks--;
    list_push_back(&failed_blocks, &b->dirty_node);
    list_remove(&b->lru_node);              /* never a victim */
    b->failed = true;
    failed_count++;
    __atomic_store_n(&disk->failed_blocks, disk->failed_blocks + 1, __ATOMIC_RELAXED);
    bool first = hold_read_only_locked(disk, FAILED_REASON);
    /* What bounds the quarantine: nothing new is dirtied on this disk. */
    KASSERT(disk->read_only && disk->write_failed);
    /* Failed blocks are outside the hard cap's count: a thread waiting at
     * the cap may go on now (room_lock nests inside cache_lock). */
    room_made();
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

/* A new block, counted (cache_lock held), or NULL without memory. */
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

/* Free a block that is on no list and in no bucket (cache_lock held). */
static void free_block(struct cache_block *b)
{
    KASSERT(b->users == 0 && !list_node_linked(&b->hash_node) &&
            !list_node_linked(&b->lru_node) && !list_node_linked(&b->dirty_node));
    pmm_free_page((phys_addr_t)((uintptr_t)b->data - (uintptr_t)phys_to_virt(0)));
    kfree(b);
    block_count--;
}

/*
 * A block to reuse for one of `disk` (cache_lock held): REUSING BLOCKS.
 * Returned with its bucket's lock HELD (*held) and no users, so nobody can
 * find and use it before the caller has moved it; NULL if every block is
 * in use. Each block is looked at at most twice (once more after its
 * second chance); the bound on the walk only guards that.
 * Not a dirty block of an encrypted volume for a plain disk's room: that
 * disk may be the one under the volume, asked from inside the volume's
 * own write (crypt_write -> block_write -> here), and writing it back
 * would enter that write again.
 */
static struct cache_block *pick_victim_locked(struct block_device *disk,
                                              struct hash_bucket **held)
{
    uint64_t budget = 2 * (block_count - failed_count) + 2;
    struct list_node *n = lru.prev;
    while (n != &lru && budget-- > 0) {
        struct cache_block *c = list_entry(n, struct cache_block, lru_node);
        struct list_node *previous = n->prev;
        if (c->dirty && c->disk->stacked && !disk->stacked) {
            n = previous;
            continue;
        }
        /* Nor a dirty block of a disk that is away for a moment (K710):
         * its write would wait for the disk to come back, holding up
         * whoever needs the room - most likely for another disk. */
        if (c->dirty && block_waiting(c->disk)) {
            n = previous;
            continue;
        }
        if (__atomic_load_n(&c->referenced, __ATOMIC_RELAXED)) {
            __atomic_store_n(&c->referenced, false, __ATOMIC_RELAXED);
            list_remove(&c->lru_node);          /* a second chance */
            list_push_front(&lru, &c->lru_node);
            n = previous;
            continue;
        }
        struct hash_bucket *hb = bucket(c->disk, c->index);
        spin_lock(&hb->lock);
        if (c->users == 0) {
            *held = hb;
            return c;
        }
        spin_unlock(&hb->lock);
        n = previous;
    }
    return NULL;
}

/*
 * Get block `index` of `disk`, locked, with users counted. With
 * `will_overwrite` the caller replaces all its data, so it isn't read from
 * disk first. Returns NULL with *error set on failure.
 * `staged` (read_cluster only, with will_overwrite): the caller holds the
 * block's data as the disk had it when disk->cache_written was *staged.
 * A block that has to be filled is then filled (*filled) only if no
 * writeback of the disk finished since - otherwise it is returned still
 * invalid, for the next user to read from the disk (see read_cluster).
 */
static struct cache_block *get_block(struct block_device *disk, uint64_t index,
                                     bool will_overwrite, int *error, bool *filled,
                                     const uint64_t *staged)
{
    struct cache_block *b;
    bool missed = false, waiting = false, counted_wait = false;
    uint64_t seen = 0;
    if (filled != NULL)
        *filled = false;
    cache_part(disk);
    for (;;) {
        /* At the cap: noted before the look that may find nothing (THE
         * HARD CAP, the waiter's half of the handshake). */
        if (waiting)
            seen = __atomic_load_n(&room_events, __ATOMIC_ACQUIRE);
        b = find_and_use(disk, index);
        if (b != NULL)
            break;

        mutex_lock(&cache_lock);
        /* Again, now under cache_lock: blocks join and leave the hash
         * table only under it, so a miss now stays one until we let go. */
        b = find_and_use(disk, index);
        if (b != NULL) {
            mutex_unlock(&cache_lock);
            break;                      /* someone else just brought it in */
        }
        if (!missed)
            count_lookup(false);
        missed = true;

        /* Not cached: take a new block, or reuse one nobody is using.
         * Failed blocks are not in the budget (and not on the LRU list). */
        uint64_t live = block_count - failed_count;
        struct hash_bucket *victim_bucket = NULL;
        struct cache_block *victim = NULL;
        if (live < max_blocks)
            victim = new_block();
        if (victim == NULL)
            victim = pick_victim_locked(disk, &victim_bucket);
        if (victim == NULL) {
            /* All in use: grow past max_blocks, up to THE HARD CAP - past
             * it wait, unless asked from inside a stacked disk's driver. */
            if (live >= 2 * max_blocks && !nested()) {
                mutex_unlock(&cache_lock);
                if (!waiting) {
                    /* Count in, then look once more before sleeping. */
                    __atomic_add_fetch(&room_waiters, 1, __ATOMIC_SEQ_CST);
                    waiting = true;
                } else {
                    if (!counted_wait)
                        __atomic_add_fetch(&cap_waits, 1, __ATOMIC_RELAXED);
                    counted_wait = true;
                    sleep_for_room(seen);
                }
                continue;
            }
            victim = new_block();
            if (victim == NULL) {
                mutex_unlock(&cache_lock);
                if (waiting)
                    __atomic_sub_fetch(&room_waiters, 1, __ATOMIC_RELAXED);
                *error = -ENOMEM;
                return NULL;
            }
        }

        /* A dirty victim must reach the disk before its page is reused.
         * Write it (without the cache lock), then start over: the world
         * may have changed meanwhile. A write that fails leaves it dirty;
         * after MAX_WRITE_FAILURES it is quarantined, off the LRU list,
         * so this loop moves on to another victim - it never spins on
         * one that can't be written. */
        if (victim->dirty) {
            KASSERT(victim_bucket != NULL);
            victim->users++;
            spin_unlock(&victim_bucket->lock);
            mutex_unlock(&cache_lock);
            mutex_lock(&victim->lock);
            if (victim->dirty && !victim->failed)
                write_to_disk(victim);
            mutex_unlock(&victim->lock);
            unuse(victim);
            continue;
        }

        /* Reuse it for the new block: out of its old bucket (still
         * locked since the pick: nobody found it meanwhile), into the new
         * one with ourselves as its user. */
        if (victim_bucket != NULL) {
            list_remove(&victim->hash_node);
            spin_unlock(&victim_bucket->lock);
            list_remove(&victim->lru_node);
        }
        victim->disk = disk;
        victim->index = index;
        victim->valid = false;
        __atomic_store_n(&victim->referenced, false, __ATOMIC_RELAXED);
        struct hash_bucket *hb = bucket(disk, index);
        spin_lock(&hb->lock);
        victim->users = 1;
        list_push_back(&hb->chain, &victim->hash_node);
        spin_unlock(&hb->lock);
        list_push_front(&lru, &victim->lru_node);
        mutex_unlock(&cache_lock);
        b = victim;
        break;
    }
    if (waiting)
        __atomic_sub_fetch(&room_waiters, 1, __ATOMIC_RELAXED);
    /* Found without a miss (one made new is not): a hit. REUSING BLOCKS:
     * the flag is written only when it changes. */
    if (!missed) {
        count_lookup(true);
        if (!__atomic_load_n(&b->referenced, __ATOMIC_RELAXED))
            __atomic_store_n(&b->referenced, true, __ATOMIC_RELAXED);
    }

    /* We are a user; now get exclusive access. Whoever is first to lock a
     * new block fills it. */
    mutex_lock(&b->lock);
    /* Under its lock an invalid block cannot be written back (it is not
     * dirty), and every writeback that came before - of it, before it was
     * thrown out, or of any other block - is counted already: the locks
     * order them before this load. */
    if (!b->valid && staged != NULL &&
        __atomic_load_n(&disk->cache_written, __ATOMIC_ACQUIRE) != *staged)
        return b;                       /* the staged copy may be stale */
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

/* Done with `b` (its lock held, a user counted). No cache_lock unless it
 * became dirty just now (REUSING BLOCKS: a hit was already marked). */
static void put_block(struct cache_block *b, bool made_dirty)
{
    /* `dirty` is stable while we hold its lock (THE LOCKS). A failed
     * block is dirty already: it stays on the failed list. */
    if (made_dirty && !b->dirty) {
        mutex_lock(&cache_lock);
        mark_dirty_locked(b);
        mutex_unlock(&cache_lock);
    }
    mutex_unlock(&b->lock);
    unuse(b);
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
 * (no staging buffer free, out of memory, a read error) it does nothing,
 * and the caller's ordinary path reads - and reports errors for - the
 * block.
 */
static void read_cluster(struct block_device *disk, uint64_t index, uint64_t want)
{
    uint64_t disk_blocks = blocks_of(disk);
    if (index >= disk_blocks)
        return;
    if (want > CLUSTER_BLOCKS)
        want = CLUSTER_BLOCKS;
    if (want > disk_blocks - index)
        want = disk_blocks - index;
    if (want < 2)
        return;

    /* How many of them are missing, in a row? (A hint: rechecked below,
     * block by block.) */
    uint64_t run = 0;
    while (run < want && !is_cached(disk, index + run))
        run++;
    if (run < 2)
        return;
    struct staging *s = staging_try();
    if (s == NULL)
        return;

    /* What the disk holds can change while we read it: a block that is
     * not cached now may be cached, written, written back and thrown out
     * again before we put our copy in (another thread writing the blocks
     * next to its own, read ahead of by this one). Our copy of it is then
     * older than the disk. So the disk's writeback count is noted BEFORE
     * the read, and a block is filled from our copy only while it is
     * unchanged (get_block, `staged`). Any writeback of the disk counts,
     * not only of these blocks: rarely a wasted read-ahead, never stale
     * data. (Found by block_cache_smp_stress_with_failing_writes; the
     * single-lock cache had the same window.) */
    uint64_t written = __atomic_load_n(&disk->cache_written, __ATOMIC_ACQUIRE);
    uint64_t sectors = (run - 1) * SECTORS_PER_BLOCK + sectors_in_block(disk, index + run - 1);
    int err = driver_read(disk, index * SECTORS_PER_BLOCK, (size_t)sectors, s->buffer);
    if (err == 0) {
        __atomic_add_fetch(&clustered_reads, 1, __ATOMIC_RELAXED);
        for (uint64_t i = 0; i < run; i++) {
            bool filled;
            int ignored;
            /* will_overwrite: a block that appears new is not read from
             * disk - we have its data. One that was cached meanwhile (by
             * another thread, possibly with newer, dirty data) is left
             * exactly as it is. */
            struct cache_block *b = get_block(disk, index + i, true, &ignored, &filled,
                                                 &written);
            if (b == NULL)
                break;
            if (filled)
                memcpy(b->data, s->buffer + i * BLOCK_BYTES,
                       sectors_in_block(disk, index + i) * SECTOR_SIZE);
            bool stale = !b->valid;     /* refused: the disk changed */
            put_block(b, false);
            if (stale)
                break;
        }
    }
    mutex_unlock(&s->lock);
}

/* The one loop behind block_read and block_write: walk the range block by
 * block (the first and last may be partial). */
/* Reads that went around the cache for FILE_FROM_MEDIA (K4): the tests
 * see that the path was taken. */
static uint64_t media_reads;

uint64_t block_media_reads(void)
{
    return __atomic_load_n(&media_reads, __ATOMIC_RELAXED);
}

bool block_reading_from_media(void)
{
    struct thread *self = thread_current();
    return self != NULL && self->reads_from_media > 0;
}

int block_read_file_data(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    struct thread *self = thread_current();
    if (self == NULL || self->reads_from_media == 0)
        return block_read(dev, lba, count, buffer);
    int err = check_range(dev, lba, count);
    if (err < 0 || count == 0)
        return err;
    struct block_device *disk = disk_of(dev);
    uint64_t base = dev->parent ? dev->start : 0;
    if (base > disk->sectors || lba > disk->sectors - base || count > disk->sectors - base - lba)
        return -EINVAL;
    __atomic_add_fetch(&media_reads, 1, __ATOMIC_RELAXED);
    return block_read_device(disk, base + lba, count, buffer);
}

static int transfer(struct block_device *dev, uint64_t lba, size_t count,
                    void *read_buffer, const void *write_buffer)
{
    sched_assert_may_block();
    int err = check_range(dev, lba, count);
    if (err < 0)
        return err;
    struct block_device *disk = disk_of(dev);
    /* A partition lies inside its disk (partition.c checks the table):
     * still, never trust a sum that could wrap. */
    uint64_t base = dev->parent ? dev->start : 0;
    if (count > 0 && (base > disk->sectors || lba > disk->sectors - base ||
                      count > disk->sectors - base - lba))
        return -EINVAL;
    uint64_t sector = lba + base;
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
    if (count == 0)
        return 0;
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

        struct cache_block *b = get_block(disk, index, whole, &err, NULL, NULL);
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
    if (write_buffer != NULL)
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
 * there is no dirty neighbour, a neighbour is busy, no staging buffer is
 * free, or the write failed; the caller then writes `first` alone, which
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
    struct staging *s = staging_try();
    if (s == NULL)
        return false;

    /* Collect: each must be cached, dirty (not failed), and lockable right
     * now. `dirty` and `failed` are read under the block's lock (THE
     * LOCKS). The last block of the disk ends the run by itself: no block
     * after it is ever cached. */
    while (count < CLUSTER_BLOCKS) {
        struct cache_block *next = find_and_use(disk, first->index + count);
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
            memcpy(s->buffer + i * BLOCK_BYTES, run[i]->data, BLOCK_BYTES);
        uint64_t sectors = (count - 1) * SECTORS_PER_BLOCK +
                           sectors_in_block(disk, first->index + count - 1);
        written = driver_write(disk, first->index * SECTORS_PER_BLOCK, (size_t)sectors,
                               s->buffer) == 0;
        if (written) {
            __atomic_add_fetch(&clustered_writes, 1, __ATOMIC_RELAXED);
            mutex_lock(&cache_lock);
            for (size_t i = 0; i < count; i++)
                mark_clean_locked(run[i]);
            mutex_unlock(&cache_lock);
        }
        /* On failure the blocks stay dirty; the caller retries one at a
         * time, which pins the error to the block that has it. */
    }

    /* Release the neighbours (not `first`: the caller holds it). */
    for (size_t i = 1; i < count; i++) {
        mutex_unlock(&run[i]->lock);
        unuse(run[i]);
    }
    mutex_unlock(&s->lock);
    return written;
}

/*
 * Sort `disk`'s dirty list into block order (cache_lock held). A bottom-up
 * merge sort on the `next` links - O(n log n), no extra memory, stable -
 * after which the `prev` links are rebuilt.
 *
 * WHY THE ORDER MATTERS
 *  - Speed: sequential writes are what disks (and SSD controllers, and
 *    VMware's virtual disks) are fastest at; random order costs a seek or
 *    a read-modify-write per block. Adjacent blocks next to each other in
 *    the list are what write_cluster joins into one command.
 *  - Safety: a FAT volume keeps its allocation table BEFORE the data area.
 *    Writing in ascending order puts the FAT sectors that make a new
 *    cluster chain valid on disk before the directory entry that points at
 *    them, so a power cut in the middle leaves at worst a lost cluster
 *    (harmless, reclaimed by a check) instead of an entry pointing into
 *    free space (data corruption).
 */
static void sort_dirty_list(struct block_device *disk)
{
    struct list_node *head = &disk->cache_dirty;
    if (disk->cache_dirty_blocks < 2)
        return;
    /* Unlink into a NULL-terminated singly linked chain. */
    struct list_node *chain = head->next;
    head->prev->next = NULL;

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
                           list_entry(q, struct cache_block, dirty_node)->index >=
                           list_entry(p, struct cache_block, dirty_node)->index) {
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
    struct list_node *prev = head;
    for (struct list_node *n = chain; n != NULL; n = n->next) {
        n->prev = prev;
        prev->next = n;
        prev = n;
    }
    prev->next = head;
    head->prev = prev;
}

/*
 * One writeback pass over `disk`'s dirty blocks (a whole disk the caller
 * holds a reference to, or is the driver of). One pass per disk at a time
 * (its sync lock, K379): two syncs at once - the flusher and a file's
 * fsync - used to take turns block by block, each finding the next block
 * locked by the other, and clustering fell apart (a crypt pass went from
 * 128 commands to 1216). Now the second waits for the first and then
 * writes whatever is left or new, in clustered runs again. Different
 * disks still sync at the same time. 0 or -EIO.
 */
static int write_back_disk(struct block_device *disk)
{
    cache_part(disk);
    int result = 0;
    mutex_lock(&disk->cache_sync);

    /* In block order (see sort_dirty_list). Blocks dirtied while we work
     * join at the back, and ones that fail are moved there: the bulk of
     * the work still goes out sorted. */
    mutex_lock(&cache_lock);
    sort_dirty_list(disk);
    mutex_unlock(&cache_lock);

    /* Each round takes the first dirty block; a block that fails is moved
     * to the back (or, failing for good, to the failed list: WHEN WRITES
     * FAIL). */
    uint64_t attempts = 0;
    for (;;) {
        mutex_lock(&cache_lock);
        /* (The bound: each block is tried at most MAX_WRITE_FAILURES
         * times before it is kept aside; it only guards against a writer
         * dirtying blocks as fast as we write them.) */
        if (list_empty(&disk->cache_dirty) ||
            attempts > (disk->cache_dirty_blocks + block_count) * MAX_WRITE_FAILURES) {
            mutex_unlock(&cache_lock);
            break;
        }
        struct cache_block *b = list_entry(disk->cache_dirty.next, struct cache_block,
                                           dirty_node);
        attempts++;
        use_locked(b);
        mutex_unlock(&cache_lock);

        mutex_lock(&b->lock);
        /* (A writeback making room may have written it, or given up on
         * it, while we waited for its lock.) */
        bool pending = b->dirty && !b->failed;
        if (pending && write_cluster(b)) {
            /* Written together with the dirty blocks that follow it. */
        } else if (pending && write_to_disk(b) < 0) {
            result = -EIO;
            mutex_lock(&cache_lock);
            if (b->dirty && !b->failed) {   /* retry later: to the back */
                list_remove(&b->dirty_node);
                list_push_back(&disk->cache_dirty, &b->dirty_node);
            }
            mutex_unlock(&cache_lock);
        }
        mutex_unlock(&b->lock);
        unuse(b);
    }
    mutex_unlock(&disk->cache_sync);
    return result;
}

/* Shutting down (block_set_shutting_down): atomic. */
static bool shutting_down;

void block_set_shutting_down(bool stopping)
{
    __atomic_store_n(&shutting_down, stopping, __ATOMIC_RELEASE);
}

bool block_shutting_down(void)
{
    return __atomic_load_n(&shutting_down, __ATOMIC_ACQUIRE);
}

bool block_waiting(const struct block_device *dev)
{
    /* Down the stack: an encrypted volume on a partition of the disk that
     * is away (a few levels at most; the bound only guards the walk). */
    for (int depth = 0; dev != NULL && depth < 8; depth++) {
        const struct block_device *disk = dev->parent ? dev->parent : dev;
        if (__atomic_load_n(&disk->reattaching, __ATOMIC_ACQUIRE))
            return true;
        dev = disk->below;
    }
    return false;
}

struct block_device *block_physical_disk(struct block_device *dev)
{
    /* The same walk as block_waiting's (a few levels at most; the bound
     * only guards against a cycle a bug would make). */
    struct block_device *disk = NULL;
    for (int depth = 0; dev != NULL && depth < 8; depth++) {
        disk = dev->parent != NULL ? dev->parent : dev;
        dev = disk->below;
    }
    KASSERT(dev == NULL);
    return disk;
}

/* block_sync, or with `background` (block_sync_background) the same but
 * passing by the disks that are away (block_waiting). */
static int sync_disks(struct block_device *dev, bool background)
{
    sched_assert_may_block();
    struct block_device *disk = dev ? disk_of(dev) : NULL;
    int result = 0;

    if (disk != NULL) {
        result = write_back_disk(disk);
        /* Checked here as well as in the flush list below: a disk that
         * was unplugged while this sync waited for another writeback pass
         * (K710's test found it) is off the list already, its kept blocks
         * dropped - and the sync must still say that they never made it. */
        mutex_lock(&cache_lock);
        if (disk->lost_writes > 0 || disk->failed_blocks > 0)
            result = -EIO;
        mutex_unlock(&cache_lock);
    } else {
        /* Every registered whole disk in turn, each held by a reference
         * while its pass runs (it may be unplugged meanwhile: its writes
         * then fail, and unregistering waits for the reference). Whole
         * disks are in the list in the order of their `plug` numbers, so
         * "the first one after the last done" walks it without holding
         * the list's lock during the writes. A disk unregistered already
         * is skipped: its cached blocks are being thrown away. */
        uint64_t after = 0;
        for (;;) {
            struct block_device *d = NULL;
            mutex_lock(&devices_lock);
            list_for_each(node, &devices) {
                struct block_device *c = list_entry(node, struct block_device, node);
                if (c->parent == NULL && c->plug > after) {
                    d = c;
                    break;
                }
            }
            if (d != NULL)
                hold_locked(d);
            mutex_unlock(&devices_lock);
            if (d == NULL)
                break;
            after = d->plug;
            if (!(background && block_waiting(d)) && write_back_disk(d) < 0)
                result = -EIO;
            block_put(d);
        }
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
     * unwritten or lost data (WHEN WRITES FAIL) - its data is there.
     * FLUSH GENERATIONS: `unflushed` is cleared when a flush is decided
     * on, before it is sent - so a sync that finds it clear while that
     * flush is still on its way (a USB disk away for a moment holds it
     * for up to ~38 s, K710) must not return 0 at once: it waits for the
     * newest flush started (flush_started) to end, and takes its result
     * (flush_ok: the newest that worked - one started later covers it
     * too). Writes it relies on were all done before that flush's
     * decision, or they would have set `unflushed` again. */
    struct block_device *to_flush[FLUSH_BATCH];
    uint64_t gens[FLUSH_BATCH];
    bool sends[FLUSH_BATCH];
    size_t flushes = 0;
    mutex_lock(&devices_lock);
    list_for_each(node, &devices) {
        struct block_device *d = list_entry(node, struct block_device, node);
        if (d->parent != NULL || (disk != NULL && d != disk) ||
            (background && block_waiting(d)))
            continue;                   /* (away: flushed when it is back) */
        mutex_lock(&cache_lock);
        if (d->lost_writes > 0 || d->failed_blocks > 0)
            result = -EIO;              /* WHEN WRITES FAIL */
        bool room = d->ops->flush != NULL && flushes < FLUSH_BATCH;
        bool needed = room && (d->unflushed || d->stacked);
        bool pending = room && !needed && d->flush_started > d->flush_done;
        uint64_t gen = 0;
        if (needed) {
            d->unflushed = false;       /* writes from now on need another */
            gen = ++d->flush_started;
        } else if (pending) {
            gen = d->flush_started;     /* on its way: wait for it */
        }
        mutex_unlock(&cache_lock);      /* (a full batch: the next sync) */
        if (needed || pending) {
            hold_locked(d);
            to_flush[flushes] = d;
            gens[flushes] = gen;
            sends[flushes] = needed;
            flushes++;
        }
    }
    mutex_unlock(&devices_lock);
    for (size_t i = 0; i < flushes; i++) {
        struct block_device *d = to_flush[i];
        uint64_t gen = gens[i];
        if (sends[i]) {
            int err = d->ops->flush(d);
            mutex_lock(&cache_lock);
            if (gen > d->flush_done)
                d->flush_done = gen;
            if (err < 0)
                d->unflushed = true;    /* try again next time */
            else if (gen > d->flush_ok)
                d->flush_ok = gen;
            mutex_unlock(&cache_lock);
        }
        /* Ours, or the one on its way: wait until it (or a later one)
         * ended. Flushes of one disk are few and short; a USB disk that
         * is away is the long case, bounded by its driver's time-out. */
        mutex_lock(&cache_lock);
        while (d->flush_done < gen) {
            mutex_unlock(&cache_lock);
            thread_sleep_ms(1);
            mutex_lock(&cache_lock);
        }
        if (d->flush_ok < gen)
            result = -EIO;
        /* Looked at again after the flush: data found lost while it was
         * on its way (block_mark_lost, a USB disk back from a drop). */
        if (d->lost_writes > 0 || d->failed_blocks > 0)
            result = -EIO;
        mutex_unlock(&cache_lock);
        block_put(d);
    }
    return result;
}

int block_sync(struct block_device *dev)
{
    return sync_disks(dev, false);
}

void block_mark_lost(struct block_device *dev, uint64_t blocks)
{
    struct block_device *disk = disk_of(dev);
    cache_part(disk);
    mutex_lock(&cache_lock);
    __atomic_store_n(&disk->lost_writes, disk->lost_writes + (blocks > 0 ? blocks : 1),
                     __ATOMIC_RELAXED);
    hold_read_only_locked(disk, LOST_REASON);
    if (disk->write_failed_ro && disk->failed_blocks == 0)
        strlcpy(disk->read_only_reason, LOST_REASON, sizeof disk->read_only_reason);
    mutex_unlock(&cache_lock);
    block_changed();
}

int block_sync_background(void)
{
    return sync_disks(NULL, true);
}

size_t block_unwritten_disks(char *out, size_t size)
{
    sched_assert_may_block();
    size_t count = 0, used = 0;
    bool cut = false;
    if (size > 0)
        out[0] = '\0';
    mutex_lock(&devices_lock);
    list_for_each(node, &devices) {
        struct block_device *d = list_entry(node, struct block_device, node);
        if (d->parent != NULL ||
            (__atomic_load_n(&d->failed_blocks, __ATOMIC_RELAXED) == 0 &&
             __atomic_load_n(&d->lost_writes, __ATOMIC_RELAXED) == 0))
            continue;
        count++;
        size_t n = strlen(d->name) + (used > 0 ? 1 : 0);
        if (!cut && size > 4 && used + n + 4 < size) {     /* room for " ..." */
            if (used > 0)
                out[used++] = ' ';
            strlcpy(out + used, d->name, size - used);
            used += strlen(d->name);
        } else if (!cut && size > 4) {
            strlcpy(out + used, used > 0 ? " ..." : "...", size - used);
            cut = true;
        }
    }
    mutex_unlock(&devices_lock);
    return count;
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

/*
 * THE FLUSHER HANDS ITS ROUNDS ON (K1142). The flusher passes by a disk
 * that is away (block_waiting) - but a disk can drop in the MIDDLE of
 * the flusher's write to it (a stick pulled while it is written, a
 * controller reset): that write then waits for the disk to come back,
 * up to the reattach time (msc.c, ~20-38 s), and before K1142 the whole
 * round waited with it - every other disk's dirty data stayed unwritten
 * for that long (`a_waiting_usb_disk_does_not_hold_up_the_other_disks`
 * met it by chance, 2 runs of 3). Making that write give up instead
 * would hand filesystems a new kind of error in the middle of their
 * syncs (an ext4 commit, a FAT update) for data that is only delayed, so
 * the write keeps waiting - in its own thread - and the rounds go on
 * without it: the driver calls block_will_wait before it waits, and the
 * flusher on duty then gives the duty to a spare flusher thread, which
 * takes the next round on time (it passes the away disk by, as every
 * round does). The thread that waited becomes a spare when its round
 * ends. One spare is made at boot; while it is in use, the flusher on
 * duty makes another at the start of its round (a plain thread with
 * nothing held, never from inside the driver's wait), up to
 * FLUSHERS_MAX threads in all: with every one of
 * them waiting, the rounds wait too, as before (FLUSHERS_MAX disks
 * dropped mid-write at once). Two rounds at once are safe: each disk's
 * writeback is one at a time (its cache_sync), syncs of a volume take its
 * lock, and every other step is a look under cache_lock.
 */
#define FLUSHERS_MAX 4
static struct spinlock   flusher_lock = SPINLOCK_INIT("disk flushers");
static struct wait_queue flusher_queue = WAIT_QUEUE_INIT(flusher_queue, "disk flushers");
static struct thread    *flusher_duty;      /* flusher_lock; read atomically */
static unsigned          flushers, flushers_idle;   /* flusher_lock */
static uint64_t          flusher_handovers;         /* flusher_lock */

static int flusher_main(void *argument);

void block_will_wait(void)
{
    struct thread *me = thread_current();
    if (__atomic_load_n(&flusher_duty, __ATOMIC_ACQUIRE) != me)
        return;                         /* (only the duty holder sets it to itself) */
    uint64_t f = spin_lock_irqsave(&flusher_lock);
    bool handed = flusher_duty == me && flushers_idle > 0;
    if (handed) {
        __atomic_store_n(&flusher_duty, NULL, __ATOMIC_RELEASE);
        flusher_handovers++;
        wait_queue_wake_all(&flusher_queue);
    }
    spin_unlock_irqrestore(&flusher_lock, f);
    if (handed)
        klog_detail("disk flusher: a disk went away during its write; another flusher "
                    "thread writes the other disks meanwhile");
}

uint64_t block_test_flusher_handovers(void)
{
    uint64_t f = spin_lock_irqsave(&flusher_lock);
    uint64_t n = flusher_handovers;
    spin_unlock_irqrestore(&flusher_lock, f);
    return n;
}

/* At the start of a round (nothing held): a spare ready, if there is
 * none and room for one. Without memory the rounds go on without. */
static void flusher_keep_spare(void)
{
    uint64_t f = spin_lock_irqsave(&flusher_lock);
    bool make = flushers_idle == 0 && flushers < FLUSHERS_MAX;
    if (make)
        flushers++;                     /* counted now: one maker at a time */
    spin_unlock_irqrestore(&flusher_lock, f);
    if (!make)
        return;
    struct thread *t = thread_create("disk flusher", flusher_main, NULL);
    if (t != NULL) {
        thread_detach(t);
        return;
    }
    f = spin_lock_irqsave(&flusher_lock);
    flushers--;
    spin_unlock_irqrestore(&flusher_lock, f);
}

/* One round: writes dirty data, so a crash or power cut loses at most
 * FLUSH_INTERVAL_MS of it. */
static void flusher_round(void)
{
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
        block_sync_background();        /* a disk that is away: not waited for */
}

/* A flusher thread: on duty it runs a round every FLUSH_INTERVAL_MS;
 * otherwise it is a spare and waits (idle) until the duty is free. */
static int flusher_main(void *argument)
{
    (void)argument;
    struct thread *me = thread_current();
    for (;;) {
        uint64_t f = spin_lock_irqsave(&flusher_lock);
        if (flusher_duty != me && flusher_duty != NULL) {
            flushers_idle++;
            while (flusher_duty != NULL)
                (void)wait_queue_wait_idle(&flusher_queue, &flusher_lock, WAIT_FOREVER);
            flushers_idle--;
        }
        if (flusher_duty == NULL)
            __atomic_store_n(&flusher_duty, me, __ATOMIC_RELEASE);
        spin_unlock_irqrestore(&flusher_lock, f);
        thread_sleep_ms(FLUSH_INTERVAL_MS);
        flusher_keep_spare();
        flusher_round();
    }
    __builtin_unreachable();
}

void block_cache_stats(struct block_cache_stats *out)
{
    uint64_t hits = 0, misses = 0;
    for (int i = 0; i < MAX_CPUS; i++) {
        hits += __atomic_load_n(&cpu_counts[i].hits, __ATOMIC_RELAXED);
        misses += __atomic_load_n(&cpu_counts[i].misses, __ATOMIC_RELAXED);
    }
    mutex_lock(&cache_lock);
    out->blocks = block_count;
    out->max_blocks = max_blocks;
    out->dirty = dirty_count;
    out->writebacks = writebacks;
    out->failed = failed_count;
    mutex_unlock(&cache_lock);
    out->hits = hits;
    out->misses = misses;
    out->clustered_reads = __atomic_load_n(&clustered_reads, __ATOMIC_RELAXED);
    out->clustered_writes = __atomic_load_n(&clustered_writes, __ATOMIC_RELAXED);
    out->cap_waits = __atomic_load_n(&cap_waits, __ATOMIC_RELAXED);
    out->waiting = __atomic_load_n(&room_waiters, __ATOMIC_RELAXED);
}

uint64_t block_cache_set_limit(uint64_t max)
{
    if (max < 4)
        max = 4;
    mutex_lock(&cache_lock);
    uint64_t old = max_blocks;
    max_blocks = max;
    mutex_unlock(&cache_lock);
    room_made();                        /* a higher cap: room for waiters */
    return old;
}

static void forget_locked(struct cache_block *b);

size_t block_cache_drop_clean(void)
{
    size_t freed = 0;
    mutex_lock(&cache_lock);
    list_for_each_safe(node, &lru) {
        struct cache_block *b = list_entry(node, struct cache_block, lru_node);
        if (b->dirty || !unhash_if_unused_locked(b))
            continue;
        list_remove(&b->lru_node);
        forget_locked(b);               /* no plain text left in free memory */
        freed++;
    }
    mutex_unlock(&cache_lock);
    if (freed > 0)
        room_made();
    return freed;
}

size_t block_cache_reclaim(size_t want, bool may_wait)
{
    if (want == 0)
        return 0;
    /* A program's page fault may wait for the lock (nothing that holds
     * cache_lock takes a page cache's, the registry's or an address
     * space's lock, and no disk is waited for under it); the allocator's
     * shortage handler and ramfs only try it. A thread that holds it
     * already (new_block allocates under it) never waits for itself. */
    if (may_wait && !mutex_is_held_by_me(&cache_lock))
        mutex_lock(&cache_lock);
    else if (!mutex_trylock(&cache_lock))
        return 0;
    size_t freed = 0;
    /* From the LRU list's tail: the blocks used least recently. Dirty and
     * failed ones are never dropped (failed ones are not on the list at
     * all). The first pass passes over blocks hit since the CLOCK last
     * came by (a FAT or a folder used again and again), the second takes
     * them too. The walk is bounded - with most blocks dirty or in use it
     * would otherwise cross the whole cache, under cache_lock, on every
     * shortage - to a few times `want` (saturating: SIZE_MAX walks all). */
    size_t walk = want > SIZE_MAX / 4 ? SIZE_MAX : want * 4;
    if (walk < 256)
        walk = 256;
    for (int pass = 0; pass < 2 && freed < want; pass++) {
        size_t budget = walk;           /* each pass its own: the first may
                                         * pass over nothing but hit blocks */
        struct list_node *n = lru.prev;
        while (n != &lru && freed < want && budget > 0) {
            struct cache_block *b = list_entry(n, struct cache_block, lru_node);
            struct list_node *previous = n->prev;
            budget--;
            if (!b->dirty &&
                (pass == 1 || !__atomic_load_n(&b->referenced, __ATOMIC_RELAXED)) &&
                unhash_if_unused_locked(b)) {
                list_remove(&b->lru_node);
                forget_locked(b);       /* no plain text left in free memory */
                freed++;
            }
            n = previous;
        }
    }
    mutex_unlock(&cache_lock);
    if (freed > 0)
        room_made();
    return freed;
}

void block_cache_hold_lock_for_tests(bool hold)
{
    if (hold)
        mutex_lock(&cache_lock);
    else
        mutex_unlock(&cache_lock);
}

size_t block_cache_clean_blocks(void)
{
    uint64_t all = __atomic_load_n(&block_count, __ATOMIC_RELAXED);
    uint64_t kept = __atomic_load_n(&dirty_count, __ATOMIC_RELAXED) +
                    __atomic_load_n(&failed_count, __ATOMIC_RELAXED);
    return all > kept ? (size_t)(all - kept) : 0;
}

/* Free a block that is out of the hash table and off the LRU and dirty
 * lists already (cache_lock held). What it held leaves no copy in free
 * memory: an encrypted volume's cache is its plain text. */
static void forget_locked(struct cache_block *b)
{
    secure_zero(b->data, BLOCK_BYTES);
    free_block(b);
}

/* Drop failed block `b` (cache_lock held, out of the hash table already):
 * its data is lost. Returns its sectors. */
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
            if (!unhash_if_unused_locked(b)) {
                busy = true;            /* being written back: later */
                continue;
            }
            list_remove(&b->lru_node);
            if (b->dirty) {
                list_remove(&b->dirty_node);
                KASSERT(dirty_count > 0 && disk->cache_dirty_blocks > 0);
                dirty_count--;
                disk->cache_dirty_blocks--;
            }
            forget_locked(b);
        }
        list_for_each_safe(node, &failed_blocks) {
            struct cache_block *b = list_entry(node, struct cache_block, dirty_node);
            if (b->disk != disk)
                continue;
            if (!unhash_if_unused_locked(b)) {
                busy = true;            /* being read right now: later */
                continue;
            }
            lost += drop_failed_locked(b);
        }
        /* Every block of it is gone now, or busy and looked at again. */
        KASSERT(busy || (disk->cache_dirty_blocks == 0 && list_empty(&disk->cache_dirty)));
        mutex_unlock(&cache_lock);
        room_made();
        if (!busy)
            break;
        thread_sleep_ms(1);
    }
    if (lost > 0)
        klog_fail("%s: removed with %lu sectors (%lu KiB) that could not be written - that "
                  "data is lost", disk->name, lost, lost / 2);
}

/* A disk that was never registered (made, written through the cache,
 * then given up - a format that failed) is about to be freed: nothing
 * else will ever throw its blocks out, and they point at it. See
 * block.h. */
void block_cache_forget_disk(struct block_device *dev)
{
    sched_assert_may_block();
    struct block_device *disk = disk_of(dev);
    if (!__atomic_load_n(&disk->cache_ready, __ATOMIC_ACQUIRE))
        return;                         /* never went through the cache */
    discard_disk_blocks(disk);
}

size_t block_cache_blocks_of(const struct block_device *disk)
{
    size_t count = 0;
    mutex_lock(&cache_lock);
    list_for_each(node, &lru) {
        if (list_entry(node, struct cache_block, lru_node)->disk == disk)
            count++;
    }
    list_for_each(node, &failed_blocks) {
        if (list_entry(node, struct cache_block, dirty_node)->disk == disk)
            count++;
    }
    mutex_unlock(&cache_lock);
    return count;
}

/* ------------------------------------------ a disk coming back (K710) -- */

/* How many cached blocks block_sample_clean looks at, at most: the walk
 * holds cache_lock, so it is bounded however big the cache is. */
#define SAMPLE_WALK_MAX 65536

size_t block_sample_clean(struct block_device *disk, struct block_sample *out, size_t max)
{
    sched_assert_may_block();
    KASSERT(disk->parent == NULL);
    if (!__atomic_load_n(&disk->cache_ready, __ATOMIC_ACQUIRE))
        return 0;
    size_t n = 0, walked = 0;
    mutex_lock(&cache_lock);
    list_for_each(node, &lru) {
        if (n == max || ++walked > SAMPLE_WALK_MAX)
            break;
        struct cache_block *b = list_entry(node, struct cache_block, lru_node);
        if (b->disk != disk || b->dirty || b->failed)
            continue;
        /* Its data is read under its own mutex. Block mutexes come before
         * cache_lock (THE LOCKS), so it is only TRIED here: a block in use
         * at this moment is simply not sampled. Being on the LRU under
         * cache_lock, it cannot be freed or change disks meanwhile. */
        if (!mutex_trylock(&b->lock))
            continue;
        if (b->valid && !b->dirty && !b->failed) {
            out[n].lba = b->index * SECTORS_PER_BLOCK;
            out[n].sectors = (uint32_t)sectors_in_block(disk, b->index);
            memcpy(out[n].data, b->data, out[n].sectors * SECTOR_SIZE);
            n++;
        }
        mutex_unlock(&b->lock);
    }
    mutex_unlock(&cache_lock);
    return n;
}

bool block_has_unwritten(struct block_device *disk)
{
    KASSERT(disk->parent == NULL);
    if (!__atomic_load_n(&disk->cache_ready, __ATOMIC_ACQUIRE))
        return false;
    mutex_lock(&cache_lock);
    bool unwritten = disk->cache_dirty_blocks > 0 || disk->failed_blocks > 0;
    mutex_unlock(&cache_lock);
    return unwritten;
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
        use_locked(b);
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
        mutex_unlock(&cache_lock);
        /* The block's lock before its user: see unuse. */
        mutex_unlock(&b->lock);
        unuse(b);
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
            if (!unhash_if_unused_locked(b)) {
                busy = true;            /* being read right now: later */
                continue;
            }
            lost += drop_failed_locked(b);
        }
        if (!busy && lost > 0 && disk->write_failed_ro)
            strlcpy(disk->read_only_reason, LOST_REASON, sizeof disk->read_only_reason);
        mutex_unlock(&cache_lock);
        if (lost > 0)
            room_made();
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
    for (int i = 0; i < HASH_BUCKETS; i++) {
        hash_table[i].lock = (struct spinlock)SPINLOCK_INIT("block cache bucket");
        list_init(&hash_table[i].chain);
    }
    /* Up to 1/8 of the free RAM, between 1 MiB and 64 MiB. */
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    max_blocks = stats.free_pages / 8;
    if (max_blocks < 256)
        max_blocks = 256;
    if (max_blocks > 16384)
        max_blocks = 16384;
    /* The staging buffers for clustered I/O. Without them (no memory)
     * the cache simply works block by block. */
    int missing = 0;
    for (int level = 0; level < STAGING_LEVELS; level++)
        for (int i = 0; i < STAGING_PER_LEVEL; i++) {
            struct staging *s = &staging[level][i];
            mutex_init(&s->lock, "block staging");
            s->buffer = kmalloc(CLUSTER_BLOCKS * BLOCK_BYTES);
            missing += s->buffer == NULL;
        }
    if (missing > 0)
        klog_warn("block cache: no memory for %d of %d clustered I/O buffers", missing,
                  STAGING_LEVELS * STAGING_PER_LEVEL);
    /* The flusher and its spare (THE FLUSHER HANDS ITS ROUNDS ON), both
     * from the start: a test's memory counts never meet the spare being
     * made later, unless a drop used it up. Without memory for the
     * spare, the first round tries again. */
    flushers = 1;
    struct thread *t = thread_create("disk flusher", flusher_main, NULL);
    if (t == NULL)
        panic("block_init: can't start the flusher thread");
    thread_detach(t);
    flusher_keep_spare();
}

/* ------------------------------------------------- generation, claims -- */

static uint64_t generation = 1;

uint64_t block_generation(void)
{
    return __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
}

/* Who is told of every change: a few fixed slots, filled at boot (the
 * disk service's waiters, the firewall's thread - K425) and never
 * emptied, so block_changed reads them without a lock (release /
 * acquire per slot). */
#define CHANGE_HOOKS 4
static void (*change_hooks[CHANGE_HOOKS])(void);
static struct spinlock hooks_lock = SPINLOCK_INIT("block change hooks");

int block_add_change_hook(void (*hook)(void))
{
    int err = -ENOSPC;
    uint64_t flags = spin_lock_irqsave(&hooks_lock);
    for (size_t i = 0; i < CHANGE_HOOKS && err != 0; i++) {
        if (__atomic_load_n(&change_hooks[i], __ATOMIC_ACQUIRE) == NULL) {
            __atomic_store_n(&change_hooks[i], hook, __ATOMIC_RELEASE);
            err = 0;
        }
    }
    spin_unlock_irqrestore(&hooks_lock, flags);
    return err;
}

void block_changed(void)
{
    __atomic_add_fetch(&generation, 1, __ATOMIC_ACQ_REL);
    for (size_t i = 0; i < CHANGE_HOOKS; i++) {
        void (*hook)(void) = __atomic_load_n(&change_hooks[i], __ATOMIC_ACQUIRE);
        if (hook != NULL)
            hook();                     /* wakes whoever waits for changes */
    }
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

int block_wait_unclaimed(uint64_t deadline, char *name, size_t size)
{
    sched_assert_may_block();
    for (;;) {
        const char *claimed = NULL;
        char found[BLOCK_NAME_MAX] = "";
        mutex_lock(&devices_lock);
        list_for_each(node, &devices) {
            struct block_device *d = list_entry(node, struct block_device, node);
            if (d->parent == NULL && d->claimed) {
                strlcpy(found, d->name, sizeof found);
                claimed = found;
                break;
            }
        }
        mutex_unlock(&devices_lock);
        if (claimed == NULL)
            return 0;
        if (timer_ticks() >= deadline) {
            if (name != NULL && size > 0)
                strlcpy(name, found, size);
            return -ETIMEDOUT;
        }
        thread_sleep_ms(20);            /* a shutdown's bounded wait only */
    }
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
    /* Each under its bucket's lock (THE LOCKS): a block found is pinned
     * before it can be reused. */
    for (size_t i = 0; i < blocks; i++) {
        struct hash_bucket *hb = bucket(disk, index + i);
        spin_lock(&hb->lock);
        struct cache_block *b = lookup_locked(hb, disk, index + i);
        bool seen = false;
        for (size_t j = 0; b != NULL && j < skipped; j++)
            seen = seen || skip[j] == b;
        if (b != NULL && !seen) {
            b->users++;
            out[n++] = b;
        }
        spin_unlock(&hb->lock);
    }
    return n;
}

/* Give back pinned blocks (unlocked already); a clean one nobody else
 * uses is dropped. `written`: the disk got a write (unflushed). */
static void direct_unpin(struct block_device *disk, struct cache_block **pinned, size_t n,
                         bool written)
{
    bool room = false;
    mutex_lock(&cache_lock);
    if (written)
        disk->unflushed = true;
    for (size_t i = 0; i < n; i++) {
        struct cache_block *b = pinned[i];
        /* Our user goes, under its bucket's lock; with cache_lock held
         * (dirty and failed stable, nobody else can unhash it) a clean
         * block left without users leaves the table at once. */
        struct hash_bucket *hb = bucket(b->disk, b->index);
        spin_lock(&hb->lock);
        KASSERT(b->users > 0);
        bool last = --b->users == 0;
        bool drop = last && !b->dirty && !b->failed;
        if (drop)
            list_remove(&b->hash_node);
        spin_unlock(&hb->lock);
        room = room || last;
        if (drop) {
            list_remove(&b->lru_node);
            forget_locked(b);
        }
    }
    mutex_unlock(&cache_lock);
    if (room)
        room_made();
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
    if (write_buffer != NULL) {
        /* The disk changed (or may have, in part): a read-ahead that read
         * these blocks before must not cache its copy (read_cluster). */
        mutex_lock(&cache_lock);
        __atomic_store_n(&disk->cache_written, disk->cache_written + 1, __ATOMIC_RELEASE);
        mutex_unlock(&cache_lock);
    }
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

/*
 * TWINS OF THE BOOT DISK (K1410 review M1). Two disks carrying the boot
 * id in one boot - two sticks from one ISO, or one made to look like the
 * real one - and no disk is the system disk for the rest of the boot,
 * even after one of them is pulled: which was first is not proof of
 * anything. A disk that is gone (detached: pulled) doesn't count, so the
 * real stick pulled and put back is not its own twin; whether it is the
 * same stick is storage.c's pin.
 */
static bool boot_twins_seen;            /* devices_lock */

/* devices_lock held: another present whole disk is marked too. */
static bool other_marked_locked(const struct block_device *disk)
{
    list_for_each(node, &devices) {
        const struct block_device *d = list_entry(node, struct block_device, node);
        if (d != disk && d->parent == NULL && !d->detached && !d->unregistered &&
            __atomic_load_n(&d->boot_end, __ATOMIC_ACQUIRE) != 0)
            return true;
    }
    return false;
}

void block_boot_mark_check(struct block_device *disk)
{
    mutex_lock(&devices_lock);
    bool twin = other_marked_locked(disk);
    bool news = twin && !boot_twins_seen;
    if (twin)
        boot_twins_seen = true;
    mutex_unlock(&devices_lock);
    if (news)
        klog_fail("%s: a second disk carries the id of the disk Kovalen started from (two "
                  "Kovalen sticks?). For the rest of this boot no disk is the system disk: "
                  "the accounts are in memory only, and changes made now are lost at "
                  "shutdown. Remove the other Kovalen stick and restart.", disk->name);
}

bool block_boot_twins_seen(void)
{
    mutex_lock(&devices_lock);
    bool seen = boot_twins_seen;
    mutex_unlock(&devices_lock);
    return seen;
}

void block_test_set_boot_twins_seen(bool seen)
{
    mutex_lock(&devices_lock);
    boot_twins_seen = seen;
    mutex_unlock(&devices_lock);
}

bool block_is_the_boot_disk(const struct block_device *disk)
{
    if (disk == NULL || disk->parent != NULL || disk->detached ||
        __atomic_load_n(&disk->boot_end, __ATOMIC_ACQUIRE) == 0)
        return false;
    mutex_lock(&devices_lock);
    bool only = !boot_twins_seen && !other_marked_locked(disk);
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
        struct cache_block *b = get_block(disk, index, false, &err, NULL, NULL);
        if (b == NULL)
            break;
        held[n++] = b;
    }
    if (n == last - first + 1) {
        err = driver_write(disk, lba, count, buffer);
        /* The disk changed (or may have, in part): a read-ahead that read
         * these sectors before must not cache its copy once our blocks are
         * thrown out (read_cluster), as for direct writes. */
        mutex_lock(&cache_lock);
        __atomic_store_n(&disk->cache_written, disk->cache_written + 1, __ATOMIC_RELEASE);
        mutex_unlock(&cache_lock);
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
    if (dev->parent == NULL)
        cache_part(dev);                /* before devices_lock: THE LOCKS */
    /* A real disk is checked for the boot id before anyone can see it
     * (bootdisk_premark; K1410 review M1). RAM disks (tests) and stacked
     * ones (an encrypted volume) are never the stick Kovalen started from. */
    if (dev->parent == NULL && dev->below == NULL && !dev->stacked &&
        (dev->bus == BLOCK_BUS_USB || dev->bus == BLOCK_BUS_SATA || dev->bus == BLOCK_BUS_NVME))
        bootdisk_premark(dev);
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
        dev->orphaned = false;
        memset(dev->holders, 0, sizeof dev->holders);
        dev->holders_other = 0;
        if (dev->parent == NULL && dev->bus == BLOCK_BUS_SATA) {
            /* SATA disks before NVMe ones, as when the boot started the
             * AHCI controllers first and the NVMe ones after them: the
             * two now start side by side (kernel.c, step_storage), and
             * the order decides the system disk (the first writable
             * FAT32) and the names /disk1, /disk2 ... it must not
             * change with which controller answered first. */
            struct list_node *position = devices.next;
            while (position != &devices &&
                   list_entry(position, struct block_device, node)->bus != BLOCK_BUS_NVME)
                position = position->next;
            list_insert_before(position, &dev->node);
        } else if (dev->parent == NULL) {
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

/* K1174: who holds the disk, for the log of an unregister that waits
 * (struct block_holder). devices_lock held. */
static void holder_add_locked(struct block_device *disk)
{
    const void *me = thread_current();
    struct block_holder *free_slot = NULL;
    for (int i = 0; i < BLOCK_HOLDERS; i++) {
        struct block_holder *h = &disk->holders[i];
        if (h->count > 0 && h->thread == me) {
            h->count++;
            return;
        }
        if (h->count == 0 && free_slot == NULL)
            free_slot = h;
    }
    if (free_slot == NULL) {
        disk->holders_other++;
        return;
    }
    free_slot->thread = me;
    const char *name = me != NULL ? thread_current_name() : NULL;
    strlcpy(free_slot->name, name != NULL && name[0] ? name : "the boot", sizeof free_slot->name);
    free_slot->count = 1;
}

static void holder_drop_locked(struct block_device *disk)
{
    const void *me = thread_current();
    for (int i = 0; i < BLOCK_HOLDERS; i++)
        if (disk->holders[i].count > 0 && disk->holders[i].thread == me) {
            disk->holders[i].count--;
            return;
        }
    if (disk->holders_other > 0) {
        disk->holders_other--;
        return;
    }
    /* Given back by another thread than the one that took it. */
    for (int i = 0; i < BLOCK_HOLDERS; i++)
        if (disk->holders[i].count > 0) {
            disk->holders[i].count--;
            return;
        }
}

/* Take a reference (devices_lock held). A partition's reference also
 * counts on its disk: the disk must outlive anyone using a partition. */
static void hold_locked(struct block_device *dev)
{
    dev->refs++;
    if (dev->parent != NULL)
        dev->parent->refs++;
    holder_add_locked(dev->parent != NULL ? dev->parent : dev);
}

static void describe_holders_locked(struct block_device *disk, char *out, size_t size)
{
    size_t used = 0;
    out[0] = '\0';
    for (int i = 0; i < BLOCK_HOLDERS && used < size; i++)
        if (disk->holders[i].count > 0)
            used += ksnprintf(out + used, size - used, "%s%s x%u", used ? ", " : "",
                              disk->holders[i].name, disk->holders[i].count);
    if (disk->holders_other > 0 && used < size)
        ksnprintf(out + used, size - used, "%s%u more", used ? ", " : "", disk->holders_other);
}

void block_describe_holders(struct block_device *disk, char *out, size_t size)
{
    if (size == 0)
        return;
    mutex_lock(&devices_lock);
    describe_holders_locked(disk_of(disk), out, size);
    mutex_unlock(&devices_lock);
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
    holder_drop_locked(dev->parent != NULL ? dev->parent : dev);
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

bool block_registered(const struct block_device *dev)
{
    bool found = false;
    mutex_lock(&devices_lock);
    list_for_each(node, &devices) {
        if (list_entry(node, struct block_device, node) == dev) {
            found = true;
            break;
        }
    }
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
        info->waiting = block_waiting(d);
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

/* K1174: block_unregister's bound (tests shorten it). */
static uint32_t unregister_wait_ms = BLOCK_UNREGISTER_WAIT_MS;

/* An orphaned disk's own thread: waits (without a bound - it holds
 * nothing anyone needs) for its last reference, drops its cached blocks
 * and hands it back to its driver (ops->release). */
static int orphan_thread(void *argument)
{
    struct block_device *dev = argument;
    char name[BLOCK_NAME_MAX];
    strlcpy(name, dev->name, sizeof name);
    uint64_t start = timer_uptime_ms(), tell = start + BLOCK_HOLDERS_TELL_MS;
    for (;;) {
        char holders[96];
        mutex_lock(&devices_lock);
        uint32_t refs = dev->refs;
        if (refs != 0)
            describe_holders_locked(dev, holders, sizeof holders);
        mutex_unlock(&devices_lock);
        if (refs == 0)
            break;
        uint64_t now = timer_uptime_ms();
        if (now >= tell) {
            klog_warn("%s: still %u reference(s) to the removed disk (held by %s)", name, refs,
                      holders);
            tell = now + BLOCK_HOLDERS_TELL_MS;
        }
        thread_sleep_ms(50);
    }
    discard_disk_blocks(dev);
    klog_info("%s: the last reference to the removed disk was given back after %lu ms; "
              "its memory is released", name, timer_uptime_ms() - start);
    dev->ops->release(dev);
    return 0;
}

static bool orphan_start(struct block_device *dev)
{
    char name[THREAD_NAME_MAX];
    ksnprintf(name, sizeof name, "orphan %s", dev->name);
    struct thread *t = thread_create(name, orphan_thread, dev);
    if (t == NULL)
        return false;
    thread_detach(t);
    return true;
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
    uint32_t bound = __atomic_load_n(&unregister_wait_ms, __ATOMIC_RELAXED);
    uint64_t start = timer_uptime_ms(), tell = start + 2000;
    for (;;) {
        char holders[96];
        mutex_lock(&devices_lock);
        uint32_t refs = dev->refs;
        if (refs != 0)
            describe_holders_locked(dev, holders, sizeof holders);
        mutex_unlock(&devices_lock);
        if (refs == 0)
            break;
        uint64_t now = timer_uptime_ms();
        if (dev->ops->release != NULL && now - start >= bound) {
            /* K1174: a reference not given back (a leak, or a holder
             * stuck for good) never hangs the unplug: the disk is handed
             * to a thread that waits for it and then releases it. */
            dev->orphaned = true;
            if (orphan_start(dev)) {
                klog_fail("%s: removed, but %u reference(s) to it weren't given back in %u ms "
                          "(held by %s): its memory is kept until they are",
                          dev->name, refs, bound, holders);
                return BLOCK_UNREGISTER_LATER;
            }
            dev->orphaned = false;      /* no thread: wait here instead */
            klog_warn("%s: no thread to hand it to; waiting here", dev->name);
            bound = UINT32_MAX;
        }
        if (now >= tell) {
            klog_warn("%s: removed; waiting for %u reference(s) to it to be given back "
                      "(held by %s)", dev->name, refs, holders);
            tell = now + BLOCK_HOLDERS_TELL_MS;
        }
        thread_sleep_ms(10);
    }
    discard_disk_blocks(dev);
    return 0;
}

void block_test_unregister_wait(uint32_t ms)
{
    __atomic_store_n(&unregister_wait_ms, ms != 0 ? ms : BLOCK_UNREGISTER_WAIT_MS,
                     __ATOMIC_RELAXED);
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
