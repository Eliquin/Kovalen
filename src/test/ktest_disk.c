/*
 * ktest_disk.c - disks for the kernel tests: exFAT volumes made by hand,
 * and power cuts. See ktest_disk.h.
 */
#include "test/ktest_disk.h"
#include "block/block.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/exfat.h"
#include "fs/ext4.h"
#include "fs/storage.h"
#include "sync/mutex.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/klog.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "lib/panic.h"
#include <stddef.h>

static void le16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void le32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void le64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* ------------------------------------------------------------- exFAT -- */

/* An upcase table: ASCII and Latin-1 letters (enough for the tests),
 * compressed (0xFFFF N: the next N characters are their own upper case),
 * padded with identity entries to the 256 bytes the driver wants. */
static size_t make_upcase(uint16_t *t)
{
    size_t n = 0;
    t[n++] = 0xFFFF;
    t[n++] = 0x61;                          /* 0x00-0x60 */
    for (uint16_t c = 'a'; c <= 'z'; c++)
        t[n++] = (uint16_t)(c - 32);
    t[n++] = 0xFFFF;
    t[n++] = 0xE0 - 0x7B;                   /* 0x7B-0xDF */
    for (uint16_t c = 0xE0; c <= 0xFE; c++)
        t[n++] = c == 0xF7 ? c : (uint16_t)(c - 32);
    t[n++] = 0x178;                         /* y with diaeresis */
    for (uint16_t c = 0x100; n < 128; c++)
        t[n++] = c;
    return n;
}

static uint32_t table_checksum(const uint8_t *data, size_t size)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < size; i++)
        sum = ((sum & 1) ? 0x80000000u : 0) + (sum >> 1) + data[i];
    return sum;
}

static void boot_checksum(uint8_t *region)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < 11 * 512; i++) {
        if (i == 0x6A || i == 0x6B || i == 0x70)
            continue;
        sum = ((sum & 1) ? 0x80000000u : 0) + (sum >> 1) + region[i];
    }
    for (size_t i = 0; i < 512; i += 4)
        le32(region + 11 * 512 + i, sum);
}

uint64_t ktest_exfat_cluster_lba(const struct ktest_exfat_layout *l, uint32_t cluster)
{
    return l->heap_sector + ((uint64_t)(cluster - 2) << (l->cluster_shift - 9));
}

int ktest_make_exfat(struct block_device *dev, uint32_t cluster_shift, const char *label,
                     struct ktest_exfat_layout *l)
{
    uint32_t cluster_size = 1u << cluster_shift, spc = cluster_size / 512;
    l->cluster_shift = cluster_shift;
    l->fat_sector = 128;
    uint64_t guess = (dev->sectors - 128) / spc;
    l->fat_length = (uint32_t)(((guess + 2) * 4 + 511) / 512);
    l->heap_sector = (l->fat_sector + l->fat_length + spc - 1) / spc * spc;
    l->cluster_count = (uint32_t)((dev->sectors - l->heap_sector) / spc);
    uint64_t bitmap_bytes = (l->cluster_count + 7) / 8;
    uint32_t bitmap_clusters = (uint32_t)((bitmap_bytes + cluster_size - 1) / cluster_size);
    uint16_t upcase[128];
    size_t upcase_bytes = make_upcase(upcase) * 2;
    l->bitmap_cluster = 2;
    l->upcase_cluster = 2 + bitmap_clusters;
    l->root_cluster = l->upcase_cluster + 1;
    uint32_t used_end = l->root_cluster + 1;            /* first free cluster */

    uint8_t *buf = kzalloc(24 * 512);
    if (buf == NULL)
        return -ENOMEM;
    /* The boot region, and its backup. */
    buf[0] = 0xEB; buf[1] = 0x76; buf[2] = 0x90;
    memcpy(buf + 3, "EXFAT   ", 8);
    le64(buf + 0x48, dev->sectors);
    le32(buf + 0x50, l->fat_sector);
    le32(buf + 0x54, l->fat_length);
    le32(buf + 0x58, l->heap_sector);
    le32(buf + 0x5C, l->cluster_count);
    le32(buf + 0x60, l->root_cluster);
    le32(buf + 0x64, 0x4B4F5645);                       /* serial */
    le16(buf + 0x68, 0x0100);                           /* version 1.0 */
    buf[0x6C] = 9;
    buf[0x6D] = (uint8_t)(cluster_shift - 9);
    buf[0x6E] = 1;                                      /* one FAT */
    buf[0x6F] = 0x80;
    buf[510] = 0x55;
    buf[511] = 0xAA;
    for (int s = 1; s <= 8; s++)                        /* extended boot sectors */
        le32(buf + s * 512 + 508, 0xAA550000u);
    boot_checksum(buf);
    memcpy(buf + 12 * 512, buf, 12 * 512);
    int err = dev->ops->write(dev, 0, 24, buf);

    /* The FAT: media, reserved, then the chains of the bitmap, the upcase
     * table and the root. */
    uint32_t fat_sectors = (used_end * 4 + 511) / 512;
    uint8_t *fat = kzalloc((size_t)fat_sectors * 512);
    if (fat == NULL) {
        kfree(buf);
        return -ENOMEM;
    }
    le32(fat, 0xFFFFFFF8);
    le32(fat + 4, 0xFFFFFFFF);
    for (uint32_t c = 2; c < used_end; c++) {
        bool last = c == l->upcase_cluster - 1 || c == l->upcase_cluster || c == l->root_cluster;
        le32(fat + c * 4, last ? 0xFFFFFFFF : c + 1);
    }
    if (err == 0)
        err = dev->ops->write(dev, l->fat_sector, fat_sectors, fat);
    kfree(fat);

    /* The bitmap: those clusters used. */
    memset(buf, 0, 512);
    for (uint32_t c = 2; c < used_end; c++)
        buf[(c - 2) / 8] |= (uint8_t)(1u << ((c - 2) % 8));
    if (err == 0)
        err = dev->ops->write(dev, ktest_exfat_cluster_lba(l, l->bitmap_cluster), 1, buf);
    /* The upcase table. */
    memset(buf, 0, 512);
    memcpy(buf, upcase, upcase_bytes);
    if (err == 0)
        err = dev->ops->write(dev, ktest_exfat_cluster_lba(l, l->upcase_cluster), 1, buf);
    uint32_t upcase_sum = table_checksum(buf, upcase_bytes);
    /* The root: label, bitmap, upcase table; the rest of it zeros. */
    memset(buf, 0, 512);
    buf[0] = 0x83;
    buf[1] = (uint8_t)strlen(label);
    for (size_t i = 0; label[i] != '\0' && i < 11; i++)
        le16(buf + 2 + i * 2, (uint8_t)label[i]);
    buf[32] = 0x81;
    le32(buf + 32 + 20, l->bitmap_cluster);
    le64(buf + 32 + 24, bitmap_bytes);
    buf[64] = 0x82;
    le32(buf + 64 + 4, upcase_sum);
    le32(buf + 64 + 20, l->upcase_cluster);
    le64(buf + 64 + 24, upcase_bytes);
    if (err == 0)
        err = dev->ops->write(dev, ktest_exfat_cluster_lba(l, l->root_cluster), 1, buf);
    kfree(buf);
    return err;
}

/* -------------------------------------------------------- power cuts -- */

/* What sectors held before their first write after the mark, in chunks
 * (a long save costs no copying of what came before). */
#define SAVED_PER_CHUNK 64
struct saved_chunk {
    struct saved_chunk *next;
    uint32_t count;
    uint64_t lba[SAVED_PER_CHUNK];
    uint8_t  data[SAVED_PER_CHUNK][SECTOR_SIZE];
};

/*
 * One per wrapped disk (audit 13). There used to be one for all: a disk
 * left wrapped by a failed test (or kept by ktest_volume_drop because it
 * was still in use) kept writing through it after the next test wrapped
 * another disk - into a bitmap sized for the other disk (a heap overrun)
 * and into the other disk's saved sectors (its rewind then wrote the old
 * disk's sectors onto the new one). Now each disk's writes find their
 * own state from the ops the disk points at (container_of: the ops sit
 * inside it), and an old disk is never touched by a new one's set-up.
 * The calls without a disk argument (powercut_arm, _mark, _rewind, ...)
 * act on the disk wrapped last and still wrapped: tests use one at a time.
 */
struct powercut {
    struct block_ops ops;               /* the driver's, write wrapped     */
    struct mutex lock;                  /* the flusher writes too          */
    struct block_device *disk;
    const struct block_ops *driver;     /* the disk's own                  */
    uint64_t budget, written;           /* in sectors, or in requests      */
    uint64_t requests;                  /* atomic: requests that reached it */
    bool by_requests;                   /* the budget counts requests      */
    enum powercut_mode mode;
    bool dropped, marked;
    uint8_t *seen;                      /* a bit per sector: saved already */
    struct saved_chunk *saved;
};

/* The disk wrapped last (NULL: none). Set and cleared by the test's own
 * thread; the flusher never reads it (it finds its state by the ops). */
static struct powercut *current;

static void forget_saved(struct powercut *cut)
{
    while (cut->saved != NULL) {
        struct saved_chunk *c = cut->saved;
        cut->saved = c->next;
        kfree(c);
    }
    memset(cut->seen, 0, (cut->disk->sectors + 7) / 8);
}

/* Remember what `lba` holds now, the first time it is written. */
static int save_sector(struct powercut *cut, struct block_device *dev, uint64_t lba)
{
    if (lba >= dev->sectors)
        return -EINVAL;                 /* (the block layer checks; never past the bitmap) */
    if (cut->seen[lba / 8] & (1u << (lba % 8)))
        return 0;
    if (cut->saved == NULL || cut->saved->count == SAVED_PER_CHUNK) {
        struct saved_chunk *c = kmalloc(sizeof *c);
        if (c == NULL)
            return -ENOMEM;
        c->count = 0;
        c->next = cut->saved;
        cut->saved = c;
    }
    struct saved_chunk *c = cut->saved;
    int err = cut->driver->read(dev, lba, 1, c->data[c->count]);
    if (err < 0)
        return err;
    c->lba[c->count++] = lba;
    cut->seen[lba / 8] |= (uint8_t)(1u << (lba % 8));
    return 0;
}

static struct powercut *cut_of(struct block_device *dev)
{
    const struct block_ops *ops = __atomic_load_n(&dev->ops, __ATOMIC_ACQUIRE);
    return (struct powercut *)((uintptr_t)ops - offsetof(struct powercut, ops));
}

static int cut_write(struct block_device *dev, uint64_t lba, size_t count, const void *buffer)
{
    struct powercut *cut = cut_of(dev);
    KASSERT(cut->disk == dev);
    mutex_lock(&cut->lock);
    int err = 0;
    uint64_t cost = cut->by_requests ? 1 : count;
    if (cut->written + cost > cut->budget) {
        cut->written = cut->budget;         /* the power is gone: nothing more */
        cut->dropped = true;
        if (cut->mode == POWERCUT_FAIL)
            err = -EIO;
    } else {
        cut->written += cost;
        __atomic_add_fetch(&cut->requests, 1, __ATOMIC_RELAXED);
        for (size_t i = 0; cut->marked && i < count && err == 0; i++)
            err = save_sector(cut, dev, lba + i);
        if (err == 0)
            err = cut->driver->write(dev, lba, count, buffer);
    }
    mutex_unlock(&cut->lock);
    return err;
}

int powercut_attach(struct block_device *disk)
{
    if (disk->ops->write == cut_write)
        return -EBUSY;                  /* wrapped already: one wrapper per disk */
    struct powercut *cut = kzalloc(sizeof *cut);
    if (cut == NULL)
        return -ENOMEM;
    cut->seen = kzalloc((disk->sectors + 7) / 8);
    if (cut->seen == NULL) {
        kfree(cut);
        return -ENOMEM;
    }
    mutex_init(&cut->lock, "powercut");
    cut->disk = disk;
    cut->driver = disk->ops;
    cut->ops = *disk->ops;
    cut->ops.write = cut_write;
    cut->budget = UINT64_MAX;
    cut->mode = POWERCUT_DROP;
    /* Published whole: a write the flusher starts from now on finds it
     * set up (release; read with acquire in cut_of). */
    __atomic_store_n(&disk->ops, &cut->ops, __ATOMIC_RELEASE);
    current = cut;
    return 0;
}

int powercut_detach(struct block_device *disk)
{
    if (disk == NULL || disk->ops->write != cut_write)
        return 0;
    /* Detached only once unregistered (block_unregister has waited for
     * the writes in flight): nothing writes through the wrapper now. A
     * disk still on the list could have a flusher write that already
     * found `cut` waiting on its lock - freeing it then would be a use
     * after free (review r1). So that is refused, loudly, and the
     * wrapper stays (a leak, never a crash): a test bug to fix. The
     * lock is taken all the same, to be sure of it. */
    if (block_registered(disk)) {
        klog_fail("powercut_detach: %s is still registered; the wrapper stays (unregister "
                  "the disk first)", disk->name);
        return -EBUSY;
    }
    struct powercut *cut = cut_of(disk);
    mutex_lock(&cut->lock);
    __atomic_store_n(&disk->ops, cut->driver, __ATOMIC_RELEASE);
    forget_saved(cut);
    mutex_unlock(&cut->lock);
    if (current == cut)
        current = NULL;
    kfree(cut->seen);
    kfree(cut);
    return 0;
}

void powercut_arm(uint64_t budget)
{
    struct powercut *cut = current;
    if (cut == NULL)
        return;
    mutex_lock(&cut->lock);
    cut->budget = budget;
    cut->written = 0;
    __atomic_store_n(&cut->requests, 0, __ATOMIC_RELAXED);
    cut->by_requests = false;
    cut->mode = POWERCUT_DROP;
    cut->dropped = false;
    mutex_unlock(&cut->lock);
}

void powercut_arm_writes(uint64_t writes, enum powercut_mode mode)
{
    struct powercut *cut = current;
    if (cut == NULL)
        return;
    mutex_lock(&cut->lock);
    cut->budget = writes;
    cut->written = 0;
    __atomic_store_n(&cut->requests, 0, __ATOMIC_RELAXED);
    cut->by_requests = true;
    cut->mode = mode;
    cut->dropped = false;
    mutex_unlock(&cut->lock);
}

uint64_t powercut_requests(void)
{
    struct powercut *cut = current;
    return cut != NULL ? __atomic_load_n(&cut->requests, __ATOMIC_RELAXED) : 0;
}

void powercut_replug(struct block_device *disk)
{
    /* Unregistered: no cache block of it is left, nobody else looks. */
    disk->write_failed = false;
    disk->write_failed_ro = false;
    disk->lost_writes = 0;
    disk->failed_blocks = 0;
    disk->read_only = false;
    disk->read_only_reason[0] = '\0';
}

uint64_t powercut_written(void)
{
    struct powercut *cut = current;
    if (cut == NULL)
        return 0;
    mutex_lock(&cut->lock);
    uint64_t n = cut->written;
    mutex_unlock(&cut->lock);
    return n;
}

bool powercut_dropped(void)
{
    struct powercut *cut = current;
    if (cut == NULL)
        return false;
    mutex_lock(&cut->lock);
    bool dropped = cut->dropped;
    mutex_unlock(&cut->lock);
    return dropped;
}

void powercut_mark(void)
{
    struct powercut *cut = current;
    if (cut == NULL)
        return;
    mutex_lock(&cut->lock);
    forget_saved(cut);
    cut->marked = true;
    mutex_unlock(&cut->lock);
}

int powercut_rewind(void)
{
    struct powercut *cut = current;
    if (cut == NULL)
        return -ENODEV;
    mutex_lock(&cut->lock);
    int err = 0;
    for (struct saved_chunk *c = cut->saved; c != NULL && err == 0; c = c->next)
        for (uint32_t i = 0; i < c->count && err == 0; i++)
            err = cut->driver->write(cut->disk, c->lba[i], 1, c->data[i]);
    if (err == 0)
        forget_saved(cut);
    mutex_unlock(&cut->lock);
    return err;
}

bool powercut_attached(const struct block_device *disk)
{
    return disk != NULL && disk->ops->write == cut_write;
}

/* ----------------------------------------------- volumes on a RAM disk -- */

const char *ktest_fs_name(enum ktest_fs kind)
{
    return kind == KTEST_FS_FAT32 ? "FAT32" : kind == KTEST_FS_EXFAT ? "exFAT" : "ext4";
}

int ktest_volume_make(struct ktest_volume *v, enum ktest_fs kind, const char *name,
                      uint64_t sectors, const char *mount)
{
    memset(v, 0, sizeof *v);
    v->kind = kind;
    v->mount = mount;
    v->disk = ramdisk_create(name, sectors);
    if (v->disk == NULL)
        return -ENOMEM;
    /* "Ejected": a USB stick plugged in meanwhile makes the kernel mount
     * every volume it finds; this one only by hand. */
    v->disk->ejected = true;
    int err = 0;
    if (kind == KTEST_FS_EXFAT) {
        struct ktest_exfat_layout layout;
        err = ktest_make_exfat(v->disk, 12, "KTVOL", &layout);
    }
    bool registered = false;
    if (err == 0) {
        err = block_register(v->disk);
        registered = err == 0;
    }
    if (err == 0 && kind == KTEST_FS_FAT32)
        err = fat_format(v->disk, "KTVOL");
    if (err == 0 && kind == KTEST_FS_EXT4)
        err = ext4_format(v->disk, "KTVOL");
    if (err == 0)
        err = powercut_attach(v->disk);
    if (err == 0)
        return 0;
    if (!registered || block_unregister(v->disk) == 0)
        ramdisk_destroy(v->disk);           /* else in use: kept (a leak) */
    v->disk = NULL;
    return err;
}

void ktest_volume_drop(struct ktest_volume *v)
{
    if (v->disk == NULL)
        return;
    if (v->mounted)
        ktest_volume_unmount(v);
    vfs_rmdir(v->mount);
    if (block_unregister(v->disk) < 0 || powercut_detach(v->disk) < 0)
        return;                             /* in use: kept (a leak) */
    ramdisk_destroy(v->disk);
    v->disk = NULL;
}

int ktest_volume_mount(struct ktest_volume *v)
{
    int err = storage_mount(v->disk, v->mount, NULL);
    v->mounted = err == 0;
    return err;
}

int ktest_volume_unmount(struct ktest_volume *v)
{
    int err = storage_unmount(v->mount);
    if (err == 0 || err == -EINVAL)
        v->mounted = false;
    return err;
}

int ktest_volume_reboot(struct ktest_volume *v)
{
    if (v->mounted && ktest_volume_unmount(v) < 0 && v->mounted)
        return -EBUSY;                      /* a file left open: a test bug */
    int err = block_unregister(v->disk);
    if (err < 0)
        return err;
    powercut_replug(v->disk);
    powercut_arm_writes(UINT64_MAX, POWERCUT_DROP);
    return block_register(v->disk);
}

int ktest_volume_rewind(struct ktest_volume *v)
{
    if (v->mounted && ktest_volume_unmount(v) < 0 && v->mounted)
        return -EBUSY;
    int err = block_unregister(v->disk);
    if (err < 0)
        return err;
    powercut_replug(v->disk);
    powercut_arm_writes(UINT64_MAX, POWERCUT_DROP);
    err = powercut_rewind();
    int again = block_register(v->disk);
    return err < 0 ? err : again;
}

static uint32_t fat_problem_count(const struct fat_check_report *r)
{
    return r->lost_clusters + r->bad_chains + r->cross_links + r->size_mismatches +
           r->fat_copies_differ + (r->free_count_wrong ? 1 : 0);
}

static void fat_problem_words(const struct fat_check_report *r, char *out, size_t size)
{
    ksnprintf(out, size, "%u lost, %u bad chains, %u cross-links, %u wrong sizes, "
              "%u FAT sectors unlike their copy%s", r->lost_clusters, r->bad_chains,
              r->cross_links, r->size_mismatches, r->fat_copies_differ,
              r->free_count_wrong ? ", a wrong free count" : "");
}

static int fat_fsck(struct ktest_volume *v, bool repair, struct ktest_fsck *out)
{
    struct filesystem *fs;
    int err = fat_mount_private(v->disk, !repair, &fs);
    if (err < 0)
        return err;
    struct fat_check_report r;
    err = fat_check(fs, false, &r);
    if (err == 0) {
        out->problems = out->left = fat_problem_count(&r);
        out->harmful = r.bad_chains + r.cross_links + r.size_mismatches;
        fat_problem_words(&r, out->what, sizeof out->what);
    }
    if (err == 0 && repair && out->problems > 0) {
        out->repaired = true;
        err = fat_check(fs, true, &r);
        if (err == 0)
            err = fat_check(fs, false, &r);
        if (err == 0)
            out->left = fat_problem_count(&r);
    }
    fat_unmount_private(fs);
    /* The private mount's writes went through the cache: on the disk now. */
    int sync = block_sync(v->disk);
    return err < 0 ? err : sync;
}

static int exfat_fsck_count(struct ktest_volume *v, bool repair, struct ktest_fsck *out)
{
    struct exfat_fsck_report r;
    int err = exfat_fsck_device(v->disk, false, &r, NULL, NULL);
    if (err < 0)
        return err;
    out->problems = out->left = exfat_fsck_problems(&r);
    out->harmful = r.bad_sizes + r.bad_chains + r.cross_links + r.used_but_free +
                   r.stray_entries + r.duplicate_sets;
    ksnprintf(out->what, sizeof out->what,
              "%u bad checksums, %u bad sizes, %u bad chains, %u cross-links, %u lost, "
              "%u used but free, %u stray, %u twice, %u not understood%s%s",
              r.bad_checksums, r.bad_sizes, r.bad_chains, r.cross_links, r.lost_clusters,
              r.used_but_free, r.stray_entries, r.duplicate_sets, r.not_understood,
              r.percent_wrong ? ", PercentInUse wrong" : "", r.marked_dirty ? ", dirty" : "");
    if (repair && (out->problems > 0 || r.marked_dirty)) {
        out->repaired = true;
        err = exfat_fsck_device(v->disk, true, &r, NULL, NULL);
        if (err == 0 && r.refused[0] != '\0') {
            size_t at = strlen(out->what);
            ksnprintf(out->what + at, sizeof out->what - at, "; repair refused: %s", r.refused);
        }
        if (err == 0)
            err = exfat_fsck_device(v->disk, false, &r, NULL, NULL);
        if (err == 0)
            out->left = exfat_fsck_problems(&r) + (r.marked_dirty ? 1 : 0);
    }
    return err;
}

static int ext4_check_fn(struct filesystem *fs, void *arg)
{
    return ext4_check(fs, arg);
}

static int ext4_fsck(struct ktest_volume *v, struct ktest_fsck *out)
{
    int err = ktest_volume_mount(v);
    if (err < 0)
        return err;
    struct ext4_check_report r;
    err = vfs_with_filesystem(v->mount, ext4_check_fn, &r);
    if (err == 0) {
        out->problems = out->left = r.problems;
        out->harmful = r.claimed_twice + r.used_but_free + r.bad_entries + r.bad_blocks;
        ksnprintf(out->what, sizeof out->what,
                  "%u bad inodes, %u bad blocks, %u claimed twice, %u used but free, %u lost, "
                  "%u bad counts, %u bad links, %u bad entries%s",
                  r.bad_inodes, r.bad_blocks, r.claimed_twice, r.used_but_free, r.lost_blocks,
                  r.bad_counts, r.bad_links, r.bad_entries, r.has_errors ? ", has errors" : "");
    }
    int unmount = ktest_volume_unmount(v);
    return err < 0 ? err : unmount;
}

int ktest_volume_fsck(struct ktest_volume *v, bool repair, struct ktest_fsck *out)
{
    memset(out, 0, sizeof *out);
    if (v->mounted)
        return -EBUSY;
    if (v->kind == KTEST_FS_FAT32)
        return fat_fsck(v, repair, out);
    if (v->kind == KTEST_FS_EXFAT)
        return exfat_fsck_count(v, repair, out);
    return ext4_fsck(v, out);
}
