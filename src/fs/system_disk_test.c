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
 *   - storage_mount_system_disk passes it over, and the boot stick that
 *     comes after it (late, as on the Legion) takes /disk by its automatic
 *     mount; the homes go onto it
 *   - the homes never choose the first stick, even at a /diskN folder
 *   - a twin of the boot stick, even a late one, ends the system disk for
 *     the rest of the boot; a stick swapped in for the real one is refused
 *     (the pin), the real one put back is taken again; a boot from
 *     a CD/DVD allows only disks inside the computer; a boot from the
 *     network, or one the bootloader didn't describe, allows none.
 *   - each refusal is kept for the boot (K1412 L4), as the login screen's
 *     LOGIN_FLAG_DISK_* bits say it when the accounts are in memory.
 */
#include "test/ktest.h"
#include "fs/storage.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "block/block.h"
#include "block/bootdisk.h"
#include "block/ptable.h"
#include "session/homes.h"
#include "session/session.h"
#include "abi/syscall.h"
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

/* A stick that already holds the ISO image when it is plugged in (the
 * real case): written before block_register, then registered - not
 * scanned. Whether the boot id is seen at once (bootdisk_premark) is what
 * the caller checks. */
static struct block_device *prewritten_stick(const char *name)
{
    struct block_device *d = ramdisk_create(name, STICK);
    if (d == NULL)
        return NULL;
    d->bus = BLOCK_BUS_USB;
    uint8_t guid[16];
    if (bootdisk_test_write_iso_stick(d, IMAGE, guid) < 0 || block_register(d) < 0) {
        ramdisk_destroy(d);
        return NULL;
    }
    return d;
}

/* The partition `name`p`n` (a reference), or NULL. */
static struct block_device *part_of(const char *name, int n)
{
    char part[40];
    ksnprintf(part, sizeof part, "%sp%d", name, n);
    return block_get(part);
}

/* What the test changed, put back after it whether it passed or failed
 * (ktest_at_end): a failed check returns at once. */
static struct {
    bool was_on_disk, identity_aside;
    struct block_device *host;          /* the run's system disk (held)  */
    struct block_device *first, *disk, *sys, *twin_disk, *twin, *swap_disk, *swap;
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
    homes_to_memory();
    struct cred saved = cred_begin_system_work();
    unmount_dev(st.first);
    unmount_dev(st.sys);
    unmount_dev(st.twin);
    unmount_dev(st.swap);
    if (st.sys != NULL)
        block_put(st.sys);
    if (st.twin != NULL)
        block_put(st.twin);
    if (st.swap != NULL)
        block_put(st.swap);
    drop(st.first);
    drop(st.disk);
    drop(st.twin_disk);
    drop(st.swap_disk);
    if (st.identity_aside)
        storage_test_identity(false);   /* the run's pin and twin mark back */
    if (st.host != NULL) {
        if (vfs_mounted_at(SYSTEM_DISK_PATH) == NULL)
            storage_mount(st.host, SYSTEM_DISK_PATH, NULL);
        block_put(st.host);
    }
    cred_end_system_work(saved);
    homes_test_choose();
    memset(&st, 0, sizeof st);
}

/* Move the run's own system disk aside (/home into memory, /disk
 * unmounted, its pin put aside), with put_back registered. False: skip. */
static bool move_host_aside(char *why, size_t size)
{
    memset(&st, 0, sizeof st);
    char where[FILE_PATH_MAX];
    st.was_on_disk = homes_where(where, sizeof where);
    if (st.was_on_disk && homes_to_memory() < 0) {
        ksnprintf(why, size, "/home can't leave the run's system disk");
        return false;
    }
    struct filesystem *host_fs = vfs_mounted_at(SYSTEM_DISK_PATH);
    st.host = host_fs != NULL && host_fs->device != NULL ? block_get(host_fs->device->name)
                                                          : NULL;
    if (!ktest_at_end(put_back, NULL)) {
        put_back(NULL);
        ksnprintf(why, size, "no room to register the clean-up");
        return false;
    }
    struct cred saved = cred_begin_system_work();
    int moved = host_fs != NULL ? storage_unmount(SYSTEM_DISK_PATH) : 0;
    cred_end_system_work(saved);
    if (moved < 0) {
        ksnprintf(why, size, "the run's system disk can't be unmounted here (%d)", moved);
        return false;
    }
    storage_test_identity(true);
    st.identity_aside = true;
    return true;
}

static int mount_auto(struct block_device *dev, char *path)
{
    struct cred saved = cred_begin_system_work();
    int err = storage_mount(dev, NULL, path);
    cred_end_system_work(saved);
    return err;
}

static int unmount_path(const char *path)
{
    struct cred saved = cred_begin_system_work();
    int err = storage_unmount(path);
    cred_end_system_work(saved);
    return err;
}

KTEST(a_stick_that_comes_first_never_takes_the_system_disks_place)
{
    char skip[120];
    if (!move_host_aside(skip, sizeof skip))
        KSKIP("%s", skip);
    KCHECK(vfs_mounted_at(SYSTEM_DISK_PATH) == NULL);
    struct block_device *host = st.host;
    char where[FILE_PATH_MAX];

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

    const char *why = NULL;
    KCHECK_EQ(storage_system_disk_refusals(), 0u);     /* (put aside with the pin) */
    KCHECK(!storage_system_disk_allowed(first, &why));
    KCHECK(why != NULL && strstr(why, "not on the disk Kovalen started from") != NULL);
    KCHECK(host == NULL || !storage_system_disk_allowed(host, NULL));
    /* K1412 L4: the refusal is kept for the login screen's line. */
    KCHECK_EQ(storage_system_disk_refusals(), STORAGE_REFUSED_ELSEWHERE);
    KCHECK_EQ(session_login_disk_flags(storage_system_disk_refusals()), LOGIN_FLAG_DISK_ELSEWHERE);

    /* The boot's mounting step, the boot stick not there yet: nothing at
     * /disk, the first stick passed over. */
    storage_mount_system_disk();
    KCHECK(vfs_mounted_at(SYSTEM_DISK_PATH) == NULL);
    char path[FILE_PATH_MAX] = "";
    KCHECK_EQ(storage_mount_point(first, path), -ENOENT);

    /* The automatic path: /diskN, though /disk is free. */
    KCHECK_EQ(mount_auto(first, path), 0);
    KCHECK(strcmp(path, SYSTEM_DISK_PATH) != 0);
    KCHECK(strncmp(path, "/disk", 5) == 0 && path[5] >= '1' && path[5] <= '9');
    /* The homes never choose it, at /diskN either. */
    homes_test_only_disk(path);
    homes_test_choose();
    homes_test_only_disk(NULL);
    KCHECK(!homes_where(where, sizeof where));
    KCHECK_EQ(unmount_path(path), 0);
    /* By hand at /disk: refused. */
    struct cred saved = cred_begin_system_work();
    int err = storage_mount(first, SYSTEM_DISK_PATH, NULL);
    cred_end_system_work(saved);
    KCHECK_EQ(err, -EPERM);
    KCHECK(vfs_mounted_at(SYSTEM_DISK_PATH) == NULL);
    first->ejected = false;             /* (as freshly plugged in) */

    /* The boot stick comes late (after the mounting step, as on the
     * Legion): its automatic mount - the disk service's, or the fallback's
     * - takes /disk (review M2), and the homes go onto it. */
    st.sys = boot_stick("ktsdboot", guid, &st.disk);
    struct block_device *sys = st.sys;
    KCHECK(sys != NULL);
    KCHECK(memcmp(guid, m.gpt_disk_uuid, 16) == 0);
    KCHECK(storage_system_disk_allowed(sys, NULL));
    KCHECK_EQ(mount_auto(sys, path), 0);
    KCHECK_STR_EQ(path, SYSTEM_DISK_PATH);
    KCHECK(mounted_at(SYSTEM_DISK_PATH, sys));
    homes_test_only_disk(SYSTEM_DISK_PATH);
    homes_test_choose();
    homes_test_only_disk(NULL);
    KCHECK(homes_where(where, sizeof where));
    KCHECK(strncmp(where, SYSTEM_DISK_PATH "/", 6) == 0);
    /* The first stick, mounted again by itself: still /diskN. */
    KCHECK_EQ(mount_auto(first, path), 0);
    KCHECK(strcmp(path, SYSTEM_DISK_PATH) != 0);
    KCHECK_EQ(unmount_path(path), 0);

    /* A twin turns up while the homes are on the boot stick (review M1):
     * no system disk for the rest of the boot - the homes leave at the
     * next point with nobody logged in, and it stays so when the twin is
     * gone again. */
    /* Seen the moment it is registered, before any partition scan: no
     * window in which it is on the list unmarked. */
    KCHECK(!block_boot_twins_seen());
    st.twin_disk = prewritten_stick("ktsdtwin");
    KCHECK(st.twin_disk != NULL);
    KCHECK(st.twin_disk->boot_end != 0);
    KCHECK(!storage_system_disk_allowed(sys, NULL));
    KCHECK(block_scan_partitions(st.twin_disk) >= 3);
    KCHECK(block_boot_twins_seen());                    /* (said at the scan) */
    st.twin = part_of("ktsdtwin", 3);
    KCHECK(st.twin != NULL);
    KCHECK(!storage_system_disk_allowed(sys, &why));
    KCHECK(why != NULL && strstr(why, "remove the other Kovalen stick") != NULL);
    KCHECK(storage_system_disk_refusals() & STORAGE_REFUSED_TWINS);
    KCHECK(session_login_disk_flags(storage_system_disk_refusals()) & LOGIN_FLAG_DISK_TWINS);
    KCHECK(!(storage_system_disk_refusals() & (STORAGE_REFUSED_UNKNOWN | STORAGE_REFUSED_SWAPPED)));
    KCHECK(!storage_system_disk_allowed(st.twin, NULL));
    homes_test_choose();                /* (as at the next login) */
    KCHECK(!homes_where(where, sizeof where));
    block_put(st.twin);
    st.twin = NULL;
    drop(st.twin_disk);
    st.twin_disk = NULL;
    KCHECK(!storage_system_disk_allowed(sys, NULL));        /* sticky */
    KCHECK_EQ(unmount_path(SYSTEM_DISK_PATH), 0);
    sys->ejected = false;
    storage_mount_system_disk();
    KCHECK(vfs_mounted_at(SYSTEM_DISK_PATH) == NULL);
    KCHECK_EQ(mount_auto(sys, path), 0);
    KCHECK(strcmp(path, SYSTEM_DISK_PATH) != 0);
    KCHECK_EQ(unmount_path(path), 0);
    sys->ejected = false;

    /* Started from a CD/DVD: a disk inside the computer, never a stick. */
    bootdisk_pretend(&cd);
    KCHECK_EQ(bootdisk_origin(), BOOTDISK_FROM_OPTICAL);
    KCHECK(!storage_system_disk_allowed(first, NULL));
    KCHECK(!storage_system_disk_allowed(sys, NULL));
    KCHECK(storage_system_disk_refusals() & STORAGE_REFUSED_OUTSIDE);
    KCHECK(session_login_disk_flags(STORAGE_REFUSED_OUTSIDE) == LOGIN_FLAG_DISK_OUTSIDE);
    /* From the network, or not said: none - nothing at /disk. */
    bootdisk_pretend(&net);
    KCHECK_EQ(bootdisk_origin(), BOOTDISK_FROM_NETWORK);
    KCHECK(!storage_system_disk_allowed(sys, NULL));
    KCHECK(storage_system_disk_refusals() & STORAGE_REFUSED_UNKNOWN);
    KCHECK(session_login_disk_flags(STORAGE_REFUSED_UNKNOWN) == LOGIN_FLAG_DISK_UNKNOWN);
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

/* The real stick pulled and put back is the system disk again; another
 * stick with the same id put in its place is not (THE PIN, review M1). */
KTEST(the_system_disk_pulled_and_put_back_must_be_the_same_stick)
{
    char skip[120];
    if (!move_host_aside(skip, sizeof skip))
        KSKIP("%s", skip);
    static struct bootdisk_media m;
    for (int i = 0; i < 16; i++)
        m.gpt_disk_uuid[i] = (uint8_t)(0x40 + i);
    bootdisk_pretend(&m);
    uint8_t guid[16];
    st.sys = boot_stick("ktsdboot", guid, &st.disk);
    struct block_device *sys = st.sys, *disk = st.disk;
    KCHECK(sys != NULL);
    char path[FILE_PATH_MAX] = "";
    KCHECK_EQ(mount_auto(sys, path), 0);
    KCHECK_STR_EQ(path, SYSTEM_DISK_PATH);              /* pinned now */
    int err = 0;

    /* Pulled: unmounted, gone from the list - the data stays (a RAM disk
     * kept for the "same stick"). */
    KCHECK_EQ(unmount_path(SYSTEM_DISK_PATH), 0);
    block_put(sys);
    st.sys = NULL;
    KCHECK_EQ(block_remove_partitions(disk), 0);
    block_unregister(disk);
    st.disk = NULL;

    /* Another stick with the same id, freshly formatted, put in: not the
     * system disk, though it is the only disk with the id now. */
    uint8_t same[16];
    st.swap = boot_stick("ktsdswap", same, &st.swap_disk);
    KCHECK(st.swap != NULL);
    /* (Formatted elsewhere: its own serial number. Kovalen's formatter
     * takes it from the clock's second and the size, so two RAM disks
     * formatted here in one second would share it.) */
    uint8_t *boot = kmalloc(512);
    KCHECK(boot != NULL);
    err = block_read(st.swap, 0, 1, boot);
    boot[0x43] ^= 0x5A;
    if (err == 0)
        err = block_write(st.swap, 0, 1, boot);
    if (err == 0)
        err = block_write(st.swap, 6, 1, boot);         /* the backup copy */
    if (err == 0)
        err = block_sync(st.swap);
    kfree(boot);
    KCHECK_EQ(err, 0);
    KCHECK(!block_boot_twins_seen());                   /* never both at once */
    const char *why = NULL;
    KCHECK(!(storage_system_disk_refusals() & STORAGE_REFUSED_SWAPPED));
    KCHECK(!storage_system_disk_allowed(st.swap, &why));
    KCHECK(why != NULL && strstr(why, "not the volume this boot took") != NULL);
    KCHECK(storage_system_disk_refusals() & STORAGE_REFUSED_SWAPPED);   /* K1412 L4 */
    KCHECK(session_login_disk_flags(STORAGE_REFUSED_SWAPPED) == LOGIN_FLAG_DISK_SWAPPED);
    KCHECK_EQ(mount_auto(st.swap, path), 0);
    KCHECK(strcmp(path, SYSTEM_DISK_PATH) != 0);
    KCHECK_EQ(unmount_path(path), 0);
    block_put(st.swap);
    st.swap = NULL;
    drop(st.swap_disk);
    st.swap_disk = NULL;

    /* The real one back: /disk again. */
    st.disk = disk;
    KCHECK_EQ(block_register(disk), 0);
    KCHECK(block_scan_partitions(disk) >= 4);
    st.sys = part_of("ktsdboot", 4);
    KCHECK(st.sys != NULL);
    KCHECK(storage_system_disk_allowed(st.sys, NULL));
    KCHECK_EQ(mount_auto(st.sys, path), 0);
    KCHECK_STR_EQ(path, SYSTEM_DISK_PATH);
    bootdisk_pretend(NULL);
}

/* A stick known by its MBR's disk id (not a GPT); and after a CD/DVD boot
 * a stick with the same id is just a stick (review L2). */
#define MBR_ID 0x4B5344A1u

KTEST(the_system_disk_is_found_by_an_mbr_id_too)
{
    char skip[120];
    if (!move_host_aside(skip, sizeof skip))
        KSKIP("%s", skip);
    st.disk = usb_ramdisk("ktsdmbr", STICK);
    KCHECK(st.disk != NULL);
    uint8_t *mbr = kzalloc(512);
    KCHECK(mbr != NULL);
    mbr[440] = MBR_ID & 0xFF;
    mbr[441] = (MBR_ID >> 8) & 0xFF;
    mbr[442] = (MBR_ID >> 16) & 0xFF;
    mbr[443] = MBR_ID >> 24;
    /* 1: the boot partition (64-263); 2: FAT32 after it. */
    uint8_t *e = mbr + 446;
    e[4] = 0x17;
    e[8] = 64;
    e[12] = 200;
    e += 16;
    e[4] = 0x0C;
    e[9] = (uint8_t)(PT_ALIGN >> 8);
    uint32_t size = FAT_SIZE;
    e[12] = size & 0xFF;
    e[13] = (size >> 8) & 0xFF;
    e[14] = (size >> 16) & 0xFF;
    mbr[510] = 0x55;
    mbr[511] = 0xAA;
    int err = block_write(st.disk, 0, 1, mbr);
    kfree(mbr);
    KCHECK_EQ(err, 0);

    static struct bootdisk_media cd = { .media_type = 1, .partition_index = 1,
                                        .mbr_disk_id = MBR_ID };
    bootdisk_pretend(&cd);
    KCHECK_EQ(block_scan_partitions(st.disk), 2);
    KCHECK_EQ(st.disk->boot_end, 0u);                  /* a CD boot: not marked */
    static struct bootdisk_media m = { .partition_index = 1, .mbr_disk_id = MBR_ID };
    bootdisk_pretend(&m);
    KCHECK_EQ(block_scan_partitions(st.disk), 2);
    KCHECK_EQ(st.disk->boot_end, 264u);
    st.sys = part_of("ktsdmbr", 2);
    KCHECK(st.sys != NULL);
    KCHECK_EQ(fat_format(st.sys, "MBRSYS"), 0);
    storage_mount_system_disk();
    KCHECK(mounted_at(SYSTEM_DISK_PATH, st.sys));
    bootdisk_pretend(NULL);
}
