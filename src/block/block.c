/*
 * block.c - the list of block devices, and the block cache. See block.h.
 *
 * CACHE DESIGN
 * The cache holds BLOCKS of 4 KiB (8 sectors) of a whole disk; block n
 * holds sectors 8n .. 8n+7. Each cached block has:
 *   - a place in a HASH TABLE (find "disk X, block n" quickly)
 *   - a place in the LRU list ("least recently used" at the tail: the
 *     first candidate to be thrown out when the cache is full)
 *   - if dirty, a place in the DIRTY list (what the flusher must write)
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
 */
#include "block/block.h"
#include "sync/mutex.h"
#include "sched/thread.h"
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

struct cache_block {
    struct list_node     hash_node;
    struct list_node     lru_node;
    struct list_node     dirty_node;
    struct block_device *disk;
    uint64_t             index;          /* block number on the disk      */
    uint8_t             *data;           /* one page of RAM               */
    struct mutex         lock;
    uint32_t             users;          /* protected by cache_lock       */
    bool                 valid;          /* data matches the disk (or newer) */
    bool                 dirty;          /* newer than the disk           */
    uint8_t              write_failures;
};

static struct mutex     cache_lock = MUTEX_INIT(cache_lock, "block cache");
static struct list_node hash_table[HASH_BUCKETS];
static struct list_node lru = LIST_INIT(lru);        /* head = most recent */
static struct list_node dirty_blocks = LIST_INIT(dirty_blocks);
static uint64_t block_count, max_blocks, dirty_count;
#define FLUSH_BATCH 32                  /* disks flushed by one block_sync */
static void hold_locked(struct block_device *dev);
static uint64_t hits, misses, writebacks;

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

/* Called by the flusher before its own block_sync (see block.h). */
static int (*volatile sync_hook)(void);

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
    int err = b->disk->ops->read(b->disk, b->index * SECTORS_PER_BLOCK, count, b->data);
    if (err < 0) {
        b->disk->io_errors++;
        klog_warn("%s: read error at sector %lu: %s", b->disk->name,
                b->index * SECTORS_PER_BLOCK, error_name(err));
        return -EIO;
    }
    b->disk->sectors_read += count;
    return 0;
}

/* Write a dirty block (its lock is held). On failure it stays dirty, to be
 * retried - but not forever: a disk that keeps failing loses the data
 * (with a loud warning) rather than blocking the cache for good. */
static int write_to_disk(struct cache_block *b)
{
    size_t count = sectors_in_block(b->disk, b->index);
    int err = b->disk->ops->write(b->disk, b->index * SECTORS_PER_BLOCK, count, b->data);
    mutex_lock(&cache_lock);
    if (err == 0) {
        b->disk->sectors_written += count;
        b->disk->unflushed = true;
        writebacks++;
    } else {
        b->disk->io_errors++;
    }
    bool give_up = err < 0 && ++b->write_failures >= MAX_WRITE_FAILURES;
    bool first_loss = false;
    if (err == 0 || give_up) {
        b->dirty = false;
        b->write_failures = 0;
        list_remove(&b->dirty_node);
        dirty_count--;
    }
    if (give_up) {
        /* The disk can't be trusted with more: no new writes, so nothing
         * else is lost silently, and every sync of it fails from now on
         * (block_sync), so savers learn their data may not be there. */
        struct block_device *disk = b->disk;
        first_loss = disk->lost_writes++ == 0;
        if (first_loss) {
            disk->read_only = true;
            strlcpy(disk->read_only_reason, "writes kept failing; data was lost",
                    sizeof disk->read_only_reason);
        }
    }
    mutex_unlock(&cache_lock);
    if (err < 0)
        klog_warn("%s: write error at sector %lu: %s%s", b->disk->name,
                b->index * SECTORS_PER_BLOCK, error_name(err),
                give_up ? " - giving up, data lost" : " - will retry");
    if (first_loss)
        klog_fail("%s: writes keep failing - data was lost; the disk is read-only "
                  "until it is plugged in again or Kovalen restarts", b->disk->name);
    return err < 0 ? -EIO : 0;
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
    if (filled != NULL)
        *filled = false;
    for (;;) {
        mutex_lock(&cache_lock);
        b = lookup(disk, index);
        if (b != NULL) {
            hits++;
            b->users++;
            mutex_unlock(&cache_lock);
            break;
        }
        misses++;

        /* Not cached: take a new block, or reuse the least recently used
         * one that nobody is using. */
        struct cache_block *victim = NULL;
        if (block_count < max_blocks)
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
        if (victim == NULL)
            victim = new_block();       /* all in use: grow past the limit */
        if (victim == NULL) {
            mutex_unlock(&cache_lock);
            *error = -ENOMEM;
            return NULL;
        }

        /* A dirty victim must reach the disk before its page is reused.
         * Write it (without the cache lock), then start over: the world
         * may have changed meanwhile. */
        if (victim->dirty) {
            victim->users++;
            mutex_unlock(&cache_lock);
            mutex_lock(&victim->lock);
            if (victim->dirty)
                write_to_disk(victim);
            mutex_unlock(&victim->lock);
            mutex_lock(&cache_lock);
            victim->users--;
            mutex_unlock(&cache_lock);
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
            mutex_lock(&cache_lock);
            b->users--;
            mutex_unlock(&cache_lock);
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
    b->users--;
    /* Most recently used: to the front of the LRU list. */
    list_remove(&b->lru_node);
    list_push_front(&lru, &b->lru_node);
    mutex_unlock(&cache_lock);
    mutex_unlock(&b->lock);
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
    int err = disk->ops->read(disk, index * SECTORS_PER_BLOCK, (size_t)sectors, staging);
    if (err == 0) {
        disk->sectors_read += sectors;
        clustered_reads++;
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
        ((dev != disk && dev->read_only) ||
         (disk->read_only && !block_own_space(disk, sector, count))))
        return -EROFS;

    /* The boot partitions of the stick Kovalen started from: only a
     * partition table checked to keep them may be written there. */
    if (write_buffer != NULL && sector < disk->boot_end && !disk->table_write_open)
        return -EROFS;
    size_t done = 0;

    /* Reading where the previous read of this disk ended: a file being
     * read front to back. Fetch ahead, so the next requests find their
     * blocks already cached. (`read_ahead_next` is only a hint: a race on
     * it costs at most one unneeded or missed read-ahead.) */
    uint64_t first_index = sector / SECTORS_PER_BLOCK;
    uint64_t last_index = (sector + count - 1) / SECTORS_PER_BLOCK;
    bool sequential = read_buffer != NULL && first_index == disk->read_ahead_next;
    if (read_buffer != NULL)
        disk->read_ahead_next = last_index + 1;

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
        if (b == NULL)
            return err;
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
        if (next != NULL && next->dirty)
            next->users++;
        else
            next = NULL;
        mutex_unlock(&cache_lock);
        if (next == NULL)
            break;
        bool locked = mutex_trylock(&next->lock);
        if (!locked || !next->dirty) {
            if (locked)
                mutex_unlock(&next->lock);
            mutex_lock(&cache_lock);
            next->users--;
            mutex_unlock(&cache_lock);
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
        written = disk->ops->write(disk, first->index * SECTORS_PER_BLOCK,
                                   (size_t)sectors, staging) == 0;
        mutex_lock(&cache_lock);
        if (written) {
            disk->sectors_written += sectors;
            disk->unflushed = true;
            clustered_writes++;
            for (size_t i = 0; i < count; i++) {
                run[i]->dirty = false;
                run[i]->write_failures = 0;
                list_remove(&run[i]->dirty_node);
                dirty_count--;
                writebacks++;
            }
        }
        mutex_unlock(&cache_lock);
        /* On failure the blocks stay dirty; the caller retries one at a
         * time, which pins the error to the block that has it. */
    }

    /* Release the neighbours (not `first`: the caller holds it). */
    for (size_t i = 1; i < count; i++) {
        mutex_unlock(&run[i]->lock);
        mutex_lock(&cache_lock);
        run[i]->users--;
        mutex_unlock(&cache_lock);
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
     * dirty block; a block that fails is moved to the back, and we stop
     * after one full round of the list without success. */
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
        if (b == NULL || attempts > dirty_count + block_count) {
            mutex_unlock(&cache_lock);
            break;
        }
        attempts++;
        b->users++;
        mutex_unlock(&cache_lock);

        mutex_lock(&b->lock);
        if (b->dirty && write_cluster(b)) {
            /* Written together with the dirty blocks that follow it. */
        } else if (b->dirty && write_to_disk(b) < 0) {
            result = -EIO;
            mutex_lock(&cache_lock);
            if (b->dirty) {                 /* retry later: to the back */
                list_remove(&b->dirty_node);
                list_push_back(&dirty_blocks, &b->dirty_node);
            }
            mutex_unlock(&cache_lock);
        }
        mutex_unlock(&b->lock);
        mutex_lock(&cache_lock);
        b->users--;
        mutex_unlock(&cache_lock);
    }

    /* Then make the disks' own caches permanent - only where something
     * was written since the last flush: a cache flush is a full round trip
     * to the drive (and on real disks can take tens of milliseconds), and
     * the flusher runs every few seconds even on an idle system. The
     * flushes run without the device list's lock, each disk held by a
     * reference: a disk made of another one (an encrypted volume,
     * block/crypt.c) flushes by syncing the disk under it, which takes
     * this lock again. */
    struct block_device *to_flush[FLUSH_BATCH];
    size_t flushes = 0;
    mutex_lock(&devices_lock);
    list_for_each(node, &devices) {
        struct block_device *d = list_entry(node, struct block_device, node);
        if (d->parent != NULL || (disk != NULL && d != disk))
            continue;
        if (d->lost_writes > 0)
            result = -EIO;              /* see write_to_disk */
        if (d->ops->flush == NULL || flushes == FLUSH_BATCH)
            continue;                   /* (a full batch: the next sync) */
        mutex_lock(&cache_lock);
        bool needed = d->unflushed;
        d->unflushed = false;           /* writes from now on need another */
        mutex_unlock(&cache_lock);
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
    sync_hook = hook;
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
        int (*hook)(void) = sync_hook;
        if (hook != NULL)
            hook();
        if (dirty_count > 0)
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
    mutex_unlock(&cache_lock);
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
    mutex_unlock(&cache_lock);
    return freed;
}

/*
 * Throw away every cached block of `disk` (unregistering it). Nobody uses
 * the disk any more (block_unregister checked) - except, possibly, the
 * flusher or a block_sync(NULL) in another thread, which may be writing
 * one of its dirty blocks right now (that block has users). Such a write
 * finishes on its own, so wait for it and look again; a block without
 * users is no longer reachable by anyone once it is off the lists.
 */
static void discard_disk_blocks(struct block_device *disk)
{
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
            list_remove(&b->hash_node);
            if (b->dirty) {
                list_remove(&b->dirty_node);
                dirty_count--;
            }
            /* The disk is gone: what it held leaves no copy in free
             * memory (an encrypted volume's cache is its plain text). */
            secure_zero(b->data, BLOCK_BYTES);
            free_block(b);
        }
        mutex_unlock(&cache_lock);
        if (!busy)
            return;
        thread_sleep_ms(1);
    }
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

static void (*volatile change_hook)(void);

void block_set_change_hook(void (*hook)(void))
{
    change_hook = hook;
}

void block_changed(void)
{
    __atomic_add_fetch(&generation, 1, __ATOMIC_ACQ_REL);
    void (*hook)(void) = change_hook;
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
        err = disk->ops->read(disk, index * SECTORS_PER_BLOCK, (size_t)sectors, bounce);
        if (err < 0) {
            disk->io_errors++;
            err = -EIO;
            break;
        }
        disk->sectors_read += sectors;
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
    err = disk->ops->read(disk, sector, count, buffer);
    if (err < 0) {
        disk->io_errors++;
        return -EIO;
    }
    disk->sectors_read += count;
    return 0;
}

/* ------------------------------------------ the boot stick's own space -- */

bool block_driver_may_write(const struct block_device *disk, uint64_t lba, size_t count)
{
    if (!disk->read_only)
        return true;
    if (disk->parent != NULL || !disk->boot_gate || disk->bus != BLOCK_BUS_USB ||
        disk->lost_writes != 0 || disk->boot_end == 0 || count == 0 ||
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
    if (count == 0 || lba == 0 || !disk->read_only || disk->own_table_end == 0 ||
        lba + count > disk->own_table_end || !block_driver_may_write(disk, lba, count) ||
        !only_boot_disk(disk))
        return -EROFS;
    err = disk->ops->write(disk, lba, count, buffer);
    if (err < 0) {
        disk->io_errors++;
        return err == -EROFS ? -EROFS : -EIO;
    }
    if (disk->ops->flush != NULL && disk->ops->flush(disk) < 0)
        return -EIO;
    mutex_lock(&cache_lock);
    disk->sectors_written += count;
    mutex_unlock(&cache_lock);
    /* What the cache holds of these sectors: the new data (it stays clean:
     * the disk has it). */
    const uint8_t *in = buffer;
    for (uint64_t s = lba; s < lba + count;) {
        uint64_t index = s / SECTORS_PER_BLOCK;
        size_t offset = (size_t)(s % SECTORS_PER_BLOCK);
        size_t chunk = SECTORS_PER_BLOCK - offset;
        if (chunk > lba + count - s)
            chunk = (size_t)(lba + count - s);
        mutex_lock(&cache_lock);
        struct cache_block *b = lookup(disk, index);
        if (b != NULL)
            b->users++;
        mutex_unlock(&cache_lock);
        if (b != NULL) {
            mutex_lock(&b->lock);
            if (b->valid)
                memcpy(b->data + offset * SECTOR_SIZE, in + (s - lba) * SECTOR_SIZE,
                       chunk * SECTOR_SIZE);
            put_block(b, false);
        }
        s += chunk;
    }
    return 0;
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
        /* The counters change under the cache's lock, not this one: read
         * each as one aligned 64-bit load - at worst a moment old. */
        info->sectors_read = __atomic_load_n(&d->sectors_read, __ATOMIC_RELAXED);
        info->sectors_written = __atomic_load_n(&d->sectors_written, __ATOMIC_RELAXED);
        info->io_errors = __atomic_load_n(&d->io_errors, __ATOMIC_RELAXED);
        info->bus = d->bus;
        info->read_only = d->read_only;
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
