/*
 * block_bench.c - benchmarks of the block layer (src/block): the cache,
 * its read-ahead and clustered writes, and encrypted volumes. Step one of
 * G5 in the gardening pass (PLAN.md, docs/BENCHMARKS.md): the "before" of
 * every change to src/block.
 *
 *   block        a 4 KiB read of a cached block; of an uncached one (no
 *                read-ahead: every other block); 64 KiB calls reading
 *                front to back (read-ahead and clustered reads at work);
 *                random 4 KiB reads over four times the cache; a 4 KiB
 *                write and block_sync (a small save); 1 MiB written in
 *                4 KiB calls, then one block_sync (clustered write-back);
 *                cached and random 4 KiB reads from 1 and 4 threads at
 *                once (the cache's locks, K376); and the "model load": the whole
 *                256 MiB disk read in 1 MiB calls, as a large file (an AI
 *                model, docs/AI.md) is streamed.
 *   block.crypt  the same through an encrypted volume (block/crypt.c):
 *                64 KiB calls written (each pass synced) and read; random
 *                4 KiB reads from 1 and 4 threads; and crypt_open with
 *                CRYPT_ITERATIONS, the PBKDF2 wait at every login.
 *
 * Everything runs on RAM disks (ramdisk.c), so the numbers are the block
 * layer's and the processor's, not QEMU's disk emulation's. A RAM disk
 * is still a disk with a cache in front of it: the code measured is the
 * code a real disk goes through, minus the hardware.
 *
 * HOW A READ IS MADE TO MISS
 * The cache reuses its least recently used blocks first (block.c,
 * REUSING BLOCKS: a CLOCK, where a block read only once is never given a
 * second chance) and holds up to 64 MiB (block_init: an eighth of the free
 * RAM). Reading forward in a cycle over a disk larger than the cache
 * misses every time: each block was pushed out long before the cycle
 * comes back to it. So every case that wants
 * misses first reads one cache's worth sequentially (fill_cache: the cache
 * then holds exactly that range and nothing else) and then reads forward
 * from where that ended. No case empties the cache (block_cache_drop_clean)
 * to make room: a running system's cache is full, and a miss there costs
 * reusing the oldest block, not allocating a new one.
 *
 * Results that are throughputs come as the time per MiB (judged, like
 * every time) and in MiB/s (a value, from the median), with
 * the number of commands the RAM disk's driver received per MiB - the
 * measure of how well read-ahead and clustering combine requests.
 */
#include "test/kbench.h"
#include "block/block.h"
#include "block/crypt.h"
#include "mm/kheap.h"
#include "mm/pmm.h"
#include "mm/memory.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"

#define BLOCK_BYTES     4096u
#define BLOCK_SECTORS   (BLOCK_BYTES / SECTOR_SIZE)
#define MIB_SECTORS     2048u                   /* 1 MiB in sectors        */
#define CALL_64K        128u                    /* 64 KiB in sectors       */
#define DISK_MIB        256u                    /* the block suite's disk  */
#define VOLUME_MIB      128u                    /* block.crypt's data      */
#define WRITE_SPAN      (16u * 256u)            /* 16 MiB, in blocks: where
                                                 * the block suite writes  */
#define THREADS         4
#define OPEN_SAMPLES    3                       /* a few seconds each      */
#define MARGIN_PAGES    (32u * 256u)            /* 32 MiB left for others  */
#define PASSWORD        "kbench volume password"

/* ------------------------------------------- the RAM disk, counted -- */

/*
 * The RAM disk's driver, with every command it gets counted: how many
 * commands a MiB of reading or writing became is the number read-ahead
 * and clustering exist to make small. The block layer sees a driver like
 * any other; the counts are kept by the bench alone.
 */
static const struct block_ops *ram_ops;         /* ramdisk.c's own         */
static uint64_t driver_reads, driver_writes;    /* atomic                  */

static int counted_read(struct block_device *dev, uint64_t lba, size_t count, void *buffer)
{
    __atomic_add_fetch(&driver_reads, 1, __ATOMIC_RELAXED);
    return ram_ops->read(dev, lba, count, buffer);
}

static int counted_write(struct block_device *dev, uint64_t lba, size_t count,
                         const void *buffer)
{
    __atomic_add_fetch(&driver_writes, 1, __ATOMIC_RELAXED);
    return ram_ops->write(dev, lba, count, buffer);
}

static const struct block_ops counted_ops = {
    .read = counted_read,
    .write = counted_write,
};

static uint64_t driver_commands(void)
{
    return __atomic_load_n(&driver_reads, __ATOMIC_RELAXED) +
           __atomic_load_n(&driver_writes, __ATOMIC_RELAXED);
}

/* Enough free RAM for a disk of `mib` MiB, a full cache and the rest of
 * the kernel? Says why not. */
static bool memory_for(struct kbench_context *kb, uint64_t mib)
{
    struct pmm_stats pmm;
    struct block_cache_stats cache;
    pmm_get_stats(&pmm);
    block_cache_stats(&cache);
    uint64_t cache_room = cache.max_blocks > cache.blocks ? cache.max_blocks - cache.blocks : 0;
    uint64_t need = mib * 256 + cache_room + MARGIN_PAGES;
    if (pmm.free_pages >= need)
        return true;
    kbench_fail(kb, "a %lu MiB RAM disk and a full cache need %lu MiB free, %lu MiB are "
                "(BENCH_MEM)", mib, need >> 8, pmm.free_pages >> 8);
    return false;
}

/* A registered RAM disk of `mib` MiB with counted commands, nobody
 * mounting it; with `pattern` its every page written first (straight to
 * the driver, around the cache), so reads copy real data. NULL after
 * kbench_fail. */
static struct block_device *disk_make(struct kbench_context *kb, const char *name,
                                      uint64_t mib, const uint8_t *pattern)
{
    struct block_device *dev = ramdisk_create(name, mib * MIB_SECTORS);
    if (dev == NULL) {
        kbench_fail(kb, "%s: no memory for a %lu MiB RAM disk", name, mib);
        return NULL;
    }
    /* The wrapper forwards only read and write: a driver that grows a
     * flush or a shutdown must be forwarded too, not silently dropped. */
    if (dev->ops->flush != NULL || dev->ops->shutdown != NULL) {
        ramdisk_destroy(dev);
        kbench_fail(kb, "the RAM disk's driver has a flush or shutdown now; "
                    "block_bench.c's counted_ops must forward it");
        return NULL;
    }
    ram_ops = dev->ops;
    dev->ops = &counted_ops;
    dev->ejected = true;                /* the disk service leaves it alone */
    int err = 0;
    for (uint64_t m = 0; pattern != NULL && err == 0 && m < mib; m++)
        err = ram_ops->write(dev, m * MIB_SECTORS, MIB_SECTORS, pattern);
    if (err == 0)
        err = block_register(dev);
    if (err < 0) {
        dev->ops = ram_ops;
        ramdisk_destroy(dev);
        kbench_fail(kb, "%s: setting up the RAM disk: %s", name, error_name(err));
        return NULL;
    }
    return dev;
}

/* Unregister (the cache's copies go) and free it. */
static void disk_drop(struct kbench_context *kb, struct block_device *dev)
{
    int err = block_unregister(dev);
    if (err < 0) {
        /* Still in use: freeing it would leave the user a dangling
         * pointer. Kept (a leak, reported) - a bug in this file. */
        kbench_fail(kb, "%s: can't unregister the RAM disk: %s", dev->name, error_name(err));
        return;
    }
    dev->ops = ram_ops;
    ramdisk_destroy(dev);
}

/* ------------------------------------------------- the measurements -- */

struct per_thread {
    uint64_t random;                    /* xorshift state                */
    uint8_t *buffer;                    /* 4 KiB                         */
} __attribute__((aligned(64)));         /* a cache line each             */

struct bench {
    struct kbench_context *kb;
    struct block_device *dev;           /* what is measured: the RAM disk
                                         * or the volume on one          */
    uint64_t blocks;                    /* its size in 4 KiB blocks      */
    uint64_t write_span;                /* blocks written: [0, this)     */
    uint64_t seq_block;                 /* the sequential stream's next  */
    uint64_t stride_block;              /* read_miss's next              */
    uint64_t write_block;               /* the writes' next              */
    unsigned copies;                    /* cache blocks per block read:
                                         * 1 (through a volume too, since
                                         * K378: before, 2 - its plain
                                         * copy and the disk's encrypted
                                         * one)                          */
    uint8_t *buffer;                    /* 1 MiB                         */
    struct per_thread thread[THREADS];
    int error;                          /* the first failure (atomic)    */
};

static void note_error(struct bench *b, int err)
{
    int none = 0;
    __atomic_compare_exchange_n(&b->error, &none, err, false, __ATOMIC_RELAXED,
                                __ATOMIC_RELAXED);
}

static bool failed(struct bench *b)
{
    return __atomic_load_n(&b->error, __ATOMIC_RELAXED) != 0;
}

/* After a measurement: did any operation in it fail? */
static bool check(struct bench *b, const char *label)
{
    int err = __atomic_load_n(&b->error, __ATOMIC_RELAXED);
    if (err == 0)
        return true;
    kbench_fail(b->kb, "%s: %s", label, error_name(err));
    __atomic_store_n(&b->error, 0, __ATOMIC_RELAXED);
    return false;
}

static uint64_t next_random(uint64_t *state)
{
    uint64_t x = *state;                /* xorshift64*: cheap, and enough */
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 0x2545F4914F6CDD1Dull;
}

/* `mib` MiB read front to back in calls of `call` sectors, continuing the
 * sequential stream (and wrapping at the end of the device). */
static int read_sequential(struct bench *b, uint64_t mib, size_t call)
{
    for (uint64_t done = 0; done < mib * MIB_SECTORS; done += call) {
        if ((b->seq_block * BLOCK_SECTORS) + call > b->dev->sectors)
            b->seq_block = 0;
        int err = block_read(b->dev, b->seq_block * BLOCK_SECTORS, call, b->buffer);
        if (err < 0)
            return err;
        b->seq_block += call / BLOCK_SECTORS;
    }
    return 0;
}

/* `mib` MiB written in calls of `call` sectors over [0, write_span), then
 * one block_sync: the data is on the disk under the cache. */
static int write_and_sync(struct bench *b, uint64_t mib, size_t call)
{
    for (uint64_t done = 0; done < mib * MIB_SECTORS; done += call) {
        if ((b->write_block * BLOCK_SECTORS) + call > b->write_span * BLOCK_SECTORS)
            b->write_block = 0;
        int err = block_write(b->dev, b->write_block * BLOCK_SECTORS, call, b->buffer);
        if (err < 0)
            return err;
        b->write_block += call / BLOCK_SECTORS;
    }
    return block_sync(b->dev);
}

/* Read one cache's worth sequentially (divided by `copies`): the cache
 * then holds that range alone, and the stream goes on past it into blocks
 * it doesn't hold. */
static bool fill_cache(struct bench *b, const char *label)
{
    struct block_cache_stats cache;
    block_cache_stats(&cache);
    uint64_t bytes = cache.max_blocks * BLOCK_BYTES / b->copies;
    uint64_t mib = (bytes + (1u << 20) - 1) >> 20;
    int err = read_sequential(b, mib, MIB_SECTORS);
    if (err < 0)
        kbench_fail(b->kb, "%s: filling the cache: %s", label, error_name(err));
    return err == 0;
}

/*
 * A throughput: `samples` passes of `mib` MiB each (run, in calls of
 * `call` sectors), each timed. Reported as the time per MiB (judged), in
 * MiB/s from the median (LABEL_MiB_per_s) and as the driver's commands
 * per MiB (LABEL_commands).
 */
static void measure_mib(struct bench *b, const char *label,
                        int (*run)(struct bench *b, uint64_t mib, size_t call),
                        uint64_t mib, size_t call, unsigned samples)
{
    uint64_t ps[KBENCH_SAMPLES_MAX];
    if (samples == 0 || samples > KBENCH_SAMPLES_MAX) {
        kbench_fail(b->kb, "%s: %u samples", label, samples);
        return;
    }
    uint64_t commands = driver_commands();
    for (unsigned s = 0; s < samples; s++) {
        uint64_t start = kbench_now_ns();
        int err = run(b, mib, call);
        uint64_t took = kbench_now_ns() - start;
        if (err < 0) {
            kbench_fail(b->kb, "%s: %s", label, error_name(err));
            return;
        }
        ps[s] = took * 1000 / mib;
    }
    commands = driver_commands() - commands;
    kbench_time_samples(b->kb, label, ps, samples, mib);    /* sorts ps */
    char name[64];
    uint64_t median = ps[samples / 2];
    if (median > 0) {
        ksnprintf(name, sizeof name, "%s_MiB_per_s", label);
        kbench_value(b->kb, name, "MiB_per_s", 1000000000000ull / median);
    }
    ksnprintf(name, sizeof name, "%s_commands", label);
    kbench_value(b->kb, name, "per_MiB", (commands + samples * mib / 2) / (samples * mib));
}

/* -------------------------------------------- single 4 KiB operations -- */

static void read_hit(void *arg, uint64_t n)
{
    struct bench *b = arg;
    for (uint64_t i = 0; i < n && !failed(b); i++) {
        int err = block_read(b->dev, 0, BLOCK_SECTORS, b->buffer);
        if (err < 0)
            note_error(b, err);
    }
}

/* Every other block, going forward: never where the last read ended, so
 * read-ahead stays out of it and each read is one miss, one command. */
static void read_miss(void *arg, uint64_t n)
{
    struct bench *b = arg;
    for (uint64_t i = 0; i < n && !failed(b); i++) {
        if (b->stride_block >= b->blocks)
            b->stride_block = 1;        /* odd blocks this time round */
        int err = block_read(b->dev, b->stride_block * BLOCK_SECTORS, BLOCK_SECTORS, b->buffer);
        if (err < 0)
            note_error(b, err);
        b->stride_block += 2;
    }
}

static void read_random(void *arg, uint64_t n)
{
    struct bench *b = arg;
    for (uint64_t i = 0; i < n && !failed(b); i++) {
        uint64_t block = next_random(&b->thread[0].random) % b->blocks;
        int err = block_read(b->dev, block * BLOCK_SECTORS, BLOCK_SECTORS, b->buffer);
        if (err < 0)
            note_error(b, err);
    }
}

/* A small save: one block written and made permanent. */
static void write_sync(void *arg, uint64_t n)
{
    struct bench *b = arg;
    for (uint64_t i = 0; i < n && !failed(b); i++) {
        b->write_block = (b->write_block + 1) % b->write_span;
        int err = block_write(b->dev, b->write_block * BLOCK_SECTORS, BLOCK_SECTORS, b->buffer);
        if (err == 0)
            err = block_sync(b->dev);
        if (err < 0)
            note_error(b, err);
    }
}

/* Each thread its own cached block. */
static void read_hit_parallel(void *arg, unsigned thread, uint64_t n)
{
    struct bench *b = arg;
    struct per_thread *t = &b->thread[thread];
    for (uint64_t i = 0; i < n && !failed(b); i++) {
        int err = block_read(b->dev, thread * BLOCK_SECTORS, BLOCK_SECTORS, t->buffer);
        if (err < 0)
            note_error(b, err);
    }
}

static void read_random_parallel(void *arg, unsigned thread, uint64_t n)
{
    struct bench *b = arg;
    struct per_thread *t = &b->thread[thread];
    for (uint64_t i = 0; i < n && !failed(b); i++) {
        uint64_t block = next_random(&t->random) % b->blocks;
        int err = block_read(b->dev, block * BLOCK_SECTORS, BLOCK_SECTORS, t->buffer);
        if (err < 0)
            note_error(b, err);
    }
}

/* The share of the cache's lookups that hit while `fn` ran, in percent. */
static uint64_t hit_percent(const struct block_cache_stats *before)
{
    struct block_cache_stats after;
    block_cache_stats(&after);
    uint64_t hits = after.hits - before->hits, misses = after.misses - before->misses;
    return hits + misses == 0 ? 0 : hits * 100 / (hits + misses);
}

static void random_parallel(struct bench *b, const char *one, const char *four)
{
    if (fill_cache(b, one)) {
        kbench_parallel(b->kb, one, 1, read_random_parallel, b);
        check(b, one);
    }
    if (fill_cache(b, four)) {
        kbench_parallel(b->kb, four, THREADS, read_random_parallel, b);
        check(b, four);
    }
}

/* ----------------------------------------------------- set up, end -- */

/* The bench's buffers: 1 MiB (with a pattern: what is written) and a
 * page per thread. False after kbench_fail. */
static bool bench_begin(struct bench *b, struct kbench_context *kb)
{
    memset(b, 0, sizeof *b);
    b->kb = kb;
    b->copies = 1;
    b->buffer = kmalloc(MIB_SECTORS * SECTOR_SIZE);
    bool ok = b->buffer != NULL;
    for (unsigned i = 0; i < THREADS; i++) {
        b->thread[i].random = 0x9E3779B97F4A7C15ull * (i + 1);
        b->thread[i].buffer = ok ? kmalloc(BLOCK_BYTES) : NULL;
        ok = ok && b->thread[i].buffer != NULL;
    }
    if (!ok) {
        for (unsigned i = 0; i < THREADS; i++)
            kfree(b->thread[i].buffer);
        kfree(b->buffer);
        kbench_fail(kb, "no memory for the buffers");
        return false;
    }
    for (size_t i = 0; i < MIB_SECTORS * SECTOR_SIZE; i++)
        b->buffer[i] = (uint8_t)(i * 7 + (i >> 12) + 1);
    return true;
}

static void bench_end(struct bench *b)
{
    for (unsigned i = 0; i < THREADS; i++)
        kfree(b->thread[i].buffer);
    kfree(b->buffer);
}

/* ------------------------------------------------------- the suites -- */

KBENCH(block)
{
    struct block_cache_stats cache;
    block_cache_stats(&cache);
    kbench_value(kb, "cache_size", "MiB", cache.max_blocks * BLOCK_BYTES >> 20);
    /* A cycle over the disk must push out what it read: twice the cache
     * at least (block_init caps it at 64 MiB). */
    if (cache.max_blocks * BLOCK_BYTES * 2 > (uint64_t)DISK_MIB << 20) {
        kbench_fail(kb, "the cache (%lu blocks) is over half of the %u MiB disk: "
                    "reads would hit", cache.max_blocks, DISK_MIB);
        return;
    }
    struct bench b;
    if (!bench_begin(&b, kb))
        return;
    if (!memory_for(kb, DISK_MIB)) {
        bench_end(&b);
        return;
    }
    b.dev = disk_make(kb, "kbench0", DISK_MIB, b.buffer);
    if (b.dev == NULL) {
        bench_end(&b);
        return;
    }
    b.blocks = b.dev->sectors / BLOCK_SECTORS;
    b.write_span = WRITE_SPAN;

    kbench_time(kb, "read_4k_hit", read_hit, &b);
    check(&b, "read_4k_hit");

    if (fill_cache(&b, "read_4k_miss")) {
        b.stride_block = b.seq_block;
        struct block_cache_stats before;
        block_cache_stats(&before);
        kbench_time(kb, "read_4k_miss", read_miss, &b);
        uint64_t hit = hit_percent(&before);
        if (check(&b, "read_4k_miss") && hit > 1)
            kbench_fail(kb, "read_4k_miss: %lu %% of the reads hit the cache", hit);
    }

    if (fill_cache(&b, "seq_read_64k"))
        measure_mib(&b, "seq_read_64k", read_sequential, 64, CALL_64K, 5);

    if (fill_cache(&b, "read_4k_random")) {
        struct block_cache_stats before;
        block_cache_stats(&before);
        kbench_time(kb, "read_4k_random", read_random, &b);
        kbench_value(kb, "read_4k_random_hits", "percent", hit_percent(&before));
        check(&b, "read_4k_random");
    }

    kbench_time(kb, "write_4k_sync", write_sync, &b);
    check(&b, "write_4k_sync");
    measure_mib(&b, "write_1m_in_4k_then_sync", write_and_sync, 1, BLOCK_SECTORS, 21);

    kbench_parallel(kb, "read_4k_hit_1_thread", 1, read_hit_parallel, &b);
    check(&b, "read_4k_hit_1_thread");
    kbench_parallel(kb, "read_4k_hit_4_threads", THREADS, read_hit_parallel, &b);
    check(&b, "read_4k_hit_4_threads");
    random_parallel(&b, "read_4k_random_1_thread", "read_4k_random_4_threads");

    /* The model load: the whole disk, four times the cache, front to back. */
    if (fill_cache(&b, "model_load_1m"))
        measure_mib(&b, "model_load_1m", read_sequential, DISK_MIB, MIB_SECTORS, 3);

    disk_drop(kb, b.dev);
    bench_end(&b);
}

KBENCH(block_crypt)
{
    struct block_cache_stats cache;
    block_cache_stats(&cache);
    /* A block read through the volume is cached once, plain (its
     * encrypted copy goes past the disk's cache since K378): the volume
     * must be larger than the cache for a cycle over it to miss. */
    if (cache.max_blocks * BLOCK_BYTES > (uint64_t)VOLUME_MIB << 20) {
        kbench_fail(kb, "the cache (%lu blocks) is over the %u MiB volume: reads would hit",
                    cache.max_blocks, VOLUME_MIB);
        return;
    }
    struct bench b;
    if (!bench_begin(&b, kb))
        return;
    uint64_t disk_mib = VOLUME_MIB + CRYPT_DATA_OFFSET / MIB_SECTORS;
    /* Written all over first (crypt_create then wipes the header and the
     * first and last MiB of data): reads decrypt real data, and the
     * measured writes don't allocate the RAM disk's pages. */
    struct block_device *under = memory_for(kb, disk_mib)
                                 ? disk_make(kb, "kbcrypt0d", disk_mib, b.buffer) : NULL;
    if (under == NULL) {
        bench_end(&b);
        return;
    }
    /* The volume with a slot at the default count: crypt_open below pays
     * what a login pays. Making it pays that once too. */
    struct crypt_volume *v = NULL;
    int err = crypt_create(under, "kbench", PASSWORD, 0, "kbcrypt0", &v);
    if (err < 0) {
        kbench_fail(kb, "crypt_create: %s", error_name(err));
        disk_drop(kb, under);
        bench_end(&b);
        return;
    }
    struct crypt_info info;
    crypt_get_info(v, &info);
    kbench_value(kb, "aes_ni", "yes_1_no_0", info.hardware ? 1 : 0);
    b.dev = crypt_device(v);
    b.blocks = b.dev->sectors / BLOCK_SECTORS;
    b.write_span = b.blocks;
    b.copies = 1;                       /* K378: was 2 */

    /* Without AES-NI (QEMU's default processor) AES runs in software at
     * a few MiB/s: passes of 8 and 16 MiB keep the suite near a minute. */
    measure_mib(&b, "seq_write_64k_then_sync", write_and_sync, 8, CALL_64K, 5);
    if (fill_cache(&b, "seq_read_64k"))
        measure_mib(&b, "seq_read_64k", read_sequential, 16, CALL_64K, 5);
    /* The cache is full and holds none of the next blocks: no new fill. */
    kbench_parallel(kb, "read_4k_random_1_thread", 1, read_random_parallel, &b);
    check(&b, "read_4k_random_1_thread");
    kbench_parallel(kb, "read_4k_random_4_threads", THREADS, read_random_parallel, &b);
    check(&b, "read_4k_random_4_threads");
    err = crypt_close(v);
    if (err < 0) {
        /* Still registered and holding `under`: nothing below may go. */
        kbench_fail(kb, "crypt_close: %s", error_name(err));
        bench_end(&b);
        return;
    }

    /* The login: the slot's PBKDF2 at CRYPT_ITERATIONS, the header read
     * and the volume's disk registered; closed again after each. */
    kbench_value(kb, "open_iterations", "rounds", CRYPT_ITERATIONS);
    uint64_t ps[OPEN_SAMPLES];
    unsigned samples = 0;
    for (; samples < OPEN_SAMPLES; samples++) {
        uint64_t start = kbench_now_ns();
        err = crypt_open(under, "kbench", PASSWORD, "kbcrypt0", &v);
        uint64_t took = kbench_now_ns() - start;
        if (err == 0)
            err = crypt_close(v);
        if (err < 0) {
            kbench_fail(kb, "crypt_open: %s", error_name(err));
            break;
        }
        ps[samples] = took * 1000;
    }
    if (samples == OPEN_SAMPLES) {
        kbench_time_samples(kb, "open_default_iterations", ps, samples, 1);
        kbench_value(kb, "open_default_iterations_ms", "ms", ps[samples / 2] / 1000000000ull);
    }
    disk_drop(kb, under);
    bench_end(&b);
}
