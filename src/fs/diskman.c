/*
 * diskman.c - the disk manager. See diskman.h for the two threads and
 * abi/disk.h for the operations and the safety rules.
 *
 * HOW A JOB GOES (run_job)
 *   1. CHECK, with the storage lock held (so no mount, unmount or hot-plug
 *      happens meanwhile): the disk exists and is writable; its table is
 *      read again and is healthy; the partition named is there and is
 *      exactly what the program saw (expect_start / expect_sectors); the
 *      new layout is valid; protected partitions were confirmed by name;
 *      nothing in the way is mounted (or it is unmounted now, if asked).
 *      Then the disk is CLAIMED and the lock let go.
 *   2. WORK, without the lock (formatting can take minutes; the rest of
 *      the system - mounting other disks, the watcher - carries on). The
 *      claim keeps everyone else off this disk.
 *   3. FINISH, with the lock again: the partitions are scanned again (new
 *      device names appear), the claim is released, and if asked the new
 *      volume is mounted.
 * Every step that can fail says in the job's message what was already
 * done and what state the disk is in.
 *
 * ORDER OF WRITES IN COMBINED OPERATIONS (each step leaves a valid disk)
 *   create + format   wipe the start of the free space, write the table,
 *                     then format the new partition
 *   grow              partition first (bigger than its file system is
 *                     fine), then the file system (fat_resize; ext4_grow,
 *                     which only grows)
 *   shrink            file system first, then the partition
 *   merge             one table write (the second partition gone, the
 *                     first one bigger), then the file system grows
 */
#include "fs/diskman.h"
#include "fs/storage.h"
#include "fs/fat.h"
#include "fs/ext4.h"
#include "fs/exfat.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "block/ptable.h"
#include "session/session.h"
#include "session/homes.h"
#include "sched/thread.h"
#include "sync/mutex.h"
#include "sync/semaphore.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/panic.h"
#include "lib/format.h"
#include "proc/process.h"
#include "security/security.h"
#include "shell/power.h"

#define WATCH_INTERVAL_MS   250     /* how often the watcher looks          */
#define REFRESH_MS          10000   /* fill levels: described this often    */
#define JOB_HISTORY         16
#define WIPE_START          128     /* sectors cleared at a new partition's start */
#define WIPE_END            8       /* ... and at its end                    */

/* ------------------------------------------------------------- words -- */

/* "512 MiB", "1.5 GiB", "120 KiB" (binary units, like the app). */
static void size_text(uint64_t bytes, char *out, size_t size)
{
    static const char *const units[] = { "bytes", "KiB", "MiB", "GiB", "TiB" };
    int u = 0;
    uint64_t whole = bytes, tenths = 0;
    while (whole >= 1024 && u < 4) {
        tenths = (whole % 1024) * 10 / 1024;
        whole /= 1024;
        u++;
    }
    if (u == 0 || whole >= 100 || tenths == 0)
        ksnprintf(out, size, "%lu %s", whole, units[u]);
    else
        ksnprintf(out, size, "%lu.%lu %s", whole, tenths, units[u]);
}

/* ------------------------------------------------------------ jobs -- */

struct job {
    struct disk_job     pub;        /* what programs see (job_lock)         */
    struct disk_request req;
    bool                cancel;     /* asked to stop (job_lock)             */
    bool                used;
    /* The disk it was asked for, by its plug number (block.h: new at every
     * block_register), or 0 for "whatever is called req.disk" (programs:
     * the ABI has no plug). Audit 13: the console asks its question by a
     * device name, and a stick swapped meanwhile got the job. */
    uint64_t            plug;
};

static struct mutex     job_lock = MUTEX_INIT(job_lock, "disk jobs");
static struct job       jobs[JOB_HISTORY];
static uint64_t         next_id = 1;
static struct job      *current;    /* queued or running (job_lock)        */
/* The shutdown came (diskman_shutdown): no new job, no mount after one
 * (job_lock). */
static bool             stopping;
static struct semaphore work = SEMAPHORE_INIT(work, 0, "disk work");

/* ---------------------------------------------------- the description -- */

static struct mutex        snap_lock = MUTEX_INIT(snap_lock, "disk description");
static struct disk_layout *snap[DISK_MAX];
static size_t              snap_count;
static uint64_t            snap_serial = 1;
static uint64_t            snap_generation;     /* block generation it shows */
static bool                refresh_wanted;
static struct semaphore    watch_wake = SEMAPHORE_INIT(watch_wake, 0, "disk watcher");

/* -------------------------------------------------------- describing -- */

/* What is on `dev`: DISK_FS_*. *writable: Kovalen writes it (FAT, exFAT, ext4). */
static uint32_t probe_fs(struct block_device *dev, bool *writable)
{
    *writable = false;
    const char *kind = storage_kind(dev, writable);
    if (kind != NULL) {
        if (strcmp(kind, "FAT32") == 0)
            return DISK_FS_FAT32;
        if (strcmp(kind, "FAT16") == 0)
            return DISK_FS_FAT16;
        if (strcmp(kind, "FAT12") == 0)
            return DISK_FS_FAT12;
        if (strcmp(kind, "NTFS") == 0)
            return DISK_FS_NTFS;
        if (strcmp(kind, "ext4") == 0)
            return DISK_FS_EXT4;
        return DISK_FS_EXFAT;
    }
    uint8_t *s = kmalloc(SECTOR_SIZE);
    if (s == NULL || block_read(dev, 0, 1, s) < 0) {
        kfree(s);
        return DISK_FS_OTHER;
    }
    uint32_t fs = DISK_FS_NONE;
    if (memcmp(s + 3, "-FVE-FS-", 8) == 0) {
        fs = DISK_FS_BITLOCKER;
    } else {
        for (size_t i = 0; i < SECTOR_SIZE && fs == DISK_FS_NONE; i++)
            if (s[i] != 0)
                fs = DISK_FS_OTHER;
    }
    kfree(s);
    return fs;
}

/* FAT32, FAT16 or FAT12: one driver (fs/fat.h) checks and labels them. */
static bool is_fat(uint32_t fs)
{
    return fs == DISK_FS_FAT32 || fs == DISK_FS_FAT16 || fs == DISK_FS_FAT12;
}

/* Why may this partition not be changed without typing its name? NULL if
 * it may. `e` is NULL for a file system on the whole disk. */
static const char *protect_reason(const struct ptable *t, const struct pt_entry *e, uint32_t fs)
{
    if (fs == DISK_FS_NTFS)
        return "Windows (NTFS)";
    if (fs == DISK_FS_EXT4)
        return "Linux (ext4)";
    if (fs == DISK_FS_BITLOCKER)
        return "BitLocker-encrypted (Windows)";
    if (e == NULL)
        return NULL;
    const char *reason = ptable_protected_type(t, e);
    if (reason != NULL)
        return reason;
    if (ptable_type_is_windows_data(t, e) && fs == DISK_FS_OTHER)
        return "data Kovalen can't read (maybe another system's)";
    return NULL;
}

/* Does the volume mounted at `path` hold /home (a bind into it)? */
static bool holds_home(const char *path)
{
    char bind[FILE_PATH_MAX], target[FILE_PATH_MAX];
    size_t length = strlen(path);
    for (size_t i = 0; vfs_bind_at_index(i, bind, target); i++) {
        if (strncmp(target, path, length) == 0 &&
            (target[length] == '/' || target[length] == '\0' || length == 1))
            return true;
    }
    return false;
}

/* The partition device of entry `number` on `disk`, with a reference
 * (block_put it), or NULL. */
static struct block_device *partition_device(struct block_device *disk, uint32_t number)
{
    char name[BLOCK_NAME_MAX];
    ksnprintf(name, sizeof name, "%sp%u", disk->name, number);
    struct block_device *dev = block_get(name);
    if (dev != NULL && dev->parent != disk) {
        block_put(dev);
        dev = NULL;
    }
    return dev;
}

/* Fill in what the file system on `dev` tells (storage lock held). */
static void describe_volume(struct block_device *dev, struct disk_part *p)
{
    bool writable;
    p->fs = probe_fs(dev, &writable);
    if (p->fs != DISK_FS_NONE && p->fs != DISK_FS_OTHER && p->fs != DISK_FS_BITLOCKER &&
        (!writable || dev->read_only))
        p->flags |= DPART_FS_READ_ONLY;
    char path[FILE_PATH_MAX];
    if (storage_mount_point(dev, path) == 0) {
        p->flags |= DPART_MOUNTED | DPART_IN_USE;
        strlcpy(p->mount, path, sizeof p->mount);
        struct fs_info info;
        if (vfs_statfs(path, &info) == 0) {
            p->fs_bytes = info.total_bytes;
            p->fs_free = info.free_bytes;
            p->flags |= DPART_FREE_KNOWN;
            if (info.read_only)
                p->flags |= DPART_FS_READ_ONLY;
            strlcpy(p->label, info.label, sizeof p->label);
        }
        if (holds_home(path))
            p->flags |= DPART_SYSTEM;
    } else if (block_in_use(dev)) {
        p->flags |= DPART_IN_USE;
    }
    if (is_fat(p->fs)) {
        struct fat_peek peek;
        if (fat_peek(dev, &peek) == 0) {
            p->cluster_size = peek.cluster_size;
            p->fs_max_sectors = peek.max_sectors;
            if (!(p->flags & DPART_MOUNTED)) {
                strlcpy(p->label, peek.label, sizeof p->label);
                p->fs_bytes = peek.total_sectors * SECTOR_SIZE;
                if (!peek.clean)
                    p->flags |= DPART_FS_DIRTY;
            }
        }
    } else if (p->fs == DISK_FS_EXT4) {
        struct ext4_grow_info grow;
        if (ext4_grow_peek(dev, &grow) == 0) {
            p->fs_max_sectors = grow.max_sectors;
            if (!(p->flags & DPART_MOUNTED))
                p->fs_bytes = grow.sectors * SECTOR_SIZE;
        }
    }
}

/* The last published layout of disk `name`, copied into `l`; false if
 * there is none (snap_lock taken here). */
static bool last_layout(const char *name, struct disk_layout *l);

/* Describe `disk` (storage lock held; the disk not claimed). */
static void describe_locked(struct block_device *disk, struct disk_layout *l,
                            struct ptable *t)
{
    /* A disk that is away (a USB reset, K710) is not read: its reads wait
     * for it to come back - up to the driver's time-out, ~38 s - and we
     * hold the storage lock, which every mount, unmount and hot-plug
     * needs (K712). It is shown as it was last seen, marked waiting and
     * not editable (a job on it is refused, run_job); with no earlier
     * description, as a disk whose table is not known yet. A disk that
     * goes away during the read below still makes that read wait: the
     * time-out bounds it. */
    if (block_waiting(disk)) {
        if (!last_layout(disk->name, l)) {
            memset(l, 0, sizeof *l);
            strlcpy(l->info.name, disk->name, sizeof l->info.name);
            strlcpy(l->info.model, disk->model, sizeof l->info.model);
            l->info.sectors = disk->sectors;
            l->info.sector_size = SECTOR_SIZE;
            l->info.table = DISK_TABLE_UNKNOWN;
            strlcpy(l->info.note, "went away; its table is read when it is back",
                    sizeof l->info.note);
        }
        l->info.flags |= DISK_WAITING;
        l->info.flags &= ~(DISK_EDITABLE | DISK_TABLE_FULL);
        return;
    }
    memset(l, 0, sizeof *l);
    struct disk_info *info = &l->info;
    strlcpy(info->name, disk->name, sizeof info->name);
    strlcpy(info->model, disk->model, sizeof info->model);
    info->sectors = disk->sectors;
    info->sector_size = SECTOR_SIZE;
    switch (disk->bus) {
    case BLOCK_BUS_SATA:   info->bus = DISK_BUS_SATA; break;
    case BLOCK_BUS_NVME:   info->bus = DISK_BUS_NVME; break;
    case BLOCK_BUS_USB:    info->bus = DISK_BUS_USB; break;
    case BLOCK_BUS_MEMORY: info->bus = DISK_BUS_MEMORY; break;
    default:               info->bus = DISK_BUS_OTHER; break;
    }
    if (disk->read_only) {
        info->flags |= DISK_READ_ONLY;
        strlcpy(info->read_only_reason, disk->read_only_reason[0] ? disk->read_only_reason
                                                                  : "the device is read-only",
                sizeof info->read_only_reason);
    }
    if (storage_removable(disk))
        info->flags |= DISK_REMOVABLE;
    uint64_t failed = __atomic_load_n(&disk->failed_blocks, __ATOMIC_RELAXED);
    if (failed > 0) {
        info->flags |= DISK_UNWRITTEN;
        info->unwritten_bytes = failed * 4096;      /* cache blocks of 4 KiB */
    }
    if (block_in_use(disk))
        info->flags |= DISK_IN_USE;
    if (block_waiting(disk))
        info->flags |= DISK_WAITING;

    if (ptable_read(disk, t) < 0) {
        info->table = DISK_TABLE_UNKNOWN;
        info->state = DISK_STATE_IO_ERROR;
        strlcpy(info->note, "out of memory while reading the table", sizeof info->note);
        return;
    }
    switch (t->kind) {
    case PT_NONE:  info->table = DISK_TABLE_NONE; break;
    case PT_MBR:   info->table = DISK_TABLE_MBR; break;
    case PT_GPT:   info->table = DISK_TABLE_GPT; break;
    case PT_WHOLE: info->table = DISK_TABLE_WHOLE; break;
    default:       info->table = DISK_TABLE_UNKNOWN; break;
    }
    info->state = (uint32_t)t->state;
    strlcpy(info->note, t->note, sizeof info->note);
    if (ptable_editable(t))
        info->flags |= DISK_EDITABLE;
    if (ptable_editable(t) && !ptable_has_free_entry(t))
        info->flags |= DISK_TABLE_FULL;
    ptable_entry_counts(t, &info->max_entries, &info->used_entries);
    if (t->kind == PT_MBR)
        memcpy(&info->mbr_signature, t->mbr + 440, 4);
    if (t->kind == PT_GPT)
        memcpy(info->guid, t->disk_guid, 16);
    if (t->kind == PT_MBR || t->kind == PT_GPT)
        ptable_usable(t, &info->first_usable, &info->usable_end);

    if (t->kind == PT_WHOLE) {
        struct disk_part *p = &l->parts[0];
        strlcpy(p->device, disk->name, sizeof p->device);
        p->number = 0;
        p->flags = DPART_WHOLE_DISK;
        p->sectors = disk->sectors;
        strlcpy(p->type_name, "Whole disk", sizeof p->type_name);
        describe_volume(disk, p);
        const char *why = protect_reason(t, NULL, p->fs);
        if (why != NULL) {
            p->flags |= DPART_PROTECTED;
            strlcpy(p->why_protected, why, sizeof p->why_protected);
        }
        if (p->flags & DPART_SYSTEM)
            info->flags |= DISK_SYSTEM;
        info->partition_count = 1;
        ptable_free(t);
        return;
    }

    /* The partitions, by start sector (a selection over the entries). */
    size_t n = 0;
    uint64_t after = 0;
    bool first = true;
    while (n < DISK_PART_MAX) {
        const struct pt_entry *next = NULL;
        for (size_t i = 0; i < t->count; i++) {
            const struct pt_entry *e = &t->e[i];
            if (!first && e->start <= after)
                continue;
            if (next == NULL || e->start < next->start ||
                (e->start == next->start && e->number < next->number))
                next = e;
        }
        if (next == NULL)
            break;
        /* Entries starting at the same sector (only in a damaged table):
         * list each once, in number order. */
        for (size_t i = 0; i < t->count && n < DISK_PART_MAX; i++) {
            const struct pt_entry *e = &t->e[i];
            if (e->start != next->start)
                continue;
            struct disk_part *p = &l->parts[n++];
            p->number = e->number;
            p->start = e->start;
            p->sectors = e->sectors;
            memcpy(p->type_guid, e->type_guid, 16);
            memcpy(p->unique_guid, e->unique_guid, 16);
            p->attributes = e->attributes;
            p->mbr_type = e->mbr_type;
            ptable_type_name(t, e, p->type_name, sizeof p->type_name);
            ptable_entry_name(e, p->name, sizeof p->name);
            if (e->logical)
                p->flags |= DPART_LOGICAL;
            if (e->extended)
                p->flags |= DPART_EXTENDED;
            if (e->active)
                p->flags |= DPART_ACTIVE;
            struct block_device *dev = e->extended || e->bad ? NULL
                                     : partition_device(disk, e->number);
            if (dev != NULL) {
                strlcpy(p->device, dev->name, sizeof p->device);
                describe_volume(dev, p);
                block_put(dev);
            }
            const char *why = e->extended ? NULL : protect_reason(t, e, p->fs);
            if (!e->extended && e->start < disk->boot_end)
                why = "boot partition of this stick (kept)";
            if (why != NULL) {
                p->flags |= DPART_PROTECTED;
                strlcpy(p->why_protected, why, sizeof p->why_protected);
            }
            if (p->flags & DPART_SYSTEM)
                info->flags |= DISK_SYSTEM;
        }
        after = next->start;
        first = false;
    }
    if (t->count > DISK_PART_MAX && t->state == PT_OK) {
        info->state = DISK_STATE_UNSUPPORTED;
        info->flags &= ~DISK_EDITABLE;
        strlcpy(info->note, "more partitions than the Disks app can show (32)",
                sizeof info->note);
    }
    info->partition_count = (uint32_t)n;

    /* The free spaces, MiB-aligned. On the stick Kovalen started from,
     * only what lies after its boot partitions (the image's tail ends
     * mid-MiB, so the gap after the last one starts among them): the
     * jobs refuse anything else (touches_boot), so it isn't offered. */
    struct pt_gap gaps[DISK_GAP_MAX];
    size_t g = ptable_gaps(t, gaps, DISK_GAP_MAX), kept = 0;
    uint64_t from = (disk->boot_end + PT_ALIGN - 1) / PT_ALIGN * PT_ALIGN;
    for (size_t i = 0; i < g; i++) {
        uint64_t start = gaps[i].start, end = gaps[i].start + gaps[i].sectors;
        if (start < from)
            start = from;
        if (end <= start || end - start < PT_ALIGN)
            continue;
        l->gaps[kept].start = start;
        l->gaps[kept].sectors = end - start;
        kept++;
    }
    info->gap_count = (uint32_t)kept;
    ptable_free(t);
}

int diskman_describe(const char *name, struct disk_layout *out)
{
    struct ptable *t = kmalloc(sizeof *t);
    if (t == NULL)
        return -ENOMEM;
    storage_lock();
    struct block_device *disk = block_get(name);
    int err = disk == NULL || disk->parent != NULL ? -ENODEV : 0;
    if (err == 0 && block_claimed(disk))
        err = -EBUSY;
    if (err == 0)
        describe_locked(disk, out, t);
    block_put(disk);
    storage_unlock();
    kfree(t);
    return err;
}

/* --------------------------------------------------------- the watcher -- */

static bool last_layout(const char *name, struct disk_layout *l)
{
    mutex_lock(&snap_lock);
    struct disk_layout *before = NULL;
    for (size_t i = 0; i < snap_count && before == NULL; i++)
        if (strcmp(snap[i]->info.name, name) == 0)
            before = snap[i];
    if (before != NULL)
        memcpy(l, before, sizeof *l);
    mutex_unlock(&snap_lock);
    return before != NULL;
}

static struct disk_layout *old_layout(struct disk_layout **old, size_t count, const char *name)
{
    for (size_t i = 0; i < count; i++)
        if (strcmp(old[i]->info.name, name) == 0)
            return old[i];
    return NULL;
}

/* Describe every disk and publish the result. */
static void rebuild(void)
{
    uint64_t generation = block_generation();
    struct disk_layout *fresh[DISK_MAX];
    size_t count = 0;
    struct ptable *t = kmalloc(sizeof *t);
    struct block_device **devices = kmalloc(64 * sizeof *devices);
    if (t == NULL || devices == NULL) {
        kfree(t);
        kfree(devices);
        return;                         /* try again next time */
    }

    storage_lock();
    size_t total = block_get_all(devices, 64);
    for (size_t i = 0; i < total && count < DISK_MAX; i++) {
        struct block_device *disk = devices[i];
        if (disk->parent != NULL)
            continue;
        struct disk_layout *l = kmalloc(sizeof *l);
        if (l == NULL)
            break;
        if (block_claimed(disk)) {
            /* Being changed: show what it was, marked busy. */
            mutex_lock(&snap_lock);
            struct disk_layout *before = old_layout(snap, snap_count, disk->name);
            if (before != NULL)
                memcpy(l, before, sizeof *l);
            mutex_unlock(&snap_lock);
            if (before == NULL) {
                memset(l, 0, sizeof *l);
                strlcpy(l->info.name, disk->name, sizeof l->info.name);
                strlcpy(l->info.model, disk->model, sizeof l->info.model);
                l->info.sectors = disk->sectors;
                l->info.sector_size = SECTOR_SIZE;
            }
            l->info.flags |= DISK_BUSY;
        } else {
            describe_locked(disk, l, t);
        }
        fresh[count++] = l;
    }
    block_put_all(devices, total);
    storage_unlock();
    kfree(devices);
    kfree(t);

    /* Publish; the serial moves only if something is different. */
    mutex_lock(&snap_lock);
    bool changed = count != snap_count;
    for (size_t i = 0; i < count && !changed; i++)
        changed = memcmp(fresh[i], snap[i], sizeof *fresh[i]) != 0;
    struct disk_layout *gone[DISK_MAX];
    size_t gone_count = snap_count;
    memcpy(gone, snap, snap_count * sizeof *snap);
    memcpy(snap, fresh, count * sizeof *snap);
    snap_count = count;
    snap_generation = generation;
    if (changed)
        snap_serial++;
    mutex_unlock(&snap_lock);
    for (size_t i = 0; i < gone_count; i++)
        kfree(gone[i]);
}

/*
 * Somebody is looking (a SYS_DISK status, list or layout call): for the
 * next few seconds the watcher keeps the description current. With nobody
 * looking it does nothing at all - no disk reads, no memory - so the disk
 * manager costs nothing until the Disks app (or a test) asks. snap_lock
 * held.
 */
static uint64_t interest_until;
#define INTEREST_MS 3000

static void note_interest(void)
{
    interest_until = timer_uptime_ms() + INTEREST_MS;
    if (snap_generation != block_generation())
        semaphore_up(&watch_wake);      /* something changed: describe it soon */
}

static int watcher_main(void *argument)
{
    (void)argument;
    uint64_t last = 0;
    for (;;) {
        semaphore_down_timeout(&watch_wake, WATCH_INTERVAL_MS);
        uint64_t now = timer_uptime_ms();
        mutex_lock(&snap_lock);
        bool watched = now < interest_until;
        bool due = refresh_wanted ||
                   (watched && (snap_generation != block_generation() ||
                                now - last >= REFRESH_MS));
        refresh_wanted = false;
        mutex_unlock(&snap_lock);
        if (!due)
            continue;
        last = now;
        rebuild();
    }
    __builtin_unreachable();
}

void diskman_refresh(void)
{
    mutex_lock(&snap_lock);
    refresh_wanted = true;
    mutex_unlock(&snap_lock);
    semaphore_up(&watch_wake);
}

void diskman_status(struct disk_status *out)
{
    memset(out, 0, sizeof *out);
    mutex_lock(&snap_lock);
    out->serial = snap_serial;
    out->generation = snap_generation;
    out->disks = (uint32_t)snap_count;
    out->refreshing = refresh_wanted || snap_generation != block_generation();
    note_interest();
    mutex_unlock(&snap_lock);
    mutex_lock(&job_lock);
    out->job = current != NULL ? current->pub.id : 0;
    mutex_unlock(&job_lock);
}

size_t diskman_list(struct disk_info *out, size_t max)
{
    mutex_lock(&snap_lock);
    size_t count = snap_count;
    for (size_t i = 0; i < count && i < max; i++)
        out[i] = snap[i]->info;
    note_interest();
    mutex_unlock(&snap_lock);
    return count;
}

int diskman_layout(const char *disk, struct disk_layout *out)
{
    int err = -ENODEV;
    mutex_lock(&snap_lock);
    struct disk_layout *l = old_layout(snap, snap_count, disk);
    if (l != NULL) {
        memcpy(out, l, sizeof *out);
        err = 0;
    }
    note_interest();
    mutex_unlock(&snap_lock);
    return err;
}

int diskman_settle(uint64_t timeout_ms)
{
    uint64_t deadline = timer_uptime_ms() + timeout_ms;
    diskman_refresh();
    for (;;) {
        mutex_lock(&snap_lock);
        bool settled = !refresh_wanted && snap_generation == block_generation();
        note_interest();
        mutex_unlock(&snap_lock);
        if (settled)
            return 0;
        if (timer_uptime_ms() >= deadline)
            return -ETIMEDOUT;
        thread_sleep_ms(10);
    }
}

/* ------------------------------------------------------ job records -- */

static struct job *job_by_id(uint64_t id)
{
    for (size_t i = 0; i < JOB_HISTORY; i++)
        if (jobs[i].used && jobs[i].pub.id == id)
            return &jobs[i];
    return NULL;
}

/* Is `text` (an array of `size` bytes) a string, i.e. NUL-terminated? */
static bool terminated(const char *text, size_t size)
{
    return memchr(text, '\0', size) != NULL;
}

static int refuse(char *reply, size_t size, int err, const char *why)
{
    if (reply != NULL && size > 0)
        strlcpy(reply, why, size);
    return err;
}

static bool op_writes(uint32_t op, uint32_t flags);

/* What a job does, for the security log. */
static const char *op_word(uint32_t op)
{
    switch (op) {
    case DISK_OP_NEW_TABLE:      return "new partition table";
    case DISK_OP_CREATE:         return "create a partition";
    case DISK_OP_DELETE:         return "delete partition";
    case DISK_OP_FORMAT:         return "format";
    case DISK_OP_SET:            return "change partition";
    case DISK_OP_RESIZE:         return "resize partition";
    case DISK_OP_MERGE:          return "merge into partition";
    case DISK_OP_CHECK:          return "check and repair";
    case DISK_OP_REPAIR_TABLE:   return "repair the partition table";
    case DISK_OP_RETRY_WRITES:   return "retry the unwritten data";
    case DISK_OP_DISCARD_WRITES: return "discard the unwritten data";
    default:                     return "disk job";
    }
}

/*
 * A job that writes, in the security log as it is queued (audit 13: a
 * format, a new table or a repair left no record of who asked). Mounts
 * and checks without repair change nothing and aren't logged; the job's
 * result is in its own record (diskman_job) and the kernel log. Who: the
 * caller's account and program (pid 0, "console": the console).
 */
static void log_job(const struct disk_request *rq, const struct cred *who, uint64_t id)
{
    if (!op_writes(rq->op, rq->flags))
        return;
    struct process *p = process_current();
    char part[24] = "";
    if (rq->op != DISK_OP_NEW_TABLE && rq->op != DISK_OP_CREATE &&
        rq->op != DISK_OP_RETRY_WRITES && rq->op != DISK_OP_DISCARD_WRITES)
        ksnprintf(part, sizeof part, rq->number == 0 ? " (whole disk)" : " %u", rq->number);
    security_event(SECURITY_EVENT_ADMIN, who->uid, p != NULL ? process_pid(p) : 0, rq->disk,
                   "disk job %lu: %s%s on %.31s by %s", (unsigned long)id, op_word(rq->op), part,
                   rq->disk, p != NULL ? p->name : "the console");
}

int diskman_start(const struct disk_request *req, const struct cred *who, uint64_t *id,
                  char *reply, size_t reply_size)
{
    return diskman_start_on(req, who, 0, id, reply, reply_size);
}

int diskman_start_on(const struct disk_request *req, const struct cred *who, uint64_t plug,
                     uint64_t *id, char *reply, size_t reply_size)
{
    if (reply != NULL && reply_size > 0)
        reply[0] = '\0';
    if (!cred_is_root(who))
        return refuse(reply, reply_size, -EPERM, "Only root can change disks.");
    const uint32_t known = DISK_REQ_FORMAT | DISK_REQ_MOUNT | DISK_REQ_REPAIR |
                           DISK_REQ_UNMOUNT_FIRST | DISK_REQ_SET_NAME | DISK_REQ_SET_TYPE |
                           DISK_REQ_SET_LABEL | DISK_REQ_UNMOUNT_BOOT_ONLY | DISK_REQ_EXT4 |
                           DISK_REQ_EXFAT;
    if (req->op < DISK_OP_NEW_TABLE || req->op > DISK_OP_DISCARD_WRITES ||
        (req->flags & ~known))
        return refuse(reply, reply_size, -EINVAL, "Unknown operation.");
    if (!terminated(req->disk, sizeof req->disk) || !terminated(req->name, sizeof req->name) ||
        !terminated(req->label, sizeof req->label) ||
        !terminated(req->confirm, sizeof req->confirm) || req->disk[0] == '\0')
        return refuse(reply, reply_size, -EINVAL, "The request is malformed.");
    if (req->number > 1024 || req->number2 > 1024)
        return refuse(reply, reply_size, -EINVAL, "No such partition number.");
    if (req->op == DISK_OP_NEW_TABLE && req->table != DISK_TABLE_MBR &&
        req->table != DISK_TABLE_GPT)
        return refuse(reply, reply_size, -EINVAL, "A new table is MBR or GPT.");
    if ((req->op == DISK_OP_CREATE || req->op == DISK_OP_RESIZE) && req->sectors == 0)
        return refuse(reply, reply_size, -EINVAL, "A size is needed.");
    if (req->op == DISK_OP_SET &&
        !(req->flags & (DISK_REQ_SET_NAME | DISK_REQ_SET_TYPE | DISK_REQ_SET_LABEL)))
        return refuse(reply, reply_size, -EINVAL, "Nothing to change.");
    if (req->op == DISK_OP_MERGE && (req->number == req->number2 || req->number == 0 ||
                                     req->number2 == 0))
        return refuse(reply, reply_size, -EINVAL, "Merging needs two different partitions.");
    if ((req->flags & DISK_REQ_EXT4) && req->op != DISK_OP_FORMAT)
        return refuse(reply, reply_size, -EINVAL, "Only a format makes an ext4 volume.");
    if ((req->flags & DISK_REQ_EXFAT) && req->op != DISK_OP_FORMAT)
        return refuse(reply, reply_size, -EINVAL, "Only a format makes an exFAT volume.");
    if ((req->flags & DISK_REQ_EXT4) && (req->flags & DISK_REQ_EXFAT))
        return refuse(reply, reply_size, -EINVAL, "A format makes ext4 or exFAT, not both.");
    if (req->op == DISK_OP_DISCARD_WRITES && strcmp(req->confirm, req->disk) != 0)
        return refuse(reply, reply_size, -EINVAL,
                      "Discarding unwritten data needs the disk's name typed to confirm.");

    mutex_lock(&job_lock);
    if (stopping || power_shutting_down()) {
        mutex_unlock(&job_lock);
        return refuse(reply, reply_size, -ESHUTTINGDOWN,
                      "The computer is shutting down: no disk changes now.");
    }
    if (current != NULL) {
        mutex_unlock(&job_lock);
        return refuse(reply, reply_size, -EBUSY, "Another disk operation is still running.");
    }
    /* The oldest finished record makes room. */
    struct job *slot = NULL;
    for (size_t i = 0; i < JOB_HISTORY; i++)
        if (!jobs[i].used || slot == NULL || (slot->used && jobs[i].pub.id < slot->pub.id))
            slot = &jobs[i];
    memset(slot, 0, sizeof *slot);
    slot->used = true;
    slot->req = *req;
    slot->req.reply[0] = '\0';
    slot->plug = plug;
    slot->pub.id = next_id++;
    slot->pub.op = req->op;
    slot->pub.state = DISK_JOB_QUEUED;
    strlcpy(slot->pub.disk, req->disk, sizeof slot->pub.disk);
    strlcpy(slot->pub.phase, "Waiting to start", sizeof slot->pub.phase);
    current = slot;
    *id = slot->pub.id;
    mutex_unlock(&job_lock);
    log_job(req, who, *id);
    semaphore_up(&work);
    return 0;
}

int diskman_job(uint64_t id, struct disk_job *out)
{
    mutex_lock(&job_lock);
    struct job *j = job_by_id(id);
    if (j != NULL)
        *out = j->pub;
    mutex_unlock(&job_lock);
    return j != NULL ? 0 : -ENOENT;
}

int diskman_cancel(uint64_t id, const struct cred *who)
{
    if (!cred_is_root(who))
        return -EPERM;
    mutex_lock(&job_lock);
    struct job *j = job_by_id(id);
    int err = -ENOENT;
    if (j != NULL && j == current) {
        if (j->pub.state == DISK_JOB_QUEUED || (j->pub.flags & DISK_JOB_CAN_CANCEL)) {
            j->cancel = true;
            err = 0;
        } else {
            err = -EBUSY;               /* writing: stopping now would harm */
        }
    }
    mutex_unlock(&job_lock);
    return err;
}

int diskman_wait(uint64_t id, uint64_t timeout_ms, struct disk_job *out)
{
    uint64_t deadline = timer_uptime_ms() + timeout_ms;
    for (;;) {
        int err = diskman_job(id, out);
        if (err < 0)
            return err;
        if (out->state >= DISK_JOB_DONE)
            return 0;
        if (timer_uptime_ms() >= deadline)
            return -ETIMEDOUT;
        thread_sleep_ms(5);
    }
}

int diskman_run(const struct disk_request *req, struct disk_job *out)
{
    struct cred root = CRED_ROOT;
    uint64_t id;
    char reply[160];
    int err = diskman_start(req, &root, &id, reply, sizeof reply);
    if (err < 0) {
        memset(out, 0, sizeof *out);
        out->result = err;
        out->state = DISK_JOB_FAILED;
        strlcpy(out->message, reply, sizeof out->message);
        return err;
    }
    err = diskman_wait(id, 10 * 60 * 1000, out);
    return err < 0 ? err : out->result;
}

/* ---------------------------------------------------- running a job -- */

/* Devices a job looks up (a partition, then the same one again after a
 * rescan): at most three per operation. */
#define RUN_HELD_MAX 8

/* What one job works with. */
struct run {
    struct job          *job;
    struct disk_request *rq;
    struct block_device *disk;          /* with a reference, for the job */
    /* References to partition devices, given back when the job ends: a
     * partition looked up before a rescan stays valid (if stale) to the
     * end, never freed under the job. */
    struct block_device *held[RUN_HELD_MAX];
    size_t               held_count;
    struct ptable       *t;
    bool                 claimed;
    bool                 remount;   /* CHECK unmounted it: mount it again */
    /* Partitions marked "ejected" (kept unmounted) before a rescan: the
     * new devices of the same names get the mark back. */
    char                 ejected[DISK_PART_MAX][BLOCK_NAME_MAX];
    size_t               ejected_count;
    uint32_t             progress_low, progress_high;   /* for fat_progress */
};

static void set_phase(struct run *r, uint32_t permille, const char *phase)
{
    mutex_lock(&job_lock);
    r->job->pub.progress = permille > 1000 ? 1000 : permille;
    if (phase != NULL)
        strlcpy(r->job->pub.phase, phase, sizeof r->job->pub.phase);
    mutex_unlock(&job_lock);
}

static void say(struct run *r, const char *format, ...) KPRINTF_FORMAT(2, 3);
static void say(struct run *r, const char *format, ...)
{
    char text[sizeof r->job->pub.message];
    va_list args;
    va_start(args, format);
    kvsnprintf(text, sizeof text, format, args);
    va_end(args);
    mutex_lock(&job_lock);
    strlcpy(r->job->pub.message, text, sizeof r->job->pub.message);
    mutex_unlock(&job_lock);
}

static void set_device(struct run *r, const char *name)
{
    mutex_lock(&job_lock);
    strlcpy(r->job->pub.device, name, sizeof r->job->pub.device);
    mutex_unlock(&job_lock);
}

/* fat_progress callbacks: the file system's 0-1000 mapped into the part
 * of the job it is. */
static void fat_report(void *context, uint32_t permille, const char *phase)
{
    struct run *r = context;
    set_phase(r, r->progress_low + (r->progress_high - r->progress_low) * permille / 1000,
              phase);
}

static bool fat_cancelled(void *context)
{
    struct run *r = context;
    mutex_lock(&job_lock);
    bool cancel = r->job->cancel;
    mutex_unlock(&job_lock);
    return cancel;
}

/* K1212: a REPAIR asks this at each of its safe points (struct
 * fat_progress's stop_repair, exfat_fsck_device_ex's stop): true once the
 * computer is shutting down - diskman_shutdown came, or a shutdown is on
 * its way - and the repair stops there, what it fixed so far written,
 * instead of running to its end and being cut off by the WORK phase's
 * budget (POWER_WORK_MS, 3 s when urgent) or the disks going. */
static bool repair_should_stop(void *context)
{
    (void)context;
    mutex_lock(&job_lock);
    bool stop = stopping;
    mutex_unlock(&job_lock);
    return stop || power_shutting_down();
}

static void allow_cancel(struct run *r, bool allow)
{
    mutex_lock(&job_lock);
    if (allow)
        r->job->pub.flags |= DISK_JOB_CAN_CANCEL;
    else
        r->job->pub.flags &= ~DISK_JOB_CAN_CANCEL;
    mutex_unlock(&job_lock);
}

/* The rules for a label (FAT's: up to 11 of A-Z 0-9 space $%'-_@~`!(){}^#&). */
static bool label_ok(const char *label)
{
    size_t n = strlen(label);
    if (n > 11)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = label[i];
        if (c >= 'a' && c <= 'z')
            continue;
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' ||
            strchr("$%'-_@~`!(){}^#&", c) != NULL)
            continue;
        return false;
    }
    return true;
}

/* Keep the reference `dev` (may be NULL) until the job ends; returns it. */
static struct block_device *run_hold(struct run *r, struct block_device *dev)
{
    if (dev != NULL) {
        KASSERT(r->held_count < RUN_HELD_MAX);
        r->held[r->held_count++] = dev;
    }
    return dev;
}

/* The partition `number` (0: the whole-disk volume) and its device.
 * Storage lock held. */
static int find_target(struct run *r, uint32_t number, struct pt_entry **entry,
                       struct block_device **dev)
{
    *entry = NULL;
    *dev = NULL;
    if (number == 0) {
        if (r->t->kind != PT_WHOLE) {
            say(r, "%s has no file system on the whole disk.", r->disk->name);
            return -ENOENT;
        }
        *dev = r->disk;
        return 0;
    }
    struct pt_entry *e = ptable_find(r->t, number);
    if (e == NULL || e->bad || e->extended) {
        say(r, "%s has no usable partition %u (it may have changed meanwhile).",
            r->disk->name, number);
        return e == NULL ? -ESTALE : -EINVAL;
    }
    *entry = e;
    *dev = run_hold(r, partition_device(r->disk, number));
    if (*dev == NULL) {
        say(r, "Partition %u of %s has no device; look again.", number, r->disk->name);
        return -ESTALE;
    }
    return 0;
}

/* Can the table be changed at all? (A damaged or unusual one is not.) */
static int table_editable(struct run *r)
{
    if (ptable_editable(r->t))
        return 0;
    say(r, "The partition table of %s can't be changed: %s. Only a new table can be "
        "written.", r->disk->name, r->t->note[0] ? r->t->note : "there is none");
    return -EINVAL;
}

/* The partition must be what the program saw. */
static int check_expected(struct run *r, const struct pt_entry *e, const struct block_device *dev)
{
    uint64_t start = e != NULL ? e->start : 0, sectors = e != NULL ? e->sectors : dev->sectors;
    if ((r->rq->expect_start != 0 || r->rq->expect_sectors != 0) &&
        (r->rq->expect_start != start || r->rq->expect_sectors != sectors)) {
        say(r, "%s changed since it was shown (it now starts at sector %lu and has %lu "
            "sectors). Nothing was done; look again.", dev->name, start, sectors);
        return -ESTALE;
    }
    return 0;
}

/* Protected? Then the name must have been typed. */
static int check_confirmed(struct run *r, const struct pt_entry *e, struct block_device *dev,
                           const char *action)
{
    bool writable;
    uint32_t fs = probe_fs(dev, &writable);
    const char *why = protect_reason(r->t, e, fs);
    if (why == NULL || strcmp(r->rq->confirm, dev->name) == 0)
        return 0;
    say(r, "%s is protected (%s). To %s it anyway, its name \"%s\" must be typed to confirm.",
        dev->name, why, action, dev->name);
    return -EACCES;
}

/* Explain why unmounting `path` failed. */
static void say_unmount_failed(struct run *r, const char *name, const char *path, int err)
{
    if (err == -EBUSY && holds_home(path) && session_user(NULL, 0, NULL))
        say(r, "%s (%s) holds the home folders of the person logged in; it can't be "
            "unmounted until they log out. Nothing was changed.", name, path);
    else if (err == -EBUSY)
        say(r, "%s (%s) is in use: files are open there. Close them and try again. "
            "Nothing was changed.", name, path);
    else
        say(r, "%s (%s) could not be unmounted (%s). Nothing was changed.", name, path,
            error_name(err));
}

/*
 * Nothing on `dev` (NULL: the whole disk) may be mounted. With
 * UNMOUNT_FIRST the mounted volumes are unmounted now (their data written
 * first); otherwise they are named and the job refused. Storage lock held.
 */
static int clear_the_way(struct run *r, struct block_device *dev)
{
    struct block_device *devices[64];
    size_t count = block_get_all(devices, 64);
    int err = 0;
    /* UNMOUNT_BOOT_ONLY: first make sure everything mounted that would be
     * unmounted is one of the stick's boot partitions - before any is. */
    for (size_t i = 0; i < count && (r->rq->flags & DISK_REQ_UNMOUNT_BOOT_ONLY); i++) {
        struct block_device *d = devices[i];
        bool concerned = dev != NULL ? d == dev
                                     : d == r->disk || d->parent == r->disk;
        char path[FILE_PATH_MAX];
        if (!concerned || storage_mount_point(d, path) < 0)
            continue;
        bool boot_partition = d->parent == r->disk && r->disk->boot_end > 0 &&
                              d->start < r->disk->boot_end &&
                              d->sectors <= r->disk->boot_end - d->start;
        if (!boot_partition) {
            say(r, "%s is mounted at %s and is not one of the boot partitions. Nothing was "
                "changed.", d->name, path);
            err = -EBUSY;
            break;
        }
    }
    for (size_t i = 0; i < count && err == 0; i++) {
        struct block_device *d = devices[i];
        bool concerned = dev != NULL ? d == dev
                                     : d == r->disk || d->parent == r->disk;
        char path[FILE_PATH_MAX];
        if (!concerned || storage_mount_point(d, path) < 0)
            continue;
        if (!(r->rq->flags & DISK_REQ_UNMOUNT_FIRST)) {
            say(r, "%s is mounted at %s. Unmount it first. Nothing was changed.", d->name,
                path);
            err = -EBUSY;
            break;
        }
        set_phase(r, 0, "Unmounting");
        err = storage_unmount_locked(path);
        if (err < 0)
            say_unmount_failed(r, d->name, path, err);
    }
    block_put_all(devices, count);
    if (err < 0)
        return err;
    if (block_in_use(dev != NULL ? dev : r->disk)) {
        say(r, "%s is in use. Nothing was changed.", dev != NULL ? dev->name : r->disk->name);
        return -EBUSY;
    }
    return 0;
}

/* Claim the disk (storage lock held). */
static int claim(struct run *r)
{
    int err = block_claim(r->disk);
    if (err < 0) {
        say(r, "%s is being changed by something else. Nothing was done.", r->disk->name);
        return err;
    }
    r->claimed = true;
    return 0;
}

/* Remember which partitions are ejected, rescan, give the marks back.
 * `keep_mounted` (may be NULL): a new device that should not get one. */
static int rescan(struct run *r, const char *keep_mounted)
{
    storage_lock();
    struct block_device *devices[64];
    size_t count = block_get_all(devices, 64);
    r->ejected_count = 0;
    for (size_t i = 0; i < count; i++)
        if (devices[i]->parent == r->disk && devices[i]->ejected &&
            r->ejected_count < DISK_PART_MAX)
            strlcpy(r->ejected[r->ejected_count++], devices[i]->name, BLOCK_NAME_MAX);
    block_put_all(devices, count);
    int err = block_scan_partitions(r->disk);
    count = block_get_all(devices, 64);
    for (size_t i = 0; i < count; i++) {
        struct block_device *d = devices[i];
        if (d->parent != r->disk)
            continue;
        bool was = false;
        for (size_t k = 0; k < r->ejected_count; k++)
            was = was || strcmp(r->ejected[k], d->name) == 0;
        /* New partitions stay unmounted unless asked (automount would
         * otherwise mount them at the next hot-plug). */
        d->ejected = was || keep_mounted == NULL || strcmp(d->name, keep_mounted) != 0;
    }
    block_put_all(devices, count);
    storage_unlock();
    return err < 0 ? err : 0;
}

/* Mount `name` (after the job, claim released). */
static void mount_after(struct run *r, const char *name)
{
    storage_lock();
    struct block_device *dev = block_get(name);
    char path[FILE_PATH_MAX];
    int err = dev != NULL ? storage_mount_locked(dev, path) : -ENODEV;
    block_put(dev);
    storage_unlock();
    mutex_lock(&job_lock);
    size_t used = strlen(r->job->pub.message);
    if (err == 0) {
        strlcpy(r->job->pub.mount, path, sizeof r->job->pub.mount);
        ksnprintf(r->job->pub.message + used, sizeof r->job->pub.message - used,
                  " Mounted at %s.", path);
    } else {
        ksnprintf(r->job->pub.message + used, sizeof r->job->pub.message - used,
                  " It could not be mounted (%s).", error_name(err));
    }
    mutex_unlock(&job_lock);
}

/* Write the table `r->t` (claim held) and rescan. */
static int write_table(struct run *r, uint32_t low, uint32_t high, const char *keep_mounted)
{
    char what[200];
    what[0] = '\0';
    set_phase(r, low, "Writing the partition table");
    int err = block_remove_partitions(r->disk);
    if (err == 0)
        err = ptable_write(r->disk, r->t, what, sizeof what);
    else
        strlcpy(what, "A partition of the disk is still in use; nothing was written.",
                sizeof what);
    int scan = rescan(r, keep_mounted);
    set_phase(r, high, NULL);
    if (err < 0) {
        say(r, "%s", what[0] ? what : "Writing the partition table failed.");
        return err;
    }
    if (scan < 0) {
        say(r, "The table was written, but the partitions could not be read again (%s).",
            error_name(scan));
        return scan;
    }
    return 0;
}

/* Clear the first and last sectors of a region about to become a
 * partition, so no old file system shows up in it. The region is free
 * space (in no partition): nothing of anyone's is lost. */
static int wipe_region(struct run *r, uint64_t start, uint64_t sectors)
{
    uint8_t *zero = kzalloc(WIPE_START * SECTOR_SIZE);
    if (zero == NULL)
        return -ENOMEM;
    uint64_t head = sectors < WIPE_START ? sectors : WIPE_START;
    int err = block_write(r->disk, start, (size_t)head, zero);
    if (err == 0 && sectors > WIPE_START + WIPE_END)
        err = block_write(r->disk, start + sectors - WIPE_END, WIPE_END, zero);
    if (err == 0)
        err = block_sync(r->disk);
    kfree(zero);
    return err;
}

static const char *fat_error_words(int err)
{
    switch (err) {
    case -ENOSPC: return "it is too small or too big for FAT32 (33 MiB to 2 TiB)";
    case -EIO:    return "the disk reported an error";
    case -EROFS:  return "it is read-only";
    case -EBUSY:  return "it is in use";
    default:      return error_name(err);
    }
}

/* ------------------------------------------------------- the operations -- */

static int op_new_table(struct run *r)
{
    bool has_data = r->t->kind == PT_WHOLE || r->t->kind == PT_UNKNOWN || r->t->count > 0 ||
                    (r->t->kind == PT_GPT && r->t->state != PT_OK);
    int err = 0;
    if (has_data && strcmp(r->rq->confirm, r->disk->name) != 0) {
        say(r, "This erases everything on %s. Its name \"%s\" must be typed to confirm.",
            r->disk->name, r->disk->name);
        err = -EACCES;
    } else if (r->rq->table == DISK_TABLE_MBR && r->disk->sectors > PT_MBR_LIMIT) {
        say(r, "%s is bigger than 2 TiB, more than an MBR can describe. Use GPT.",
            r->disk->name);
        err = -EINVAL;
    }
    if (err == 0)
        err = clear_the_way(r, NULL);
    if (err == 0)
        err = ptable_new(r->t, r->disk->sectors,
                         r->rq->table == DISK_TABLE_GPT ? PT_GPT : PT_MBR);
    if (err == -ENOSPC)
        say(r, "%s is too small for a partition table.", r->disk->name);
    else if (err == -ENOMEM)
        say(r, "Out of memory. Nothing was changed.");
    if (err == 0)
        err = claim(r);
    storage_unlock();
    if (err == 0)
        err = write_table(r, 100, 900, NULL);
    if (err == 0)
        say(r, "%s now has a new, empty %s partition table.", r->disk->name,
            r->rq->table == DISK_TABLE_GPT ? "GPT" : "MBR");
    return err;
}

static int op_create(struct run *r)
{
    struct disk_request *rq = r->rq;
    char size[24];
    size_text(rq->sectors * SECTOR_SIZE, size, sizeof size);
    int err = 0;
    if (!ptable_editable(r->t)) {
        say(r, "The partition table of %s can't be changed: %s.", r->disk->name,
            r->t->note[0] ? r->t->note : "there is none");
        err = -EINVAL;
    } else if (!ptable_has_free_entry(r->t)) {
        say(r, "The partition table of %s is full (%s).", r->disk->name,
            r->t->kind == PT_MBR ? "an MBR holds 4 partitions" : "no free entry");
        err = -ENOSPC;
    } else if (rq->start % PT_ALIGN != 0 || rq->sectors % PT_ALIGN != 0 ||
               rq->sectors < PT_ALIGN) {
        say(r, "A new partition must start and end on a 1 MiB boundary.");
        err = -EINVAL;
    } else if (!ptable_region_free(r->t, rq->start, rq->sectors, 0)) {
        say(r, "That space (%s at sector %lu) is not free, or not inside the usable part "
            "of the disk.", size, rq->start);
        err = -EINVAL;
    } else if ((rq->flags & DISK_REQ_FORMAT) && fat_format_fits(rq->sectors) < 0) {
        say(r, "%s is too small for FAT32 (it needs at least 33 MiB).", size);
        err = -ENOSPC;
    } else if ((rq->flags & DISK_REQ_FORMAT) && !label_ok(rq->label)) {
        say(r, "A FAT32 label has up to 11 letters, digits, spaces or $%%'-_@~`!(){}^#&.");
        err = -EINVAL;
    }
    if (err == 0)
        err = clear_the_way(r, NULL);
    uint32_t number = 0;
    if (err == 0) {
        static const uint8_t basic[16] = DISK_GUID_BASIC_DATA;
        static const uint8_t zero[16];
        const uint8_t *guid = memcmp(rq->type_guid, zero, 16) != 0 ? rq->type_guid : basic;
        uint8_t type = rq->mbr_type != 0 ? (uint8_t)rq->mbr_type : 0x0C;
        bool gpt = r->t->kind == PT_GPT;
        err = ptable_add(r->t, rq->start, rq->sectors, type, gpt ? guid : NULL,
                         gpt && rq->name[0] ? rq->name : NULL, &number);
        if (err < 0)
            say(r, "That partition can't be added: %s.",
                err == -EINVAL ? "the type or name is not valid" : error_name(err));
    }
    if (err == 0)
        err = claim(r);
    storage_unlock();
    if (err < 0)
        return err;

    char name[BLOCK_NAME_MAX];
    ksnprintf(name, sizeof name, "%sp%u", r->disk->name, number);
    set_device(r, name);
    set_phase(r, 20, "Clearing the new space");
    err = wipe_region(r, rq->start, rq->sectors);
    if (err < 0) {
        say(r, "Writing to %s failed (%s). Nothing was changed.", r->disk->name,
            error_name(err));
        return err;
    }
    bool format = rq->flags & DISK_REQ_FORMAT;
    err = write_table(r, 50, format ? 100 : 1000,
                      (rq->flags & DISK_REQ_MOUNT) ? name : NULL);
    if (err < 0)
        return err;
    if (!format) {
        say(r, "Partition %s (%s) was created. It is not formatted yet.", name, size);
        return 0;
    }
    storage_lock();
    struct block_device *dev = run_hold(r, block_get(name));
    storage_unlock();
    if (dev == NULL) {
        say(r, "Partition %s was created, but its device did not appear; it was not "
            "formatted.", name);
        return -EIO;
    }
    uint64_t first, end;
    ptable_usable(r->t, &first, &end);
    r->progress_low = 100;
    r->progress_high = 1000;
    struct fat_progress progress = { fat_report, NULL, r, NULL };
    err = fat_format_ex(dev, rq->label, end - rq->start, &progress);
    if (err < 0) {
        say(r, "Partition %s (%s) was created, but formatting it failed: %s. Format it "
            "again, or delete it.", name, size, fat_error_words(err));
        return err;
    }
    say(r, "Partition %s (%s) was created and formatted FAT32%s%s%s.", name, size,
        rq->label[0] ? " as \"" : "", rq->label, rq->label[0] ? "\"" : "");
    return 0;
}

static int op_delete(struct run *r)
{
    struct pt_entry *e;
    struct block_device *dev;
    int err = table_editable(r);
    if (err == 0)
        err = find_target(r, r->rq->number, &e, &dev);
    if (err == 0 && e == NULL) {
        say(r, "A file system on the whole disk is not a partition; use a new partition "
            "table to remove it.");
        err = -EINVAL;
    }
    if (err == 0)
        err = check_expected(r, e, dev);
    if (err == 0 && (e->logical || !ptable_editable(r->t))) {
        say(r, "%s can't be deleted here: %s.", dev->name,
            e->logical ? "Kovalen doesn't change logical partitions"
                       : r->t->note[0] ? r->t->note : "the table can't be changed");
        err = -EINVAL;
    }
    if (err == 0)
        err = check_confirmed(r, e, dev, "delete");
    if (err == 0)
        err = clear_the_way(r, NULL);
    char name[BLOCK_NAME_MAX], size[24];
    if (err == 0) {
        strlcpy(name, dev->name, sizeof name);
        size_text(e->sectors * SECTOR_SIZE, size, sizeof size);
        set_device(r, name);
        err = ptable_remove(r->t, r->rq->number);
        if (err < 0)
            say(r, "%s can't be deleted (%s).", name, error_name(err));
    }
    if (err == 0)
        err = claim(r);
    storage_unlock();
    if (err == 0)
        err = write_table(r, 100, 1000, NULL);
    if (err == 0)
        say(r, "Partition %s (%s) was deleted.", name, size);
    return err;
}

static int op_format(struct run *r)
{
    struct pt_entry *e;
    struct block_device *dev;
    int err = find_target(r, r->rq->number, &e, &dev);
    if (err == 0)
        err = check_expected(r, e, dev);
    bool ext4 = r->rq->flags & DISK_REQ_EXT4;
    bool exfat = r->rq->flags & DISK_REQ_EXFAT;
    if (err == 0 && !label_ok(r->rq->label)) {
        say(r, "A %s label has up to 11 letters, digits, spaces or $%%'-_@~`!(){}^#&.",
            ext4 || exfat ? "volume" : "FAT32");
        err = -EINVAL;
    }
    if (err == 0 && ext4 && dev->sectors < 4u * 2048u) {
        say(r, "%s is too small for ext4 (it needs at least 4 MiB).", dev->name);
        err = -ENOSPC;
    }
    if (err == 0 && exfat && exfat_format_fits(dev->sectors) < 0) {
        say(r, "%s is too small for exFAT (it needs at least 1 MiB).", dev->name);
        err = -ENOSPC;
    }
    if (err == 0 && !ext4 && !exfat && fat_format_fits(dev->sectors) < 0) {
        say(r, "%s is too small for FAT32 (it needs at least 33 MiB).", dev->name);
        err = -ENOSPC;
    }
    if (err == 0)
        err = check_confirmed(r, e, dev, "format");
    if (err == 0)
        err = clear_the_way(r, dev);
    char name[BLOCK_NAME_MAX];
    uint64_t grow_limit = 0;
    if (err == 0) {
        strlcpy(name, dev->name, sizeof name);
        set_device(r, name);
        if (e != NULL) {
            uint64_t first, end;
            ptable_usable(r->t, &first, &end);
            grow_limit = end > e->start ? end - e->start : 0;
        }
        err = claim(r);
    }
    storage_unlock();
    if (err < 0)
        return err;
    r->progress_low = 0;
    r->progress_high = 1000;
    if (ext4) {
        /* ext4_format reports no progress; it is quick (only metadata). */
        set_phase(r, 0, "Formatting ext4");
        err = ext4_format(dev, r->rq->label);
        if (err < 0) {
            say(r, "Formatting %s failed: %s. What was on it may be partly erased; format it "
                "again.", name, error_name(err));
            return err;
        }
        say(r, "%s was formatted ext4%s%s%s.", name, r->rq->label[0] ? " as \"" : "",
            r->rq->label, r->rq->label[0] ? "\"" : "");
        if (e != NULL && r->t->kind == PT_MBR && e->mbr_type != DISK_MBR_LINUX)
            say(r, "%s was formatted ext4. Its partition type still says something else; "
                "change the type to linux for other systems to see it.", name);
        return 0;
    }
    struct fat_progress progress = { fat_report, NULL, r, NULL };
    if (exfat) {
        err = exfat_format(dev, r->rq->label, &progress);
        if (err < 0) {
            say(r, "Formatting %s failed: %s. What was on it may be partly erased; format it "
                "again.", name, error_name(err));
            return err;
        }
        say(r, "%s was formatted exFAT%s%s%s.", name, r->rq->label[0] ? " as \"" : "",
            r->rq->label, r->rq->label[0] ? "\"" : "");
        if (e != NULL && r->t->kind == PT_MBR && e->mbr_type != DISK_MBR_NTFS_EXFAT)
            say(r, "%s was formatted exFAT. Its partition type still says something else; "
                "change the type to exfat for other systems to see it.", name);
        return 0;
    }
    err = fat_format_ex(dev, r->rq->label, grow_limit, &progress);
    if (err < 0) {
        say(r, "Formatting %s failed: %s. What was on it may be partly erased; format it "
            "again.", name, fat_error_words(err));
        return err;
    }
    say(r, "%s was formatted FAT32%s%s%s.", name, r->rq->label[0] ? " as \"" : "",
        r->rq->label, r->rq->label[0] ? "\"" : "");
    if (e != NULL && r->t->kind == PT_MBR && e->mbr_type != 0x0B && e->mbr_type != 0x0C &&
        e->mbr_type != 0xEF)
        say(r, "%s was formatted FAT32. Its partition type still says something else; "
            "change the type to FAT32 for other systems to see it.", name);
    return 0;
}

static int op_set(struct run *r)
{
    struct disk_request *rq = r->rq;
    struct pt_entry *e;
    struct block_device *dev;
    bool table = rq->flags & (DISK_REQ_SET_NAME | DISK_REQ_SET_TYPE);
    bool label = rq->flags & DISK_REQ_SET_LABEL;
    int err = table ? table_editable(r) : 0;
    if (err == 0)
        err = find_target(r, rq->number, &e, &dev);
    if (err == 0)
        err = check_expected(r, e, dev);
    if (err == 0 && table && (e == NULL || e->logical || !ptable_editable(r->t))) {
        say(r, "The partition table entry of %s can't be changed here.", dev->name);
        err = -EINVAL;
    }
    if (err == 0 && (rq->flags & DISK_REQ_SET_NAME) && r->t->kind != PT_GPT) {
        say(r, "Only GPT partitions have names.");
        err = -EINVAL;
    }
    bool writable = false;
    if (err == 0 && label && (!is_fat(probe_fs(dev, &writable)) || !label_ok(rq->label))) {
        say(r, "Only FAT volumes get labels here, of up to 11 letters, digits, spaces or "
            "$%%'-_@~`!(){}^#&.");
        err = -EINVAL;
    }
    if (err == 0 && (rq->flags & DISK_REQ_SET_TYPE))
        err = check_confirmed(r, e, dev, "change the type of");
    if (err == 0)
        err = clear_the_way(r, table ? NULL : dev);
    char name[BLOCK_NAME_MAX];
    if (err == 0) {
        strlcpy(name, dev->name, sizeof name);
        set_device(r, name);
        if (rq->flags & DISK_REQ_SET_TYPE) {
            static const uint8_t zero[16];
            if ((r->t->kind == PT_GPT && memcmp(rq->type_guid, zero, 16) == 0) ||
                (r->t->kind == PT_MBR && rq->mbr_type == 0))
                err = -EINVAL;
            else
                err = ptable_set_type(r->t, rq->number, (uint8_t)rq->mbr_type, rq->type_guid);
        }
        if (err == 0 && (rq->flags & DISK_REQ_SET_NAME))
            err = ptable_set_name(r->t, rq->number, rq->name);
        if (err < 0)
            say(r, "That %s is not valid.", (rq->flags & DISK_REQ_SET_NAME) ? "name or type"
                                                                             : "type");
    }
    if (err == 0)
        err = claim(r);
    storage_unlock();
    if (err == 0 && table)
        err = write_table(r, 100, label ? 500 : 1000, NULL);
    if (err == 0 && label) {
        set_phase(r, 600, "Writing the label");
        storage_lock();
        dev = run_hold(r, block_get(name));
        storage_unlock();
        err = dev != NULL ? fat_set_label(dev, rq->label) : -ENODEV;
        if (err < 0) {
            say(r, "%s%s could not get the new label: %s.", table ? "The table was changed, "
                "but " : "", name, err == -EINVAL ? "the volume was not unmounted cleanly; "
                "check it first" : error_name(err));
            return err;
        }
    }
    if (err == 0)
        say(r, "%s was changed.", name);
    return err;
}

/* What a resizable volume allows: FAT32 grows and shrinks; ext4 only
 * grows (its journal makes that safe; an unclean one is replayed first). */
struct resize_limits {
    bool     ext4;
    uint64_t size;                      /* the file system's, in sectors   */
    uint64_t min_sectors, max_sectors;
    char     why_max[200];              /* ext4: why not bigger            */
};

/* Is `dev` a volume that can be resized: FAT32 (unmounted cleanly) or
 * ext4? *lim filled. Storage lock held. */
static int resizable(struct run *r, struct block_device *dev, struct resize_limits *lim)
{
    bool writable;
    uint32_t fs = probe_fs(dev, &writable);
    memset(lim, 0, sizeof *lim);
    struct ext4_grow_info info;
    if (fs == DISK_FS_EXT4 && ext4_grow_peek(dev, &info) == 0) {
        lim->ext4 = true;
        lim->size = info.sectors;
        lim->min_sectors = info.sectors;
        lim->max_sectors = info.max_sectors;
        strlcpy(lim->why_max, info.why_not, sizeof lim->why_max);
        return 0;
    }
    struct fat_peek peek;
    if (fs != DISK_FS_FAT32 || fat_peek(dev, &peek) < 0) {
        say(r, "%s holds no FAT32 or ext4 volume. Kovalen resizes only those: making the "
            "partition bigger would give the file system inside no more room.", dev->name);
        return -EINVAL;
    }
    if (!peek.clean && storage_mount_point(dev, (char[FILE_PATH_MAX]){ 0 }) < 0) {
        say(r, "%s was not unmounted cleanly. Check and repair it first.", dev->name);
        return -EINVAL;
    }
    lim->size = peek.total_sectors;
    lim->min_sectors = peek.min_sectors;
    lim->max_sectors = peek.max_sectors;
    return 0;
}

/* "can grow to 2 GiB at most: ..." for the volume on `name`. */
static void say_too_big(struct run *r, const char *name, const struct resize_limits *lim,
                        const char *ending)
{
    char max[24];
    size_text(lim->max_sectors * SECTOR_SIZE, max, sizeof max);
    if (lim->ext4 && lim->max_sectors <= lim->size)
        say(r, "The ext4 volume on %s can't grow: %s.%s", name, lim->why_max, ending);
    else if (lim->ext4)
        say(r, "The ext4 volume on %s can grow to %s at most: %s.%s", name, max,
            lim->why_max, ending);
    else
        say(r, "The FAT32 volume on %s can grow to %s at most: its allocation table was "
            "made for that size (it was formatted without more room to grow).%s", name, max,
            ending);
}

static int grow_fs(const struct resize_limits *lim, struct block_device *dev, uint64_t sectors,
                   char *why, size_t size)
{
    return lim->ext4 ? ext4_grow(dev, sectors, why, size) : fat_resize(dev, sectors, why, size);
}

static int op_resize(struct run *r)
{
    struct disk_request *rq = r->rq;
    struct pt_entry *e;
    struct block_device *dev;
    struct resize_limits lim;
    int err = table_editable(r);
    if (err == 0)
        err = find_target(r, rq->number, &e, &dev);
    if (err == 0 && e == NULL) {
        say(r, "A file system on the whole disk can't be resized.");
        err = -EINVAL;
    }
    if (err == 0)
        err = check_expected(r, e, dev);
    if (err == 0 && (e->logical || !ptable_editable(r->t))) {
        say(r, "%s can't be resized here.", dev->name);
        err = -EINVAL;
    }
    if (err == 0)
        err = resizable(r, dev, &lim);
    uint64_t old_sectors = err == 0 ? e->sectors : 0;
    bool grow = rq->sectors > old_sectors;
    /* The same size, with an ext4 volume smaller than its partition (the
     * partition was made bigger by another tool, or growing the file
     * system failed last time): only the file system grows. */
    bool fs_only = err == 0 && rq->sectors == old_sectors && lim.ext4 &&
                   lim.size < old_sectors;
    char size[24];
    size_text(rq->sectors * SECTOR_SIZE, size, sizeof size);
    if (err == 0 && rq->sectors == old_sectors && !fs_only) {
        say(r, "%s already has that size%s.", dev->name,
            lim.ext4 ? ", and its volume fills it" : "");
        err = -EINVAL;
    } else if (err == 0 && lim.ext4 && rq->sectors < old_sectors) {
        say(r, "Kovalen can only make ext4 volumes bigger, not smaller (Linux's resize2fs "
            "can shrink them).");
        err = -EINVAL;
    } else if (err == 0 && fs_only && rq->sectors > lim.max_sectors) {
        say_too_big(r, dev->name, &lim, "");
        err = -ENOSPC;
    } else if (err == 0 && fs_only) {
        /* Nothing to check about the table. */
    } else if (err == 0 && (e->start + rq->sectors) % PT_ALIGN != 0) {
        say(r, "The new end must be on a 1 MiB boundary.");
        err = -EINVAL;
    } else if (err == 0 && grow && !ptable_region_free(r->t, e->start, rq->sectors, rq->number)) {
        say(r, "There is not enough free space right after %s for %s.", dev->name, size);
        err = -EINVAL;
    } else if (err == 0 && rq->sectors > lim.max_sectors) {
        say_too_big(r, dev->name, &lim, "");
        err = -ENOSPC;
    } else if (err == 0 && rq->sectors < lim.min_sectors) {
        say(r, "%s would be too small for FAT32.", size);
        err = -ENOSPC;
    }
    if (err == 0)
        err = check_confirmed(r, e, dev, "resize");
    if (err == 0)
        err = clear_the_way(r, NULL);
    char name[BLOCK_NAME_MAX];
    if (err == 0) {
        strlcpy(name, dev->name, sizeof name);
        set_device(r, name);
        err = claim(r);
    }
    storage_unlock();
    if (err < 0)
        return err;

    char why[200];
    if (fs_only) {
        set_phase(r, 100, "Growing the file system");
        err = ext4_grow(dev, rq->sectors, why, sizeof why);
        if (err < 0) {
            say(r, "The volume on %s could not grow: %s Nothing was changed.", name, why);
            return err;
        }
        struct ext4_grow_info now;
        if (ext4_grow_peek(dev, &now) == 0 && now.sectors == lim.size)
            say(r, "The volume on %s already uses all of its partition it can: the rest is "
                "too small for another block group.", name);
        else
            say(r, "The volume on %s now fills its partition (%s).", name, size);
        return 0;
    }
    if (grow) {
        /* 1. The partition (its file system keeps its old size: valid). */
        err = ptable_set_size(r->t, rq->number, rq->sectors);
        if (err == 0)
            err = write_table(r, 50, 500, NULL);
        else
            say(r, "The new size doesn't fit (%s). Nothing was changed.", error_name(err));
        if (err < 0)
            return err;
        /* 2. The file system. */
        set_phase(r, 600, "Growing the file system");
        storage_lock();
        dev = run_hold(r, block_get(name));
        storage_unlock();
        err = dev != NULL ? grow_fs(&lim, dev, rq->sectors, why, sizeof why) : -ENODEV;
        if (err < 0) {
            say(r, "The partition %s was made bigger, but its file system could not grow: "
                "%s The volume still works at its old size.%s", name,
                dev != NULL ? why : "the device disappeared.",
                lim.ext4 ? " 'disk grow' tries again." : "");
            return err;
        }
        say(r, "%s now has %s.", name, size);
        return 0;
    }
    /* SHRINK: 1. the file system (only if nothing is past the new end). */
    set_phase(r, 100, "Shrinking the file system");
    err = fat_resize(dev, rq->sectors, why, sizeof why);
    if (err < 0) {
        say(r, "%s can't be made smaller: %s Nothing was changed.", name, why);
        return err;
    }
    /* 2. The partition. */
    err = ptable_set_size(r->t, rq->number, rq->sectors);
    if (err == 0)
        err = write_table(r, 500, 1000, NULL);
    else
        say(r, "The partition could not be made smaller (%s).", error_name(err));
    if (err < 0) {
        mutex_lock(&job_lock);
        size_t used = strlen(r->job->pub.message);
        ksnprintf(r->job->pub.message + used, sizeof r->job->pub.message - used,
                  " The file system was already made smaller; the volume works.");
        mutex_unlock(&job_lock);
        return err;
    }
    say(r, "%s now has %s.", name, size);
    return 0;
}

static int op_merge(struct run *r)
{
    struct disk_request *rq = r->rq;
    struct pt_entry *a, *b;
    struct block_device *keep, *lose;
    struct resize_limits lim;
    int err = table_editable(r);
    if (err == 0)
        err = find_target(r, rq->number, &a, &keep);
    if (err == 0)
        err = find_target(r, rq->number2, &b, &lose);
    if (err == 0 && (a == NULL || b == NULL)) {
        say(r, "Only partitions can be merged.");
        err = -EINVAL;
    }
    if (err == 0)
        err = check_expected(r, a, keep);
    if (err == 0 && (a->logical || b->logical || !ptable_editable(r->t))) {
        say(r, "These partitions can't be merged here.");
        err = -EINVAL;
    }
    uint64_t merged = 0;
    if (err == 0) {
        /* b must follow a, with nothing but free space between them. */
        uint64_t a_end = a->start + a->sectors;
        bool next = b->start >= a_end &&
                    (b->start == a_end || ptable_region_free(r->t, a_end, b->start - a_end, 0));
        merged = b->start + b->sectors - a->start;
        if (!next) {
            say(r, "%s must come right after %s on the disk (free space between them is "
                "fine) to be merged into it.", lose->name, keep->name);
            err = -EINVAL;
        }
    }
    if (err == 0)
        err = resizable(r, keep, &lim);
    if (err == 0 && merged > lim.max_sectors) {
        say_too_big(r, keep->name, &lim, " That is less than the two partitions together, "
                    "so they can't be merged.");
        err = -ENOSPC;
    }
    if (err == 0)
        err = check_confirmed(r, b, lose, "delete");
    if (err == 0)
        err = check_confirmed(r, a, keep, "resize");
    if (err == 0)
        err = clear_the_way(r, NULL);
    char name[BLOCK_NAME_MAX], gone[BLOCK_NAME_MAX];
    if (err == 0) {
        strlcpy(name, keep->name, sizeof name);
        strlcpy(gone, lose->name, sizeof gone);
        set_device(r, name);
        /* One table write: the second partition gone, the first bigger. */
        err = ptable_remove(r->t, rq->number2);
        if (err == 0)
            err = ptable_set_size(r->t, rq->number, merged);
        if (err < 0)
            say(r, "The merged partition doesn't fit (%s). Nothing was changed.",
                error_name(err));
    }
    if (err == 0)
        err = claim(r);
    storage_unlock();
    if (err == 0)
        err = write_table(r, 50, 500, NULL);
    if (err < 0)
        return err;
    set_phase(r, 600, "Growing the file system");
    storage_lock();
    keep = run_hold(r, block_get(name));
    storage_unlock();
    char why[200];
    err = keep != NULL ? grow_fs(&lim, keep, merged, why, sizeof why) : -ENODEV;
    char size[24];
    size_text(merged * SECTOR_SIZE, size, sizeof size);
    if (err < 0) {
        say(r, "%s was deleted and %s made bigger, but its file system could not grow: %s "
            "The volume still works at its old size.", gone, name,
            keep != NULL ? why : "the device disappeared.");
        return err;
    }
    say(r, "%s was merged into %s, which now has %s.", gone, name, size);
    return 0;
}

/* What op_check checks: the volume kinds it knows. */
enum check_kind { CHECK_FAT, CHECK_EXFAT, CHECK_EXT4 };

struct check_call {
    enum check_kind          kind;
    bool                     repair;
    struct fat_check_report  report;        /* CHECK_FAT                     */
    struct fat_progress      progress;
    struct exfat_fsck_report exfat;         /* CHECK_EXFAT                   */
    struct ext4_check_report ext4;          /* CHECK_EXT4                    */
};

static int check_mounted(struct filesystem *fs, void *argument)
{
    struct check_call *c = argument;
    switch (c->kind) {
    case CHECK_EXFAT:
        return exfat_fsck(fs, &c->exfat, NULL, NULL);
    case CHECK_EXT4:
        return ext4_check(fs, &c->ext4);
    case CHECK_FAT:
        break;
    }
    if (!fat_is_fat(fs))
        return -EINVAL;
    return fat_check_ex(fs, c->repair, &c->report, &c->progress);
}

/* The outcome of an exFAT or ext4 check in words (FAT32's is in op_check). */
static void say_checked(struct run *r, const struct check_call *c, const char *name)
{
    if (c->kind == CHECK_EXFAT) {
        const struct exfat_fsck_report *x = &c->exfat;
        uint32_t problems = exfat_fsck_problems(x);
        if (c->repair && x->refused[0] != '\0')
            say(r, "%s: %u problem%s found; not repaired: %s.", name, problems,
                problems == 1 ? "" : "s", x->refused);
        else if (c->repair && problems > 0)
            say(r, "%s: %u problem%s found, %u fix%s made%s.", name, problems,
                problems == 1 ? "" : "s", x->repaired, x->repaired == 1 ? "" : "es",
                x->dirty_cleared ? "; the volume is marked clean" : "");
        else if (problems == 0)
            say(r, "No problems found on %s: %u folders, %u files%s.", name, x->directories,
                x->files, x->marked_dirty && !x->dirty_cleared
                              ? " (marked as not unmounted cleanly)" : "");
        else
            say(r, "%s: %u lost clusters, %u broken chains, %u cross-links, %u wrong sizes, "
                "%u wrong checksums, %u stray entries, %u used but marked free, %u files "
                "listed twice. Repair to fix them.", name, x->lost_clusters, x->bad_chains,
                x->cross_links, x->bad_sizes, x->bad_checksums, x->stray_entries,
                x->used_but_free, x->duplicate_sets);
        return;
    }
    const struct ext4_check_report *e = &c->ext4;
    if (e->problems == 0)
        say(r, "No problems found on %s: %u folders, %u files and folders in all%s.", name,
            e->folders, e->inodes,
            e->journal_pending ? " (its journal holds changes not yet replayed)" : "");
    else
        say(r, "%s: %u problems - %u bad inodes, %u blocks outside it, %u blocks owned twice, "
            "%u lost blocks, %u used but marked free, %u wrong counts, %u wrong link counts, "
            "%u bad entries. Kovalen doesn't repair ext4; Linux's e2fsck does.", name,
            e->problems, e->bad_inodes, e->bad_blocks, e->claimed_twice, e->lost_blocks,
            e->used_but_free, e->bad_counts, e->bad_links, e->bad_entries);
}

static int op_check(struct run *r)
{
    struct pt_entry *e;
    struct block_device *dev;
    bool repair = r->rq->flags & DISK_REQ_REPAIR;
    int err = find_target(r, r->rq->number, &e, &dev);
    bool writable;
    enum check_kind kind = CHECK_FAT;
    if (err == 0)
        err = check_expected(r, e, dev);
    if (err == 0) {
        uint32_t found = probe_fs(dev, &writable);
        if (found == DISK_FS_EXFAT) {
            kind = CHECK_EXFAT;
        } else if (found == DISK_FS_EXT4) {
            kind = CHECK_EXT4;
        } else if (!is_fat(found)) {
            say(r, "%s holds no FAT, exFAT or ext4 volume; only those can be checked here.",
                dev->name);
            err = -EINVAL;
        }
    }
    if (err == 0 && repair && kind == CHECK_EXT4) {
        say(r, "%s holds ext4: Kovalen checks ext4 volumes but doesn't repair them (Linux's "
            "e2fsck does). Nothing was changed.", dev->name);
        err = -ENOSYS;
    }
    if (err == 0 && repair && dev->read_only) {
        say(r, "%s is read-only (%s): it can be checked, not repaired.", dev->name,
            dev->read_only_reason[0] ? dev->read_only_reason : "the device");
        err = -EROFS;
    }
    if (err == 0 && repair)
        err = check_confirmed(r, e, dev, "repair");
    char path[FILE_PATH_MAX], name[BLOCK_NAME_MAX];
    bool was_mounted = err == 0 && storage_mount_point(dev, path) == 0;
    if (err == 0 && repair && (r->rq->flags & DISK_REQ_UNMOUNT_FIRST))
        err = clear_the_way(r, dev);
    bool mounted = err == 0 && storage_mount_point(dev, path) == 0;
    /* Unmounted for the repair: mounted again once it is done, whatever
     * the outcome (a refused repair wrote nothing). */
    r->remount = was_mounted && !mounted;
    struct filesystem *fs = NULL;
    if (err == 0) {
        strlcpy(name, dev->name, sizeof name);
        set_device(r, name);
        if (kind == CHECK_EXFAT && repair && mounted) {
            /* exFAT is repaired unmounted (exfat_fsck_device). */
            say(r, "%s is mounted at %s; an exFAT volume is repaired unmounted. Nothing was "
                "changed.", name, path);
            err = -EBUSY;
        } else if (kind == CHECK_EXT4 && !mounted) {
            /* Opening ext4 replays its journal, which writes: a check
             * looks at the volume as it is mounted, not behind its back. */
            say(r, "%s isn't mounted; mount it first, then check it (opening an ext4 volume "
                "replays its journal). Nothing was changed.", name);
            err = -ENOENT;
        } else if (kind == CHECK_EXFAT && !mounted) {
            /* The disk claimed: nothing mounts it while it is checked. */
            err = claim(r);
        } else if (kind == CHECK_FAT && !mounted) {
            /* Privately mounted for the check: the block user it holds
             * keeps everyone else from mounting it meanwhile. */
            err = fat_mount_private(dev, !repair, &fs);
            if (err < 0)
                say(r, "The volume on %s could not be opened (%s).", name, error_name(err));
        }
    }
    storage_unlock();
    if (err < 0)
        return err;

    struct check_call *c = kzalloc(sizeof *c);
    if (c == NULL) {
        if (fs != NULL)
            fat_unmount_private(fs);
        say(r, "Out of memory.");
        return -ENOMEM;
    }
    c->kind = kind;
    c->repair = repair;
    c->progress = (struct fat_progress){ fat_report, fat_cancelled, r,
                                         repair ? repair_should_stop : NULL };
    r->progress_low = 0;
    r->progress_high = 1000;
    /* Only FAT's check reports progress and can stop part way. */
    allow_cancel(r, !repair && kind == CHECK_FAT);
    set_phase(r, 0, repair ? "Checking and repairing" : "Checking");
    if (mounted) {
        err = vfs_with_filesystem(path, check_mounted, c);
    } else if (kind == CHECK_EXFAT) {
        err = exfat_fsck_device_ex(dev, repair, &c->exfat, NULL, NULL,
                                   repair ? repair_should_stop : NULL, r);
    } else {
        mutex_lock(&fs->lock);          /* fat_check's rule, private or not */
        err = fat_check_ex(fs, repair, &c->report, &c->progress);
        mutex_unlock(&fs->lock);
    }
    allow_cancel(r, false);
    if (fs != NULL)
        fat_unmount_private(fs);
    const struct fat_check_report *rep = &c->report;
    uint32_t problems = rep->lost_clusters + rep->bad_chains + rep->cross_links +
                        rep->size_mismatches + rep->fat_copies_differ +
                        (rep->free_count_wrong ? 1 : 0);
    if (err == -ECANCELED && repair) {
        /* Only the shutdown stops a repair (it can't be cancelled). */
        if (kind == CHECK_EXFAT)
            say(r, "The repair of %s was stopped by the shutdown at a safe point: %u fix%s "
                "made so far %s written. It keeps its \"not unmounted cleanly\" mark until a repair "
                "finishes: repair it again.", name, c->exfat.repaired,
                c->exfat.repaired == 1 ? "" : "es", c->exfat.repaired == 1 ? "is" : "are");
        else
            say(r, "The repair of %s was stopped by the shutdown at a safe point: what it "
                "fixed so far is written. Repair it again to finish.", name);
    } else if (err == -ECANCELED) {
        say(r, "The check of %s was stopped. Nothing was changed.", name);
    } else if (err == -EBUSY) {
        say(r, "%s can't be repaired while files are open on it. Close them, or unmount it, "
            "and try again.", name);
    } else if (err == -EFBIG) {
        say(r, "%s is too big to check in memory. Nothing was changed.", name);
    } else if (err < 0) {
        say(r, "Checking %s failed: %s.", name, error_name(err));
    } else if (kind != CHECK_FAT) {
        say_checked(r, c, name);
        /* A repair that was refused changed nothing: say so by the result. */
        if (kind == CHECK_EXFAT && repair && c->exfat.refused[0] != '\0')
            err = -ENOSYS;
    } else if (problems == 0) {
        say(r, "No problems found on %s: %u folders, %u files.", name, rep->directories,
            rep->files);
    } else {
        say(r, "%s: %u lost clusters, %u broken chains, %u cross-links, %u wrong sizes, "
            "%u FAT sectors whose copies differ%s. %s", name, rep->lost_clusters,
            rep->bad_chains, rep->cross_links, rep->size_mismatches, rep->fat_copies_differ,
            rep->free_count_wrong ? ", a wrong free count" : "",
            repair ? "Repaired what could be repaired." : "Repair to fix them.");
    }
    kfree(c);
    return err;
}

static int op_mount(struct run *r, bool mount)
{
    struct pt_entry *e;
    struct block_device *dev;
    int err = find_target(r, r->rq->number, &e, &dev);
    char path[FILE_PATH_MAX], name[BLOCK_NAME_MAX];
    if (err == 0) {
        strlcpy(name, dev->name, sizeof name);
        set_device(r, name);
        bool mounted = storage_mount_point(dev, path) == 0;
        if (mount && mounted) {
            say(r, "%s is already mounted at %s.", name, path);
            err = -EBUSY;
        } else if (!mount && !mounted) {
            say(r, "%s is not mounted.", name);
            err = -EINVAL;
        } else if (mount) {
            set_phase(r, 300, "Mounting");
            err = storage_mount_locked(dev, path);
            if (err == 0) {
                mutex_lock(&job_lock);
                strlcpy(r->job->pub.mount, path, sizeof r->job->pub.mount);
                mutex_unlock(&job_lock);
                say(r, "%s was mounted at %s.", name, path);
            } else {
                say(r, "%s could not be mounted: %s.", name,
                    err == -EINVAL ? "it holds no file system Kovalen can read"
                                   : error_name(err));
            }
        } else {
            set_phase(r, 300, "Writing its data and unmounting");
            err = storage_unmount_locked(path);
            if (err == 0)
                say(r, "%s was unmounted (it was at %s).", name, path);
            else
                say_unmount_failed(r, name, path, err);
        }
    }
    storage_unlock();
    return err;
}

static int op_repair_table(struct run *r)
{
    int err = 0;
    if (r->t->kind != PT_GPT ||
        (r->t->state != PT_PRIMARY_BAD && r->t->state != PT_BACKUP_BAD)) {
        say(r, "Only a GPT with one damaged copy can be repaired this way.");
        err = -EINVAL;
    }
    for (size_t i = 0; err == 0 && i < r->t->count; i++)
        if (r->t->e[i].bad) {
            say(r, "The table's entries are damaged too; it can't be repaired safely.");
            err = -EINVAL;
        }
    if (err == 0)
        err = clear_the_way(r, NULL);
    if (err == 0)
        err = claim(r);
    storage_unlock();
    if (err == 0)
        err = write_table(r, 100, 1000, NULL);
    if (err == 0)
        say(r, "Both copies of the GPT of %s were written again from the good one.",
            r->disk->name);
    return err;
}

/* The unwritten data of a disk whose writes failed (block.h, WHEN WRITES
 * FAIL): write it once more, or drop it. Neither reads the table. */
static int op_unwritten(struct run *r, bool retry)
{
    struct block_device *disk = r->disk;
    uint64_t kept = __atomic_load_n(&disk->failed_blocks, __ATOMIC_RELAXED);
    storage_unlock();
    char size[24];
    size_text(kept * 4096, size, sizeof size);
    if (kept == 0) {
        say(r, "%s has no unwritten data. Nothing was done.", disk->name);
        return 0;
    }
    if (retry) {
        set_phase(r, 100, "Writing the unwritten data");
        int err = block_retry_failed(disk);
        uint64_t left = __atomic_load_n(&disk->failed_blocks, __ATOMIC_RELAXED);
        if (err == 0) {
            say(r, "The unwritten data of %s (%s) was written.%s", disk->name, size,
                disk->read_only ? "" : " The disk can be written again.");
        } else if (err == -EBUSY) {
            say(r, "%s: a retry is already running.", disk->name);
        } else if (left > 0) {
            size_text(left * 4096, size, sizeof size);
            say(r, "%s still refuses writes: %s of unwritten data is still kept, and the disk "
                "stays read-only. Retry later, or discard it.", disk->name, size);
        } else {
            say(r, "The unwritten data of %s was written, but the disk could not make it "
                "permanent (%s).", disk->name, error_name(err));
        }
        return err;
    }
    set_phase(r, 100, "Discarding the unwritten data");
    int64_t lost = block_discard_failed(disk);
    if (lost < 0) {
        say(r, "%s: a retry is running; nothing was discarded.", disk->name);
        return (int)lost;
    }
    size_text((uint64_t)lost * DISK_SECTOR, size, sizeof size);
    say(r, "%s of unwritten data of %s was discarded: it is lost. The disk stays read-only "
        "until it is plugged in again or Kovalen restarts.", size, disk->name);
    return 0;
}

static bool op_writes(uint32_t op, uint32_t flags)
{
    /* Retry and discard are what a disk read-only after failed writes is
     * for: block_retry_failed decides what may be written. */
    if (op == DISK_OP_MOUNT || op == DISK_OP_UNMOUNT || op == DISK_OP_RETRY_WRITES ||
        op == DISK_OP_DISCARD_WRITES)
        return false;
    if (op == DISK_OP_CHECK)
        return flags & DISK_REQ_REPAIR;
    return true;
}

/* Would this job write on the boot partitions of the stick Kovalen
 * started from? Why, or NULL. (ptable_write and the block layer refuse
 * it too; this says so before anything is begun.) */
static const char *touches_boot(const struct disk_request *rq, struct ptable *t,
                                uint64_t boot_end)
{
    if (rq->op == DISK_OP_NEW_TABLE || rq->op == DISK_OP_REPAIR_TABLE)
        return "a new partition table would remove them";
    if (rq->op == DISK_OP_CREATE)
        return rq->start < boot_end ? "the new partition would start among them" : NULL;
    if (rq->number == 0)
        return "this would change the whole disk";
    const struct pt_entry *e = ptable_find(t, rq->number);
    if (e != NULL && e->start < boot_end)
        return "this partition is one of them";
    if (rq->op == DISK_OP_MERGE) {
        e = ptable_find(t, rq->number2);
        if (e != NULL && e->start < boot_end)
            return "the other partition is one of them";
    }
    return NULL;
}

/* The one job on a read-only disk: a plain new partition (no format) in
 * the own space of the stick Kovalen started from, started without
 * usbdisk=rw (block.h, "THE BOOT STICK'S OWN SPACE"). ptable_write and the
 * block layer decide again, sector by sector; this only lets it begin. */
static bool own_space_create(const struct disk_request *rq, struct block_device *disk)
{
    return rq->op == DISK_OP_CREATE && !(rq->flags & DISK_REQ_FORMAT) &&
           rq->start >= disk->own_start && block_own_space_active(disk);
}

/* One job, start to end. Returns 0 or the error; the message is set. */
static int run_job(struct run *r)
{
    struct disk_request *rq = r->rq;
    r->t = kmalloc(sizeof *r->t);
    if (r->t == NULL) {
        say(r, "Out of memory. Nothing was done.");
        return -ENOMEM;
    }
    memset(r->t, 0, sizeof *r->t);
    storage_lock();
    r->disk = block_get(rq->disk);      /* given back when the job ends */
    int err = 0;
    if (r->disk == NULL || r->disk->parent != NULL) {
        say(r, "There is no disk \"%s\" (was it unplugged?). Nothing was done.", rq->disk);
        err = -ENODEV;
    } else if (r->job->plug != 0 && r->disk->plug != r->job->plug) {
        say(r, "%s is another disk now: the one asked about was unplugged and this one "
            "took its name. Nothing was done.", r->disk->name);
        err = -ESTALE;
    } else if (op_writes(rq->op, rq->flags) && r->disk->read_only &&
               !own_space_create(rq, r->disk)) {
        say(r, "%s is read-only (%s). Nothing was written.", r->disk->name,
            r->disk->read_only_reason[0] ? r->disk->read_only_reason : "the device");
        err = -EROFS;
    } else if (block_claimed(r->disk)) {
        say(r, "%s is being changed by something else. Nothing was done.", r->disk->name);
        err = -EBUSY;
    } else if (block_waiting(r->disk)) {
        /* Away for a moment (K710): reading its table would wait for it
         * with the storage lock held, holding up every other disk (K712). */
        say(r, "%s went away for a moment and Kovalen is waiting for it to come back. "
            "Try again once it is back. Nothing was done.", r->disk->name);
        err = -EAGAIN;
    } else if (rq->op == DISK_OP_RETRY_WRITES || rq->op == DISK_OP_DISCARD_WRITES) {
        set_phase(r, 0, "Checking");
        return op_unwritten(r, rq->op == DISK_OP_RETRY_WRITES);
    } else if (ptable_read(r->disk, r->t) < 0) {
        say(r, "Out of memory. Nothing was done.");
        err = -ENOMEM;
    } else if (op_writes(rq->op, rq->flags) && r->disk->boot_end != 0) {
        const char *why = touches_boot(rq, r->t, r->disk->boot_end);
        if (why != NULL) {
            say(r, "%s holds the system Kovalen started from, so its boot partitions (the "
                "first %lu MiB) never change - %s. Nothing was done.", r->disk->name,
                (unsigned long)((r->disk->boot_end + 2047) / 2048), why);
            err = -EROFS;
        }
    }
    if (err < 0) {
        storage_unlock();
        return err;
    }
    set_phase(r, 0, "Checking");
    /* Each operation unlocks the storage lock itself, once its checks are
     * done (before any long work). */
    switch (rq->op) {
    case DISK_OP_NEW_TABLE:    err = op_new_table(r); break;
    case DISK_OP_CREATE:       err = op_create(r); break;
    case DISK_OP_DELETE:       err = op_delete(r); break;
    case DISK_OP_FORMAT:       err = op_format(r); break;
    case DISK_OP_SET:          err = op_set(r); break;
    case DISK_OP_RESIZE:       err = op_resize(r); break;
    case DISK_OP_MERGE:        err = op_merge(r); break;
    case DISK_OP_CHECK:        err = op_check(r); break;
    case DISK_OP_MOUNT:        err = op_mount(r, true); break;
    case DISK_OP_UNMOUNT:      err = op_mount(r, false); break;
    case DISK_OP_REPAIR_TABLE: err = op_repair_table(r); break;
    default:
        storage_unlock();
        say(r, "Unknown operation.");
        err = -EINVAL;
        break;
    }
    return err;
}

static int worker_main(void *argument)
{
    (void)argument;
    for (;;) {
        semaphore_down_idle(&work);
        mutex_lock(&job_lock);
        struct job *job = current;
        bool cancelled = job != NULL && job->cancel;
        if (job != NULL)
            job->pub.state = cancelled ? DISK_JOB_CANCELLED : DISK_JOB_RUNNING;
        if (cancelled) {
            job->pub.result = -ECANCELED;
            strlcpy(job->pub.message, "Cancelled before it started.", sizeof job->pub.message);
            current = NULL;
        }
        mutex_unlock(&job_lock);
        if (job == NULL || cancelled)
            continue;

        /* The shutdown waits for a job holding this (shell/power.h): one
         * picked up after it began is not started at all. */
        int hold = power_hold("the disk manager's job");
        if (hold < 0) {
            mutex_lock(&job_lock);
            job->pub.result = -ECANCELED;
            job->pub.state = DISK_JOB_CANCELLED;
            strlcpy(job->pub.phase, "Stopped", sizeof job->pub.phase);
            strlcpy(job->pub.message, hold == -ESHUTTINGDOWN ? "The computer is shutting down: nothing "
                    "was done." : "Too much kernel disk work at once: nothing was done.",
                    sizeof job->pub.message);
            current = NULL;
            mutex_unlock(&job_lock);
            continue;
        }
        struct run *r = kzalloc(sizeof *r);
        int err;
        if (r == NULL) {
            err = -ENOMEM;
            mutex_lock(&job_lock);
            strlcpy(job->pub.message, "Out of memory. Nothing was done.",
                    sizeof job->pub.message);
            mutex_unlock(&job_lock);
        } else {
            r->job = job;
            r->rq = &job->req;
            err = run_job(r);
            if (r->claimed)
                block_unclaim(r->disk);
            /* Mount what was asked for, once the claim is gone - not
             * while the computer shuts down: the volumes are being
             * unmounted, and one mounted now would be cut dirty. */
            mutex_lock(&job_lock);
            bool may_mount = !stopping;
            mutex_unlock(&job_lock);
            if (may_mount && err == 0 && (job->req.flags & DISK_REQ_MOUNT) &&
                (job->req.op == DISK_OP_CREATE || job->req.op == DISK_OP_FORMAT) &&
                job->pub.device[0] != '\0')
                mount_after(r, job->pub.device);
            else if (may_mount && r->remount && job->pub.device[0] != '\0')
                mount_after(r, job->pub.device);
            if (r->t != NULL)
                ptable_free(r->t);
            kfree(r->t);
            block_put_all(r->held, r->held_count);
            block_put(r->disk);
            kfree(r);
        }
        if (err < 0)
            klog_warn("disks: job %lu failed: %s", job->pub.id, job->pub.message);
        else
            klog_info("disks: %s", job->pub.message);
        mutex_lock(&job_lock);
        job->pub.result = err;
        job->pub.progress = 1000;
        job->pub.state = err == 0 ? DISK_JOB_DONE
                       : err == -ECANCELED ? DISK_JOB_CANCELLED : DISK_JOB_FAILED;
        strlcpy(job->pub.phase, err == 0 ? "Done" : "Stopped", sizeof job->pub.phase);
        current = NULL;
        mutex_unlock(&job_lock);
        power_release(hold);
        block_changed();                /* described again for whoever looks */
    }
    __builtin_unreachable();
}

void diskman_shutdown(void)
{
    mutex_lock(&job_lock);
    if (!stopping)
        klog_info("disks: shutting down: no new disk job%s",
                  current != NULL ? "; the running one is stopped where it safely can be" : "");
    stopping = true;
    /* A job not started yet, or a check without repair: stopped now. A
     * repair sees `stopping` at its next safe point and stops there
     * (repair_should_stop, K1212). Any other job that writes runs to its
     * end - the shutdown waits for its hold. */
    if (current != NULL &&
        (current->pub.state == DISK_JOB_QUEUED || (current->pub.flags & DISK_JOB_CAN_CANCEL)))
        current->cancel = true;
    mutex_unlock(&job_lock);
}

void diskman_test_reopen(void)
{
    mutex_lock(&job_lock);
    stopping = false;
    mutex_unlock(&job_lock);
}

void diskman_init(void)
{
    struct thread *watcher = thread_create("disk watcher", watcher_main, NULL);
    struct thread *worker = thread_create("disk worker", worker_main, NULL);
    if (watcher == NULL || worker == NULL)
        panic("diskman_init: can't start the disk threads");
    thread_detach(watcher);
    thread_detach(worker);
}
