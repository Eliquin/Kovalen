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
 * end. Its comment lines (which ddrescue skips) also say which disk it is
 * a copy of: size, model, the partition's place on its disk, the disk's
 * id (from its partition table) and the volume's serial number.
 *
 * FILE.sums holds a SHA-256 for each range ("chunk") that was read from
 * the source in one go, in order, with no bad sector: hashed as it was
 * read, then read back from FILE once it is on the disk - only when both
 * agree is the chunk "verified" and listed. A chunk read back differently
 * is marked "not copied yet" again.
 *
 * --resume, before anything is read or written:
 *   - the map must describe this device: the same size and place, and the
 *     same disk id or volume serial. A map that can't tell (made before
 *     these were written, or by ddrescue), or a device with neither,
 *     needs `--force-source` - nothing is guessed; one that names another
 *     disk is refused, the map and the image left as they are;
 *   - FILE must hold everything the map calls copied: what is past its
 *     end is copied again (never called complete as zeros);
 *   - each verified chunk is read back from FILE and checked against
 *     FILE.sums: one that differs now is copied again.
 * Then it copies the "?" ranges and tries each "-" range once more.
 * A copy made in one run with no unreadable sector also gets FILE.sha256
 * (sha256sum's format) over the whole image.
 *
 * The end says what the image is: complete and verified; complete (some
 * of it verified); complete with N unreadable sectors (never "verified":
 * those are zeros); interrupted, with the command that continues;
 * source disappeared; destination failure; verification failed.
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
#include "shell/power.h"

#define BIG          2048u              /* sectors: 1 MiB reads while all goes well */
#define PIECE        8u                 /* sectors: 4 KiB, what every disk reads   */
#define ATTEMPTS     2                  /* a failed read is tried once more        */
#define PROGRESS_MS  3000
#define MAP_SAVE_MS  30000
#define MAP_MAX      (16u << 20)        /* the largest map --resume reads          */
#define SUMS_MAX     (16u << 20)        /* the largest FILE.sums --resume reads    */
#define SUMS_LINES   65536u             /* chunks are made big enough for this     */
#define FAT32_LIMIT  (4ull << 30)       /* FAT32 files are smaller than 4 GiB      */
#define SOURCE_TAG   "# source:"

/* A range of sectors and what is known of it: '+' copied, '-' bad, '?' not
 * tried. The ranges are sorted, don't overlap and cover the whole source. */
struct range {
    uint64_t start, count;
    char     status;
};

/* A verified chunk: its SHA-256 as read from the source and from FILE. */
struct sum {
    uint64_t start, count;
    uint8_t  digest[SHA256_SIZE];
};

/* Which disk a map is a copy of. */
struct source_id {
    bool     known;                     /* (a map: it has a source line)   */
    uint64_t sectors, start, disk_sectors;
    uint32_t sector_size;
    uint32_t volume_serial;             /* 0: none                         */
    char     model[BLOCK_MODEL_MAX];    /* the whole disk's                */
    char     disk_id[40];               /* "gpt:...", "mbr:...", "": none  */
};

struct image_job {
    struct block_device *src;
    uint64_t sectors;                   /* of the source                   */
    uint64_t first_sector;              /* of the source on its disk (alignment) */
    const char *device, *typed;
    char    *file, *map_path, *map_new, *sums_path, *sums_new;
    struct vfs_file *out;
    struct range *ranges;
    size_t   count, capacity;
    uint8_t *buffer;                    /* BIG sectors                     */
    uint64_t mark;
    bool     stopped;
    bool     shutdown;                  /* stopped: the computer shuts down */
    int      hold;                      /* power_hold's, -1 none            */
    int      fatal;                     /* FILE can't be written: stop      */
    bool     gone;                      /* the source disappeared           */
    uint64_t started, last_progress, last_save;
    uint64_t todo, done;                /* sectors this run means to read, has read */
    struct source_id id, map_id;
    /* The hash of the whole image: only for a copy written in order from 0. */
    bool     hashing;
    uint64_t hashed;                    /* sectors hashed so far           */
    struct sha256 hash;
    /* Chunks: hashed as they are written, in order; then read back. */
    uint64_t chunk;                     /* sectors (a multiple of BIG)     */
    bool     chunk_open;
    uint64_t chunk_start, chunk_next, chunk_end;
    struct sha256 chunk_hash;
    struct sum *pending, *sums;         /* to read back / verified         */
    size_t   pending_count, pending_capacity, sum_count, sum_capacity;
    bool     sums_dirty;
    uint64_t failed_verify;             /* sectors read back differently   */
    uint64_t short_sectors;             /* "+" past FILE's end: again      */
    uint64_t damaged_sums;              /* FILE.sums lines not understood  */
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

static void hex_text(const uint8_t *bytes, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++)
        ksnprintf(out + i * 2, 3, "%02x", bytes[i]);
}

/* ------------------------------------------------------ the source -- */

/* The whole disk a device is on. */
static struct block_device *disk_of(struct block_device *dev)
{
    return dev->parent != NULL ? dev->parent : dev;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* What tells this device from another of the same size: the disk's model
 * and id (GPT's disk GUID, or the MBR's disk signature - read straight
 * from the driver, once), the partition's place, the volume's serial. */
static void identify(struct block_device *src, struct source_id *id)
{
    struct block_device *disk = disk_of(src);
    memset(id, 0, sizeof *id);
    id->known = true;
    id->sectors = src->sectors;
    id->sector_size = SECTOR_SIZE;
    id->start = src->parent != NULL ? src->start : 0;
    id->disk_sectors = disk->sectors;
    strlcpy(id->model, disk->model, sizeof id->model);
    for (char *p = id->model; *p; p++)
        if (*p == '"' || *p < ' ')
            *p = '\'';
    uint8_t *b = kmalloc(PIECE * SECTOR_SIZE);
    if (b != NULL && disk->sectors >= PIECE && block_read_uncached(disk, 0, PIECE, b) == 0 &&
        b[510] == 0x55 && b[511] == 0xAA) {
        if (b[450] == 0xEE && memcmp(b + 512, "EFI PART", 8) == 0) {
            memcpy(id->disk_id, "gpt:", 4);
            hex_text(b + 512 + 56, 16, id->disk_id + 4);
        } else if (le32(b + 440) != 0) {
            ksnprintf(id->disk_id, sizeof id->disk_id, "mbr:%08x", le32(b + 440));
        }
    }
    kfree(b);
    id->volume_serial = storage_volume_serial(src);
}

/* The map's comment line naming its source. */
static size_t id_line(const struct source_id *id, char *out, size_t size)
{
    return ksnprintf(out, size,
                     SOURCE_TAG " sectors=%lu sector_size=%u start=%lu disk_sectors=%lu "
                     "disk_id=%s volume_serial=%08x model=\"%s\"\n",
                     (unsigned long)id->sectors, id->sector_size, (unsigned long)id->start,
                     (unsigned long)id->disk_sectors, id->disk_id[0] ? id->disk_id : "-",
                     id->volume_serial, id->model);
}

static bool word_is(const char **p, const char *key)
{
    size_t n = strlen(key);
    if (strncmp(*p, key, n) != 0)
        return false;
    *p += n;
    return true;
}

static uint64_t decimal(const char **p)
{
    uint64_t value = 0;
    while (**p >= '0' && **p <= '9')
        value = value * 10 + (uint64_t)(*(*p)++ - '0');
    return value;
}

static bool parse_id(const char *line, struct source_id *id)
{
    memset(id, 0, sizeof *id);
    const char *p = line + strlen(SOURCE_TAG);
    bool sized = false;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == '\r')
            p++;
        if (*p == '\0')
            break;
        if (word_is(&p, "sectors=")) {
            id->sectors = decimal(&p);
            sized = true;
        } else if (word_is(&p, "sector_size=")) {
            id->sector_size = (uint32_t)decimal(&p);
        } else if (word_is(&p, "start=")) {
            id->start = decimal(&p);
        } else if (word_is(&p, "disk_sectors=")) {
            id->disk_sectors = decimal(&p);
        } else if (word_is(&p, "disk_id=")) {
            size_t n = 0;
            while (p[n] != '\0' && p[n] != ' ' && n + 1 < sizeof id->disk_id)
                n++;
            memcpy(id->disk_id, p, n);
            id->disk_id[n] = '\0';
            if (strcmp(id->disk_id, "-") == 0)
                id->disk_id[0] = '\0';
            p += n;
        } else if (word_is(&p, "volume_serial=")) {
            uint32_t v = 0;
            for (; (*p >= '0' && *p <= '9') || ((*p | 0x20) >= 'a' && (*p | 0x20) <= 'f'); p++)
                v = v * 16 + (uint32_t)(*p <= '9' ? *p - '0' : (*p | 0x20) - 'a' + 10);
            id->volume_serial = v;
        } else if (word_is(&p, "model=\"")) {
            size_t n = 0;
            while (p[n] != '\0' && p[n] != '"' && n + 1 < sizeof id->model)
                n++;
            memcpy(id->model, p, n);
            id->model[n] = '\0';
            p += n;
            if (*p == '"')
                p++;
        } else {
            while (*p != '\0' && *p != ' ')         /* a word from a later version */
                p++;
        }
    }
    id->known = sized && id->sector_size != 0;
    return id->known;
}

enum { SAME_SOURCE, UNCONFIRMED, OTHER_SIZE, OTHER_SOURCE };

/* Is the map's source this device? `why` says what differs or is missing. */
static int compare_ids(const struct source_id *map, const struct source_id *now, char *why,
                       size_t size)
{
    if (!map->known) {
        ksnprintf(why, size, "the map doesn't say which disk it is a copy of (made by an "
                  "older Kovalen, or by ddrescue)");
        return UNCONFIRMED;
    }
    if (map->sector_size != now->sector_size) {
        ksnprintf(why, size, "the map counts sectors of %u bytes, this device %u",
                  map->sector_size, now->sector_size);
        return OTHER_SIZE;
    }
    if (map->sectors != now->sectors || map->start != now->start ||
        map->disk_sectors != now->disk_sectors) {
        ksnprintf(why, size, "the map is of %lu sectors from sector %lu of a disk of %lu "
                  "sectors; this is %lu from sector %lu of a disk of %lu",
                  (unsigned long)map->sectors, (unsigned long)map->start,
                  (unsigned long)map->disk_sectors, (unsigned long)now->sectors,
                  (unsigned long)now->start, (unsigned long)now->disk_sectors);
        return OTHER_SIZE;
    }
    if (map->model[0] != '\0' && now->model[0] != '\0' && strcmp(map->model, now->model) != 0) {
        ksnprintf(why, size, "the map is of a \"%s\", this is a \"%s\"", map->model, now->model);
        return OTHER_SOURCE;
    }
    if (map->disk_id[0] != '\0' && now->disk_id[0] != '\0' &&
        strcmp(map->disk_id, now->disk_id) != 0) {
        ksnprintf(why, size, "the map is of the disk with id %s, this disk's id is %s",
                  map->disk_id, now->disk_id);
        return OTHER_SOURCE;
    }
    if (map->volume_serial != 0 && now->volume_serial != 0 &&
        map->volume_serial != now->volume_serial) {
        ksnprintf(why, size, "the map is of the volume %04X-%04X, this is %04X-%04X",
                  map->volume_serial >> 16, map->volume_serial & 0xFFFF,
                  now->volume_serial >> 16, now->volume_serial & 0xFFFF);
        return OTHER_SOURCE;
    }
    if ((map->disk_id[0] != '\0' && strcmp(map->disk_id, now->disk_id) == 0) ||
        (map->volume_serial != 0 && map->volume_serial == now->volume_serial))
        return SAME_SOURCE;
    ksnprintf(why, size, "neither has a disk id or a volume serial number to compare (the "
              "size and model agree)");
    return UNCONFIRMED;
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

/* Is all of start .. start+count-1 `status`? (The ranges are sorted: the
 * first one that reaches `start` is found by halving.) */
static bool map_all(const struct image_job *j, uint64_t start, uint64_t count, char status)
{
    size_t low = 0, high = j->count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (j->ranges[mid].start + j->ranges[mid].count <= start)
            low = mid + 1;
        else
            high = mid;
    }
    for (size_t i = low; i < j->count && j->ranges[i].start < start + count; i++)
        if (j->ranges[i].status != status)
            return false;
    return true;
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

/* Read FILE.map (or the FILE.map.new a crash left): 0, or why not. Its
 * source line goes to j->map_id. */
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
    memset(&j->map_id, 0, sizeof j->map_id);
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
        if (strncmp(p, SOURCE_TAG, strlen(SOURCE_TAG)) == 0) {
            parse_id(p, &j->map_id);
        } else if (*p != '#' && *p != '\0') {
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

/* Write `text` (written by `fill`, in pieces) whole to NEW, onto the disk,
 * then put it in place of PATH. */
static int save_replacing(const char *path, const char *new_path, const char *text, size_t used)
{
    struct vfs_file *f;
    int err = vfs_open(new_path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err == 0) {
        long n = vfs_write(f, text, used);
        vfs_close(f);
        err = n == (long)used ? vfs_sync_path(new_path) : n < 0 ? (int)n : -ENOSPC;
    }
    if (err == 0) {
        struct file_info info;
        /* (The deletion on the disk before the rename: FAT frees the
         * clusters in a sector written before the directory's.) */
        if (vfs_stat(path, &info) == 0 && (err = vfs_unlink(path)) == 0)
            vfs_sync_path(new_path);
        if (err == 0)
            err = vfs_rename(new_path, path);
    }
    return err;
}

/* FILE.map, written whole to FILE.map.new, then put in place. The data it
 * calls copied must be on the disk first: the caller syncs FILE before. */
static int map_save(struct image_job *j)
{
    size_t room = 1024 + j->count * 48;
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
                            "# Device: %s, %lu sectors of 512 bytes\n",
                            j->device, (unsigned long)j->sectors);
    /* Each part only while there is room (a cut-off text is never
     * saved): room - used never wraps around. */
    if (used < room)
        used += id_line(&j->id, text + used, room - used);
    if (used < room)
        used += ksnprintf(text + used, room - used,
                          "# current_pos  current_status  current_pass\n"
                          "0x%08lX     %c               1\n"
                          "#      pos        size  status\n",
                          (unsigned long)(pos * SECTOR_SIZE), finished ? '+' : '?');
    for (size_t i = 0; i < j->count && used < room; i++)
        used += ksnprintf(text + used, room - used, "0x%08lX  0x%08lX  %c\n",
                          (unsigned long)(j->ranges[i].start * SECTOR_SIZE),
                          (unsigned long)(j->ranges[i].count * SECTOR_SIZE),
                          j->ranges[i].status);
    int err = used < room ? save_replacing(j->map_path, j->map_new, text, used) : -ENOMEM;
    kfree(text);
    return err;
}

/* ------------------------------------------------------------ the sums -- */

static int sums_add(struct sum **list, size_t *count, size_t *capacity, const struct sum *s)
{
    if (*count == *capacity) {
        size_t grown_capacity = *capacity ? *capacity * 2 : 32;
        struct sum *grown = krealloc(*list, grown_capacity * sizeof *grown);
        if (grown == NULL)
            return -ENOMEM;
        *list = grown;
        *capacity = grown_capacity;
    }
    (*list)[(*count)++] = *s;
    return 0;
}

/* Forget the sums of what is not "+" any more (copied again). */
static void sums_prune(struct image_job *j)
{
    size_t kept = 0;
    for (size_t i = 0; i < j->sum_count; i++)
        if (map_all(j, j->sums[i].start, j->sums[i].count, '+'))
            j->sums[kept++] = j->sums[i];
        else
            j->sums_dirty = true;
    j->sum_count = kept;
}

static uint64_t verified_sectors(const struct image_job *j)
{
    uint64_t n = 0;
    for (size_t i = 0; i < j->sum_count; i++)
        n += j->sums[i].count;
    return n;
}

static int sums_save(struct image_job *j)
{
    sums_prune(j);
    if (!j->sums_dirty)
        return 0;
    size_t room = 256 + j->sum_count * (40 + SHA256_SIZE * 2);
    char *text = kmalloc(room);
    if (text == NULL)
        return -ENOMEM;
    size_t used = ksnprintf(text, room,
                            "# SHA-256 of ranges of the image, as read from %s and read back "
                            "from the image\n#      pos        size  sha256\n", j->device);
    char hex[SHA256_SIZE * 2 + 1];
    for (size_t i = 0; i < j->sum_count && used < room; i++) {
        hex_text(j->sums[i].digest, SHA256_SIZE, hex);
        used += ksnprintf(text + used, room - used, "0x%08lX  0x%08lX  %s\n",
                          (unsigned long)(j->sums[i].start * SECTOR_SIZE),
                          (unsigned long)(j->sums[i].count * SECTOR_SIZE), hex);
    }
    int err = used < room ? save_replacing(j->sums_path, j->sums_new, text, used) : -ENOMEM;
    kfree(text);
    if (err == 0)
        j->sums_dirty = false;
    return err;
}

/* FILE.sums, for --resume: lines it doesn't understand are counted. */
static int sums_load(struct image_job *j)
{
    void *data;
    size_t size;
    int err = vfs_read_whole(j->sums_path, SUMS_MAX, &data, &size);
    if (err == -ENOENT)
        err = vfs_read_whole(j->sums_new, SUMS_MAX, &data, &size);
    if (err == -ENOENT)
        return 0;
    if (err < 0)
        return err;
    char *text = krealloc(data, size + 1);
    if (text == NULL) {
        kfree(data);
        return -ENOMEM;
    }
    text[size] = '\0';
    for (char *line = text; err == 0 && line != NULL && *line != '\0';) {
        char *end = strchr(line, '\n');
        if (end != NULL)
            *end = '\0';
        const char *p = line;
        if (*p != '#' && *p != '\0') {
            uint64_t pos, length;
            struct sum s;
            bool ok = hex_number(&p, &pos) && hex_number(&p, &length) && pos % SECTOR_SIZE == 0 &&
                      length % SECTOR_SIZE == 0 && length > 0 &&
                      pos / SECTOR_SIZE + length / SECTOR_SIZE <= j->sectors;
            while (ok && (*p == ' ' || *p == '\t'))
                p++;
            for (size_t i = 0; ok && i < SHA256_SIZE; i++) {
                int hi = p[0] >= '0' && p[0] <= '9' ? p[0] - '0' : p[0] >= 'a' && p[0] <= 'f' ?
                         p[0] - 'a' + 10 : -1;
                int lo = p[1] >= '0' && p[1] <= '9' ? p[1] - '0' : p[1] >= 'a' && p[1] <= 'f' ?
                         p[1] - 'a' + 10 : -1;
                ok = hi >= 0 && lo >= 0;
                s.digest[i] = (uint8_t)(hi * 16 + lo);
                p += 2;
            }
            if (ok) {
                s.start = pos / SECTOR_SIZE;
                s.count = length / SECTOR_SIZE;
                err = sums_add(&j->sums, &j->sum_count, &j->sum_capacity, &s);
            } else {
                j->damaged_sums++;
            }
        }
        line = end != NULL ? end + 1 : NULL;
    }
    kfree(text);
    return err;
}

/* SHA-256 of sectors start .. start+count-1 of FILE, read back from the
 * file system (past the page cache). */
static int read_back(struct image_job *j, struct vfs_file *f, uint64_t start, uint64_t count,
                     uint8_t digest[SHA256_SIZE])
{
    struct sha256 h;
    sha256_init(&h);
    for (uint64_t at = start; at < start + count;) {
        uint64_t n = start + count - at < BIG ? start + count - at : BIG;
        long got = vfs_pread_direct(f, at * SECTOR_SIZE, j->buffer, n * SECTOR_SIZE);
        if (got != (long)(n * SECTOR_SIZE))
            return got < 0 ? (int)got : -ENODATA;       /* past the end */
        sha256_update(&h, j->buffer, n * SECTOR_SIZE);
        at += n;
    }
    sha256_final(&h, digest);
    return 0;
}

/* The chunks finished since the last time, now on the disk: read back.
 * Equal: verified. Different: to be copied again. */
static int verify_pending(struct image_job *j)
{
    if (j->pending_count == 0)
        return 0;
    struct vfs_file *f;
    int err = vfs_open(j->file, FILE_READ, &f);
    if (err < 0)
        return err;
    for (size_t i = 0; i < j->pending_count && err == 0; i++) {
        struct sum *s = &j->pending[i];
        if (!map_all(j, s->start, s->count, '+'))
            continue;
        uint8_t back[SHA256_SIZE];
        int r = read_back(j, f, s->start, s->count, back);
        if (r == 0 && memcmp(back, s->digest, SHA256_SIZE) == 0) {
            err = sums_add(&j->sums, &j->sum_count, &j->sum_capacity, s);
            j->sums_dirty = true;
        } else if (r == 0 || r == -ENODATA) {
            j->failed_verify += s->count;
            err = map_set(j, s->start, s->count, '?');
        } else {
            err = r;
        }
    }
    j->pending_count = 0;
    vfs_close(f);
    return err;
}

/* --resume: every verified chunk read back once more. */
static int verify_sums(struct image_job *j, uint64_t *bad)
{
    sums_prune(j);
    if (j->sum_count == 0)
        return 0;
    struct vfs_file *f;
    int err = vfs_open(j->file, FILE_READ, &f);
    if (err < 0)
        return err;
    size_t kept = 0;
    for (size_t i = 0; i < j->sum_count && err == 0; i++) {
        struct sum *s = &j->sums[i];
        uint8_t back[SHA256_SIZE];
        int r = read_back(j, f, s->start, s->count, back);
        if (r == 0 && memcmp(back, s->digest, SHA256_SIZE) == 0) {
            j->sums[kept++] = *s;
        } else if (r == 0 || r == -ENODATA) {
            *bad += s->count;
            j->sums_dirty = true;
            err = map_set(j, s->start, s->count, '?');
        } else {
            err = r;
        }
    }
    if (err == 0)
        j->sum_count = kept;
    vfs_close(f);
    return err;
}

/* Chunk sizes: a multiple of BIG, aligned on the disk as the big reads
 * are, and big enough for FILE.sums to stay small. */
static uint64_t chunk_size(uint64_t sectors)
{
    uint64_t chunk = BIG;
    while (sectors / chunk > SUMS_LINES)
        chunk *= 2;
    return chunk;
}

/* What was just written at `sector` (NULL: zeros for unreadable sectors)
 * goes into its chunk's hash, if the chunk is being written in order. */
static void chunk_feed(struct image_job *j, uint64_t sector, uint64_t count, const uint8_t *data)
{
    if (!j->chunk_open || sector != j->chunk_next) {
        j->chunk_open = false;
        uint64_t on_disk = j->first_sector + sector;
        if (data == NULL || (on_disk % j->chunk != 0 && sector != 0))
            return;                     /* only from a chunk's start */
        j->chunk_open = true;
        j->chunk_start = j->chunk_next = sector;
        uint64_t end = (on_disk / j->chunk + 1) * j->chunk - j->first_sector;
        j->chunk_end = end < j->sectors ? end : j->sectors;
        sha256_init(&j->chunk_hash);
    }
    if (data == NULL) {
        j->chunk_open = false;
        return;
    }
    sha256_update(&j->chunk_hash, data, count * SECTOR_SIZE);
    j->chunk_next += count;
    if (j->chunk_next < j->chunk_end)
        return;
    struct sum s = { .start = j->chunk_start, .count = j->chunk_end - j->chunk_start };
    sha256_final(&j->chunk_hash, s.digest);
    j->chunk_open = false;
    if (sums_add(&j->pending, &j->pending_count, &j->pending_capacity, &s) < 0)
        return;                         /* only not verified */
}

/* ---------------------------------------------------------- the copy -- */

static bool interrupted(struct image_job *j)
{
    if (!j->stopped && shell_break_pressed(j->mark))
        j->stopped = true;
    /* A shutdown from elsewhere (the lid, the battery, the desktop): stop
     * at the next step, map saved, so the disks can be switched off
     * cleanly (audit 13). */
    if (!j->stopped && power_shutting_down())
        j->stopped = j->shutdown = true;
    if (j->src->unregistered || disk_of(j->src)->detached)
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
    chunk_feed(j, sector, count, data);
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
    for (int i = 0; i < attempts && !interrupted(j); i++)
        if (block_read_uncached(j->src, sector, count, j->buffer) == 0)
            return true;
    return false;
}

static void record(struct image_job *j, uint64_t sector, uint64_t count, char status)
{
    if (j->fatal == 0 && map_set(j, sector, count, status) < 0)
        j->fatal = -ENOMEM;
}

/* Every so often: the image's data onto the disk, read back what is new,
 * then the sums and the map. */
static void checkpoint(struct image_job *j, bool force)
{
    uint64_t now = timer_uptime_ms();
    if (!force && now - j->last_save < MAP_SAVE_MS)
        return;
    j->last_save = now;
    int err = vfs_sync_path(j->file);
    if (err == 0)
        err = verify_pending(j);
    if (err == 0)
        err = sums_save(j);
    if (err == 0)
        err = map_save(j);
    if (err < 0 && j->fatal == 0)
        j->fatal = err;
}

/* The careful way, for what failed in a big read or was bad before: 4 KiB
 * blocks (aligned on the disk), then single sectors. A disk that went
 * away meanwhile is not taken for bad sectors: nothing is recorded. */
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
                if (interrupted(j))
                    break;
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
        } else if (!interrupted(j)) {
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
            "       image --resume --force-source DEVICE FILE\n"
            "                                    continue although the map can't show\n"
            "                                    that DEVICE is the disk it is a copy of\n"
            "  'disks' lists the devices. FILE.map lists what could not be read.\n");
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
    if (strncmp(dst.type, "fat", 3) == 0 && bytes >= FAT32_LIMIT) {
        kprintf("image: %s is %s, and %s is FAT, which can't hold a file of 4 GiB or more.\n"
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
    need += 64 * 1024 + (uint64_t)j->count * 48 +            /* the map, twice */
            2 * (j->sectors / j->chunk + 1) * (40 + SHA256_SIZE * 2);  /* the sums, twice */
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

/* --resume: is the map this device's, and the image what the map says?
 * Prints why not; nothing is changed on the disk either way. */
static bool resume_checks(struct image_job *j, bool force_source)
{
    char why[200];
    int same = compare_ids(&j->map_id, &j->id, why, sizeof why);
    if (same == OTHER_SIZE) {
        kprintf("image: %s is not a map of %s: %s.\nNothing was changed. Start a new image "
                "under another name instead.\n", j->map_path, j->device, why);
        return false;
    }
    if (same == OTHER_SOURCE && !force_source) {
        kprintf("image: %s is a map of another disk: %s.\nNothing was changed: the map and "
                "%s stay as they are. Continue it with the disk it was made from; if you\n"
                "are certain this is that disk (its partition table was changed since), "
                "'image --resume --force-source %s %s'.\n", j->map_path, why, j->file,
                j->device, j->typed);
        return false;
    }
    if (same == UNCONFIRMED && !force_source) {
        kprintf("image: can't tell whether %s is the disk %s was copied from: %s.\n"
                "Nothing was changed. If you are sure it is, 'image --resume --force-source "
                "%s %s'.\n", j->device, j->file, why, j->device, j->typed);
        return false;
    }
    if (same != SAME_SOURCE)
        kprintf("  --force-source: continuing although %s.\n", why);
    return true;
}

/* What the map calls copied must be in FILE: past its end is copied again. */
static int cover_check(struct image_job *j, uint64_t size)
{
    uint64_t have = size / SECTOR_SIZE;
    for (size_t i = 0; i < j->count;) {
        struct range r = j->ranges[i];
        if (r.status != '+' || r.start + r.count <= have) {
            i++;
            continue;
        }
        uint64_t from = r.start > have ? r.start : have;
        j->short_sectors += r.start + r.count - from;
        int err = map_set(j, from, r.start + r.count - from, '?');
        if (err < 0)
            return err;
        i = 0;                          /* the list changed: look again */
    }
    return 0;
}

static void say_how_it_ended(struct image_job *j, uint64_t bad, uint64_t left,
                             const char **how)
{
    uint64_t copied = j->sectors - bad - left, verified = verified_sectors(j);
    char text[24], part[24];
    if (j->gone)
        *how = "Source disappeared";
    else if (j->fatal)
        *how = "Destination failure";
    else if (j->stopped)
        *how = "Interrupted";
    else if (j->failed_verify > 0)
        *how = "Verification failed";
    else if (left > 0)
        *how = "Incomplete";
    else if (bad > 0)
        *how = "Complete with unreadable sectors";
    else if (verified == j->sectors)
        *how = "Complete and verified";
    else
        *how = "Complete";
    size_text(copied * SECTOR_SIZE, text, sizeof text);
    kprintf("%s: %s copied", *how, text);
    if (verified > 0 && verified < copied) {
        size_text(verified * SECTOR_SIZE, part, sizeof part);
        kprintf(" (%s of it read back from the image and checked)", part);
    } else if (verified > 0) {
        kprintf(" (all of it read back from the image and checked)");
    }
    kprintf(", %lu unreadable sector%s (zeros in the image)", (unsigned long)bad, s_if(bad));
    if (left > 0) {
        size_text(left * SECTOR_SIZE, text, sizeof text);
        kprintf(", %s not copied yet", text);
    }
    if (j->failed_verify > 0) {
        size_text(j->failed_verify * SECTOR_SIZE, text, sizeof text);
        kprintf(", %s read back differently (not counted as copied)", text);
    }
    kprintf(".\n");
    if (j->gone)
        kprintf("%s is gone (unplugged?). Plug it in again, then 'image --resume %s %s' "
                "continues.\n", j->device, j->device, j->typed);
    else if (j->fatal)
        kprintf("Writing %s failed: %s. Free some room or use another disk, then "
                "'image --resume %s %s'.\n", j->file, error_name(j->fatal), j->device,
                j->typed);
    else if (j->shutdown)
        kprintf("Stopped: the computer is shutting down. 'image --resume %s %s' continues "
                "after the next start.\n", j->device, j->typed);
    else if (j->stopped)
        kprintf("Interrupted by Ctrl+C; 'image --resume %s %s' continues.\n", j->device,
                j->typed);
    else if (j->failed_verify > 0)
        kprintf("The disk holding %s may be failing. 'image --resume %s %s' copies those "
                "parts again.\n", j->file, j->device, j->typed);
    else if (left > 0)
        kprintf("'image --resume %s %s' continues.\n", j->device, j->typed);
    else if (bad > 0)
        kprintf("'image --resume %s %s' tries the unreadable sectors once more.\n", j->device,
                j->typed);
    kprintf("The map: %s\n", j->map_path);
}

/* FILE.sha256, for a copy made whole in one run. */
static void save_whole_hash(struct image_job *j)
{
    uint8_t digest[SHA256_SIZE];
    char hex[SHA256_SIZE * 2 + 1], text[SHA256_SIZE * 2 + FILE_PATH_MAX + 4];
    sha256_final(&j->hash, digest);
    hex_text(digest, SHA256_SIZE, hex);
    const char *name = strrchr(j->file, '/');
    size_t used = ksnprintf(text, sizeof text, "%s  %s\n", hex, name ? name + 1 : j->file);
    if (used >= sizeof text)
        used = sizeof text - 1;
    char *path = j->map_new;            /* reused: FILE.sha256 */
    struct vfs_file *f;
    int err = ksnprintf(path, FILE_PATH_MAX, "%s.sha256", j->file) < FILE_PATH_MAX
              ? vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) : -ENAMETOOLONG;
    if (err == 0) {
        long n = vfs_write(f, text, used);
        vfs_close(f);
        err = n == (long)used ? vfs_sync_path(path) : n < 0 ? (int)n : -ENOSPC;
    }
    if (err == 0)
        kprintf("SHA-256 of the image: %s (in %s.sha256)\n", hex, j->file);
    else
        kprintf("SHA-256 of the image: %s (%s.sha256 could not be saved: %s)\n", hex,
                j->file, error_name(err));
}

void cmd_image(const char *args)
{
    char line[SHELL_LINE_MAX];
    const char *words[5];
    strlcpy(line, args != NULL ? args : "", sizeof line);
    int count = shell_split(line, words, 5);
    bool resume = false, force_source = false, odd = count < 0;
    int first = 0;
    for (; first < count && strncmp(words[first], "--", 2) == 0; first++) {
        if (strcmp(words[first], "--resume") == 0)
            resume = true;
        else if (strcmp(words[first], "--force-source") == 0)
            force_source = true;
        else
            odd = true;
    }
    if (odd || count - first != 2 || (force_source && !resume)) {
        usage();
        return;
    }
    const char *device = words[first], *typed = words[first + 1];
    if (!shell_is_root()) {
        kprintf("image: only root copies whole disks ('sudo image ...')\n");
        return;
    }
    struct image_job *j = kzalloc(sizeof *j);
    if (j == NULL) {
        kprintf("image: out of memory\n");
        return;
    }
    j->hold = -1;
    j->file = kmalloc(FILE_PATH_MAX);
    j->map_path = kmalloc(FILE_PATH_MAX);
    j->map_new = kmalloc(FILE_PATH_MAX);
    j->sums_path = kmalloc(FILE_PATH_MAX);
    j->sums_new = kmalloc(FILE_PATH_MAX);
    j->buffer = kmalloc(BIG * SECTOR_SIZE);
    j->device = device;
    j->typed = typed;
    j->src = block_get(device);
    int err = 0;
    if (j->file == NULL || j->map_path == NULL || j->map_new == NULL || j->buffer == NULL ||
        j->sums_path == NULL || j->sums_new == NULL) {
        kprintf("image: out of memory\n");
        goto out;
    }
    if (j->src == NULL) {
        kprintf("image: no device '%s' ('disks' lists them)\n", device);
        goto out;
    }
    j->sectors = j->src->sectors;
    j->first_sector = j->src->parent != NULL ? j->src->start : 0;
    j->chunk = chunk_size(j->sectors);
    if ((err = shell_path(typed, j->file)) < 0 ||
        ksnprintf(j->map_path, FILE_PATH_MAX, "%s.map", j->file) >= FILE_PATH_MAX ||
        ksnprintf(j->map_new, FILE_PATH_MAX, "%s.map.new", j->file) >= FILE_PATH_MAX ||
        ksnprintf(j->sums_path, FILE_PATH_MAX, "%s.sums", j->file) >= FILE_PATH_MAX ||
        ksnprintf(j->sums_new, FILE_PATH_MAX, "%s.sums.new", j->file) >= FILE_PATH_MAX) {
        kprintf("image: %s: %s\n", typed, err < 0 ? error_name(err) : "the name is too long");
        goto out;
    }
    if (j->sectors == 0) {
        kprintf("image: %s is empty\n", device);
        goto out;
    }
    identify(j->src, &j->id);
    /* The map: a new one, all "not tried", or the one to continue. */
    if (resume) {
        err = map_load(j);
        if (err < 0) {
            kprintf("image: %s can't be used to continue (%s): it must be the map of a "
                    "copy of %s. Nothing was changed.\n", j->map_path,
                    err == -EINVAL ? "it is damaged, or doesn't describe this device"
                                   : error_name(err),
                    device);
            goto out;
        }
        if (!resume_checks(j, force_source))
            goto out;
    } else if ((err = map_reserve(j, 1)) == 0) {
        j->ranges[j->count++] = (struct range){ 0, j->sectors, '?' };
    }
    struct file_info map_info;
    if (!resume && (vfs_stat(j->map_path, &map_info) == 0 ||
                    vfs_stat(j->sums_path, &map_info) == 0)) {
        kprintf("image: %s already exists (an earlier copy?). 'image --resume %s %s' "
                "continues it.\n", vfs_stat(j->map_path, &map_info) == 0 ? j->map_path
                                                                        : j->sums_path,
                device, typed);
        goto out;
    }
    uint64_t existing = 0;
    if (err < 0 || !checks_pass(j, resume, &existing))
        goto out;

    /* --resume: the image must hold what the map calls copied, and what
     * was verified must still read back the same. */
    uint64_t changed = 0;
    if (resume) {
        if ((err = cover_check(j, existing)) == 0 && (err = sums_load(j)) == 0 &&
            j->sum_count > 0) {
            kprintf("Checking %s against %s ...\n", j->file, j->sums_path);
            err = verify_sums(j, &changed);
        }
        if (err < 0) {
            kprintf("image: checking %s against its map failed (%s). Nothing was changed.\n",
                    j->file, error_name(err));
            goto out;
        }
    }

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
    if (!resume && j->id.disk_id[0] == '\0' && j->id.volume_serial == 0)
        kprintf("  %s has no disk id or volume serial number, so the map can't show which "
                "disk it is of:\n  continuing later takes 'image --resume --force-source'.\n",
                device);
    block_sync(j->src);                 /* what the cache holds, onto the disk first */
    if (resume) {
        if (j->short_sectors > 0) {
            size_text(j->short_sectors * SECTOR_SIZE, size, sizeof size);
            kprintf("  %s is shorter than its map says: %s the map called copied is not in "
                    "it, and is copied again.\n", j->file, size);
        }
        if (j->damaged_sums > 0)
            kprintf("  %s: %lu line%s not understood (those parts are not verified).\n",
                    j->sums_path, (unsigned long)j->damaged_sums, s_if(j->damaged_sums));
        if (changed > 0) {
            size_text(changed * SECTOR_SIZE, size, sizeof size);
            kprintf("  %s of the image no longer matches %s: copied again.\n", size,
                    j->sums_path);
        }
        char bad[24];
        size_text(map_count(j, '?') * SECTOR_SIZE, size, sizeof size);
        size_text(map_count(j, '-') * SECTOR_SIZE, bad, sizeof bad);
        kprintf("  Continuing: %s not copied yet, %s unreadable before (tried once more).\n",
                size, bad);
    }
    /* The shutdown waits for this copy to stop (shell/power.h). */
    j->hold = power_hold("image");
    if (j->hold < 0) {
        kprintf("image: %s\n", j->hold == -EBUSY ? "the computer is shutting down; nothing "
                "was copied" : "too much disk work at once; try again later");
        goto out;
    }
    err = vfs_open(j->file, resume ? FILE_WRITE : FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE,
                   &j->out);
    if (err < 0) {
        shell_fail("image", "write", j->file, err);
        goto out;
    }
    struct cred me = cred_current();
    security_event(SECURITY_EVENT_RECOVERY, me.uid, 0, device, "image %s -> %s: started%s%s",
                   device, j->file, resume ? " (resumed)" : "",
                   force_source ? " (--force-source)" : "");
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
    vfs_close(j->out);
    j->out = NULL;
    checkpoint(j, true);
    /* All of it there? (A short image is never made whole with zeros.) */
    struct file_info now;
    uint64_t short_before = j->short_sectors;
    if (!j->fatal && vfs_stat(j->file, &now) == 0 && now.size < j->sectors * SECTOR_SIZE &&
        cover_check(j, now.size) == 0 && j->short_sectors > short_before) {
        j->last_save = 0;
        checkpoint(j, true);
    }
    progress(j, true);

    /* What happened. */
    uint64_t bad = map_count(j, '-'), left = map_count(j, '?');
    const char *how;
    say_how_it_ended(j, bad, left, &how);
    if (!j->fatal && left == 0 && bad == 0 && j->hashing && j->hashed == j->sectors)
        save_whole_hash(j);
    security_event(SECURITY_EVENT_RECOVERY, me.uid, 0, device,
                   "image %s -> %s: %s, %lu sectors copied (%lu verified), %lu unreadable, "
                   "%lu left", device, j->file, how,
                   (unsigned long)(j->sectors - bad - left), (unsigned long)verified_sectors(j),
                   (unsigned long)bad, (unsigned long)left);
out:
    if (j->out != NULL)
        vfs_close(j->out);
    power_release(j->hold);
    block_put(j->src);
    kfree(j->ranges);
    kfree(j->pending);
    kfree(j->sums);
    kfree(j->buffer);
    kfree(j->file);
    kfree(j->map_path);
    kfree(j->map_new);
    kfree(j->sums_path);
    kfree(j->sums_new);
    kfree(j);
}
