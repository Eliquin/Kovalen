/*
 * storage.c - mounting the disks' filesystems. See storage.h.
 */
#include "fs/logkeep.h"
#include "security/random_seed.h"
#include "security/security.h"
#include "fs/storage.h"
#include "drivers/driver_list.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/ntfs.h"
#include "fs/exfat.h"
#include "fs/ext4.h"
#include "fs/diskservice.h"
#include "session/homes.h"
#include "session/vault.h"
#include "block/crypt.h"
#include "block/block.h"
#include "block/bootdisk.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "test/ktest.h"
#include "lib/panic.h"
#include "mm/kheap.h"
#include "sync/mutex.h"
#include "abi/volume.h"
#include "proc/cred.h"
#include "net/firewall.h"

#define MAX_DEVICES 64
#define DEVICES_LIMIT 4096                  /* devices_get's heap list, at most */

/*
 * Every block device, each with a reference (block_get_all), for the walks
 * below. They fit in `stack` most of the time; when there are more (a disk
 * with a GPT of 128 partitions alone passes 64) a heap list is grown until
 * they all fit, up to DEVICES_LIMIT (K1434: every device is listed, not the
 * first 64). When the heap has no room the first MAX_DEVICES are walked,
 * with `partial` set - the walk is still safe, only short. Give them back
 * with devices_put.
 */
struct device_set {
    struct block_device **list;
    size_t count;
    bool   partial;
    struct block_device *stack[MAX_DEVICES];
};

static void devices_get(struct device_set *s)
{
    s->list = s->stack;
    s->partial = false;
    s->count = block_get_all(s->stack, MAX_DEVICES);
    size_t capacity = MAX_DEVICES;
    while (s->count == capacity && capacity < DEVICES_LIMIT) {
        size_t more = capacity * 2;
        struct block_device **heap = kmalloc(more * sizeof *heap);
        if (heap == NULL) {
            s->partial = true;
            return;
        }
        size_t n = block_get_all(heap, more);
        block_put_all(s->list, s->count);
        if (s->list != s->stack)
            kfree(s->list);
        s->list = heap;
        s->count = n;
        capacity = more;
    }
    if (s->count == DEVICES_LIMIT)
        s->partial = true;
}

static void devices_put(struct device_set *s)
{
    block_put_all(s->list, s->count);
    if (s->list != s->stack)
        kfree(s->list);
    s->list = s->stack;
    s->count = 0;
}

/* Mounting and unmounting happen at boot, from the shell, and from the
 * USB driver when a disk is plugged in or out: one at a time. */
static struct mutex storage_mutex = MUTEX_INIT(storage_mutex, "storage");

int storage_mount_point(const struct block_device *dev, char *path_out)
{
    char path[FILE_PATH_MAX];
    struct filesystem *fs;
    for (size_t i = 0; vfs_mount_at_index(i, path, &fs); i++) {
        if (fs->device == dev) {
            strlcpy(path_out, path, FILE_PATH_MAX);
            return 0;
        }
    }
    return -ENOENT;
}

/*
 * THE SYSTEM DISK. /disk holds the security store, the accounts, /config
 * and /home (session/homes.c): whatever is mounted there is trusted with
 * the system. So /disk is never "the first free name", and the volume
 * there is never "the first writable FAT32 one found": a stick that
 * enumerates before the boot stick (or one an attacker plugs in) would
 * take its place, and with usbdisk=rw receive the system's files. Which
 * disk may hold it follows from what the bootloader says Kovalen started
 * from (block/bootdisk.h, bootdisk_origin):
 *
 *   a disk     known by its MBR id or GPT GUID: only that disk (marked by
 *              bootdisk.c, boot_end), and only while no other disk looks
 *              like it too (two sticks from one ISO: neither)
 *   a CD/DVD   the medium itself can't be written: only a disk inside the
 *              computer (SATA, NVMe; RAM disks, which only tests make) -
 *              never a USB disk, never a stacked device (crypt)
 *   network, or not said: none at all. Kovalen can't tell, so it
 *              doesn't guess; the accounts stay in memory, and it says so
 *
 * Every other volume gets /disk1, /disk2, ... (next_free_path), however
 * early it turns up. The same rule decides a system disk that comes later
 * (homes.c's find_disk) and a mount at /disk by hand (mount_at).
 */
/*
 * THE PIN (K1410 review M1). The first volume taken for the system disk in
 * a boot - mounted at /disk, or chosen by the homes - is remembered by
 * what a pulled and re-inserted stick keeps: the disk's size and model,
 * the volume's place and size on it, and its file system's serial number.
 * From then on only a volume that matches is the system disk this boot: a
 * stick swapped in for it (or a second SATA disk plugged in later, review
 * L3) is not, whatever id it carries. A clone made with the real stick in
 * hand matches - nothing short of a secret on the stick could tell them
 * apart (K1411).
 */
struct system_pin {
    bool set;
    uint64_t disk_sectors, start, sectors;
    uint32_t serial;
    char model[BLOCK_MODEL_MAX];
};
static struct mutex pin_lock = MUTEX_INIT(pin_lock, "system disk pin");  /* a leaf */
static struct system_pin pin;                                            /* pin_lock */

/* What the pin compares, read from `dev`: false when it can't be read. */
static bool identity_of(const struct block_device *dev, struct system_pin *out)
{
    const struct block_device *disk = dev->parent != NULL ? dev->parent : dev;
    memset(out, 0, sizeof *out);
    uint8_t *boot = kmalloc(512);
    bool ok = boot != NULL && block_read((struct block_device *)dev, 0, 1, boot) == 0;
    if (ok)
        memcpy(&out->serial, boot + 0x43, 4);   /* FAT32's (only FAT32 is pinned) */
    kfree(boot);
    out->set = ok;
    out->disk_sectors = disk->sectors;
    out->start = dev->parent != NULL ? dev->start : 0;
    out->sectors = dev->sectors;
    strlcpy(out->model, disk->model, sizeof out->model);
    return ok;
}

static bool same_identity(const struct system_pin *a, const struct system_pin *b)
{
    return a->disk_sectors == b->disk_sectors && a->start == b->start &&
           a->sectors == b->sectors && a->serial == b->serial &&
           strcmp(a->model, b->model) == 0;
}

/* `dev` against the pin; `take`: pin it if nothing is pinned yet. */
static bool pin_matches(const struct block_device *dev, bool take)
{
    struct system_pin now;
    if (!identity_of(dev, &now))
        return false;                   /* unreadable: never the system disk */
    mutex_lock(&pin_lock);
    bool ok = !pin.set || same_identity(&pin, &now);
    if (ok && take && !pin.set)
        pin = now;
    mutex_unlock(&pin_lock);
    return ok;
}

/*
 * WHY NOT (K1412 L4). Every refusal of the rule is remembered for the
 * boot as a STORAGE_REFUSED_* bit, so that when the accounts end up in
 * memory the login screen can say why (LOGIN_INFO's LOGIN_FLAG_DISK_*,
 * session.c) instead of leaving it to the kernel log. Only the rule's
 * callers ask (candidate volumes for /disk and the homes), and a bit
 * matters only while no system disk was taken. Bits are only added.
 */
static uint32_t refusals;               /* STORAGE_REFUSED_*, atomically */

static void refused(uint32_t bit)
{
    __atomic_fetch_or(&refusals, bit, __ATOMIC_RELAXED);
}

uint32_t storage_system_disk_refusals(void)
{
    return __atomic_load_n(&refusals, __ATOMIC_RELAXED);
}

static bool rule_allows(const struct block_device *dev, bool take, const char **why)
{
    const char *unused;
    if (why == NULL)
        why = &unused;
    const struct block_device *disk = dev->parent != NULL ? dev->parent : dev;
    bool by_origin = false;
    switch (bootdisk_origin()) {
    case BOOTDISK_FROM_DISK:
        if (block_is_the_boot_disk(disk)) {
            by_origin = true;
            break;
        }
        refused(block_boot_twins_seen() || disk->boot_end != 0 ? STORAGE_REFUSED_TWINS
                                                                : STORAGE_REFUSED_ELSEWHERE);
        *why = block_boot_twins_seen()
                   ? "two disks carrying the id of the one Kovalen started from were seen in "
                     "this boot: remove the other Kovalen stick and restart"
                   : disk->boot_end != 0
                   ? "another disk looks like the one Kovalen started from too, so neither "
                     "is taken for it"
                   : "it is not on the disk Kovalen started from";
        return false;
    case BOOTDISK_FROM_OPTICAL:
        if (disk->bus == BLOCK_BUS_SATA || disk->bus == BLOCK_BUS_NVME ||
            disk->bus == BLOCK_BUS_MEMORY) {
            by_origin = true;
            break;
        }
        refused(STORAGE_REFUSED_OUTSIDE);
        *why = "Kovalen started from a CD or DVD, and then only a disk inside the computer "
               "may hold the system";
        return false;
    case BOOTDISK_FROM_NETWORK:
        refused(STORAGE_REFUSED_UNKNOWN);
        *why = "Kovalen started from the network, so no disk is known to be its own";
        return false;
    default:
        refused(STORAGE_REFUSED_UNKNOWN);
        *why = "the boot loader did not say which disk Kovalen started from";
        return false;
    }
    if (by_origin && !pin_matches(dev, take)) {
        refused(STORAGE_REFUSED_SWAPPED);
        *why = "it is not the volume this boot took for the system disk (a stick put in for "
               "it, or one that can't be read)";
        return false;
    }
    return by_origin;
}

bool storage_system_disk_allowed(const struct block_device *dev, const char **why)
{
    return rule_allows(dev, false, why);
}

bool storage_system_disk_take(const struct block_device *dev, const char **why)
{
    return rule_allows(dev, true, why);
}

static struct system_pin saved_pin;
static bool saved_twins;
static uint32_t saved_refusals;

void storage_test_identity(bool begin)
{
    KASSERT(ktest_is_running());
    mutex_lock(&pin_lock);
    if (begin) {
        saved_pin = pin;
        memset(&pin, 0, sizeof pin);
    } else {
        pin = saved_pin;
    }
    mutex_unlock(&pin_lock);
    if (begin) {
        saved_twins = block_boot_twins_seen();
        block_test_set_boot_twins_seen(false);
        saved_refusals = __atomic_exchange_n(&refusals, 0, __ATOMIC_RELAXED);
    } else {
        block_test_set_boot_twins_seen(saved_twins);
        __atomic_store_n(&refusals, saved_refusals, __ATOMIC_RELAXED);
    }
}

/* "/disk1", "/disk2", ...: the first that isn't used. Never "/disk": that
 * is the system disk's alone (THE SYSTEM DISK, above). */
static int next_free_path(char *out)
{
    for (int n = 1; n < 100; n++) {
        ksnprintf(out, FILE_PATH_MAX, "/disk%d", n);
        struct file_info info;
        if (vfs_stat(out, &info) == -ENOENT)
            return 0;
    }
    return -ENOSPC;
}

/* "/disk" or "/disk" and digits: the names the kernel chooses itself. */
static bool disk_name(const char *path)
{
    if (strncmp(path, "/disk", 5) != 0)
        return false;
    for (const char *c = path + 5; *c; c++)
        if (*c < '0' || *c > '9')
            return false;
    return true;
}

/* Folders the disk service's places made (DISK_SVC_MOUNT): removed at
 * unmount, like the /diskN ones. Under storage_mutex. */
#define PLACES_MADE 16
static char places_made[PLACES_MADE][40];

static bool place_made(const char *path)
{
    for (size_t i = 0; i < PLACES_MADE; i++)
        if (places_made[i][0] != '\0' && strcmp(places_made[i], path) == 0)
            return true;
    return false;
}

static void forget_place(const char *path)
{
    for (size_t i = 0; i < PLACES_MADE; i++)
        if (strcmp(places_made[i], path) == 0)
            places_made[i][0] = '\0';
}

static bool remember_place(const char *path)
{
    for (size_t i = 0; i < PLACES_MADE; i++)
        if (places_made[i][0] == '\0') {
            strlcpy(places_made[i], path, sizeof places_made[i]);
            return true;
        }
    return false;
}

/* Directories we made only to mount something on: removed at unmount. */
static bool made_by_us(const char *path)
{
    return disk_name(path) || place_made(path);
}

/* Folders a disk service's place may never be: the system's own. */
static const char *const system_folders[] = {
    "bin", "boot", "config", "dev", "etc", "home", "lib", "media", "mnt", "proc",
    "res", "root", "run", "sbin", "srv", "sys", "tmp", "usr", "var", "vault",
};

/* A place the disk service may name (abi/volume.h, DISK_SVC_MOUNT): one
 * new name directly under /, letters, digits, '-' and '_', at most 32,
 * not /disk or /diskN and not a system folder. */
bool storage_place_allowed(const char *place)
{
    if (place[0] != '/')
        return false;
    size_t n = strlen(place + 1);
    if (n == 0 || n > 32)
        return false;
    for (const char *c = place + 1; *c; c++) {
        bool ok = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                  (*c >= '0' && *c <= '9') || *c == '-' || *c == '_';
        if (!ok)
            return false;
    }
    if (disk_name(place))
        return false;
    for (size_t i = 0; i < sizeof system_folders / sizeof system_folders[0]; i++) {
        /* Compared without case: FAT32's names are. */
        const char *a = place + 1, *b = system_folders[i];
        while (*a && *b && (*a | 0x20) == *b)
            a++, b++;
        if (*a == '\0' && *b == '\0')
            return false;
    }
    return true;
}

/* The volume serial numbers in the boot sectors (struct filesystem's
 * volume_serial), read without mounting. 0: none. */
static uint32_t boot_serial(struct block_device *dev, size_t offset, int fat_signature)
{
    uint8_t *boot = kmalloc(512);
    uint32_t serial = 0;
    if (boot != NULL && block_read(dev, 0, 1, boot) == 0 &&
        (fat_signature < 0 || boot[fat_signature] == 0x29))
        memcpy(&serial, boot + offset, 4);
    kfree(boot);
    return serial;
}

static uint32_t fat_serial(struct block_device *dev)   { return boot_serial(dev, 0x43, 0x42); }
static uint32_t fat16_serial(struct block_device *dev) { return boot_serial(dev, 0x27, 0x26); }

/* One FAT driver, three kinds: FAT32 alone is the system disk's. */
static bool fat32_probe(struct block_device *dev) { return fat_probe_bits(dev) == 32; }
static bool fat16_probe(struct block_device *dev) { return fat_probe_bits(dev) == 16; }
static bool fat12_probe(struct block_device *dev) { return fat_probe_bits(dev) == 12; }
static uint32_t ntfs_serial(struct block_device *dev)  { return boot_serial(dev, 0x48, -1); }
static uint32_t exfat_serial(struct block_device *dev) { return boot_serial(dev, 0x64, -1); }

/*
 * The filesystems we know, in the order we try them. FAT32 and exFAT
 * (USB drives, SD cards) are read and written, and so are FAT16 and
 * FAT12 (small sticks and camera cards; the same driver, fs/fat.h) - on devices that allow
 * writing at all, and exFAT only when the volume is one its driver fully
 * understands (fs/exfat.h). ext4 (Linux's) is read and written the same
 * way: only on devices that allow writing, and only when its driver fully
 * understands the volume - ext2, ext3, a volume with errors or a journal
 * it can't use, or a feature it doesn't know stays read-only, and the
 * driver says why (fs/ext4.h). NTFS (Windows' disks) is read-only, so
 * nothing here can damage its data.
 *
 * ext4 comes last: the others are recognised by a signature in the first
 * sector, which formatting always writes, while ext4's is two bytes at
 * byte 1080 - a place that formatting a disk with something else may
 * leave as it was. So a stale ext4 superblock never hides a newer FAT32,
 * NTFS or exFAT volume (and mkfs.ext4 clears the first sector, so an old
 * boot sector never hides ext4).
 */
enum { KIND_FAT32, KIND_FAT16, KIND_FAT12, KIND_NTFS, KIND_EXFAT, KIND_EXT4 };
static const struct {
    const char *name;                   /* for people: "FAT32"               */
    const char *type;                   /* the file system's own name        */
    bool writable;                      /* does Kovalen write it?            */
    bool (*probe)(struct block_device *dev);
    int (*mount)(struct block_device *dev, struct filesystem **out);
    uint32_t (*serial)(struct block_device *dev);
} kinds[] = {
    [KIND_FAT32] = { "FAT32", "fat32", true, fat32_probe, fat_mount, fat_serial },
    [KIND_FAT16] = { "FAT16", "fat16", true, fat16_probe, fat_mount, fat16_serial },
    [KIND_FAT12] = { "FAT12", "fat12", true, fat12_probe, fat_mount, fat16_serial },
    [KIND_NTFS] = { "NTFS", "ntfs", false, ntfs_probe, ntfs_mount, ntfs_serial },
    [KIND_EXFAT] = { "exFAT", "exfat", true, exfat_probe, exfat_mount, exfat_serial },
    [KIND_EXT4] = { "ext4", "ext4", true, ext4_probe, ext4_mount, ext4_volume_serial },
};

/* Which kind the device holds, or NULL. */
static const char *kind_of(struct block_device *dev, size_t *index)
{
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++)
        if (kinds[i].probe(dev)) {
            *index = i;
            return kinds[i].name;
        }
    return NULL;
}

/* The serial number of a volume, without mounting it: what the file
 * system reports once mounted (fs->volume_serial). 0: none. */
static uint32_t serial_of(struct block_device *dev, size_t kind)
{
    return kinds[kind].serial(dev);
}

void storage_driver_report(struct hwinfo_drivers *out)
{
    /* fs_info.type is the file system's own name, as the driver list
     * names its driver. */
    mutex_lock(&storage_mutex);
    struct device_set set;
    devices_get(&set);
    struct block_device **devices = set.list;
    size_t count = set.count;
    for (size_t i = 0; i < count; i++) {
        char path[FILE_PATH_MAX];
        struct fs_info info;
        if (storage_mount_point(devices[i], path) < 0 || vfs_statfs(path, &info) < 0)
            continue;
        for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
            if (strcmp(info.type, kinds[k].type) != 0)
                continue;
            /* FAT12 and FAT16 volumes are the FAT32 driver's too. */
            const char *driver = k == KIND_FAT16 || k == KIND_FAT12 ? "fat32" : kinds[k].type;
            for (uint32_t d = 0; d < out->count; d++) {
                struct hwinfo_driver *e = &out->drivers[d];
                if (strcmp(e->name, driver) != 0)
                    continue;
                if (e->devices < HWINFO_DRIVER_DEVICES_MAX)
                    strlcpy(e->device[e->devices], path, sizeof e->device[0]);
                e->devices++;
                e->state = HWINFO_DRIVER_RUNNING;
            }
        }
    }
    devices_put(&set);
    mutex_unlock(&storage_mutex);
}

/* Windows' BitLocker: the volume's first sector says "-FVE-FS-" where
 * NTFS says "NTFS    ". Kovalen can't read it (that needs the recovery
 * key and the whole BitLocker format); it only says so. */
bool storage_is_bitlocker(struct block_device *dev)
{
    uint8_t *boot = kmalloc(512);
    bool locked = boot != NULL && block_read(dev, 0, 1, boot) == 0 &&
                  memcmp(boot + 3, "-FVE-FS-", 8) == 0;
    kfree(boot);
    return locked;
}

bool storage_is_bitlocker_named(const char *name)
{
    struct block_device *dev = block_get(name);
    bool locked = dev != NULL && storage_is_bitlocker(dev);
    block_put(dev);
    return locked;
}

uint32_t storage_volume_serial(struct block_device *dev)
{
    size_t kind;
    return kind_of(dev, &kind) != NULL ? serial_of(dev, kind) : 0;
}

static int mount_any(struct block_device *dev, struct filesystem **out)
{
    size_t i;
    if (kind_of(dev, &i) == NULL)
        return fat_mount(dev, out);         /* its error says what's wrong */
    return kinds[i].mount(dev, out);
}

/*
 * An automatic mount (no place named) of the system disk that came late -
 * the boot stick that enumerated after the boot's mounting step (on the
 * Legion it comes about 2 s after it): /disk, when it is free and the
 * volume is a writable FAT32 one the rule allows (K1410 review M2).
 */
static bool system_disk_wanted(struct block_device *dev)
{
    struct file_info info;
    size_t kind;
    return vfs_stat(SYSTEM_DISK_PATH, &info) == -ENOENT && !dev->read_only &&
           block_writable(dev) && kind_of(dev, &kind) != NULL && kind == KIND_FAT32 &&
           storage_system_disk_allowed(dev, NULL);
}

/* Mount `dev` at `path` (NULL: the next /diskN). A folder that isn't
 * there is made: as root for a place the kernel or the disk service chose
 * (`system_place`), else with the caller's rights. */
static int mount_at(struct block_device *dev, const char *path, bool system_place,
                    char *path_out)
{
    char chosen[FILE_PATH_MAX];
    if (storage_mount_point(dev, chosen) == 0)
        return -EBUSY;                      /* already mounted */
    int err = 0;
    if (path == NULL && system_disk_wanted(dev))
        strlcpy(chosen, SYSTEM_DISK_PATH, sizeof chosen);   /* the boot stick, late */
    else if (path == NULL)
        err = next_free_path(chosen);
    else
        err = vfs_normalize(path, chosen);
    if (err < 0)
        return err;
    /* /disk: only a volume the system disk rule allows, by hand too; the
     * first one taken is pinned (THE PIN). */
    const char *why = NULL;
    bool system_disk = strcmp(chosen, SYSTEM_DISK_PATH) == 0;
    if (system_disk && fat_probe_bits(dev) != 32)
        why = "only a FAT32 volume can be the system disk";
    if (system_disk && (why != NULL || !storage_system_disk_take(dev, &why))) {
        klog_warn("%s: not mounted at " SYSTEM_DISK_PATH ", the system disk's place: %s",
                  dev->name, why);
        return -EPERM;
    }

    /* The disk itself, or one of its partitions, already mounted (or being
     * formatted): mounting this too would give two filesystems the same
     * sectors. A disk the disk manager is changing (claimed) waits too. */
    if (block_in_use(dev) || block_claimed(dev))
        return -EBUSY;

    struct filesystem *fs;
    err = mount_any(dev, &fs);
    if (err < 0)
        return err;
    /* The encrypted homes: each home seen by its owner only, from the
     * moment it is visible (fs/vfs.h, private_dir). */
    if (strcmp(dev->name, VAULT_DEVICE) == 0)
        fs->private_dir = HOMES_DISK_FOLDER;
    bool made = false;
    struct file_info info;
    if (vfs_stat(chosen, &info) == -ENOENT) {
        /* A mount point the kernel chose (/diskN) is the kernel's, made as
         * root: a person allowed to mount their USB drive (SYS_VOLUME)
         * needn't be able to write to /, and the folder shouldn't be
         * theirs. A path someone named is made with their own rights. */
        bool system = path == NULL || system_place;
        /* A disk service's place is remembered first, so that it is
         * removed again at unmount (no room: not made at all). */
        if (path != NULL && system_place && !remember_place(chosen)) {
            err = -ENOSPC;              /* undone below: unmounted (audit 2) */
        } else {
            struct cred saved = system ? cred_begin_system_work() : cred_current();
            err = vfs_mkdir(chosen);
            if (system)
                cred_end_system_work(saved);
            made = err == 0;
            if (!made && path != NULL && system_place)
                forget_place(chosen);
        }
    }
    if (err == 0)
        err = vfs_mount(chosen, fs);
    if (err < 0) {
        /* Undo: the filesystem was never visible, so nobody uses it. */
        mutex_lock(&fs->lock);
        fs->ops->unmount(fs);
        mutex_unlock(&fs->lock);
        kfree(fs);
        if (made) {
            bool system = path == NULL || system_place;
            struct cred saved = system ? cred_begin_system_work() : cred_current();
            vfs_rmdir(chosen);
            if (system)
                cred_end_system_work(saved);
            forget_place(chosen);
        }
        return err;
    }
    if (path_out != NULL)
        strlcpy(path_out, chosen, FILE_PATH_MAX);
    if (system_disk && fat_is_fat(fs))
        fat_reserve_for_system(fs);     /* K1011: the last clusters for root */
    homes_attach();                     /* /home goes onto a disk if it can */
    return 0;
}

static int mount_locked(struct block_device *dev, const char *path, char *path_out)
{
    return mount_at(dev, path, false, path_out);
}

static int unmount_locked(const char *path)
{
    char normal[FILE_PATH_MAX];
    int err = vfs_normalize(path, normal);
    if (err < 0)
        return err;
    if (strcmp(normal, CONFIG_PATH) == 0 || strcmp(normal, HOME_PATH) == 0)
        return -EBUSY;                      /* these folders stay */
    /* /home may be on this disk: it moves into RAM first (only between
     * sessions: a logged-in user's files stay where they are). */
    struct filesystem *fs = vfs_mounted_at(normal);
    if (fs != NULL) {
        err = homes_detach(fs);
        if (err < 0)
            return err;
    }
    err = vfs_unmount(normal);
    if (err == 0 && made_by_us(normal)) {
        struct cred saved = cred_begin_system_work();
        vfs_rmdir(normal);                  /* just the empty mount point */
        cred_end_system_work(saved);
        forget_place(normal);
    }
    if (err < 0 && fs != NULL)
        homes_attach();                     /* still mounted: /home goes back */
    return err;
}

static void automount_locked(void)
{
    struct device_set set;
    devices_get(&set);
    struct block_device **devices = set.list;
    size_t count = set.count;
    for (size_t i = 0; i < count; i++) {
        struct block_device *dev = devices[i];
        char path[FILE_PATH_MAX];
        size_t kind;
        const char *name;
        if (dev->ejected || block_claimed(dev) || storage_mount_point(dev, path) == 0)
            continue;
        if ((name = kind_of(dev, &kind)) == NULL) {
            if (!dev->said_bitlocker && storage_is_bitlocker(dev)) {
                dev->said_bitlocker = true;
                klog_info("%s: BitLocker-protected (Windows' encryption): not mounted, Kovalen "
                          "can't read it", dev->name);
            }
            continue;
        }
        int err = mount_locked(dev, NULL, path);
        if (err < 0) {
            klog_warn("%s: can't mount its %s volume (%s)", dev->name, name,
                    error_name(err));
            continue;
        }
        struct fs_info info;
        bool have_info = vfs_statfs(path, &info) == 0;
        /* NTFS never writes; exFAT and ext4 may have stayed read-only (they
         * log why). */
        bool ro = dev->read_only || !kinds[kind].writable || (have_info && info.read_only);
        const char *access = ro ? ", read-only" : "";
        if (have_info)
            klog_ok("%s: %s \"%s\" mounted at %s (%lu MiB free of %lu%s)",
                    dev->name, name, info.label, path, info.free_bytes >> 20,
                    info.total_bytes >> 20, access);
        else
            klog_ok("%s: %s mounted at %s%s", dev->name, name, path, access);
    }
    devices_put(&set);
}

int storage_mount(struct block_device *dev, const char *path, char *path_out)
{
    mutex_lock(&storage_mutex);
    int err = mount_locked(dev, path, path_out);
    if (err == 0)
        dev->ejected = false;           /* mounted by hand: no longer ejected */
    mutex_unlock(&storage_mutex);
    return err;
}

int storage_unmount(const char *path)
{
    mutex_lock(&storage_mutex);
    /* Unmounted by hand: it stays so (automount skips it) until mounted
     * again or plugged in again. */
    char normal[FILE_PATH_MAX];
    struct filesystem *fs = vfs_normalize(path, normal) == 0 ? vfs_mounted_at(normal) : NULL;
    struct block_device *dev = fs != NULL ? fs->device : NULL;
    int err = unmount_locked(path);
    if (err == 0 && dev != NULL)
        dev->ejected = true;
    mutex_unlock(&storage_mutex);
    return err;
}

/* ------------------------------------------- for the disk manager -- */

void storage_lock(void)   { mutex_lock(&storage_mutex); }
void storage_unlock(void) { mutex_unlock(&storage_mutex); }

int storage_mount_locked(struct block_device *dev, char *path_out)
{
    int err = mount_locked(dev, NULL, path_out);
    if (err == 0)
        dev->ejected = false;
    return err;
}

int storage_unmount_locked(const char *path)
{
    char normal[FILE_PATH_MAX];
    struct filesystem *fs = vfs_normalize(path, normal) == 0 ? vfs_mounted_at(normal) : NULL;
    struct block_device *dev = fs != NULL ? fs->device : NULL;
    int err = unmount_locked(path);
    if (err == 0 && dev != NULL)
        dev->ejected = true;
    return err;
}

const char *storage_kind(struct block_device *dev, bool *writable)
{
    size_t index = 0;
    const char *name = kind_of(dev, &index);
    if (writable != NULL)
        *writable = name != NULL && kinds[index].writable;  /* FAT, exFAT, ext4 */
    return name;
}

/* ------------------------------------------------------------- eject -- */

/* A USB drive (or a partition of one): what a person may eject. */
bool storage_removable(const struct block_device *dev)
{
    const struct block_device *disk = dev->parent != NULL ? dev->parent : dev;
    return strncmp(disk->name, "usb", 3) == 0;
}

int storage_eject(const char *path, bool removable_only)
{
    char normal[FILE_PATH_MAX];
    int err = vfs_normalize(path, normal);
    if (err < 0)
        return err;
    mutex_lock(&storage_mutex);
    /* Only a disk's volume, mounted exactly here (not /, /bin, /tmp...). */
    struct filesystem *fs = vfs_mounted_at(normal);
    struct block_device *dev = fs != NULL ? fs->device : NULL;
    if (dev == NULL) {
        err = -EINVAL;
    } else if (removable_only && !storage_removable(dev)) {
        err = -EPERM;
    } else {
        err = unmount_locked(normal);
        if (err == 0) {
            dev->ejected = true;
            klog_info("%s: ejected (was at %s); safe to remove", dev->name, normal);
        }
    }
    mutex_unlock(&storage_mutex);
    return err;
}

/* Look the device up (with a reference, so a USB stick pulled out
 * meanwhile can't be freed under us) and mount it, all with the storage
 * lock held: storage_forget unmounts under the same lock, so the stick
 * is either still there and mounted, or gone and "no device". */
static int mount_by_name(const char *device, bool removable_only, const char *path,
                         char *path_out)
{
    mutex_lock(&storage_mutex);
    struct block_device *dev = block_get(device);
    int err;
    if (dev == NULL) {
        err = -ENODEV;
    } else if (removable_only && !storage_removable(dev)) {
        err = -EPERM;
    } else {
        /* Back where the disk service last put it, if that is free. */
        struct file_info info;
        if (path == NULL && dev->last_place[0] != '\0' &&
            vfs_stat(dev->last_place, &info) == -ENOENT)
            err = mount_at(dev, dev->last_place, true, path_out);
        else
            err = mount_locked(dev, path, path_out);
        if (err == 0)
            dev->ejected = false;
    }
    block_put(dev);
    mutex_unlock(&storage_mutex);
    return err;
}

int storage_mount_named(const char *device, bool removable_only, char *path_out)
{
    return mount_by_name(device, removable_only, NULL, path_out);
}

int storage_mount_named_at(const char *device, const char *path, char *path_out)
{
    return mount_by_name(device, false, path, path_out);
}

size_t storage_list(struct volume_device *out, size_t max)
{
    mutex_lock(&storage_mutex);
    struct device_set set;
    devices_get(&set);
    struct block_device **devices = set.list;
    size_t count = set.count;
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
        struct block_device *dev = devices[i];
        char path[FILE_PATH_MAX];
        bool mounted = storage_mount_point(dev, path) == 0;
        size_t kind = 0;
        const char *name = kind_of(dev, &kind);
        struct filesystem *fs = mounted ? vfs_mounted_at(path) : NULL;
        if (!mounted && name == NULL)
            continue;                   /* nothing we can read on it */
        if (n < max) {
            struct volume_device *v = &out[n];
            memset(v, 0, sizeof *v);
            const struct block_device *disk = dev->parent != NULL ? dev->parent : dev;
            strlcpy(v->name, dev->name, sizeof v->name);
            strlcpy(v->model, disk->model, sizeof v->model);
            if (mounted)
                strlcpy(v->path, path, sizeof v->path);
            strlcpy(v->kind, name != NULL ? name : "", sizeof v->kind);
            v->flags = (mounted ? VOLUME_MOUNTED : 0) | (storage_removable(dev) ? VOLUME_REMOVABLE : 0) |
                       (dev->read_only || (fs != NULL && fs->read_only) ||
                        (name != NULL && !kinds[kind].writable)
                            ? VOLUME_READ_ONLY : 0) |
                       (dev->ejected ? VOLUME_EJECTED : 0);
            v->bytes = dev->sectors * 512u;
            v->plug = dev->plug;
            v->serial = name != NULL ? serial_of(dev, kind) : 0;
        }
        n++;
    }
    devices_put(&set);
    mutex_unlock(&storage_mutex);
    return n;
}

/*
 * Who mounts what (docs/SERVICES.md section 15):
 *   BOOTING   only the system disk is mounted; a stick plugged in waits
 *             for the boot to decide (it is found then)
 *   SERVICE   process 1 runs: the disk service mounts what is plugged in
 *   FALLBACK  no disk service (initk=off, the rescue console, the
 *             kernel's tests): the kernel mounts everything, as it
 *             always did
 */
static enum { BOOTING, SERVICE, FALLBACK } mode = BOOTING;

void storage_mount_system_disk(void)
{
    mutex_lock(&storage_mutex);
    struct device_set set;
    devices_get(&set);
    struct block_device **devices = set.list;
    size_t count = set.count;
    enum bootdisk_origin origin = bootdisk_origin();
    bool mounted = false, refused = false;
    for (size_t i = 0; i < count; i++) {
        struct block_device *dev = devices[i];
        char path[FILE_PATH_MAX];
        size_t kind;
        /* A writable FAT32 volume the system disk rule allows (THE SYSTEM
         * DISK, above): homes.c puts the security store, /home and
         * /config on it. */
        if (dev->read_only || dev->ejected || block_claimed(dev) ||
            storage_mount_point(dev, path) == 0 || kind_of(dev, &kind) == NULL ||
            kind != KIND_FAT32)
            continue;
        const char *why = NULL;
        if (!storage_system_disk_allowed(dev, &why)) {
            klog_warn("%s: a writable FAT32 volume, but never the system disk: %s",
                      dev->name, why);
            refused = true;
            continue;
        }
        struct fs_info info;
        int err = mount_locked(dev, SYSTEM_DISK_PATH, path);
        if (err < 0) {
            klog_warn("%s: can't mount its FAT32 volume (%s)", dev->name, error_name(err));
            continue;
        }
        if (vfs_statfs(path, &info) == 0)
            klog_ok("%s: FAT32 \"%s\" mounted at %s, the system disk (%lu MiB free of %lu)",
                    dev->name, info.label, path, info.free_bytes >> 20, info.total_bytes >> 20);
        mounted = true;
        break;
    }
    devices_put(&set);
    mutex_unlock(&storage_mutex);
    /* Not knowing where Kovalen started from is said loudly: nothing is
     * mounted at /disk then, whatever disks there are. */
    if (!mounted && (origin == BOOTDISK_FROM_UNKNOWN || origin == BOOTDISK_FROM_NETWORK))
        klog_fail("System disk: Kovalen started from %s, so it can't tell which disk is its "
                  "own - nothing is mounted at " SYSTEM_DISK_PATH " and the accounts stay in "
                  "memory", bootdisk_origin_name(origin));
    else if (!mounted && refused)
        klog_warn("System disk: none of the writable FAT32 volumes may hold the system "
                  "(Kovalen started from %s) - nothing is mounted at " SYSTEM_DISK_PATH,
                  bootdisk_origin_name(origin));
    else if (!mounted && origin == BOOTDISK_FROM_DISK)
        klog_info("System disk: none yet - a writable FAT32 volume on the stick Kovalen "
                  "started from gets " SYSTEM_DISK_PATH " when it comes (a stick can come "
                  "after this step)");
}

void storage_automount(void)
{
    mutex_lock(&storage_mutex);
    mode = FALLBACK;
    automount_locked();
    mutex_unlock(&storage_mutex);
}

void storage_service_mode(void)
{
    mutex_lock(&storage_mutex);
    mode = SERVICE;
    mutex_unlock(&storage_mutex);
}

void storage_fallback_mode(void)
{
    mutex_lock(&storage_mutex);
    mode = FALLBACK;
    mutex_unlock(&storage_mutex);
}

void storage_hotplug(void)
{
    mutex_lock(&storage_mutex);
    if (mode == FALLBACK)
        automount_locked();
    mutex_unlock(&storage_mutex);
    disk_service_changed();     /* SERVICE: diskk decides; BOOTING: later */
}

int storage_mount_service(const char *device, uint64_t plug, const char *place, bool read_only,
                          char *path_out)
{
    if (place[0] != '\0' && !storage_place_allowed(place))
        return -EINVAL;
    mutex_lock(&storage_mutex);
    struct block_device *dev = block_get(device);
    int err = 0;
    char path[FILE_PATH_MAX];
    struct file_info info;
    if (dev == NULL || dev->plug != plug)
        err = -ESTALE;                  /* pulled out, or another stick now */
    else if (dev->ejected)
        err = -EACCES;                  /* only a person mounts it again */
    else if (storage_mount_point(dev, path) == 0)
        err = -EBUSY;
    else if (place[0] != '\0' && vfs_stat(place, &info) != -ENOENT)
        err = -EEXIST;                  /* never over something that is there */
    if (err == 0 && read_only && !dev->read_only) {
        dev->read_only = true;
        strlcpy(dev->read_only_reason, "a rule for this volume says read-only",
                sizeof dev->read_only_reason);
    }
    if (err == 0)
        err = mount_at(dev, place[0] != '\0' ? place : NULL, true, path_out);
    if (err == 0) {
        strlcpy(dev->last_place, place, sizeof dev->last_place);
        size_t kind = 0;
        const char *name = kind_of(dev, &kind);
        struct fs_info info;
        bool have_info = vfs_statfs(path_out, &info) == 0;
        bool ro = dev->read_only || name == NULL || !kinds[kind].writable ||
                  (have_info && info.read_only);
        if (have_info)
            klog_ok("%s: %s \"%s\" mounted at %s (%lu MiB free of %lu%s; the disk service)",
                    dev->name, name ? name : "?", info.label, path_out,
                    info.free_bytes >> 20, info.total_bytes >> 20, ro ? ", read-only" : "");
        else
            klog_ok("%s: %s mounted at %s%s (the disk service)", dev->name, name ? name : "?",
                    path_out, ro ? ", read-only" : "");
    }
    block_put(dev);
    mutex_unlock(&storage_mutex);
    return err;
}

int storage_forget(struct block_device *disk)
{
    mutex_lock(&storage_mutex);
    struct device_set set;
    devices_get(&set);
    struct block_device **devices = set.list;
    size_t count = set.count;
    int err = 0;
    for (size_t i = 0; i < count; i++) {
        char path[FILE_PATH_MAX];
        if ((devices[i] == disk || devices[i]->parent == disk) &&
            storage_mount_point(devices[i], path) == 0) {
            /* The disk is gone: changes of mapped files kept because they
             * could not be written (K372) can never be - lost, loudly,
             * as the block layer's own kept blocks are. */
            vfs_discard_kept_changes(path, "its disk was unplugged");
            int e = unmount_locked(path);
            if (e == 0)
                klog_info("%s: unmounted %s", devices[i]->name, path);
            else
                err = e;
        }
    }
    devices_put(&set);
    mutex_unlock(&storage_mutex);
    /* Outside the lock: block_unregister waits until every reference to
     * the disk is given back, and whoever holds one may be waiting for
     * the storage lock. (If something mounted it again meanwhile, this
     * is -EBUSY and the caller tries again.) */
    if (err == 0)
        err = block_unregister(disk);
    return err;
}

/* storage_shutdown_begin's word to its end: the kept log's volume, left
 * mounted until the log's last lines are written. */
static char log_volume[FILE_PATH_MAX];

/* A failed write found by `step`: said, and the disks named in `r`. */
static void shutdown_unwritten(struct storage_shutdown_report *r, const char *step)
{
    char disks[sizeof r->disks];
    block_unwritten_disks(disks, sizeof disks);
    klog_fail("storage: %s failed: not everything could be written%s%s", step,
              disks[0] ? " - refused by " : "", disks);
    if (r == NULL)
        return;
    r->unwritten = true;
    if (disks[0] != '\0')
        strlcpy(r->disks, disks, sizeof r->disks);
}

int storage_shutdown_begin(struct storage_shutdown_report *report)
{
    if (report != NULL)
        memset(report, 0, sizeof *report);
    /* First: a disk away for a moment (K710) is not waited for any more -
     * the syncs below would otherwise sit out its time-out. */
    block_set_shutting_down(true);
    /* K1079: the firewall's background save finished and its last change
     * written while every volume is still mounted (a save half done kept
     * /home's disk busy at the unmount below, and lost the change). */
    firewall_shutdown(FIREWALL_SHUTDOWN_MS);
    security_logs_close();              /* no more log lines; "stopped cleanly" (K440) */
    random_seed_shutdown();             /* a fresh seed for the next start */
    logkeep_flush();                    /* the log so far, in case a sync hangs */
    /* K1104: each write's result is kept - they used to be dropped, and
     * the shutdown said "written" whatever happened. */
    if (vfs_sync_all() < 0)
        shutdown_unwritten(report, "writing the volumes");
    /* Every volume but the kept log's: what this finds (a volume still in
     * use) is said before the log's last write (audit 13: those lines
     * used to come after it, so only the serial line had them). */
    if (!logkeep_mount_path(log_volume, sizeof log_volume))
        log_volume[0] = '\0';
    int busy = vfs_unmount_all_but(log_volume[0] != '\0' ? log_volume : NULL);
    storage_shutdown_check_disks(report);
    if (report != NULL)
        report->busy = busy;
    return busy;
}

void storage_shutdown_check_disks(struct storage_shutdown_report *report)
{
    /* Every disk's cache written and flushed now, while the log can still
     * say what failed: a disk whose writes failed (or were lost, WHEN
     * WRITES FAIL) makes this fail too. */
    char ignored[8];
    if ((block_sync(NULL) < 0 || block_unwritten_disks(ignored, sizeof ignored) > 0) &&
        (report == NULL || !report->unwritten))
        shutdown_unwritten(report, "writing the disks");
}

int storage_shutdown_end(struct storage_shutdown_report *report)
{
    logkeep_flush();                    /* the log's last lines */
    int failures = vfs_unmount_all();   /* the log's volume too now */
    /* (Said on the serial line only from here: the log's volume is gone.) */
    if (block_sync(NULL) < 0 && (report == NULL || !report->unwritten))
        shutdown_unwritten(report, "writing the last data");
    vault_shutdown();                   /* the encrypted volumes' keys: wiped */
    if (report != NULL)
        report->busy = failures;
    return failures;
}

int storage_shutdown(void)
{
    storage_shutdown_begin(NULL);
    return storage_shutdown_end(NULL);
}
