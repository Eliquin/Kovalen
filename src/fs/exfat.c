/*
 * exfat.c - reading exFAT volumes (read-only). See exfat.h.
 *
 * exFAT is what USB drives bigger than 32 GB, SD cards and many external
 * hard disks come formatted with. It is FAT's descendant:
 *
 *   - The disk after the FAT is a "heap" of CLUSTERS, numbered from 2.
 *   - The FAT says, for each cluster, which one follows it in a file
 *     (0xFFFFFFFF: the end). But a file stored in one piece can say "no FAT
 *     chain": its clusters are simply consecutive, and the FAT isn't used.
 *   - A directory is a list of 32-byte ENTRIES. A file takes a SET of them:
 *     a "file" entry (attributes, times), a "stream" entry (size, first
 *     cluster) and 1-17 "name" entries (15 UTF-16 characters each). A
 *     checksum over the set catches half-written ones.
 *   - The root directory also holds special entries: the volume label, the
 *     allocation BITMAP (one bit per cluster: used or free) and the UPCASE
 *     table (how to compare names without caring about case).
 *
 * Read-only on purpose: these are disks other systems write.
 */
#include <stdint.h>
#include <stdbool.h>
#include "fs/exfat.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "abi/file.h"
#include "proc/cred.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/unicode.h"
#include "lib/bits.h"
#include "lib/time.h"
#include "lib/klog.h"

#define ENTRY_SIZE      32
#define ENTRY_END       0x00
#define ENTRY_BITMAP    0x81
#define ENTRY_UPCASE    0x82
#define ENTRY_LABEL     0x83
#define ENTRY_FILE      0x85
#define ENTRY_STREAM    0xC0
#define ENTRY_NAME      0xC1
#define ENTRY_IN_USE    0x80

#define ATTR_READ_ONLY  0x01
#define ATTR_HIDDEN     0x02
#define ATTR_SYSTEM     0x04
#define ATTR_DIRECTORY  0x10

#define STREAM_NO_FAT_CHAIN 0x02

#define CLUSTER_END     0xFFFFFFF8u     /* and above: end of chain / bad */
#define NAME_UNITS_MAX  255
#define DIR_SIZE_MAX    (256ull << 20) /* the largest directory the spec allows */

struct volume {
    struct block_device *dev;
    uint32_t cluster_shift;             /* cluster size = 1 << shift bytes */
    uint32_t cluster_size;
    uint64_t fat_sector, heap_sector;
    uint32_t cluster_count;
    uint32_t root_cluster;
    uint64_t root_size;
    uint32_t bitmap_cluster;
    uint64_t bitmap_size;
    uint16_t *upcase;                   /* 65536 entries, or NULL: ASCII only */
    char     label[32];
    uint32_t serial;                /* VolumeSerialNumber (boot + 0x64) */
    int64_t  free_clusters;             /* -1: not counted yet */
    /* One FAT sector and one cluster, cached. */
    uint8_t  fat_buffer[SECTOR_SIZE];
    uint64_t fat_loaded;
    uint8_t *cluster;
    uint64_t cluster_loaded;            /* cluster number, or 0 */
};

/* Where a file's (or directory's) data is. */
struct node {
    bool     dir;
    uint32_t first;                     /* first cluster, 0 = empty */
    bool     contiguous;                /* "no FAT chain" */
    uint64_t size, valid;               /* bytes; beyond `valid` reads zeros */
    struct file_info info;
    /* Where the last cluster lookup ended: sequential reads continue there
     * instead of walking the chain from the start. */
    uint64_t cached_index;
    uint32_t cached_cluster;
};

static uint16_t get16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static struct volume *volume_of(struct filesystem *fs)
{
    return fs->data;
}

/* --------------------------------------------------------- clusters -- */

static bool valid_cluster(const struct volume *v, uint32_t cluster)
{
    return cluster >= 2 && cluster - 2 < v->cluster_count;
}

static uint64_t cluster_sector(const struct volume *v, uint32_t cluster)
{
    return v->heap_sector + ((uint64_t)(cluster - 2) << (v->cluster_shift - 9));
}

/* The FAT entry of `cluster`: the next cluster in its chain. */
static int fat_next(struct volume *v, uint32_t cluster, uint32_t *next)
{
    uint64_t sector = v->fat_sector + cluster / (SECTOR_SIZE / 4);
    if (v->fat_loaded != sector) {
        int err = block_read(v->dev, sector, 1, v->fat_buffer);
        if (err < 0) {
            v->fat_loaded = 0;
            return err;
        }
        v->fat_loaded = sector;
    }
    *next = get32(v->fat_buffer + (cluster % (SECTOR_SIZE / 4)) * 4);
    return 0;
}

/* The disk cluster holding byte `index << cluster_shift` of a node. */
static int node_cluster(struct volume *v, struct node *n, uint64_t index, uint32_t *out)
{
    if (n->first == 0)
        return -EIO;
    if (n->contiguous) {
        uint64_t c = n->first + index;
        if (c > UINT32_MAX || !valid_cluster(v, (uint32_t)c))
            return -EIO;
        *out = (uint32_t)c;
        return 0;
    }
    /* No chain is longer than the volume has clusters. Without this a
     * chain that loops back on itself, under a file claiming a size of
     * exabytes, would be walked ~2^55 times for one read: a hang. */
    if (index >= v->cluster_count)
        return -EIO;
    uint64_t i = 0;
    uint32_t c = n->first;
    if (n->cached_cluster != 0 && n->cached_index <= index) {
        i = n->cached_index;
        c = n->cached_cluster;
    }
    while (i < index) {
        if (!valid_cluster(v, c))
            return -EIO;
        int err = fat_next(v, c, &c);
        if (err < 0)
            return err;
        i++;
    }
    if (!valid_cluster(v, c))
        return -EIO;
    n->cached_index = i;
    n->cached_cluster = c;
    *out = c;
    return 0;
}

/*
 * K20: does the chain under `n` end within the clusters its size needs?
 * 0, or -EIO: a chain that goes on is a loop or damage, and walking it on
 * every read (a file can claim a size of exabytes) would keep the reading
 * thread busy for seconds. Checked once, when a file is opened or a
 * directory is entered; from then on node_read never asks for a cluster
 * past the size, so every walk is bounded by it. A size no chain on this
 * volume could have is damage too. A chain that ends early is not refused
 * here: reading fails where it ends, as before.
 */
static int check_chain_length(struct volume *v, const struct node *n)
{
    if (n->contiguous || n->first == 0)
        return 0;                           /* no chain to follow */
    uint64_t limit = (n->size + v->cluster_size - 1) >> v->cluster_shift;
    if (limit > v->cluster_count)
        return -EIO;
    uint32_t c = n->first;
    for (uint64_t i = 0; valid_cluster(v, c); i++) {
        if (i == limit)
            return -EIO;
        int err = fat_next(v, c, &c);
        if (err < 0)
            return err;
    }
    return 0;
}

static long node_read(struct volume *v, struct node *n, uint64_t offset, void *buffer,
                      size_t size)
{
    if (offset >= n->size)
        return 0;
    if (size > n->size - offset)
        size = (size_t)(n->size - offset);
    uint8_t *out = buffer;
    size_t done = 0;
    while (done < size) {
        uint64_t at = offset + done;
        uint32_t within = (uint32_t)(at & (v->cluster_size - 1));
        size_t n_bytes = v->cluster_size - within;
        if (n_bytes > size - done)
            n_bytes = size - done;
        if (at >= n->valid) {
            memset(out + done, 0, n_bytes);     /* allocated but never written */
            done += n_bytes;
            continue;
        }
        uint32_t cluster;
        int err = node_cluster(v, n, at >> v->cluster_shift, &cluster);
        if (err < 0)
            return err;
        if (within == 0 && n_bytes == v->cluster_size) {
            /* Whole clusters: straight into the caller's buffer, as many
             * consecutive ones as we can. */
            uint32_t count = 1;
            while (count < 32 && done + (uint64_t)(count + 1) * v->cluster_size <= size &&
                   at + (uint64_t)(count + 1) * v->cluster_size <= n->valid) {
                uint32_t next;
                if (node_cluster(v, n, (at >> v->cluster_shift) + count, &next) < 0 ||
                    next != cluster + count)
                    break;
                count++;
            }
            n_bytes = (size_t)count * v->cluster_size;
            err = block_read(v->dev, cluster_sector(v, cluster),
                             n_bytes / SECTOR_SIZE, out + done);
            if (err < 0)
                return err;
        } else {
            if (v->cluster_loaded != cluster) {
                v->cluster_loaded = 0;
                err = block_read(v->dev, cluster_sector(v, cluster),
                                 v->cluster_size / SECTOR_SIZE, v->cluster);
                if (err < 0)
                    return err;
                v->cluster_loaded = cluster;
            }
            memcpy(out + done, v->cluster + within, n_bytes);
        }
        /* The part past the valid length is zeros, whatever the disk says. */
        if (at + n_bytes > n->valid)
            memset(out + done + (n->valid - at), 0, (size_t)(at + n_bytes - n->valid));
        done += n_bytes;
    }
    return (long)size;
}

/* ------------------------------------------------------- directories -- */

static int64_t exfat_time(uint32_t stamp, uint8_t utc_offset)
{
    uint16_t date = (uint16_t)(stamp >> 16), time = (uint16_t)stamp;
    if (date == 0)
        return 0;
    struct date_time dt = {
        .year = 1980 + (date >> 9), .month = (uint8_t)((date >> 5) & 15),
        .day = (uint8_t)(date & 31), .hour = (uint8_t)(time >> 11),
        .minute = (uint8_t)((time >> 5) & 63), .second = (uint8_t)((time & 31) * 2),
    };
    if (!time_is_valid(&dt))
        return 0;
    int64_t t = time_to_unix(&dt);
    /* Like FAT, we show the time as it was written (local time, which is
     * what our clock keeps too); the UTC offset is not applied. */
    (void)utc_offset;
    return t;
}

static uint16_t upcase(const struct volume *v, uint16_t c)
{
    if (v->upcase != NULL)
        return v->upcase[c];
    return c >= 'a' && c <= 'z' ? (uint16_t)(c - 32) : c;
}

static uint16_t set_checksum(const uint8_t *set, size_t entries)
{
    uint16_t sum = 0;
    for (size_t i = 0; i < entries * ENTRY_SIZE; i++) {
        if (i == 2 || i == 3)
            continue;
        sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + set[i]);
    }
    return sum;
}

/* One file found in a directory. */
struct found {
    uint16_t name[NAME_UNITS_MAX];
    size_t   name_units;
    struct node node;
};

/*
 * The next file in a directory, from entry number *cookie on. Returns 1
 * (found; *cookie moves past it), 0 (the end) or an error. Damaged entry
 * sets (bad checksum, missing parts) are skipped, as Windows does.
 */
static int next_file(struct volume *v, struct node *dir, uint64_t *cookie, struct found *out)
{
    uint8_t set[19 * ENTRY_SIZE];
    for (;;) {
        uint64_t at = *cookie * ENTRY_SIZE;
        long got = node_read(v, dir, at, set, ENTRY_SIZE);
        if (got < 0)
            return (int)got;
        if (got < ENTRY_SIZE || set[0] == ENTRY_END)
            return 0;
        (*cookie)++;
        if (set[0] != ENTRY_FILE)
            continue;                           /* deleted, label, bitmap... */
        uint8_t secondary = set[1];
        if (secondary < 2 || secondary > 18)
            continue;
        got = node_read(v, dir, at + ENTRY_SIZE, set + ENTRY_SIZE, secondary * ENTRY_SIZE);
        if (got < 0)
            return (int)got;
        if (got < secondary * ENTRY_SIZE)
            return 0;
        if (set_checksum(set, 1u + secondary) != get16(set + 2) ||
            set[ENTRY_SIZE] != ENTRY_STREAM)
            continue;
        const uint8_t *stream = set + ENTRY_SIZE;
        size_t units = stream[3];
        if (units == 0 || (units + 14) / 15 > secondary - 1u)
            continue;
        for (size_t i = 0; i < units; i++) {
            const uint8_t *name = set + (2 + i / 15) * ENTRY_SIZE;
            if (name[0] != ENTRY_NAME)
                goto skip;
            out->name[i] = get16(name + 2 + (i % 15) * 2);
        }
        out->name_units = units;
        *cookie += secondary;

        uint16_t attributes = get16(set + 4);
        struct node *n = &out->node;
        memset(n, 0, sizeof *n);
        n->dir = (attributes & ATTR_DIRECTORY) != 0;
        n->first = get32(stream + 20);
        n->size = get64(stream + 24);
        n->valid = get64(stream + 8);
        n->contiguous = (stream[1] & STREAM_NO_FAT_CHAIN) != 0;
        if (n->valid > n->size || n->dir)
            n->valid = n->size;
        if (n->first == 0)
            n->size = n->valid = 0;
        /* The exFAT specification limits a directory to 256 MiB. A larger
         * claim is damage (or an attack); scanning it would take a very
         * long time, so we look at the first 256 MiB only. */
        if (n->dir && n->size > DIR_SIZE_MAX)
            n->size = n->valid = DIR_SIZE_MAX;
        n->info = (struct file_info){
            .type = n->dir ? FILE_TYPE_DIR : FILE_TYPE_FILE,
            .attributes = FILE_ATTR_READ_ONLY |
                          (attributes & ATTR_HIDDEN ? FILE_ATTR_HIDDEN : 0) |
                          (attributes & ATTR_SYSTEM ? FILE_ATTR_SYSTEM : 0),
            .size = n->dir ? 0 : n->size,
            .created = exfat_time(get32(set + 8), set[22]),
            .modified = exfat_time(get32(set + 12), set[23]),
            .mode = n->dir ? 0555u : 0444u,
            .uid = UID_ROOT, .gid = GID_ROOT,
        };
        return 1;
    skip:;
    }
}

static void root_node(const struct volume *v, struct node *n)
{
    memset(n, 0, sizeof *n);
    n->dir = true;
    n->first = v->root_cluster;
    n->size = n->valid = v->root_size;
    n->info = (struct file_info){
        .type = FILE_TYPE_DIR, .attributes = FILE_ATTR_READ_ONLY,
        .mode = 0555u, .uid = UID_ROOT, .gid = GID_ROOT,
    };
}

/* Path (relative to the volume, "" = root) -> its node. */
static int walk(struct volume *v, const char *path, struct node *out)
{
    root_node(v, out);
    size_t length = strlen(path), i = 0;
    struct found *f = kmalloc(sizeof *f);
    if (f == NULL)
        return -ENOMEM;
    int err = 0;
    while (err == 0 && i < length) {
        size_t end = i;
        while (end < length && path[end] != '/')
            end++;
        uint16_t wanted[NAME_UNITS_MAX];
        size_t units;
        if (!out->dir) {
            err = -ENOTDIR;
            break;
        }
        err = utf8_to_utf16(path + i, end - i, wanted, NAME_UNITS_MAX, &units);
        if (err < 0) {
            err = -ENOENT;
            break;
        }
        uint64_t cookie = 0;
        while ((err = next_file(v, out, &cookie, f)) == 1) {
            bool same = f->name_units == units;
            for (size_t k = 0; same && k < units; k++)
                same = upcase(v, f->name[k]) == upcase(v, wanted[k]);
            if (same)
                break;
        }
        if (err == 1) {
            *out = f->node;
            /* A directory is checked before it is searched or listed;
             * a file when it is opened (exfat_open). */
            err = out->dir ? check_chain_length(v, out) : 0;
        } else if (err == 0) {
            err = -ENOENT;
        }
        i = end + 1;
    }
    kfree(f);
    return err;
}

/* ------------------------------------------------------- VFS glue -- */

static int exfat_open(struct filesystem *fs, const char *path, unsigned flags,
                      struct vfs_file *file)
{
    if (flags & (FILE_WRITE | FILE_CREATE | FILE_TRUNCATE))
        return -EROFS;
    struct node *n = kmalloc(sizeof *n);
    if (n == NULL)
        return -ENOMEM;
    int err = walk(volume_of(fs), path, n);
    if (err == 0 && !n->dir)
        err = check_chain_length(volume_of(fs), n);
    if (err < 0) {
        kfree(n);
        return err;
    }
    file->node = n;
    file->type = n->dir ? FILE_TYPE_DIR : FILE_TYPE_FILE;
    return 0;
}

static void exfat_close(struct vfs_file *file)
{
    kfree(file->node);
    file->node = NULL;
}

static long exfat_read(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    struct node *n = file->node;
    if (n->dir)
        return -EISDIR;
    return node_read(volume_of(file->fs), n, offset, buffer, size);
}

static long exfat_write(struct vfs_file *file, uint64_t offset, const void *buffer, size_t size)
{
    (void)file; (void)offset; (void)buffer; (void)size;
    return -EROFS;
}

static int exfat_truncate(struct vfs_file *file, uint64_t size)
{
    (void)file; (void)size;
    return -EROFS;
}

static int exfat_readdir(struct vfs_file *file, uint64_t *cookie, struct file_entry *out)
{
    struct node *n = file->node;
    if (!n->dir)
        return -ENOTDIR;
    struct found *f = kmalloc(sizeof *f);
    if (f == NULL)
        return -ENOMEM;
    int err = next_file(volume_of(file->fs), n, cookie, f);
    if (err == 1) {
        memset(out, 0, sizeof *out);
        if (!utf16_to_utf8(f->name, f->name_units, out->name, sizeof out->name))
            strlcpy(out->name, "?", sizeof out->name);
        /* A hostile disk can name a file "..", "a/b" or worse. */
        name_make_safe(out->name);
        const struct file_info *info = &f->node.info;
        out->type = info->type;
        out->attributes = info->attributes;
        out->size = info->size;
        out->modified = info->modified;
        out->mode = info->mode;
        out->uid = info->uid;
        out->gid = info->gid;
    }
    kfree(f);
    return err;
}

static int exfat_fstat(struct vfs_file *file, struct file_info *out)
{
    *out = ((struct node *)file->node)->info;
    return 0;
}

static int exfat_stat(struct filesystem *fs, const char *path, struct file_info *out)
{
    struct node n;
    int err = walk(volume_of(fs), path, &n);
    if (err == 0)
        *out = n.info;
    return err;
}

static int read_only_op(struct filesystem *fs, const char *path)
{
    (void)fs; (void)path;
    return -EROFS;
}

static int exfat_rename(struct filesystem *fs, const char *from, const char *to)
{
    (void)fs; (void)from; (void)to;
    return -EROFS;
}

static int exfat_sync(struct filesystem *fs)
{
    (void)fs;
    return 0;
}

/* Free space: count the used bits of the allocation bitmap, once. */
static void count_free(struct volume *v)
{
    struct node n = {
        .first = v->bitmap_cluster, .size = v->bitmap_size, .valid = v->bitmap_size,
    };
    uint8_t *chunk = kmalloc(65536);
    if (chunk == NULL)
        return;
    uint64_t used = 0, bits = v->cluster_count;
    for (uint64_t offset = 0; offset * 8 < bits; offset += 65536) {
        long got = node_read(v, &n, offset, chunk, 65536);
        if (got <= 0) {
            kfree(chunk);
            return;
        }
        uint64_t chunk_bits = (uint64_t)got * 8;
        if (chunk_bits > bits - offset * 8)
            chunk_bits = bits - offset * 8;
        used += count_ones(chunk, chunk_bits);
    }
    kfree(chunk);
    v->free_clusters = used > bits ? 0 : (int64_t)(bits - used);
}

static int exfat_statfs(struct filesystem *fs, struct fs_info *out)
{
    struct volume *v = volume_of(fs);
    if (v->free_clusters < 0)
        count_free(v);
    memset(out, 0, sizeof *out);
    strlcpy(out->type, "exfat", sizeof out->type);
    strlcpy(out->label, v->label, sizeof out->label);
    out->total_bytes = (uint64_t)v->cluster_count << v->cluster_shift;
    out->free_bytes = v->free_clusters > 0 ? (uint64_t)v->free_clusters << v->cluster_shift : 0;
    out->block_size = v->cluster_size;
    out->read_only = 1;
    return 0;
}

static void volume_free(struct volume *v)
{
    kfree(v->upcase);
    kfree(v->cluster);
    kfree(v);
}

static void exfat_unmount(struct filesystem *fs)
{
    struct volume *v = volume_of(fs);
    block_put_user(v->dev);
    volume_free(v);
    fs->data = NULL;
}

static const struct fs_ops exfat_ops = {
    .open = exfat_open, .close = exfat_close, .read = exfat_read, .write = exfat_write,
    .truncate = exfat_truncate, .readdir = exfat_readdir, .fstat = exfat_fstat,
    .stat = exfat_stat, .mkdir = read_only_op, .unlink = read_only_op, .rmdir = read_only_op,
    .rename = exfat_rename, .sync = exfat_sync, .statfs = exfat_statfs,
    .unmount = exfat_unmount,
};

/* ------------------------------------------------------------ mount -- */

/*
 * The upcase table is stored compressed: a 0xFFFF followed by a count N
 * means "the next N characters are their own upper case".
 */
int exfat_expand_upcase(const uint16_t *in, size_t units, uint16_t *table)
{
    for (uint32_t c = 0; c < 65536; c++)
        table[c] = (uint16_t)c;
    uint32_t c = 0;
    for (size_t i = 0; i < units && c < 65536; i++) {
        if (in[i] == 0xFFFF && i + 1 < units) {
            c += in[++i];
            continue;
        }
        table[c++] = in[i];
    }
    return c >= 128 ? 0 : -EINVAL;              /* at least ASCII must be there */
}

static void load_upcase(struct volume *v, uint32_t cluster, uint64_t size)
{
    if (size < 256 || size > 131072 * 2)
        return;
    struct node n = { .first = cluster, .size = size, .valid = size };
    uint16_t *raw = kmalloc((size_t)size);
    uint16_t *table = kmalloc(65536 * sizeof *table);
    if (raw != NULL && table != NULL && node_read(v, &n, 0, raw, (size_t)size) == (long)size &&
        exfat_expand_upcase(raw, (size_t)size / 2, table) == 0) {
        v->upcase = table;
        table = NULL;
    }
    kfree(raw);
    kfree(table);
}

/* The size of the root directory: its clusters, following the FAT. */
static int measure_root(struct volume *v)
{
    uint32_t c = v->root_cluster;
    uint64_t count = 0;
    while (valid_cluster(v, c)) {
        if (++count > v->cluster_count)
            return -EIO;                        /* a loop */
        /* No bigger than any folder may be (audit 2: a root as big as the
         * stick made the mount read billions of entries). */
        if ((count << v->cluster_shift) > DIR_SIZE_MAX)
            return -EIO;
        int err = fat_next(v, c, &c);
        if (err < 0)
            return err;
    }
    if (count == 0)
        return -EIO;
    v->root_size = count << v->cluster_shift;
    return 0;
}

static int parse_boot_sector(const uint8_t *boot, uint64_t device_sectors, struct volume *v)
{
    if (memcmp(boot + 3, "EXFAT   ", 8) != 0 || boot[510] != 0x55 || boot[511] != 0xAA)
        return -EINVAL;
    for (int i = 11; i < 64; i++)               /* must be zero: not a FAT volume */
        if (boot[i] != 0)
            return -EINVAL;
    uint8_t sector_shift = boot[0x6C], cluster_shift = boot[0x6D];
    if (sector_shift != 9) {
        return -ENOSYS;                        /* 4 KiB-sector disks: not yet */
    }
    if (cluster_shift > 25 - 9)
        return -EINVAL;
    v->cluster_shift = sector_shift + cluster_shift;
    v->cluster_size = 1u << v->cluster_shift;
    uint64_t length = get64(boot + 0x48);
    v->fat_sector = get32(boot + 0x50);
    v->serial = get32(boot + 0x64);
    v->heap_sector = get32(boot + 0x58);
    v->cluster_count = get32(boot + 0x5C);
    v->root_cluster = get32(boot + 0x60);
    if (length > device_sectors || v->fat_sector == 0 || v->heap_sector <= v->fat_sector ||
        v->cluster_count == 0 || v->cluster_count > 0xFFFFFFF5u ||
        v->heap_sector + ((uint64_t)v->cluster_count << cluster_shift) > length ||
        !valid_cluster(v, v->root_cluster))
        return -EINVAL;
    return 0;
}

bool exfat_probe(struct block_device *dev)
{
    uint8_t *boot = kmalloc(SECTOR_SIZE);
    struct volume *v = kzalloc(sizeof *v);
    bool ok = boot != NULL && v != NULL && block_read(dev, 0, 1, boot) == 0 &&
              parse_boot_sector(boot, dev->sectors, v) == 0;
    kfree(boot);
    kfree(v);
    return ok;
}

int exfat_mount(struct block_device *dev, struct filesystem **out)
{
    struct volume *v = kzalloc(sizeof *v);
    uint8_t *boot = kmalloc(SECTOR_SIZE);
    int err = v == NULL || boot == NULL ? -ENOMEM : block_read(dev, 0, 1, boot);
    if (err == 0)
        err = parse_boot_sector(boot, dev->sectors, v);
    kfree(boot);
    if (err < 0) {
        if (err == -ENOSYS)
            klog_warn("%s: exFAT with sectors other than 512 bytes is not supported",
                      dev->name);
        kfree(v);
        return err;
    }
    v->dev = dev;
    v->free_clusters = -1;
    v->cluster = kmalloc(v->cluster_size);
    if (v->cluster == NULL) {
        volume_free(v);
        return -ENOMEM;
    }
    err = measure_root(v);

    /* The root's special entries: label, bitmap, upcase table. */
    struct node root;
    root_node(v, &root);
    uint8_t entry[ENTRY_SIZE];
    for (uint64_t at = 0; err == 0 && at < root.size; at += ENTRY_SIZE) {
        long got = node_read(v, &root, at, entry, ENTRY_SIZE);
        if (got != ENTRY_SIZE) {
            err = got < 0 ? (int)got : -EIO;
            break;
        }
        if (entry[0] == ENTRY_END)
            break;
        if (entry[0] == ENTRY_BITMAP && !(entry[1] & 1)) {      /* the first FAT's */
            v->bitmap_cluster = get32(entry + 20);
            v->bitmap_size = get64(entry + 24);
        } else if (entry[0] == ENTRY_UPCASE && v->upcase == NULL) {
            load_upcase(v, get32(entry + 20), get64(entry + 24));
        } else if (entry[0] == ENTRY_LABEL) {
            size_t units = entry[1] <= 11 ? entry[1] : 11;
            uint16_t name[11];
            for (size_t i = 0; i < units; i++)
                name[i] = get16(entry + 2 + i * 2);
            if (!utf16_to_utf8(name, units, v->label, sizeof v->label))
                v->label[0] = '\0';
        }
    }
    if (err == 0 && (!valid_cluster(v, v->bitmap_cluster) || v->bitmap_size * 8 < v->cluster_count))
        v->free_clusters = 0;                   /* no bitmap: don't guess */
    if (err < 0) {
        volume_free(v);
        return err;
    }
    struct filesystem *fs = kzalloc(sizeof *fs);
    if (fs == NULL) {
        volume_free(v);
        return -ENOMEM;
    }
    vfs_filesystem_init(fs, &exfat_ops, "exfat", v);
    fs->device = dev;
    fs->volume_serial = v->serial;
    fs->read_only = true;
    /* Mounted means "in use", as for FAT: while it is, the device can't
     * be unregistered, repartitioned or formatted - a rescan of the disk
     * would otherwise free the partition device under this volume. */
    block_get_user(dev);
    *out = fs;
    return 0;
}
