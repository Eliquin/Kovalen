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
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/panic.h"

#define SECTORS_PER_BLOCK   8
#define BLOCK_BYTES         (SECTORS_PER_BLOCK * SECTOR_SIZE)
#define HASH_BUCKETS        1024
#define FLUSH_INTERVAL_MS   5000
#define MAX_WRITE_FAILURES  3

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
static uint64_t hits, misses, writebacks;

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
        writebacks++;
    } else {
        b->disk->io_errors++;
    }
    bool give_up = err < 0 && ++b->write_failures >= MAX_WRITE_FAILURES;
    if (err == 0 || give_up) {
        b->dirty = false;
        b->write_failures = 0;
        list_remove(&b->dirty_node);
        dirty_count--;
    }
    mutex_unlock(&cache_lock);
    if (err < 0)
        klog_warn("%s: write error at sector %lu: %s%s", b->disk->name,
                b->index * SECTORS_PER_BLOCK, error_name(err),
                give_up ? " - giving up, data lost" : " - will retry");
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
                                     bool will_overwrite, int *error)
{
    struct cache_block *b;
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
            for (struct list_node *n = lru.prev; n != &lru; n = n->prev) {
                struct cache_block *c = list_entry(n, struct cache_block, lru_node);
                if (c->users == 0) {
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

/* The one loop behind block_read and block_write: walk the range block by
 * block (the first and last may be partial). */
static int transfer(struct block_device *dev, uint64_t lba, size_t count,
                    void *read_buffer, const void *write_buffer)
{
    sched_assert_may_block();
    int err = check_range(dev, lba, count);
    if (err < 0)
        return err;
    if (write_buffer != NULL && dev->read_only)
        return -EROFS;

    struct block_device *disk = disk_of(dev);
    uint64_t sector = lba + (dev->parent ? dev->start : 0);
    size_t done = 0;
    while (done < count) {
        uint64_t index = sector / SECTORS_PER_BLOCK;
        size_t offset = (size_t)(sector % SECTORS_PER_BLOCK);
        size_t chunk = SECTORS_PER_BLOCK - offset;
        if (chunk > count - done)
            chunk = count - done;
        bool whole = write_buffer != NULL && offset == 0 &&
                     chunk == sectors_in_block(disk, index);

        struct cache_block *b = get_block(disk, index, whole, &err);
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

int block_sync(struct block_device *dev)
{
    sched_assert_may_block();
    struct block_device *disk = dev ? disk_of(dev) : NULL;
    int result = 0;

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
        if (b->dirty && write_to_disk(b) < 0) {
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

    /* Then make the disks' own caches permanent. */
    mutex_lock(&devices_lock);
    list_for_each(node, &devices) {
        struct block_device *d = list_entry(node, struct block_device, node);
        if (d->parent == NULL && (disk == NULL || d == disk) && d->ops->flush &&
            d->ops->flush(d) < 0)
            result = -EIO;
    }
    mutex_unlock(&devices_lock);
    return result;
}

/* The flusher: writes dirty data every few seconds, so a crash or power
 * cut loses at most that much. */
static int flusher_main(void *argument)
{
    (void)argument;
    for (;;) {
        thread_sleep_ms(FLUSH_INTERVAL_MS);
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
    mutex_unlock(&cache_lock);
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
    struct thread *t = thread_create("disk flusher", flusher_main, NULL);
    if (t == NULL)
        panic("block_init: can't start the flusher thread");
    thread_detach(t);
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
        list_node_init(&dev->node);
        dev->users = 0;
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
    return result;
}

struct block_device *block_find(const char *name)
{
    mutex_lock(&devices_lock);
    struct block_device *d = find_locked(name);
    mutex_unlock(&devices_lock);
    return d;
}

size_t block_list(struct block_device **out, size_t max)
{
    size_t count = 0;
    mutex_lock(&devices_lock);
    list_for_each(node, &devices) {
        if (count < max)
            out[count] = list_entry(node, struct block_device, node);
        count++;
    }
    mutex_unlock(&devices_lock);
    return count < max ? count : max;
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
    list_for_each_safe(node, &devices) {
        struct block_device *d = list_entry(node, struct block_device, node);
        if (d->parent == disk) {
            list_remove(&d->node);
            kfree(d);
        }
    }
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
    int err = in_use_locked(dev) ? -EBUSY : remove_partitions_locked(dev);
    if (err == 0)
        list_remove(&dev->node);
    mutex_unlock(&devices_lock);
    if (err == 0)
        discard_disk_blocks(dev);
    return err;
}
