/*
 * diskk_test.c - the disk service, diskk (docs/SERVICES.md section 15):
 * its self-test, who may be the service, rules followed from a plug-in to
 * an eject and a mount by hand, and what happens while it is away. The
 * tests run before process 1, so they start diskk themselves
 * (KTEST_WITH_DISKK). The kernel has mounted every volume there is before
 * (its fallback mode), and one a test unmounted is marked to stay so, so
 * diskk finds nothing else to mount. Since audit 16 a volume's rule can't
 * mount it past [all] mount = "never" (a serial is forgeable, docs/
 * SERVICES.md section 15), so these rules leave [all] as it comes.
 */
#include "test/ktest.h"
#include "fs/diskservice.h"
#include "fs/storage.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "block/block.h"
#include "drivers/timer.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "abi/volume.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define SECTORS     (40u * 2048)                    /* 40 MiB */
#define RULES_DIR   "/home/root/Settings"
#define RULES_FILE  RULES_DIR "/disks.conf"

static int run(const char *const *argv, size_t argc, unsigned flags)
{
    struct process *p;
    int err = process_spawn_flags(argv[0], argv, argc, NULL, "/", flags, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

#define WAIT_UNTIL(condition, ms) ({                                         \
    uint64_t wait_end_ = timer_uptime_ms() + (ms);                           \
    while (!(condition) && timer_uptime_ms() < wait_end_)                    \
        thread_sleep_ms(10);                                                 \
    (condition);                                                             \
})

static int write_rules(const char *text)
{
    vfs_mkdir(RULES_DIR);
    struct vfs_file *f;
    int err = vfs_open(RULES_FILE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, text, strlen(text));
    vfs_close(f);
    return n == (long)strlen(text) ? 0 : -EIO;
}

/* A FAT32 RAM disk named like a USB stick, with a known serial number;
 * registered (so the disk service would see it), not mounted. With a
 * USB serial (not NULL), it has a USB identity (vendor 0x4B54, product
 * 0x1436: K1436), set before it is registered as a driver does. */
static struct block_device *stick_as(const char *name, uint32_t serial, const char *usb_serial,
                                     bool ejected)
{
    struct block_device *disk = ramdisk_create(name, SECTORS);
    if (disk == NULL)
        return NULL;
    if (usb_serial != NULL) {
        disk->identity.usb = true;
        disk->identity.usb_vendor = 0x4B54;
        disk->identity.usb_product = 0x1436;
        for (size_t i = 0; usb_serial[i] != '\0'; i++)
            disk->identity.serial[2 * i] = (uint8_t)usb_serial[i];
        disk->identity.serial_length = (uint32_t)(2 * strlen(usb_serial));
    }
    disk->ejected = ejected;            /* diskk leaves an ejected one alone */
    if (block_register(disk) < 0 || fat_format(disk, "KTDISKK") < 0) {
        block_unregister(disk);
        ramdisk_destroy(disk);
        return NULL;
    }
    uint8_t boot[512];
    if (block_read(disk, 0, 1, boot) == 0) {
        boot[0x42] = 0x29;
        memcpy(boot + 0x43, &serial, 4);
        block_write(disk, 0, 1, boot);
        block_sync(disk);
    }
    return disk;
}

static struct block_device *stick(const char *name, uint32_t serial)
{
    return stick_as(name, serial, NULL, false);
}

static int unplug(struct block_device *disk)
{
    int err = storage_forget(disk);
    ramdisk_destroy(disk);
    return err;
}

static bool mounted_at(struct block_device *disk, const char *where)
{
    char path[FILE_PATH_MAX];
    return storage_mount_point(disk, path) == 0 && strcmp(path, where) == 0;
}

KTEST(diskk_passes_its_selftest)
{
    const char *selftest[] = { "diskk", "--selftest" };
    KCHECK_EQ(run(selftest, 2, 0), 0);
    const char *bad[] = { "diskk", "--no-such-option" };
    KCHECK_EQ(run(bad, 2, 0), 2);
}

KTEST_WITH_DISKK(only_the_process_started_as_the_disk_service_may_attach)
{
    const char *plain[] = { "diskk" };
    KCHECK_EQ(run(plain, 1, 0), 2);                     /* by hand: -EPERM */
    KCHECK(disk_service_attached());
    KCHECK_EQ(run(plain, 1, SPAWN_DISK_SERVICE), 3);    /* a second: -EBUSY */
    KCHECK(disk_service_attached());
    /* Only /bin/diskk may be started as the disk service. */
    const char *other[] = { "hello" };
    KCHECK_EQ(run(other, 1, SPAWN_DISK_SERVICE), -EPERM);
}

KTEST(diskk_follows_its_rules_from_plug_in_to_eject)
{
    KCHECK_EQ(write_rules("[volume-4B54-0001]\nname = \"kt backup\"\nplace = \"/ktbackup\"\n"
                          "access = \"read-only\"\n"), 0);
    struct block_device *disk = stick("usbktdk", 0x4B540001);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    KCHECK_EQ(disk_service_test_begin(), 0);

    /* Seen at once: mounted at its rule's folder, read-only. */
    KCHECK(WAIT_UNTIL(mounted_at(disk, "/ktbackup"), 3000));
    KCHECK(disk->read_only);
    KCHECK(strstr(disk->read_only_reason, "rule") != NULL);
    struct file_info info;
    KCHECK_EQ(vfs_stat("/ktbackup", &info), 0);
    KCHECK_EQ(info.uid, UID_ROOT);                      /* the kernel made it */

    /* Ejected: diskk leaves it so. */
    KCHECK_EQ(storage_eject("/ktbackup", true), 0);
    thread_sleep_ms(300);
    char where[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount_point(disk, where), -ENOENT);
    KCHECK_EQ(vfs_stat("/ktbackup", &info), -ENOENT);   /* its folder is gone too */

    /* Mounted by a person: back at its folder, still read-only. */
    KCHECK_EQ(storage_mount_named("usbktdk", true, where), 0);
    KCHECK_EQ(strcmp(where, "/ktbackup"), 0);
    KCHECK(disk->read_only);
    KCHECK_EQ(storage_unmount("/ktbackup"), 0);

    disk_service_test_end();
    KCHECK_EQ(unplug(disk), 0);
    vfs_unlink(RULES_FILE);
}

KTEST(plugged_volumes_wait_while_diskk_is_away)
{
    KCHECK_EQ(write_rules("[volume-4B54-0002]\nplace = \"/ktwait\"\n"), 0);
    KCHECK_EQ(disk_service_test_begin(), 0);
    disk_service_test_kill();                           /* service mode, nobody there */
    KCHECK(!disk_service_attached());

    struct block_device *disk = stick("usbktwt", 0x4B540002);
    KCHECK(disk != NULL);
    if (disk == NULL) {
        disk_service_test_end();
        return;
    }
    storage_hotplug();
    thread_sleep_ms(300);
    char where[FILE_PATH_MAX];
    KCHECK_EQ(storage_mount_point(disk, where), -ENOENT);   /* waits */

    /* Back: it mounts what waited. */
    KCHECK_EQ(disk_service_test_begin(), 0);
    KCHECK(WAIT_UNTIL(mounted_at(disk, "/ktwait"), 3000));
    KCHECK(!disk->read_only);
    KCHECK_EQ(storage_unmount("/ktwait"), 0);

    disk_service_test_end();
    KCHECK_EQ(unplug(disk), 0);
    vfs_unlink(RULES_FILE);
}

KTEST(the_kernel_refuses_what_a_disk_service_must_not_mount)
{
    struct block_device *disk = stick("usbktrf", 0x4B540003);
    KCHECK(disk != NULL);
    if (disk == NULL)
        return;
    char path[FILE_PATH_MAX];
    /* Another stick under the same name: a new plug number. */
    KCHECK_EQ(storage_mount_service("usbktrf", disk->plug + 1, "", false, path), -ESTALE);
    /* A folder that is there already. */
    KCHECK_EQ(vfs_mkdir("/ktthere"), 0);
    KCHECK_EQ(storage_mount_service("usbktrf", disk->plug, "/ktthere", false, path), -EEXIST);
    vfs_rmdir("/ktthere");
    /* System folders and the kernel's own names. */
    KCHECK_EQ(storage_mount_service("usbktrf", disk->plug, "/home", false, path), -EINVAL);
    KCHECK_EQ(storage_mount_service("usbktrf", disk->plug, "/disk", false, path), -EINVAL);
    KCHECK_EQ(storage_mount_service("usbktrf", disk->plug, "/a/b", false, path), -EINVAL);
    /* Mounted: once. */
    KCHECK_EQ(storage_mount_service("usbktrf", disk->plug, "", false, path), 0);
    KCHECK_EQ(storage_mount_service("usbktrf", disk->plug, "", false, path), -EBUSY);
    /* Ejected: only a person mounts it again. */
    KCHECK_EQ(storage_eject(path, true), 0);
    KCHECK_EQ(storage_mount_service("usbktrf", disk->plug, "", false, path), -EACCES);
    KCHECK(!disk->read_only);
    KCHECK_EQ(unplug(disk), 0);
}

/*
 * K1436: a rule bound to a disk's whole identity (USB vendor, product and
 * serial string) that says mount = "auto" and access = "normal" admits
 * that disk past [all] mount = "never" and access = "read-only" (what it
 * leaves out would be [all]'s: review of K1430, L2; diskk --selftest) -
 * and only that disk: a stick with the same volume
 * serial but another USB serial, or none, waits as [all] says.
 */
KTEST(diskk_admits_only_the_disk_a_rule_names_by_identity)
{
    KCHECK_EQ(write_rules("[all]\nmount = \"never\"\naccess = \"read-only\"\n"
                          "[volume-4B54-0005]\nplace = \"/ktmine\"\nmount = \"auto\"\n"
                          "access = \"normal\"\nusb_vendor = \"4b54\"\n"
                          "usb_product = \"1436\"\nusb_serial = \"KT1436MINE\"\n"), 0);
    struct block_device *mine = stick_as("usbktid1", 0x4B540005, "KT1436MINE", false);
    struct block_device *copy = stick_as("usbktid2", 0x4B540005, "KT1436COPY", false);
    struct block_device *none = stick_as("usbktid3", 0x4B540005, NULL, false);
    bool made = mine != NULL && copy != NULL && none != NULL;
    /* Judged first, checked after the clean-up: a failed check returns,
     * and these sticks and the service must not outlive the test. */
    bool started = false, mounted = false, writable = false, copy_waits = false,
         none_waits = false;
    if (made) {
        started = disk_service_test_begin() == 0;
        mounted = WAIT_UNTIL(mounted_at(mine, "/ktmine"), 3000);
        writable = mounted && !mine->read_only;         /* writable past [all] */
        thread_sleep_ms(300);                           /* the others had their look */
        char where[FILE_PATH_MAX];
        copy_waits = storage_mount_point(copy, where) == -ENOENT;
        none_waits = storage_mount_point(none, where) == -ENOENT;
        if (mounted)
            storage_unmount("/ktmine");
        disk_service_test_end();
    }
    int unplugged = 0;
    if (mine != NULL)
        unplugged |= unplug(mine);
    if (copy != NULL)
        unplugged |= unplug(copy);
    if (none != NULL)
        unplugged |= unplug(none);
    vfs_unlink(RULES_FILE);
    KCHECK(made);
    KCHECK(started);
    KCHECK(mounted);
    KCHECK(writable);
    KCHECK(copy_waits);
    KCHECK(none_waits);
    KCHECK_EQ(unplugged, 0);
}

/*
 * K1434: more volumes than the old caps - 32 in VOLUME_LIST and diskk's
 * list, 64 block devices in the kernel's walk (storage_list) - and the
 * last one is still looked at. The others are marked ejected, so diskk
 * leaves them (and the 32 mount slots) alone.
 */
#define MANY_STICKS 70
KTEST(diskk_looks_at_volumes_past_the_old_list_caps)
{
    KCHECK_EQ(write_rules("[volume-4B54-0070]\nplace = \"/ktmany\"\n"), 0);
    static struct block_device *sticks[MANY_STICKS];
    size_t made = 0;
    for (; made < MANY_STICKS; made++) {
        char name[16];
        ksnprintf(name, sizeof name, "usbktm%zu", made);
        bool last = made == MANY_STICKS - 1;
        sticks[made] = stick_as(name, last ? 0x4B540070 : 0x4B541000 + (uint32_t)made, NULL,
                                !last);
        if (sticks[made] == NULL)
            break;
    }
    /* Judged first, checked after the clean-up (see above). */
    size_t total = storage_list(NULL, 0);
    bool started = false, mounted = false;
    if (made == MANY_STICKS) {
        started = disk_service_test_begin() == 0;
        mounted = WAIT_UNTIL(mounted_at(sticks[MANY_STICKS - 1], "/ktmany"), 5000);
        if (mounted)
            storage_unmount("/ktmany");
        disk_service_test_end();
    }
    int unplugged = 0;
    for (size_t i = 0; i < made; i++)
        unplugged |= unplug(sticks[i]);
    vfs_unlink(RULES_FILE);
    KCHECK_EQ(made, (size_t)MANY_STICKS);
    KCHECK(total >= MANY_STICKS);
    KCHECK(started);
    KCHECK(mounted);
    KCHECK_EQ(unplugged, 0);
}
