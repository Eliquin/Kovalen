/*
 * system_disk_test.c - /disk is only ever the disk Kovalen started from
 * (fs/storage.c, "THE SYSTEM DISK"; K1410).
 *
 * The bug: a second USB stick that enumerated before the boot stick had
 * its FAT32 volume mounted at /disk - the system disk's place, where the
 * security store, the accounts, /config and /home go - because /disk was
 * "the first free name" and the system disk "the first writable FAT32
 * volume". Here, on RAM disks made to look like USB sticks, with the run's
 * own system disk moved aside so that /disk is free as at a real boot:
 *   - a stick registered FIRST, mounted by the automatic path, gets /diskN
 *   - mounted at /disk by hand, it is refused
 *   - storage_mount_system_disk passes it over and takes the FAT32
 *     partition after the boot partitions of the stick whose GPT GUID the
 *     bootloader named
 *   - the homes never choose the first stick, even at a /diskN folder
 *   - a twin of the boot stick makes neither the system disk; a boot from
 *     a CD/DVD allows only disks inside the computer; a boot from the
 *     network, or one the bootloader didn't describe, allows none.
 */
#include "test/ktest.h"
#include "fs/storage.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "block/block.h"
#include "block/bootdisk.h"
#include "block/ptable.h"
#include "session/homes.h"
#include "proc/cred.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "mm/kheap.h"
#include "abi/disk.h"

/* bootdisk_test.c: a stick written from Kovalen's ISO (image of `image`
 * sectors, xorriso's GPT whose disk GUID goes to `guid`). */
int bootdisk_test_write_iso_stick(struct block_device *disk, uint64_t image, uint8_t guid[16]);

#define IMAGE    8192u                          /* the ISO: 4 MiB            */
#define FAT_SIZE (40u * 2048)                   /* 40 MiB: enough for FAT32  */
#define STICK    (IMAGE + PT_ALIGN + FAT_SIZE + PT_ALIGN)

static struct block_device *usb_ramdisk(const char *name, uint64_t sectors)
{
    struct block_device *d = ramdisk_create(name, sectors);
    if (d == NULL)
        return NULL;
    d->bus = BLOCK_BUS_USB;             /* (as msc.c, started with usbdisk=rw) */
    if (block_register(d) < 0) {
        ramdisk_destroy(d);
        return NULL;
    }
    return d;
}

static void drop(struct block_device *d)
{
    if (d == NULL)
        return;
    block_remove_partitions(d);
    block_unregister(d);
    ramdisk_destroy(d);
}

/* The boot stick: the ISO image, then one FAT32 partition after it (what
 * a stick started with usbdisk=rw may get). Its partition 4 is returned,
 * with a reference. */
static struct block_device *boot_stick(const char *name, uint8_t guid[16],
                                       struct block_device **disk_out)
{
    struct block_device *disk = usb_ramdisk(name, STICK);
    *disk_out = disk;
    if (disk == NULL || bootdisk_test_write_iso_stick(disk, IMAGE, guid) < 0)
        return NULL;
    struct ptable *t = kzalloc(sizeof *t);
    if (t == NULL)
        return NULL;
    static const uint8_t basic[16] = DISK_GUID_BASIC_DATA;
    uint32_t n = 0;
    char what[200];
    int err = ptable_read(disk, t);
    if (err == 0)
        err = ptable_add(t, IMAGE + PT_ALIGN, FAT_SIZE, 0, basic, "SYS", &n);
    if (err == 0)
        err = ptable_write(disk, t, what, sizeof what);
    ptable_free(t);
    kfree(t);
    if (err < 0)
        return NULL;
    if (block_scan_partitions(disk) < 4 || disk->boot_end == 0)
        return NULL;
    char part[40];
    ksnprintf(part, sizeof part, "%sp4", name);
    struct block_device *p = block_get(part);
    if (p != NULL && fat_format(p, "BOOTSYS") < 0) {
        block_put(p);
        return NULL;
    }
    return p;
}

static bool mounted_at(const char *path, const struct block_device *dev)
{
    struct filesystem *fs = vfs_mounted_at(path);
    return fs != NULL && fs->device == dev;
}

/* What the test changed, put back after it whether it passed or failed
 * (ktest_at_end): a failed check returns at once. */
static struct {
    bool was_on_disk;
    struct block_device *host;          /* the run's system disk (held)  */
    struct block_device *first, *disk, *sys, *twin_disk, *twin;
} st;

static void unmount_dev(struct block_device *dev)
{
    char path[FILE_PATH_MAX];
    if (dev != NULL && storage_mount_point(dev, path) == 0)
        storage_unmount(path);
}

static void put_back(void *arg)
{
    (void)arg;
    bootdisk_pretend(NULL);
    homes_test_only_disk(NULL);
    struct cred saved = cred_begin_system_work();
    unmount_dev(st.first);
    unmount_dev(st.sys);
    unmount_dev(st.twin);
    if (st.sys != NULL)
        block_put(st.sys);
    if (st.twin != NULL)
        block_put(st.twin);
    drop(st.first);
    drop(st.disk);
    drop(st.twin_disk);
    if (st.host != NULL) {
        if (vfs_mounted_at(SYSTEM_DISK_PATH) == NULL)
            storage_mount(st.host, SYSTEM_DISK_PATH, NULL);
        block_put(st.host);
    }
    cred_end_system_work(saved);
    homes_test_choose();
    memset(&st, 0, sizeof st);
}

KTEST(a_stick_that_comes_first_never_takes_the_system_disks_place)
{
    memset(&st, 0, sizeof st);
    /* The run's own system disk moves aside: /home into memory, /disk
     * unmounted - put back at the end, pass or fail. */
    char where[FILE_PATH_MAX];
    st.was_on_disk = homes_where(where, sizeof where);
    if (st.was_on_disk)
        KCHECK_EQ(homes_to_memory(), 0);
    struct filesystem *host_fs = vfs_mounted_at(SYSTEM_DISK_PATH);
    st.host = host_fs != NULL && host_fs->device != NULL ? block_get(host_fs->device->name)
                                                          : NULL;
    if (!ktest_at_end(put_back, NULL)) {
        put_back(NULL);
        KSKIP("no room to register the clean-up");
    }
    struct cred saved = cred_begin_system_work();
    int moved = host_fs != NULL ? storage_unmount(SYSTEM_DISK_PATH) : 0;
    cred_end_system_work(saved);
    if (moved < 0)
        KSKIP("the run's system disk can't be unmounted here (%d)", moved);
    KCHECK(vfs_mounted_at(SYSTEM_DISK_PATH) == NULL);
    struct block_device *host = st.host;

    /* The second stick first (it enumerates before the boot stick). */
    st.first = usb_ramdisk("ktsdfirst", FAT_SIZE);
    struct block_device *first = st.first;
    KCHECK(first != NULL);
    KCHECK_EQ(fat_format(first, "SECOND"), 0);
    uint8_t guid[16];
    static struct bootdisk_media m, cd = { .media_type = 1 }, net = { .media_type = 2 }, none;
    for (int i = 0; i < 16; i++)
        m.gpt_disk_uuid[i] = (uint8_t)(0x40 + i);      /* (what write_iso_stick uses) */
    bootdisk_pretend(&m);
    KCHECK_EQ(bootdisk_origin(), BOOTDISK_FROM_DISK);
    st.sys = boot_stick("ktsdboot", guid, &st.disk);
    struct block_device *sys = st.sys;
    KCHECK(sys != NULL);
    KCHECK(memcmp(guid, m.gpt_disk_uuid, 16) == 0);

    const char *why = NULL;
    KCHECK(!storage_system_disk_allowed(first, &why));
    KCHECK(why != NULL && strstr(why, "not on the disk Kovalen started from") != NULL);
    KCHECK(storage_system_disk_allowed(sys, NULL));
    KCHECK(host == NULL || !storage_system_disk_allowed(host, NULL));

    /* The automatic path: /diskN, though /disk is free. */
    char path[FILE_PATH_MAX] = "";
    saved = cred_begin_system_work();
    int err = storage_mount(first, NULL, path);
    cred_end_system_work(saved);
    KCHECK_EQ(err, 0);
    KCHECK(strcmp(path, SYSTEM_DISK_PATH) != 0);
    KCHECK(strncmp(path, "/disk", 5) == 0 && path[5] >= '1' && path[5] <= '9');
    /* The homes never choose it, at /diskN either. */
    homes_test_only_disk(path);
    homes_test_choose();
    homes_test_only_disk(NULL);
    KCHECK(!homes_where(where, sizeof where));
    saved = cred_begin_system_work();
    int unmounted = storage_unmount(path);
    /* By hand at /disk: refused. */
    err = storage_mount(first, SYSTEM_DISK_PATH, NULL);
    cred_end_system_work(saved);
    KCHECK_EQ(unmounted, 0);
    KCHECK_EQ(err, -EPERM);
    KCHECK(vfs_mounted_at(SYSTEM_DISK_PATH) == NULL);
    first->ejected = false;             /* (as freshly plugged in) */

    /* The boot: the boot stick's FAT32 at /disk, the first stick not at
     * all (the disk service gives it /diskN later). */
    storage_mount_system_disk();
    KCHECK(mounted_at(SYSTEM_DISK_PATH, sys));
    KCHECK_EQ(storage_mount_point(first, path), -ENOENT);
    saved = cred_begin_system_work();
    unmounted = storage_unmount(SYSTEM_DISK_PATH);
    cred_end_system_work(saved);
    KCHECK_EQ(unmounted, 0);
    sys->ejected = false;

    /* A twin of the boot stick: neither is the system disk. */
    uint8_t same[16];
    st.twin = boot_stick("ktsdtwin", same, &st.twin_disk);
    KCHECK(st.twin != NULL);
    KCHECK(!storage_system_disk_allowed(sys, &why));
    KCHECK(why != NULL && strstr(why, "another disk looks like") != NULL);
    KCHECK(!storage_system_disk_allowed(st.twin, NULL));
    storage_mount_system_disk();
    KCHECK(vfs_mounted_at(SYSTEM_DISK_PATH) == NULL);
    block_put(st.twin);
    st.twin = NULL;
    drop(st.twin_disk);
    st.twin_disk = NULL;
    KCHECK(storage_system_disk_allowed(sys, NULL));         /* the twin gone */

    /* Started from a CD/DVD: a disk inside the computer, never a stick. */
    bootdisk_pretend(&cd);
    KCHECK_EQ(bootdisk_origin(), BOOTDISK_FROM_OPTICAL);
    KCHECK(!storage_system_disk_allowed(first, NULL));
    KCHECK(!storage_system_disk_allowed(sys, NULL));
    KCHECK(host == NULL || host->bus != BLOCK_BUS_SATA || storage_system_disk_allowed(host, NULL));
    /* From the network, or not said: none - nothing at /disk. */
    bootdisk_pretend(&net);
    KCHECK_EQ(bootdisk_origin(), BOOTDISK_FROM_NETWORK);
    KCHECK(!storage_system_disk_allowed(sys, NULL));
    KCHECK(host == NULL || !storage_system_disk_allowed(host, NULL));
    bootdisk_pretend(&none);
    KCHECK_EQ(bootdisk_origin(), BOOTDISK_FROM_UNKNOWN);
    KCHECK(!storage_system_disk_allowed(sys, &why));
    KCHECK(why != NULL && strstr(why, "did not say") != NULL);
    KCHECK(host == NULL || !storage_system_disk_allowed(host, NULL));
    storage_mount_system_disk();
    KCHECK(vfs_mounted_at(SYSTEM_DISK_PATH) == NULL);
    bootdisk_pretend(NULL);

    /* put_back, after the test: the run's system disk at /disk again and
     * the homes back on it - checked here, by doing it now. */
    ktest_at_end_cancel(put_back, NULL);
    bool was = st.was_on_disk;
    put_back(NULL);
    KCHECK(vfs_mounted_at(SYSTEM_DISK_PATH) != NULL || host == NULL);
    if (was)
        KCHECK(homes_where(where, sizeof where));
}
