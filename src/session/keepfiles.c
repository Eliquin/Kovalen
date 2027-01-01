/*
 * keepfiles.c - "Keep your files on this stick?" (keepfiles.h): which
 * stick, how much room, the choice, and the setup - a DISK_OP_CREATE job
 * of the disk manager, then vault_setup, in a thread of its own.
 */
#include "session/keepfiles.h"
#include "session/vault.h"
#include "session/homes.h"
#include "session/session.h"
#include "block/block.h"
#include "block/bootdisk.h"
#include "block/ptable.h"
#include "block/crypt.h"
#include "fs/diskman.h"
#include "proc/accounts.h"
#include "proc/cred.h"
#include "boot/boot_info.h"
#include "sched/thread.h"
#include "sync/mutex.h"
#include "mm/kheap.h"
#include "lib/crc32.h"
#include "lib/sha256.h"                 /* secure_zero */
#include "lib/string.h"
#include "lib/format.h"
#include "lib/path_join.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include <stdarg.h>

#define MAX_DEVICES     64
#define MARKER_MAGIC    "KOVALEN-KEEPFILES"         /* 17 bytes + NUL */
#define MARKER_VERSION  1u
#define MARKER_NEVER    1u
#define JOB_POLL_MS     100
#define JOB_WAIT_MS     (10ull * 60 * 1000)

static struct mutex lock = MUTEX_INIT(lock, "keepfiles");
static bool asked_this_boot;            /* "not now", or a setup began      */
static bool running;                    /* the setup thread                 */
static bool test_mode;
static struct disk_keep_status status;  /* the last setup's                 */

/* The setup thread's orders (lock held to change). */
static struct {
    uint64_t sectors;
    bool     use_existing;
    char     device[BLOCK_NAME_MAX];    /* `homes setup DEVICE`: that one   */
    char     password[ACCOUNT_PASSWORD_MAX + 1];
} order;

void keepfiles_test_mode(bool on)
{
    mutex_lock(&lock);
    test_mode = on;
    asked_this_boot = false;
    mutex_unlock(&lock);
}

/* The smallest partition offered (tests: their RAM sticks are small). */
static uint64_t min_sectors(void)
{
    mutex_lock(&lock);
    bool test = test_mode;
    mutex_unlock(&lock);
    return test ? KEEPFILES_TEST_MIN_SECTORS : KEEPFILES_MIN_SECTORS;
}

uint64_t keepfiles_marker_sector(uint64_t disk_sectors)
{
    return disk_sectors > 34 ? disk_sectors - 34 : 0;
}

/* ------------------------------------------------------------ the plan -- */

/* What this computer allows now: the boot stick (held), its table read. */
struct plan {
    struct block_device *disk;
    struct ptable       *t;
    uint32_t state, flags;
    char     why[160];
    uint64_t free_start, free_sectors;
    uint32_t existing_number;
    uint64_t existing_start, existing_sectors;
    char     device[BLOCK_NAME_MAX];
    char     existing_what[48];
    bool     marker_place;              /* the marker's sector may be written */
};

static void plan_drop(struct plan *p)
{
    if (p->t != NULL) {
        ptable_free(p->t);
        kfree(p->t);
    }
    if (p->disk != NULL)
        block_put(p->disk);
    p->t = NULL;
    p->disk = NULL;
}

static void why(struct plan *p, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    kvsnprintf(p->why, sizeof p->why, format, args);
    va_end(args);
}

static bool stick_bus(const struct block_device *disk)
{
    if (disk->bus == BLOCK_BUS_USB)
        return true;
    mutex_lock(&lock);
    bool memory = test_mode && disk->bus == BLOCK_BUS_MEMORY;
    mutex_unlock(&lock);
    return memory;
}

/* The one whole disk Kovalen started from, on USB (held), or NULL with
 * the reason. Never an NVMe SSD. */
static struct block_device *find_stick(struct plan *p)
{
    struct block_device **devices = kmalloc(MAX_DEVICES * sizeof *devices);
    if (devices == NULL) {
        why(p, "Out of memory.");
        return NULL;
    }
    size_t count = block_get_all(devices, MAX_DEVICES);
    struct block_device *stick = NULL;
    size_t sticks = 0;
    for (size_t i = 0; i < count; i++) {
        struct block_device *d = devices[i];
        if (d->parent != NULL || d->boot_end == 0 || d->unregistered || d->detached ||
            d->bus == BLOCK_BUS_NVME || !stick_bus(d))
            continue;
        sticks++;
        if (stick == NULL) {
            stick = d;
            block_hold(d);
        }
    }
    block_put_all(devices, count);
    kfree(devices);
    if (sticks > 1) {
        block_put(stick);
        why(p, "Two sticks look like the one Kovalen started from (written from the same "
               "image). Take out the other one.");
        return NULL;
    }
    if (stick == NULL)
        why(p, "Kovalen didn't start from a USB stick here (a CD or DVD, a disk image, or "
               "a stick Kovalen can't tell).");
    return stick;
}

/* The marker's bytes for a stick with this disk GUID. */
static void marker_make(uint8_t *s, const uint8_t guid[16])
{
    memset(s, 0, SECTOR_SIZE);
    memcpy(s, MARKER_MAGIC, sizeof MARKER_MAGIC);
    s[24] = MARKER_VERSION;
    s[28] = MARKER_NEVER;
    memcpy(s + 32, guid, 16);
    uint32_t crc = crc32(0, s, 48);
    memcpy(s + 48, &crc, 4);
}

static bool marker_says_never(const uint8_t *s, const uint8_t guid[16])
{
    uint8_t want[SECTOR_SIZE];
    marker_make(want, guid);
    return memcmp(s, want, SECTOR_SIZE) == 0;
}

static bool marker_is_ours(const uint8_t *s)
{
    return memcmp(s, MARKER_MAGIC, sizeof MARKER_MAGIC) == 0;
}

/* Is sector `at` after the boot partitions and outside every entry? */
static bool outside_partitions(const struct plan *p, uint64_t at)
{
    if (at == 0 || at < p->disk->boot_end || at >= p->disk->sectors)
        return false;
    for (size_t i = 0; i < p->t->count; i++) {
        const struct pt_entry *e = &p->t->e[i];
        if (at >= e->start && at < e->start + e->sectors)
            return false;
    }
    /* Not where the GPT's backup array goes at the stick's end (before
     * the first change it sits at the image's end, inside the boot area
     * or right after it: a MiB away at least). */
    uint64_t array = ((uint64_t)p->t->entry_count * p->t->entry_size + SECTOR_SIZE - 1) /
                     SECTOR_SIZE;
    return at + 1 + array < p->disk->sectors && at >= p->disk->boot_end + PT_ALIGN;
}

static void describe_existing(struct plan *p, const struct pt_entry *e)
{
    struct disk_layout *l = kmalloc(sizeof *l);
    if (l != NULL && diskman_layout(p->disk->name, l) == 0) {
        for (uint32_t i = 0; i < l->info.partition_count && i < DISK_PART_MAX; i++) {
            const struct disk_part *d = &l->parts[i];
            if (d->number != e->number || d->start != e->start)
                continue;
            const char *fs = d->fs == DISK_FS_FAT32 ? "FAT32" : d->fs == DISK_FS_EXFAT ? "exFAT"
                           : d->fs == DISK_FS_NTFS ? "NTFS" : d->fs == DISK_FS_EXT4 ? "ext4"
                           : d->fs == DISK_FS_NONE ? "empty or unknown" : "data";
            if (d->label[0] != '\0')
                ksnprintf(p->existing_what, sizeof p->existing_what, "%s \"%s\"", fs,
                          d->label);
            else
                strlcpy(p->existing_what, fs, sizeof p->existing_what);
        }
    }
    kfree(l);
    if (p->existing_what[0] == '\0')
        ptable_type_name(p->t, e, p->existing_what, sizeof p->existing_what);
}

static void plan_make(struct plan *p)
{
    memset(p, 0, sizeof *p);
    p->state = DISK_KEEP_NONE;
    if (boot_cmdline_has("rescue") || session_rescue_active()) {
        why(p, "Not in the rescue console.");
        return;
    }
    p->disk = find_stick(p);
    if (p->disk == NULL)
        return;
    if (vault_scan()) {
        struct vault_status v;
        vault_get_status(&v);
        p->state = DISK_KEEP_DONE;
        strlcpy(p->device, v.device, sizeof p->device);
        why(p, "Your files are kept encrypted on %s already.", v.device[0] ? v.device : "a disk");
        return;
    }
    p->t = kzalloc(sizeof *p->t);
    if (p->t == NULL || ptable_read(p->disk, p->t) < 0) {
        why(p, "Out of memory.");
        return;
    }
    if (p->t->kind != PT_GPT) {
        why(p, "This stick has Kovalen's older layout (MBR). Write the current Kovalen image "
               "to it to keep files on it.");
        return;
    }
    if (!ptable_editable(p->t)) {
        why(p, "The stick's partition table can't be changed: %s.",
            p->t->note[0] ? p->t->note : "it is damaged");
        return;
    }

    /* The marker ("don't ask again"). */
    uint64_t at = keepfiles_marker_sector(p->disk->sectors);
    p->marker_place = outside_partitions(p, at);
    uint8_t *s = kmalloc(SECTOR_SIZE);
    if (s != NULL && p->marker_place && block_read(p->disk, at, 1, s) == 0 &&
        marker_says_never(s, p->t->disk_guid))
        p->flags |= DISK_KEEP_DECLINED;
    kfree(s);

    /* Started without usbdisk=rw, the stick is read-only but for its own
     * space after the boot partitions - the block layer's one exception
     * (block_own_space), which is all this needs. */
    if (p->disk->read_only && !block_own_space_active(p->disk)) {
        p->flags |= DISK_KEEP_READ_ONLY;
        if (p->disk->boot_gate)
            why(p, "The stick stays read-only: another disk looks just like it, so Kovalen "
                   "can't be sure it is the one it started from.");
        else
            why(p, "The stick can't be written (%s).",
                p->disk->read_only_reason[0] ? p->disk->read_only_reason : "read-only");
    }

    /* A partition after the boot partitions already: that one, or none. */
    const struct pt_entry *after = NULL;
    size_t count = 0;
    for (size_t i = 0; i < p->t->count; i++) {
        const struct pt_entry *e = &p->t->e[i];
        if (!e->extended && e->start >= p->disk->boot_end) {
            count++;
            after = e;
        }
    }
    if (count > 1) {
        p->flags &= ~DISK_KEEP_READ_ONLY;
        why(p, "The stick has more than one partition after its boot partitions; 'homes "
               "setup PARTITION' sets up one of them.");
        return;
    }
    if (count == 1) {
        if (after->bad) {
            why(p, "The partition after the boot partitions lies outside the stick.");
            return;
        }
        p->existing_number = after->number;
        p->existing_start = after->start;
        p->existing_sectors = after->sectors;
        /* A device name, checked like a path: a cut one could name
         * another partition. */
        if (path_join(p->device, sizeof p->device, "%sp%u", p->disk->name, after->number) < 0) {
            why(p, "The stick's partition has too long a name.");
            return;
        }
        struct block_device *dev = block_get(p->device);
        bool ready = false;
        uint8_t id[16];
        if (dev != NULL && crypt_probe(dev, &ready, id) && ready) {
            block_put(dev);
            p->state = DISK_KEEP_DONE;
            why(p, "%s holds encrypted homes already (they open at the next login).",
                p->device);
            return;
        }
        if (dev != NULL && (block_in_use(dev) || block_claimed(dev)))
            p->flags |= DISK_KEEP_IN_USE;
        if (dev != NULL)
            block_put(dev);
        char name[PT_NAME_UNITS * 3 + 1];
        ptable_entry_name(after, name, sizeof name);
        if (strcmp(name, KEEPFILES_PART_NAME) == 0)
            p->flags |= DISK_KEEP_UNFINISHED;
        describe_existing(p, after);
        if (after->sectors < min_sectors()) {
            why(p, "%s, after the boot partitions, is smaller than %lu MiB.", p->device,
                (unsigned long)(min_sectors() / 2048));
            return;
        }
        p->state = DISK_KEEP_EXISTING;
        return;
    }

    /* The free space after the boot partitions: the biggest gap there,
     * its start rounded up to a whole MiB (the disk manager's rule), its
     * end kept before the "don't ask again" sector. The gap right after
     * the ISO's last partition usually starts before boot_end (which
     * covers the image's tail, its first GPT backup included). */
    uint64_t limit = keepfiles_marker_sector(p->disk->sectors);
    struct pt_gap gaps[32];
    size_t n = ptable_gaps(p->t, gaps, 32);
    for (size_t i = 0; i < n; i++) {
        uint64_t start = gaps[i].start, end = gaps[i].start + gaps[i].sectors;
        if (start < p->disk->boot_end)
            start = p->disk->boot_end;
        start = (start + PT_ALIGN - 1) / PT_ALIGN * PT_ALIGN;
        if (end > limit)
            end = limit;
        if (start >= end)
            continue;
        uint64_t room = (end - start) / PT_ALIGN * PT_ALIGN;
        if (room > p->free_sectors) {
            p->free_start = start;
            p->free_sectors = room;
        }
    }
    if (!ptable_has_free_entry(p->t)) {
        why(p, "The stick's partition table has no free entry.");
        return;
    }
    if (p->free_sectors < min_sectors()) {
        p->flags &= ~DISK_KEEP_READ_ONLY;
        why(p, "Only %lu MiB are free after the boot partitions; %lu MiB are needed.",
            (unsigned long)(p->free_sectors / 2048),
            (unsigned long)(min_sectors() / 2048));
        return;
    }
    p->state = DISK_KEEP_FREE;
}

/* ------------------------------------------------------------- asking -- */

void keepfiles_info(struct disk_keep_info *out, const struct cred *who, bool at_login)
{
    memset(out, 0, sizeof *out);
    struct plan p;
    plan_make(&p);
    out->state = p.state;
    out->flags = p.flags;
    if (p.disk != NULL) {
        strlcpy(out->disk, p.disk->name, sizeof out->disk);
        out->disk_sectors = p.disk->sectors;
    }
    strlcpy(out->device, p.device, sizeof out->device);
    out->free_start = p.free_start;
    out->free_sectors = p.free_sectors;
    out->min_sectors = min_sectors();
    out->existing_sectors = p.existing_sectors;
    strlcpy(out->existing_what, p.existing_what, sizeof out->existing_what);
    strlcpy(out->why, p.why, sizeof out->why);
    plan_drop(&p);

    mutex_lock(&lock);
    bool asked = asked_this_boot, busy = running;
    mutex_unlock(&lock);
    if (busy)
        out->flags |= DISK_KEEP_RUNNING;
    bool offerable = out->state == DISK_KEEP_FREE ||
                     (out->state == DISK_KEEP_EXISTING && (out->flags & DISK_KEEP_UNFINISHED));
    const char *not_asked = !cred_is_root(who) ? "not root"
                          : !offerable ? (out->why[0] ? out->why : "nothing to set up")
                          : (out->flags & DISK_KEEP_READ_ONLY) ? out->why
                          : (out->flags & DISK_KEEP_DECLINED) ? "root asked not to be asked again"
                          : (out->flags & DISK_KEEP_IN_USE) ? "the partition is in use"
                          : asked ? "root said \"not now\" during this boot"
                          : busy ? "a setup is running" : NULL;
    if (not_asked == NULL)
        out->flags |= DISK_KEEP_ASK;
    if (at_login) {
        if (not_asked == NULL && out->state == DISK_KEEP_FREE)
            klog_info("Keep files: offered at root's login (%s: %lu MiB free after the boot "
                      "partitions)", out->disk, (unsigned long)(out->free_sectors / 2048));
        else if (not_asked == NULL)
            klog_info("Keep files: offered at root's login (%s: finish the setup cut short)",
                      out->device);
        else
            klog_info("Keep files: not offered at root's login: %s", not_asked);
    }
}

static int write_marker(bool never)
{
    struct plan p;
    plan_make(&p);
    int err = 0;
    if (p.disk == NULL || p.t == NULL || p.t->kind != PT_GPT)
        err = -ENODEV;
    else if (p.disk->read_only && !block_own_space_active(p.disk))
        err = -EROFS;
    else if (!p.marker_place)
        err = -ENOSPC;
    uint64_t at = p.disk != NULL ? keepfiles_marker_sector(p.disk->sectors) : 0;
    uint8_t *s = kmalloc(2 * SECTOR_SIZE);
    if (err == 0 && s == NULL)
        err = -ENOMEM;
    if (err == 0 && !never) {
        /* Only a marker of ours is cleared. */
        err = block_read(p.disk, at, 1, s);
        if (err == 0 && !marker_is_ours(s)) {
            kfree(s);
            plan_drop(&p);
            return 0;
        }
    }
    if (err == 0) {
        if (never)
            marker_make(s, p.t->disk_guid);
        else
            memset(s, 0, SECTOR_SIZE);
        err = block_write(p.disk, at, 1, s);
        if (err == 0)
            err = block_sync(p.disk);
        if (err == 0)
            err = block_read_device(p.disk, at, 1, s + SECTOR_SIZE);
        if (err == 0 && memcmp(s, s + SECTOR_SIZE, SECTOR_SIZE) != 0)
            err = -EIO;
    }
    if (err == 0)
        klog_info("Keep files: %s (sector %lu of %s, outside every partition)",
                  never ? "root asked not to be asked again" : "root will be asked again",
                  (unsigned long)at, p.disk->name);
    else
        klog_warn("Keep files: can't note root's choice on the stick (%s)", error_name(err));
    kfree(s);
    plan_drop(&p);
    return err;
}

int keepfiles_choose(uint32_t choice, const struct cred *who)
{
    if (who->agent != 0)            /* the person's (docs/AGENTS.md); the
                                     * agent gate shuts SYS_DISK too */
        return -EACCES;
    if (!cred_is_root(who))
        return -EPERM;
    switch (choice) {
    case DISK_KEEP_NOT_NOW:
        mutex_lock(&lock);
        asked_this_boot = true;
        mutex_unlock(&lock);
        klog_info("Keep files: not now (asked again at the next start)");
        return 0;
    case DISK_KEEP_NEVER: {
        mutex_lock(&lock);
        asked_this_boot = true;
        mutex_unlock(&lock);
        return write_marker(true);
    }
    case DISK_KEEP_ASK_AGAIN:
        return write_marker(false);
    default:
        return -EINVAL;
    }
}

/* ------------------------------------------------------------ setting up -- */

static void say(keepfiles_progress progress, void *arg, const char *format, ...)
{
    char line[200];
    va_list args;
    va_start(args, format);
    kvsnprintf(line, sizeof line, format, args);
    va_end(args);
    klog_info("Keep files: %s", line);
    if (progress != NULL)
        progress(line, arg);
}

/* The new partition, by the disk manager's job (as `disk create`). */
static int make_partition(const struct plan *p, uint64_t sectors, char *device_out,
                          keepfiles_progress progress, void *arg)
{
    static const uint8_t linux_data[16] = DISK_GUID_LINUX_DATA;
    struct disk_request *r = kzalloc(sizeof *r);
    if (r == NULL)
        return -ENOMEM;
    r->op = DISK_OP_CREATE;
    /* The desktop mounts the stick's EFI boot partition (read-only, at
     * /disk); the disk manager makes a partition only on a disk with
     * nothing mounted. In the FREE state nothing lies after the boot
     * partitions, so all that is unmounted here is a boot partition,
     * which only ever is read - and UNMOUNT_BOOT_ONLY makes the disk
     * manager hold to that: anything else mounted refuses the job before
     * anything is unmounted (keepfiles_test.c). */
    r->flags = DISK_REQ_UNMOUNT_FIRST | DISK_REQ_UNMOUNT_BOOT_ONLY;
    strlcpy(r->disk, p->disk->name, sizeof r->disk);
    r->start = p->free_start;
    r->sectors = sectors;
    memcpy(r->type_guid, linux_data, 16);
    strlcpy(r->name, KEEPFILES_PART_NAME, sizeof r->name);
    say(progress, arg, "Making a partition of %lu MiB on %s, after its boot partitions...",
        (unsigned long)(sectors / 2048), p->disk->name);
    struct cred root = CRED_ROOT;
    uint64_t id = 0;
    char reply[sizeof r->reply];
    int err = diskman_start(r, &root, &id, reply, sizeof reply);
    kfree(r);
    if (err < 0) {
        say(progress, arg, "The disk manager refused: %s", reply[0] ? reply : error_name(err));
        return err;
    }
    struct disk_job job;
    err = diskman_wait(id, JOB_WAIT_MS, &job);
    if (err < 0)
        return err;
    if (job.state != DISK_JOB_DONE) {
        say(progress, arg, "%s", job.message[0] ? job.message : "The partition was not made.");
        return job.result < 0 ? job.result : -EIO;
    }
    strlcpy(device_out, job.device, BLOCK_NAME_MAX);
    say(progress, arg, "%s", job.message);
    return 0;
}

int keepfiles_run(uint64_t sectors, bool use_existing, const char *root_password,
                  uint32_t rounds, char *device_out, char *recovery_out,
                  keepfiles_progress progress, void *arg)
{
    device_out[0] = '\0';
    if (account_check_password("root", root_password, NULL) != 0)
        return -EACCES;
    struct plan p;
    plan_make(&p);
    int err = 0;
    if (p.state == DISK_KEEP_DONE)
        err = -EEXIST;
    else if (p.disk == NULL || p.state == DISK_KEEP_NONE)
        err = -ENODEV;
    else if (p.flags & DISK_KEEP_READ_ONLY)
        err = -EROFS;
    else if (use_existing && p.state != DISK_KEEP_EXISTING)
        err = -ENODEV;
    else if (use_existing && (p.flags & DISK_KEEP_IN_USE))
        err = -EBUSY;
    else if (!use_existing && p.state != DISK_KEEP_FREE)
        err = -ENODEV;
    if (err == 0 && !use_existing) {
        if (sectors == 0)
            sectors = p.free_sectors;
        if (sectors % PT_ALIGN != 0)
            err = -EINVAL;
        else if (sectors < min_sectors() || sectors > p.free_sectors)
            err = -ENOSPC;
    }
    if (err == 0 && use_existing) {
        strlcpy(device_out, p.device, BLOCK_NAME_MAX);
        say(progress, arg, "Using %s (%lu MiB), after the boot partitions of %s...", p.device,
            (unsigned long)(p.existing_sectors / 2048), p.disk->name);
    } else if (err == 0) {
        err = make_partition(&p, sectors, device_out, progress, arg);
    }

    /* Once more, whatever the disk manager said: a partition of THIS
     * stick, after its boot partitions. */
    if (err == 0) {
        struct block_device *dev = block_get(device_out);
        if (dev == NULL)
            err = -ENODEV;
        else if (dev->parent != p.disk || dev->start < p.disk->boot_end ||
                 dev->parent->bus == BLOCK_BUS_NVME)
            err = -EPERM;
        if (dev != NULL)
            block_put(dev);
    }
    plan_drop(&p);
    mutex_lock(&lock);
    bool test = test_mode;
    mutex_unlock(&lock);
    /* (The tests' homes are in memory whatever disks the test machine
     * has: vault_test_setup, with the tests' PBKDF2 count.) */
    if (err == 0)
        err = test ? vault_test_setup(device_out, root_password, NULL, recovery_out, progress,
                                      arg)
                   : vault_setup(device_out, root_password, false, rounds, recovery_out,
                                 progress, arg);
    if (err < 0)
        klog_warn("Keep files: the setup stopped (%s)", error_name(err));
    else
        klog_ok("Keep files: done - the homes, the accounts and the settings are kept "
                "encrypted on %s", device_out);
    return err;
}

/* -------------------------------------------------- in the background -- */

static void heard(const char *line, void *arg)
{
    (void)arg;
    mutex_lock(&lock);
    strlcpy(status.phase, line, sizeof status.phase);
    if (status.step < 2 && (strncmp(line, "Making the encrypted", 20) == 0 ||
                            strncmp(line, "Using ", 6) == 0))
        status.step = 2;
    mutex_unlock(&lock);
}

static const char *failure_words(int err, bool named)
{
    if (named) {
        switch (err) {
        case -EACCES: return "That is not root's password. Nothing was changed.";
        case -EEXIST: return "The homes are encrypted already.";
        case -EROFS:  return "The partition is read-only. Nothing was changed.";
        case -EBUSY:  return "The partition is in use (mounted?): unmount it first, or "
                             "choose another.";
        case -ENOSPC: return "The partition is too small for what there is to move (and "
                             "the file system's journal).";
        case -EPERM:  return "That partition holds the boot files Kovalen starts from, or "
                             "is on the computer's own SSD: choose another.";
        default:      return NULL;
        }
    }
    switch (err) {
    case -EACCES:  return "That is not root's password. Nothing was changed.";
    case -EEXIST:  return "Your files are kept encrypted already.";
    case -EROFS:   return "The stick is read-only now. Nothing was changed.";
    case -EBUSY:   return "The stick is in use right now (a disk job, or the partition is "
                          "mounted). Try again in a moment.";
    case -ENOSPC:  return "There is not enough room for that.";
    case -ENODEV:  return "Nothing can be set up on this stick now.";
    case -EPERM:   return "That partition is not one Kovalen may use.";
    default:       return NULL;
    }
}

static int setup_thread(void *argument)
{
    (void)argument;
    char device[BLOCK_NAME_MAX];
    char key[CRYPT_RECOVERY_TEXT];
    mutex_lock(&lock);
    uint64_t sectors = order.sectors;
    bool existing = order.use_existing;
    char named[BLOCK_NAME_MAX];
    strlcpy(named, order.device, sizeof named);
    char *password = kmalloc(sizeof order.password);
    if (password != NULL)
        memcpy(password, order.password, sizeof order.password);
    secure_zero(order.password, sizeof order.password);
    mutex_unlock(&lock);

    device[0] = '\0';
    int err;
    if (password == NULL) {
        err = -ENOMEM;
    } else if (named[0] != '\0') {
        strlcpy(device, named, sizeof device);
        err = vault_setup(named, password, false, 0, key, heard, NULL);
    } else {
        err = keepfiles_run(sectors, existing, password, 0, device, key, heard, NULL);
    }
    if (password != NULL) {
        secure_zero(password, sizeof order.password);
        kfree(password);
    }
    char where[FILE_PATH_MAX];
    bool moved = err == 0 && homes_where(where, sizeof where) &&
                 strncmp(where, VAULT_PATH, strlen(VAULT_PATH)) == 0;
    mutex_lock(&lock);
    status.result = err;
    strlcpy(status.device, device, sizeof status.device);
    if (err == 0) {
        status.state = DISK_KEEP_FINISHED;
        status.step = 3;
        status.moved = moved;
        memcpy(status.recovery_key, key, sizeof status.recovery_key < sizeof key
                                         ? sizeof status.recovery_key : sizeof key);
        status.recovery_key[sizeof status.recovery_key - 1] = '\0';
        if (named[0] != '\0')
            ksnprintf(status.message, sizeof status.message,
                      moved ? "Done. The homes, the accounts, the settings and the logs are "
                              "now on %s, encrypted."
                            : "Done. From the next login the homes are on %s, encrypted.",
                      device);
        else
        ksnprintf(status.message, sizeof status.message,
                  moved ? "Done. Your files, settings and accounts are now kept on this "
                          "stick, encrypted (%s)."
                        : "Done. From your next login, your files, settings and accounts "
                          "are kept on this stick, encrypted (%s).", device);
    } else {
        status.state = DISK_KEEP_FAILED;
        const char *words = failure_words(err, named[0] != '\0');
        if (words != NULL)
            strlcpy(status.message, words, sizeof status.message);
        else if (named[0] != '\0')
            ksnprintf(status.message, sizeof status.message, "It stopped: %s (%s).",
                      status.phase, error_name(err));
        else
            ksnprintf(status.message, sizeof status.message, "It stopped: %s (%s). %s",
                      status.phase, error_name(err),
                      device[0] ? "Settings > Storage can finish it." : "");
    }
    running = false;
    mutex_unlock(&lock);
    secure_zero(key, sizeof key);
    return 0;
}

/*
 * Start the setup thread with its orders; `password` (root's, checked)
 * is wiped here whatever happens. `device` "": the boot stick's space.
 */
static int launch(uint64_t sectors, bool use_existing, const char *device, char *password)
{
    mutex_lock(&lock);
    if (running) {
        mutex_unlock(&lock);
        secure_zero(password, ACCOUNT_PASSWORD_MAX + 1);
        return -EBUSY;
    }
    running = true;
    asked_this_boot = true;
    memset(&status, 0, sizeof status);
    status.state = DISK_KEEP_WORKING;
    status.step = 1;
    strlcpy(status.phase, "Starting...", sizeof status.phase);
    order.sectors = sectors;
    order.use_existing = use_existing;
    strlcpy(order.device, device, sizeof order.device);
    memcpy(order.password, password, sizeof order.password);
    mutex_unlock(&lock);
    secure_zero(password, ACCOUNT_PASSWORD_MAX + 1);

    struct thread *t = thread_create("keep files", setup_thread, NULL);
    if (t == NULL) {
        mutex_lock(&lock);
        secure_zero(order.password, sizeof order.password);
        running = false;
        status.state = DISK_KEEP_FAILED;
        status.result = -ENOMEM;
        strlcpy(status.message, "Out of memory. Nothing was changed.", sizeof status.message);
        mutex_unlock(&lock);
        return -ENOMEM;
    }
    thread_detach(t);
    return 0;
}

/*
 * account_check_password's answer as the caller hears it: -EACCES for a
 * wrong password (and -ENOKEY, which answers a right password whose
 * account has no key - for root here, no different to the window),
 * -EAGAIN while root must wait after wrong ones, so the window can say
 * "wait" instead of "wrong password" (security review, 23 December 2026:
 * every error read as a wrong password), and -EIO when the account
 * service couldn't answer (-EHOSTDOWN, -ETIMEDOUT, anything else).
 */
int keepfiles_password_answer(int checked)
{
    if (checked == 0)
        return 0;
    if (checked == -EACCES || checked == -ENOKEY)
        return -EACCES;
    if (checked == -EAGAIN)
        return -EAGAIN;
    return -EIO;
}

/* Root's password from a request field of `size` bytes, checked.
 * 0, or keepfiles_password_answer's error (the copy wiped). */
static int root_password(const char *field, size_t size, char *out)
{
    size_t length = strnlen(field, size);
    if (length == 0 || length > ACCOUNT_PASSWORD_MAX)
        return -EACCES;
    memcpy(out, field, length);
    out[length] = '\0';
    int err = keepfiles_password_answer(account_check_password("root", out, NULL));
    if (err != 0)
        secure_zero(out, ACCOUNT_PASSWORD_MAX + 1);
    return err;
}

int keepfiles_start(const struct disk_keep_request *req, const struct cred *who)
{
    if (who->agent != 0)            /* as keepfiles_choose */
        return -EACCES;
    if (!cred_is_root(who))
        return -EPERM;
    /* reserved: 0 (APPS-SDK.md, "Reserved fields"; G4b: not looked at). */
    if (req->sectors % PT_ALIGN != 0 || req->use_existing > 1 || req->reserved != 0)
        return -EINVAL;
    mutex_lock(&lock);
    bool busy = running;
    mutex_unlock(&lock);
    if (busy)
        return -EBUSY;
    char password[ACCOUNT_PASSWORD_MAX + 1];
    int checked = root_password(req->password, sizeof req->password, password);
    if (checked < 0)
        return checked;
    /* A quick look before going to the background (the thread looks
     * again). */
    struct plan p;
    plan_make(&p);
    int err = 0;
    if (p.state == DISK_KEEP_DONE)
        err = -EEXIST;
    else if (p.state == DISK_KEEP_NONE)
        err = -ENODEV;
    else if (p.flags & DISK_KEEP_READ_ONLY)
        err = -EROFS;
    else if (req->use_existing ? p.state != DISK_KEEP_EXISTING : p.state != DISK_KEEP_FREE)
        err = -ENODEV;
    else if (!req->use_existing && req->sectors != 0 &&
             (req->sectors < min_sectors() || req->sectors > p.free_sectors))
        err = -ENOSPC;
    plan_drop(&p);
    if (err < 0) {
        secure_zero(password, sizeof password);
        return err;
    }

    return launch(req->sectors, req->use_existing != 0, "", password);
}

/*
 * `homes setup DEVICE` (DISK_HOMES_SETUP): the encrypted volume on a
 * partition the caller names, in the same background job (and status)
 * as the stick's. The quick checks here say why at once; vault_setup
 * checks everything again against the disk as it is then.
 */
int keepfiles_setup_partition(const struct disk_homes_request *req, const struct cred *who)
{
    if (who->agent != 0)
        return -EACCES;
    if (!cred_is_root(who))
        return -EPERM;
    if (req->reserved != 0 || memchr(req->device, '\0', sizeof req->device) == NULL ||
        req->device[0] == '\0' || memchr(req->password, '\0', sizeof req->password) == NULL)
        return -EINVAL;
    mutex_lock(&lock);
    bool busy = running;
    mutex_unlock(&lock);
    if (busy)
        return -EBUSY;
    if (vault_present())
        return -EEXIST;
    struct block_device *dev = block_get(req->device);
    if (dev == NULL)
        return -ENODEV;
    const struct block_device *disk = dev->parent != NULL ? dev->parent : dev;
    int err = 0;
    if (dev->parent == NULL)
        err = -EISDIR;
    else if (disk->bus == BLOCK_BUS_NVME)
        err = -EPERM;
    else if (!block_writable(dev))
        err = -EROFS;
    block_put(dev);
    if (err < 0)
        return err;
    char password[ACCOUNT_PASSWORD_MAX + 1];
    err = root_password(req->password, sizeof req->password, password);
    if (err < 0)
        return err;
    return launch(0, false, req->device, password);
}

int keepfiles_status(struct disk_keep_status *out, const struct cred *who)
{
    if (who->agent != 0)            /* it hands out the recovery key */
        return -EACCES;
    if (!cred_is_root(who))
        return -EPERM;
    mutex_lock(&lock);
    *out = status;
    mutex_unlock(&lock);
    return 0;
}

void keepfiles_test_set_finished(const char *key)
{
    mutex_lock(&lock);
    secure_zero(&status, sizeof status);
    if (key != NULL) {
        status.state = DISK_KEEP_FINISHED;
        status.step = 3;
        strlcpy(status.message, "The homes are encrypted (a test's setup).",
                sizeof status.message);
        strlcpy(status.recovery_key, key, sizeof status.recovery_key);
    }
    mutex_unlock(&lock);
}

/*
 * The recovery key is handed over once - but only once it HAS been
 * (G8): until then a status whose copy to the program failed (a bad
 * pointer, a page that couldn't be mapped) wiped the only copy, and the
 * key, shown nowhere else, was lost. Wiped only if it is still the key
 * that was handed over (a newer setup's key stays).
 */
void keepfiles_test_set_recovery_key(const char *key)
{
    mutex_lock(&lock);
    strlcpy(status.recovery_key, key != NULL ? key : "", sizeof status.recovery_key);
    mutex_unlock(&lock);
}

void keepfiles_recovery_key_delivered(const struct disk_keep_status *given)
{
    if (given->recovery_key[0] == '\0')
        return;
    mutex_lock(&lock);
    if (constant_time_equal(status.recovery_key, given->recovery_key,
                            sizeof status.recovery_key))
        secure_zero(status.recovery_key, sizeof status.recovery_key);
    mutex_unlock(&lock);
}
