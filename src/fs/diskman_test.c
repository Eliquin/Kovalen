/*
 * diskman_test.c - tests for the disk manager (fs/diskman.c) and the
 * partition table code under it (block/ptable.c): every operation, and
 * every refusal, on RAM disks. The RAM disks are sparse, so a "1 GiB"
 * disk only uses the memory of what is written to it.
 *
 * Each test uses disks of its own names (a test that stops half-way can't
 * disturb the next one) and goes through the same door the Disks app
 * does: a job started with diskman_start, run by the disk worker thread.
 */
#include "test/ktest.h"
#include "fs/diskman.h"
#include "fs/storage.h"
#include "fs/fat.h"
#include "fs/ext4.h"
#include "fs/exfat.h"
#include "test/ktest_disk.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "block/ptable.h"
#include "block/bootdisk.h"
#include "abi/file.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "mm/kheap.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "sched/thread.h"

#define MIB         2048ull                 /* sectors */
#define DISK_GIB    (1024 * MIB)

static struct disk_job last;                /* the last job's outcome */

static struct block_device *make_disk(const char *name, uint64_t sectors)
{
    struct block_device *dev = ramdisk_create(name, sectors);
    if (dev != NULL && block_register(dev) < 0) {
        ramdisk_destroy(dev);
        dev = NULL;
    }
    return dev;
}

/* Unmount whatever is on it, then take it away. */
static void drop_disk(struct block_device *disk)
{
    storage_lock();
    struct block_device *list[64];
    size_t count = block_get_all(list, 64);
    for (size_t i = 0; i < count; i++) {
        char path[FILE_PATH_MAX];
        if ((list[i] == disk || list[i]->parent == disk) &&
            storage_mount_point(list[i], path) == 0)
            storage_unmount_locked(path);
    }
    block_put_all(list, count);
    storage_unlock();
    block_remove_partitions(disk);
    block_unregister(disk);
    ramdisk_destroy(disk);
}

static struct disk_request request(uint32_t op, const char *disk)
{
    struct disk_request r;
    memset(&r, 0, sizeof r);
    r.op = op;
    strlcpy(r.disk, disk, sizeof r.disk);
    return r;
}

/* Run a job as root; its outcome is in `last`. */
static int run(struct disk_request *r)
{
    return diskman_run(r, &last);
}

/* A job must end with `expected`; if not, its message is shown. */
#define RUN_EQ(req, expected)                                                \
    do {                                                                     \
        int run_result_ = run(&(req));                                       \
        if (run_result_ != (int)(expected))                                  \
            kprintf("      job said: %s\n", last.message);                  \
        KCHECK_EQ(run_result_, (expected));                                  \
    } while (0)

static struct disk_layout *describe(const char *name)
{
    struct disk_layout *l = kzalloc(sizeof *l);
    if (l != NULL && diskman_describe(name, l) < 0) {
        kfree(l);
        l = NULL;
    }
    return l;
}

static const struct disk_part *part_of(const struct disk_layout *l, uint32_t number)
{
    for (uint32_t i = 0; i < l->info.partition_count; i++)
        if (l->parts[i].number == number)
            return &l->parts[i];
    return NULL;
}

/* A fresh GPT on `name`; creates partition 1: [start, +sectors), formatted
 * FAT32 when `format`. */
static int gpt_with_partition(const char *name, uint64_t start, uint64_t sectors, bool format)
{
    struct disk_request r = request(DISK_OP_NEW_TABLE, name);
    r.table = DISK_TABLE_GPT;
    strlcpy(r.confirm, name, sizeof r.confirm);
    int err = run(&r);
    if (err < 0 || sectors == 0)
        return err;
    r = request(DISK_OP_CREATE, name);
    r.start = start;
    r.sectors = sectors;
    if (format) {
        r.flags = DISK_REQ_FORMAT;
        strlcpy(r.label, "KTDATA", sizeof r.label);
    }
    return run(&r);
}

/* Mount partition `number` of `disk` through a job; path in *path. */
static int mount_part(const char *disk, uint32_t number, char *path)
{
    struct disk_request r = request(DISK_OP_MOUNT, disk);
    r.number = number;
    int err = run(&r);
    if (err == 0)
        strlcpy(path, last.mount, FILE_PATH_MAX);
    return err;
}

static int unmount_part(const char *disk, uint32_t number)
{
    struct disk_request r = request(DISK_OP_UNMOUNT, disk);
    r.number = number;
    return run(&r);
}

static uint8_t pattern(size_t i) { return (uint8_t)(i * 7 + (i >> 9)); }

#define FILE_BYTES (300u * 1024)

static int write_file(const char *dir, const char *name)
{
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/%s", dir, name);
    uint8_t *data = kmalloc(FILE_BYTES);
    if (data == NULL)
        return -ENOMEM;
    for (size_t i = 0; i < FILE_BYTES; i++)
        data[i] = pattern(i);
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err == 0) {
        long n = vfs_write(f, data, FILE_BYTES);
        err = n == (long)FILE_BYTES ? 0 : n < 0 ? (int)n : -EIO;
        vfs_close(f);
    }
    kfree(data);
    return err;
}

/* Is the file there, with exactly what write_file wrote? */
static bool file_intact(const char *dir, const char *name)
{
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/%s", dir, name);
    void *data;
    size_t size;
    if (vfs_read_whole(path, FILE_BYTES + 1, &data, &size) < 0)
        return false;
    bool same = size == FILE_BYTES;
    for (size_t i = 0; same && i < FILE_BYTES; i++)
        same = ((uint8_t *)data)[i] == pattern(i);
    kfree(data);
    return same;
}

/* fat_check of partition `number` through a job: the problems found. */
static int check_part(const char *disk, uint32_t number, bool repair)
{
    struct disk_request r = request(DISK_OP_CHECK, disk);
    r.number = number;
    if (repair)
        r.flags = DISK_REQ_REPAIR;
    return run(&r);
}

/* ------------------------------------------------------ table maths -- */

KTEST(ptable_new_tables_add_and_refuse)
{
    struct ptable *t = kzalloc(sizeof *t);
    KCHECK(t != NULL);
    static const uint8_t basic[16] = DISK_GUID_BASIC_DATA;
    uint32_t n;

    KCHECK_EQ(ptable_new(t, DISK_GIB, PT_GPT), 0);
    uint64_t first, end;
    ptable_usable(t, &first, &end);
    KCHECK_EQ(first, 34);
    KCHECK_EQ(end, DISK_GIB - 33);
    /* One gap: 1 MiB aligned at both ends. */
    struct pt_gap gaps[4];
    KCHECK_EQ(ptable_gaps(t, gaps, 4), 1);
    KCHECK_EQ(gaps[0].start, MIB);
    KCHECK_EQ(gaps[0].sectors, (DISK_GIB - 33) / MIB * MIB - MIB);

    KCHECK_EQ(ptable_add(t, MIB, 100 * MIB, 0, basic, "one", &n), 0);
    KCHECK_EQ(n, 1);
    /* Overlap, misalignment, outside, no type: refused. */
    KCHECK_EQ(ptable_add(t, 50 * MIB, 100 * MIB, 0, basic, NULL, &n), -EINVAL);
    KCHECK_EQ(ptable_add(t, 101 * MIB + 1, MIB, 0, basic, NULL, &n), -EINVAL);
    KCHECK_EQ(ptable_add(t, 101 * MIB, MIB + 7, 0, basic, NULL, &n), -EINVAL);
    KCHECK_EQ(ptable_add(t, 1000 * MIB, 100 * MIB, 0, basic, NULL, &n), -EINVAL);
    KCHECK_EQ(ptable_add(t, 101 * MIB, MIB, 0, NULL, NULL, &n), -EINVAL);
    KCHECK_EQ(ptable_add(t, 101 * MIB, MIB, 0, basic, NULL, &n), 0);
    KCHECK_EQ(n, 2);
    KCHECK(ptable_region_free(t, 102 * MIB, 10 * MIB, 0));
    KCHECK(!ptable_region_free(t, 100 * MIB, 10 * MIB, 0));
    KCHECK(ptable_region_free(t, MIB, 101 * MIB, 1) == false);   /* runs into 2 */
    KCHECK(ptable_region_free(t, MIB, 100 * MIB, 1));
    /* Distinct unique GUIDs, version 4. */
    KCHECK(memcmp(t->e[0].unique_guid, t->e[1].unique_guid, 16) != 0);
    KCHECK_EQ(t->e[0].unique_guid[7] >> 4, 4);
    /* Growing into partition 2 is refused; shrinking is fine. */
    KCHECK_EQ(ptable_set_size(t, 1, 101 * MIB), -EINVAL);
    KCHECK_EQ(ptable_set_size(t, 1, 50 * MIB), 0);
    KCHECK_EQ(ptable_remove(t, 2), 0);
    KCHECK_EQ(ptable_remove(t, 2), -ENOENT);
    ptable_free(t);

    /* MBR: four primaries, then full. */
    memset(t, 0, sizeof *t);
    KCHECK_EQ(ptable_new(t, DISK_GIB, PT_MBR), 0);
    for (uint32_t i = 0; i < 4; i++) {
        KCHECK_EQ(ptable_add(t, (1 + i * 10) * MIB, 10 * MIB, 0x0C, NULL, NULL, &n), 0);
        KCHECK_EQ(n, i + 1);
    }
    KCHECK(!ptable_has_free_entry(t));
    KCHECK_EQ(ptable_add(t, 100 * MIB, 10 * MIB, 0x0C, NULL, NULL, &n), -ENOSPC);
    /* No names on MBR, no type 0 or extended/protective. */
    KCHECK_EQ(ptable_remove(t, 4), 0);
    KCHECK_EQ(ptable_add(t, 100 * MIB, 10 * MIB, 0x0C, NULL, "x", &n), -EINVAL);
    KCHECK_EQ(ptable_add(t, 100 * MIB, 10 * MIB, 0x05, NULL, NULL, &n), -EINVAL);
    KCHECK_EQ(ptable_add(t, 100 * MIB, 10 * MIB, 0xEE, NULL, NULL, &n), -EINVAL);
    KCHECK_EQ(ptable_add(t, 100 * MIB, 10 * MIB, 0x00, NULL, NULL, &n), -EINVAL);
    ptable_free(t);
    kfree(t);
}

/* ------------------------------------------------------------- GPT -- */

KTEST(diskman_new_gpt_has_both_copies_and_a_protective_mbr)
{
    struct block_device *disk = make_disk("ktdm1", DISK_GIB);
    KCHECK(disk != NULL);
    /* An empty disk needs no typed name. */
    struct disk_request r = request(DISK_OP_NEW_TABLE, "ktdm1");
    r.table = DISK_TABLE_GPT;
    RUN_EQ(r, 0);
    KCHECK_EQ(last.state, DISK_JOB_DONE);
    KCHECK_EQ(last.progress, 1000);

    uint8_t *s = kmalloc(512);
    KCHECK(s != NULL);
    KCHECK_EQ(block_read(disk, 0, 1, s), 0);
    KCHECK_EQ(s[510], 0x55);
    KCHECK_EQ(s[511], 0xAA);
    KCHECK_EQ(s[446 + 4], 0xEE);                        /* protective */
    KCHECK_EQ(block_read(disk, 1, 1, s), 0);
    KCHECK_EQ(memcmp(s, "EFI PART", 8), 0);
    KCHECK_EQ(block_read(disk, DISK_GIB - 1, 1, s), 0);  /* the backup header */
    KCHECK_EQ(memcmp(s, "EFI PART", 8), 0);

    struct disk_layout *l = describe("ktdm1");
    KCHECK(l != NULL);
    KCHECK_EQ(l->info.table, DISK_TABLE_GPT);
    KCHECK_EQ(l->info.state, DISK_STATE_OK);
    KCHECK(l->info.flags & DISK_EDITABLE);
    KCHECK_EQ(l->info.bus, DISK_BUS_MEMORY);
    KCHECK_EQ(l->info.max_entries, 128);
    KCHECK_EQ(l->info.partition_count, 0);
    KCHECK_EQ(l->info.gap_count, 1);
    KCHECK_EQ(l->gaps[0].start, MIB);

    /* Damage the main header: the backup is used, and repair restores
     * both. */
    memset(s, 0, 512);
    KCHECK_EQ(block_write(disk, 1, 1, s), 0);
    KCHECK_EQ(block_sync(disk), 0);
    KCHECK_EQ(diskman_describe("ktdm1", l), 0);
    KCHECK_EQ(l->info.state, DISK_STATE_PRIMARY_BAD);
    KCHECK(!(l->info.flags & DISK_EDITABLE));
    r = request(DISK_OP_CREATE, "ktdm1");
    r.start = MIB;
    r.sectors = 100 * MIB;
    RUN_EQ(r, -EINVAL);                                 /* not edited damaged */
    r = request(DISK_OP_REPAIR_TABLE, "ktdm1");
    RUN_EQ(r, 0);
    KCHECK_EQ(diskman_describe("ktdm1", l), 0);
    KCHECK_EQ(l->info.state, DISK_STATE_OK);
    r = request(DISK_OP_REPAIR_TABLE, "ktdm1");
    RUN_EQ(r, -EINVAL);                                 /* nothing to repair */
    kfree(s);
    kfree(l);
    drop_disk(disk);
}

KTEST(diskman_creates_formats_and_mounts_a_partition)
{
    struct block_device *disk = make_disk("ktdm2", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdm2", 0, 0, false), 0);
    struct disk_request r = request(DISK_OP_CREATE, "ktdm2");
    r.start = MIB;
    r.sectors = 300 * MIB;
    r.flags = DISK_REQ_FORMAT | DISK_REQ_MOUNT;
    strlcpy(r.label, "Photos", sizeof r.label);
    strlcpy(r.name, "My photos", sizeof r.name);
    RUN_EQ(r, 0);
    KCHECK_STR_EQ(last.device, "ktdm2p1");
    KCHECK(last.mount[0] == '/');
    char path[FILE_PATH_MAX];
    strlcpy(path, last.mount, sizeof path);
    KCHECK_EQ(write_file(path, "a.bin"), 0);

    struct disk_layout *l = describe("ktdm2");
    KCHECK(l != NULL);
    const struct disk_part *p = part_of(l, 1);
    KCHECK(p != NULL);
    KCHECK_EQ(p->start, MIB);
    KCHECK_EQ(p->sectors, 300 * MIB);
    KCHECK_EQ(p->fs, DISK_FS_FAT32);
    KCHECK_STR_EQ(p->label, "PHOTOS");
    KCHECK_STR_EQ(p->name, "My photos");
    KCHECK_STR_EQ(p->mount, path);
    KCHECK(p->flags & DPART_MOUNTED);
    KCHECK(p->flags & DPART_FREE_KNOWN);
    KCHECK(!(p->flags & DPART_PROTECTED));
    KCHECK_STR_EQ(p->type_name, "Microsoft basic data");
    KCHECK(l->info.flags & DISK_IN_USE);
    /* Room to grow was planned: the FAT can describe much more. */
    KCHECK(p->fs_max_sectors > 600 * MIB);

    /* Unmounted and mounted again: the file is still there. */
    KCHECK_EQ(unmount_part("ktdm2", 1), 0);
    KCHECK_EQ(unmount_part("ktdm2", 1), -EINVAL);       /* not mounted */
    KCHECK_EQ(mount_part("ktdm2", 1, path), 0);
    KCHECK(file_intact(path, "a.bin"));
    KCHECK_EQ(mount_part("ktdm2", 1, path), -EBUSY);    /* already */
    KCHECK_EQ(unmount_part("ktdm2", 1), 0);
    KCHECK_EQ(check_part("ktdm2", 1, false), 0);
    kfree(l);
    drop_disk(disk);
}

KTEST(diskman_refuses_bad_places_and_sizes)
{
    struct block_device *disk = make_disk("ktdm3", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdm3", MIB, 100 * MIB, false), 0);
    struct disk_request r = request(DISK_OP_CREATE, "ktdm3");
    r.start = 50 * MIB;                                 /* overlaps p1 */
    r.sectors = 100 * MIB;
    RUN_EQ(r, -EINVAL);
    r.start = 101 * MIB + 8;                            /* not aligned */
    r.sectors = 10 * MIB;
    RUN_EQ(r, -EINVAL);
    r.start = 101 * MIB;
    r.sectors = 10 * MIB + 1;
    RUN_EQ(r, -EINVAL);
    r.start = 1000 * MIB;                               /* past the end */
    r.sectors = 100 * MIB;
    RUN_EQ(r, -EINVAL);
    r.start = 101 * MIB;                                /* too small for FAT32 */
    r.sectors = 20 * MIB;
    r.flags = DISK_REQ_FORMAT;
    RUN_EQ(r, -ENOSPC);
    r.sectors = 100 * MIB;                              /* a label FAT can't hold */
    strlcpy(r.label, "a/b", sizeof r.label);
    RUN_EQ(r, -EINVAL);
    /* Nothing of that changed the disk. */
    struct disk_layout *l = describe("ktdm3");
    KCHECK(l != NULL);
    KCHECK_EQ(l->info.partition_count, 1);

    /* Form errors are refused by diskman_start itself, with a reply. */
    struct cred root = CRED_ROOT;
    uint64_t id;
    char reply[160];
    r = request(DISK_OP_CREATE, "ktdm3");
    KCHECK_EQ(diskman_start(&r, &root, &id, reply, sizeof reply), -EINVAL);  /* no size */
    KCHECK(reply[0] != '\0');
    r = request(99, "ktdm3");
    KCHECK_EQ(diskman_start(&r, &root, &id, reply, sizeof reply), -EINVAL);
    r = request(DISK_OP_NEW_TABLE, "ktdm3");
    r.table = DISK_TABLE_WHOLE;
    KCHECK_EQ(diskman_start(&r, &root, &id, reply, sizeof reply), -EINVAL);
    r = request(DISK_OP_MERGE, "ktdm3");
    r.number = r.number2 = 1;
    KCHECK_EQ(diskman_start(&r, &root, &id, reply, sizeof reply), -EINVAL);
    r = request(DISK_OP_DELETE, "ktdm3");
    memset(r.confirm, 'x', sizeof r.confirm);           /* not terminated */
    KCHECK_EQ(diskman_start(&r, &root, &id, reply, sizeof reply), -EINVAL);
    r = request(DISK_OP_DELETE, "no-such-disk");
    r.number = 1;
    RUN_EQ(r, -ENODEV);
    r = request(DISK_OP_DELETE, "ktdm3");
    r.number = 7;
    RUN_EQ(r, -ESTALE);                                 /* no partition 7 */
    kfree(l);
    drop_disk(disk);
}

KTEST(diskman_mbr_holds_four_primary_partitions)
{
    struct block_device *disk = make_disk("ktdm4", DISK_GIB);
    KCHECK(disk != NULL);
    struct disk_request r = request(DISK_OP_NEW_TABLE, "ktdm4");
    r.table = DISK_TABLE_MBR;
    RUN_EQ(r, 0);
    for (uint32_t i = 0; i < 4; i++) {
        r = request(DISK_OP_CREATE, "ktdm4");
        r.start = (1 + i * 10) * MIB;
        r.sectors = 10 * MIB;
        RUN_EQ(r, 0);
    }
    struct disk_layout *l = describe("ktdm4");
    KCHECK(l != NULL);
    KCHECK_EQ(l->info.table, DISK_TABLE_MBR);
    KCHECK_EQ(l->info.partition_count, 4);
    KCHECK(l->info.flags & DISK_TABLE_FULL);
    KCHECK_STR_EQ(l->parts[3].device, "ktdm4p4");
    KCHECK_EQ(l->parts[0].mbr_type, 0x0C);
    r = request(DISK_OP_CREATE, "ktdm4");
    r.start = 100 * MIB;
    r.sectors = 10 * MIB;
    RUN_EQ(r, -ENOSPC);
    /* GPT names don't exist on MBR. */
    r = request(DISK_OP_SET, "ktdm4");
    r.number = 2;
    r.flags = DISK_REQ_SET_NAME;
    strlcpy(r.name, "x", sizeof r.name);
    RUN_EQ(r, -EINVAL);
    /* The type does. */
    r = request(DISK_OP_SET, "ktdm4");
    r.number = 2;
    r.flags = DISK_REQ_SET_TYPE;
    r.mbr_type = 0x83;
    RUN_EQ(r, 0);
    KCHECK_EQ(diskman_describe("ktdm4", l), 0);
    KCHECK_EQ(part_of(l, 2)->mbr_type, 0x83);
    /* ... after which it is protected (Linux). */
    KCHECK(part_of(l, 2)->flags & DPART_PROTECTED);
    r = request(DISK_OP_DELETE, "ktdm4");
    r.number = 2;
    RUN_EQ(r, -EACCES);
    strlcpy(r.confirm, "ktdm4p2", sizeof r.confirm);
    RUN_EQ(r, 0);
    KCHECK_EQ(diskman_describe("ktdm4", l), 0);
    KCHECK_EQ(l->info.partition_count, 3);
    KCHECK(!(l->info.flags & DISK_TABLE_FULL));
    /* A new table over partitions needs the disk's name. */
    r = request(DISK_OP_NEW_TABLE, "ktdm4");
    r.table = DISK_TABLE_GPT;
    RUN_EQ(r, -EACCES);
    strlcpy(r.confirm, "ktdm4p1", sizeof r.confirm);
    RUN_EQ(r, -EACCES);
    strlcpy(r.confirm, "ktdm4", sizeof r.confirm);
    RUN_EQ(r, 0);
    KCHECK_EQ(diskman_describe("ktdm4", l), 0);
    KCHECK_EQ(l->info.table, DISK_TABLE_GPT);
    KCHECK_EQ(l->info.partition_count, 0);
    KCHECK(!block_exists("ktdm4p1"));
    kfree(l);
    drop_disk(disk);
}

KTEST(diskman_never_writes_a_read_only_disk)
{
    struct block_device *disk = make_disk("ktdm5", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdm5", MIB, 100 * MIB, true), 0);
    uint8_t *before = kmalloc(512), *after = kmalloc(512);
    KCHECK(before != NULL && after != NULL);
    KCHECK_EQ(block_read(disk, 1, 1, before), 0);

    disk->read_only = true;
    strlcpy(disk->read_only_reason, "started without the boot option nvme=rw",
            sizeof disk->read_only_reason);
    struct disk_layout *l = describe("ktdm5");
    KCHECK(l != NULL);
    KCHECK(l->info.flags & DISK_READ_ONLY);
    KCHECK_STR_EQ(l->info.read_only_reason, "started without the boot option nvme=rw");

    struct disk_request r = request(DISK_OP_NEW_TABLE, "ktdm5");
    r.table = DISK_TABLE_MBR;
    strlcpy(r.confirm, "ktdm5", sizeof r.confirm);
    RUN_EQ(r, -EROFS);
    r = request(DISK_OP_CREATE, "ktdm5");
    r.start = 200 * MIB;
    r.sectors = 10 * MIB;
    RUN_EQ(r, -EROFS);
    static const uint32_t ops[] = { DISK_OP_DELETE, DISK_OP_FORMAT, DISK_OP_RESIZE,
                                    DISK_OP_SET, DISK_OP_REPAIR_TABLE };
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++) {
        r = request(ops[i], "ktdm5");
        r.number = 1;
        r.sectors = 200 * MIB;
        r.flags = ops[i] == DISK_OP_SET ? DISK_REQ_SET_LABEL : 0;
        RUN_EQ(r, -EROFS);
    }
    KCHECK_EQ(check_part("ktdm5", 1, true), -EROFS);
    /* Looking is fine: a check that changes nothing. */
    KCHECK_EQ(check_part("ktdm5", 1, false), 0);
    KCHECK_EQ(block_read(disk, 1, 1, after), 0);
    KCHECK_EQ(memcmp(before, after, 512), 0);
    disk->read_only = false;
    kfree(before);
    kfree(after);
    kfree(l);
    drop_disk(disk);
}

/* bootdisk_test.c: a stick written from Kovalen's ISO (its GPT, the
 * backup at the image's end), `image` sectors long. */
int bootdisk_test_write_iso_stick(struct block_device *disk, uint64_t image, uint8_t guid[16]);

KTEST(diskman_adds_a_partition_after_the_boot_partitions_of_a_gpt_stick)
{
    const uint64_t image = 4 * MIB;
    struct block_device *disk = make_disk("ktdmboot", 256 * MIB);
    KCHECK(disk != NULL);
    struct bootdisk_media m = { 0 };
    KCHECK_EQ(bootdisk_test_write_iso_stick(disk, image, m.gpt_disk_uuid), 0);
    bootdisk_pretend(&m);
    KCHECK_EQ(block_scan_partitions(disk), 3);
    KCHECK_EQ(disk->boot_end, image);

    struct disk_layout *l = describe("ktdmboot");
    KCHECK(l != NULL);
    KCHECK_EQ(l->info.table, DISK_TABLE_GPT);
    KCHECK_EQ(l->info.state, DISK_STATE_BACKUP_BAD);    /* at the image's end */
    KCHECK(l->info.flags & DISK_EDITABLE);
    KCHECK_EQ(l->info.partition_count, 3);
    for (uint32_t i = 1; i <= 3; i++)
        KCHECK(part_of(l, i)->flags & DPART_PROTECTED);
    KCHECK_EQ(l->info.gap_count, 1);
    KCHECK_EQ(l->gaps[0].start, image);

    /* Among the boot partitions, or changing them: refused. */
    struct disk_request r = request(DISK_OP_CREATE, "ktdmboot");
    r.start = MIB;
    r.sectors = 2 * MIB;
    RUN_EQ(r, -EROFS);
    r = request(DISK_OP_DELETE, "ktdmboot");
    r.number = 2;
    strlcpy(r.confirm, "ktdmbootp2", sizeof r.confirm);
    RUN_EQ(r, -EROFS);
    r = request(DISK_OP_FORMAT, "ktdmboot");
    r.number = 3;
    strlcpy(r.confirm, "ktdmbootp3", sizeof r.confirm);
    RUN_EQ(r, -EROFS);
    r = request(DISK_OP_NEW_TABLE, "ktdmboot");
    r.table = DISK_TABLE_GPT;
    strlcpy(r.confirm, "ktdmboot", sizeof r.confirm);
    RUN_EQ(r, -EROFS);

    /* After them: made and formatted; the GPT's backup now at the end. */
    r = request(DISK_OP_CREATE, "ktdmboot");
    r.start = image;
    r.sectors = 100 * MIB;
    r.flags = DISK_REQ_FORMAT;
    strlcpy(r.label, "KOVALEN", sizeof r.label);
    RUN_EQ(r, 0);
    KCHECK_EQ(diskman_describe("ktdmboot", l), 0);
    KCHECK_EQ(l->info.state, DISK_STATE_OK);
    KCHECK_EQ(l->info.partition_count, 4);
    KCHECK(!(part_of(l, 4)->flags & DPART_PROTECTED));
    KCHECK_EQ(part_of(l, 4)->fs, DISK_FS_FAT32);
    KCHECK_EQ(disk->boot_end, image);
    uint8_t *s = kmalloc(512);
    KCHECK(s != NULL);
    KCHECK_EQ(block_read(disk, 256 * MIB - 1, 1, s), 0);
    KCHECK_EQ(memcmp(s, "EFI PART", 8), 0);
    kfree(s);
    bootdisk_pretend(NULL);
    kfree(l);
    drop_disk(disk);
}

KTEST(diskman_leaves_mounted_volumes_alone_unless_asked)
{
    struct block_device *disk = make_disk("ktdm6", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdm6", MIB, 100 * MIB, true), 0);
    char path[FILE_PATH_MAX];
    KCHECK_EQ(mount_part("ktdm6", 1, path), 0);

    /* Another partition can't be added while p1 is mounted... */
    struct disk_request r = request(DISK_OP_CREATE, "ktdm6");
    r.start = 200 * MIB;
    r.sectors = 10 * MIB;
    RUN_EQ(r, -EBUSY);
    r = request(DISK_OP_FORMAT, "ktdm6");
    r.number = 1;
    RUN_EQ(r, -EBUSY);
    /* ... nor with a file open, even when asked to unmount first. */
    char file[FILE_PATH_MAX];
    ksnprintf(file, sizeof file, "%s/open.txt", path);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(file, FILE_WRITE | FILE_CREATE, &f), 0);
    r = request(DISK_OP_DELETE, "ktdm6");
    r.number = 1;
    r.flags = DISK_REQ_UNMOUNT_FIRST;
    RUN_EQ(r, -EBUSY);
    vfs_close(f);
    char where[FILE_PATH_MAX];
    struct block_device *p1 = block_get("ktdm6p1");
    KCHECK(p1 != NULL);
    int mounted = storage_mount_point(p1, where);
    block_put(p1);
    KCHECK_EQ(mounted, 0);                              /* still */
    /* With nothing open, it is unmounted, then deleted. */
    RUN_EQ(r, 0);
    KCHECK(!block_exists("ktdm6p1"));
    struct file_info info;
    KCHECK(vfs_stat(file, &info) < 0);
    drop_disk(disk);
}

KTEST(diskman_protects_other_systems_partitions)
{
    struct block_device *disk = make_disk("ktdm7", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdm7", 0, 0, false), 0);
    /* An EFI system partition. */
    struct disk_request r = request(DISK_OP_CREATE, "ktdm7");
    r.start = MIB;
    r.sectors = 100 * MIB;
    static const uint8_t efi[16] = DISK_GUID_EFI_SYSTEM;
    memcpy(r.type_guid, efi, 16);
    RUN_EQ(r, 0);
    /* A "basic data" partition holding BitLocker. */
    r = request(DISK_OP_CREATE, "ktdm7");
    r.start = 101 * MIB;
    r.sectors = 100 * MIB;
    RUN_EQ(r, 0);
    struct block_device *p2 = block_get("ktdm7p2");
    KCHECK(p2 != NULL);
    uint8_t *s = kzalloc(512);
    KCHECK(s != NULL);
    memcpy(s + 3, "-FVE-FS-", 8);
    s[510] = 0x55;
    s[511] = 0xAA;
    KCHECK_EQ(block_write(p2, 0, 1, s), 0);
    KCHECK_EQ(block_sync(p2), 0);

    struct disk_layout *l = describe("ktdm7");
    KCHECK(l != NULL);
    KCHECK(part_of(l, 1)->flags & DPART_PROTECTED);
    KCHECK_STR_EQ(part_of(l, 1)->type_name, "EFI system");
    KCHECK(part_of(l, 2)->flags & DPART_PROTECTED);
    KCHECK_EQ(part_of(l, 2)->fs, DISK_FS_BITLOCKER);

    r = request(DISK_OP_FORMAT, "ktdm7");
    r.number = 2;
    RUN_EQ(r, -EACCES);
    KCHECK_EQ(block_read(p2, 0, 1, s), 0);
    KCHECK_EQ(memcmp(s + 3, "-FVE-FS-", 8), 0);         /* untouched */
    block_put(p2);
    r = request(DISK_OP_DELETE, "ktdm7");
    r.number = 1;
    RUN_EQ(r, -EACCES);
    strlcpy(r.confirm, "ktdm7", sizeof r.confirm);      /* the disk's name won't do */
    RUN_EQ(r, -EACCES);
    r = request(DISK_OP_SET, "ktdm7");
    r.number = 1;
    r.flags = DISK_REQ_SET_TYPE;
    static const uint8_t basic[16] = DISK_GUID_BASIC_DATA;
    memcpy(r.type_guid, basic, 16);
    RUN_EQ(r, -EACCES);
    /* The name typed: done. */
    r = request(DISK_OP_DELETE, "ktdm7");
    r.number = 1;
    strlcpy(r.confirm, "ktdm7p1", sizeof r.confirm);
    RUN_EQ(r, 0);
    /* A view that changed meanwhile: refused, nothing done. */
    r = request(DISK_OP_DELETE, "ktdm7");
    r.number = 2;
    strlcpy(r.confirm, "ktdm7p2", sizeof r.confirm);
    r.expect_start = 101 * MIB;
    r.expect_sectors = 99 * MIB;
    RUN_EQ(r, -ESTALE);
    r.expect_sectors = 100 * MIB;
    RUN_EQ(r, 0);
    KCHECK_EQ(diskman_describe("ktdm7", l), 0);
    KCHECK_EQ(l->info.partition_count, 0);
    kfree(s);
    kfree(l);
    drop_disk(disk);
}

/* ---------------------------------------------------- resizing FAT32 -- */

KTEST(diskman_grows_a_fat32_partition_keeping_its_files)
{
    struct block_device *disk = make_disk("ktdm8", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdm8", MIB, 300 * MIB, true), 0);
    char path[FILE_PATH_MAX];
    KCHECK_EQ(mount_part("ktdm8", 1, path), 0);
    KCHECK_EQ(write_file(path, "keep.bin"), 0);
    struct fs_info before;
    KCHECK_EQ(vfs_statfs(path, &before), 0);

    /* Mounted: refused; asked to unmount first: done. */
    struct disk_request r = request(DISK_OP_RESIZE, "ktdm8");
    r.number = 1;
    r.sectors = 600 * MIB;
    r.expect_start = MIB;
    r.expect_sectors = 300 * MIB;
    RUN_EQ(r, -EBUSY);
    r.flags = DISK_REQ_UNMOUNT_FIRST;
    RUN_EQ(r, 0);

    struct disk_layout *l = describe("ktdm8");
    KCHECK(l != NULL);
    KCHECK_EQ(part_of(l, 1)->sectors, 600 * MIB);
    KCHECK_EQ(part_of(l, 1)->fs_bytes, 600 * MIB * 512);
    KCHECK_EQ(check_part("ktdm8", 1, false), 0);
    KCHECK(strstr(last.message, "No problems") != NULL);
    KCHECK_EQ(mount_part("ktdm8", 1, path), 0);
    KCHECK(file_intact(path, "keep.bin"));
    struct fs_info grown;
    KCHECK_EQ(vfs_statfs(path, &grown), 0);
    KCHECK(grown.total_bytes > before.total_bytes + 250ull * 1024 * 1024);
    KCHECK(grown.free_bytes > before.free_bytes + 250ull * 1024 * 1024);
    /* It holds new files in the new space too. */
    KCHECK_EQ(write_file(path, "new.bin"), 0);
    KCHECK_EQ(unmount_part("ktdm8", 1), 0);
    KCHECK_EQ(check_part("ktdm8", 1, false), 0);

    /* Beyond what its FAT can describe: refused, with the reason. */
    KCHECK_EQ(diskman_describe("ktdm8", l), 0);
    uint64_t max = part_of(l, 1)->fs_max_sectors;
    r = request(DISK_OP_RESIZE, "ktdm8");
    r.number = 1;
    r.sectors = (max / MIB + 2) * MIB - MIB;            /* past max, aligned end */
    if (r.sectors + MIB <= DISK_GIB - MIB) {
        RUN_EQ(r, -ENOSPC);
    }
    /* Not into the next partition. */
    struct disk_request c = request(DISK_OP_CREATE, "ktdm8");
    c.start = 700 * MIB;
    c.sectors = 10 * MIB;
    RUN_EQ(c, 0);
    r.sectors = 750 * MIB;
    r.flags = 0;
    RUN_EQ(r, -EINVAL);
    /* A small volume (512-byte clusters) can't grow: its FAT is full size. */
    c.start = 800 * MIB;
    c.sectors = 64 * MIB;
    c.flags = DISK_REQ_FORMAT;
    RUN_EQ(c, 0);
    r = request(DISK_OP_RESIZE, "ktdm8");
    r.number = 3;
    r.sectors = 128 * MIB;
    RUN_EQ(r, -ENOSPC);
    kfree(l);
    drop_disk(disk);
}

KTEST(diskman_shrinks_only_over_free_clusters)
{
    struct block_device *disk = make_disk("ktdm9", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdm9", MIB, 500 * MIB, true), 0);
    char path[FILE_PATH_MAX];
    KCHECK_EQ(mount_part("ktdm9", 1, path), 0);
    KCHECK_EQ(write_file(path, "keep.bin"), 0);
    KCHECK_EQ(unmount_part("ktdm9", 1), 0);
    struct disk_request r = request(DISK_OP_RESIZE, "ktdm9");
    r.number = 1;
    r.sectors = 300 * MIB;
    RUN_EQ(r, 0);
    struct disk_layout *l = describe("ktdm9");
    KCHECK(l != NULL);
    KCHECK_EQ(part_of(l, 1)->sectors, 300 * MIB);
    KCHECK_EQ(part_of(l, 1)->fs_bytes, 300 * MIB * 512);
    KCHECK_EQ(check_part("ktdm9", 1, false), 0);
    KCHECK_EQ(mount_part("ktdm9", 1, path), 0);
    KCHECK(file_intact(path, "keep.bin"));
    KCHECK_EQ(unmount_part("ktdm9", 1), 0);
    /* Below FAT32's minimum (65525 clusters): refused. */
    r.sectors = 100 * MIB;
    RUN_EQ(r, -ENOSPC);
    /* No FAT32 inside: refused (it would gain nothing). */
    struct disk_request c = request(DISK_OP_CREATE, "ktdm9");
    c.start = 400 * MIB;
    c.sectors = 50 * MIB;
    RUN_EQ(c, 0);
    r = request(DISK_OP_RESIZE, "ktdm9");
    r.number = 2;
    r.sectors = 60 * MIB;
    RUN_EQ(r, -EINVAL);
    kfree(l);
    drop_disk(disk);
}

KTEST(diskman_merges_two_partitions)
{
    struct block_device *disk = make_disk("ktdma", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdma", MIB, 300 * MIB, true), 0);
    struct disk_request c = request(DISK_OP_CREATE, "ktdma");
    c.start = 310 * MIB;                                /* a gap between */
    c.sectors = 200 * MIB;
    c.flags = DISK_REQ_FORMAT;
    RUN_EQ(c, 0);
    char path[FILE_PATH_MAX];
    KCHECK_EQ(mount_part("ktdma", 1, path), 0);
    KCHECK_EQ(write_file(path, "keep.bin"), 0);
    KCHECK_EQ(unmount_part("ktdma", 1), 0);

    /* The wrong way round: refused. */
    struct disk_request r = request(DISK_OP_MERGE, "ktdma");
    r.number = 2;
    r.number2 = 1;
    RUN_EQ(r, -EINVAL);
    r.number = 1;
    r.number2 = 2;
    r.expect_start = MIB;
    r.expect_sectors = 300 * MIB;
    RUN_EQ(r, 0);
    struct disk_layout *l = describe("ktdma");
    KCHECK(l != NULL);
    KCHECK_EQ(l->info.partition_count, 1);
    KCHECK_EQ(part_of(l, 1)->sectors, 509 * MIB);
    KCHECK_EQ(part_of(l, 1)->fs_bytes, 509 * MIB * 512);
    KCHECK(!block_exists("ktdmap2"));
    KCHECK_EQ(check_part("ktdma", 1, false), 0);
    KCHECK_EQ(mount_part("ktdma", 1, path), 0);
    KCHECK(file_intact(path, "keep.bin"));
    KCHECK_EQ(unmount_part("ktdma", 1), 0);
    kfree(l);
    drop_disk(disk);
}

static int ext4_check_call(struct filesystem *fs, void *report)
{
    return ext4_check(fs, report);
}

/* An ext4 volume: grows (with its partition, or alone to fill it), never
 * shrinks; merged into, it grows too. */
KTEST(diskman_grows_an_ext4_volume)
{
    struct block_device *disk = make_disk("ktdmg", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdmg", MIB, 64 * MIB, false), 0);
    /* ext4 on the first half of the partition only. */
    struct block_device *part = block_get("ktdmgp1");
    KCHECK(part != NULL);
    if (part != NULL) {
        uint64_t sectors = part->sectors;
        part->sectors = 32 * MIB;
        KCHECK_EQ(ext4_format(part, "KTEXT"), 0);
        part->sectors = sectors;
        block_put(part);
    }
    char path[FILE_PATH_MAX];
    KCHECK_EQ(mount_part("ktdmg", 1, path), 0);
    KCHECK_EQ(write_file(path, "keep.bin"), 0);
    KCHECK_EQ(unmount_part("ktdmg", 1), 0);
    struct disk_layout *l = describe("ktdmg");
    KCHECK(l != NULL);
    KCHECK_EQ(part_of(l, 1)->fs, DISK_FS_EXT4);
    KCHECK_EQ(part_of(l, 1)->fs_bytes, 32 * MIB * 512);

    /* Protected (Linux's): only with its name typed. */
    struct disk_request r = request(DISK_OP_RESIZE, "ktdmg");
    r.number = 1;
    r.sectors = 64 * MIB;
    RUN_EQ(r, -EACCES);
    /* The same size: the volume alone grows to fill the partition. */
    strlcpy(r.confirm, "ktdmgp1", sizeof r.confirm);
    RUN_EQ(r, 0);
    KCHECK(strstr(last.message, "fills its partition") != NULL);
    KCHECK_EQ(diskman_describe("ktdmg", l), 0);
    KCHECK_EQ(part_of(l, 1)->fs_bytes, 64 * MIB * 512);
    /* Again: nothing to do. */
    RUN_EQ(r, -EINVAL);
    KCHECK(strstr(last.message, "fills it") != NULL);
    /* Bigger: the partition, then the volume. */
    r.sectors = 300 * MIB;
    RUN_EQ(r, 0);
    KCHECK_EQ(diskman_describe("ktdmg", l), 0);
    KCHECK_EQ(part_of(l, 1)->sectors, 300 * MIB);
    KCHECK_EQ(part_of(l, 1)->fs_bytes, 300 * MIB * 512);
    /* Never smaller. */
    r.sectors = 200 * MIB;
    RUN_EQ(r, -EINVAL);
    KCHECK(strstr(last.message, "only make ext4 volumes bigger") != NULL);
    /* Merged into: grows over the next partition. */
    struct disk_request c = request(DISK_OP_CREATE, "ktdmg");
    c.start = 301 * MIB;
    c.sectors = 100 * MIB;
    RUN_EQ(c, 0);
    struct disk_request m = request(DISK_OP_MERGE, "ktdmg");
    m.number = 1;
    m.number2 = 2;
    strlcpy(m.confirm, "ktdmgp1", sizeof m.confirm);
    RUN_EQ(m, 0);
    KCHECK_EQ(diskman_describe("ktdmg", l), 0);
    KCHECK_EQ(part_of(l, 1)->fs_bytes, 400 * MIB * 512);
    KCHECK_EQ(mount_part("ktdmg", 1, path), 0);
    KCHECK(file_intact(path, "keep.bin"));
    KCHECK_EQ(write_file(path, "new.bin"), 0);
    struct ext4_check_report report;
    KCHECK_EQ(vfs_with_filesystem(path, ext4_check_call, &report), 0);
    KCHECK_EQ(report.problems, 0);
    KCHECK_EQ(unmount_part("ktdmg", 1), 0);
    kfree(l);
    drop_disk(disk);
}

/* ------------------------------------------- labels, names, checks -- */

KTEST(diskman_sets_labels_names_and_checks)
{
    struct block_device *disk = make_disk("ktdmb", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdmb", MIB, 100 * MIB, true), 0);
    struct disk_request r = request(DISK_OP_SET, "ktdmb");
    r.number = 1;
    r.flags = DISK_REQ_SET_LABEL | DISK_REQ_SET_NAME;
    strlcpy(r.label, "music", sizeof r.label);
    strlcpy(r.name, "Music", sizeof r.name);
    RUN_EQ(r, 0);
    struct disk_layout *l = describe("ktdmb");
    KCHECK(l != NULL);
    KCHECK_STR_EQ(part_of(l, 1)->label, "MUSIC");
    KCHECK_STR_EQ(part_of(l, 1)->name, "Music");
    char path[FILE_PATH_MAX];
    KCHECK_EQ(mount_part("ktdmb", 1, path), 0);
    struct fs_info info;
    KCHECK_EQ(vfs_statfs(path, &info), 0);
    KCHECK_STR_EQ(info.label, "MUSIC");
    /* Checking a mounted volume works (and repairs nothing needed). */
    KCHECK_EQ(check_part("ktdmb", 1, false), 0);
    KCHECK_EQ(check_part("ktdmb", 1, true), 0);
    KCHECK_EQ(unmount_part("ktdmb", 1), 0);
    r.flags = DISK_REQ_SET_LABEL;
    strlcpy(r.label, "a/b", sizeof r.label);
    RUN_EQ(r, -EINVAL);
    /* No FAT32: nothing to check, nothing to label. */
    struct disk_request c = request(DISK_OP_CREATE, "ktdmb");
    c.start = 200 * MIB;
    c.sectors = 10 * MIB;
    RUN_EQ(c, 0);
    KCHECK_EQ(check_part("ktdmb", 2, false), -EINVAL);
    r.number = 2;
    strlcpy(r.label, "X", sizeof r.label);
    RUN_EQ(r, -EINVAL);
    /* Formatting it: then both work. */
    r = request(DISK_OP_FORMAT, "ktdmb");
    r.number = 2;
    RUN_EQ(r, -ENOSPC);                                 /* 10 MiB: too small */
    kfree(l);
    drop_disk(disk);
}

/* G8d stage 4: `disk check` and `fsck` for exFAT and ext4, `disk format
 * PART ext4`. exFAT: checked mounted or not, repaired unmounted (refused
 * while mounted, unless asked to unmount; mounted again after); ext4:
 * formatted, checked while mounted, never repaired. */
KTEST(diskman_checks_exfat_and_ext4_and_formats_ext4)
{
    /* exFAT on a whole disk, left dirty as after a crash. */
    struct block_device *disk = ramdisk_create("ktdmx", 32 * MIB);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    struct ktest_exfat_layout geometry;
    KCHECK_EQ(ktest_make_exfat(disk, 12, "KTDMX", &geometry), 0);
    disk->ejected = true;                       /* mounted only by hand, here */
    KCHECK_EQ(block_register(disk), 0);
    uint8_t sector[512];
    KCHECK_EQ(block_read(disk, 0, 1, sector), 0);
    sector[0x6A] |= 2;                          /* VolumeDirty */
    KCHECK_EQ(block_write(disk, 0, 1, sector), 0);
    KCHECK_EQ(block_sync(disk), 0);

    /* Checked unmounted: no problems, the mark seen. */
    struct disk_request look = request(DISK_OP_CHECK, "ktdmx");
    RUN_EQ(look, 0);
    KCHECK(strstr(last.message, "No problems found on ktdmx") != NULL);
    KCHECK(strstr(last.message, "not unmounted cleanly") != NULL);
    /* Mounted: checked in place; a repair is refused while mounted. */
    KCHECK_EQ(storage_mount(disk, "/tmp/ktdmx", NULL), 0);
    RUN_EQ(look, 0);
    struct disk_request r = request(DISK_OP_CHECK, "ktdmx");
    r.flags = DISK_REQ_REPAIR;
    strlcpy(r.confirm, "ktdmx", sizeof r.confirm);
    RUN_EQ(r, -EBUSY);
    KCHECK(strstr(last.message, "repaired unmounted") != NULL);
    /* Asked to unmount: repaired, the mark cleared, mounted again. */
    r.flags = DISK_REQ_REPAIR | DISK_REQ_UNMOUNT_FIRST;
    RUN_EQ(r, 0);
    KCHECK(strstr(last.message, "Mounted at") != NULL);
    KCHECK(last.mount[0] != '\0');
    KCHECK_EQ(block_read(disk, 0, 1, sector), 0);
    KCHECK_EQ(sector[0x6A] & 2, 0);
    drop_disk(disk);
    vfs_rmdir("/tmp/ktdmx");

    /* ext4: made by a format job, checked mounted only, never repaired. */
    disk = make_disk("ktdme", DISK_GIB);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    KCHECK_EQ(gpt_with_partition("ktdme", MIB, 64 * MIB, false), 0);
    struct disk_request bad = request(DISK_OP_CREATE, "ktdme");
    bad.flags = DISK_REQ_EXT4;
    bad.start = 100 * MIB;
    bad.sectors = 10 * MIB;
    RUN_EQ(bad, -EINVAL);                       /* only a format makes ext4 */
    struct disk_request f = request(DISK_OP_FORMAT, "ktdme");
    f.number = 1;
    f.flags = DISK_REQ_EXT4 | DISK_REQ_MOUNT;
    strlcpy(f.label, "a/b", sizeof f.label);
    RUN_EQ(f, -EINVAL);                         /* a label it can't take */
    strlcpy(f.label, "KTE4", sizeof f.label);
    RUN_EQ(f, 0);
    KCHECK(strstr(last.message, "formatted ext4 as \"KTE4\"") != NULL);
    KCHECK(strstr(last.message, "Mounted at") != NULL);
    struct disk_layout *l = describe("ktdme");
    KCHECK(l != NULL);
    if (l != NULL) {
        KCHECK_EQ(part_of(l, 1)->fs, DISK_FS_EXT4);
        kfree(l);
    }
    KCHECK_EQ(check_part("ktdme", 1, false), 0);
    KCHECK(strstr(last.message, "No problems found on ktdmep1") != NULL);
    struct disk_request fix = request(DISK_OP_CHECK, "ktdme");
    fix.number = 1;
    fix.flags = DISK_REQ_REPAIR;
    strlcpy(fix.confirm, "ktdmep1", sizeof fix.confirm);
    RUN_EQ(fix, -ENOSYS);
    KCHECK(strstr(last.message, "doesn't repair them") != NULL);
    KCHECK_EQ(unmount_part("ktdme", 1), 0);
    KCHECK_EQ(check_part("ktdme", 1, false), -ENOENT);
    KCHECK(strstr(last.message, "isn't mounted") != NULL);
    drop_disk(disk);
}

/*
 * K492: a format job with DISK_REQ_EXFAT makes an exFAT volume over the
 * FAT32 one on a GPT partition: mounted after, written, checked clean by
 * the job's check, its label's case kept, PartitionOffset the partition's
 * start. The flag goes only with a format, and not with DISK_REQ_EXT4.
 */
KTEST(diskman_formats_exfat)
{
    struct block_device *disk = make_disk("ktdmf", DISK_GIB);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    KCHECK_EQ(gpt_with_partition("ktdmf", MIB, 300 * MIB, true), 0);
    struct disk_request bad = request(DISK_OP_CREATE, "ktdmf");
    bad.flags = DISK_REQ_EXFAT;
    bad.start = 400 * MIB;
    bad.sectors = 10 * MIB;
    RUN_EQ(bad, -EINVAL);                       /* only a format makes exFAT */
    struct disk_request f = request(DISK_OP_FORMAT, "ktdmf");
    f.number = 1;
    f.flags = DISK_REQ_EXFAT | DISK_REQ_EXT4;
    RUN_EQ(f, -EINVAL);                         /* one kind, not both */
    f.flags = DISK_REQ_EXFAT | DISK_REQ_MOUNT;
    strlcpy(f.label, "a:b", sizeof f.label);
    RUN_EQ(f, -EINVAL);                         /* a label it can't take */
    strlcpy(f.label, "Films 2026", sizeof f.label);
    RUN_EQ(f, 0);
    KCHECK(strstr(last.message, "formatted exFAT as \"Films 2026\"") != NULL);
    KCHECK(strstr(last.message, "Mounted at") != NULL);
    char mount[FILE_PATH_MAX];
    strlcpy(mount, last.mount, sizeof mount);
    struct disk_layout *l = describe("ktdmf");
    KCHECK(l != NULL);
    if (l != NULL) {
        KCHECK_EQ(part_of(l, 1)->fs, DISK_FS_EXFAT);
        kfree(l);
    }
    struct fs_info info;
    KCHECK_EQ(vfs_statfs(mount, &info), 0);
    KCHECK_STR_EQ(info.type, "exfat");
    KCHECK_STR_EQ(info.label, "Films 2026");
    KCHECK(!info.read_only);
    KCHECK_EQ(info.block_size, 32768);          /* 300 MiB: Windows' 32 KiB */
    KCHECK_EQ(write_file(mount, "film.bin"), 0);
    KCHECK_EQ(check_part("ktdmf", 1, false), 0);
    KCHECK(strstr(last.message, "No problems found on ktdmfp1") != NULL);
    KCHECK_EQ(unmount_part("ktdmf", 1), 0);
    /* The boot sector, read through the disk: the partition's start. */
    uint8_t sector[512];
    KCHECK_EQ(block_read(disk, MIB, 1, sector), 0);
    KCHECK(memcmp(sector + 3, "EXFAT   ", 8) == 0);
    uint64_t offset, length;
    memcpy(&offset, sector + 0x40, 8);
    memcpy(&length, sector + 0x48, 8);
    KCHECK_EQ(offset, MIB);
    KCHECK_EQ(length, 300 * MIB);
    KCHECK_EQ(mount_part("ktdmf", 1, mount), 0);
    KCHECK(file_intact(mount, "FILM.BIN"));       /* names ignore case */
    drop_disk(disk);
}

/* ------------------------------------------------------- damaged MBR -- */

static void mbr_entry(uint8_t *s, int slot, uint8_t type, uint32_t start, uint32_t sectors)
{
    uint8_t *e = s + 446 + slot * 16;
    e[4] = type;
    memcpy(e + 8, &start, 4);
    memcpy(e + 12, &sectors, 4);
}

KTEST(diskman_does_not_edit_a_damaged_table)
{
    struct block_device *disk = make_disk("ktdmc", DISK_GIB);
    KCHECK(disk != NULL);
    uint8_t *s = kzalloc(512);
    KCHECK(s != NULL);
    mbr_entry(s, 0, 0x0C, 2048, 100 * 2048);
    mbr_entry(s, 1, 0x0C, 50 * 2048, 100 * 2048);       /* overlaps the first */
    s[510] = 0x55;
    s[511] = 0xAA;
    KCHECK_EQ(block_write(disk, 0, 1, s), 0);
    KCHECK_EQ(block_sync(disk), 0);
    struct disk_layout *l = describe("ktdmc");
    KCHECK(l != NULL);
    KCHECK_EQ(l->info.table, DISK_TABLE_MBR);
    KCHECK_EQ(l->info.state, DISK_STATE_BAD_ENTRIES);
    KCHECK(!(l->info.flags & DISK_EDITABLE));
    KCHECK(l->info.note[0] != '\0');
    struct disk_request r = request(DISK_OP_CREATE, "ktdmc");
    r.start = 500 * MIB;
    r.sectors = 10 * MIB;
    RUN_EQ(r, -EINVAL);
    r = request(DISK_OP_DELETE, "ktdmc");
    r.number = 1;
    RUN_EQ(r, -EINVAL);
    /* A new table is always possible (with the disk's name). */
    r = request(DISK_OP_NEW_TABLE, "ktdmc");
    r.table = DISK_TABLE_MBR;
    RUN_EQ(r, -EACCES);
    strlcpy(r.confirm, "ktdmc", sizeof r.confirm);
    RUN_EQ(r, 0);
    KCHECK_EQ(diskman_describe("ktdmc", l), 0);
    KCHECK_EQ(l->info.state, DISK_STATE_OK);
    KCHECK_EQ(l->info.partition_count, 0);
    kfree(s);
    kfree(l);
    drop_disk(disk);
}

/* --------------------------------------------- rights, jobs, watcher -- */

KTEST(diskman_only_root_changes_disks)
{
    struct block_device *disk = make_disk("ktdmd", DISK_GIB);
    KCHECK(disk != NULL);
    struct cred user = CRED_USER;
    uint64_t id = 0;
    char reply[160];
    struct disk_request r = request(DISK_OP_NEW_TABLE, "ktdmd");
    r.table = DISK_TABLE_GPT;
    KCHECK_EQ(diskman_start(&r, &user, &id, reply, sizeof reply), -EPERM);
    KCHECK_STR_EQ(reply, "Only root can change disks.");
    KCHECK_EQ(diskman_cancel(1, &user), -EPERM);
    struct disk_layout *l = describe("ktdmd");
    KCHECK(l != NULL);
    KCHECK_EQ(l->info.table, DISK_TABLE_NONE);
    kfree(l);
    drop_disk(disk);
}

KTEST(diskman_runs_one_job_at_a_time_and_cancels_checks)
{
    struct block_device *disk = make_disk("ktdme", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(gpt_with_partition("ktdme", MIB, 400 * MIB, true), 0);
    struct cred root = CRED_ROOT;
    uint64_t id, other;
    char reply[160];

    /* A format runs; a second job meanwhile is refused. */
    struct disk_request r = request(DISK_OP_FORMAT, "ktdme");
    r.number = 1;
    KCHECK_EQ(diskman_start(&r, &root, &id, reply, sizeof reply), 0);
    KCHECK_EQ(diskman_start(&r, &root, &other, reply, sizeof reply), -EBUSY);
    KCHECK(reply[0] != '\0');
    /* A format can't be cancelled half-way. */
    int cancel = diskman_cancel(id, &root);
    KCHECK(cancel == -EBUSY || cancel == 0 || cancel == -ENOENT);
    struct disk_job job;
    KCHECK_EQ(diskman_wait(id, 60000, &job), 0);
    /* (cancel == 0 only if it was still queued: then nothing was done) */
    KCHECK(job.state == DISK_JOB_DONE || (cancel == 0 && job.state == DISK_JOB_CANCELLED));
    KCHECK_EQ(diskman_cancel(id, &root), -ENOENT);       /* over */
    KCHECK_EQ(diskman_job(999999, &job), -ENOENT);

    /* A check may be stopped: it ends cancelled or done, never failed. */
    r = request(DISK_OP_CHECK, "ktdme");
    r.number = 1;
    KCHECK_EQ(diskman_start(&r, &root, &id, reply, sizeof reply), 0);
    for (int i = 0; i < 1000; i++) {
        int err = diskman_cancel(id, &root);
        if (err == 0 || err == -ENOENT)
            break;
        KCHECK_EQ(err, -EBUSY);                         /* not yet cancellable */
    }
    KCHECK_EQ(diskman_wait(id, 60000, &job), 0);
    KCHECK(job.state == DISK_JOB_DONE || job.state == DISK_JOB_CANCELLED);
    KCHECK(job.state == DISK_JOB_DONE ? job.result == 0 : job.result == -ECANCELED);
    drop_disk(disk);
}

/* Start a repair while the storage lock is held (so the worker is held at
 * its first step, already running with its power hold), then the
 * shutdown comes, then the lock goes: the repair meets `stopping` at its
 * first safe point. The job's outcome in *job. */
static int repair_through_a_shutdown(const char *disk, uint32_t number, const char *confirm,
                                     struct disk_job *job)
{
    struct cred root = CRED_ROOT;
    struct disk_request r = request(DISK_OP_CHECK, disk);
    r.number = number;
    r.flags = DISK_REQ_REPAIR;
    strlcpy(r.confirm, confirm, sizeof r.confirm);
    char reply[160];
    uint64_t id = 0;
    storage_lock();
    int err = diskman_start(&r, &root, &id, reply, sizeof reply);
    for (int i = 0; err == 0 && i < 2000; i++) {
        if (diskman_job(id, job) == 0 && job->state == DISK_JOB_RUNNING)
            break;
        thread_sleep_ms(1);
    }
    diskman_shutdown();
    storage_unlock();
    if (err == 0)
        err = diskman_wait(id, 60000, job);
    diskman_test_reopen();
    return err;
}

/*
 * K1212: a repair job running when the computer shuts down stops at a
 * safe point (exFAT: before its first write, VolumeDirty kept; FAT:
 * before its first folder) and says so, instead of running to its end
 * past the WORK phase's budget. Repaired once the shutdown is taken
 * back.
 */
KTEST(diskman_repair_stops_at_a_safe_point_when_the_computer_shuts_down)
{
    /* exFAT on a whole disk, left dirty. */
    struct block_device *disk = ramdisk_create("ktdmr", 32 * MIB);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    struct ktest_exfat_layout geometry;
    KCHECK_EQ(ktest_make_exfat(disk, 12, "KTDMR", &geometry), 0);
    disk->ejected = true;
    KCHECK_EQ(block_register(disk), 0);
    uint8_t sector[512];
    KCHECK_EQ(block_read(disk, 0, 1, sector), 0);
    sector[0x6A] |= 2;                          /* VolumeDirty */
    KCHECK_EQ(block_write(disk, 0, 1, sector), 0);
    KCHECK_EQ(block_sync(disk), 0);
    struct disk_job job;
    memset(&job, 0, sizeof job);
    KCHECK_EQ(repair_through_a_shutdown("ktdmr", 0, "ktdmr", &job), 0);
    KCHECK_EQ(job.state, DISK_JOB_CANCELLED);
    KCHECK_EQ(job.result, -ECANCELED);
    KCHECK(strstr(job.message, "stopped by the shutdown at a safe point") != NULL);
    KCHECK_EQ(block_read(disk, 0, 1, sector), 0);
    KCHECK_EQ(sector[0x6A] & 2, 2);             /* nothing written: still dirty */
    struct disk_request again = request(DISK_OP_CHECK, "ktdmr");
    again.flags = DISK_REQ_REPAIR;
    strlcpy(again.confirm, "ktdmr", sizeof again.confirm);
    RUN_EQ(again, 0);                           /* no shutdown now: repaired */
    KCHECK_EQ(block_read(disk, 0, 1, sector), 0);
    KCHECK_EQ(sector[0x6A] & 2, 0);
    drop_disk(disk);

    /* FAT32 on a partition, unmounted. */
    disk = make_disk("ktdmf", DISK_GIB);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    KCHECK_EQ(gpt_with_partition("ktdmf", MIB, 64 * MIB, true), 0);  /* not mounted */
    memset(&job, 0, sizeof job);
    KCHECK_EQ(repair_through_a_shutdown("ktdmf", 1, "ktdmfp1", &job), 0);
    KCHECK_EQ(job.state, DISK_JOB_CANCELLED);
    KCHECK_EQ(job.result, -ECANCELED);
    KCHECK(strstr(job.message, "stopped by the shutdown at a safe point: what it fixed so far "
                               "is written") != NULL);
    struct disk_request fat = request(DISK_OP_CHECK, "ktdmf");
    fat.number = 1;
    fat.flags = DISK_REQ_REPAIR;
    strlcpy(fat.confirm, "ktdmfp1", sizeof fat.confirm);
    RUN_EQ(fat, 0);
    drop_disk(disk);
}

KTEST(diskman_watcher_describes_disks_and_shows_busy)
{
    struct disk_status before, after;
    diskman_status(&before);
    struct block_device *disk = make_disk("ktdmf", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(diskman_settle(5000), 0);
    diskman_status(&after);
    KCHECK(after.serial != before.serial);
    struct disk_layout *l = kzalloc(sizeof *l);
    KCHECK(l != NULL);
    KCHECK_EQ(diskman_layout("ktdmf", l), 0);
    KCHECK_EQ(l->info.sectors, DISK_GIB);
    KCHECK(!(l->info.flags & DISK_BUSY));
    struct disk_info list[DISK_MAX];
    size_t n = diskman_list(list, DISK_MAX);
    bool seen = false;
    for (size_t i = 0; i < n && i < DISK_MAX; i++)
        seen = seen || strcmp(list[i].name, "ktdmf") == 0;
    KCHECK(seen);

    /* Claimed: shown busy (its last description), not read. */
    KCHECK_EQ(block_claim(disk), 0);
    KCHECK_EQ(block_claim(disk), -EBUSY);
    KCHECK_EQ(diskman_settle(5000), 0);
    KCHECK_EQ(diskman_layout("ktdmf", l), 0);
    KCHECK(l->info.flags & DISK_BUSY);
    KCHECK_EQ(diskman_describe("ktdmf", l), -EBUSY);
    /* ... and nothing else may use it meanwhile. */
    KCHECK_EQ(block_unregister(disk), -EBUSY);
    struct disk_request r = request(DISK_OP_NEW_TABLE, "ktdmf");
    r.table = DISK_TABLE_GPT;
    RUN_EQ(r, -EBUSY);
    block_unclaim(disk);

    /* Gone: gone from the description too. */
    drop_disk(disk);
    KCHECK_EQ(diskman_settle(5000), 0);
    KCHECK_EQ(diskman_layout("ktdmf", l), -ENODEV);
    kfree(l);
}

/* ------------------------------------------------- the Disks program -- */

/* Run `disks --selftest [disk]` as `who`; its exit code (failed checks).
 * As root, with the host disk there, its reference pictures are saved
 * for a person to see too (user/include/golden.h; tests/run-tests.sh). */
static int run_disks_selftest(const char *disk, struct cred who)
{
    const char *argv[5] = { "disks", "--selftest" };
    size_t argc = 2;
    if (who.uid == 0 && vfs_mounted_at("/disk") != NULL) {
        argv[argc++] = "--golden-out";
        argv[argc++] = "/disk/Kovalen Golden";
    }
    if (disk != NULL)
        argv[argc++] = disk;
    struct process *p;
    int err = process_spawn_as("disks", argv, argc, NULL, "/", 0, &who, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

KTEST(disks_program_passes_its_selftest)
{
    /* The app's logic (sizes, the map, which action is allowed and why,
     * what a confirmation says), SYS_DISK's refusals, and as root a whole
     * session through the system call on a scratch RAM disk. */
    struct block_device *disk = make_disk("ktdmz", DISK_GIB);
    KCHECK(disk != NULL);
    KCHECK_EQ(run_disks_selftest("ktdmz", CRED_ROOT), 0);
    /* As an ordinary user: everything to change disks is refused. */
    KCHECK_EQ(run_disks_selftest(NULL, CRED_USER), 0);
    drop_disk(disk);
}

/* ------------------------------------ real SATA disks, checked by the host -- */

/*
 * tests/run-tests.sh attaches two blank SATA disks marked in sector 0
 * ("KOVALEN-DISKMAN-GPT", "KOVALEN-DISKMAN-MBR"). The disk manager gives
 * one a GPT and the other an MBR, through real AHCI writes; after the run
 * the host's own tools judge the result: sgdisk -v (both GPT copies, the
 * CRCs, the protective MBR), sfdisk (the MBR entries), fsck.fat and mtype
 * (the FAT32 volumes and a file written into each).
 */
static struct block_device *marked_disk(const char *magic)
{
    struct block_device *list[16];
    size_t count = block_get_all(list, 16);
    uint8_t *sector = kmalloc(SECTOR_SIZE);
    struct block_device *found = NULL;
    for (size_t i = 0; sector != NULL && i < count && found == NULL; i++) {
        struct block_device *d = list[i];
        if (d->parent == NULL && strncmp(d->name, "sata", 4) == 0 &&
            block_read(d, 0, 1, sector) == 0 && memcmp(sector, magic, strlen(magic)) == 0)
            found = d;
    }
    if (found != NULL)
        block_hold(found);              /* the caller's reference */
    block_put_all(list, count);
    kfree(sector);
    return found;
}

/* Write `text` to `name` in the volume mounted at `dir`. */
static int put_text(const char *dir, const char *name, const char *text)
{
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, "%s/%s", dir, name);
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, text, strlen(text));
    vfs_close(f);
    return n == (long)strlen(text) ? 0 : -EIO;
}

KTEST(diskman_partitions_sata_disks_for_the_host_to_check)
{
    struct block_device *gpt = marked_disk("KOVALEN-DISKMAN-GPT");
    struct block_device *mbr = marked_disk("KOVALEN-DISKMAN-MBR");
    if (gpt == NULL || mbr == NULL) {
        block_put(gpt);
        block_put(mbr);
        kprintf("(no marked SATA disks: skipped) ");
        return;
    }
    char gpt_name[BLOCK_NAME_MAX], mbr_name[BLOCK_NAME_MAX], path[FILE_PATH_MAX];
    strlcpy(gpt_name, gpt->name, sizeof gpt_name);
    strlcpy(mbr_name, mbr->name, sizeof mbr_name);
    block_put(gpt);                     /* by name from here on */
    block_put(mbr);

    /* GPT: p1 200 MiB FAT32 with a file; p2 64 MiB, unformatted, named. */
    struct disk_request r = request(DISK_OP_NEW_TABLE, gpt_name);
    r.table = DISK_TABLE_GPT;
    RUN_EQ(r, -EACCES);                         /* data on it: the name is needed */
    strlcpy(r.confirm, gpt_name, sizeof r.confirm);
    RUN_EQ(r, 0);
    r = request(DISK_OP_CREATE, gpt_name);
    r.start = MIB;
    r.sectors = 200 * MIB;
    r.flags = DISK_REQ_FORMAT | DISK_REQ_MOUNT;
    strlcpy(r.label, "KOVALENGPT", sizeof r.label);
    strlcpy(r.name, "Kovalen data", sizeof r.name);
    RUN_EQ(r, 0);
    strlcpy(path, last.mount, sizeof path);
    KCHECK_EQ(put_text(path, "HELLO.TXT", "written through the Disks manager (GPT)\n"), 0);
    r = request(DISK_OP_CREATE, gpt_name);
    r.start = 201 * MIB;
    r.sectors = 64 * MIB;
    static const uint8_t linux_data[16] = DISK_GUID_LINUX_DATA;
    memcpy(r.type_guid, linux_data, 16);
    strlcpy(r.name, "spare", sizeof r.name);
    RUN_EQ(r, -EBUSY);                          /* p1 is mounted */
    r.flags = DISK_REQ_UNMOUNT_FIRST;
    RUN_EQ(r, 0);
    struct disk_layout *l = describe(gpt_name);
    KCHECK(l != NULL);
    KCHECK_EQ(l->info.bus, DISK_BUS_SATA);
    KCHECK_EQ(l->info.partition_count, 2);
    KCHECK(part_of(l, 2)->flags & DPART_PROTECTED);         /* Linux: protected */
    KCHECK_EQ(check_part(gpt_name, 1, false), 0);

    /* MBR: p1 300 MiB FAT32 with a file, grown to 400 MiB; p2 50 MiB. */
    r = request(DISK_OP_NEW_TABLE, mbr_name);
    r.table = DISK_TABLE_MBR;
    strlcpy(r.confirm, mbr_name, sizeof r.confirm);
    RUN_EQ(r, 0);
    r = request(DISK_OP_CREATE, mbr_name);
    r.start = MIB;
    r.sectors = 300 * MIB;
    r.flags = DISK_REQ_FORMAT | DISK_REQ_MOUNT;
    strlcpy(r.label, "KOVALENMBR", sizeof r.label);
    RUN_EQ(r, 0);
    strlcpy(path, last.mount, sizeof path);
    KCHECK_EQ(put_text(path, "HELLO.TXT", "written through the Disks manager (MBR)\n"), 0);
    r = request(DISK_OP_RESIZE, mbr_name);
    r.number = 1;
    r.sectors = 400 * MIB;
    r.flags = DISK_REQ_UNMOUNT_FIRST;
    RUN_EQ(r, 0);
    r = request(DISK_OP_CREATE, mbr_name);
    r.start = 401 * MIB;
    r.sectors = 50 * MIB;
    RUN_EQ(r, 0);
    KCHECK_EQ(diskman_describe(mbr_name, l), 0);
    KCHECK_EQ(l->info.table, DISK_TABLE_MBR);
    KCHECK_EQ(part_of(l, 1)->sectors, 400 * MIB);
    KCHECK_EQ(part_of(l, 1)->fs_bytes, 400 * MIB * 512);
    KCHECK_EQ(check_part(mbr_name, 1, false), 0);
    kfree(l);
    KCHECK_EQ(vfs_sync_all(), 0);
}

/* ------------------------------------------- unwritten data (G5) -- */

/* A RAM disk whose writes fail while `refuse_writes` is set. */
static bool refuse_writes;
static const struct block_ops *working_ops;
static struct block_ops refusing_ops;

static int refusing_write(struct block_device *dev, uint64_t lba, size_t count,
                          const void *buffer)
{
    if (__atomic_load_n(&refuse_writes, __ATOMIC_ACQUIRE))
        return -EIO;
    return working_ops->write(dev, lba, count, buffer);
}

/*
 * The data a failing disk refused (block.h, WHEN WRITES FAIL), through
 * the disk manager's two jobs: the description shows how much; only root
 * may retry or discard; discard needs the disk's name; a retry while the
 * disk still fails keeps it; one after it recovered writes it and makes
 * the disk writable again; a discard drops it and keeps the disk
 * read-only.
 */
KTEST(diskman_retries_and_discards_unwritten_data)
{
    struct block_device *disk = make_disk("ktdmu", 64 * MIB);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    working_ops = disk->ops;
    refusing_ops = *working_ops;
    refusing_ops.write = refusing_write;
    disk->ops = &refusing_ops;
    uint8_t *s = kmalloc(512);
    KCHECK(s != NULL);
    memset(s, 0x6B, 512);
    __atomic_store_n(&refuse_writes, true, __ATOMIC_RELEASE);
    KCHECK_EQ(block_write(disk, 100, 1, s), 0);
    KCHECK_EQ(block_write(disk, 900, 1, s), 0);
    KCHECK_EQ(block_sync(disk), -EIO);
    KCHECK_EQ(disk->failed_blocks, 2);
    struct disk_layout *l = describe("ktdmu");
    KCHECK(l != NULL);
    if (l != NULL) {
        KCHECK(l->info.flags & DISK_UNWRITTEN);
        KCHECK(l->info.flags & DISK_READ_ONLY);
        KCHECK_EQ(l->info.unwritten_bytes, 2 * 4096);
        KCHECK(strstr(l->info.read_only_reason, "unwritten data is kept") != NULL);
        kfree(l);
    }

    /* Root only; discard needs the typed name. */
    struct cred user = CRED_USER;
    uint64_t id = 0;
    char reply[160];
    struct disk_request r = request(DISK_OP_RETRY_WRITES, "ktdmu");
    KCHECK_EQ(diskman_start(&r, &user, &id, reply, sizeof reply), -EPERM);
    r = request(DISK_OP_DISCARD_WRITES, "ktdmu");
    KCHECK_EQ(diskman_start(&r, &user, &id, reply, sizeof reply), -EPERM);
    struct cred root = CRED_ROOT;
    KCHECK_EQ(diskman_start(&r, &root, &id, reply, sizeof reply), -EINVAL);
    KCHECK(strstr(reply, "name") != NULL);

    /* Still failing: kept, read-only. */
    r = request(DISK_OP_RETRY_WRITES, "ktdmu");
    RUN_EQ(r, -EIO);
    KCHECK_EQ(disk->failed_blocks, 2);
    KCHECK(disk->read_only);
    KCHECK(strstr(last.message, "still") != NULL);

    /* Recovered: written, writable again, on the disk itself. */
    __atomic_store_n(&refuse_writes, false, __ATOMIC_RELEASE);
    RUN_EQ(r, 0);
    KCHECK_EQ(disk->failed_blocks, 0);
    KCHECK(!disk->read_only);
    KCHECK_EQ(disk->read_only_reason[0], '\0');
    memset(s, 0, 512);
    KCHECK_EQ(block_read_device(disk, 900, 1, s), 0);
    KCHECK_EQ(s[0], 0x6B);
    KCHECK_EQ(s[511], 0x6B);
    RUN_EQ(r, 0);                                   /* nothing left: says so */
    KCHECK(strstr(last.message, "no unwritten data") != NULL);

    /* Failing again, then discarded: lost, read-only. */
    __atomic_store_n(&refuse_writes, true, __ATOMIC_RELEASE);
    memset(s, 0x2C, 512);
    KCHECK_EQ(block_write(disk, 2000, 1, s), 0);
    KCHECK_EQ(block_sync(disk), -EIO);
    KCHECK_EQ(disk->failed_blocks, 1);
    r = request(DISK_OP_DISCARD_WRITES, "ktdmu");
    strlcpy(r.confirm, "ktdmu", sizeof r.confirm);
    RUN_EQ(r, 0);
    KCHECK_EQ(disk->failed_blocks, 0);
    KCHECK_EQ(disk->lost_writes, 1);
    KCHECK(disk->read_only);
    KCHECK(strstr(last.message, "lost") != NULL);
    l = describe("ktdmu");
    KCHECK(l != NULL);
    if (l != NULL) {
        KCHECK(!(l->info.flags & DISK_UNWRITTEN));
        KCHECK(strstr(l->info.read_only_reason, "was lost") != NULL);
        kfree(l);
    }

    /* Put it back as it was, to drop it. */
    __atomic_store_n(&refuse_writes, false, __ATOMIC_RELEASE);
    disk->ops = working_ops;
    disk->read_only = false;
    disk->write_failed = false;
    disk->write_failed_ro = false;
    disk->lost_writes = 0;
    disk->read_only_reason[0] = '\0';
    kfree(s);
    drop_disk(disk);
}
