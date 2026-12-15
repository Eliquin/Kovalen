/*
 * bitlocker_test.c - a BitLocker volume (Windows' encryption) is told
 * apart from an unknown one: `disks` and `mount` say it is
 * BitLocker-protected, and nothing tries to mount or write it.
 */
#include "test/ktest.h"
#include "fs/storage.h"
#include "fs/vfs.h"
#include "fs/diskman.h"
#include "block/block.h"
#include "shell/files.h"
#include "mm/kheap.h"
#include "lib/string.h"

KTEST(storage_says_a_bitlocker_volume_is_bitlocker_protected)
{
    struct block_device *dev = ramdisk_create("ktbl1", 2048);
    KCHECK(dev != NULL);
    if (dev == NULL)
        return;
    uint8_t *boot = kzalloc(512);
    KCHECK(boot != NULL);
    if (boot == NULL) {
        ramdisk_destroy(dev);
        return;
    }
    /* A BitLocker boot sector: the jump, "-FVE-FS-", the 55 AA end. */
    boot[0] = 0xEB; boot[1] = 0x58; boot[2] = 0x90;
    memcpy(boot + 3, "-FVE-FS-", 8);
    boot[510] = 0x55; boot[511] = 0xAA;
    KCHECK_EQ(block_write(dev, 0, 1, boot), 0);
    KCHECK(block_register(dev) == 0);
    KCHECK(storage_is_bitlocker(dev));
    KCHECK(storage_is_bitlocker_named("ktbl1"));
    KCHECK(!storage_is_bitlocker_named("nosuchdisk"));
    char where[FILE_PATH_MAX];
    KCHECK(storage_mount_point(dev, where) < 0);            /* not mounted by itself */
    cmd_mount("ktbl1");                                      /* says why, mounts nothing */
    KCHECK(storage_mount_point(dev, where) < 0);
    cmd_disks("");
    /* The first sector is as it was: nothing wrote to it. */
    uint8_t *after = kmalloc(512);
    KCHECK(after != NULL && block_read(dev, 0, 1, after) == 0 && memcmp(after, boot, 512) == 0);
    kfree(after);

    /* An NTFS sector is not BitLocker. */
    memcpy(boot + 3, "NTFS    ", 8);
    block_write(dev, 0, 1, boot);
    KCHECK(!storage_is_bitlocker(dev));
    kfree(boot);
    KCHECK_EQ(block_unregister(dev), 0);
    ramdisk_destroy(dev);
    /* The disk watcher describes the disk's going on its own thread: let
     * it finish here, or the memory it gives back lands in whatever test
     * comes next (a leak test saw one heap block too few). */
    diskman_settle(2000);
}
