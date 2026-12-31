/*
 * image_cmds.c - `image DEVICE FILE` (root): copy a whole disk or a
 * partition (usb0, usb0p2, nvme0n1p3, ...) sector by sector into FILE on
 * another disk - the first thing to do with a disk that is dying, before
 * anything else reads it hard. `image --resume DEVICE FILE` continues a
 * copy that was stopped and tries the bad parts once more.
 *
 * The source is only ever READ (block_read_uncached: straight from the
 * driver, around the cache, never a write - not even of the cache's own
 * unwritten data for it: audit 13; a source with such data is imaged as
 * the disk holds it, and that is said). How it is read - GNU ddrescue's
 * order, so that what reads easily is safe before the disk is worn on
 * what doesn't (THE ORDER, below):
 *
 *   1. copying: big pieces (1 MiB); one that fails is marked "not
 *      trimmed" and the copy skips ahead, more after each failure in a
 *      row; 2. sweeping: what was skipped, big pieces again; 3. trimming:
 *      each failed piece read from both ends inwards up to its first bad
 *      sector from each side; 4. scraping: what is between, in 4 KiB
 *      pieces, sector by sector where one fails. A sector that can't be
 *      read becomes 512 zeros in FILE and a bad range in FILE.map.
 *
 * Each read is made by a reader thread of the run while the console
 * looks at Ctrl+C: a read that hangs on a dying disk never holds the
 * console (THE READER).
 *
 * FILE.map is a ddrescue map (GNU ddrescue's mapfile format, so its tools
 * can read it, and a ddrescue run can be continued here and back): byte
 * ranges marked "+" (copied), "-" (unreadable: zeros in the image), "?"
 * (not tried yet), "*" (not trimmed) and "/" (not scraped) - each kept
 * as it is. It is saved every 30 seconds - after the image's data is on
 * the disk - and at the end, written in pieces and put in place by the
 * file system's atomic replace; any size is read back (no limit). Its
 * comment lines (which ddrescue skips) also say which disk it is
 * a copy of: size, model, the partition's place on its disk, the disk's
 * id (from its partition table) and the volume's serial number.
 *
 * FILE.sums holds a SHA-256 for each range ("chunk") that was read from
 * the source in one go, in order, with no bad sector: hashed as it was
 * read, then read back from FILE once it is on the disk - only when both
 * agree is the chunk "verified" and listed. A chunk read back differently
 * is marked "not copied yet" again.
 *
 * FILE AND ITS COMPANIONS ARE NEVER REACHED THROUGH A LINK (review r1 of
 * audit 13): FILE's folder is opened once, and FILE, FILE.map(.new),
 * FILE.sums(.new) and FILE.sha256 are each a confined lookup below it
 * (vfs.h "CONFINED LOOKUPS") whose last part is never followed (-ELOOP).
 * The disk check is made on that open folder's own volume: a link left
 * in the destination can't send the copy onto the disk being rescued.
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
 * Then it goes through the order above for what is not finished, and
 * tries each "-" range once more.
 * A copy made in one run with no unreadable sector also gets FILE.sha256
 * (sha256sum's format) over the whole image.
 *
 * The end says what the image is: complete and verified; complete (some
 * of it verified); complete with N unreadable sectors (never "verified":
 * those are zeros); interrupted, with the command that continues;
 * source disappeared; destination failure; verification failed.
 *
 * Refused, before anything is read: an account that isn't root; FILE on
 * the same physical disk as the source (any partition of it, or an
 * encrypted volume on it - block_physical_disk: a dying disk is never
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
#include "sched/thread.h"
#include "sync/semaphore.h"
#include "lib/panic.h"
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
#define SUMS_LINES   65536u             /* chunks are made big enough for this     */
#define FAT32_LIMIT  (4ull << 30)       /* FAT32 files are smaller than 4 GiB      */
#define SOURCE_TAG   "# source:"

/* A range of sectors and what is known of it: '+' copied, '-' bad, '?' not
 * tried, '*' not trimmed, '/' not scraped. The ranges are sorted, don't
 * overlap and cover the whole source. */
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

struct map_block;
struct reader;

struct image_job {
    struct block_device *src;
    uint64_t sectors;                   /* of the source                   */
    uint64_t first_sector;              /* of the source on its disk (alignment) */
    const char *device, *typed;
    char    *file, *map_path, *map_new, *sums_path, *sums_new;
    char    *parent;                    /* FILE's folder                    */
    struct vfs_file *dir;               /* ... open: every file below it    */
    size_t   leaf_at;                   /* FILE's name starts here in each path */
    struct vfs_file *out;
    struct map_block **blocks;          /* the map (THE MAP)                */
    size_t   block_count, block_capacity, count;
    uint64_t totals[5];                 /* sectors of each status (statuses) */
    struct reader *reader;              /* THE READER                      */
    const char *phase;                  /* for the progress line           */
    uint8_t *buffer;                    /* BIG sectors                     */
    uint64_t mark;
    bool     stopped;
    bool     shutdown;                  /* stopped: the computer shuts down */
    int      hold;                      /* power_hold's, -1 none            */
    int      fatal;                     /* FILE can't be written: stop      */
    bool     gone;                      /* the source disappeared           */
    uint64_t started, last_progress, last_save;
    uint64_t todo;                      /* sectors this run means to read  */
    uint64_t unfinished_at_start;       /* '?', '*' and '/' at the start    */
    uint64_t retried;                   /* bad sectors read once more       */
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

/* The whole disk a device is on (its partition table, its model). */
static struct block_device *disk_of(struct block_device *dev)
{
    return dev->parent != NULL ? dev->parent : dev;
}

/* Text from a disk or a map (a model, an id), made safe to show and to
 * write into the map: no quote, no control character (a hostile USB
 * device's model or a crafted map can't drive the terminal). */
static void tame(char *text)
{
    for (unsigned char *p = (unsigned char *)text; *p; p++)
        if (*p == '"' || *p < ' ' || *p == 0x7F || *p >= 0x80)
            *p = '\'';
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
    tame(id->model);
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
            tame(id->disk_id);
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
            tame(id->model);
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

/*
 * The ranges, sorted, in blocks of MAP_BLOCK: a block-sorted list. A
 * badly damaged disk has many ranges (every other sector bad makes one
 * per sector), and each sector the trimming or scraping marks splits or
 * joins one: finding a range takes a halving over the blocks, then over
 * one block (O(log n)); a split or a join moves at most one block's
 * entries, or the block pointers when a block is made or freed - never
 * the whole list (audit 13: the flat array made a damaged disk's copy
 * O(n^2)). The sectors of each status are counted as they change, so
 * map_count is O(1).
 */
#define MAP_BLOCK 128

struct map_block {
    size_t       n;
    struct range r[MAP_BLOCK];
};

/* A place in the list: block b, entry i. */
struct map_pos {
    size_t b, i;
};

static const char statuses[] = "?*/-+";

static int status_index(char status)
{
    const char *at = strchr(statuses, status);
    KASSERT(status != '\0' && at != NULL);
    return (int)(at - statuses);
}

static struct range *map_at(struct image_job *j, struct map_pos p)
{
    return &j->blocks[p.b]->r[p.i];
}

static bool map_next(const struct image_job *j, struct map_pos *p)
{
    if (++p->i < j->blocks[p->b]->n)
        return true;
    p->i = 0;
    return ++p->b < j->block_count;
}

static bool map_prev(const struct image_job *j, struct map_pos *p)
{
    if (p->i > 0) {
        p->i--;
        return true;
    }
    if (p->b == 0)
        return false;
    p->b--;
    p->i = j->blocks[p->b]->n - 1;
    return true;
}

/* The range holding `sector` (< j->sectors; the ranges cover them all). */
static struct map_pos map_find(const struct image_job *j, uint64_t sector)
{
    size_t low = 0, high = j->block_count;          /* the last block starting <= sector */
    while (high - low > 1) {
        size_t mid = low + (high - low) / 2;
        if (j->blocks[mid]->r[0].start <= sector)
            low = mid;
        else
            high = mid;
    }
    const struct map_block *k = j->blocks[low];
    size_t a = 0, z = k->n;                         /* the last entry starting <= sector */
    while (z - a > 1) {
        size_t mid = a + (z - a) / 2;
        if (k->r[mid].start <= sector)
            a = mid;
        else
            z = mid;
    }
    KASSERT(k->r[a].start <= sector && sector < k->r[a].start + k->r[a].count);
    return (struct map_pos){ low, a };
}

static void map_free(struct image_job *j)
{
    for (size_t b = 0; b < j->block_count; b++)
        kfree(j->blocks[b]);
    kfree(j->blocks);
    j->blocks = NULL;
    j->block_count = j->block_capacity = 0;
    j->count = 0;
    memset(j->totals, 0, sizeof j->totals);
}

/* A new empty block at index `b` of the block list. */
static int map_new_block(struct image_job *j, size_t b)
{
    if (j->block_count == j->block_capacity) {
        size_t capacity = j->block_capacity ? j->block_capacity * 2 : 16;
        struct map_block **grown = krealloc(j->blocks, capacity * sizeof *grown);
        if (grown == NULL)
            return -ENOMEM;
        j->blocks = grown;
        j->block_capacity = capacity;
    }
    struct map_block *k = kmalloc(sizeof *k);
    if (k == NULL)
        return -ENOMEM;
    k->n = 0;
    memmove(&j->blocks[b + 1], &j->blocks[b], (j->block_count - b) * sizeof *j->blocks);
    j->blocks[b] = k;
    j->block_count++;
    return 0;
}

/* Put `r` right after the range at `p` (or first, into an empty list). */
static int map_insert_after(struct image_job *j, struct map_pos p, struct range r)
{
    if (j->block_count == 0) {
        int err = map_new_block(j, 0);
        if (err < 0)
            return err;
        j->blocks[0]->r[0] = r;
        j->blocks[0]->n = 1;
    } else {
        struct map_block *k = j->blocks[p.b];
        size_t at = p.i + 1;
        if (k->n == MAP_BLOCK) {
            /* Full: its upper half into a new block after it. */
            int err = map_new_block(j, p.b + 1);
            if (err < 0)
                return err;
            struct map_block *upper = j->blocks[p.b + 1];
            size_t half = MAP_BLOCK / 2;
            memcpy(upper->r, &k->r[half], (MAP_BLOCK - half) * sizeof *k->r);
            upper->n = MAP_BLOCK - half;
            k->n = half;
            if (at > half) {
                k = upper;
                at -= half;
            }
        }
        memmove(&k->r[at + 1], &k->r[at], (k->n - at) * sizeof *k->r);
        k->r[at] = r;
        k->n++;
    }
    j->count++;
    j->totals[status_index(r.status)] += r.count;
    return 0;
}

/* Take the range at `p` out (its sectors are counted again by the caller). */
static void map_remove(struct image_job *j, struct map_pos p)
{
    struct map_block *k = j->blocks[p.b];
    j->totals[status_index(k->r[p.i].status)] -= k->r[p.i].count;
    memmove(&k->r[p.i], &k->r[p.i + 1], (k->n - p.i - 1) * sizeof *k->r);
    k->n--;
    j->count--;
    if (k->n == 0) {
        kfree(k);
        memmove(&j->blocks[p.b], &j->blocks[p.b + 1],
                (j->block_count - p.b - 1) * sizeof *j->blocks);
        j->block_count--;
    }
}

/* The whole source, one range of `status`. */
static int map_start(struct image_job *j, char status)
{
    map_free(j);
    return map_insert_after(j, (struct map_pos){ 0, 0 },
                            (struct range){ 0, j->sectors, status });
}

/* A range after all the others (loading a map, in order). */
static int map_append(struct image_job *j, struct range r)
{
    if (j->block_count == 0)
        return map_insert_after(j, (struct map_pos){ 0, 0 }, r);
    struct map_pos last = { j->block_count - 1, j->blocks[j->block_count - 1]->n - 1 };
    return map_insert_after(j, last, r);
}

/* Make `at` the start of a range (it may be the end of the device). */
static int map_split(struct image_job *j, uint64_t at)
{
    if (at >= j->sectors)
        return 0;
    struct map_pos p = map_find(j, at);
    struct range *r = map_at(j, p);
    if (r->start == at)
        return 0;
    struct range upper = { at, r->start + r->count - at, r->status };
    r->count = at - r->start;
    j->totals[status_index(upper.status)] -= upper.count;     /* counted again below */
    return map_insert_after(j, p, upper);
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
    /* The first range of the stretch takes it all; the others go. */
    struct map_pos p = map_find(j, start);
    struct range *r = map_at(j, p);
    j->totals[status_index(r->status)] -= r->count;
    r->count = count;
    r->status = status;
    j->totals[status_index(status)] += count;
    for (;;) {
        struct map_pos q = p;
        if (!map_next(j, &q) || map_at(j, q)->start >= start + count)
            break;
        map_remove(j, q);                           /* p stays where it is */
    }
    /* Joined with the neighbours that say the same. */
    struct map_pos q = p;
    if (map_next(j, &q) && map_at(j, q)->status == status) {
        uint64_t more = map_at(j, q)->count;
        map_remove(j, q);
        p = map_find(j, start);
        map_at(j, p)->count += more;
        j->totals[status_index(status)] += more;
    }
    q = p;
    if (map_prev(j, &q) && map_at(j, q)->status == status) {
        uint64_t more = map_at(j, p)->count;
        map_remove(j, p);
        q = map_find(j, start - 1);
        map_at(j, q)->count += more;
        j->totals[status_index(status)] += more;
    }
    return 0;
}

static uint64_t map_count(const struct image_job *j, char status)
{
    return j->totals[status_index(status)];
}

/* Not finished yet: not tried, not trimmed, not scraped. */
static uint64_t map_unfinished(const struct image_job *j)
{
    return map_count(j, '?') + map_count(j, '*') + map_count(j, '/');
}

/* Is all of start .. start+count-1 `status`? */
static bool map_all(struct image_job *j, uint64_t start, uint64_t count, char status)
{
    if (count == 0 || start >= j->sectors)
        return true;
    struct map_pos p = map_find(j, start);
    do {
        const struct range *r = map_at(j, p);
        if (r->start >= start + count)
            break;
        if (r->status != status)
            return false;
    } while (map_next(j, &p));
    return true;
}

/* The first range of `status` at or after sector `from` (clipped to start
 * there): true and the range, or false. */
static bool map_next_with(struct image_job *j, uint64_t from, char status, uint64_t *start,
                          uint64_t *count)
{
    if (from >= j->sectors)
        return false;
    struct map_pos p = map_find(j, from);
    do {
        const struct range *r = map_at(j, p);
        if (r->status == status) {
            *start = r->start > from ? r->start : from;
            *count = r->start + r->count - *start;
            return true;
        }
    } while (map_next(j, &p));
    return false;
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

/*
 * A text file read line by line, in pieces (no limit on its size: a map
 * of half a million ranges is read as easily as one of three). A line
 * longer than LINE_MAX is damage: -EINVAL.
 */
#define LINE_MAX     512
#define READ_PIECE   (64u * 1024)

struct line_reader {
    struct vfs_file *f;
    char    *buffer;                    /* READ_PIECE + LINE_MAX + 1        */
    size_t   have, at;
    uint64_t offset;
    bool     end;
};

/* The name below FILE's folder of one of the job's paths (each is FILE
 * with a suffix). */
static const char *leaf(const struct image_job *j, const char *path)
{
    return path + j->leaf_at;
}

/* One of the job's files, below FILE's folder, never through a link. */
static int open_below(struct image_job *j, const char *path, unsigned flags,
                      struct vfs_file **out)
{
    return vfs_open_beneath(j->dir, leaf(j, path), flags | FILE_NOFOLLOW, out);
}

static int lines_open(struct image_job *j, struct line_reader *lr, const char *path)
{
    memset(lr, 0, sizeof *lr);
    lr->buffer = kmalloc(READ_PIECE + LINE_MAX + 1);
    if (lr->buffer == NULL)
        return -ENOMEM;
    int err = open_below(j, path, FILE_READ, &lr->f);
    if (err < 0) {
        kfree(lr->buffer);
        lr->buffer = NULL;
    }
    return err;
}

static void lines_close(struct line_reader *lr)
{
    if (lr->f != NULL)
        vfs_close(lr->f);
    kfree(lr->buffer);
}

/* The next line (its '\n' taken away) in *line: 1, 0 at the end, or an
 * error. The line lives until the next call. */
static int lines_next(struct line_reader *lr, char **line)
{
    for (;;) {
        char *start = lr->buffer + lr->at;
        char *nl = memchr(start, '\n', lr->have - lr->at);
        if (nl != NULL) {
            *nl = '\0';
            *line = start;
            lr->at = (size_t)(nl - lr->buffer) + 1;
            return 1;
        }
        size_t rest = lr->have - lr->at;
        if (lr->end) {
            if (rest == 0)
                return 0;
            start[rest] = '\0';                     /* the last line, without '\n' */
            *line = start;
            lr->at = lr->have;
            return 1;
        }
        if (rest > LINE_MAX)
            return -EINVAL;
        memmove(lr->buffer, start, rest);
        lr->have = rest;
        lr->at = 0;
        long n = vfs_pread(lr->f, lr->offset, lr->buffer + rest, READ_PIECE);
        if (n < 0)
            return (int)n;
        lr->offset += (uint64_t)n;
        lr->have += (size_t)n;
        lr->end = n == 0;
    }
}

/* Read FILE.map (or the FILE.map.new a crash left): 0, or why not. Its
 * source line goes to j->map_id. Every ddrescue status is kept as it is:
 * '?' not tried, '*' not trimmed, '/' not scraped, '-' bad, '+' copied
 * (audit 13: '*' and '/' were read as '-', and a ddrescue run continued
 * here then lost its phases). */
static int map_load(struct image_job *j)
{
    struct line_reader lr;
    int err = lines_open(j, &lr, j->map_path);
    if (err == -ENOENT)
        err = lines_open(j, &lr, j->map_new);
    if (err < 0)
        return err;
    map_free(j);
    memset(&j->map_id, 0, sizeof j->map_id);
    bool status_line = true;            /* ddrescue's "current_pos" line first */
    uint64_t next = 0;
    char *line;
    int got;
    while (err == 0 && (got = lines_next(&lr, &line)) == 1) {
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
                char status = *p != '\0' && strchr(statuses, *p) != NULL ? *p : 0;
                if (status == 0 || pos != next || pos % SECTOR_SIZE ||
                    length % SECTOR_SIZE || length == 0 || length / SECTOR_SIZE > j->sectors ||
                    pos / SECTOR_SIZE > j->sectors - length / SECTOR_SIZE)
                    err = -EINVAL;
                else
                    err = map_append(j, (struct range){ pos / SECTOR_SIZE,
                                                        length / SECTOR_SIZE, status });
                next = pos + length;
            }
        }
    }
    if (err == 0 && got < 0)
        err = got;
    lines_close(&lr);
    if (err == 0 && next != j->sectors * SECTOR_SIZE)
        err = -EINVAL;                  /* not this device's size */
    if (err < 0)
        map_free(j);
    return err;
}

/*
 * A text file written in pieces to NEW, onto the disk, then put in place
 * of PATH by the file system's atomic replace (docs/SAFE_SAVING.md: after
 * a power cut PATH is the old text or the new one). The text is never
 * whole in memory: a map of many ranges costs a small buffer, not an
 * allocation of all of it every 30 s that could end the run (audit 13).
 */
struct text_writer {
    struct vfs_file *f;
    char  *buffer;
    size_t used;
    int    err;
};

#define WRITE_PIECE (16u * 1024)

static void text_put(struct text_writer *w, const char *format, ...)
    KPRINTF_FORMAT(2, 3);

static void text_flush(struct text_writer *w)
{
    if (w->err == 0 && w->used > 0) {
        long n = vfs_write(w->f, w->buffer, w->used);
        if (n != (long)w->used)
            w->err = n < 0 ? (int)n : -ENOSPC;
    }
    w->used = 0;
}

static void text_put(struct text_writer *w, const char *format, ...)
{
    if (w->err != 0)
        return;
    if (WRITE_PIECE - w->used < LINE_MAX)
        text_flush(w);
    va_list args;
    va_start(args, format);
    size_t n = kvsnprintf(w->buffer + w->used, WRITE_PIECE - w->used, format, args);
    va_end(args);
    if (n >= WRITE_PIECE - w->used)
        w->err = -EINVAL;               /* a line longer than LINE_MAX: a bug */
    else
        w->used += n;
}

static int text_begin(struct image_job *j, struct text_writer *w, const char *new_path)
{
    memset(w, 0, sizeof *w);
    w->buffer = kmalloc(WRITE_PIECE);
    if (w->buffer == NULL)
        return -ENOMEM;
    int err = open_below(j, new_path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &w->f);
    if (err < 0) {
        kfree(w->buffer);
        w->buffer = NULL;
    }
    return err;
}

static int text_end(struct image_job *j, struct text_writer *w, const char *path,
                    const char *new_path)
{
    text_flush(w);
    int err = w->err;
    if (err == 0)
        err = vfs_file_sync(w->f);
    vfs_close(w->f);
    kfree(w->buffer);
    /* The atomic replace, both names below the folder, neither followed
     * (a link as the old map is -ELOOP, never written through). */
    if (err == 0)
        err = vfs_rename_beneath(j->dir, leaf(j, new_path), leaf(j, path), true, NULL);
    return err;
}

/* The first range of the earliest unfinished phase: ddrescue's
 * current_pos and current_status. */
static void map_current(struct image_job *j, uint64_t *pos, char *status)
{
    for (const char *s = "?*/"; *s != '\0'; s++) {
        uint64_t start, count;
        if (map_count(j, *s) > 0 && map_next_with(j, 0, *s, &start, &count)) {
            *pos = start;
            *status = *s;
            return;
        }
    }
    *pos = 0;
    *status = '+';
}

/* FILE.map, written to FILE.map.new, then put in place. The data it calls
 * copied must be on the disk first: the caller syncs FILE before. */
static int map_save(struct image_job *j)
{
    struct text_writer w;
    int err = text_begin(j, &w, j->map_new);
    if (err < 0)
        return err;
    uint64_t pos;
    char status;
    map_current(j, &pos, &status);
    char id[LINE_MAX];
    if (id_line(&j->id, id, sizeof id) >= sizeof id)
        w.err = -EINVAL;
    text_put(&w, "# Mapfile. Created by Kovalen's image command\n"
                 "# Device: %s, %lu sectors of 512 bytes\n", j->device, (unsigned long)j->sectors);
    text_put(&w, "%s", id);
    text_put(&w, "# current_pos  current_status  current_pass\n"
                 "0x%08lX     %c               1\n"
                 "#      pos        size  status\n",
             (unsigned long)(pos * SECTOR_SIZE), status);
    for (size_t b = 0; b < j->block_count && w.err == 0; b++)
        for (size_t i = 0; i < j->blocks[b]->n; i++) {
            const struct range *r = &j->blocks[b]->r[i];
            text_put(&w, "0x%08lX  0x%08lX  %c\n", (unsigned long)(r->start * SECTOR_SIZE),
                     (unsigned long)(r->count * SECTOR_SIZE), r->status);
        }
    return text_end(j, &w, j->map_path, j->map_new);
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

/* FILE.sums, written in pieces to FILE.sums.new and put in place. */
static int sums_save(struct image_job *j)
{
    sums_prune(j);
    if (!j->sums_dirty)
        return 0;
    struct text_writer w;
    int err = text_begin(j, &w, j->sums_new);
    if (err < 0)
        return err;
    text_put(&w, "# SHA-256 of ranges of the image, as read from %s and read back "
                 "from the image\n#      pos        size  sha256\n", j->device);
    char hex[SHA256_SIZE * 2 + 1];
    for (size_t i = 0; i < j->sum_count && w.err == 0; i++) {
        hex_text(j->sums[i].digest, SHA256_SIZE, hex);
        text_put(&w, "0x%08lX  0x%08lX  %s\n", (unsigned long)(j->sums[i].start * SECTOR_SIZE),
                 (unsigned long)(j->sums[i].count * SECTOR_SIZE), hex);
    }
    err = text_end(j, &w, j->sums_path, j->sums_new);
    if (err == 0)
        j->sums_dirty = false;
    return err;
}

/* FILE.sums, for --resume: lines it doesn't understand are counted. More
 * lines than the image has chunks (twice over) are damage too: counted,
 * not kept (a hostile file can't make it take all memory). */
static int sums_load(struct image_job *j)
{
    struct line_reader lr;
    int err = lines_open(j, &lr, j->sums_path);
    if (err == -ENOENT)
        err = lines_open(j, &lr, j->sums_new);
    if (err == -ENOENT)
        return 0;
    if (err < 0)
        return err;
    size_t most = 2 * (size_t)(j->sectors / j->chunk + 1);
    char *line;
    int got;
    while (err == 0 && (got = lines_next(&lr, &line)) == 1) {
        const char *p = line;
        if (*p == '#' || *p == '\0')
            continue;
        uint64_t pos, length;
        struct sum s;
        bool ok = j->sum_count < most && hex_number(&p, &pos) && hex_number(&p, &length) &&
                  pos % SECTOR_SIZE == 0 && length % SECTOR_SIZE == 0 && length > 0 &&
                  pos / SECTOR_SIZE <= j->sectors &&
                  length / SECTOR_SIZE <= j->sectors - pos / SECTOR_SIZE;
        while (ok && (*p == ' ' || *p == '\t'))
            p++;
        for (size_t i = 0; ok && i < SHA256_SIZE; i++) {
            int hi = p[0] >= '0' && p[0] <= '9' ? p[0] - '0' : p[0] >= 'a' && p[0] <= 'f' ?
                     p[0] - 'a' + 10 : -1;
            int lo = hi < 0 ? -1 : p[1] >= '0' && p[1] <= '9' ? p[1] - '0' :
                     p[1] >= 'a' && p[1] <= 'f' ? p[1] - 'a' + 10 : -1;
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
    if (err == 0 && got < 0)
        err = got;
    lines_close(&lr);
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
    int err = open_below(j, j->file, FILE_READ, &f);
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
    int err = open_below(j, j->file, FILE_READ, &f);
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
     * at the next step - also while the reader waits for a read - map
     * saved, so the disks can be switched off cleanly (audit 13). */
    if (!j->stopped && power_shutting_down())
        j->stopped = j->shutdown = true;
    if (j->src->unregistered || block_physical_disk(j->src)->detached)
        j->gone = true;
    return j->stopped || j->fatal != 0 || j->gone;
}

/*
 * THE READER. A dying disk's read can hang for as long as its driver's
 * time-outs and resets allow (tens of seconds, more for a USB bridge).
 * Each read of the source is made by a kernel thread of the run's own,
 * while the console waits for it in steps of READ_WAIT_MS, looking at
 * Ctrl+C (and the disk pulled out) in between: Ctrl+C stops the run at
 * once, whatever the read does (audit 13). The read then left running
 * finishes on its own - into the reader's own buffer, with its own
 * reference to the device - and the reader frees itself after it. Never
 * a write: block_read_uncached reads around the cache.
 */
#define READ_WAIT_MS 100

struct reader {
    struct semaphore go, done;
    struct block_device *dev;           /* a reference of the reader's own  */
    uint8_t *buffer;                    /* BIG sectors, the reader's own    */
    uint64_t sector;
    size_t   count;
    int      result;
    bool     quit;                      /* the run has ended (atomic)       */
    int      refs;                      /* the run's and the thread's (atomic) */
};

static void reader_put(struct reader *r)
{
    if (__atomic_sub_fetch(&r->refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    block_put(r->dev);
    kfree(r->buffer);
    kfree(r);
}

static int reader_main(void *argument)
{
    struct reader *r = argument;
    for (;;) {
        semaphore_down(&r->go);
        if (__atomic_load_n(&r->quit, __ATOMIC_ACQUIRE))
            break;
        r->result = block_read_uncached(r->dev, r->sector, r->count, r->buffer);
        semaphore_up(&r->done);
    }
    reader_put(r);
    return 0;
}

static int reader_start(struct image_job *j)
{
    struct reader *r = kzalloc(sizeof *r);
    uint8_t *buffer = kmalloc(BIG * SECTOR_SIZE);
    if (r == NULL || buffer == NULL) {
        kfree(r);
        kfree(buffer);
        return -ENOMEM;
    }
    semaphore_init(&r->go, 0, "image reader go");
    semaphore_init(&r->done, 0, "image reader done");
    block_hold(j->src);
    r->dev = j->src;
    r->buffer = buffer;
    r->refs = 2;
    struct thread *t = thread_create("image reader", reader_main, r);
    if (t == NULL) {
        block_put(r->dev);
        kfree(buffer);
        kfree(r);
        return -ENOMEM;
    }
    thread_detach(t);
    j->reader = r;
    return 0;
}

/* The run is done with the reader (a read may still be under way). */
static void reader_stop(struct image_job *j)
{
    struct reader *r = j->reader;
    if (r == NULL)
        return;
    j->reader = NULL;
    __atomic_store_n(&r->quit, true, __ATOMIC_RELEASE);
    semaphore_up(&r->go);
    reader_put(r);
}

/* Sectors sector .. sector+count-1 of the source into j->buffer: 0, the
 * read's error, or -EINTR (Ctrl+C, the source gone, while it was read:
 * the run stops, the read is left to the reader). */
static int source_read(struct image_job *j, uint64_t sector, uint64_t count)
{
    struct reader *r = j->reader;
    if (r == NULL || interrupted(j))
        return -EINTR;
    r->sector = sector;
    r->count = count;
    semaphore_up(&r->go);
    while (semaphore_down_timeout(&r->done, READ_WAIT_MS) != 0) {
        if (interrupted(j)) {
            reader_stop(j);
            return -EINTR;
        }
    }
    if (r->result == 0)
        memcpy(j->buffer, r->buffer, count * SECTOR_SIZE);
    return r->result;
}

static void progress(struct image_job *j, bool force)
{
    uint64_t now = timer_uptime_ms();
    if (!force && now - j->last_progress < PROGRESS_MS)
        return;
    j->last_progress = now;
    /* What is done comes from the map (never more than really changed). */
    uint64_t left = map_unfinished(j), done = j->retried;
    done += j->unfinished_at_start > left ? j->unfinished_at_start - left : 0;
    if (done > j->todo)
        done = j->todo;
    char done_text[24], total[24], rate[24];
    size_text(done * SECTOR_SIZE, done_text, sizeof done_text);
    size_text(j->todo * SECTOR_SIZE, total, sizeof total);
    uint64_t ms = now - j->started;
    uint64_t per_second = ms > 0 ? done * SECTOR_SIZE * 1000 / ms : 0;
    size_text(per_second, rate, sizeof rate);
    unsigned percent = j->todo > 0 ? (unsigned)(done * 100 / j->todo) : 100;
    char eta[32] = "";
    if (per_second > 0 && done < j->todo) {
        uint64_t s = (j->todo - done) * SECTOR_SIZE / per_second;
        if (s >= 3600)
            ksnprintf(eta, sizeof eta, "  %lu h %lu min left", (unsigned long)(s / 3600),
                      (unsigned long)(s % 3600 / 60));
        else
            ksnprintf(eta, sizeof eta, "  %lu min %lu s left", (unsigned long)(s / 60),
                      (unsigned long)(s % 60));
    }
    kprintf("  %3u%%  %s of %s  %s/s%s  %s  bad sectors: %lu\n", percent, done_text, total, rate,
            eta, j->phase, (unsigned long)map_count(j, '-'));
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

static void record(struct image_job *j, uint64_t sector, uint64_t count, char status)
{
    if (j->fatal == 0 && map_set(j, sector, count, status) < 0)
        j->fatal = -ENOMEM;
}

/* Read and keep: 0 and copied ('+'); or the read's error, nothing
 * recorded (the caller says what the sectors are); -EINTR: stopped. */
static int take(struct image_job *j, uint64_t sector, uint64_t count)
{
    int err = source_read(j, sector, count);
    if (err == 0) {
        put(j, sector, count, j->buffer);
        record(j, sector, count, '+');
    } else if (interrupted(j)) {
        err = -EINTR;                   /* the disk went away: not bad sectors */
    }
    return err;
}

/* One sector that can't be read: zeros in FILE, '-' in the map. */
static void bad(struct image_job *j, uint64_t sector)
{
    put(j, sector, 1, NULL);
    record(j, sector, 1, '-');
}

/* Every so often: the image's data onto the disk, read back what is new,
 * then the sums and the map. */
static void checkpoint(struct image_job *j, bool force)
{
    uint64_t now = timer_uptime_ms();
    if (!force && now - j->last_save < MAP_SAVE_MS)
        return;
    j->last_save = now;
    /* The image's volume: by its folder (FILE itself is never followed). */
    int err = vfs_sync_path(j->parent);
    if (err == 0)
        err = verify_pending(j);
    if (err == 0)
        err = sums_save(j);
    if (err == 0)
        err = map_save(j);
    if (err < 0 && j->fatal == 0)
        j->fatal = err;
}

static void step_done(struct image_job *j)
{
    progress(j, false);
    checkpoint(j, false);
}

/*
 * THE ORDER, GNU ddrescue's (audit 13: what can be read easily is safe
 * before the disk is worn on what can't):
 *
 *   1. Copying: big reads over what was not tried ('?'). A read that
 *      fails marks its block not trimmed ('*') and the copy skips ahead:
 *      BIG more after the first failure in a row, twice as much after
 *      each further one (up to a hundredth of the source), the skipped
 *      part left '?'. A good read starts the skipping afresh.
 *   2. Sweeping: the same over what is still '?', without skipping.
 *   3. Trimming: each '*' block read from both ends inwards, in 4 KiB
 *      pieces (sector by sector inside a piece that fails), up to the
 *      first sector that can't be read from each side - those are bad
 *      ('-'); what is between is not scraped ('/').
 *   4. Scraping: '/' in 4 KiB pieces, sector by sector where one fails.
 *   5. --resume only: each bad sector read once more (retrying).
 * Each read is tried once: a dying disk retries inside itself already,
 * and each retry wears it; --resume is the explicit retry.
 */
static void copy_pass(struct image_job *j, bool skipping)
{
    uint64_t pos = 0, skip = 0, start, count;
    uint64_t skip_max = j->sectors / 100 / BIG * BIG;
    if (skip_max < BIG)
        skip_max = BIG;
    while (!interrupted(j) && map_next_with(j, pos, '?', &start, &count)) {
        uint64_t n = BIG - (j->first_sector + start) % BIG;
        if (n > count)
            n = count;
        int err = take(j, start, n);
        if (err == -EINTR)
            break;
        pos = start + n;
        if (err == 0) {
            skip = 0;
        } else {
            record(j, start, n, '*');
            if (skipping) {
                skip = skip == 0 ? BIG : skip * 2 < skip_max ? skip * 2 : skip_max;
                pos += skip;
            }
        }
        step_done(j);
    }
}

/* Sectors one by one, from `from` up (step +1) or down (-1), `n` of them:
 * the first that can't be read is marked bad and ends it. Returns how
 * many were read before it (n: none failed), or -1 when stopped. */
static int64_t one_by_one(struct image_job *j, uint64_t from, uint64_t n, int step)
{
    for (uint64_t k = 0; k < n; k++) {
        uint64_t s = step > 0 ? from + k : from - k;
        int err = take(j, s, 1);
        if (err == -EINTR)
            return -1;
        if (err != 0) {
            bad(j, s);
            return (int64_t)k;
        }
    }
    return (int64_t)n;
}

/* One '*' block [start, end): trimmed (3. above). */
static void trim(struct image_job *j, uint64_t start, uint64_t end)
{
    uint64_t front = start, back = end;
    bool hit = false;
    while (front < back && !hit && !interrupted(j)) {      /* from the front */
        uint64_t n = PIECE - (j->first_sector + front) % PIECE;
        if (n > back - front)
            n = back - front;
        int err = take(j, front, n);
        if (err == -EINTR)
            return;
        if (err == 0) {
            front += n;
            continue;
        }
        int64_t read = one_by_one(j, front, n, 1);
        if (read < 0)
            return;
        front += (uint64_t)read + ((uint64_t)read < n ? 1 : 0);
        hit = (uint64_t)read < n;
        step_done(j);
    }
    hit = false;
    while (back > front && !hit && !interrupted(j)) {      /* from the back */
        uint64_t n = (j->first_sector + back) % PIECE;
        if (n == 0)
            n = PIECE;
        if (n > back - front)
            n = back - front;
        int err = take(j, back - n, n);
        if (err == -EINTR)
            return;
        if (err == 0) {
            back -= n;
            continue;
        }
        int64_t read = one_by_one(j, back - 1, n, -1);
        if (read < 0)
            return;
        back -= (uint64_t)read + ((uint64_t)read < n ? 1 : 0);
        hit = (uint64_t)read < n;
        step_done(j);
    }
    if (front < back && !interrupted(j))
        record(j, front, back - front, '/');
    step_done(j);
}

/* [start, start+count): 4 KiB pieces, sector by sector in one that fails,
 * each sector that can't be read marked bad (4. and 5. above). */
static void scrape(struct image_job *j, uint64_t start, uint64_t count, bool retrying)
{
    uint64_t end = start + count;
    for (uint64_t pos = start; pos < end && !interrupted(j);) {
        uint64_t n = PIECE - (j->first_sector + pos) % PIECE;
        if (n > end - pos)
            n = end - pos;
        int err = take(j, pos, n);
        if (err == -EINTR)
            return;
        for (uint64_t s = pos; err != 0 && s < pos + n; s++) {
            int one = n > 1 ? take(j, s, 1) : err;
            if (one == -EINTR)
                return;
            if (one != 0)
                bad(j, s);
        }
        if (retrying)
            j->retried += n;
        pos += n;
        step_done(j);
    }
}

/* Every range of `status`, in order, through `work`. */
static void each(struct image_job *j, char status, const char *phase,
                 void (*work)(struct image_job *j, uint64_t start, uint64_t count))
{
    j->phase = phase;
    uint64_t pos = 0, start, count;
    while (!interrupted(j) && map_next_with(j, pos, status, &start, &count)) {
        work(j, start, count);
        pos = start + count;
    }
}

static void trim_range(struct image_job *j, uint64_t start, uint64_t count)
{
    trim(j, start, start + count);
}

static void scrape_range(struct image_job *j, uint64_t start, uint64_t count)
{
    scrape(j, start, count, false);
}

static void retry_range(struct image_job *j, uint64_t start, uint64_t count)
{
    scrape(j, start, count, true);
}

/* The whole order (above): what a run does. */
static void rescue_all(struct image_job *j, bool resume)
{
    j->phase = "copying";
    copy_pass(j, true);
    j->phase = "sweeping";
    copy_pass(j, false);
    each(j, '*', "trimming", trim_range);
    each(j, '/', "scraping", scrape_range);
    if (resume)
        each(j, '-', "retrying", retry_range);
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

/* Does the cache hold data for the source's physical disk, or for a device
 * stacked on it (an encrypted volume), that the disk does not have yet?
 * (Written back, it would be a write to the disk being rescued.) */
static bool source_has_unwritten(struct block_device *src)
{
    struct block_device *disk = block_physical_disk(src);
    if (block_has_unwritten(disk))
        return true;
    struct block_device *all[64];
    size_t n = block_get_all(all, sizeof all / sizeof all[0]);
    bool unwritten = false;
    for (size_t i = 0; i < n && !unwritten; i++)
        unwritten = all[i] != disk && all[i]->parent == NULL &&
                    block_physical_disk(all[i]) == disk && block_has_unwritten(all[i]);
    block_put_all(all, n);
    return unwritten;
}

/* Everything that must be true before a byte is read. Prints why not. */
static bool checks_pass(struct image_job *j, bool resume, uint64_t *existing)
{
    const char *parent = j->parent;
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
    /* The physical disks: an encrypted volume is the disk under it. Judged
     * on the volume of the folder that is open - where every file of the
     * copy is made, never through a link - not on a path looked up again. */
    struct block_device *d = j->dir->fs != NULL ? j->dir->fs->device : NULL;
    if (d != NULL) {
        bool same = block_physical_disk(d) == block_physical_disk(j->src);
        if (same) {
            kprintf("image: %s is on %s, the disk being copied: a disk being rescued is "
                    "never written. Copy onto another disk.\n", j->file,
                    block_physical_disk(j->src)->name);
            goto out;
        }
    }
    if (strncmp(dst.type, "fat", 3) == 0 && bytes >= FAT32_LIMIT) {
        kprintf("image: %s is %s, and %s is FAT, which can't hold a file of 4 GiB or more.\n"
                "Copy onto an exFAT volume instead.\n", j->device, size, parent);
        goto out;
    }
    bool there = vfs_stat_beneath(j->dir, leaf(j, j->file), false, &info) == 0;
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

/* What the map calls copied must be in FILE: past its end is copied
 * again. One walk from FILE's end (each '+' range past it, in order). */
static int cover_check(struct image_job *j, uint64_t size)
{
    uint64_t pos = size / SECTOR_SIZE, start, count;
    while (map_next_with(j, pos, '+', &start, &count)) {
        j->short_sectors += count;
        int err = map_set(j, start, count, '?');
        if (err < 0)
            return err;
        pos = start + count;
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
        uint64_t trim = map_count(j, '*') + map_count(j, '/');
        if (trim > 0) {
            size_text(trim * SECTOR_SIZE, part, sizeof part);
            kprintf(" (%s of it in pieces that failed, to be trimmed or scraped)", part);
        }
    }
    if (j->failed_verify > 0) {
        size_text(j->failed_verify * SECTOR_SIZE, text, sizeof text);
        kprintf(", %s read back differently (not counted as copied)", text);
    }
    kprintf(".\n");
    if (j->gone)
        kprintf("%s is gone (unplugged?). Plug it in again, then 'image --resume %s %s' "
                "continues.\n", j->device, j->device, j->typed);
    else if (j->fatal == -ELOOP)
        kprintf("Writing %s failed: a link has the name of the image, its map or its sums "
                "there (never written through). Remove it, then 'image --resume %s %s'.\n",
                j->file, j->device, j->typed);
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
              ? open_below(j, path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f)
              : -ENAMETOOLONG;
    if (err == 0) {
        long n = vfs_write(f, text, used);
        err = n == (long)used ? vfs_file_sync(f) : n < 0 ? (int)n : -ENOSPC;
        vfs_close(f);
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
    j->phase = "copying";
    j->hold = -1;
    j->file = kmalloc(FILE_PATH_MAX);
    j->map_path = kmalloc(FILE_PATH_MAX);
    j->map_new = kmalloc(FILE_PATH_MAX);
    j->sums_path = kmalloc(FILE_PATH_MAX);
    j->sums_new = kmalloc(FILE_PATH_MAX);
    j->parent = kmalloc(FILE_PATH_MAX);
    j->buffer = kmalloc(BIG * SECTOR_SIZE);
    j->device = device;
    j->typed = typed;
    j->src = block_get(device);
    int err = 0;
    if (j->file == NULL || j->map_path == NULL || j->map_new == NULL || j->buffer == NULL ||
        j->sums_path == NULL || j->sums_new == NULL || j->parent == NULL) {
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
    /* FILE's folder, opened once: every file of the copy is below it. */
    strlcpy(j->parent, j->file, FILE_PATH_MAX);
    char *slash = strrchr(j->parent, '/');
    j->leaf_at = slash != NULL ? (size_t)(slash - j->parent) + 1 : 0;
    if (slash == j->parent)
        slash[1] = '\0';
    else if (slash != NULL)
        *slash = '\0';
    if (slash == NULL || j->file[j->leaf_at] == '\0' ||
        vfs_open(j->parent, FILE_READ | FILE_DIRECTORY, &j->dir) < 0) {
        kprintf("image: %s is not a folder (mount the disk to copy onto first)\n", j->parent);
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
    } else {
        err = map_start(j, '?');
    }
    struct file_info map_info;
    bool map_there = vfs_stat_beneath(j->dir, leaf(j, j->map_path), false, &map_info) == 0;
    if (!resume && (map_there ||
                    vfs_stat_beneath(j->dir, leaf(j, j->sums_path), false, &map_info) == 0)) {
        kprintf("image: %s already exists (an earlier copy?). 'image --resume %s %s' "
                "continues it.\n", map_there ? j->map_path : j->sums_path, device, typed);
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
    char size[24], what[BLOCK_MODEL_MAX];
    size_text(j->sectors * SECTOR_SIZE, size, sizeof size);
    strlcpy(what, j->src->parent ? j->src->partition_type : j->src->model, sizeof what);
    tame(what);                         /* a USB device names its own model */
    kprintf("Copying %s (%s, %s) into %s\n", device, size, what, j->file);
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
    if (source_has_unwritten(j->src))
        kprintf("  The cache holds data for %s that is not on it yet (it is mounted, or was):\n"
                "  the image is the disk as it is, without that data - a disk being rescued\n"
                "  is never written. Unmount it first for an image with it (that writes it).\n",
                device);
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
        size_text(map_unfinished(j) * SECTOR_SIZE, size, sizeof size);
        size_text(map_count(j, '-') * SECTOR_SIZE, bad, sizeof bad);
        kprintf("  Continuing: %s not copied yet, %s unreadable before (tried once more).\n",
                size, bad);
    }
    /* The shutdown waits for this copy to stop (shell/power.h); taken
     * before the output file is made, so a refusal leaves nothing. A read
     * that hangs is left to its reader (reader_stop): the hold is let go
     * at `out` all the same. */
    j->hold = power_hold("image");
    if (j->hold < 0) {
        kprintf("image: %s\n", j->hold == -ESHUTTINGDOWN ? "the computer is shutting down; nothing "
                "was copied" : "too much disk work at once; try again later");
        goto out;
    }
    if ((err = reader_start(j)) < 0) {
        kprintf("image: can't start reading %s: %s\n", device, error_name(err));
        goto out;
    }
    err = open_below(j, j->file,
                     resume ? FILE_WRITE : FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &j->out);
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
    j->unfinished_at_start = map_unfinished(j);
    j->todo = j->unfinished_at_start + (resume ? map_count(j, '-') : 0);
    j->hashing = !resume;
    sha256_init(&j->hash);

    rescue_all(j, resume);
    reader_stop(j);
    vfs_close(j->out);
    j->out = NULL;
    checkpoint(j, true);
    /* All of it there? (A short image is never made whole with zeros.) */
    struct file_info now;
    uint64_t short_before = j->short_sectors;
    if (!j->fatal && vfs_stat_beneath(j->dir, leaf(j, j->file), false, &now) == 0 &&
        now.size < j->sectors * SECTOR_SIZE &&
        cover_check(j, now.size) == 0 && j->short_sectors > short_before) {
        j->last_save = 0;
        checkpoint(j, true);
    }
    progress(j, true);

    /* What happened. */
    uint64_t bad = map_count(j, '-'), left = map_unfinished(j);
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
    reader_stop(j);
    if (j->out != NULL)
        vfs_close(j->out);
    if (j->dir != NULL)
        vfs_close(j->dir);
    power_release(j->hold);
    block_put(j->src);
    map_free(j);
    kfree(j->pending);
    kfree(j->sums);
    kfree(j->buffer);
    kfree(j->file);
    kfree(j->map_path);
    kfree(j->map_new);
    kfree(j->sums_path);
    kfree(j->sums_new);
    kfree(j->parent);
    kfree(j);
}
