/*
 * fs_bench.c - benchmarks of the file systems (src/fs) through the VFS:
 * what programs do with files, on each kind of volume Kovalen writes.
 * Step one of G5 part 2 in the gardening pass (PLAN.md, docs/BENCHMARKS.md):
 * the "before" of every change to src/fs.
 *
 *   fs.ramfs   the RAM file system (/tmp): the VFS's own cost, no disk
 *   fs.fat32   a FAT32 volume (fat_format) on a 512 MiB RAM disk
 *   fs.exfat   an exFAT volume (4 KiB clusters, ktest_make_exfat) on one
 *   fs.ext4    an ext4 volume (ext4_format: 4 KiB blocks, the journal)
 *   folders.*  large folders on the same four (select with KBENCH=folders)
 *
 * fs.KIND measures, on its volume:
 *  - small files in one folder, in batches of BATCH (each sample starts
 *    from an empty folder): create and close an empty file; create, write
 *    4 KiB and close; rename; unlink. Per operation.
 *  - a 4 KiB write and vfs_file_sync (a small save made permanent).
 *  - stat in a folder of 1,000 entries (16 names spread over the folder
 *    per sample). Making the folder is reported too (a value: the time
 *    per create while it fills).
 *  - 64 MiB written front to back in 64 KiB calls, then synced, into a new
 *    file; and read back in 64 KiB calls from a cold start.
 *  - the "model load" (docs/AI.md), on FAT32 and ext4: one 256 MiB file
 *    read start to end in 1 MiB calls from a cold start.
 * folders.KIND: stat in folders of 10,000 (and 100,000 on ramfs and
 * ext4) entries, and a whole listing of the 10,000 (see the suites at the
 * end for why the sizes are what they are).
 *
 * COLD READS
 * A read "from a cold start" finds nothing of the file in RAM: before each
 * sample the volume is unmounted (its idle page caches go: mm/page_cache.h),
 * its disk taken out of the device list and put back (the block cache's
 * copies go: block_unregister) and mounted again - what a reboot or a
 * re-plug does. So the read pays the driver, the block layer and the RAM
 * disk's copy, the way a first read after boot does. The RAM file system
 * has no cold start (its files are RAM): its reads are memory copies.
 *
 * NAMES
 * The small files are named B0000001, F0000001...: eight upper-case
 * characters, a valid FAT short name, so FAT32 stores no long-name
 * entries and makes no ~N alias for them. With long names FAT's costs
 * would grow (more entries per file, the alias search); this suite
 * measures the directory code, not the alias rule.
 *
 * Every return is checked; a failure ends the case with kbench_fail. The
 * suite leaves nothing behind: every file and folder it made is deleted,
 * the volume unmounted, its RAM disk unregistered and destroyed.
 */
#include "test/kbench.h"
#include "test/ktest_disk.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/ext4.h"
#include "fs/storage.h"
#include "block/block.h"
#include "abi/file.h"
#include "mm/kheap.h"
#include "mm/pmm.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"

#define MOUNT         "/tmp/kbfs"           /* where a disk volume goes      */
#define RAMFS_ROOT    "/tmp/kbfs-ram"       /* fs.ramfs's own folder         */
#define DISK_MIB      512u                  /* each disk volume's size       */
#define MIB_SECTORS   2048u
#define BATCH         100u                  /* small files per sample        */
#define BATCH_SAMPLES 11u
#define SYNC_FILE_KIB 1024u                 /* write_4k_fsync's file         */
#define SEQ_MIB       64u
#define MODEL_MIB     256u
#define CALL_64K      (64u << 10)
#define CALL_1M       (1u << 20)
#define BIG_SAMPLES   3u                    /* the 64 and 256 MiB passes     */
#define MARGIN_PAGES  (64u * 256u)          /* 64 MiB left for the rest      */
#define LIST_SIZE     10000u                /* the listed folder             */

enum kind { KIND_RAMFS, KIND_FAT32, KIND_EXFAT, KIND_EXT4 };

struct fsb {
    struct kbench_context *kb;
    enum kind kind;
    struct block_device *dev;               /* NULL on ramfs               */
    const char *root;                       /* the volume's top, as a path */
    uint8_t *buffer;                        /* 1 MiB, a pattern            */
    uint32_t disk_mib;                      /* the RAM disk's size         */
    struct vfs_file *sync_file;             /* write_4k_fsync's            */
    uint32_t sync_block;
    const char *folder;                     /* stat's folder               */
    uint32_t folder_size;
    uint8_t page[4096];
};

/* ----------------------------------------------------------- helpers -- */

/* "ROOT/SUB/Pnnnnnnn" (sub NULL: "ROOT/Pnnnnnnn"). */
static void name_of(const struct fsb *b, char *out, const char *sub, char prefix, uint32_t i)
{
    if (sub != NULL)
        ksnprintf(out, FILE_PATH_MAX, "%s/%s/%c%07u", b->root, sub, prefix, i);
    else
        ksnprintf(out, FILE_PATH_MAX, "%s/%c%07u", b->root, prefix, i);
}

static void path_of(const struct fsb *b, char *out, const char *name)
{
    ksnprintf(out, FILE_PATH_MAX, "%s/%s", b->root, name);
}

/* Write `size` bytes (in calls of `call`) of the pattern to the open
 * file, from its current position. */
static int write_all(struct fsb *b, struct vfs_file *f, uint64_t size, size_t call)
{
    for (uint64_t done = 0; done < size; done += call) {
        size_t n = size - done < call ? (size_t)(size - done) : call;
        /* `call` divides 1 MiB: a call never runs past the pattern. */
        long w = vfs_write(f, b->buffer + done % CALL_1M, n);
        if (w < 0)
            return (int)w;
        if ((size_t)w != n)
            return -EIO;
    }
    return 0;
}

/* A new file of `size` bytes of the pattern, synced. */
static int make_file(struct fsb *b, const char *path, uint64_t size, size_t call)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    err = write_all(b, f, size, call);
    if (err == 0)
        err = vfs_file_sync(f);
    vfs_close(f);
    return err;
}

/* Do `size` bytes read at file offset `offset` hold the pattern (the byte
 * at offset p is buffer[p % 1 MiB])? */
static bool pattern_matches(const struct fsb *b, uint64_t offset, const uint8_t *got, size_t size)
{
    while (size > 0) {
        size_t at = (size_t)(offset % CALL_1M);
        size_t n = CALL_1M - at < size ? CALL_1M - at : size;
        if (memcmp(got, b->buffer + at, n) != 0)
            return false;
        got += n;
        offset += n;
        size -= n;
    }
    return true;
}

/* Read the whole file in calls of `call` bytes: its size must be `size`.
 * The first and last call's bytes are checked against the pattern, so a
 * driver that returns the wrong data can't measure fast. */
static int read_all(struct fsb *b, const char *path, uint64_t size, size_t call)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_READ, &f);
    if (err < 0)
        return err;
    uint64_t done = 0;
    while (err == 0) {
        long r = vfs_read(f, b->buffer + CALL_1M, call);
        if (r < 0) {
            err = (int)r;
        } else if (r == 0) {
            break;
        } else {
            if ((done == 0 || done + (uint64_t)r == size) &&
                !pattern_matches(b, done, b->buffer + CALL_1M, (size_t)r))
                err = -EPROTO;               /* wrong bytes back */
            done += (uint64_t)r;
        }
    }
    vfs_close(f);
    if (err == 0 && done != size)
        err = -EIO;
    return err;
}

/* ------------------------------------------------------- the volume -- */

static const char *kind_name(enum kind k)
{
    return k == KIND_RAMFS ? "ramfs" : k == KIND_FAT32 ? "FAT32" : k == KIND_EXFAT ? "exFAT"
                                                                                     : "ext4";
}

/* Free RAM for a disk volume (up to DISK_MIB written), a full block cache
 * and the rest? Says why not. */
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
    kbench_fail(kb, "%lu MiB of files, a full cache and the rest need %lu MiB free, %lu MiB "
                "are (BENCH_MEM)", mib, need >> 8, pmm.free_pages >> 8);
    return false;
}

/* The volume made and mounted (fs.ramfs: its folder made). False after
 * kbench_fail, with nothing left behind. */
static bool volume_make(struct fsb *b)
{
    if (b->kind == KIND_RAMFS) {
        b->root = RAMFS_ROOT;
        int err = vfs_mkdir(RAMFS_ROOT);
        if (err < 0) {
            kbench_fail(b->kb, "mkdir %s: %s", RAMFS_ROOT, error_name(err));
            return false;
        }
        return true;
    }
    b->root = MOUNT;
    b->dev = ramdisk_create("kbfs0", (uint64_t)b->disk_mib * MIB_SECTORS);
    if (b->dev == NULL) {
        kbench_fail(b->kb, "no memory for a %u MiB RAM disk", b->disk_mib);
        return false;
    }
    /* "Ejected": a USB stick plugged in meanwhile makes the kernel mount
     * every volume it finds; this one only by hand, here. */
    b->dev->ejected = true;
    int err = 0;
    const char *step = "making the volume";
    if (b->kind == KIND_EXFAT) {
        struct ktest_exfat_layout layout;
        err = ktest_make_exfat(b->dev, 12, "KBENCH", &layout);
    }
    bool registered = false;
    if (err == 0) {
        step = "block_register";
        err = block_register(b->dev);
        registered = err == 0;
    }
    if (err == 0 && b->kind == KIND_FAT32) {
        step = "fat_format";
        err = fat_format(b->dev, "KBENCH");
    }
    if (err == 0 && b->kind == KIND_EXT4) {
        step = "ext4_format";
        err = ext4_format(b->dev, "KBENCH");
    }
    if (err == 0) {
        step = "storage_mount";
        err = storage_mount(b->dev, MOUNT, NULL);
    }
    if (err == 0)
        return true;
    kbench_fail(b->kb, "%s volume: %s: %s", kind_name(b->kind), step, error_name(err));
    vfs_rmdir(MOUNT);
    if (!registered || block_unregister(b->dev) == 0)
        ramdisk_destroy(b->dev);                /* else kept: in use (a leak) */
    b->dev = NULL;
    return false;
}

static void volume_drop(struct fsb *b)
{
    if (b->kind == KIND_RAMFS) {
        int err = vfs_rmdir(RAMFS_ROOT);
        if (err < 0)
            kbench_fail(b->kb, "rmdir %s: %s", RAMFS_ROOT, error_name(err));
        return;
    }
    if (b->dev == NULL)
        return;
    int err = storage_unmount(MOUNT);
    if (err < 0 && err != -EINVAL) {
        /* Still mounted: the disk can't go. Kept (a leak, reported). */
        kbench_fail(b->kb, "unmounting %s: %s", MOUNT, error_name(err));
        return;
    }
    vfs_rmdir(MOUNT);
    err = block_unregister(b->dev);
    if (err < 0) {
        kbench_fail(b->kb, "unregistering the RAM disk: %s", error_name(err));
        return;
    }
    ramdisk_destroy(b->dev);
    b->dev = NULL;
}

/* Nothing of the volume in RAM: unmounted (its page caches go), its disk
 * out of the device list and back (the block cache's copies go), mounted
 * again. Nothing on fs.ramfs. */
static int volume_cold(struct fsb *b)
{
    if (b->kind == KIND_RAMFS)
        return 0;
    int err = storage_unmount(MOUNT);
    if (err == 0)
        err = block_unregister(b->dev);
    if (err == 0)
        err = block_register(b->dev);
    if (err == 0)
        err = storage_mount(b->dev, MOUNT, NULL);
    return err;
}

/* ------------------------------------------------ batches of files -- */

/*
 * One sample of a batch case: `prepare` (not timed), `timed`, `clean` (not
 * timed); BATCH_SAMPLES samples, reported as the time per file.
 */
struct batch_case {
    const char *label;
    int (*prepare)(struct fsb *b);
    int (*timed)(struct fsb *b);
    int (*clean)(struct fsb *b);
};

#define SMALL "SMALL"

static int create_n(struct fsb *b, char prefix, bool with_data)
{
    char path[FILE_PATH_MAX];
    for (uint32_t i = 0; i < BATCH; i++) {
        name_of(b, path, SMALL, prefix, i);
        struct vfs_file *f;
        int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &f);
        if (err < 0)
            return err;
        if (with_data) {
            long w = vfs_write(f, b->page, sizeof b->page);
            if (w != (long)sizeof b->page) {
                vfs_close(f);
                return w < 0 ? (int)w : -EIO;
            }
        }
        vfs_close(f);
    }
    return 0;
}

static int unlink_n(struct fsb *b, char prefix)
{
    char path[FILE_PATH_MAX];
    for (uint32_t i = 0; i < BATCH; i++) {
        name_of(b, path, SMALL, prefix, i);
        int err = vfs_unlink(path);
        if (err < 0)
            return err;
    }
    return 0;
}

static int rename_n(struct fsb *b)
{
    char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
    for (uint32_t i = 0; i < BATCH; i++) {
        name_of(b, from, SMALL, 'B', i);
        name_of(b, to, SMALL, 'R', i);
        int err = vfs_rename(from, to);
        if (err < 0)
            return err;
    }
    return 0;
}

static int nothing(struct fsb *b) { (void)b; return 0; }
static int create_empty(struct fsb *b) { return create_n(b, 'B', false); }
static int create_4k(struct fsb *b) { return create_n(b, 'B', true); }
static int unlink_b(struct fsb *b) { return unlink_n(b, 'B'); }
static int unlink_r(struct fsb *b) { return unlink_n(b, 'R'); }

static const struct batch_case batch_cases[] = {
    { "create_close_empty",      nothing,      create_empty, unlink_b },
    { "create_write_4k_close",   nothing,      create_4k,    unlink_b },
    { "rename",                  create_empty, rename_n,     unlink_r },
    { "unlink",                  create_empty, unlink_b,     nothing  },
};

static void run_batch(struct fsb *b, const struct batch_case *c)
{
    uint64_t ps[BATCH_SAMPLES];
    for (unsigned s = 0; s < BATCH_SAMPLES; s++) {
        int err = c->prepare(b);
        uint64_t start = kbench_now_ns();
        if (err == 0)
            err = c->timed(b);
        uint64_t took = kbench_now_ns() - start;
        int clean = err == 0 ? c->clean(b) : 0;
        if (err < 0 || clean < 0) {
            kbench_fail(b->kb, "%s: %s", c->label, error_name(err < 0 ? err : clean));
            return;
        }
        ps[s] = took * 1000 / BATCH;
    }
    kbench_time_samples(b->kb, c->label, ps, BATCH_SAMPLES, BATCH);
}

/* After a failed case its files may still be there: whatever is left in
 * SMALL goes (any name), then SMALL itself. */
static int empty_folder(struct fsb *b, const char *folder)
{
    char path[FILE_PATH_MAX], dir_path[FILE_PATH_MAX];
    path_of(b, dir_path, folder);
    for (;;) {
        struct vfs_file *dir;
        int err = vfs_open(dir_path, FILE_READ | FILE_DIRECTORY, &dir);
        if (err == -ENOENT)
            return 0;
        if (err < 0)
            return err;
        /* A batch of names at a time: deleting while listing is not
         * something the drivers promise to handle the same way. */
        char (*names)[FILE_NAME_MAX] = kmalloc(64 * FILE_NAME_MAX);
        if (names == NULL) {
            vfs_close(dir);
            return -ENOMEM;
        }
        size_t count = 0;
        struct file_entry e;
        int r = 0;
        while (count < 64 && (r = vfs_readdir(dir, &e)) > 0)
            if (strcmp(e.name, ".") != 0 && strcmp(e.name, "..") != 0)
                strlcpy(names[count++], e.name, FILE_NAME_MAX);
        vfs_close(dir);
        if (r < 0 && count == 0) {
            kfree(names);
            return r;
        }
        for (size_t i = 0; i < count && err == 0; i++) {
            ksnprintf(path, sizeof path, "%s/%s", dir_path, names[i]);
            err = vfs_unlink(path);
        }
        kfree(names);
        if (err < 0)
            return err;
        if (count == 0)
            return vfs_rmdir(dir_path);
    }
}

/* ----------------------------------------------------- a small save -- */

static int sync_error;

static void write_4k_fsync(void *arg, uint64_t n)
{
    struct fsb *b = arg;
    for (uint64_t i = 0; i < n && sync_error == 0; i++) {
        b->sync_block = (b->sync_block + 1) % (SYNC_FILE_KIB / 4);
        long w = vfs_pwrite(b->sync_file, (uint64_t)b->sync_block * 4096, b->page,
                            sizeof b->page);
        int err = w < 0 ? (int)w : w != (long)sizeof b->page ? -EIO : 0;
        if (err == 0)
            err = vfs_file_sync(b->sync_file);
        if (err < 0)
            sync_error = err;
    }
}

static void small_save(struct fsb *b)
{
    char path[FILE_PATH_MAX];
    path_of(b, path, "SYNC.DAT");
    int err = make_file(b, path, (uint64_t)SYNC_FILE_KIB << 10, CALL_64K);
    if (err == 0)
        err = vfs_open(path, FILE_READ | FILE_WRITE, &b->sync_file);
    if (err < 0) {
        kbench_fail(b->kb, "write_4k_fsync: making the file: %s", error_name(err));
        vfs_unlink(path);
        return;
    }
    sync_error = 0;
    kbench_time(b->kb, "write_4k_fsync", write_4k_fsync, b);
    vfs_close(b->sync_file);
    b->sync_file = NULL;
    if (sync_error < 0)
        kbench_fail(b->kb, "write_4k_fsync: %s", error_name(sync_error));
    err = vfs_unlink(path);
    if (err < 0)
        kbench_fail(b->kb, "write_4k_fsync: unlink: %s", error_name(err));
}

/* --------------------------------------------- big folders: lookups -- */

static int lookup_error;

#define STAT_SPREAD   16u                   /* stats per sample            */
#define STAT_SAMPLES  21u

/* One sample: STAT_SPREAD stats of names spread evenly over the folder
 * (shifted a little each sample), timed together. A single random name
 * would swing from the folder's first entry to its last - a folder that
 * is searched front to back (FAT, exFAT) - and make a sample's time a
 * draw; the spread is the same average every time. */
static int stat_spread(struct fsb *b, unsigned sample)
{
    char path[FILE_PATH_MAX];
    for (uint32_t k = 0; k < STAT_SPREAD; k++) {
        uint32_t which = (uint32_t)(((uint64_t)k * b->folder_size / STAT_SPREAD +
                                     (uint64_t)sample * b->folder_size /
                                     (STAT_SPREAD * STAT_SAMPLES)) % b->folder_size);
        name_of(b, path, b->folder, 'F', which);
        struct file_info info;
        int err = vfs_stat(path, &info);
        if (err < 0)
            return err;
    }
    return 0;
}

static void measure_stat(struct fsb *b, const char *label)
{
    uint64_t ps[STAT_SAMPLES];
    for (unsigned s = 0; s < STAT_SAMPLES; s++) {
        uint64_t start = kbench_now_ns();
        int err = stat_spread(b, s);
        uint64_t took = kbench_now_ns() - start;
        if (err < 0) {
            lookup_error = err;
            return;
        }
        ps[s] = took * 1000 / STAT_SPREAD;
    }
    kbench_time_samples(b->kb, label, ps, STAT_SAMPLES, STAT_SPREAD);
}

static void list_folder(void *arg, uint64_t n)
{
    struct fsb *b = arg;
    char path[FILE_PATH_MAX];
    path_of(b, path, b->folder);
    for (uint64_t i = 0; i < n && lookup_error == 0; i++) {
        struct vfs_file *dir;
        int err = vfs_open(path, FILE_READ | FILE_DIRECTORY, &dir);
        if (err < 0) {
            lookup_error = err;
            return;
        }
        uint32_t seen = 0;
        struct file_entry e;
        int r;
        while ((r = vfs_readdir(dir, &e)) > 0)
            seen += strcmp(e.name, ".") != 0 && strcmp(e.name, "..") != 0;
        vfs_close(dir);
        if (r < 0)
            lookup_error = r;
        else if (seen != b->folder_size)
            lookup_error = -EIO;
    }
}

/* A folder of `size` empty files, stat'ed (spread over it; and listed,
 * at LIST_SIZE), then deleted. */
static void big_folder(struct fsb *b, uint32_t size)
{
    char folder[16], dir_path[FILE_PATH_MAX], path[FILE_PATH_MAX], label[48];
    ksnprintf(folder, sizeof folder, "L%u", size);
    path_of(b, dir_path, folder);
    int err = vfs_mkdir(dir_path);
    uint32_t made = 0;
    uint64_t start = kbench_now_ns();
    for (; err == 0 && made < size; made++) {
        name_of(b, path, folder, 'F', made);
        struct vfs_file *f;
        err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &f);
        if (err == 0)
            vfs_close(f);
    }
    uint64_t took = kbench_now_ns() - start;
    if (err < 0) {
        kbench_fail(b->kb, "a folder of %u: file %u: %s", size, made, error_name(err));
    } else {
        ksnprintf(label, sizeof label, "fill_folder_%u_us_per_file", size);
        kbench_value(b->kb, label, "us", took / 1000 / size);
        b->folder = folder;
        b->folder_size = size;
        lookup_error = 0;
        ksnprintf(label, sizeof label, "stat_in_folder_of_%u", size);
        measure_stat(b, label);
        if (lookup_error == 0 && size == LIST_SIZE) {
            ksnprintf(label, sizeof label, "list_folder_of_%u", size);
            kbench_time(b->kb, label, list_folder, b);
        }
        if (lookup_error < 0)
            kbench_fail(b->kb, "a folder of %u: %s", size, error_name(lookup_error));
    }
    /* Deleted by name, then the folder. */
    for (uint32_t i = 0; i < made; i++) {
        name_of(b, path, folder, 'F', i);
        int e = vfs_unlink(path);
        if (e < 0 && e != -ENOENT) {
            kbench_fail(b->kb, "a folder of %u: unlink %s: %s", size, path, error_name(e));
            break;
        }
    }
    err = empty_folder(b, folder);
    if (err < 0)
        kbench_fail(b->kb, "a folder of %u: deleting it: %s", size, error_name(err));
}

/* -------------------------------------------------- big files: MiB/s -- */

/* Time per MiB (judged) of `samples` passes, each `prepare` (not timed)
 * then `pass`; and MiB/s from the median (a value). */
static void measure_mib(struct fsb *b, const char *label, int (*prepare)(struct fsb *b),
                        int (*pass)(struct fsb *b), uint64_t mib)
{
    uint64_t ps[BIG_SAMPLES];
    for (unsigned s = 0; s < BIG_SAMPLES; s++) {
        int err = prepare(b);
        if (err < 0) {
            kbench_fail(b->kb, "%s: getting ready: %s", label, error_name(err));
            return;
        }
        uint64_t start = kbench_now_ns();
        err = pass(b);
        uint64_t took = kbench_now_ns() - start;
        if (err < 0) {
            kbench_fail(b->kb, "%s: %s", label, error_name(err));
            return;
        }
        ps[s] = took * 1000 / mib;
    }
    kbench_time_samples(b->kb, label, ps, BIG_SAMPLES, mib);    /* sorts ps */
    char name[64];
    if (ps[BIG_SAMPLES / 2] > 0) {
        ksnprintf(name, sizeof name, "%s_MiB_per_s", label);
        kbench_value(b->kb, name, "MiB_per_s", 1000000000000ull / ps[BIG_SAMPLES / 2]);
    }
}

static int delete_seq(struct fsb *b)
{
    char path[FILE_PATH_MAX];
    path_of(b, path, "SEQ.DAT");
    int err = vfs_unlink(path);
    return err == -ENOENT ? 0 : err;
}

static int write_seq(struct fsb *b)
{
    char path[FILE_PATH_MAX];
    path_of(b, path, "SEQ.DAT");
    return make_file(b, path, (uint64_t)SEQ_MIB << 20, CALL_64K);
}

static int read_seq(struct fsb *b)
{
    char path[FILE_PATH_MAX];
    path_of(b, path, "SEQ.DAT");
    return read_all(b, path, (uint64_t)SEQ_MIB << 20, CALL_64K);
}

static int read_model(struct fsb *b)
{
    char path[FILE_PATH_MAX];
    path_of(b, path, "MODEL.BIN");
    return read_all(b, path, (uint64_t)MODEL_MIB << 20, CALL_1M);
}

static void big_files(struct fsb *b, bool model)
{
    char path[FILE_PATH_MAX];
    measure_mib(b, "seq_write_64m_in_64k_then_sync", delete_seq, write_seq, SEQ_MIB);
    measure_mib(b, "seq_read_64m_in_64k_cold", volume_cold, read_seq, SEQ_MIB);
    int err = delete_seq(b);
    if (err < 0)
        kbench_fail(b->kb, "deleting the 64 MiB file: %s", error_name(err));
    if (!model)
        return;
    path_of(b, path, "MODEL.BIN");
    err = make_file(b, path, (uint64_t)MODEL_MIB << 20, CALL_1M);
    if (err < 0)
        kbench_fail(b->kb, "writing the %u MiB model: %s", MODEL_MIB, error_name(err));
    else
        measure_mib(b, "model_load_256m_in_1m_cold", volume_cold, read_model, MODEL_MIB);
    err = vfs_unlink(path);
    if (err < 0 && err != -ENOENT)
        kbench_fail(b->kb, "deleting the model: %s", error_name(err));
}

/* ------------------------------------------------------- the suites -- */

/*
 * The suites. fs.KIND measures a volume's everyday work: small files, a
 * small save, stat in a folder of 1,000, 64 MiB files and (FAT32, ext4)
 * the model load - about a minute and a half per boot for all four, so
 * bench_ab.sh's ten boots stay within a quarter of an hour.
 * folders.KIND measures large folders: 10,000 entries (stat and a whole
 * listing) everywhere, and 100,000 on ramfs and ext4. Filling and
 * emptying them is most of its time (FAT and exFAT search a folder front
 * to back for every create and delete: about 15 ms a file at 10,000 on
 * exFAT on QEMU), so it is its own suite: `make bench KBENCH=folders`,
 * about five and a half minutes a boot. FAT32 and exFAT stop at 10,000: a
 * FAT folder holds at most 65,536 entries (and a long name takes more
 * than one), and filling one of 100,000 on exFAT would take most of an
 * hour. ext4's 100,000 need more inodes than the 512 MiB volume has
 * (32,768): folders.ext4 makes a 2 GiB one (written only where used, so
 * it costs RAM for what is written, not for its size).
 */
struct suite {
    enum kind kind;
    uint32_t disk_mib;
    bool files;                             /* small and big files        */
    bool model;                             /* the model load             */
    uint32_t folders[3];                    /* 0: none                    */
};

static void run_suite(struct kbench_context *kb, const struct suite *s)
{
    struct fsb *b = kzalloc(sizeof *b);
    uint8_t *buffer = kmalloc(2 * CALL_1M);    /* the pattern; a read's room */
    if (b == NULL || buffer == NULL) {
        kfree(b);
        kfree(buffer);
        kbench_fail(kb, "no memory for the buffers");
        return;
    }
    b->kb = kb;
    b->kind = s->kind;
    b->disk_mib = s->disk_mib;
    b->buffer = buffer;
    for (size_t i = 0; i < CALL_1M; i++)
        b->buffer[i] = (uint8_t)(i * 7 + (i >> 12) + 1);
    memcpy(b->page, b->buffer, sizeof b->page);

    uint64_t mib = !s->files ? 64 : s->model ? SEQ_MIB + MODEL_MIB : SEQ_MIB;
    if (memory_for(kb, mib + 16) && volume_make(b)) {
        if (s->files) {
            char small[FILE_PATH_MAX];
            path_of(b, small, SMALL);
            int err = vfs_mkdir(small);
            if (err < 0)
                kbench_fail(kb, "mkdir %s: %s", small, error_name(err));
            for (size_t i = 0; err == 0 && i < sizeof batch_cases / sizeof batch_cases[0]; i++)
                run_batch(b, &batch_cases[i]);
            if (err == 0) {
                err = empty_folder(b, SMALL);
                if (err < 0)
                    kbench_fail(kb, "deleting %s: %s", small, error_name(err));
            }
            small_save(b);
        }
        for (size_t i = 0; i < 3 && s->folders[i] != 0; i++)
            big_folder(b, s->folders[i]);
        if (s->files)
            big_files(b, s->model);
        volume_drop(b);
    }
    kfree(buffer);
    kfree(b);
}

KBENCH(fs_ramfs)
{
    static const struct suite s = { KIND_RAMFS, 0, true, false, { 1000, 0, 0 } };
    run_suite(kb, &s);
}

KBENCH(fs_fat32)
{
    static const struct suite s = { KIND_FAT32, DISK_MIB, true, true, { 1000, 0, 0 } };
    run_suite(kb, &s);
}

KBENCH(fs_exfat)
{
    static const struct suite s = { KIND_EXFAT, DISK_MIB, true, false, { 1000, 0, 0 } };
    run_suite(kb, &s);
}

KBENCH(fs_ext4)
{
    static const struct suite s = { KIND_EXT4, DISK_MIB, true, true, { 1000, 0, 0 } };
    run_suite(kb, &s);
}

KBENCH(folders_ramfs)
{
    static const struct suite s = { KIND_RAMFS, 0, false, false, { 10000, 100000, 0 } };
    run_suite(kb, &s);
}

KBENCH(folders_fat32)
{
    static const struct suite s = { KIND_FAT32, DISK_MIB, false, false, { 10000, 0, 0 } };
    run_suite(kb, &s);
}

KBENCH(folders_exfat)
{
    static const struct suite s = { KIND_EXFAT, DISK_MIB, false, false, { 10000, 0, 0 } };
    run_suite(kb, &s);
}

KBENCH(folders_ext4)
{
    static const struct suite s = { KIND_EXT4, 2048, false, false, { 10000, 100000, 0 } };
    run_suite(kb, &s);
}
