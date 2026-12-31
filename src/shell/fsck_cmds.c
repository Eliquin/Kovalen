/*
 * fsck_cmds.c - `fsck` for exFAT volumes (USB drives, SD cards, external
 * disks), and for devices named directly (usb0p1). FAT32 volumes are
 * checked in files.c.
 *
 *   fsck /disk1            check the exFAT volume mounted there: only reads
 *   fsck usb0p1            the same by its device, mounted or not
 *   fsck usb0p1 repair     (root) repair it
 *
 * A check says in plain words what it found: entry sets with a wrong
 * checksum, chains broken or longer or shorter than their file, files
 * sharing clusters, lost clusters, the bitmap and PercentInUse, and
 * whether the volume is marked dirty (not unmounted cleanly: then it
 * mounts read-only).
 *
 * A repair (fs/exfat.h, exfat_fsck_device) is made only:
 *   - by root;
 *   - on a device that may be written: a USB drive needs the boot option
 *     usbdisk=rw; a volume on the NVMe SSD (where Windows lives) is never
 *     repaired here, whatever the boot options;
 *   - on an UNMOUNTED volume: if it is mounted, fsck unmounts it (refusing
 *     when files are open there), claims its disk so nothing mounts it
 *     meanwhile, repairs, and mounts it again where it was;
 *   - when the driver understands the whole volume (else nothing is
 *     written, and the reason is shown).
 * Every repair goes into the security log. A shutdown that starts during
 * a repair stops it at its next safe step (between entry sets, or in the
 * bitmap's pass): what it fixed is written, the volume stays marked
 * dirty (it mounts read-only), and the next repair finishes it.
 */
#include "shell/fsck_cmds.h"
#include "shell/files.h"
#include "shell/common.h"
#include "shell/users.h"
#include "fs/vfs.h"
#include "fs/exfat.h"
#include "fs/storage.h"
#include "block/block.h"
#include "proc/cred.h"
#include "security/security.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "shell/power.h"

#define SHOWN_LINES 40

struct listing {
    uint32_t lines;
};

static void say(void *context, const char *line)
{
    struct listing *l = context;
    if (l->lines < SHOWN_LINES)
        kprintf("  %s\n", line);
    else if (l->lines == SHOWN_LINES)
        kprintf("  ... (more; the counts below are complete)\n");
    l->lines++;
}

struct mounted_check {
    struct exfat_fsck_report *report;
    struct listing *listing;
};

static int check_mounted(struct filesystem *fs, void *arg)
{
    struct mounted_check *c = arg;
    return exfat_fsck(fs, c->report, say, c->listing);
}

static void summary(const struct exfat_fsck_report *r)
{
    kprintf("  %u folder%s, %u file%s; %u clusters used, %u free\n", r->directories,
            r->directories == 1 ? "" : "s", r->files, r->files == 1 ? "" : "s",
            r->used_clusters, r->free_clusters);
    struct { uint32_t n; const char *what; } counts[] = {
        { r->bad_checksums, "entry set(s) with a wrong checksum" },
        { r->bad_sizes, "file(s) whose valid length is past their size" },
        { r->bad_chains, "damaged cluster chain(s)" },
        { r->cross_links, "file(s) using clusters another file uses" },
        { r->lost_clusters, "lost cluster(s) (used, but no file owns them)" },
        { r->used_but_free, "cluster(s) in use but marked free" },
        { r->stray_entries, "stray entr(ies) that belong to no file" },
        { r->duplicate_sets, "file(s) in their folder twice (a replace cut off)" },
        { r->not_understood, "thing(s) the repair won't touch" },
    };
    for (size_t i = 0; i < sizeof counts / sizeof counts[0]; i++)
        if (counts[i].n > 0)
            kprintf("  %u %s\n", counts[i].n, counts[i].what);
    if (r->percent_wrong)
        kprintf("  the boot sector's \"percent in use\" is wrong (%u%%, really %u%%)\n",
                r->percent_on_disk, r->percent_real);
    if (r->media_failure)
        kprintf("  the volume says its disk has reported media failures\n");
}

/* The exFAT check, mounted (at `path`) or on its device `name`. */
static void check_only(const char *name, const char *path, bool mounted)
{
    struct exfat_fsck_report *r = kzalloc(sizeof *r);
    if (r == NULL)
        return;
    struct listing listing = { 0 };
    kprintf("Checking %s (exFAT, %s)...\n", mounted ? path : name, name);
    int err;
    if (mounted) {
        struct mounted_check c = { r, &listing };
        err = vfs_with_filesystem(path, check_mounted, &c);
    } else {
        struct block_device *dev = block_get(name);
        err = dev == NULL ? -ENODEV : exfat_fsck_device(dev, false, r, say, &listing);
        block_put(dev);
    }
    if (err < 0) {
        kprintf("fsck: %s: %s\n", name, error_name(err));
        kfree(r);
        return;
    }
    summary(r);
    uint32_t problems = exfat_fsck_problems(r);
    if (problems == 0 && !r->marked_dirty)
        kprintf("  No problems found.\n");
    else if (problems == 0)
        kprintf("  No problems found, but it is marked as not unmounted cleanly, so it mounts\n"
                "  read-only. 'fsck %s repair' (root) clears the mark.\n", name);
    else
        kprintf("  %s'fsck %s repair' (root) repairs it.\n",
                r->marked_dirty ? "It is marked as not unmounted cleanly. " : "", name);
    kfree(r);
}

/* Tests only: called between unmounting and claiming the device. */
static void (*after_unmount)(const char *name);

void fsck_test_after_unmount(void (*hook)(const char *name))
{
    after_unmount = hook;
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool fsck_test_after_unmount_disarm(void)
{
    bool was = after_unmount != NULL;
    after_unmount = NULL;
    return was;
}

/* May `dev` (held) be written by a repair? NULL, or why not. The reason
 * is copied into reason[size]: once the reference is given back, a USB
 * stick pulled out meanwhile takes its device (and the text) with it.
 * The NVMe SSD never; a read-only device (a USB drive without usbdisk=rw,
 * the boot stick's own partitions, a failing disk) never. */
static const char *refusal_of(struct block_device *dev, char *reason, size_t size)
{
    return fsck_refusal(dev, reason, size);
}

const char *fsck_refusal(struct block_device *dev, char *reason, size_t size)
{
    if (dev == NULL)
        return "no such device";
    /* The disk itself, through any stacking (audit 13: an encrypted
     * volume has no parent; its `below` leads to the disk). */
    struct block_device *disk = block_physical_disk(dev);
    if (disk != NULL && disk->bus == BLOCK_BUS_NVME)
        return "it is on the NVMe SSD, which Kovalen never repairs (Windows' disk: use "
               "chkdsk there)";
    if (dev->read_only) {
        strlcpy(reason, dev->read_only_reason[0] ? dev->read_only_reason
                                                 : "the device is read-only", size);
        return reason;
    }
    return NULL;
}

bool fsck_repair_should_stop(void *unused)
{
    (void)unused;
    return power_shutting_down();
}

static void say_refusal(const char *name, const char *refusal, bool found)
{
    kprintf("fsck: can't repair %s: %s\n", name, refusal);
    if (found && strncmp(name, "usb", 3) == 0)
        kprintf("  (USB drives are written only with the boot option usbdisk=rw: the boot "
                "menu entry \"rescue console, writing to USB disks\")\n");
    else if (found && strncmp(name, "sata", 4) == 0)
        kprintf("  (SATA disks are written only with the boot option sata=rw)\n");
}

static void repair_held(const char *name, const char *path, bool mounted, uint64_t plug);

/* Unmount, claim, repair, give back, mount again. */
static void repair(const char *name, const char *path, bool mounted)
{
    /* What may be written at all. */
    storage_lock();
    struct block_device *dev = block_get(name);
    char reason[sizeof dev->read_only_reason] = "";
    const char *refusal = refusal_of(dev, reason, sizeof reason);
    bool found = dev != NULL;
    uint64_t plug = dev != NULL ? dev->plug : 0;    /* which device this is */
    block_put(dev);
    dev = NULL;
    storage_unlock();
    if (refusal != NULL) {
        say_refusal(name, refusal, found);
        return;
    }
    /* The shutdown waits for a repair to end (shell/power.h): one is
     * never cut off by the disks being switched off under it. */
    int hold = power_hold("fsck repair");
    if (hold < 0) {
        kprintf("fsck: %s\n", hold == -ESHUTTINGDOWN ? "the computer is shutting down; nothing was "
                "repaired" : "too much disk work at once; try again later");
        return;
    }
    repair_held(name, path, mounted, plug);
    power_release(hold);
}

/* repair's work, with the power hold taken. */
static void repair_held(const char *name, const char *path, bool mounted, uint64_t plug)
{
    struct cred me = cred_current();
    char reason[sizeof ((struct block_device *)0)->read_only_reason] = "";
    const char *refusal;
    struct block_device *dev;

    /* Unmounted first; the shell steps out of it. */
    char saved_cwd[FILE_PATH_MAX];
    strlcpy(saved_cwd, shell_cwd(), sizeof saved_cwd);
    if (mounted) {
        size_t length = strlen(path);
        bool inside = strncmp(saved_cwd, path, length) == 0 &&
                      (saved_cwd[length] == '/' || saved_cwd[length] == '\0');
        if (inside)
            shell_set_cwd("/");
        int err = storage_unmount(path);
        if (err < 0) {
            if (inside)
                shell_set_cwd(saved_cwd);
            if (err == -EBUSY)
                kprintf("fsck: %s is in use (a program has files open there); close them, "
                        "then repair\n", path);
            else
                kprintf("fsck: can't unmount %s: %s\n", path, error_name(err));
            return;
        }
        kprintf("Unmounted %s to repair it.\n", path);
    }
    if (after_unmount != NULL)
        after_unmount(name);

    /* Looked up again by its name: it must be the same device (a stick
     * swapped meanwhile has another plug number), and may still be
     * written - the same checks as above, again. Claimed: nothing mounts
     * it, formats it or changes its partitions while it is repaired. */
    struct exfat_fsck_report *r = kzalloc(sizeof *r);
    struct listing listing = { 0 };
    storage_lock();
    dev = block_get(name);
    bool other = dev != NULL && dev->plug != plug;
    refusal = other || dev == NULL ? NULL : refusal_of(dev, reason, sizeof reason);
    struct block_device *disk = dev == NULL ? NULL : dev->parent ? dev->parent : dev;
    int err = other ? -ESTALE : refusal != NULL ? -EROFS : r == NULL ? -ENOMEM :
              dev == NULL ? -ENODEV : block_in_use(dev) ? -EBUSY : block_claim(disk);
    storage_unlock();
    if (other) {
        kprintf("fsck: %s is not the device that was unmounted (another one was plugged in "
                "under its name meanwhile): not repaired, and not mounted again\n", name);
        mounted = false;
    } else if (refusal != NULL) {
        say_refusal(name, refusal, true);
    }
    if (err == 0) {
        kprintf("Repairing %s (exFAT)...\n", name);
        security_event(SECURITY_EVENT_RECOVERY, me.uid, 0, name, "fsck repair %s: started",
                       name);
        err = exfat_fsck_device_ex(dev, true, r, say, &listing, fsck_repair_should_stop, NULL);
        block_unclaim(disk);
    } else if (err == -EBUSY) {
        kprintf("fsck: %s is busy (mounted again, or being changed by the Disks app)\n", name);
    }
    block_put(dev);

    if (r != NULL && err == 0) {
        summary(r);
        if (r->refused[0] != '\0')
            kprintf("  Not repaired: %s.\n", r->refused);
        else if (r->dirty_cleared && r->repaired == 0)
            kprintf("  Nothing was damaged: only the mark was cleared. It is clean now.\n");
        else if (r->dirty_cleared)
            kprintf("  Repaired (%u fix%s); it is clean now and marked so.\n", r->repaired,
                    r->repaired == 1 ? "" : "es");
        else
            kprintf("  No problems found; nothing was written.\n");
    } else if (r != NULL && err == -ECANCELED) {
        kprintf("fsck: the computer is shutting down: the repair of %s stopped after %u "
                "fix%s. What it fixed is written; %s stays marked as not unmounted cleanly "
                "(it mounts read-only): repair it again.\n", name, r->repaired,
                r->repaired == 1 ? "" : "es", name);
    } else if (err < 0 && err != -EBUSY && err != -ESTALE && err != -EROFS) {
        kprintf("fsck: repairing %s failed: %s (it stays marked as not unmounted cleanly)\n",
                name, error_name(err));
    }
    if (r != NULL)
        security_event(SECURITY_EVENT_RECOVERY, me.uid, 0, name,
                       "fsck repair %s: %s, %u fixes%s%s", name,
                       err == -ECANCELED ? "stopped by the shutdown"
                       : err < 0 ? error_name(err) : r->refused[0] ? "refused" : "done",
                       r->repaired, r->refused[0] ? ": " : "", r->refused);
    kfree(r);

    /* Back where it was - not while the computer shuts down: the volumes
     * are being unmounted, and one mounted now would be cut dirty. */
    if (mounted && power_shutting_down()) {
        kprintf("fsck: %s is not mounted again: the computer is shutting down.\n", name);
    } else if (mounted) {
        char where[FILE_PATH_MAX];
        int again = storage_mount_named_at(name, path, where);
        struct fs_info info;
        if (again < 0) {
            kprintf("fsck: can't mount %s again at %s: %s\n", name, path, error_name(again));
        } else {
            bool ro = vfs_statfs(where, &info) == 0 && info.read_only;
            kprintf("%s mounted again at %s%s.\n", name, where, ro ? ", read-only" : "");
            if (strcmp(saved_cwd, shell_cwd()) != 0)
                shell_set_cwd(saved_cwd);
        }
    }
}

bool fsck_exfat(const char *where, bool want_repair)
{
    char name[BLOCK_NAME_MAX] = "";
    char *path = kmalloc(FILE_PATH_MAX);
    if (path == NULL)
        return true;
    bool mounted = false;
    const char *kind = NULL;

    /* A device, by name? */
    storage_lock();
    struct block_device *dev = block_get(where);
    if (dev != NULL) {
        strlcpy(name, dev->name, sizeof name);
        mounted = storage_mount_point(dev, path) == 0;
        if (!mounted)
            kind = storage_kind(dev, NULL);
    }
    bool bitlocker = dev != NULL && !mounted && kind == NULL && storage_is_bitlocker(dev);
    block_put(dev);
    storage_unlock();

    struct fs_info info;
    if (name[0] == '\0') {
        /* A folder: only an exFAT volume mounted exactly there is ours. */
        if (shell_path(where, path) < 0 || vfs_mounted_at(path) == NULL ||
            vfs_statfs(path, &info) < 0 || strcmp(info.type, "exfat") != 0 ||
            info.device[0] == '\0') {
            kfree(path);
            return false;
        }
        strlcpy(name, info.device, sizeof name);
        mounted = true;
        kind = "exFAT";
    } else if (mounted) {
        if (vfs_statfs(path, &info) < 0) {
            kprintf("fsck: %s: can't read the volume\n", name);
            kfree(path);
            return true;
        }
        if (strcmp(info.type, "exfat") != 0) {
            if (strcmp(info.type, "fat32") == 0 || strcmp(info.type, "fat16") == 0 ||
                strcmp(info.type, "fat12") == 0 || strcmp(info.type, "ext4") == 0) {
                /* FAT or ext4, mounted: files.c checks it by its folder. */
                char line[FILE_PATH_MAX + 16];
                ksnprintf(line, sizeof line, "\"%s\"%s", path, want_repair ? " repair" : "");
                kfree(path);
                cmd_fsck(line);
                return true;
            }
            kprintf("fsck: %s holds %s, which Kovalen only reads; check it on Windows "
                    "(chkdsk)\n", name, info.type);
            kfree(path);
            return true;
        }
        kind = "exFAT";
    }
    if (kind == NULL || strcmp(kind, "exFAT") != 0) {
        if (kind != NULL && (strncmp(kind, "FAT", 3) == 0 || strcmp(kind, "ext4") == 0))
            kprintf("fsck: %s is %s and not mounted: 'mount %s' first, then 'fsck %s'\n",
                    name, kind, name, name);
        else if (kind != NULL)
            kprintf("fsck: %s holds %s, which Kovalen only reads; check it on Windows "
                    "(chkdsk)\n", name, kind);
        else if (bitlocker)
            kprintf("fsck: %s is BitLocker-protected (Windows' encryption): check it on "
                    "Windows\n", name);
        else
            kprintf("fsck: %s holds no FAT, exFAT or ext4 volume\n", name);
        kfree(path);
        return true;
    }
    if (want_repair && !shell_is_root())
        kprintf("fsck: only root repairs volumes ('sudo fsck %s repair')\n", name);
    else if (want_repair)
        repair(name, path, mounted);
    else
        check_only(name, path, mounted);
    kfree(path);
    return true;
}
