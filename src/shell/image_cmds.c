/*
 * image_cmds.c - `image DEVICE FILE` (root): copy a whole disk or a
 * partition (usb0, usb0p2, nvme0n1p3, ...) sector by sector into FILE on
 * another disk - the first thing to do with a disk that is dying, before
 * anything else reads it hard. `image --resume DEVICE FILE` continues a
 * copy that was stopped and tries the bad parts once more.
 *
 * The source is only ever READ (block_read_uncached: straight from the
 * driver, around the cache, never a write). How it is read:
 *
 *   1. In big pieces (1 MiB) while all goes well.
 *   2. A piece that fails is read again in 4 KiB blocks (what every disk
 *      can read, also those whose own sectors are 4 KiB), each tried twice.
 *   3. A block that still fails is read sector by sector, each tried
 *      twice. A sector that can't be read becomes 512 zeros in FILE and a
 *      bad range in FILE.map.
 *
 * FILE.map is a ddrescue map (GNU ddrescue's mapfile format, so its tools
 * can read it): byte ranges marked "+" (copied), "-" (unreadable: zeros in
 * the image) or "?" (not tried yet: Ctrl+C stopped the copy). It is saved
 * every 30 seconds - after the image's data is on the disk - and at the
 * end. --resume reads it, copies the "?" ranges and tries each "-" range
 * once more. A copy made in one run with no unreadable sector also gets
 * FILE.sha256 (sha256sum's format) over the whole image.
 *
 * Refused, before anything is read: an account that isn't root; FILE on
 * the same disk as the source (any partition of it: a dying disk is never
 * written); FILE on a read-only volume or one without room for the whole
 * image; FILE on FAT32 when the image is 4 GiB or more (exFAT holds it);
 * an existing FILE without --resume. Reading the boot stick is allowed; a
 * BitLocker partition is copied as it is - still encrypted.
 */
#include "shell/image_cmds.h"
#include "shell/common.h"
#include "shell/users.h"
#include "fs/vfs.h"
#include "fs/storage.h"
#include "block/block.h"
#include "proc/cred.h"
#include "security/security.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/sha256.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/errno.h"

#define BIG          2048u              /* sectors: 1 MiB reads while all goes well */
#define PIECE        8u                 /* sectors: 4 KiB, what every disk reads   */
#define ATTEMPTS     2                  /* a failed read is tried once more        */
#define PROGRESS_MS  3000
#define MAP_SAVE_MS  30000
#define MAP_MAX      (16u << 20)        /* the largest map --resume reads          */
#define FAT32_LIMIT  (4ull << 30)       /* FAT32 files are smaller than 4 GiB      */

/* A range of sectors and what is known of it: '+' copied, '-' bad, '?' not
 * tried. The ranges are sorted, don't overlap and cover the whole source. */
struct range {
    uint64_t start, count;
    char     status;
};

struct image_job {
    struct block_device *src;
    uint64_t sectors;                   /* of the source                   */
    uint64_t first_sector;              /* of the source on its disk (alignment) */
    const char *device;
    char    *file, *map_path, *map_new;
    struct vfs_file *out;
    struct range *ranges;
    size_t   count, capacity;
    uint8_t *buffer;                    /* BIG sectors                     */
    uint64_t mark;
    bool     stopped;
    int      fatal;                     /* FILE can't be written: stop      */
    bool     gone;                      /* the source disappeared           */
    uint64_t started, last_progress, last_save;
    uint64_t todo, done;                /* sectors this run means to read, has read */
    /* The hash: only for a copy written in order from sector 0. */
    bool     hashing;
    uint64_t hashed;                    /* sectors hashed so far           */
    struct sha256 hash;
};

static const char *s_if(uint64_t n)
{
    return n == 1 ? "" : "s";
}

static void size_text(uint64_t bytes, char *out, size_t size)
{
    if (bytes < 1024 * 1024)
        ksnprintf(out, size, "%lu KB", (unsigned long)((bytes + 1023) / 1024));
    else if (bytes < 1024ull * 1024 * 1024)
        ksnprintf(out, size, "%lu.%lu MB", (unsigned long)(bytes >> 20),
                  (unsigned long)((bytes & 0xFFFFF) * 10 >> 20));
    else
        ksnprintf(out, size, "%lu.%lu GB", (unsigned long)(bytes >> 30),
                  (unsigned long)((bytes & 0x3FFFFFFF) * 10 >> 30));
}

/* ------------------------------------------------------------- the map -- */

static int map_reserve(struct image_job *j, size_t more)
{
    if (j->count + more <= j->capacity)
        return 0;
    size_t capacity = j->capacity ? j->capacity * 2 : 64;
    while (capacity < j->count + more)
        capacity *= 2;
    struct range *grown = krealloc(j->ranges, capacity * sizeof *grown);
    if (grown == NULL)
        return -ENOMEM;
    j->ranges = grown;
    j->capacity = capacity;
    return 0;
}

/* Make `at` the start of a range (it may be the end of the device). */
static int map_split(struct image_job *j, uint64_t at)
{
    for (size_t i = 0; i < j->count; i++) {
        struct range *r = &j->ranges[i];
        if (r->start == at)
            return 0;
        if (r->start < at && at < r->start + r->count) {
            int err = map_reserve(j, 1);
            if (err < 0)
                return err;
            r = &j->ranges[i];
            memmove(r + 2, r + 1, (j->count - i - 1) * sizeof *r);
            r[1] = (struct range){ at, r->start + r->count - at, r->status };
            r->count = at - r->start;
            j->count++;
            return 0;
        }
    }
    return 0;                           /* the end of the device */
}

/* Sectors start .. start+count-1 are now `status`. */
static int map_set(struct image_job *j, uint64_t start, uint64_t count, char status)
{
    if (count == 0)
        return 0;
    int err = map_split(j, start);
    if (err == 0)
        err = map_split(j, start + count);
    if (err < 0)
        return err;
    size_t a = 0;
    while (j->ranges[a].start != start)
        a++;
    size_t b = a;
    while (b < j->count && j->ranges[b].start < start + count)
        b++;
    j->ranges[a] = (struct range){ start, count, status };
    memmove(&j->ranges[a + 1], &j->ranges[b], (j->count - b) * sizeof *j->ranges);
    j->count -= b - a - 1;
    /* Joined with the neighbours that say the same. */
    if (a + 1 < j->count && j->ranges[a + 1].status == status) {
        j->ranges[a].count += j->ranges[a + 1].count;
        memmove(&j->ranges[a + 1], &j->ranges[a + 2], (j->count - a - 2) * sizeof *j->ranges);
        j->count--;
    }
    if (a > 0 && j->ranges[a - 1].status == status) {
        j->ranges[a - 1].count += j->ranges[a].count;
        memmove(&j->ranges[a], &j->ranges[a + 1], (j->count - a - 1) * sizeof *j->ranges);
        j->count--;
    }
    return 0;
}

static uint64_t map_count(const struct image_job *j, char status)
{
    uint64_t n = 0;
    for (size_t i = 0; i < j->count; i++)
        if (j->ranges[i].status == status)
            n += j->ranges[i].count;
    return n;
}

static bool hex_number(const char **p, uint64_t *out)
{
    const char *s = *p;
    while (*s == ' ' || *s == '\t')
        s++;
    if (s[0] != '0' || (s[1] != 'x' && s[1] != 'X'))
        return false;
    s += 2;
    uint64_t value = 0;
    int digits = 0;
    for (;; s++, digits++) {
        int d = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10 :
                *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : -1;
        if (d < 0)
            break;
        if (digits == 16)
            return false;
        value = value * 16 + (uint64_t)d;
    }
    *p = s;
    *out = value;
    return digits > 0;
}

/* Read FILE.map (or the FILE.map.new a crash left): 0, or why not. */
static int map_load(struct image_job *j)
{
    void *data;
    size_t size;
    int err = vfs_read_whole(j->map_path, MAP_MAX, &data, &size);
    if (err == -ENOENT)
        err = vfs_read_whole(j->map_new, MAP_MAX, &data, &size);
    if (err < 0)
        return err;
    char *text = krealloc(data, size + 1);
    if (text == NULL) {
        kfree(data);
        return -ENOMEM;
    }
    text[size] = '\0';
    j->count = 0;
    bool status_line = true;            /* ddrescue's "current_pos" line first */
    uint64_t next = 0;
    err = 0;
    for (char *line = text; err == 0 && line != NULL && *line != '\0';) {
        char *end = strchr(line, '\n');
        if (end != NULL)
            *end = '\0';
        const char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r')
            p++;
        if (*p != '#' && *p != '\0') {
            uint64_t pos, length = 0;
            if (!hex_number(&p, &pos)) {
                err = -EINVAL;
            } else if (status_line) {
                status_line = false;
            } else if (!hex_number(&p, &length)) {
                err = -EINVAL;
            } else {
                while (*p == ' ' || *p == '\t')
                    p++;
                char status = *p == '+' ? '+' : *p == '?' ? '?' :
                              *p == '-' || *p == '*' || *p == '/' ? '-' : 0;
                if (status == 0 || pos != next || pos % SECTOR_SIZE ||
                    length % SECTOR_SIZE || length == 0 || length / SECTOR_SIZE > j->sectors ||
                    pos / SECTOR_SIZE > j->sectors - length / SECTOR_SIZE)
                    err = -EINVAL;
                else if ((err = map_reserve(j, 1)) == 0)
                    j->ranges[j->count++] = (struct range){ pos / SECTOR_SIZE,
                                                            length / SECTOR_SIZE, status };
                next = pos + length;
            }
        }
        line = end != NULL ? end + 1 : NULL;
    }
    kfree(text);
    if (err == 0 && next != j->sectors * SECTOR_SIZE)
        err = -EINVAL;                  /* not this device's size */
    return err;
}

/* FILE.map, written whole to FILE.map.new, then put in place. The data it
 * calls copied must be on the disk first: the caller syncs FILE before. */
static int map_save(struct image_job *j)
{
    size_t room = 512 + j->count * 48;
    char *text = kmalloc(room);
    if (text == NULL)
        return -ENOMEM;
    bool finished = map_count(j, '?') == 0;
    uint64_t pos = 0;
    for (size_t i = 0; i < j->count && !finished; i++)
        if (j->ranges[i].status == '?') {
            pos = j->ranges[i].start;
            break;
        }
    size_t used = ksnprintf(text, room,
                            "# Mapfile. Created by Kovalen's image command\n"
                            "# Device: %s, %lu sectors of 512 bytes\n"
                            "# current_pos  current_status  current_pass\n"
                            "0x%08lX     %c               1\n"
                            "#      pos        size  status\n",
                            j->device, (unsigned long)j->sectors,
                            (unsigned long)(pos * SECTOR_SIZE), finished ? '+' : '?');
    for (size_t i = 0; i < j->count && used < room; i++)
        used += ksnprintf(text + used, room - used, "0x%08lX  0x%08lX  %c\n",
                          (unsigned long)(j->ranges[i].start * SECTOR_SIZE),
                          (unsigned long)(j->ranges[i].count * SECTOR_SIZE),
                          j->ranges[i].status);
    struct vfs_file *f;
    int err = used < room ? vfs_open(j->map_new, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f)
                          : -ENOMEM;
    if (err == 0) {
        long n = vfs_write(f, text, used);
        vfs_close(f);
        err = n == (long)used ? vfs_sync_path(j->map_new) : n < 0 ? (int)n : -ENOSPC;
    }
    kfree(text);
    if (err == 0) {
        struct file_info info;
        if (vfs_stat(j->map_path, &info) == 0)
            err = vfs_unlink(j->map_path);
        if (err == 0)
            err = vfs_rename(j->map_new, j->map_path);
    }
    return err;
}

/* ---------------------------------------------------------- the copy -- */

static bool interrupted(struct image_job *j)
{
    if (!j->stopped && shell_break_pressed(j->mark))
        j->stopped = true;
    if (j->src->unregistered)
        j->gone = true;
    return j->stopped || j->fatal != 0 || j->gone;
}

static void progress(struct image_job *j, bool force)
{
    uint64_t now = timer_uptime_ms();
    if (!force && now - j->last_progress < PROGRESS_MS)
        return;
    j->last_progress = now;
    char done[24], total[24], rate[24];
    size_text(j->done * SECTOR_SIZE, done, sizeof done);
    size_text(j->todo * SECTOR_SIZE, total, sizeof total);
    uint64_t ms = now - j->started;
    uint64_t per_second = ms > 0 ? j->done * SECTOR_SIZE * 1000 / ms : 0;
    size_text(per_second, rate, sizeof rate);
    unsigned percent = j->todo > 0 ? (unsigned)(j->done * 100 / j->todo) : 100;
    char eta[32] = "";
    if (per_second > 0 && j->done < j->todo) {
        uint64_t s = (j->todo - j->done) * SECTOR_SIZE / per_second;
        if (s >= 3600)
            ksnprintf(eta, sizeof eta, "  %lu h %lu min left", (unsigned long)(s / 3600),
                      (unsigned long)(s % 3600 / 60));
        else
            ksnprintf(eta, sizeof eta, "  %lu min %lu s left", (unsigned long)(s / 60),
                      (unsigned long)(s % 60));
    }
    uint64_t bad = map_count(j, '-');
    kprintf("  %3u%%  %s of %s  %s/s%s  bad sectors: %lu\n", percent, done, total, rate, eta,
            (unsigned long)bad);
}

/* Put sectors into FILE (data, or NULL: zeros) at their place. */
static void put(struct image_job *j, uint64_t sector, uint64_t count, const uint8_t *data)
{
    if (j->fatal)
        return;
    if (data == NULL) {
        memset(j->buffer, 0, count * SECTOR_SIZE);
        data = j->buffer;
    }
    if (j->hashing && sector == j->hashed) {
        sha256_update(&j->hash, data, count * SECTOR_SIZE);
        j->hashed += count;
    } else {
        j->hashing = false;
    }
    int64_t at = vfs_seek(j->out, (int64_t)(sector * SECTOR_SIZE), SEEK_SET);
    long n = at < 0 ? (long)at : vfs_write(j->out, data, count * SECTOR_SIZE);
    if (n != (long)(count * SECTOR_SIZE))
        j->fatal = n < 0 ? (int)n : -ENOSPC;
}

static bool read_tries(struct image_job *j, uint64_t sector, uint64_t count, int attempts)
{
    for (int i = 0; i < attempts; i++)
        if (block_read_uncached(j->src, sector, count, j->buffer) == 0)
            return true;
    return false;
}

static void record(struct image_job *j, uint64_t sector, uint64_t count, char status)
{
    if (j->fatal == 0 && map_set(j, sector, count, status) < 0)
        j->fatal = -ENOMEM;
}

/* Every so often: the image's data onto the disk, then the map. */
static void checkpoint(struct image_job *j, bool force)
{
    uint64_t now = timer_uptime_ms();
    if (!force && now - j->last_save < MAP_SAVE_MS)
        return;
    j->last_save = now;
    int err = vfs_sync_path(j->file);
    if (err == 0)
        err = map_save(j);
    if (err < 0 && j->fatal == 0)
        j->fatal = err;
}

/* The careful way, for what failed in a big read or was bad before: 4 KiB
 * blocks (aligned on the disk), then single sectors. */
static void rescue(struct image_job *j, uint64_t start, uint64_t count, int attempts)
{
    uint64_t end = start + count;
    for (uint64_t pos = start; pos < end && !interrupted(j);) {
        uint64_t n = PIECE - (j->first_sector + pos) % PIECE;
        if (n > end - pos)
            n = end - pos;
        if (read_tries(j, pos, n, attempts)) {
            put(j, pos, n, j->buffer);
            record(j, pos, n, '+');
        } else {
            for (uint64_t s = pos; s < pos + n && !interrupted(j); s++) {
                bool ok = n > 1 && read_tries(j, s, 1, attempts);
                put(j, s, 1, ok ? j->buffer : NULL);
                record(j, s, 1, ok ? '+' : '-');
            }
        }
        j->done += n;
        pos += n;
        progress(j, false);
        checkpoint(j, false);
    }
}

/* A range not tried yet: big reads, the careful way where they fail. */
static void copy(struct image_job *j, uint64_t start, uint64_t count)
{
    uint64_t end = start + count;
    for (uint64_t pos = start; pos < end && !interrupted(j);) {
        uint64_t n = BIG - (j->first_sector + pos) % BIG;
        if (n > end - pos)
            n = end - pos;
        if (block_read_uncached(j->src, pos, n, j->buffer) == 0) {
            put(j, pos, n, j->buffer);
            record(j, pos, n, '+');
            j->done += n;
        } else {
            rescue(j, pos, n, ATTEMPTS);
        }
        pos += n;
        progress(j, false);
        checkpoint(j, false);
    }
}

/* Every range of `status`, in order: copied ('?') or retried once ('-'). */
static void pass(struct image_job *j, char status)
{
    uint64_t pos = 0;
    while (pos < j->sectors && !interrupted(j)) {
        /* The range at pos (the map changes as ranges are worked on, but
         * only inside the range being worked on). */
        size_t i = 0;
        while (i + 1 < j->count && j->ranges[i].start + j->ranges[i].count <= pos)
            i++;
        uint64_t start = j->ranges[i].start, count = j->ranges[i].count;
        if (j->ranges[i].status == status) {
            if (status == '?')
                copy(j, start, count);
            else
                rescue(j, start, count, 1);
        }
        pos = start + count;
    }
}

/* ------------------------------------------------------- the command -- */

static void usage(void)
{
    kprintf("Usage: image DEVICE FILE            copy a whole disk or partition (usb0,\n"
            "                                    sata0p2, ...) into FILE on another disk\n"
            "       image --resume DEVICE FILE   continue, and try the bad parts again\n"
            "  'disks' lists the devices. FILE.map lists what could not be read.\n");
}

/* The whole disk a device is on. */
static struct block_device *disk_of(struct block_device *dev)
{
    return dev->parent != NULL ? dev->parent : dev;
}

/* Everything that must be true before a byte is read. Prints why not. */
static bool checks_pass(struct image_job *j, bool resume, uint64_t *existing)
{
    char *parent = kmalloc(FILE_PATH_MAX);
    if (parent == NULL)
        return false;
    strlcpy(parent, j->file, FILE_PATH_MAX);
    char *slash = strrchr(parent, '/');
    if (slash == parent)
        slash[1] = '\0';
    else if (slash != NULL)
        *slash = '\0';
    struct fs_info dst;
    struct file_info info;
    bool ok = false;
    uint64_t bytes = j->sectors * SECTOR_SIZE;
    char size[24], free_text[24];
    size_text(bytes, size, sizeof size);
    if (vfs_stat(parent, &info) < 0 || info.type != FILE_TYPE_DIR ||
        vfs_statfs(parent, &dst) < 0) {
        kprintf("image: %s is not a folder (mount the disk to copy onto first)\n", parent);
        goto out;
    }
    if (dst.read_only) {
        kprintf("image: %s is read-only (a USB stick needs the boot menu entry \"rescue "
                "console, writing to USB disks\")\n", parent);
        goto out;
    }
    if (dst.device[0] != '\0') {
        struct block_device *d = block_get(dst.device);
        bool same = d != NULL && disk_of(d) == disk_of(j->src);
        block_put(d);
        if (same) {
            kprintf("image: %s is on %s, the disk being copied: a disk being rescued is "
                    "never written. Copy onto another disk.\n", j->file,
                    disk_of(j->src)->name);
            goto out;
        }
    }
    if (strcmp(dst.type, "fat32") == 0 && bytes >= FAT32_LIMIT) {
        kprintf("image: %s is %s, and %s is FAT32, which can't hold a file of 4 GiB or more.\n"
                "Copy onto an exFAT volume instead.\n", j->device, size, parent);
        goto out;
    }
    bool there = vfs_stat(j->file, &info) == 0;
    *existing = there && info.type == FILE_TYPE_FILE ? info.size : 0;
    if (there && info.type != FILE_TYPE_FILE) {
        kprintf("image: %s is not a file\n", j->file);
        goto out;
    }
    if (!resume && there) {
        kprintf("image: %s already exists. 'image --resume %s %s' continues it; or choose "
                "another name.\n", j->file, j->device, j->file);
        goto out;
    }
    if (resume && !there) {
        kprintf("image: %s isn't there, so there is nothing to continue ('image %s %s' "
                "starts it)\n", j->file, j->device, j->file);
        goto out;
    }
    uint64_t need = bytes > *existing ? bytes - *existing : 0;
    if (dst.block_size > 0)
        need = (need + dst.block_size - 1) / dst.block_size * dst.block_size;
    need += 64 * 1024 + (uint64_t)j->count * 48;       /* the map, twice */
    if (need > dst.free_bytes) {
        size_text(need, size, sizeof size);
        size_text(dst.free_bytes, free_text, sizeof free_text);
        kprintf("image: not enough room on %s: %s is needed, %s is free. Nothing was "
                "copied.\n", parent, size, free_text);
        goto out;
    }
    ok = true;
out:
    kfree(parent);
    return ok;
}

void cmd_image(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[4];
    strlcpy(line, args != NULL ? args : "", sizeof line);
    int count = shell_split(line, words, 4);
    bool resume = count == 3 && strcmp(words[0], "--resume") == 0;
    if (count != 2 && !resume) {
        usage();
        return;
    }
    const char *device = words[resume ? 1 : 0], *typed = words[resume ? 2 : 1];
    if (!shell_is_root()) {
        kprintf("image: only root copies whole disks ('sudo image ...')\n");
        return;
    }
    struct image_job *j = kzalloc(sizeof *j);
    if (j == NULL)
        return;
    j->file = kmalloc(FILE_PATH_MAX);
    j->map_path = kmalloc(FILE_PATH_MAX);
    j->map_new = kmalloc(FILE_PATH_MAX);
    j->buffer = kmalloc(BIG * SECTOR_SIZE);
    j->device = device;
    j->src = block_get(device);
    int err = 0;
    if (j->file == NULL || j->map_path == NULL || j->map_new == NULL || j->buffer == NULL) {
        kprintf("image: out of memory\n");
        goto out;
    }
    if (j->src == NULL) {
        kprintf("image: no device '%s' ('disks' lists them)\n", device);
        goto out;
    }
    j->sectors = j->src->sectors;
    j->first_sector = j->src->parent != NULL ? j->src->start : 0;
    if ((err = shell_path(typed, j->file)) < 0 ||
        ksnprintf(j->map_path, FILE_PATH_MAX, "%s.map", j->file) >= FILE_PATH_MAX ||
        ksnprintf(j->map_new, FILE_PATH_MAX, "%s.map.new", j->file) >= FILE_PATH_MAX) {
        kprintf("image: %s: %s\n", typed, err < 0 ? error_name(err) : "the name is too long");
        goto out;
    }
    if (j->sectors == 0) {
        kprintf("image: %s is empty\n", device);
        goto out;
    }
    /* The map: a new one, all "not tried", or the one to continue. */
    if (resume) {
        err = map_load(j);
        if (err < 0) {
            kprintf("image: %s can't be used to continue (%s): it must be the map of a "
                    "copy of %s\n", j->map_path,
                    err == -EINVAL ? "it doesn't describe this device" : error_name(err),
                    device);
            goto out;
        }
    } else if ((err = map_reserve(j, 1)) == 0) {
        j->ranges[j->count++] = (struct range){ 0, j->sectors, '?' };
    }
    struct file_info map_info;
    if (!resume && vfs_stat(j->map_path, &map_info) == 0) {
        kprintf("image: %s already exists (an earlier copy?). 'image --resume %s %s' "
                "continues it.\n", j->map_path, device, typed);
        goto out;
    }
    uint64_t existing = 0;
    if (err < 0 || !checks_pass(j, resume, &existing))
        goto out;

    /* Ready. What it is, and what to know about it. */
    char size[24];
    size_text(j->sectors * SECTOR_SIZE, size, sizeof size);
    kprintf("Copying %s (%s, %s) into %s\n", device, size,
            j->src->parent ? j->src->partition_type : j->src->model, j->file);
    if (storage_is_bitlocker(j->src))
        kprintf("  %s is BitLocker-protected: the image is a copy of the encrypted bytes and "
                "stays encrypted.\n", device);
    if (block_in_use(j->src))
        kprintf("  %s (or a partition of it) is mounted: what is written there meanwhile "
                "may make the image inconsistent. Unmount it for an exact copy.\n", device);
    block_sync(j->src);                 /* what the cache holds, onto the disk first */
    if (resume) {
        char bad[24];
        size_text(map_count(j, '?') * SECTOR_SIZE, size, sizeof size);
        size_text(map_count(j, '-') * SECTOR_SIZE, bad, sizeof bad);
        kprintf("  Continuing: %s not copied yet, %s unreadable before (tried once more).\n",
                size, bad);
    }
    err = vfs_open(j->file, resume ? FILE_WRITE : FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE,
                   &j->out);
    if (err < 0) {
        kprintf("image: can't write %s: %s\n", j->file, error_name(err));
        goto out;
    }
    struct cred me = cred_current();
    security_event(SECURITY_EVENT_RECOVERY, me.uid, 0, device, "image %s -> %s%s: started",
                   device, j->file, resume ? " (resumed)" : "");
    kprintf("  Ctrl+C stops (the map is saved); 'image --resume %s %s' continues.\n", device,
            typed);
    j->mark = shell_break_mark();
    j->started = j->last_progress = j->last_save = timer_uptime_ms();
    j->todo = map_count(j, '?') + map_count(j, '-');
    j->hashing = !resume;
    sha256_init(&j->hash);

    pass(j, '?');
    if (resume)
        pass(j, '-');
    /* A file shorter than the device (bad sectors at the very end of a run
     * that stopped are zeros by then anyway): its whole length. */
    if (!j->fatal && map_count(j, '?') == 0) {
        struct file_info now;
        if (vfs_fstat(j->out, &now) == 0 && now.size < j->sectors * SECTOR_SIZE)
            err = vfs_truncate(j->out, j->sectors * SECTOR_SIZE);
        if (err < 0)
            j->fatal = err;
    }
    vfs_close(j->out);
    j->out = NULL;
    checkpoint(j, true);
    progress(j, true);

    /* What happened. */
    uint64_t bad = map_count(j, '-'), left = map_count(j, '?');
    char copied[24];
    size_text((j->sectors - bad - left) * SECTOR_SIZE, copied, sizeof copied);
    const char *how = j->fatal ? "Stopped" : j->gone ? "Stopped: the disk is gone" :
                      j->stopped ? "Stopped by Ctrl+C" : "Done";
    kprintf("%s: %s copied, %lu unreadable sector%s (zeros in the image)", how, copied,
            (unsigned long)bad, s_if(bad));
    if (left > 0) {
        size_text(left * SECTOR_SIZE, size, sizeof size);
        kprintf(", %s not copied yet", size);
    }
    kprintf(".\n");
    if (j->fatal)
        kprintf("Writing %s failed: %s. Free some room or use another disk, then "
                "'image --resume %s %s'.\n", j->file, error_name(j->fatal), device, typed);
    else if (left > 0)
        kprintf("'image --resume %s %s' continues.\n", device, typed);
    else if (bad > 0)
        kprintf("'image --resume %s %s' tries the unreadable sectors once more.\n", device,
                typed);
    kprintf("The map: %s\n", j->map_path);
    if (!j->fatal && left == 0 && bad == 0 && j->hashing && j->hashed == j->sectors) {
        uint8_t digest[SHA256_SIZE];
        char hex[SHA256_SIZE * 2 + 1], text[SHA256_SIZE * 2 + FILE_PATH_MAX + 4];
        sha256_final(&j->hash, digest);
        for (size_t i = 0; i < SHA256_SIZE; i++)
            ksnprintf(hex + i * 2, 3, "%02x", digest[i]);
        const char *name = strrchr(j->file, '/');
        size_t used = ksnprintf(text, sizeof text, "%s  %s\n", hex, name ? name + 1 : j->file);
        if (used >= sizeof text)
            used = sizeof text - 1;
        kprintf("SHA-256 of the image: %s (in %s.sha256)\n", hex, j->file);
        char *path = j->map_new;            /* reused: FILE.sha256 */
        struct vfs_file *f;
        if (ksnprintf(path, FILE_PATH_MAX, "%s.sha256", j->file) < FILE_PATH_MAX &&
            vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) == 0) {
            vfs_write(f, text, used);
            vfs_close(f);
            vfs_sync_path(path);
        }
    }
    security_event(SECURITY_EVENT_RECOVERY, me.uid, 0, device,
                   "image %s -> %s: %lu sectors copied, %lu unreadable, %lu left%s", device,
                   j->file, (unsigned long)(j->sectors - bad - left), (unsigned long)bad,
                   (unsigned long)left, j->fatal || j->stopped || j->gone ? " (stopped)" : "");
out:
    if (j->out != NULL)
        vfs_close(j->out);
    block_put(j->src);
    kfree(j->ranges);
    kfree(j->buffer);
    kfree(j->file);
    kfree(j->map_path);
    kfree(j->map_new);
    kfree(j);
}
