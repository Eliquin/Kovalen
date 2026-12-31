/*
 * exfat.c - exFAT volumes: reading them, and writing them where writing
 * is allowed. See exfat.h.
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
 *   - Sizes are 64-bit: a file can be far bigger than FAT32's 4 GiB - which
 *     is why cameras and Windows put films on exFAT.
 *
 * WRITING
 * A volume is written only where a FAT32 volume would be: on a device that
 * is not read-only (dev->read_only: USB disks need "usbdisk=rw", NVMe SSDs
 * "nvme=rw"; the block layer refuses writes to the others as well). On top
 * of that, a volume we don't understand completely stays read-only, with a
 * line in the kernel log saying why: TexFAT (two FATs), a version other
 * than 1.0, volume flags we don't know, a boot region whose checksum is
 * wrong, a missing or damaged bitmap or upcase table, a volume that was
 * not unmounted cleanly (check it on Windows or with fsck.exfat first), or
 * a root directory with entries we don't know. Nothing is written while
 * mounting: the first change marks the volume.
 *
 * What changes on the disk, and in which order (each step goes through
 * the block cache; the order is what a crash between two of them leaves):
 *   1. VolumeDirty is set in the boot sector and synced to the disk before
 *      anything else is written, as Windows does. A sync (vfs_sync_all,
 *      unmount) writes everything, then clears the flag and syncs again;
 *      the next change sets it again. A volume found dirty was cut off in
 *      the middle of a change: Windows and fsck.exfat check it.
 *   2. Growing: clusters are marked in the bitmap, then linked in the FAT
 *      (new links before the one that attaches them), then data is
 *      written, and only then the size in the directory entry. A crash
 *      leaves clusters marked used that no file owns ("lost": what a check
 *      gives back) - never a file whose size covers what was not written.
 *      The block cache writes back in its own order (sorted by sector),
 *      so "only then" takes a barrier: until the data is on the disk the
 *      entry set in the cache keeps the file's old sizes, first cluster
 *      and NoFatChain flag (node_store); the new ones are written after a
 *      sync of the data, at fsync, sync, unmount or the file's last close
 *      (nodes_settle). Before G5 the entry could reach the disk first, and
 *      a power cut left a file ending in whatever its new clusters held
 *      before (found by fs/powercut_test.c).
 *   3. Shrinking and deleting: the directory entry first, then the FAT and
 *      the bitmap. A crash leaves lost clusters again, never a file that
 *      points at clusters marked free.
 *   4. Creating: the clusters of a new folder are zeroed before its entry
 *      set is written; a set is written whole, with its checksum.
 *
 * NoFatChain: a file is given one run of clusters when there is one, and
 * then needs no FAT entries at all. When it grows and the clusters after
 * it are taken, it becomes a chain: the FAT entries of the run it had are
 * written (each to the next), the new clusters linked after them, and
 * the flag cleared in the stream entry with the new size. Until that entry
 * is written, the old entry still describes the run exactly - its
 * clusters didn't move.
 *
 * ValidDataLength: bytes past it read as zeros whatever the disk holds. A
 * file made longer without writing (truncate) keeps it, so making a 10 GB
 * file takes a few bitmap sectors, not 10 GB of zeros; a write past it
 * fills the gap with zeros first. DataLength and ValidDataLength are
 * 64-bit throughout.
 *
 * WHAT IS TRUSTED (G5)
 * A file's clusters are what its stream entry says: its run (NoFatChain)
 * or its FAT chain, walked no further than its size needs (a chain that
 * goes on is refused at open: check_chain_length). Which clusters are
 * free is what the allocation bitmap says - new space is taken from it
 * alone, as Windows does; the FAT can't say (a free cluster's FAT entry
 * may hold anything, and a NoFatChain file's clusters have none). The two
 * are not compared at mount: that is a walk of the whole volume. A volume
 * marked clean is trusted to agree; one left dirty (a change cut off) is
 * mounted read-only until checked. exfat_fsck finds a bitmap that
 * disagrees (used_but_free: a file's cluster marked free, which a new
 * file could be given; lost_clusters: marked used, owned by nothing) and
 * exfat_fsck_device's repair makes the bitmap agree with the files.
 *
 * NAMES are compared as a listing shows them (listed_form): a name a
 * listing shows can always be opened, renamed and deleted by that name,
 * whatever UTF-16 the disk holds.
 *
 * OPEN FILES
 * Like FAT, every open of one file shares one node (the page cache and the
 * "running program" table key files by it), found by where its entry set
 * is: the directory's first cluster and the entry's number. An entry set
 * never moves while its file is open: open files can't be renamed or
 * deleted (-EBUSY), and directories only grow.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include "fs/exfat.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "abi/file.h"
#include "proc/cred.h"
#include "proc/accounts.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/unicode.h"
#include "lib/bits.h"
#include "lib/time.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "lib/list.h"
#include "lib/panic.h"

#define ENTRY_SIZE      32
#define ENTRY_END       0x00
#define ENTRY_BITMAP    0x81
#define ENTRY_UPCASE    0x82
#define ENTRY_LABEL     0x83
#define ENTRY_FILE      0x85
#define ENTRY_GUID      0xA0
#define ENTRY_STREAM    0xC0
#define ENTRY_NAME      0xC1
#define ENTRY_IN_USE    0x80
#define ENTRY_BENIGN    0x20            /* in the type: may be ignored */
#define ENTRY_SECONDARY 0x40            /* in the type: part of a set   */

#define ATTR_READ_ONLY  0x01
#define ATTR_HIDDEN     0x02
#define ATTR_SYSTEM     0x04
#define ATTR_DIRECTORY  0x10
#define ATTR_ARCHIVE    0x20

#define STREAM_ALLOCATION_POSSIBLE 0x01
#define STREAM_NO_FAT_CHAIN 0x02

/* The boot sector's VolumeFlags (offset 0x6A) and PercentInUse (0x70):
 * the only fields that change after formatting, and left out of the boot
 * region's checksum for that reason. */
#define BOOT_FLAGS          0x6A
#define BOOT_PERCENT        0x70
#define FLAG_ACTIVE_FAT     0x0001      /* the second FAT (TexFAT)        */
#define FLAG_DIRTY          0x0002      /* a change is in progress        */
#define FLAG_MEDIA_FAILURE  0x0004      /* the disk reported errors       */
#define FLAG_CLEAR_TO_ZERO  0x0008
#define FLAGS_KNOWN         0x000F
#define BOOT_REGION_SECTORS 12          /* 0-10 checksummed, 11 the sum  */

#define CLUSTER_END     0xFFFFFFF8u     /* and above: end of chain / bad */
#define FAT_END         0xFFFFFFFFu     /* what we write at a chain's end */
#define NAME_UNITS_MAX  255
#define NAME_ENTRY_UNITS 15
#define SET_MAX         19              /* file + stream + 17 names       */
#define DIR_SIZE_MAX    (256ull << 20) /* the largest directory the spec allows */
#define EXFAT_EPOCH     315532800       /* 1980-01-01 00:00:00            */
#define EXFAT_MODE      0755u           /* as FAT: the logged-in person's */

/* The host fuzzer (tools/fuzz/storage) changes images at random: hardly
 * any would keep a right boot or upcase checksum, and the writing code -
 * which must survive a lying volume too - would never be reached. There,
 * and only there, a wrong checksum doesn't keep a volume read-only. */
#ifdef KOVALEN_HOST_FUZZ
#define CHECKSUMS_REQUIRED false
#else
#define CHECKSUMS_REQUIRED true
#endif

/* Where a file's (or directory's) clusters are. */
struct extent {
    uint32_t first;                     /* first cluster, 0 = none          */
    bool     contiguous;                /* "no FAT chain"                   */
    /* Where the last cluster lookup ended: sequential access continues
     * there instead of walking the chain from the start. */
    uint64_t cached_index;
    uint32_t cached_cluster;
};

/* A file or directory: its entry set and its data. */
struct node {
    struct list_node link;              /* in volume->nodes while shared    */
    uint32_t refs;
    bool     is_root;
    bool     dir;
    bool     damaged;                   /* a directory claiming > 256 MiB   */
    /* Where its entry set is: entry number `index` of the directory whose
     * clusters `parent` describes. (Not for the root, which has none.) */
    struct extent parent;
    uint64_t index;
    uint8_t  entries;                   /* in the set: 1 + secondary count  */
    uint8_t  set[SET_MAX * ENTRY_SIZE];
    struct extent data;
    uint64_t size, valid;               /* bytes; beyond `valid` reads zeros */
    uint64_t clusters;                  /* clusters it has                  */
    /* What its stream entry says in the block cache (and so, soon, on the
     * disk): a file's entry takes a grown ValidDataLength only once the
     * data under it is on the disk (node_store, nodes_settle). Until then
     * these are the entry's old sizes, first cluster and NoFatChain. */
    uint64_t disk_size, disk_valid;
    uint32_t disk_first;
    bool     disk_contiguous;
    /* No file has it open, but its grown size could not be written yet
     * (the disk refused the sync at its last close): kept, refs 0, until
     * a sync can write it (after `disk retry`) or the unmount. */
    bool     kept;
};

struct volume {
    struct block_device *dev;
    uint32_t cluster_shift;             /* cluster size = 1 << shift bytes */
    uint32_t cluster_size;
    uint64_t fat_sector, heap_sector;
    uint32_t fat_length;                /* sectors                          */
    uint32_t cluster_count;
    uint32_t root_cluster;
    uint64_t root_size;
    uint32_t bitmap_cluster;
    uint64_t bitmap_size;
    struct extent bitmap;
    uint32_t upcase_cluster;
    uint64_t upcase_size;
    uint16_t *upcase;                   /* 65536 entries, or NULL: ASCII only */
    char     label[32];
    uint32_t serial;                /* VolumeSerialNumber (boot + 0x64) */
    int64_t  free_clusters;             /* -1: not counted yet */
    bool     read_only;
    bool     dirty;                     /* we set VolumeDirty on the disk   */
    bool     write_failed;              /* a write failed: dirty stays set  */
    uint32_t next_free;                 /* where to look for free clusters  */
    struct list_node nodes;             /* open files and directories       */
    /* One FAT sector, one bitmap sector and one cluster, cached. */
    uint8_t  fat_buffer[SECTOR_SIZE];
    uint64_t fat_loaded;
    uint8_t  bitmap_buffer[SECTOR_SIZE];
    uint64_t bitmap_loaded;
    uint8_t  sector[SECTOR_SIZE];       /* for read-modify-write            */
    uint8_t *cluster;
    uint64_t cluster_loaded;            /* cluster number, or 0 */
    /* A repair asked to stop (exfat_fsck_device_ex; NULL: never). */
    bool   (*fsck_stop)(void *context);
    void    *fsck_stop_context;
};

/* Zeros to write from (never changed). */
static const uint8_t zeros[4096];

static uint16_t get16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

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

static uint64_t clusters_for(const struct volume *v, uint64_t bytes)
{
    return (bytes >> v->cluster_shift) + ((bytes & (v->cluster_size - 1)) != 0);
}

/* The largest file the volume could hold: every cluster. */
static uint64_t max_file_size(const struct volume *v)
{
    return (uint64_t)v->cluster_count << v->cluster_shift;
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

/* The disk cluster holding byte `index << cluster_shift` of an extent. */
static int extent_cluster(struct volume *v, struct extent *e, uint64_t index, uint32_t *out)
{
    if (e->first == 0)
        return -EIO;
    if (e->contiguous) {
        uint64_t c = e->first + index;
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
    uint32_t c = e->first;
    if (e->cached_cluster != 0 && e->cached_index <= index) {
        i = e->cached_index;
        c = e->cached_cluster;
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
    e->cached_index = i;
    e->cached_cluster = c;
    *out = c;
    return 0;
}

static void extent_forget(struct extent *e)
{
    e->cached_index = 0;
    e->cached_cluster = 0;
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
    if (n->data.contiguous || n->data.first == 0)
        return 0;                           /* no chain to follow */
    uint64_t limit = clusters_for(v, n->size);
    if (limit > v->cluster_count)
        return -EIO;
    uint32_t c = n->data.first;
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
        int err = extent_cluster(v, &n->data, at >> v->cluster_shift, &cluster);
        if (err < 0)
            return err;
        if (within == 0 && n_bytes == v->cluster_size) {
            /* Whole clusters: straight into the caller's buffer, as many
             * consecutive ones as we can. */
            uint32_t count = 1;
            while (count < 32 && done + (uint64_t)(count + 1) * v->cluster_size <= size &&
                   at + (uint64_t)(count + 1) * v->cluster_size <= n->valid) {
                uint32_t next;
                if (extent_cluster(v, &n->data, (at >> v->cluster_shift) + count, &next) < 0 ||
                    next != cluster + count)
                    break;
                count++;
            }
            n_bytes = (size_t)count * v->cluster_size;
            err = block_read_file_data(v->dev, cluster_sector(v, cluster),
                                       n_bytes / SECTOR_SIZE, out + done);
            if (err < 0)
                return err;
        } else {
            /* FILE_FROM_MEDIA (K4): the disk's copy, read into the buffer
             * but never kept as the loaded cluster - later reads and
             * writes must not trust bytes read around the cache. */
            bool media = block_reading_from_media();
            if (media || v->cluster_loaded != cluster) {
                v->cluster_loaded = 0;
                err = block_read_file_data(v->dev, cluster_sector(v, cluster),
                                           v->cluster_size / SECTOR_SIZE, v->cluster);
                if (err < 0)
                    return err;
                if (!media)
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

/* ------------------------------------------------------------ writing -- */

/*
 * Every write to the disk goes through here: it drops what the volume
 * keeps cached of those sectors (a FAT sector, a bitmap sector, a
 * cluster), so the next read sees what was written. A read-only volume
 * never gets here; if it did, -EROFS.
 */
static int disk_write(struct volume *v, uint64_t sector, uint64_t count, const void *buffer)
{
    if (v->read_only)
        return -EROFS;
    if (v->fat_loaded >= sector && v->fat_loaded < sector + count)
        v->fat_loaded = 0;
    if (v->bitmap_loaded >= sector && v->bitmap_loaded < sector + count)
        v->bitmap_loaded = 0;
    if (v->cluster_loaded != 0) {
        uint64_t start = cluster_sector(v, (uint32_t)v->cluster_loaded);
        if (start < sector + count && sector < start + v->cluster_size / SECTOR_SIZE)
            v->cluster_loaded = 0;
    }
    int err = block_write(v->dev, sector, count, buffer);
    if (err < 0)
        v->write_failed = true;
    return err;
}

static int write_zeros(struct volume *v, uint64_t sector, uint64_t count)
{
    while (count > 0) {
        uint64_t piece = count < sizeof zeros / SECTOR_SIZE ? count : sizeof zeros / SECTOR_SIZE;
        int err = disk_write(v, sector, piece, zeros);
        if (err < 0)
            return err;
        sector += piece;
        count -= piece;
    }
    return 0;
}

static int fat_set(struct volume *v, uint32_t cluster, uint32_t value)
{
    uint64_t sector = v->fat_sector + cluster / (SECTOR_SIZE / 4);
    if (v->fat_loaded != sector) {
        int err = block_read(v->dev, sector, 1, v->fat_buffer);
        if (err < 0) {
            v->fat_loaded = 0;
            return err;
        }
    }
    put32(v->fat_buffer + (cluster % (SECTOR_SIZE / 4)) * 4, value);
    int err = disk_write(v, sector, 1, v->fat_buffer);
    v->fat_loaded = err == 0 ? sector : 0;
    return err;
}

/* Link clusters start .. start+count-1 into a chain that ends there. */
static int fat_link_run(struct volume *v, uint32_t start, uint64_t count)
{
    for (uint64_t i = 0; i < count; i++) {
        int err = fat_set(v, (uint32_t)(start + i),
                          i + 1 < count ? (uint32_t)(start + i + 1) : FAT_END);
        if (err < 0)
            return err;
    }
    return 0;
}

/* The bitmap sector holding cluster `cluster`'s bit, loaded into
 * v->bitmap_buffer; *byte is the bit's byte in it. */
static int bitmap_load(struct volume *v, uint32_t cluster, uint64_t *sector, uint32_t *byte)
{
    uint64_t offset = (uint64_t)(cluster - 2) / 8;
    uint32_t c;
    int err = extent_cluster(v, &v->bitmap, offset >> v->cluster_shift, &c);
    if (err < 0)
        return err;
    *sector = cluster_sector(v, c) + ((offset & (v->cluster_size - 1)) >> 9);
    *byte = (uint32_t)(offset & (SECTOR_SIZE - 1));
    if (v->bitmap_loaded != *sector) {
        err = block_read(v->dev, *sector, 1, v->bitmap_buffer);
        if (err < 0) {
            v->bitmap_loaded = 0;
            return err;
        }
        v->bitmap_loaded = *sector;
    }
    return 0;
}

/* Mark clusters start .. start+count-1 used or free in the bitmap. */
static int bitmap_mark(struct volume *v, uint32_t start, uint64_t count, bool used)
{
    uint64_t c = start, end = (uint64_t)start + count;
    if (!valid_cluster(v, start) || end - 2 > v->cluster_count)
        return -EIO;                        /* a damaged entry's clusters */
    while (c < end) {
        uint64_t sector;
        uint32_t byte;
        int err = bitmap_load(v, (uint32_t)c, &sector, &byte);
        if (err < 0)
            return err;
        int64_t changed = 0;
        /* Every cluster whose bit is in this sector. */
        uint64_t last = c + (uint64_t)(SECTOR_SIZE - byte) * 8 - (c - 2) % 8;
        for (; c < end && c < last; c++) {
            uint8_t *b = v->bitmap_buffer + ((c - 2) / 8) % SECTOR_SIZE;
            uint8_t bit = (uint8_t)(1u << ((c - 2) % 8));
            if (((*b & bit) != 0) != used) {
                *b ^= bit;
                changed++;
            }
        }
        if (changed == 0)
            continue;
        err = disk_write(v, sector, 1, v->bitmap_buffer);
        v->bitmap_loaded = err == 0 ? sector : 0;
        if (err < 0)
            return err;
        if (v->free_clusters >= 0)
            v->free_clusters += used ? -changed : changed;
    }
    return 0;
}

static int bitmap_is_free(struct volume *v, uint32_t cluster, bool *is_free, uint8_t *whole)
{
    uint64_t sector;
    uint32_t byte;
    int err = bitmap_load(v, cluster, &sector, &byte);
    if (err < 0)
        return err;
    *whole = v->bitmap_buffer[byte];
    *is_free = !(*whole & (1u << ((cluster - 2) % 8)));
    return 0;
}

static void count_free(struct volume *v);

/*
 * Take free clusters: the first free one at or after `from` (going round
 * to cluster 2 once, unless `exact`: then only `from` itself will do),
 * and the free ones right after it, up to `want`. They are marked used.
 * *got is how many (0 with `exact` if `from` is taken); -ENOSPC when
 * nothing is free.
 */
static int alloc_run(struct volume *v, uint32_t from, uint64_t want, bool exact,
                     uint32_t *start, uint32_t *got)
{
    *got = 0;
    if (v->free_clusters < 0)
        count_free(v);
    if (v->free_clusters == 0)
        return exact ? 0 : -ENOSPC;
    uint64_t end = (uint64_t)v->cluster_count + 2;
    if (!valid_cluster(v, from)) {
        if (exact)
            return 0;
        from = 2;
    }
    uint64_t c = from;
    bool wrapped = false, found = false;
    while (!found) {
        if (c >= end) {
            if (exact || wrapped)
                break;
            c = 2;
            wrapped = true;
        }
        if (wrapped && c >= from)
            break;
        bool is_free;
        uint8_t whole;
        int err = bitmap_is_free(v, (uint32_t)c, &is_free, &whole);
        if (err < 0)
            return err;
        if (is_free)
            found = true;
        else if (exact)
            return 0;
        else if ((c - 2) % 8 == 0 && whole == 0xFF)
            c += 8;                             /* eight used ones at a time */
        else
            c++;
    }
    if (!found)
        return exact ? 0 : -ENOSPC;
    uint64_t n = 1;
    while (n < want && c + n < end && n < UINT32_MAX) {
        bool is_free;
        uint8_t whole;
        int err = bitmap_is_free(v, (uint32_t)(c + n), &is_free, &whole);
        if (err < 0)
            return err;
        if (!is_free)
            break;
        n++;
    }
    int err = bitmap_mark(v, (uint32_t)c, n, true);
    if (err < 0)
        return err;
    v->next_free = c + n < end ? (uint32_t)(c + n) : 2;
    *start = (uint32_t)c;
    *got = (uint32_t)n;
    return 0;
}

/* Zero whole clusters (a new directory's). */
static int zero_clusters(struct volume *v, uint32_t start, uint64_t count)
{
    return write_zeros(v, cluster_sector(v, start), count << (v->cluster_shift - 9));
}

/* The last cluster of `n` (which has at least one). */
static int node_last(struct volume *v, struct node *n, uint32_t *last)
{
    return extent_cluster(v, &n->data, n->clusters - 1, last);
}

/*
 * Give `n` at least `want` clusters (`zero`: zeroed before they become
 * part of it - for directories). A file without clusters gets one run if
 * there is one: no FAT chain. A run grows in place while the clusters
 * after it are free; otherwise it is turned into a chain first (see the
 * top of the file). -ENOSPC when the volume is full: then `n` has what it
 * could get (the caller gives back what it doesn't use).
 */
static int node_grow(struct volume *v, struct node *n, uint64_t want, bool zero)
{
    if (want > v->cluster_count)
        return -ENOSPC;
    while (n->clusters < want) {
        uint64_t need = want - n->clusters;
        uint32_t start = 0, got = 0, last = 0;
        int err;
        if (n->clusters == 0) {
            err = alloc_run(v, v->next_free, need, false, &start, &got);
            if (err == 0 && zero)
                err = zero_clusters(v, start, got);
            if (err < 0) {
                if (got > 0)
                    bitmap_mark(v, start, got, false);
                return err;
            }
            n->data = (struct extent){ .first = start, .contiguous = true };
            n->clusters = got;
            continue;
        }
        err = node_last(v, n, &last);
        if (err < 0)
            return err;
        if (valid_cluster(v, last + 1))
            err = alloc_run(v, last + 1, need, true, &start, &got);
        if (err == 0 && got == 0)
            err = alloc_run(v, v->next_free, need, false, &start, &got);
        if (err == 0 && zero)
            err = zero_clusters(v, start, got);
        if (err < 0) {
            if (got > 0)
                bitmap_mark(v, start, got, false);
            return err;
        }
        if (n->data.contiguous && start == last + 1) {
            n->clusters += got;                 /* still one run */
            continue;
        }
        if (n->data.contiguous) {
            /* The run becomes a chain: its clusters linked in the FAT. */
            err = fat_link_run(v, n->data.first, n->clusters);
            if (err < 0) {
                bitmap_mark(v, start, got, false);
                return err;
            }
            n->data.contiguous = false;
            extent_forget(&n->data);
        }
        err = fat_link_run(v, start, got);
        if (err == 0)
            err = fat_set(v, last, start);
        if (err < 0) {
            fat_set(v, last, FAT_END);
            bitmap_mark(v, start, got, false);
            return err;
        }
        n->clusters += got;
    }
    return 0;
}

/*
 * Give back the clusters of an extent past the first `keep` of its
 * `clusters`. For a chain, the cluster before them becomes its end. The
 * caller has already written the entry that no longer counts them.
 */
static int extent_release(struct volume *v, struct extent *e, uint64_t clusters, uint64_t keep)
{
    if (keep >= clusters || e->first == 0)
        return 0;
    if (e->contiguous)
        return bitmap_mark(v, (uint32_t)(e->first + keep), clusters - keep, false);
    uint32_t c = e->first;
    int err = 0;
    if (keep > 0) {
        uint32_t last;
        err = extent_cluster(v, e, keep - 1, &last);
        if (err == 0)
            err = fat_next(v, last, &c);
        if (err == 0)
            err = fat_set(v, last, FAT_END);
        if (err < 0)
            return err;
    }
    extent_forget(e);
    /* At most the clusters it had, and never more than the volume has: a
     * damaged chain (a loop under a size of exabytes) can't keep us
     * walking. Consecutive clusters are freed together. */
    uint32_t run_start = 0;
    uint64_t run = 0;
    if (clusters - keep > v->cluster_count)
        clusters = keep + v->cluster_count;
    for (uint64_t i = keep; i < clusters && valid_cluster(v, c); i++) {
        uint32_t next;
        err = fat_next(v, c, &next);
        if (err < 0)
            break;
        if (run > 0 && c == run_start + run) {
            run++;
        } else {
            if (run > 0 && (err = bitmap_mark(v, run_start, run, false)) < 0)
                return err;
            run_start = c;
            run = 1;
        }
        c = next;
    }
    if (run > 0) {
        int err2 = bitmap_mark(v, run_start, run, false);
        if (err == 0)
            err = err2;
    }
    return err;
}

/* Shrink `n` back to `keep` clusters (clusters it took but doesn't use:
 * no entry on the disk counts them yet). */
static void node_trim(struct volume *v, struct node *n, uint64_t keep)
{
    if (n->clusters <= keep)
        return;
    extent_release(v, &n->data, n->clusters, keep);
    n->clusters = keep;
    if (keep == 0)
        n->data = (struct extent){ 0 };
}

/*
 * Write `length` bytes (`buffer` NULL: zeros) at byte `offset` of an
 * extent, whose clusters must be there. Whole sectors go straight from
 * the buffer, across clusters that lie one after another; the rest is
 * read, changed and written back.
 */
static int extent_write(struct volume *v, struct extent *e, uint64_t offset,
                        const void *buffer, uint64_t length)
{
    const uint8_t *p = buffer;
    while (length > 0) {
        uint32_t cluster;
        int err = extent_cluster(v, e, offset >> v->cluster_shift, &cluster);
        if (err < 0)
            return err;
        uint32_t within = (uint32_t)(offset & (v->cluster_size - 1));
        uint64_t sector = cluster_sector(v, cluster) + within / SECTOR_SIZE;
        uint32_t inside = within % SECTOR_SIZE;
        uint64_t chunk;
        if (inside != 0 || length < SECTOR_SIZE) {
            chunk = SECTOR_SIZE - inside < length ? SECTOR_SIZE - inside : length;
            err = block_read(v->dev, sector, 1, v->sector);
            if (err == 0) {
                if (p != NULL)
                    memcpy(v->sector + inside, p, (size_t)chunk);
                else
                    memset(v->sector + inside, 0, (size_t)chunk);
                err = disk_write(v, sector, 1, v->sector);
            }
        } else {
            uint64_t room = v->cluster_size - within;
            while (room < length && room < (2u << 20)) {
                uint32_t next;
                if (extent_cluster(v, e, (offset + room) >> v->cluster_shift, &next) < 0 ||
                    next != cluster + ((within + room) >> v->cluster_shift))
                    break;
                room += v->cluster_size;
            }
            chunk = (room < length ? room : length) & ~(uint64_t)(SECTOR_SIZE - 1);
            if (p != NULL)
                err = disk_write(v, sector, chunk / SECTOR_SIZE, p);
            else
                err = write_zeros(v, sector, chunk / SECTOR_SIZE);
        }
        if (err < 0)
            return err;
        if (p != NULL)
            p += chunk;
        offset += chunk;
        length -= chunk;
    }
    return 0;
}

/* --------------------------------------------------- the dirty flag -- */

/*
 * VolumeFlags.VolumeDirty in the boot sector (not in its backup: the
 * spec keeps that one as formatted). Setting it is synced at once, so it
 * is on the disk before any change is; clearing it waits until everything
 * else is (block_sync), and is synced too. PercentInUse is brought up to
 * date when the flag is cleared (0xFF: not known).
 */
static int set_volume_dirty(struct volume *v, bool dirty)
{
    int err = dirty ? 0 : block_sync(v->dev);
    if (err == 0)
        err = block_read(v->dev, 0, 1, v->sector);
    if (err < 0)
        return err;
    uint16_t flags = get16(v->sector + BOOT_FLAGS);
    put16(v->sector + BOOT_FLAGS, dirty ? flags | FLAG_DIRTY : flags & ~FLAG_DIRTY);
    if (!dirty) {
        uint8_t percent = 0xFF;
        if (v->free_clusters >= 0 && (uint64_t)v->free_clusters <= v->cluster_count)
            percent = (uint8_t)(((uint64_t)(v->cluster_count - v->free_clusters) * 100) /
                                v->cluster_count);
        v->sector[BOOT_PERCENT] = percent;
    }
    err = disk_write(v, 0, 1, v->sector);
    if (err == 0)
        err = block_sync(v->dev);
    return err;
}

/* Before any change: the volume must say "dirty" on the disk first. */
static int begin_change(struct volume *v)
{
    if (v->read_only)
        return -EROFS;
    if (v->dirty)
        return 0;
    int err = set_volume_dirty(v, true);
    if (err < 0) {
        klog_warn("exfat: %s: can't mark the volume in use (%s); nothing was changed",
                  v->dev->name, error_name(err));
        return err;
    }
    v->dirty = true;
    return 0;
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

/* Now, as an exFAT timestamp and its 10 ms increment (0-199). Local
 * time, with "UTC offset not known" (0) next to it, as FAT has. */
static void exfat_now(uint32_t *stamp, uint8_t *increment)
{
    int64_t now;
    if (!time_now(&now) || now < EXFAT_EPOCH)
        now = EXFAT_EPOCH;
    struct date_time dt;
    time_from_unix(now, &dt);
    if (dt.year > 2107) {                   /* the timestamps end in 2107 */
        dt.year = 2107; dt.month = 12; dt.day = 31;
        dt.hour = 23; dt.minute = 59; dt.second = 58;
    }
    *stamp = ((uint32_t)(dt.year - 1980) << 25) | ((uint32_t)dt.month << 21) |
             ((uint32_t)dt.day << 16) | ((uint32_t)dt.hour << 11) |
             ((uint32_t)dt.minute << 5) | (dt.second / 2u);
    *increment = (uint8_t)((dt.second % 2) * 100);
}

/* `seconds` + `ns` as an exFAT timestamp and its 10 ms increment (the
 * odd second and the hundredths, 0-199): false before 1980 or after 2107. */
static bool exfat_stamp(int64_t seconds, uint32_t ns, uint32_t *stamp, uint8_t *increment)
{
    if (seconds < EXFAT_EPOCH)
        return false;
    struct date_time dt;
    time_from_unix(seconds, &dt);
    if (dt.year > 2107)
        return false;
    *stamp = ((uint32_t)(dt.year - 1980) << 25) | ((uint32_t)dt.month << 21) |
             ((uint32_t)dt.day << 16) | ((uint32_t)dt.hour << 11) |
             ((uint32_t)dt.minute << 5) | (dt.second / 2u);
    *increment = (uint8_t)((dt.second % 2) * 100 + ns / 10000000u);
    return true;
}

/* A timestamp with its 10 ms increment (none: 0xFF) as seconds and ns. */
static void exfat_time_ns(uint32_t stamp, uint8_t increment, uint8_t utc_offset,
                          int64_t *seconds, uint32_t *ns)
{
    *seconds = exfat_time(stamp, utc_offset);
    *ns = 0;
    if (*seconds != 0 && increment < 200) {
        *seconds += increment / 100;
        *ns = (uint32_t)(increment % 100) * 10000000u;
    }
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

/* The stream entry's NameHash: over the up-cased name, low byte first. */
static uint16_t name_hash(const struct volume *v, const uint16_t *name, size_t units)
{
    uint16_t hash = 0;
    for (size_t i = 0; i < units; i++) {
        uint16_t c = upcase(v, name[i]);
        hash = (uint16_t)(((hash & 1) ? 0x8000 : 0) + (hash >> 1) + (c & 0xFF));
        hash = (uint16_t)(((hash & 1) ? 0x8000 : 0) + (hash >> 1) + (c >> 8));
    }
    return hash;
}

/* The secondary entries a set has besides the stream and its names
 * (vendor extensions): we keep them, but won't move or delete such a
 * set - one of them may own clusters we don't know about. */
static bool set_has_extras(const struct node *n)
{
    size_t units = n->set[ENTRY_SIZE + 3];
    return n->entries != 2 + (units + NAME_ENTRY_UNITS - 1) / NAME_ENTRY_UNITS;
}

static uint16_t node_attributes(const struct node *n)
{
    return n->is_root ? ATTR_DIRECTORY : get16(n->set + 4);
}

/* Fill in a node's data from its entry set (read from directory `dir`
 * at entry `index`). The set's checksum and stream are already checked. */
static void node_from_set(struct volume *v, struct node *n, const struct extent *dir,
                          uint64_t index, const uint8_t *set, uint8_t entries)
{
    memset(n, 0, sizeof *n);
    n->parent = (struct extent){ .first = dir->first, .contiguous = dir->contiguous };
    n->index = index;
    n->entries = entries;
    memcpy(n->set, set, (size_t)entries * ENTRY_SIZE);
    const uint8_t *stream = set + ENTRY_SIZE;
    n->dir = (get16(set + 4) & ATTR_DIRECTORY) != 0;
    n->data.first = get32(stream + 20);
    n->data.contiguous = (stream[1] & STREAM_NO_FAT_CHAIN) != 0;
    n->size = get64(stream + 24);
    n->valid = get64(stream + 8);
    if (n->valid > n->size || n->dir)
        n->valid = n->size;
    if (n->data.first == 0) {
        n->size = n->valid = 0;
        n->data.contiguous = false;
    }
    /* The exFAT specification limits a directory to 256 MiB. A larger
     * claim is damage (or an attack); scanning it would take a very
     * long time, so we look at the first 256 MiB only - and never write
     * to such a directory. */
    if (n->dir && n->size > DIR_SIZE_MAX) {
        n->size = n->valid = DIR_SIZE_MAX;
        n->damaged = true;
    }
    n->clusters = clusters_for(v, n->size);
    n->disk_size = n->size;
    n->disk_valid = n->valid;
    n->disk_first = n->data.first;
    n->disk_contiguous = n->data.contiguous;
}

/* What stat shows. A writable volume belongs to whoever is logged in, as
 * a FAT32 stick does; a read-only one shows that in its modes. */
static void fill_info(const struct volume *v, const struct node *n, struct file_info *out)
{
    uint16_t attributes = node_attributes(n);
    memset(out, 0, sizeof *out);
    out->type = n->dir ? FILE_TYPE_DIR : FILE_TYPE_FILE;
    out->attributes = (attributes & ATTR_HIDDEN ? FILE_ATTR_HIDDEN : 0) |
                      (attributes & ATTR_SYSTEM ? FILE_ATTR_SYSTEM : 0);
    if (v->read_only) {
        out->attributes |= FILE_ATTR_READ_ONLY;
        out->mode = n->dir ? 0555u : 0444u;
        out->uid = out->gid = UID_ROOT;
    } else {
        bool locked = !n->is_root && (attributes & ATTR_READ_ONLY);
        out->attributes |= locked ? FILE_ATTR_READ_ONLY : 0;
        out->mode = locked ? EXFAT_MODE & ~FILE_MODE_ALL_W : EXFAT_MODE;
        out->uid = out->gid = account_session_uid();
    }
    out->size = n->dir ? 0 : n->size;
    if (!n->is_root) {
        /* With the 10 ms fields' whole second (the odd one): the same
         * seconds SYS_FILE_TIMES gives (K236). */
        uint32_t ns;
        exfat_time_ns(get32(n->set + 8), n->set[20], n->set[22], &out->created, &ns);
        exfat_time_ns(get32(n->set + 12), n->set[21], n->set[23], &out->modified, &ns);
    }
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
    uint8_t set[SET_MAX * ENTRY_SIZE];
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
        if (secondary < 2 || secondary > SET_MAX - 1)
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
        node_from_set(v, &out->node, &dir->data, *cookie - 1, set, (uint8_t)(1 + secondary));
        *cookie += secondary;
        return 1;
    skip:;
    }
}

static void root_node(const struct volume *v, struct node *n)
{
    memset(n, 0, sizeof *n);
    n->is_root = true;
    n->dir = true;
    n->data.first = v->root_cluster;
    n->size = n->valid = v->root_size;
    n->clusters = v->root_size >> v->cluster_shift;
}

/*
 * A name read from the disk as a listing shows it (exfat_readdir:
 * utf16_to_utf8, then name_make_safe), still in UTF-16: cut at a 0 unit,
 * an unpaired surrogate as U+FFFD, a control character, '/' or '\' as
 * '_', and "", "." or ".." as "_". A lookup compares with this form, so a
 * file a hostile or damaged disk names "a<unpaired D800>" - listed as
 * "a�" - can be opened, renamed and deleted by the name it is listed
 * with (before G5 its lookup compared the raw units: listed, but never
 * found). Two such names that read the same are found as the first one,
 * as FAT finds them (fat.c compares the decoded names too). Returns the
 * units in out[NAME_UNITS_MAX].
 */
static size_t listed_form(const uint16_t *name, size_t units, uint16_t *out)
{
    size_t n = 0;
    for (size_t i = 0; i < units && name[i] != 0; i++) {
        uint16_t c = name[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < units && name[i + 1] >= 0xDC00 &&
            name[i + 1] <= 0xDFFF) {
            out[n++] = c;                       /* a pair: both kept */
            out[n++] = name[++i];
            continue;
        }
        if (c >= 0xD800 && c <= 0xDFFF)
            c = 0xFFFD;
        else if (c < 0x20 || c == 0x7F || c == '/' || c == '\\')
            c = '_';
        out[n++] = c;
    }
    bool dots = (n == 1 && out[0] == '.') || (n == 2 && out[0] == '.' && out[1] == '.');
    if (n == 0 || dots) {
        out[0] = '_';
        n = 1;
    }
    return n;
}

/* Is `name` (UTF-16, valid: from utf8_to_utf16) in directory `dir`, by
 * the name a listing shows (listed_form)? 1 (in *out), 0 or an error. */
static int dir_lookup(struct volume *v, struct node *dir, const uint16_t *name, size_t units,
                      struct found *out)
{
    uint64_t cookie = 0;
    uint16_t listed[NAME_UNITS_MAX];
    int err;
    while ((err = next_file(v, dir, &cookie, out)) == 1) {
        size_t listed_units = listed_form(out->name, out->name_units, listed);
        bool same = listed_units == units;
        for (size_t k = 0; same && k < units; k++)
            same = upcase(v, listed[k]) == upcase(v, name[k]);
        if (same)
            return 1;
    }
    return err;
}

static bool same_entry(const struct node *a, const struct node *b)
{
    if (a->is_root || b->is_root)
        return a->is_root && b->is_root;
    return a->parent.first == b->parent.first && a->index == b->index;
}

/*
 * Path (relative to the volume, "" = root) -> its node (a copy: see
 * node_get for the shared one). `avoid` (may be NULL): -EINVAL if the
 * walk passes through that directory - "move a folder into itself",
 * spelled in another case so that the VFS couldn't see it.
 */
static int walk_length(struct volume *v, const char *path, size_t length, struct node *out,
                       const struct node *avoid)
{
    root_node(v, out);
    size_t i = 0;
    struct found *f = kmalloc(sizeof *f);
    uint16_t *wanted = kmalloc(NAME_UNITS_MAX * sizeof *wanted);
    int err = f == NULL || wanted == NULL ? -ENOMEM : 0;
    if (err == 0 && avoid != NULL && same_entry(out, avoid))
        err = -EINVAL;
    while (err == 0 && i < length) {
        size_t end = i;
        while (end < length && path[end] != '/')
            end++;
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
        err = dir_lookup(v, out, wanted, units, f);
        if (err == 1) {
            *out = f->node;
            /* A directory is checked before it is searched or listed;
             * a file when it is opened (exfat_open). */
            err = out->dir ? check_chain_length(v, out) : 0;
            if (err == 0 && avoid != NULL && out->dir && same_entry(out, avoid))
                err = -EINVAL;
        } else if (err == 0) {
            err = -ENOENT;
        }
        i = end + 1;
    }
    kfree(wanted);
    kfree(f);
    return err;
}

static int walk(struct volume *v, const char *path, struct node *out)
{
    return walk_length(v, path, strlen(path), out, NULL);
}

/* The directory that would hold `path`, and the last name in it. */
static int walk_parent(struct volume *v, const char *path, struct node *parent,
                       const char **name, const struct node *avoid)
{
    const char *slash = strrchr(path, '/');
    size_t length = slash != NULL ? (size_t)(slash - path) : 0;
    *name = slash != NULL ? slash + 1 : path;
    int err = walk_length(v, path, length, parent, avoid);
    if (err == 0 && !parent->dir)
        err = -ENOTDIR;
    return err;
}

/* ------------------------------------------------------ shared nodes -- */

static struct node *node_find(struct volume *v, const struct node *like)
{
    list_for_each(link, &v->nodes) {
        struct node *n = list_entry(link, struct node, link);
        if (same_entry(n, like))
            return n;
    }
    return NULL;
}

/* The shared node of the entry `like` describes: the one already open,
 * or a new one made from `like`. */
static struct node *node_get(struct volume *v, const struct node *like)
{
    struct node *n = node_find(v, like);
    if (n == NULL) {
        n = kmalloc(sizeof *n);
        if (n == NULL)
            return NULL;
        *n = *like;
        n->refs = 0;
        list_push_back(&v->nodes, &n->link);
    }
    n->refs++;
    n->kept = false;
    return n;
}

static int node_store(struct volume *v, struct node *n);

/*
 * Every open file whose grown data is not in its entry yet: the data, the
 * FAT and the bitmap to the disk first, then the entry sets with the new
 * sizes, into the cache (the caller's sync writes them). Nothing to do -
 * no sync - when none waits.
 */
static int nodes_settle(struct volume *v)
{
    bool waiting = false;
    list_for_each(link, &v->nodes) {
        struct node *n = list_entry(link, struct node, link);
        waiting |= !n->is_root && !n->dir && n->valid > n->disk_valid;
    }
    if (!waiting)
        return 0;
    int err = block_sync(v->dev);
    list_for_each_safe(link, &v->nodes) {
        struct node *n = list_entry(link, struct node, link);
        if (err < 0)
            break;
        if (!n->is_root && !n->dir && n->valid > n->disk_valid) {
            n->disk_valid = n->valid;           /* node_store writes it all now */
            err = node_store(v, n);
        }
        if (err == 0 && n->kept) {
            list_remove(&n->link);              /* its size is written: done */
            kfree(n);
        }
    }
    return err;
}

/* At the unmount: nodes kept for a size that never could be written go
 * (the size with them: the file keeps the one on the disk). */
static void drop_kept(struct volume *v)
{
    list_for_each_safe(link, &v->nodes) {
        struct node *n = list_entry(link, struct node, link);
        KASSERT(n->kept && n->refs == 0);
        klog_warn("exfat: %s: a file's new size (%lu bytes) could not be written; it keeps "
                  "%lu", v->dev->name, (unsigned long)n->valid, (unsigned long)n->disk_valid);
        list_remove(&n->link);
        kfree(n);
    }
}

static void node_put(struct node *n)
{
    KASSERT(n->refs > 0);
    if (--n->refs == 0) {
        list_remove(&n->link);
        kfree(n);
    }
}

/* Write a node's entry set back: first cluster, sizes and the NoFatChain
 * flag into the stream entry, a new checksum. The root has no entry (its
 * size is its FAT chain). */
static int node_store(struct volume *v, struct node *n)
{
    if (n->is_root)
        return 0;
    uint8_t *stream = n->set + ENTRY_SIZE;
    if (n->data.first == 0)
        n->data.contiguous = false;
    if (n->dir || n->valid <= n->disk_valid) {
        n->disk_size = n->size;
        n->disk_valid = n->valid;
        n->disk_first = n->data.first;
        n->disk_contiguous = n->data.contiguous;
    }
    /* A file whose data grew writes its old sizes, first cluster and
     * NoFatChain flag until that data is on the disk (nodes_settle): the
     * old entry still describes clusters it owns exactly (growing never
     * moves them; a run turned chain has its FAT links), and a crash
     * leaves the new clusters lost - never a size over unwritten data.
     * The rest of the set - times, attributes - is new. */
    bool contiguous = n->disk_first != 0 && n->disk_contiguous;
    stream[1] = (uint8_t)((stream[1] & ~STREAM_NO_FAT_CHAIN) | STREAM_ALLOCATION_POSSIBLE |
                          (contiguous ? STREAM_NO_FAT_CHAIN : 0));
    put64(stream + 8, n->disk_valid);
    put32(stream + 20, n->disk_first);
    put64(stream + 24, n->disk_size);
    put16(n->set + 2, set_checksum(n->set, n->entries));
    return extent_write(v, &n->parent, n->index * ENTRY_SIZE, n->set,
                        (uint64_t)n->entries * ENTRY_SIZE);
}

/* A change to the file: modified (and accessed) now, and "archive". */
static void touch(struct node *n)
{
    if (n->is_root)
        return;
    uint32_t stamp;
    uint8_t increment;
    exfat_now(&stamp, &increment);
    put32(n->set + 12, stamp);              /* last modified */
    put32(n->set + 16, stamp);              /* last accessed */
    n->set[21] = increment;
    n->set[23] = 0;                         /* UTC offsets: not known */
    n->set[24] = 0;
    if (!n->dir)
        put16(n->set + 4, get16(n->set + 4) | ATTR_ARCHIVE);
}

/* -------------------------------------------------- changing a directory -- */

/*
 * A name was added to, removed from or renamed in the directory that
 * holds `path`: that directory's "last modified" becomes now, as Windows
 * does, so that a program looking at a folder's time (the desktop and
 * Files, every 2 s) sees the change (PLAN.md K315). The root has no
 * entry and so no time. The change itself is done by then: a failure
 * here is the volume's (v->write_failed), not the change's, so it is
 * not returned.
 */
static void dir_changed(struct volume *v, const char *path)
{
    struct node *copy = kmalloc(sizeof *copy);
    const char *last;
    if (copy == NULL)
        return;
    if (walk_parent(v, path, copy, &last, NULL) == 0 && !copy->is_root && !copy->damaged) {
        struct node *dir = node_get(v, copy);
        if (dir != NULL) {
            touch(dir);
            (void)node_store(v, dir);
            node_put(dir);
        }
    }
    kfree(copy);
}

/*
 * Make a directory one cluster bigger: zeroed (entry type 0 = "the end"),
 * then attached, then the directory's size in its entry (the root has
 * none: its chain is its size).
 */
static int dir_grow(struct volume *v, struct node *dir)
{
    if (dir->damaged || dir->size + v->cluster_size > DIR_SIZE_MAX)
        return dir->damaged ? -EIO : -ENOSPC;
    uint64_t before = dir->clusters;
    int err = node_grow(v, dir, before + 1, true);
    if (err < 0) {
        node_trim(v, dir, before);
        return err;
    }
    dir->size = dir->valid = dir->clusters << v->cluster_shift;
    if (dir->is_root) {
        v->root_size = dir->size;
        return 0;
    }
    touch(dir);
    return node_store(v, dir);
}

/* Do the file entry and the stream entry of a set that starts at entry
 * `index` lie in one sector? Then the two entries a replace changes
 * (exfat_replace) are written in one sector write, which a power cut
 * can't tear. Directories are whole clusters, so sectors start at every
 * 16th entry. */
static bool set_head_in_one_sector(uint64_t index)
{
    return (index * ENTRY_SIZE) % SECTOR_SIZE <= SECTOR_SIZE - 2 * ENTRY_SIZE;
}

bool exfat_test_place_anywhere;
uint64_t exfat_replace_moves;

/* May a new set start at entry `index`? */
static bool set_may_start(uint64_t index)
{
    return exfat_test_place_anywhere || set_head_in_one_sector(index);
}

/*
 * Room for `count` entries in a row: deleted entries, or the end of the
 * directory (all entries after the first "end" one are free too),
 * growing it if needed. *index: the first of them - never the last
 * entry of a sector (set_head_in_one_sector), so that every set made
 * here can be replaced in place. A set that would start on an "end"
 * entry there starts one later, after an unused entry put there (only
 * "end" entries may follow an "end" entry).
 */
static int dir_find_room(struct volume *v, struct node *dir, uint32_t count, uint64_t *index)
{
    uint8_t entry[ENTRY_SIZE];
    uint64_t run_start = 0, run = 0, i = 0, total = dir->size / ENTRY_SIZE;
    bool pad = false;                       /* an unused entry at run_start - 1 */
    for (; i < total; i++) {
        long got = node_read(v, dir, i * ENTRY_SIZE, entry, ENTRY_SIZE);
        if (got < 0)
            return (int)got;
        if (got < ENTRY_SIZE)
            return -EIO;
        if (entry[0] == ENTRY_END) {
            if (run == 0) {
                run_start = i;
                if (!set_may_start(i)) {
                    run_start = i + 1;
                    pad = true;
                    run = (uint64_t)-1;     /* the padding: one less */
                }
            }
            run += total - i;               /* everything after it is free */
            break;
        }
        if (entry[0] & ENTRY_IN_USE) {
            run = 0;
            continue;
        }
        if (run == 0 && !set_may_start(i))
            continue;                       /* a set can't start here */
        if (run++ == 0)
            run_start = i;
        if (run == count)
            break;
    }
    if (run < count) {
        /* Not enough room: the free entries at the end (if any) and new
         * clusters after them (a cluster starts a sector). With the
         * padding, the free entries run to the end (perhaps none are
         * left after it), and the padding must stay: no set may follow
         * an "end" entry. */
        if (!pad && (run == 0 || run_start + run != total))
            run_start = total;
        while ((dir->size / ENTRY_SIZE) - run_start < count) {
            int err = dir_grow(v, dir);
            if (err < 0)
                return err;
        }
    }
    if (pad) {
        uint8_t unused[ENTRY_SIZE] = { ENTRY_FILE & (uint8_t)~ENTRY_IN_USE };
        int err = extent_write(v, &dir->data, (run_start - 1) * ENTRY_SIZE, unused,
                               ENTRY_SIZE);
        if (err < 0)
            return err;
    }
    *index = run_start;
    return 0;
}

/* Is the directory empty? 0, -ENOTEMPTY or an error. */
static int dir_check_empty(struct volume *v, struct node *dir)
{
    uint8_t entry[ENTRY_SIZE];
    for (uint64_t at = 0; at < dir->size; at += ENTRY_SIZE) {
        long got = node_read(v, dir, at, entry, ENTRY_SIZE);
        if (got < 0)
            return (int)got;
        if (got < ENTRY_SIZE || entry[0] == ENTRY_END)
            return 0;
        if (entry[0] & ENTRY_IN_USE)
            return -ENOTEMPTY;
    }
    return 0;
}

/* Names Windows can't use are refused, not changed. */
static int check_name(const char *name, size_t length)
{
    if (length == 0)
        return -EINVAL;
    if (length >= FILE_NAME_MAX)
        return -ENAMETOOLONG;
    if ((length == 1 && name[0] == '.') || (length == 2 && name[0] == '.' && name[1] == '.'))
        return -EINVAL;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || strchr("\"*/:<>?\\|", c) != NULL)
            return -EINVAL;
    }
    if (name[length - 1] == '.' || name[length - 1] == ' ')
        return -EINVAL;
    return 0;
}

/* The name part of a set: NameLength and NameHash in the stream entry,
 * then the name entries. Returns the number of entries of the set. */
static uint8_t set_put_name(const struct volume *v, uint8_t *set, const uint16_t *name,
                            size_t units)
{
    uint8_t names = (uint8_t)((units + NAME_ENTRY_UNITS - 1) / NAME_ENTRY_UNITS);
    set[1] = (uint8_t)(1 + names);
    set[ENTRY_SIZE + 3] = (uint8_t)units;
    put16(set + ENTRY_SIZE + 4, name_hash(v, name, units));
    memset(set + 2 * ENTRY_SIZE, 0, (size_t)names * ENTRY_SIZE);
    for (size_t i = 0; i < units; i++) {
        uint8_t *entry = set + (2 + i / NAME_ENTRY_UNITS) * ENTRY_SIZE;
        entry[0] = ENTRY_NAME;
        put16(entry + 2 + (i % NAME_ENTRY_UNITS) * 2, name[i]);
    }
    return (uint8_t)(2 + names);
}

/* Write a whole new set at entry `index` of `dir`. */
static int set_write(struct volume *v, struct node *dir, uint64_t index, uint8_t *set,
                     uint8_t entries)
{
    put16(set + 2, set_checksum(set, entries));
    return extent_write(v, &dir->data, index * ENTRY_SIZE, set, (uint64_t)entries * ENTRY_SIZE);
}

/* Delete a set: every entry of it marked "not in use". */
static int set_delete(struct volume *v, struct node *n)
{
    uint8_t set[SET_MAX * ENTRY_SIZE];
    memcpy(set, n->set, (size_t)n->entries * ENTRY_SIZE);
    for (uint8_t i = 0; i < n->entries; i++)
        set[i * ENTRY_SIZE] &= (uint8_t)~ENTRY_IN_USE;
    return extent_write(v, &n->parent, n->index * ENTRY_SIZE, set,
                        (uint64_t)n->entries * ENTRY_SIZE);
}

/*
 * Put a set into directory `parent_copy` (a copy from walk; the shared
 * node is used): *out becomes the new entry's node.
 */
static int set_insert(struct volume *v, const struct node *parent_copy, uint8_t *set,
                      uint8_t entries, struct node *out)
{
    struct node *dir = node_get(v, parent_copy);
    if (dir == NULL)
        return -ENOMEM;
    uint64_t index = 0;
    int err = dir->damaged ? -EIO : dir_find_room(v, dir, entries, &index);
    if (err == 0)
        err = set_write(v, dir, index, set, entries);
    if (err == 0 && out != NULL)
        node_from_set(v, out, &dir->data, index, set, entries);
    node_put(dir);
    return err;
}

/*
 * Make a new, empty file or directory at `path` (which isn't there):
 * a directory gets one zeroed cluster first. *out: its node.
 */
static int write_barrier(struct volume *v);

static int create(struct volume *v, const char *path, bool dir, struct node *out)
{
    struct node *parent = kmalloc(sizeof *parent);
    uint16_t *name = kmalloc(NAME_UNITS_MAX * sizeof *name);
    struct found *f = kmalloc(sizeof *f);
    uint8_t *set = kzalloc(SET_MAX * ENTRY_SIZE);
    const char *last;
    size_t units = 0;
    int err = parent && name && f && set ? 0 : -ENOMEM;
    if (err == 0)
        err = walk_parent(v, path, parent, &last, NULL);
    if (err == 0)
        err = check_name(last, strlen(last));
    if (err == 0 && utf8_to_utf16(last, strlen(last), name, NAME_UNITS_MAX, &units) < 0)
        err = -EINVAL;
    if (err == 0) {
        err = dir_lookup(v, parent, name, units, f);
        err = err == 1 ? -EEXIST : err;
    }
    if (err == 0)
        err = begin_change(v);
    struct node fresh;
    memset(&fresh, 0, sizeof fresh);
    if (err == 0 && dir)
        err = node_grow(v, &fresh, 1, true);
    /* The new folder's zeroed cluster on the disk before the set naming
     * it (rule 4 above; the cache writes back sorted by sector, so the
     * order needs a barrier: audit 9, K1008). */
    if (err == 0 && dir)
        err = write_barrier(v);
    if (err == 0) {
        uint32_t stamp;
        uint8_t increment;
        exfat_now(&stamp, &increment);
        set[0] = ENTRY_FILE;
        put16(set + 4, dir ? ATTR_DIRECTORY : ATTR_ARCHIVE);
        put32(set + 8, stamp);              /* created */
        put32(set + 12, stamp);             /* modified */
        put32(set + 16, stamp);             /* accessed */
        set[20] = set[21] = increment;
        uint8_t *stream = set + ENTRY_SIZE;
        stream[0] = ENTRY_STREAM;
        stream[1] = STREAM_ALLOCATION_POSSIBLE | (dir ? STREAM_NO_FAT_CHAIN : 0);
        uint64_t size = dir ? v->cluster_size : 0;
        put64(stream + 8, size);
        put32(stream + 20, fresh.data.first);
        put64(stream + 24, size);
        uint8_t entries = set_put_name(v, set, name, units);
        err = set_insert(v, parent, set, entries, out);
        if (err < 0 && dir)
            node_trim(v, &fresh, 0);
    }
    if (err == 0)
        dir_changed(v, path);
    kfree(set);
    kfree(f);
    kfree(name);
    kfree(parent);
    return err;
}

/*
 * Change a file's size. Growing takes clusters (in one run if it can)
 * but writes nothing: the new part is past ValidDataLength, so it reads
 * as zeros. All or nothing: -ENOSPC gives back what was taken. Shrinking
 * writes the entry first, then frees the clusters.
 */
static int node_resize(struct volume *v, struct node *n, uint64_t size)
{
    if (n->dir)
        return -EISDIR;
    if (size > max_file_size(v))
        return -EFBIG;
    int err = begin_change(v);
    if (err < 0)
        return err;
    uint64_t want = clusters_for(v, size);
    if (size > n->size) {
        uint64_t before = n->clusters, old_size = n->size;
        err = node_grow(v, n, want, false);
        if (err == 0) {
            n->size = size;
            touch(n);
            err = node_store(v, n);
        }
        if (err < 0) {
            n->size = old_size;
            node_trim(v, n, before);
        }
        return err;
    }
    struct extent old = n->data;
    uint64_t had = n->clusters, old_size = n->size, old_valid = n->valid;
    n->size = size;
    if (n->valid > size)
        n->valid = size;
    if (want == 0)
        n->data = (struct extent){ 0 };
    n->clusters = want;
    extent_forget(&n->data);
    touch(n);
    err = node_store(v, n);
    if (err < 0) {
        /* The entry on the disk is as it was: so is the node. */
        n->data = old;
        n->clusters = had;
        n->size = old_size;
        n->valid = old_valid;
        return err;
    }
    /* Rule 3 again: the shorter entry first, then the clusters freed. */
    if (had > want) {
        err = write_barrier(v);
        if (err < 0)
            return err;
    }
    return extent_release(v, &old, had, want);
}

/* ------------------------------------------------------- VFS glue -- */

static int exfat_open(struct filesystem *fs, const char *path, unsigned flags,
                      struct vfs_file *file)
{
    struct volume *v = volume_of(fs);
    if (v->read_only && (flags & (FILE_WRITE | FILE_CREATE | FILE_TRUNCATE)))
        return -EROFS;
    struct node *copy = kmalloc(sizeof *copy);
    if (copy == NULL)
        return -ENOMEM;
    int err = walk(v, path, copy);
    if (err == -ENOENT && (flags & FILE_CREATE))
        err = create(v, path, false, copy);
    else if (err == 0 && (flags & FILE_CREATE) && (flags & FILE_EXCLUSIVE))
        err = -EEXIST;
    if (err == 0 && !copy->dir && (flags & FILE_WRITE) &&
        (node_attributes(copy) & ATTR_READ_ONLY))
        err = -EACCES;                      /* even for root, as on Windows */
    struct node *n = err == 0 ? node_get(v, copy) : NULL;
    kfree(copy);
    if (err == 0 && n == NULL)
        err = -ENOMEM;
    if (err < 0)
        return err;
    /* The first opener checks the chain's length (K20). A file opened to
     * be emptied (the VFS truncates it to 0 right after:
     * VFS_OPEN_EMPTYING) needn't be: freeing stops after the clusters its
     * size needs, and that is how a damaged file gets replaced. */
    bool emptied = !n->dir && (flags & VFS_OPEN_EMPTYING);
    if (n->refs == 1 && !n->dir && !emptied) {
        err = check_chain_length(v, n);
        if (err < 0) {
            klog_warn("exfat: %s: %s has a damaged cluster chain", v->dev->name, path);
            node_put(n);
            return err;
        }
    }
    file->node = n;
    file->type = n->dir ? FILE_TYPE_DIR : FILE_TYPE_FILE;
    return 0;
}

static void exfat_close(struct vfs_file *file)
{
    struct node *n = file->node;
    struct volume *v = volume_of(file->fs);
    /* The last close of a grown file: its sizes go into its entry now
     * (after its data), or they would go with the node. */
    if (n != NULL && n->refs == 1 && !n->dir && n->valid > n->disk_valid && !v->read_only) {
        int err = nodes_settle(v);
        if (err < 0 && n->valid > n->disk_valid) {
            /* The disk refused the data's sync: the node stays (refs 0)
             * with the size, for the next sync that works (nodes_settle
             * frees it then) - its data is kept by the block layer too. */
            klog_warn("exfat: %s: a closed file's new size can't be written yet (%s); kept "
                      "until a sync can write it", v->dev->name, error_name(err));
            n->refs = 0;
            n->kept = true;
            file->node = NULL;
            return;
        }
    }
    if (n != NULL)
        node_put(n);
    file->node = NULL;
}

static long exfat_read(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    struct node *n = file->node;
    if (n->dir)
        return -EISDIR;
    return node_read(volume_of(file->fs), n, offset, buffer, size);
}

/*
 * Write: clusters first (as many as the disk has, up to what is asked),
 * then zeros between ValidDataLength and `offset` if the write starts
 * past it, then the data, then the sizes in the entry. A full disk gives
 * a shorter write; nothing written: -ENOSPC.
 */
static long exfat_write(struct vfs_file *file, uint64_t offset, const void *buffer, size_t size)
{
    struct volume *v = volume_of(file->fs);
    struct node *n = file->node;
    if (n->dir)
        return -EISDIR;
    if (size == 0)
        return 0;
    if (offset >= max_file_size(v))
        return -EFBIG;
    if (size > max_file_size(v) - offset)
        size = (size_t)(max_file_size(v) - offset);
    int err = begin_change(v);
    if (err < 0)
        return err;
    uint64_t had = n->clusters, old_size = n->size, old_valid = n->valid;
    uint64_t end = offset + size;
    err = node_grow(v, n, clusters_for(v, end), false);
    if (err == -ENOSPC) {
        uint64_t room = n->clusters << v->cluster_shift;
        if (room > offset) {
            err = 0;
            end = room;
            size = (size_t)(room - offset);
        }
    }
    if (err == 0 && offset > n->valid)
        err = extent_write(v, &n->data, n->valid, NULL, offset - n->valid);
    if (err == 0)
        err = extent_write(v, &n->data, offset, buffer, size);
    if (err == 0) {
        if (end > n->size)
            n->size = end;
        if (end > n->valid)
            n->valid = end;
        touch(n);
        err = node_store(v, n);
    }
    if (err < 0) {
        /* Give back what this write took: no entry on the disk counts it. */
        n->size = old_size;
        n->valid = old_valid;
        node_trim(v, n, had);
        return err;
    }
    return (long)size;
}

static int exfat_truncate(struct vfs_file *file, uint64_t size)
{
    struct node *n = file->node;
    /* Empty with no cluster, emptied again (every FILE_TRUNCATE open of a
     * new file, vfs_open): nothing to change - and no VolumeDirty write. */
    if (size == 0 && !n->dir && n->size == 0 && n->data.first == 0)
        return 0;
    return node_resize(volume_of(file->fs), n, size);
}

static int exfat_readdir(struct vfs_file *file, uint64_t *cookie, struct file_entry *out)
{
    struct volume *v = volume_of(file->fs);
    struct node *n = file->node;
    if (!n->dir)
        return -ENOTDIR;
    struct found *f = kmalloc(sizeof *f);
    if (f == NULL)
        return -ENOMEM;
    int err = next_file(v, n, cookie, f);
    if (err == 1) {
        memset(out, 0, sizeof *out);
        if (!utf16_to_utf8(f->name, f->name_units, out->name, sizeof out->name))
            strlcpy(out->name, "?", sizeof out->name);
        /* A hostile disk can name a file "..", "a/b" or worse. */
        name_make_safe(out->name);
        struct file_info info;
        struct node *open = node_find(v, &f->node);     /* its sizes may be newer */
        fill_info(v, open != NULL ? open : &f->node, &info);
        out->type = info.type;
        out->attributes = info.attributes;
        out->size = info.size;
        out->modified = info.modified;
        out->mode = info.mode;
        out->uid = info.uid;
        out->gid = info.gid;
    }
    kfree(f);
    return err;
}

static int exfat_fstat(struct vfs_file *file, struct file_info *out)
{
    fill_info(volume_of(file->fs), file->node, out);
    return 0;
}

static int exfat_stat(struct filesystem *fs, const char *path, struct file_info *out)
{
    struct node *n = kmalloc(sizeof *n);
    if (n == NULL)
        return -ENOMEM;
    struct volume *v = volume_of(fs);
    int err = walk(v, path, n);
    if (err == 0) {
        /* An open file's grown sizes may be in its node only. */
        struct node *open = n->is_root ? NULL : node_find(v, n);
        fill_info(v, open != NULL ? open : n, out);
    }
    kfree(n);
    return err;
}

static int exfat_mkdir(struct filesystem *fs, const char *path)
{
    struct volume *v = volume_of(fs);
    if (v->read_only)
        return -EROFS;
    struct node *n = kmalloc(sizeof *n);
    if (n == NULL)
        return -ENOMEM;
    int err = walk(v, path, n);
    if (err == 0)
        err = -EEXIST;
    else if (err == -ENOENT)
        err = create(v, path, true, n);
    kfree(n);
    return err;
}

/* Common part of unlink and rmdir: the entry set goes first, then the
 * clusters (see the top of the file). */
static int remove_entry(struct filesystem *fs, const char *path, bool want_dir)
{
    struct volume *v = volume_of(fs);
    if (v->read_only)
        return -EROFS;
    struct node *n = kmalloc(sizeof *n);
    if (n == NULL)
        return -ENOMEM;
    int err = walk(v, path, n);
    if (err == 0 && n->is_root)
        err = -EBUSY;
    else if (err == 0 && n->dir != want_dir)
        err = want_dir ? -ENOTDIR : -EISDIR;
    else if (err == 0 && node_find(v, n) != NULL)
        err = -EBUSY;
    else if (err == 0 && (node_attributes(n) & ATTR_READ_ONLY))
        err = -EACCES;                      /* Windows refuses too */
    else if (err == 0 && (set_has_extras(n) || n->damaged))
        err = -EROFS;
    if (err == 0 && n->dir)
        err = dir_check_empty(v, n);
    if (err == 0)
        err = begin_change(v);
    if (err == 0)
        err = set_delete(v, n);
    if (err == 0)
        dir_changed(v, path);
    /* Rule 3: the deleted set on the disk before its clusters are marked
     * free - the bitmap sorts before most folders (audit 9, K1008). */
    if (err == 0 && n->clusters > 0)
        err = write_barrier(v);
    if (err == 0)
        err = extent_release(v, &n->data, n->clusters, 0);
    kfree(n);
    return err;
}

static int exfat_unlink(struct filesystem *fs, const char *path)
{
    return remove_entry(fs, path, false);
}

static int exfat_rmdir(struct filesystem *fs, const char *path)
{
    return remove_entry(fs, path, true);
}

/*
 * Rename (and move, within the volume): a new set with the new name in
 * the target directory, made from the old one (attributes, times, first
 * cluster, sizes - the data doesn't move), then the old set deleted. A
 * crash in between leaves two names for one file rather than none. exFAT
 * directories have no ".." entry, so a moved directory needs nothing else.
 */
static int exfat_rename(struct filesystem *fs, const char *from, const char *to)
{
    struct volume *v = volume_of(fs);
    if (v->read_only)
        return -EROFS;
    struct node *source = kmalloc(sizeof *source);
    struct node *parent = kmalloc(sizeof *parent);
    struct found *f = kmalloc(sizeof *f);
    uint16_t *name = kmalloc(NAME_UNITS_MAX * sizeof *name);
    uint8_t *set = kmalloc(SET_MAX * ENTRY_SIZE);
    const char *last;
    size_t units = 0;
    int err = source && parent && f && name && set ? 0 : -ENOMEM;
    if (err == 0)
        err = walk(v, from, source);
    if (err == 0 && source->is_root)
        err = -EBUSY;
    if (err == 0 && node_find(v, source) != NULL)
        err = -EBUSY;
    if (err == 0 && (set_has_extras(source) || source->damaged))
        err = -EROFS;
    /* A directory can't go into itself: the walk to the new parent must
     * not pass through it. */
    if (err == 0)
        err = walk_parent(v, to, parent, &last, source->dir ? source : NULL);
    if (err == 0)
        err = check_name(last, strlen(last));
    if (err == 0 && utf8_to_utf16(last, strlen(last), name, NAME_UNITS_MAX, &units) < 0)
        err = -EINVAL;
    if (err == 0) {
        err = dir_lookup(v, parent, name, units, f);
        if (err == 1)                       /* (the same entry: a case change) */
            err = same_entry(&f->node, source) ? 0 : -EEXIST;
    }
    if (err == 0)
        err = begin_change(v);
    if (err == 0) {
        memset(set, 0, SET_MAX * ENTRY_SIZE);
        memcpy(set, source->set, 2 * ENTRY_SIZE);       /* file and stream */
        uint8_t entries = set_put_name(v, set, name, units);
        err = set_insert(v, parent, set, entries, NULL);
    }
    if (err == 0)
        err = set_delete(v, source);
    if (err == 0) {
        dir_changed(v, from);
        dir_changed(v, to);
    }
    kfree(set);
    kfree(name);
    kfree(f);
    kfree(parent);
    kfree(source);
    return err;
}

/* Everything changed so far on the disk before the next write: what
 * orders the steps of exfat_replace. */
static int write_barrier(struct volume *v)
{
    int err = block_sync(v->dev);
    return err < 0 ? err : v->write_failed ? -EIO : 0;
}

/*
 * Replace (struct fs_ops; docs/SAFE_SAVING.md): the file `from` takes the
 * place of the file `to`. What says which data the name has is the old
 * set's file entry (attributes, times, the set's checksum) and stream
 * entry (first cluster, sizes, NoFatChain), and both are rewritten:
 *
 *   0. a barrier - the new file's data, clusters and set on the disk;
 *   1. the new file's set deleted, barrier: its clusters belong to no set
 *      (a cut here: the old file whole under its name, the new one's
 *      clusters lost - the volume is marked dirty, a check frees them);
 *   2. the old set's file and stream entries, with the new file's data
 *      and a new checksum (the name and the creation time kept), written
 *      in ONE sector write when they lie in one sector - every set
 *      Kovalen makes does (dir_find_room) - then a barrier. That write is
 *      the moment the name changes; a torn set can't happen.
 *      A set made elsewhere may have them in two sectors (K320): then it
 *      is first MOVED, unchanged, to where its head fits one sector -
 *      an exact copy written elsewhere in the folder (dir_find_room),
 *      barrier, the original deleted, barrier - and the copy's head is
 *      rewritten as above. A cut between the copy and the delete leaves
 *      the same set twice: the same name and the same old data, byte for
 *      byte, so either opens the old file whole. The volume is marked
 *      dirty (mounted read-only until checked), and `disk check`
 *      (fsck_dir) drops the second copy without touching the clusters;
 *      a cut anywhere else leaves one set, old or new. Before K320 the
 *      new data went into the copy, and a cut left two DIFFERENT files
 *      under one name, which no check could tell apart;
 *   3. the old file's clusters freed.
 */
static int exfat_replace(struct filesystem *fs, const char *from, const char *to)
{
    struct volume *v = volume_of(fs);
    if (v->read_only)
        return -EROFS;
    struct node *source = kmalloc(sizeof *source);
    struct node *target = kmalloc(sizeof *target);
    struct node *parent = kmalloc(sizeof *parent);
    uint8_t *set = kmalloc(SET_MAX * ENTRY_SIZE);
    const char *last;
    bool rename = false;
    int err = source && target && parent && set ? 0 : -ENOMEM;
    if (err == 0)
        err = walk(v, from, source);
    if (err == 0) {
        err = walk(v, to, target);
        if (err == -ENOENT || (err == 0 && same_entry(target, source)))
            rename = true;                  /* not there, or a case change */
    }
    if (rename || err < 0)
        goto done;
    if (source->is_root || target->is_root)
        err = -EBUSY;
    else if (source->dir || target->dir)
        err = -EISDIR;
    else if (node_find(v, source) != NULL || node_find(v, target) != NULL)
        err = -EBUSY;
    else if (node_attributes(target) & ATTR_READ_ONLY)
        err = -EACCES;                      /* as deleting it */
    else if (set_has_extras(source) || source->damaged || set_has_extras(target) ||
             target->damaged)
        err = -EROFS;
    if (err == 0)
        err = walk_parent(v, to, parent, &last, NULL);
    if (err == 0)
        err = begin_change(v);
    if (err == 0)
        err = write_barrier(v);             /* 0 */
    if (err == 0)
        err = set_delete(v, source);        /* 1 */
    if (err == 0)
        err = write_barrier(v);
    if (err < 0)
        goto done;

    /* 2: the old set, its head taken from the new file's. */
    memcpy(set, target->set, (size_t)target->entries * ENTRY_SIZE);
    const uint8_t *from_file = source->set, *from_stream = source->set + ENTRY_SIZE;
    uint8_t *stream = set + ENTRY_SIZE;
    memcpy(set + 4, from_file + 4, 2);      /* attributes */
    memcpy(set + 12, from_file + 12, 8);    /* modified, accessed */
    set[21] = from_file[21];                /* modified, 10 ms */
    set[23] = from_file[23];                /* UTC offsets */
    set[24] = from_file[24];
    stream[1] = from_stream[1];             /* NoFatChain */
    memcpy(stream + 8, from_stream + 8, 8); /* ValidDataLength */
    memcpy(stream + 20, from_stream + 20, 12); /* first cluster, DataLength */
    if (!set_head_in_one_sector(target->index)) {
        /* Moved first, unchanged (above): the copy is `target` from
         * here on. Its clusters stay the old file's throughout. */
        exfat_replace_moves++;
        struct node *moved = kmalloc(sizeof *moved);
        uint8_t *same = kmalloc(SET_MAX * ENTRY_SIZE);
        err = moved && same ? 0 : -ENOMEM;
        if (err == 0) {
            memcpy(same, target->set, (size_t)target->entries * ENTRY_SIZE);
            err = set_insert(v, parent, same, target->entries, moved);
        }
        if (err == 0)
            err = write_barrier(v);
        if (err == 0)
            err = set_delete(v, target);
        if (err == 0)
            err = write_barrier(v);
        if (err == 0) {
            KASSERT(set_head_in_one_sector(moved->index));
            target->parent = moved->parent;
            target->index = moved->index;
        }
        kfree(same);
        kfree(moved);
    }
    if (err == 0) {
        put16(set + 2, set_checksum(set, target->entries));
        err = extent_write(v, &target->parent, target->index * ENTRY_SIZE, set,
                           2 * ENTRY_SIZE);
    }
    if (err == 0)
        err = write_barrier(v);
    if (err == 0) {
        dir_changed(v, from);
        dir_changed(v, to);
    }
    if (err == 0)                           /* 3 */
        err = extent_release(v, &target->data, target->clusters, 0);
    else
        klog_warn("exfat: %s: replacing %s failed half way (%s); a check gives back the "
                  "space it leaves", v->dev->name, to, error_name(err));
done:
    kfree(set);
    kfree(parent);
    kfree(target);
    kfree(source);
    return rename ? exfat_rename(fs, from, to) : err;
}

/* chmod: exFAT keeps only "read-only" - set when the mode has no w bit at
 * all, cleared otherwise (as on FAT). The root has no attributes. */
static int exfat_chmod(struct filesystem *fs, const char *path, uint32_t mode)
{
    struct volume *v = volume_of(fs);
    if (v->read_only)
        return -EROFS;
    struct node *copy = kmalloc(sizeof *copy);
    if (copy == NULL)
        return -ENOMEM;
    int err = walk(v, path, copy);
    struct node *n = NULL;
    if (err == 0 && copy->is_root)
        err = (mode & FILE_MODE_ALL_W) ? 0 : -ENOSYS;
    else if (err == 0 && (n = node_get(v, copy)) == NULL)
        err = -ENOMEM;
    kfree(copy);
    if (n == NULL)
        return err;
    uint16_t attributes = node_attributes(n);
    uint16_t wanted = (mode & FILE_MODE_ALL_W) ? (uint16_t)(attributes & ~ATTR_READ_ONLY)
                                               : (uint16_t)(attributes | ATTR_READ_ONLY);
    if (wanted != attributes) {
        err = begin_change(v);
        if (err == 0) {
            put16(n->set + 4, wanted);
            err = node_store(v, n);
        }
    }
    node_put(n);
    return err;
}

/* SYS_FILE_TIMES (K236; abi/file.h, FILE TIMES): the file entry's three
 * timestamps. The root folder has no entry: no times (GET 0s, SET
 * -ENOSYS). The node of `path` (shared with its opens) or of `file`. */
static struct node *times_node(struct volume *v, const char *path, struct vfs_file *file,
                               int *err)
{
    if (path == NULL) {
        struct node *n = file->node;
        n->refs++;
        return n;
    }
    struct node *copy = kmalloc(sizeof *copy);
    if (copy == NULL) {
        *err = -ENOMEM;
        return NULL;
    }
    struct node *n = NULL;
    *err = walk(v, path, copy);
    if (*err == 0 && (n = node_get(v, copy)) == NULL)
        *err = -ENOMEM;
    kfree(copy);
    return n;
}

static int exfat_times(struct filesystem *fs, const char *path, struct vfs_file *file,
                       struct file_times *out)
{
    struct volume *v = volume_of(fs);
    int err = 0;
    struct node *n = times_node(v, path, file, &err);
    if (n == NULL)
        return err;
    memset(out, 0, sizeof *out);
    if (!n->is_root) {
        exfat_time_ns(get32(n->set + 12), n->set[21], n->set[23], &out->modified,
                      &out->modified_ns);
        exfat_time_ns(get32(n->set + 8), n->set[20], n->set[22], &out->created,
                      &out->created_ns);
        exfat_time_ns(get32(n->set + 16), 0xFF, n->set[24], &out->accessed, &out->accessed_ns);
        out->changed = out->modified;
        out->changed_ns = out->modified_ns;
        out->kept = FILE_TIME_ACCESSED | FILE_TIME_MODIFIED | FILE_TIME_CREATED;
    }
    node_put(n);
    return 0;
}

static int exfat_set_times(struct filesystem *fs, const char *path, struct vfs_file *file,
                           const struct file_times *in)
{
    struct volume *v = volume_of(fs);
    if (v->read_only)
        return -EROFS;
    uint32_t a_stamp = 0, m_stamp = 0;
    uint8_t a_inc, m_inc = 0;
    if ((in->accessed_ns != FILE_TIME_OMIT &&
         !exfat_stamp(in->accessed, in->accessed_ns, &a_stamp, &a_inc)) ||
        (in->modified_ns != FILE_TIME_OMIT &&
         !exfat_stamp(in->modified, in->modified_ns, &m_stamp, &m_inc)))
        return -EINVAL;                 /* before 1980 or after 2107 */
    int err = 0;
    struct node *n = times_node(v, path, file, &err);
    if (n == NULL)
        return err;
    err = n->is_root ? -ENOSYS : begin_change(v);
    if (err == 0) {
        if (in->accessed_ns != FILE_TIME_OMIT) {
            put32(n->set + 16, a_stamp);        /* 2 s steps: no 10 ms field */
            n->set[24] = 0;                     /* UTC offset: not known */
        }
        if (in->modified_ns != FILE_TIME_OMIT) {
            put32(n->set + 12, m_stamp);
            n->set[21] = m_inc;
            n->set[23] = 0;
        }
        err = node_store(v, n);
    }
    node_put(n);
    return err;
}

static int exfat_sync_volume(struct volume *v)
{
    if (v->read_only)
        return 0;
    int settle = nodes_settle(v);
    if (settle < 0) {
        int err = block_sync(v->dev);
        return err < 0 ? err : settle;
    }
    if (!v->dirty)
        return block_sync(v->dev);
    /* A write that failed may have left the volume half changed: then it
     * stays marked dirty, for a check to look at. */
    if (v->write_failed) {
        int err = block_sync(v->dev);
        return err < 0 ? err : -EIO;
    }
    int err = set_volume_dirty(v, false);
    if (err == 0)
        v->dirty = false;
    return err;
}

static int exfat_sync(struct filesystem *fs)
{
    return exfat_sync_volume(volume_of(fs));
}

/* fsync (struct fs_ops): the data, the FAT and the bitmap first, then the
 * grown sizes in the entry set (nodes_settle, step 2 at the top), then the
 * cache again. VolumeDirty
 * stays set: clearing it (and setting it again at the next change) would
 * cost two more synced writes per file, and the volume IS in use. */
static int exfat_fsync(struct vfs_file *file)
{
    struct volume *v = volume_of(file->fs);
    if (v->read_only)
        return 0;
    int err = nodes_settle(v);
    int err2 = block_sync(v->dev);
    if (err == 0)
        err = err2;
    return err < 0 ? err : v->write_failed ? -EIO : 0;
}

/* Free space: count the used bits of the allocation bitmap, once. */
static void count_free(struct volume *v)
{
    struct node n = {
        .data = { .first = v->bitmap_cluster }, .size = v->bitmap_size,
        .valid = v->bitmap_size,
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
    out->read_only = v->read_only;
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
    list_for_each(link, &v->nodes)              /* only kept ones (exfat_close) */
        KASSERT(list_entry(link, struct node, link)->refs == 0);
    if (!v->read_only && v->dirty) {
        int err = exfat_sync(fs);
        if (err < 0)
            klog_warn("exfat: %s: writing failed while unmounting (%s); the volume stays "
                      "marked dirty", v->dev->name, error_name(err));
    }
    drop_kept(v);
    block_put_user(v->dev);
    volume_free(v);
    fs->data = NULL;
}

static const struct fs_ops exfat_ops = {
    .reads_from_media = true,       /* file reads: block_read_file_data */
    .open = exfat_open, .close = exfat_close, .read = exfat_read, .write = exfat_write,
    .truncate = exfat_truncate, .readdir = exfat_readdir, .listing_keeps_place = true, .fstat = exfat_fstat,
    .stat = exfat_stat, .mkdir = exfat_mkdir, .unlink = exfat_unlink, .rmdir = exfat_rmdir,
    .rename = exfat_rename, .replace = exfat_replace,
    .chmod = exfat_chmod, .times = exfat_times, .set_times = exfat_set_times,                           /* no chown: exFAT has no owners */
    .sync = exfat_sync, .fsync = exfat_fsync, .statfs = exfat_statfs, .unmount = exfat_unmount,
};

/* ------------------------------------------------------------ check -- */

/*
 * The consistency check (exfat.h). Every cluster a file, a directory or
 * the volume's own tables use is marked in `seen`; then `seen` and the
 * allocation bitmap must agree.
 */
struct check {
    struct volume *v;
    uint8_t *seen;
    struct exfat_check_report *report;
};

static void check_mark(struct check *c, uint32_t cluster)
{
    uint32_t bit = cluster - 2;
    if (c->seen[bit / 8] & (1u << (bit % 8)))
        c->report->cross_links++;
    c->seen[bit / 8] |= (uint8_t)(1u << (bit % 8));
}

/* Mark the clusters of an extent of `bytes`; is its chain as long as
 * that, and no longer? */
static int check_extent(struct check *c, struct extent *e, uint64_t bytes)
{
    struct volume *v = c->v;
    uint64_t count = clusters_for(v, bytes);
    if (e->first == 0)
        return count == 0 ? 0 : (c->report->bad_chains++, 0);
    if (count > v->cluster_count) {
        c->report->bad_chains++;
        return 0;
    }
    if (e->contiguous) {
        if (!valid_cluster(v, e->first) || e->first - 2 + count > v->cluster_count) {
            c->report->bad_chains++;
            return 0;
        }
        for (uint64_t i = 0; i < count; i++)
            check_mark(c, (uint32_t)(e->first + i));
        return 0;
    }
    uint32_t cluster = e->first;
    for (uint64_t i = 0; i < count; i++) {
        if (!valid_cluster(v, cluster)) {
            c->report->bad_chains++;
            return 0;
        }
        check_mark(c, cluster);
        int err = fat_next(v, cluster, &cluster);
        if (err < 0)
            return err;
    }
    if (cluster < CLUSTER_END)
        c->report->bad_chains++;            /* goes on past its size */
    return 0;
}

/* A check of a MOUNTED volume: an open file whose grown sizes are not in
 * its entry yet (node_store) is checked as its node has it - the clusters
 * it took are its own, not lost. (A repair runs unmounted: no nodes.) */
static void open_sizes(struct volume *v, struct node *child)
{
    struct node *open = node_find(v, child);
    if (open == NULL)
        return;
    child->data = open->data;
    extent_forget(&child->data);
    child->size = open->size;
    child->valid = open->valid;
    child->clusters = open->clusters;
}

static int check_dir(struct check *c, struct node *dir, int depth)
{
    struct volume *v = c->v;
    if (depth > 64)
        return -EIO;
    uint8_t *set = kmalloc(SET_MAX * ENTRY_SIZE);
    struct node *child = kmalloc(sizeof *child);
    uint16_t *name = kmalloc(NAME_UNITS_MAX * sizeof *name);
    int err = set && child && name ? 0 : -ENOMEM;
    for (uint64_t at = 0; err == 0 && at < dir->size; at += ENTRY_SIZE) {
        long got = node_read(v, dir, at, set, ENTRY_SIZE);
        if (got != ENTRY_SIZE) {
            err = got < 0 ? (int)got : -EIO;
            break;
        }
        if (set[0] == ENTRY_END)
            break;
        if (set[0] != ENTRY_FILE)
            continue;
        uint8_t secondary = set[1];
        if (secondary < 2 || secondary > SET_MAX - 1 ||
            node_read(v, dir, at + ENTRY_SIZE, set + ENTRY_SIZE,
                      secondary * ENTRY_SIZE) != secondary * ENTRY_SIZE) {
            c->report->bad_sets++;
            continue;
        }
        const uint8_t *stream = set + ENTRY_SIZE;
        size_t units = stream[3];
        bool ok = set_checksum(set, 1u + secondary) == get16(set + 2) &&
                  stream[0] == ENTRY_STREAM && units > 0 &&
                  (units + 14) / 15 <= secondary - 1u;
        for (size_t i = 0; ok && i < units; i++) {
            const uint8_t *entry = set + (2 + i / 15) * ENTRY_SIZE;
            ok = entry[0] == ENTRY_NAME;
            name[i] = get16(entry + 2 + (i % 15) * 2);
        }
        if (!ok || name_hash(v, name, units) != get16(stream + 4) ||
            get64(stream + 8) > get64(stream + 24)) {
            c->report->bad_sets++;
            at += (uint64_t)secondary * ENTRY_SIZE;
            continue;
        }
        node_from_set(v, child, &dir->data, at / ENTRY_SIZE, set, (uint8_t)(1 + secondary));
        open_sizes(v, child);
        if (child->dir) {
            c->report->directories++;
            if (child->size % v->cluster_size != 0)
                c->report->bad_sets++;
        } else {
            c->report->files++;
        }
        err = check_extent(c, &child->data, child->size);
        if (err == 0 && child->dir && child->data.first != 0)
            err = check_dir(c, child, depth + 1);
        at += (uint64_t)secondary * ENTRY_SIZE;
    }
    kfree(name);
    kfree(child);
    kfree(set);
    return err;
}

int exfat_check(struct filesystem *fs, struct exfat_check_report *out)
{
    if (fs->ops != &exfat_ops)
        return -EINVAL;
    struct volume *v = volume_of(fs);
    memset(out, 0, sizeof *out);
    struct check c = { .v = v, .report = out };
    c.seen = kzalloc(((size_t)v->cluster_count + 7) / 8);
    struct node *root = kmalloc(sizeof *root);
    int err = c.seen && root ? 0 : -ENOMEM;
    if (err == 0) {
        root_node(v, root);
        out->directories = 1;
        err = check_extent(&c, &root->data, v->root_size);
    }
    if (err == 0) {
        struct extent bitmap = { .first = v->bitmap_cluster };
        struct extent upcase = { .first = v->upcase_cluster };
        err = check_extent(&c, &bitmap, v->bitmap_size);
        if (err == 0 && v->upcase_cluster != 0)
            err = check_extent(&c, &upcase, v->upcase_size);
    }
    if (err == 0)
        err = check_dir(&c, root, 0);
    /* The bitmap and what was seen must agree, cluster by cluster. */
    for (uint32_t i = 0; err == 0 && i < v->cluster_count; i++) {
        bool is_free;
        uint8_t whole;
        err = bitmap_is_free(v, i + 2, &is_free, &whole);
        bool used = c.seen[i / 8] & (1u << (i % 8));
        if (err == 0 && used && is_free)
            out->used_but_free++;
        else if (err == 0 && !used && !is_free)
            out->lost_clusters++;
        if (err == 0 && is_free)
            out->free_clusters++;
    }
    if (err == 0) {
        if (v->free_clusters < 0)
            count_free(v);
        out->free_count_wrong = v->free_clusters != (int64_t)out->free_clusters;
        uint8_t boot[SECTOR_SIZE];
        err = block_read(v->dev, 0, 1, boot);
        out->marked_dirty = err == 0 && (get16(boot + BOOT_FLAGS) & FLAG_DIRTY);
    }
    kfree(root);
    kfree(c.seen);
    return err;
}

/* ------------------------------------------------- fsck and repair -- */

/*
 * The fuller check behind `fsck` (exfat.h: exfat_fsck), and its repair.
 * One walk does both: the volume's own tables first (bitmap, upcase
 * table, root), then every folder in order, each file's clusters marked
 * as they are reached. So when two files share clusters, the file met
 * LATER is the one cut back to the part before the shared clusters: the
 * first keeps its data whole. A repair is made in passes:
 *
 *   1. Check only, writing nothing. If anything is found that the repair
 *      doesn't understand - an entry set that makes no sense, a folder
 *      whose data is unreadable from its first cluster, vendor entries
 *      that may own clusters, damage in the bitmap, upcase table or root -
 *      nothing is written at all: freeing "lost" clusters would then be
 *      a guess, and a wrong guess destroys a file.
 *   2. The same walk again, fixing: a wrong checksum of a set that is
 *      otherwise sane is written again; ValidDataLength past DataLength
 *      is cut to it; a file whose chain breaks off, ends early or runs
 *      into another file's clusters is cut to the clusters before that (a
 *      line says which and to what size: no file is deleted); a chain
 *      longer than its size is ended there; stray entries outside any set
 *      are marked unused. Then the bitmap is made to agree with what the
 *      files own: lost clusters freed, used ones marked used.
 *   3. A sync, then VolumeDirty cleared and PercentInUse written (the
 *      flag last, as set_volume_dirty does), and the check once more:
 *      if anything is still wrong the volume is marked dirty again, so it
 *      keeps mounting read-only.
 */
struct fsck {
    struct volume *v;
    bool repair;                        /* this pass writes                */
    uint8_t *seen;                      /* one bit per cluster: owned      */
    struct exfat_fsck_report *r;
    exfat_say_fn say;
    void *context;
    char path[FILE_PATH_MAX];           /* of the folder being walked      */
};

enum chain_end { CHAIN_OK, CHAIN_CROSS, CHAIN_BROKEN, CHAIN_SHORT, CHAIN_LONG };

/* A repair asked to stop (the shutdown)? Asked only where every fix so
 * far is whole: before each entry set, between the bitmap's runs. The
 * volume is marked dirty on the disk from the repair's first write
 * (begin_change), so whatever is left undone is a volume that mounts
 * read-only until the next repair - never one used as if it were sound. */
static bool fsck_stopping(const struct fsck *f)
{
    return f->repair && f->v->fsck_stop != NULL && f->v->fsck_stop(f->v->fsck_stop_context);
}

static void fsck_say(struct fsck *f, const char *format, ...) KPRINTF_FORMAT(2, 3);
static void fsck_say(struct fsck *f, const char *format, ...)
{
    if (f->say == NULL)
        return;
    char line[FILE_PATH_MAX + 128];
    va_list args;
    va_start(args, format);
    kvsnprintf(line, sizeof line, format, args);
    va_end(args);
    f->say(f->context, line);
}

static bool fsck_seen(const struct fsck *f, uint32_t cluster)
{
    return f->seen[(cluster - 2) / 8] & (1u << ((cluster - 2) % 8));
}

static void fsck_mark(struct fsck *f, uint32_t cluster)
{
    f->seen[(cluster - 2) / 8] |= (uint8_t)(1u << ((cluster - 2) % 8));
    f->r->used_clusters++;
}

/*
 * Walk the clusters an extent of `bytes` should have, marking the good
 * ones. *kept: how many good ones before a problem; *last: the last of
 * them (0: none). Bounded: every step marks a new cluster or stops.
 */
static int fsck_walk(struct fsck *f, const struct extent *e, uint64_t bytes,
                     enum chain_end *end, uint64_t *kept, uint32_t *last)
{
    struct volume *v = f->v;
    uint64_t want = clusters_for(v, bytes);
    *end = CHAIN_OK;
    *kept = 0;
    *last = 0;
    if (e->first == 0) {
        if (want > 0)
            *end = CHAIN_BROKEN;            /* a size, but no clusters */
        return 0;
    }
    if (want == 0) {
        *end = CHAIN_LONG;                  /* clusters, but no size */
        return 0;
    }
    if (e->contiguous) {
        for (uint64_t i = 0; i < want; i++) {
            uint64_t c = (uint64_t)e->first + i;
            if (c > UINT32_MAX || !valid_cluster(v, (uint32_t)c)) {
                *end = CHAIN_BROKEN;
                break;
            }
            if (fsck_seen(f, (uint32_t)c)) {
                *end = CHAIN_CROSS;
                break;
            }
            fsck_mark(f, (uint32_t)c);
            *kept = i + 1;
            *last = (uint32_t)c;
        }
        return 0;
    }
    uint32_t c = e->first;
    for (uint64_t i = 0; i < want; i++) {
        if (!valid_cluster(v, c)) {
            *end = i > 0 && c >= CLUSTER_END ? CHAIN_SHORT : CHAIN_BROKEN;
            return 0;
        }
        if (fsck_seen(f, c)) {
            *end = CHAIN_CROSS;
            return 0;
        }
        fsck_mark(f, c);
        *kept = i + 1;
        *last = c;
        int err = fat_next(v, c, &c);
        if (err < 0)
            return err;
    }
    if (c < CLUSTER_END)
        *end = CHAIN_LONG;                  /* goes on past its size */
    return 0;
}

static const char *chain_problem(enum chain_end end)
{
    switch (end) {
    case CHAIN_CROSS:  return "uses clusters another file already uses (or its chain loops)";
    case CHAIN_BROKEN: return "its cluster chain is broken";
    case CHAIN_SHORT:  return "its cluster chain is shorter than its size";
    case CHAIN_LONG:   return "its cluster chain goes on past its size";
    default:           return "is fine";
    }
}

/* Fix a node whose chain walk ended with `end` (repair pass). */
static int fsck_fix_chain(struct fsck *f, struct node *n, enum chain_end end, uint64_t kept,
                          uint32_t last)
{
    struct volume *v = f->v;
    if (end == CHAIN_LONG && kept > 0) {
        /* The size is right; the chain just doesn't end there. */
        return n->data.contiguous ? 0 : fat_set(v, last, FAT_END);
    }
    /* Cut to the good part: the entry first, then the chain's end - the
     * clusters after it belong to another file, or to nobody. */
    uint64_t room = kept << v->cluster_shift;
    if (kept == 0) {
        n->data = (struct extent){ 0 };
        n->size = n->valid = 0;
    } else {
        if (n->dir || n->size > room)
            n->size = room;
        if (n->valid > n->size)
            n->valid = n->size;
    }
    n->clusters = kept;
    extent_forget(&n->data);
    int err = node_store(v, n);
    if (err == 0 && kept > 0 && !n->data.contiguous && end != CHAIN_SHORT)
        err = fat_set(v, last, FAT_END);
    return err;
}

/* An entry set read at `at` of a folder: is it one we understand? Fills
 * name[] and *units. Returns NULL if so, else what is wrong with it. */
static const char *set_trouble(struct volume *v, const uint8_t *set, uint8_t secondary,
                               uint16_t *name, size_t *units)
{
    const uint8_t *stream = set + ENTRY_SIZE;
    if (stream[0] != ENTRY_STREAM)
        return "its stream entry is missing";
    *units = stream[3];
    size_t name_entries = (*units + NAME_ENTRY_UNITS - 1) / NAME_ENTRY_UNITS;
    if (*units == 0 || name_entries > secondary - 1u)
        return "its name is missing";
    for (size_t i = 0; i < *units; i++) {
        const uint8_t *entry = set + (2 + i / NAME_ENTRY_UNITS) * ENTRY_SIZE;
        if (entry[0] != ENTRY_NAME)
            return "a part of its name is missing";
        name[i] = get16(entry + 2 + (i % NAME_ENTRY_UNITS) * 2);
    }
    if (secondary != 1 + name_entries)
        return "it has vendor entries this check doesn't know (they may own clusters)";
    if (name_hash(v, name, *units) != get16(stream + 4))
        return "its name hash is wrong";
    if ((get16(set + 4) & ATTR_DIRECTORY) && get32(stream + 20) != 0) {
        uint64_t size = get64(stream + 24);
        if (size == 0 || size % v->cluster_size != 0 || size > DIR_SIZE_MAX)
            return "it is a folder with an impossible size";
    }
    return NULL;
}

static void fsck_child_path(struct fsck *f, size_t base, const uint16_t *name, size_t units)
{
    char utf8[NAME_UNITS_MAX * 3 + 1];
    if (!utf16_to_utf8(name, units, utf8, sizeof utf8))
        strlcpy(utf8, "?", sizeof utf8);
    f->path[base] = '\0';
    size_t room = sizeof f->path - base;
    if (ksnprintf(f->path + base, room, "/%s", utf8) >= room)
        strlcpy(f->path + sizeof f->path - 4, "...", 4);
}

/*
 * K320: the sets of one folder met so far, to find a set that is there
 * twice, byte for byte - what a replace of a set split across two
 * sectors leaves when the power goes between writing its copy and
 * deleting the original (exfat_replace). Keyed by the set's name hash and
 * checksum (equal for equal sets), so only true candidates are read back
 * and compared; an open-addressed table that grows with the sets really
 * met (not from the folder's size, which a hostile disk chooses).
 *
 * Bounded against a hostile disk (review of K320): at most
 * SET_TABLE_MAX_SETS sets per folder are remembered (256 KiB of table;
 * the walk then goes on without looking for twins, and says so), and at
 * most SET_TABLE_MAX_PROBES earlier sets with the same key are read back
 * for one set (the key is 32 bits a disk can choose; a real twin is the
 * first candidate). Missing a twin costs only a repair not made.
 */
#define SET_TABLE_FIRST       64u
#define SET_TABLE_MAX_SETS    16384u
#define SET_TABLE_MAX_PROBES  8u

struct set_table {
    uint64_t *slots;                    /* key << 32 | entry index + 1; 0: free */
    uint64_t  mask;
    uint64_t  used;
    bool      full;                     /* SET_TABLE_MAX_SETS reached         */
};

static uint64_t set_slot(const struct set_table *t, uint32_t key)
{
    return (key * 0x9E3779B1u) & t->mask;
}

static int set_table_make(struct set_table *t)
{
    t->slots = kzalloc(SET_TABLE_FIRST * sizeof *t->slots);
    t->mask = SET_TABLE_FIRST - 1;
    t->used = 0;
    t->full = false;
    return t->slots != NULL ? 0 : -ENOMEM;
}

/* Twice the size, at most half full after: 0 or -ENOMEM (then unchanged). */
static int set_table_grow(struct set_table *t)
{
    uint64_t size = (t->mask + 1) * 2;
    uint64_t *slots = kzalloc(size * sizeof *slots);
    if (slots == NULL)
        return -ENOMEM;
    struct set_table bigger = { slots, size - 1, t->used, false };
    for (uint64_t i = 0; i <= t->mask; i++) {
        if (t->slots[i] == 0)
            continue;
        uint64_t j = set_slot(&bigger, (uint32_t)(t->slots[i] >> 32));
        while (slots[j] != 0)
            j = (j + 1) & bigger.mask;
        slots[j] = t->slots[i];
    }
    kfree(t->slots);
    *t = bigger;
    return 0;
}

/*
 * Is the set at entry `index` of `dir` (`set`, `entries` long) the same,
 * byte for byte, as one met before in this folder? 1 yes, 0 no (then it
 * is noted, while there is room), or an error. `other`: room for a set.
 */
static int set_table_seen(struct volume *v, struct set_table *t, struct node *dir,
                          uint64_t index, const uint8_t *set, uint8_t entries, uint8_t *other)
{
    uint32_t key = (uint32_t)get16(set + ENTRY_SIZE + 4) << 16 | get16(set + 2);
    uint64_t i = set_slot(t, key);
    unsigned compared = 0;
    for (; t->slots[i] != 0; i = (i + 1) & t->mask) {
        if ((uint32_t)(t->slots[i] >> 32) != key || compared >= SET_TABLE_MAX_PROBES)
            continue;
        compared++;
        uint64_t earlier = (t->slots[i] & 0xffffffffu) - 1;
        uint64_t bytes = (uint64_t)entries * ENTRY_SIZE;
        long got = node_read(v, dir, earlier * ENTRY_SIZE, other, bytes);
        if (got < 0)
            return (int)got;
        if ((uint64_t)got == bytes && memcmp(other, set, bytes) == 0)
            return 1;
    }
    if (t->full)
        return 0;
    if (t->used >= SET_TABLE_MAX_SETS) {
        t->full = true;
        return 0;
    }
    if (2 * (t->used + 1) > t->mask + 1) {
        int err = set_table_grow(t);
        if (err < 0)
            return err;
        for (i = set_slot(t, key); t->slots[i] != 0; i = (i + 1) & t->mask)
            ;
    }
    /* (Never full: grown before it is half full.) */
    t->slots[i] = (uint64_t)key << 32 | (index + 1);
    t->used++;
    return 0;
}

static int fsck_dir(struct fsck *f, struct node *dir, int depth)
{
    struct volume *v = f->v;
    struct exfat_fsck_report *r = f->r;
    if (depth > 64) {
        r->not_understood++;
        fsck_say(f, "%s: folders are nested too deep", f->path[0] ? f->path : "/");
        return 0;
    }
    uint8_t *set = kmalloc(SET_MAX * ENTRY_SIZE);
    uint8_t *other = kmalloc(SET_MAX * ENTRY_SIZE);
    struct node *child = kmalloc(sizeof *child);
    uint16_t *name = kmalloc(NAME_UNITS_MAX * sizeof *name);
    struct set_table seen = { NULL, 0, 0, false };
    int err = set && other && child && name ? set_table_make(&seen) : -ENOMEM;
    size_t base = strlen(f->path);
    for (uint64_t at = 0; err == 0 && at < dir->size; at += ENTRY_SIZE) {
        if (fsck_stopping(f)) {
            err = -ECANCELED;
            break;
        }
        f->path[base] = '\0';
        const char *where = base ? f->path : "/";
        long got = node_read(v, dir, at, set, ENTRY_SIZE);
        if (got != ENTRY_SIZE) {
            err = got < 0 ? (int)got : -EIO;
            break;
        }
        uint8_t type = set[0];
        if (type == ENTRY_END)
            break;
        if (!(type & ENTRY_IN_USE))
            continue;                               /* deleted */
        if (dir->is_root && (type == ENTRY_BITMAP || type == ENTRY_UPCASE ||
                             type == ENTRY_LABEL || type == ENTRY_GUID))
            continue;
        if (type & ENTRY_SECONDARY) {
            /* Part of a set whose first entry is gone: belongs to nothing. */
            r->stray_entries++;
            if (f->repair) {
                set[0] &= (uint8_t)~ENTRY_IN_USE;
                err = extent_write(v, &dir->data, at, set, ENTRY_SIZE);
                if (err == 0)
                    r->repaired++;
            } else {
                fsck_say(f, "%s: a stray entry that belongs to no file", where);
            }
            continue;
        }
        if (type != ENTRY_FILE) {
            r->not_understood++;
            fsck_say(f, "%s: an entry of a kind this check doesn't know (0x%02x)", where, type);
            continue;
        }
        uint8_t secondary = set[1];
        if (secondary < 2 || secondary > SET_MAX - 1 ||
            node_read(v, dir, at + ENTRY_SIZE, set + ENTRY_SIZE,
                      secondary * ENTRY_SIZE) != secondary * ENTRY_SIZE) {
            r->not_understood++;
            fsck_say(f, "%s: an entry set that makes no sense", where);
            continue;
        }
        size_t units = 0;
        const char *trouble = set_trouble(v, set, secondary, name, &units);
        if (trouble != NULL) {
            r->not_understood++;
            fsck_say(f, "%s: an entry set Kovalen won't repair: %s", where, trouble);
            at += (uint64_t)secondary * ENTRY_SIZE;
            continue;
        }
        fsck_child_path(f, base, name, units);
        /* The same set again (K320): the second copy is dropped - its
         * entries marked unused, its clusters left alone (they are the
         * first copy's, walked with it). */
        int twice = set_table_seen(v, &seen, dir, at / ENTRY_SIZE, set, (uint8_t)(1 + secondary),
                                   other);
        if (twice < 0) {
            err = twice;
            break;
        }
        if (twice) {
            r->duplicate_sets++;
            if (f->repair) {
                for (uint8_t i = 0; i <= secondary; i++)
                    set[i * ENTRY_SIZE] &= (uint8_t)~ENTRY_IN_USE;
                err = extent_write(v, &dir->data, at, set, (1u + secondary) * ENTRY_SIZE);
                if (err < 0)
                    break;
                r->repaired++;
                fsck_say(f, "%s: was in the folder twice (the same file); one dropped", f->path);
            } else {
                fsck_say(f, "%s: is in the folder twice (the same file, a replace cut off)",
                         f->path);
            }
            at += (uint64_t)secondary * ENTRY_SIZE;
            continue;
        }
        const uint8_t *stream = set + ENTRY_SIZE;
        bool bad_sum = set_checksum(set, 1u + secondary) != get16(set + 2);
        bool bad_size = get64(stream + 8) > get64(stream + 24);
        uint64_t raw_size = get64(stream + 24);
        node_from_set(v, child, &dir->data, at / ENTRY_SIZE, set, (uint8_t)(1 + secondary));
        open_sizes(v, child);
        bool store = false;
        if (bad_sum) {
            r->bad_checksums++;
            store = true;
            if (!f->repair)
                fsck_say(f, "%s: its entry set's checksum is wrong", f->path);
        }
        if (bad_size) {
            r->bad_sizes++;
            store = true;                           /* node_from_set clamped it */
            if (!f->repair)
                fsck_say(f, "%s: its valid length is past its size", f->path);
        }
        if (child->dir)
            r->directories++;
        else
            r->files++;
        enum chain_end end;
        uint64_t kept;
        uint32_t last;
        /* No first cluster but a size: node_from_set made it 0, the walk
         * must see the size ("broken"). */
        err = fsck_walk(f, &child->data, child->data.first == 0 ? raw_size : child->size, &end,
                        &kept, &last);
        if (err < 0)
            break;
        if (end != CHAIN_OK) {
            if (end == CHAIN_CROSS)
                r->cross_links++;
            else
                r->bad_chains++;
            if (child->dir && kept == 0 && end != CHAIN_LONG) {
                r->not_understood++;
                fsck_say(f, "%s: a folder whose data can't be found (%s)", f->path,
                         chain_problem(end));
            } else if (f->repair) {
                uint64_t before = child->size;
                err = fsck_fix_chain(f, child, end, kept, last);
                if (err < 0)
                    break;
                r->repaired++;
                store = false;                      /* written with it */
                if (child->size != before)
                    fsck_say(f, "%s: cut from %lu to %lu bytes (%s)", f->path,
                             (unsigned long)before, (unsigned long)child->size,
                             chain_problem(end));
                else
                    fsck_say(f, "%s: %s; ended it there (no data lost)", f->path,
                             chain_problem(end));
            } else {
                fsck_say(f, "%s: %s", f->path, chain_problem(end));
            }
        }
        if (store && f->repair) {
            err = node_store(v, child);
            if (err < 0)
                break;
            r->repaired++;
            fsck_say(f, "%s: its entry set was written again (%s)", f->path,
                     bad_sum ? "checksum" : "valid length");
        }
        if (child->dir && child->data.first != 0 && kept > 0) {
            /* Only the good part of a damaged folder is walked. */
            if (end != CHAIN_OK && end != CHAIN_LONG)
                child->size = child->valid = kept << v->cluster_shift;
            err = fsck_dir(f, child, depth + 1);
        }
        at += (uint64_t)secondary * ENTRY_SIZE;
    }
    f->path[base] = '\0';
    if (seen.full)
        fsck_say(f, "%s: holds more than %u files; files there twice past that were not looked "
                 "for", f->path[0] ? f->path : "/", SET_TABLE_MAX_SETS);
    kfree(seen.slots);
    kfree(name);
    kfree(child);
    kfree(other);
    kfree(set);
    return err;
}

/* One pass over the whole volume (see above). */
static int fsck_pass(struct volume *v, bool repair, struct exfat_fsck_report *r,
                     exfat_say_fn say, void *context)
{
    memset(r, 0, sizeof *r);
    struct fsck *f = kzalloc(sizeof *f);
    struct node *root = kmalloc(sizeof *root);
    uint8_t *boot = kmalloc(SECTOR_SIZE);
    if (f != NULL)
        f->seen = kzalloc(((size_t)v->cluster_count + 7) / 8);
    int err = f && f->seen && root && boot ? 0 : -ENOMEM;
    if (err == 0) {
        f->v = v;
        f->repair = repair;
        f->r = r;
        f->say = say;
        f->context = context;
        err = block_read(v->dev, 0, 1, boot);
    }
    if (err == 0) {
        uint16_t flags = get16(boot + BOOT_FLAGS);
        r->marked_dirty = flags & FLAG_DIRTY;
        r->media_failure = flags & FLAG_MEDIA_FAILURE;
        r->percent_on_disk = boot[BOOT_PERCENT];
    }
    /* The volume's own tables: any problem there and the repair stops. */
    struct { const char *what; struct extent e; uint64_t size; } tables[] = {
        { "the allocation bitmap", { .first = v->bitmap_cluster }, v->bitmap_size },
        { "the upcase table", { .first = v->upcase_cluster }, v->upcase_size },
        { "the root folder", { .first = v->root_cluster }, v->root_size },
    };
    bool bitmap_ok = v->bitmap_size * 8 >= v->cluster_count;
    if (err == 0 && !bitmap_ok) {
        r->not_understood++;
        fsck_say(f, "the allocation bitmap is missing or too small");
    }
    for (size_t i = 0; err == 0 && i < 3; i++) {
        enum chain_end end;
        uint64_t kept;
        uint32_t last;
        if (tables[i].e.first == 0 && i == 1)
            continue;                               /* no upcase table: ASCII */
        err = fsck_walk(f, &tables[i].e, tables[i].size, &end, &kept, &last);
        if (err == 0 && end != CHAIN_OK) {
            r->not_understood++;
            fsck_say(f, "%s: %s", tables[i].what, chain_problem(end));
            bitmap_ok = bitmap_ok && i != 0;
        }
    }
    if (err == 0) {
        root_node(v, root);
        r->directories = 1;
        err = fsck_dir(f, root, 0);
    }
    /* The bitmap against what is owned (if there is a bitmap to read). */
    uint32_t run_start = 0, run = 0;
    bool run_used = false;
    for (uint32_t i = 0; err == 0 && bitmap_ok && i <= v->cluster_count; i++) {
        bool fix = false, used = false;
        if (i % 8192 == 0 && fsck_stopping(f)) {
            err = -ECANCELED;               /* the runs so far are written */
            break;
        }
        if (i < v->cluster_count) {
            bool is_free;
            uint8_t whole;
            err = bitmap_is_free(v, i + 2, &is_free, &whole);
            if (err < 0)
                break;
            used = fsck_seen(f, i + 2);
            if (used && is_free) {
                r->used_but_free++;
                fix = true;
            } else if (!used && !is_free) {
                r->lost_clusters++;
                fix = true;
            }
        }
        /* Fixes go in runs: one bitmap write per sector, not per cluster. */
        if (repair && run > 0 && (!fix || used != run_used || i != run_start - 2 + run)) {
            if (r->not_understood == 0)
                err = bitmap_mark(v, run_start, run, run_used);
            run = 0;
        }
        if (fix && run == 0) {
            run_start = i + 2;
            run_used = used;
        }
        if (fix)
            run++;
    }
    if (err == 0) {
        r->free_clusters = v->cluster_count - r->used_clusters;
        r->percent_real = (uint8_t)((uint64_t)r->used_clusters * 100 / v->cluster_count);
        int diff = (int)r->percent_on_disk - (int)r->percent_real;
        r->percent_wrong = r->percent_on_disk != 0xFF && (diff > 1 || diff < -1);
        if (!repair && r->lost_clusters)
            fsck_say(f, "%u cluster%s marked used, but no file owns them (lost space)",
                     r->lost_clusters, r->lost_clusters == 1 ? " is" : "s are");
        if (!repair && r->used_but_free)
            fsck_say(f, "%u cluster%s that files use marked free (they could be given "
                     "to another file)", r->used_but_free, r->used_but_free == 1 ? " is" : "s are");
        if (repair && r->lost_clusters + r->used_but_free > 0) {
            r->repaired++;
            fsck_say(f, "the allocation bitmap: %u lost cluster%s freed, %u marked used",
                     r->lost_clusters, r->lost_clusters == 1 ? "" : "s", r->used_but_free);
        }
        if (!repair && r->percent_wrong)
            fsck_say(f, "the boot sector says %u%% is used; it is %u%%", r->percent_on_disk,
                     r->percent_real);
    }
    if (f != NULL)
        kfree(f->seen);
    kfree(f);
    kfree(root);
    kfree(boot);
    return err;
}

uint32_t exfat_fsck_problems(const struct exfat_fsck_report *r)
{
    return r->bad_checksums + r->bad_sizes + r->bad_chains + r->cross_links +
           r->lost_clusters + r->used_but_free + r->stray_entries + r->not_understood +
           r->duplicate_sets + (r->percent_wrong ? 1 : 0);
}

int exfat_fsck(struct filesystem *fs, struct exfat_fsck_report *out, exfat_say_fn say,
               void *context)
{
    memset(out, 0, sizeof *out);
    if (fs->ops != &exfat_ops)
        return -EINVAL;
    return fsck_pass(volume_of(fs), false, out, say, context);
}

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

static uint32_t table_checksum(const uint8_t *data, size_t size)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < size; i++)
        sum = ((sum & 1) ? 0x80000000u : 0) + (sum >> 1) + data[i];
    return sum;
}

/* Load the upcase table. True if it is there and its checksum is right
 * (without it, names can't be hashed: no writing). */
static bool load_upcase(struct volume *v, uint32_t cluster, uint64_t size, uint32_t checksum)
{
    if (size < 256 || size > 131072 * 2 || !valid_cluster(v, cluster))
        return false;
    v->upcase_cluster = cluster;
    v->upcase_size = size;
    struct node n = { .data = { .first = cluster }, .size = size, .valid = size };
    uint16_t *raw = kmalloc((size_t)size);
    uint16_t *table = kmalloc(65536 * sizeof *table);
    bool ok = false;
    if (raw != NULL && table != NULL && check_chain_length(v, &n) == 0 &&
        node_read(v, &n, 0, raw, (size_t)size) == (long)size &&
        exfat_expand_upcase(raw, (size_t)size / 2, table) == 0) {
        ok = table_checksum((const uint8_t *)raw, (size_t)size) == checksum ||
             !CHECKSUMS_REQUIRED;
        v->upcase = table;
        table = NULL;
    }
    kfree(raw);
    kfree(table);
    return ok;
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
    v->fat_length = get32(boot + 0x54);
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

/*
 * Can we write this volume? NULL if so, else why not (for the log). Only
 * asked when the device itself is writable. `region` is the boot region:
 * sectors 0-11.
 */
static const char *why_read_only(struct volume *v, const uint8_t *region, bool repairing)
{
    const uint8_t *boot = region;
    uint16_t flags = get16(boot + BOOT_FLAGS);
    if (boot[0x69] != 1)
        return "an exFAT version other than 1.x";
    if (boot[0x6E] != 1)
        return "TexFAT (two FATs) is not supported for writing";
    if (flags & ~FLAGS_KNOWN)
        return "the volume has flags this driver doesn't know";
    if (flags & FLAG_ACTIVE_FAT)
        return "it says to use a second FAT (TexFAT)";
    if (flags & FLAG_MEDIA_FAILURE)
        return "the disk has reported media failures";
    if ((flags & FLAG_DIRTY) && !repairing)
        return "it was not unmounted cleanly (repair it with 'fsck ... repair', chkdsk "
               "or fsck.exfat)";
    /* The checksum over sectors 0-10, leaving out VolumeFlags and
     * PercentInUse, repeated through sector 11. */
    uint32_t sum = 0;
    for (size_t i = 0; i < 11 * SECTOR_SIZE; i++) {
        if (i == BOOT_FLAGS || i == BOOT_FLAGS + 1 || i == BOOT_PERCENT)
            continue;
        sum = ((sum & 1) ? 0x80000000u : 0) + (sum >> 1) + region[i];
    }
    for (size_t i = 0; i < SECTOR_SIZE; i += 4)
        if (get32(region + 11 * SECTOR_SIZE + i) != sum && CHECKSUMS_REQUIRED)
            return "the boot region's checksum is wrong";
    if (v->fat_length == 0 || v->fat_sector + v->fat_length > v->heap_sector ||
        (uint64_t)v->fat_length * (SECTOR_SIZE / 4) < (uint64_t)v->cluster_count + 2)
        return "the FAT is too small for the clusters";
    return NULL;
}

/*
 * Read the volume on `dev` into a new struct volume: its geometry, the
 * root's special entries, the bitmap and the upcase table. *why_out: NULL
 * if it may be written, else why not (for the log). `repairing`: the
 * VolumeDirty flag is no reason (the repair is what clears it).
 */
static int volume_load(struct block_device *dev, bool repairing, struct volume **out,
                       const char **why_out)
{
    struct volume *v = kzalloc(sizeof *v);
    uint8_t *region = kmalloc(BOOT_REGION_SECTORS * SECTOR_SIZE);
    int err = v == NULL || region == NULL ? -ENOMEM : block_read(dev, 0, 1, region);
    if (err == 0)
        err = parse_boot_sector(region, dev->sectors, v);
    const char *why = NULL;
    if (err == 0 && !dev->read_only) {
        if (block_read(dev, 0, BOOT_REGION_SECTORS, region) < 0)
            why = "the boot region can't be read";
        else
            why = why_read_only(v, region, repairing);
    }
    kfree(region);
    if (err < 0) {
        if (err == -ENOSYS)
            klog_warn("%s: exFAT with sectors other than 512 bytes is not supported",
                      dev->name);
        kfree(v);
        return err;
    }
    v->dev = dev;
    v->free_clusters = -1;
    v->next_free = 2;
    list_init(&v->nodes);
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
    bool upcase_ok = false, unknown = false;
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
            upcase_ok = load_upcase(v, get32(entry + 20), get64(entry + 24), get32(entry + 4));
        } else if (entry[0] == ENTRY_LABEL) {
            size_t units = entry[1] <= 11 ? entry[1] : 11;
            uint16_t name[11];
            for (size_t i = 0; i < units; i++)
                name[i] = get16(entry + 2 + i * 2);
            if (!utf16_to_utf8(name, units, v->label, sizeof v->label))
                v->label[0] = '\0';
        } else if ((entry[0] & ENTRY_IN_USE) && !(entry[0] & (ENTRY_BENIGN | ENTRY_SECONDARY)) &&
                   entry[0] != ENTRY_FILE && entry[0] != ENTRY_BITMAP) {
            unknown = true;                 /* a critical primary entry we don't know */
        }
    }
    bool bitmap_ok = err == 0 && valid_cluster(v, v->bitmap_cluster) &&
                     v->bitmap_size * 8 >= v->cluster_count;
    if (bitmap_ok) {
        v->bitmap = (struct extent){ .first = v->bitmap_cluster };
        struct node bitmap = { .data = v->bitmap, .size = v->bitmap_size };
        bitmap_ok = check_chain_length(v, &bitmap) == 0;
    }
    if (err == 0 && !bitmap_ok)
        v->free_clusters = 0;                   /* no bitmap: don't guess */
    if (err < 0) {
        volume_free(v);
        return err;
    }
    if (why == NULL && !dev->read_only) {
        if (!bitmap_ok)
            why = "its allocation bitmap is missing or damaged";
        else if (!upcase_ok)
            why = "its upcase table is missing or its checksum is wrong";
        else if (unknown)
            why = "its root directory has entries this driver doesn't know";
    }
    v->read_only = dev->read_only || why != NULL;
    *why_out = why;
    *out = v;
    return 0;
}

int exfat_mount(struct block_device *dev, struct filesystem **out)
{
    struct volume *v;
    const char *why;
    int err = volume_load(dev, false, &v, &why);
    if (err < 0)
        return err;
    if (why != NULL)
        klog_warn("exfat: %s: mounted read-only: %s", dev->name, why);
    struct filesystem *fs = kzalloc(sizeof *fs);
    if (fs == NULL) {
        volume_free(v);
        return -ENOMEM;
    }
    vfs_filesystem_init(fs, &exfat_ops, "exfat", v);
    fs->device = dev;
    fs->volume_serial = v->serial;
    fs->read_only = v->read_only;
    fs->ignore_case = true;
    /* Mounted means "in use", as for FAT: while it is, the device can't
     * be unregistered, repartitioned or formatted - a rescan of the disk
     * would otherwise free the partition device under this volume. */
    block_get_user(dev);
    *out = fs;
    return 0;
}

/* The repair's passes 1 to 3 (see "fsck and repair" above). */
static int repair_volume(struct volume *v, struct exfat_fsck_report *out, exfat_say_fn say,
                         void *context)
{
    if (out->media_failure) {
        strlcpy(out->refused, "the disk has reported media failures: copy it with 'image' "
                "first", sizeof out->refused);
        return 0;
    }
    if (out->not_understood > 0) {
        strlcpy(out->refused, "parts of it are damaged in ways Kovalen doesn't repair "
                "(listed above): nothing was changed", sizeof out->refused);
        return 0;
    }
    if (exfat_fsck_problems(out) == 0 && !out->marked_dirty)
        return 0;                               /* nothing to do: nothing written */
    if (v->fsck_stop != NULL && v->fsck_stop(v->fsck_stop_context))
        return -ECANCELED;                      /* stopped before a byte was written */
    v->dirty = out->marked_dirty;               /* already on the disk */
    int err = begin_change(v);
    struct exfat_fsck_report *fixing = kzalloc(sizeof *fixing);
    if (fixing == NULL)
        err = -ENOMEM;
    if (err == 0)
        err = fsck_pass(v, true, fixing, say, context);
    if (err == 0 && v->write_failed)
        err = -EIO;
    if (err == -ECANCELED) {
        /* Stopped at a safe step: what was fixed goes to the disk, the
         * mark stays (the next repair finishes it). */
        out->repaired = fixing->repaired;
        int synced = block_sync(v->dev);
        kfree(fixing);
        return synced < 0 ? synced : -ECANCELED;
    }
    if (err < 0) {
        kfree(fixing);
        return err;                             /* stays marked dirty */
    }
    out->repaired = fixing->repaired;
    /* Everything on the disk, then the flag and PercentInUse, from a
     * fresh count of the bitmap. */
    v->free_clusters = -1;
    count_free(v);
    err = exfat_sync_volume(v);
    /* And the check once more: anything left keeps it marked dirty. */
    if (err == 0) {
        err = fsck_pass(v, false, fixing, NULL, NULL);
        if (err == 0 && exfat_fsck_problems(fixing) == 0) {
            out->dirty_cleared = true;
        } else if (err == 0) {
            strlcpy(out->refused, "problems are left after the repair; the volume stays "
                    "marked dirty", sizeof out->refused);
            err = set_volume_dirty(v, true);
        }
    }
    kfree(fixing);
    return err;
}

int exfat_fsck_device(struct block_device *dev, bool repair, struct exfat_fsck_report *out,
                      exfat_say_fn say, void *context)
{
    return exfat_fsck_device_ex(dev, repair, out, say, context, NULL, NULL);
}

int exfat_fsck_device_ex(struct block_device *dev, bool repair, struct exfat_fsck_report *out,
                         exfat_say_fn say, void *context, bool (*stop)(void *stop_context),
                         void *stop_context)
{
    memset(out, 0, sizeof *out);
    if (repair && dev->read_only)
        return -EROFS;
    struct volume *v;
    const char *why;
    int err = volume_load(dev, repair, &v, &why);
    if (err < 0)
        return err;
    v->fsck_stop = stop;
    v->fsck_stop_context = stop_context;
    block_get_user(dev);
    if (repair && why != NULL) {
        /* Not even its tables are understood: nothing is read further. */
        strlcpy(out->refused, why, sizeof out->refused);
    } else {
        err = fsck_pass(v, false, out, say, context);
        if (err == 0 && repair)
            err = repair_volume(v, out, say, context);
    }
    block_put_user(dev);
    volume_free(v);
    return err;
}
