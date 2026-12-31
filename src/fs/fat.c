/*
 * fat.c - the FAT filesystem driver: FAT32, and the older FAT16 and FAT12
 * of small sticks and camera cards. See fat.h for the on-disk layout.
 *
 * All operations of one volume are serialised by the VFS (the filesystem
 * lock), so nothing in here needs its own locking. Disk access goes through
 * the block cache (block/block.c), so reading the same sector twice is
 * cheap and writes reach the disk a few seconds later (or at sync).
 *
 * ROBUSTNESS
 * A FAT volume can be damaged: by a crash, a bad USB stick, or another
 * operating system's bug. Every cluster number read from disk is checked
 * before it is used, every chain walk has an upper bound (a damaged FAT can
 * contain loops), and every error is passed back up as -EIO instead of
 * being trusted. The bound is the chain's own expected length, not the
 * volume's size: a file needs exactly size/cluster size clusters (rounded
 * up), a directory at most 2 MiB worth (the spec's 65536 entries). A chain
 * that goes on longer - a loop, or damage - is refused once, when the file
 * is opened (chain_check_length), so a crafted stick can't keep a thread
 * walking millions of FAT entries per read.
 *
 * Writes are ordered so that a crash at any point leaves at worst "lost
 * clusters" (space marked used that nobody owns), which fat_check() gives
 * back - never two files sharing data:
 *   - growing a file: allocate clusters, write data, then update the size.
 *     The block cache writes back in its own order (sorted by sector: the
 *     directory before the data), so "then" needs a barrier: until the
 *     data is on the disk, the entry in the cache keeps the size it had
 *     (node_store); the grown size is written after a sync of the data, at
 *     fsync, sync, unmount or the file's last close (sizes_settle). Before
 *     G5 the size could reach the disk first, and a power cut left a file
 *     whose end was whatever the clusters held before - another file's
 *     old bytes (found by fs/powercut_test.c);
 *   - deleting: remove the directory entry first, a barrier (the cache
 *     synced), then free the clusters;
 *   - creating: write the long-name entries first, the short entry last.
 * A write that FAILS (the disk full or refusing writes) gives back the
 * clusters it took and could not fill, and if the file's entry can't be
 * written, a first cluster it took too (finish_write): without a crash,
 * no failed write leaves even a lost cluster behind.
 *
 * TERMS USED BELOW
 *   cluster   allocation unit; clusters 2 .. max_cluster exist
 *   chain     the clusters of one file, linked through the FAT
 *   slot      a 32-byte directory entry; slot n of a directory is at byte
 *             n*32 of the directory's chain
 *   entry     a file or directory as seen in a listing: its short slot plus
 *             the long-name (LFN) slots before it
 *   node      an open file or directory (one per entry, shared by all the
 *             handles that have it open)
 */
#include "fs/fat.h"
#include "proc/cred.h"
#include "proc/accounts.h"
#include "block/block.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/unicode.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/time.h"
#include "lib/panic.h"

/* ---------------------------------------------------------- constants -- */

#define SECTOR          512u
#define FAT_MASK        0x0FFFFFFFu     /* only 28 bits are the cluster      */
#define FAT_EOC         0x0FFFFFFFu     /* what we write for "end of chain"  */
#define FAT_EOC_MIN     0x0FFFFFF8u     /* anything >= this ends a chain     */
#define FAT_BAD         0x0FFFFFF7u     /* a cluster marked unusable         */
#define FAT_MAX_CLUSTERS 0x0FFFFFF5u
#define FAT1_CLEAN      0x08000000u     /* in FAT[1]: "unmounted cleanly"    */
#define FAT1_NO_ERRORS  0x04000000u     /* in FAT[1]: "no disk errors"       */
#define FAT16_CLEAN     0x8000u         /* the same two bits on FAT16; FAT12 */
#define FAT16_NO_ERRORS 0x4000u         /* has none                          */

/*
 * Which FAT it is follows from the number of clusters alone (Microsoft's
 * rule; the "FAT12   " text in the boot sector means nothing): fewer than
 * 4085 is FAT12, fewer than 65525 FAT16, more FAT32. The FAT entries are
 * then 12, 16 or 32 bits wide. fat_get and fat_set translate FAT12/16's
 * end-of-chain (>= 0xFF8 / 0xFFF8) and bad-cluster (0xFF7 / 0xFFF7)
 * values to FAT32's, so everything above them works with one set.
 */
#define FAT12_MAX_CLUSTERS 4084u
#define FAT16_MAX_CLUSTERS 65524u
/* FAT12/16 keep the root directory in a fixed region between the FATs and
 * cluster 2, not in a cluster chain. It is called "cluster 1" here (a
 * number no real cluster has): v->root_cluster on such a volume. */
#define FIXED_ROOT      1u

#define ATTR_READ_ONLY  0x01
#define ATTR_HIDDEN     0x02
#define ATTR_SYSTEM     0x04
#define ATTR_VOLUME_ID  0x08
#define ATTR_DIRECTORY  0x10
#define ATTR_ARCHIVE    0x20
#define ATTR_LFN        0x0F            /* RO|HIDDEN|SYSTEM|VOLUME = LFN     */
#define ATTR_LFN_MASK   0x3F

#define CASE_LOWER_BASE 0x08            /* Windows NT: show the base lowercase */
#define CASE_LOWER_EXT  0x10            /* ... and the extension             */

#define SLOT_END        0x00            /* first name byte: no more entries  */
#define SLOT_FREE       0xE5            /* first name byte: deleted entry    */
#define LFN_LAST        0x40            /* in an LFN order byte              */
#define LFN_CHARS       13              /* UTF-16 characters per LFN entry   */
#define LFN_MAX_ENTRIES 20              /* 20 * 13 = 260 >= 255              */
#define NAME16_MAX      255             /* longest long name (UTF-16 units)  */

#define MAX_DIR_SLOTS   65536u          /* the FAT spec's directory limit    */
#define MAX_FILE_SIZE   0xFFFFFFFFu     /* 4 GiB - 1                         */
#define FREE_UNKNOWN    0xFFFFFFFFu
#define NO_SLOT         0xFFFFFFFFu     /* the root has no directory entry   */
#define END_OF_CHAIN    1               /* chain_get: the chain is shorter   */

#define FSINFO_LEAD     0x41615252u
#define FSINFO_STRUCT   0x61417272u
#define FSINFO_TRAIL    0xAA550000u

/* ------------------------------------------------------ on-disk records -- */

/* The BIOS Parameter Block at the start of the boot sector. */
struct fat_bpb {
    uint8_t  jump[3];
    char     oem[8];
    uint16_t bytes_per_sector;
    uint8_t  sectors_per_cluster;
    uint16_t reserved_sectors;
    uint8_t  fat_count;
    uint16_t root_entries;              /* 0 on FAT32                         */
    uint16_t total_sectors16;
    uint8_t  media;
    uint16_t fat_size16;                /* 0 on FAT32                         */
    uint16_t sectors_per_track;
    uint16_t heads;
    uint32_t hidden_sectors;            /* where the partition starts         */
    uint32_t total_sectors32;
    /* FAT32 part: */
    uint32_t fat_size32;                /* sectors per FAT                    */
    uint16_t ext_flags;                 /* bit 7: only one FAT is used        */
    uint16_t version;
    uint32_t root_cluster;
    uint16_t fsinfo_sector;
    uint16_t backup_boot_sector;
    uint8_t  reserved[12];
    uint8_t  drive_number;
    uint8_t  reserved1;
    uint8_t  boot_signature;            /* 0x29: the next three are valid     */
    uint32_t volume_id;
    char     volume_label[11];
    char     fs_type[8];                /* "FAT32   " (informational only)    */
} __attribute__((packed));
_Static_assert(sizeof(struct fat_bpb) == 90, "BPB layout");

/* The end of the BPB: on FAT32 at byte 64 (the fields above from
 * drive_number), on FAT12/16 at byte 36, where FAT32 has its own fields. */
struct fat_ebpb {
    uint8_t  drive_number;
    uint8_t  reserved1;
    uint8_t  boot_signature;            /* 0x29: the next three are valid     */
    uint32_t volume_id;
    char     volume_label[11];
    char     fs_type[8];                /* informational only                 */
} __attribute__((packed));
_Static_assert(sizeof(struct fat_ebpb) == 26, "extended BPB layout");
#define EBPB_FAT32      64
#define EBPB_FAT16      36

/* The FSInfo sector: a hint of how many clusters are free. */
struct fat_fsinfo {
    uint32_t lead_signature;
    uint8_t  reserved[480];
    uint32_t struct_signature;
    uint32_t free_count;                /* 0xFFFFFFFF = unknown               */
    uint32_t next_free;                 /* where to start looking             */
    uint8_t  reserved2[12];
    uint32_t trail_signature;
} __attribute__((packed));
_Static_assert(sizeof(struct fat_fsinfo) == 512, "FSInfo layout");

/* A short (8.3) directory entry. */
struct fat_dirent {
    uint8_t  name[11];                  /* "README  TXT": 8 + 3, space padded */
    uint8_t  attr;
    uint8_t  nt_case;                   /* CASE_LOWER_BASE / CASE_LOWER_EXT   */
    uint8_t  created_tenth;             /* 10 ms units, 0..199                */
    uint16_t created_time;
    uint16_t created_date;
    uint16_t accessed_date;
    uint16_t cluster_high;
    uint16_t modified_time;
    uint16_t modified_date;
    uint16_t cluster_low;
    uint32_t size;
} __attribute__((packed));
_Static_assert(sizeof(struct fat_dirent) == 32, "directory entry layout");

/* A long-name entry is 32 bytes too; its 13 UTF-16 characters are spread
 * over three places. We read it as raw bytes to stay clear of unaligned
 * packed-member pointers. */
#define LFN_ORDER     0
#define LFN_ATTR      11
#define LFN_CHECKSUM  13
static const uint8_t lfn_char_offset[LFN_CHARS] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };

/* ------------------------------------------------------ in-memory state -- */

/* A position in a chain: cluster number `index` (0 = first) is `cluster`.
 * Remembered so reading a file from start to end doesn't walk the FAT from
 * the beginning for every cluster. cluster == 0: not set. */
struct chain_pos {
    uint32_t index;
    uint32_t cluster;
};

/* Directories whose last found name a volume remembers (fat_volume.hints):
 * a path's lookups touch one directory per component, and a few deep is
 * enough for the folder being emptied and the folders above it. */
#define LOOKUP_HINTS 8

/* Who owns an entry, and its permission bits (see fill_info). */
struct fat_owner {
    uint32_t uid;
    uint32_t mode;
};

/* An open file or directory. */
struct fat_node {
    struct list_node link;              /* in volume->nodes                   */
    uint32_t         refs;              /* vfs_files using it                 */
    uint32_t         dir;               /* first cluster of its directory     */
    uint32_t         slot;              /* its short entry; NO_SLOT = root    */
    uint32_t         type;              /* FILE_TYPE_FILE / FILE_TYPE_DIR     */
    struct fat_dirent de;               /* a copy of its entry                */
    /* The size its entry says in the block cache - what the disk will
     * say, and what a power cut may leave. A file's entry gets a grown
     * size only once the data under it is on the disk (node_store,
     * sizes_settle): until then this is less than de.size. */
    uint32_t         disk_size;
    /* No file has it open, but its grown size could not be written yet
     * (the disk refused the sync at its last close): kept, refs 0, until a
     * sync can write it - after `disk retry`, say - or the unmount. */
    bool             kept;
    struct chain_pos pos;
    struct fat_owner owner;             /* by where it is (owner_below)       */
};

struct fat_volume {
    struct block_device *dev;
    bool     read_only;
    /* FAT stores no owners. A SYSTEM volume - one with Kovalen/Home - gets
     * them from WHERE things are (owner_below); any other belongs to
     * whoever is logged in. The two folders are known by their first
     * cluster, not their spelling (detect_layout): "KOVALEN/HOME" or an
     * 8.3 alias leads to the same place and the same rules. 0: none. */
    uint32_t kovalen_cluster, home_cluster, system_cluster;

    /* Where the last single-slot access (slot_read/slot_write) found its
     * directory's cluster: creating, renaming or deleting an entry touches
     * several neighbouring slots, and each used to walk the directory's
     * cluster chain from its start again - O(directory size) FAT lookups
     * per slot. With this, the next access continues from here. Forgotten
     * whenever a chain is cut or freed (fat_set), since `slot_pos` might
     * then point into clusters that are no longer this directory's.
     * Two directories (K521): removing a name also writes its folder's
     * own entry (the new modified time) in the folder above, and with one
     * the next removal walked the chain from its start again. The one
     * used longer ago is replaced. */
    uint32_t slot_dir[2];               /* 0: nothing remembered             */
    struct chain_pos slot_pos[2];
    uint8_t  slot_next;                 /* which is replaced next            */

    /* The same for the last listing (fat_readdir, K521): each entry used
     * to walk the directory's chain from its first cluster to its slot, so
     * listing n entries cost n^2/slots-per-cluster FAT lookups (5,000
     * files: the listing 11 times as long as for 1,000). Forgotten with
     * slot_dir. */
    uint32_t list_dir;                  /* 0: nothing remembered             */
    struct chain_pos list_pos;

    /* Where the last name found in each of a few directories starts
     * (dir_lookup_named, K431): the next lookup there reads on from it,
     * then from the start up to it. Deleting a folder's names in their
     * order (fs/tree.c, rm -r) finds each at once instead of reading
     * every slot before it - n deletes cost n, not n^2. */
    struct lookup_hint {
        bool     valid;
        uint32_t dir;
        uint32_t slot;                  /* an entry's first slot               */
        /* Where the scan that found it was in the folder's cluster chain
         * (chain_get's cursor), so the next lookup starts there instead
         * of walking the chain from its first cluster - else each lookup
         * still cost the folder's length / 128 (the tree test measured
         * 8-15 times for 5 times the files). Every FAT change but an
         * append forgets all hints (fat_set: a cluster freed, a link cut
         * or relinked), so the cursor names the chain as it is; chain_get
         * starts over from the first cluster if it is past the place. */
        struct chain_pos pos;
    } hints[LOOKUP_HINTS];
    uint32_t hint_next;                 /* the one replaced next (round robin) */
    uint64_t slots_read;                /* directory slots scanned (fat_steps) */
    uint64_t chain_steps;               /* links followed by chain_get (same)  */
    bool     was_dirty;                 /* not unmounted cleanly last time    */

    /* Geometry, from the boot sector. */
    uint32_t sectors_per_cluster;
    uint32_t cluster_size;              /* bytes                              */
    uint32_t reserved_sectors;
    uint32_t fat_count;
    uint32_t fat_size;                  /* sectors per FAT                    */
    uint32_t data_start;                /* sector of cluster 2                */
    uint32_t cluster_count;             /* clusters 2 .. cluster_count + 1    */
    uint32_t max_cluster;
    uint32_t root_cluster;
    uint32_t fsinfo_sector;             /* 0 = none                           */
    uint32_t fat_bits;                  /* 12, 16 or 32                       */
    uint32_t root_start;                /* FAT12/16: the fixed root's sector  */
    uint32_t root_slots;                /* FAT12/16: its entries; 0 on FAT32  */
    bool     mirror;                    /* write every FAT copy               */
    uint32_t active_fat;                /* without mirroring: the one in use  */
    char     label[12];
    uint32_t serial;                /* the BPB's volume ID (fs->volume_serial) */

    /* Free space bookkeeping (FSInfo). */
    uint32_t free_count;                /* FREE_UNKNOWN until counted         */
    uint32_t next_free;
    bool     fsinfo_dirty;
    /* The system disk keeps its last clusters for root and the services
     * (fat_reserve_for_system; audit 9, K1011), as ext4 keeps its
     * reserved blocks: a person filling it can't stop the security
     * store, the logs or root's saves. 0 elsewhere. */
    uint32_t root_reserve;

    /* One sector of the FAT, cached (FAT access is very frequent). */
    uint8_t  window[SECTOR];
    uint32_t window_sector;             /* sector within the FAT              */
    bool     window_valid;
    bool     window_dirty;

    uint8_t  io[SECTOR];                /* scratch for partial-sector I/O     */
    uint8_t *zero;                      /* cluster_size zero bytes            */
    uint16_t name16[LFN_MAX_ENTRIES * LFN_CHARS + 1];   /* long name scratch  */

    struct list_node nodes;             /* open nodes                         */
};

static struct fat_volume *volume_of(struct filesystem *fs) { return fs->data; }

/* ----------------------------------------------------------- utilities -- */

static uint32_t entry_cluster(const struct fat_dirent *d)
{
    return ((uint32_t)d->cluster_high << 16) | d->cluster_low;
}

static void set_entry_cluster(struct fat_dirent *d, uint32_t cluster)
{
    d->cluster_high = (uint16_t)(cluster >> 16);
    d->cluster_low = (uint16_t)cluster;
}

static bool valid_cluster(const struct fat_volume *v, uint32_t cluster)
{
    return cluster >= 2 && cluster <= v->max_cluster;
}

static uint64_t cluster_sector(const struct fat_volume *v, uint32_t cluster)
{
    return v->data_start + (uint64_t)(cluster - 2) * v->sectors_per_cluster;
}

/*
 * A directory entry's first cluster, used as a directory. 0 if the entry
 * can't be a directory's start: on a damaged or hostile disk the value is
 * anything at all, and following it would read random sectors as
 * directory entries (or, for 0, silently treat the entry as an alias of
 * the root - a loop that `rm -r` would happily descend into forever).
 * Callers turn 0 into -EIO.
 */
static uint32_t dir_cluster(const struct fat_volume *v, const struct fat_dirent *d)
{
    uint32_t c = entry_cluster(d);
    return valid_cluster(v, c) ? c : 0;
}

/* The same for a ".." entry, where 0 is the defined way to say "the root".
 * Only ".." may say that. */
static uint32_t dotdot_cluster(const struct fat_volume *v, const struct fat_dirent *d)
{
    uint32_t c = entry_cluster(d);
    return c == 0 ? v->root_cluster : valid_cluster(v, c) ? c : 0;
}

/* A sub-directory entry found while walking a path: it must name a real
 * cluster, and never the root (that would make the tree a loop). */
static int subdir_cluster(const struct fat_volume *v, const struct fat_dirent *d,
                          uint32_t *out)
{
    uint32_t c = dir_cluster(v, d);
    if (c == 0 || c == v->root_cluster)
        return -EIO;
    *out = c;
    return 0;
}

static uint32_t clusters_for(const struct fat_volume *v, uint64_t bytes)
{
    return (uint32_t)((bytes + v->cluster_size - 1) / v->cluster_size);
}

/*
 * The most clusters a chain may have: a file's size says how many it
 * needs; a directory has no size, but none may hold more than the FAT
 * spec's 65536 entries. fat_open refuses a longer chain, fat_check
 * reports one as too long (and cuts it).
 */
static uint32_t chain_limit(const struct fat_volume *v, bool is_dir, uint32_t size)
{
    return is_dir ? MAX_DIR_SLOTS * 32 / v->cluster_size : clusters_for(v, size);
}

static char ascii_upper(char c) { return c >= 'a' && c <= 'z' ? (char)(c - 32) : c; }
static char ascii_lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

/* Same name? FAT is case-insensitive (for ASCII letters, like Windows'
 * table for the common case). `b` has length `b_length`. */
static bool name_equal(const char *a, const char *b, size_t b_length)
{
    size_t i;
    for (i = 0; i < b_length; i++) {
        if (a[i] == '\0' || ascii_upper(a[i]) != ascii_upper(b[i]))
            return false;
    }
    return a[i] == '\0';
}

/* -------------------------------------------------------------- time -- */

#define FAT_EPOCH 315532800             /* 1980-01-01 00:00:00               */

static void fat_now(uint16_t *date, uint16_t *time, uint8_t *tenth)
{
    int64_t now;
    if (!time_now(&now) || now < FAT_EPOCH)
        now = FAT_EPOCH;
    struct date_time dt;
    time_from_unix(now, &dt);
    if (dt.year > 2107) {                   /* FAT dates end in 2107 */
        dt.year = 2107; dt.month = 12; dt.day = 31;
        dt.hour = 23; dt.minute = 59; dt.second = 58;
    }
    *date = (uint16_t)(((dt.year - 1980) << 9) | (dt.month << 5) | dt.day);
    *time = (uint16_t)((dt.hour << 11) | (dt.minute << 5) | (dt.second / 2));
    if (tenth != NULL)
        *tenth = (uint8_t)((dt.second % 2) * 100);
}

static int64_t fat_to_unix(uint16_t date, uint16_t time)
{
    if (date == 0)
        return 0;
    struct date_time dt = {
        .year = 1980 + (date >> 9), .month = (uint8_t)((date >> 5) & 15),
        .day = (uint8_t)(date & 31), .hour = (uint8_t)(time >> 11),
        .minute = (uint8_t)((time >> 5) & 63), .second = (uint8_t)((time & 31) * 2),
    };
    return time_is_valid(&dt) ? time_to_unix(&dt) : 0;
}

/* `seconds` + `ns` as a FAT date, time (2 s steps) and 10 ms count (the
 * odd second and the hundredths, 0-199): false if FAT can't hold it
 * (before 1980 or after 2107). */
static bool fat_stamp(int64_t seconds, uint32_t ns, uint16_t *date, uint16_t *time,
                      uint8_t *tenth)
{
    if (seconds < FAT_EPOCH)
        return false;
    struct date_time dt;
    time_from_unix(seconds, &dt);
    if (dt.year > 2107)
        return false;
    *date = (uint16_t)(((dt.year - 1980) << 9) | (dt.month << 5) | dt.day);
    *time = (uint16_t)((dt.hour << 11) | (dt.minute << 5) | (dt.second / 2));
    *tenth = (uint8_t)((dt.second % 2) * 100 + ns / 10000000u);
    return true;
}

static void touch_modified(struct fat_dirent *d)
{
    uint16_t date, time;
    fat_now(&date, &time, NULL);
    d->modified_date = d->accessed_date = date;
    d->modified_time = time;
}

/* ------------------------------------------------------------- the FAT -- */

static uint64_t fat_copy_sector(const struct fat_volume *v, uint32_t copy, uint32_t sector)
{
    return v->reserved_sectors + (uint64_t)copy * v->fat_size + sector;
}

/* Write the cached FAT sector to every FAT copy in use. One copy failing is
 * survivable (the other still has the data); all failing is an error. */
static int window_flush(struct fat_volume *v)
{
    if (!v->window_dirty)
        return 0;
    uint32_t written = 0;
    for (uint32_t copy = 0; copy < v->fat_count; copy++) {
        if (!v->mirror && copy != v->active_fat)
            continue;
        if (block_write(v->dev, fat_copy_sector(v, copy, v->window_sector), 1, v->window) == 0)
            written++;
        else
            klog_warn("fat: can't write FAT #%u, sector %u", copy + 1, v->window_sector);
    }
    if (written == 0)
        return -EIO;
    v->window_dirty = false;
    return 0;
}

/* Make FAT sector `sector` the cached one. If the first copy can't be read,
 * try the others: that is what the second copy is for. */
static int window_load(struct fat_volume *v, uint32_t sector)
{
    if (v->window_valid && v->window_sector == sector)
        return 0;
    int err = window_flush(v);
    if (err < 0)
        return err;
    v->window_valid = false;
    for (uint32_t i = 0; i < v->fat_count; i++) {
        uint32_t copy = v->mirror ? i : v->active_fat;
        if (block_read(v->dev, fat_copy_sector(v, copy, sector), 1, v->window) == 0) {
            v->window_sector = sector;
            v->window_valid = true;
            return 0;
        }
        if (!v->mirror)
            break;
    }
    return -EIO;
}

/* One byte of the FAT, `byte` bytes from its start (FAT12's entries are
 * read and written a byte at a time: 1.5 bytes each, so an entry can
 * begin in one sector and end in the next). */
static int fat_byte_get(struct fat_volume *v, uint32_t byte, uint8_t *value)
{
    int err = window_load(v, byte / SECTOR);
    if (err == 0)
        *value = v->window[byte % SECTOR];
    return err;
}

static int fat_byte_set(struct fat_volume *v, uint32_t byte, uint8_t value)
{
    int err = window_load(v, byte / SECTOR);
    if (err == 0) {
        v->window[byte % SECTOR] = value;
        v->window_dirty = true;
    }
    return err;
}

/* Raw FAT entry `index` (no checks: also used for entries 0 and 1), as
 * wide as the volume's entries: 32 (of which 28 are used), 16 or 12 bits.
 * FAT12 packs two entries into three bytes: an even entry is the low 12
 * bits of its two bytes, an odd one the high 12. */
static int fat_raw_get(struct fat_volume *v, uint32_t index, uint32_t *value)
{
    if (v->fat_bits == 32) {
        uint64_t byte = (uint64_t)index * 4;
        int err = window_load(v, (uint32_t)(byte / SECTOR));
        if (err < 0)
            return err;
        memcpy(value, v->window + byte % SECTOR, 4);
        return 0;
    }
    uint32_t byte = v->fat_bits == 16 ? index * 2 : index + index / 2;
    uint8_t low = 0, high = 0;
    int err = fat_byte_get(v, byte, &low);
    if (err == 0)
        err = fat_byte_get(v, byte + 1, &high);
    if (err < 0)
        return err;
    uint32_t pair = (uint32_t)low | (uint32_t)high << 8;
    if (v->fat_bits == 12)
        pair = (index & 1) ? pair >> 4 : pair & 0xFFF;
    *value = pair;
    return 0;
}

static int fat_raw_set(struct fat_volume *v, uint32_t index, uint32_t value)
{
    if (v->fat_bits == 32) {
        uint64_t byte = (uint64_t)index * 4;
        int err = window_load(v, (uint32_t)(byte / SECTOR));
        if (err < 0)
            return err;
        memcpy(v->window + byte % SECTOR, &value, 4);
        v->window_dirty = true;
        return 0;
    }
    if (v->fat_bits == 16) {
        int err = fat_byte_set(v, index * 2, (uint8_t)value);
        return err < 0 ? err : fat_byte_set(v, index * 2 + 1, (uint8_t)(value >> 8));
    }
    /* FAT12: keep the neighbouring entry's half of the shared byte. */
    uint32_t byte = index + index / 2;
    uint8_t low = 0, high = 0;
    int err = fat_byte_get(v, byte, &low);
    if (err == 0)
        err = fat_byte_get(v, byte + 1, &high);
    if (err < 0)
        return err;
    value &= 0xFFF;
    if (index & 1) {
        low = (uint8_t)((low & 0x0F) | (value << 4));
        high = (uint8_t)(value >> 4);
    } else {
        low = (uint8_t)value;
        high = (uint8_t)((high & 0xF0) | (value >> 8));
    }
    err = fat_byte_set(v, byte, low);
    return err < 0 ? err : fat_byte_set(v, byte + 1, high);
}

/* The bits of an entry that hold the cluster number. */
static uint32_t fat_mask(const struct fat_volume *v)
{
    return v->fat_bits == 32 ? FAT_MASK : v->fat_bits == 16 ? 0xFFFFu : 0xFFFu;
}

/* The FAT entry of cluster c: 0 (free), the next cluster, FAT_BAD, or
 * >= FAT_EOC_MIN - FAT12/16's own values are translated to these. */
static int fat_get(struct fat_volume *v, uint32_t cluster, uint32_t *next)
{
    if (!valid_cluster(v, cluster))
        return -EIO;
    uint32_t raw;
    int err = fat_raw_get(v, cluster, &raw);
    if (err < 0)
        return err;
    uint32_t mask = fat_mask(v);
    raw &= mask;
    if (v->fat_bits != 32 && raw >= mask - 7)
        raw = FAT_EOC;                      /* 0xFF8..0xFFF, 0xFFF8..0xFFFF */
    else if (v->fat_bits != 32 && raw == mask - 8)
        raw = FAT_BAD;                      /* 0xFF7, 0xFFF7 */
    *next = raw;
    return 0;
}

/* Set the FAT entry of cluster c (0, a cluster, FAT_EOC or FAT_BAD). On
 * FAT32 the top 4 bits are reserved: keep them. */
static int fat_set(struct fat_volume *v, uint32_t cluster, uint32_t value)
{
    if (!valid_cluster(v, cluster))
        return -EIO;
    uint32_t old;
    int err = fat_get(v, cluster, &old);
    if (err < 0)
        return err;
    /* A cluster freed, or an existing link changed (a chain cut or
     * relinked): a remembered chain position may now be stale. Plain
     * appends (end-of-chain -> link) and allocations keep it valid. */
    value &= FAT_MASK;
    if (value == 0 || valid_cluster(v, old)) {
        v->slot_dir[0] = v->slot_dir[1] = 0;
        v->list_dir = 0;
        /* The same for the lookup hints: a freed directory's cluster may
         * become another directory's, where the slot is no entry's start. */
        for (size_t i = 0; i < LOOKUP_HINTS; i++)
            v->hints[i].valid = false;
    }
    uint32_t mask = fat_mask(v);
    if (v->fat_bits == 32) {
        uint32_t raw;
        err = fat_raw_get(v, cluster, &raw);
        return err < 0 ? err : fat_raw_set(v, cluster, (raw & ~FAT_MASK) | value);
    }
    if (value >= FAT_EOC_MIN)
        value = mask;                       /* end of chain: 0xFFF / 0xFFFF */
    else if (value == FAT_BAD)
        value = mask - 8;
    else if (value > mask)
        return -EIO;                        /* can't be: valid clusters fit */
    return fat_raw_set(v, cluster, value);
}

/* The "unmounted cleanly" and "no disk errors" bits of FAT[1]; 0 on FAT12,
 * which has none. */
static uint32_t fat1_clean_bit(const struct fat_volume *v)
{
    return v->fat_bits == 32 ? FAT1_CLEAN : v->fat_bits == 16 ? FAT16_CLEAN : 0;
}

static uint32_t fat1_no_errors_bit(const struct fat_volume *v)
{
    return v->fat_bits == 32 ? FAT1_NO_ERRORS : v->fat_bits == 16 ? FAT16_NO_ERRORS : 0;
}

/* Was the volume unmounted cleanly? FAT12 can't say: it always was. */
static int volume_clean(struct fat_volume *v, bool *clean)
{
    *clean = true;
    if (fat1_clean_bit(v) == 0)
        return 0;
    uint32_t fat1;
    int err = fat_raw_get(v, 1, &fat1);
    if (err == 0)
        *clean = fat1 & fat1_clean_bit(v);
    return err;
}

static int zero_cluster(struct fat_volume *v, uint32_t cluster)
{
    return block_write(v->dev, cluster_sector(v, cluster), v->sectors_per_cluster, v->zero);
}

/*
 * Allocate a free cluster, mark it end-of-chain and (if `previous` isn't 0)
 * link it after `previous`. With `zero`, its contents are cleared first
 * (directories must start empty).
 */
static int count_free(struct fat_volume *v);

/* May the caller take clusters kept for the system (root_reserve)? Root
 * and the service accounts (uid below the people's), never an agent. */
static bool may_use_reserve(void)
{
    struct cred me = cred_current();
    return me.agent == 0 && me.uid < ACCOUNT_FIRST_UID;
}

static int alloc_cluster(struct fat_volume *v, uint32_t previous, bool zero, uint32_t *out)
{
    if (v->free_count == 0)
        return -ENOSPC;
    if (v->root_reserve > 0 && !may_use_reserve()) {
        if (v->free_count == FREE_UNKNOWN) {
            int err = count_free(v);
            if (err < 0)
                return err;
        }
        if (v->free_count <= v->root_reserve)
            return -ENOSPC;
    }
    uint32_t c = valid_cluster(v, v->next_free) ? v->next_free : 2;
    uint32_t value = 1;
    for (uint32_t tried = 0; tried < v->cluster_count; tried++) {
        int err = fat_get(v, c, &value);
        if (err < 0)
            return err;
        if (value == 0)
            break;
        c = c == v->max_cluster ? 2 : c + 1;
    }
    if (value != 0) {
        v->free_count = 0;                 /* we looked everywhere */
        v->fsinfo_dirty = true;
        return -ENOSPC;
    }
    int err = zero ? zero_cluster(v, c) : 0;
    if (err == 0)
        err = fat_set(v, c, FAT_EOC);
    if (err == 0 && previous != 0) {
        err = fat_set(v, previous, c);
        if (err < 0)
            fat_set(v, c, 0);              /* undo; best effort */
    }
    if (err < 0)
        return err;
    if (v->free_count != FREE_UNKNOWN)
        v->free_count--;
    v->next_free = c == v->max_cluster ? 2 : c + 1;
    v->fsinfo_dirty = true;
    *out = c;
    return 0;
}

/* Free a whole chain. Stops at anything that isn't a valid link, and can't
 * loop forever: a freed cluster reads as 0, which ends the walk. */
static int free_chain(struct fat_volume *v, uint32_t first)
{
    uint32_t c = first;
    for (uint32_t n = 0; n < v->cluster_count && valid_cluster(v, c); n++) {
        uint32_t next;
        int err = fat_get(v, c, &next);
        if (err == 0 && next == 0)
            break;                          /* already free: chain was broken */
        if (err == 0)
            err = fat_set(v, c, 0);
        if (err < 0)
            return err;
        if (v->free_count != FREE_UNKNOWN)
            v->free_count++;
        if (c < v->next_free)
            v->next_free = c;
        v->fsinfo_dirty = true;
        if (next >= FAT_EOC_MIN || next == FAT_BAD)
            break;
        c = next;
    }
    return 0;
}

/*
 * Find cluster `index` of the chain starting at `first`, moving *pos.
 * Returns 0, END_OF_CHAIN (the chain has fewer clusters; *pos is left on
 * the last one) or -EIO (a broken chain).
 */
static int chain_get(struct fat_volume *v, uint32_t first, struct chain_pos *pos,
                     uint32_t index, uint32_t *out)
{
    if (first == 0)
        return END_OF_CHAIN;
    if (!valid_cluster(v, first))
        return -EIO;
    if (pos->cluster == 0 || index < pos->index) {
        pos->index = 0;
        pos->cluster = first;
    }
    while (pos->index < index) {
        uint32_t next;
        v->chain_steps++;
        int err = fat_get(v, pos->cluster, &next);
        if (err < 0)
            return err;
        if (next >= FAT_EOC_MIN)
            return END_OF_CHAIN;
        if (!valid_cluster(v, next) || pos->index + 1 > v->cluster_count)
            return -EIO;
        pos->cluster = next;
        pos->index++;
    }
    *out = pos->cluster;
    return 0;
}

/* The last cluster of a directory's chain. */
static int dir_chain_last(struct fat_volume *v, uint32_t first, uint32_t *out)
{
    struct chain_pos pos = { 0, 0 };
    uint32_t c;
    int r = chain_get(v, first, &pos, chain_limit(v, true, 0), &c);
    if (r < 0)
        return r;
    if (r == 0)
        return -EIO;                        /* longer than any directory: a loop */
    *out = pos.cluster;
    return 0;
}

/*
 * Does the chain at `first` end within `limit` clusters (chain_limit)?
 * 0, or -EIO if it goes on: a loop, or more clusters than the file can
 * use. A link to a free or invalid cluster ends the walk without an
 * error - reading fails there, as it always did - since such a chain
 * can't loop. At most `limit` + 1 FAT lookups.
 */
static int chain_check_length(struct fat_volume *v, uint32_t first, uint32_t limit)
{
    uint32_t c = first;
    for (uint32_t n = 0; valid_cluster(v, c); n++) {
        if (n == limit)
            return -EIO;
        uint32_t next;
        int err = fat_get(v, c, &next);
        if (err < 0)
            return err;
        if (next >= FAT_EOC_MIN)
            break;
        c = next;
    }
    return 0;
}

/*
 * Make the chain at *first at least `count` clusters long (allocating the
 * first cluster too if *first is 0). On -ENOSPC, *have says how many
 * clusters it has now.
 */
static int chain_extend(struct fat_volume *v, uint32_t *first, struct chain_pos *pos,
                        uint32_t count, bool zero, uint32_t *have)
{
    *have = 0;
    if (count == 0)
        return 0;
    if (*first == 0) {
        uint32_t c;
        int err = alloc_cluster(v, 0, zero, &c);
        if (err < 0)
            return err;
        *first = c;
        pos->index = 0;
        pos->cluster = c;
    }
    uint32_t c;
    int r = chain_get(v, *first, pos, count - 1, &c);
    if (r < 0)
        return r;
    while (r == END_OF_CHAIN && pos->index < count - 1) {
        int err = alloc_cluster(v, pos->cluster, zero, &c);
        if (err < 0) {
            *have = pos->index + 1;
            return err;
        }
        pos->cluster = c;
        pos->index++;
    }
    *have = count;
    return 0;
}

/* ------------------------------------------------------------- FSInfo -- */

static int fsinfo_write(struct fat_volume *v)
{
    if (!v->fsinfo_dirty || v->fsinfo_sector == 0 || v->read_only)
        return 0;
    struct fat_fsinfo *info = (struct fat_fsinfo *)v->io;
    int err = block_read(v->dev, v->fsinfo_sector, 1, info);
    if (err < 0)
        return err;
    if (info->lead_signature != FSINFO_LEAD || info->struct_signature != FSINFO_STRUCT) {
        memset(info, 0, sizeof *info);      /* rebuild a damaged one */
        info->lead_signature = FSINFO_LEAD;
        info->struct_signature = FSINFO_STRUCT;
        info->trail_signature = FSINFO_TRAIL;
    }
    info->free_count = v->free_count;
    info->next_free = v->next_free;
    err = block_write(v->dev, v->fsinfo_sector, 1, info);
    if (err == 0)
        v->fsinfo_dirty = false;
    return err;
}

/* FSInfo's free count as the disk itself holds it (past the cache), or
 * FREE_UNKNOWN when it can't be read or there is no FSInfo. */
static uint32_t fsinfo_on_disk(struct fat_volume *v)
{
    if (v->fsinfo_sector == 0)
        return FREE_UNKNOWN;
    struct block_device *disk = v->dev->parent != NULL ? v->dev->parent : v->dev;
    uint64_t at = (v->dev->parent != NULL ? v->dev->start : 0) + v->fsinfo_sector;
    const struct fat_fsinfo *info = (const struct fat_fsinfo *)v->io;
    if (block_read_device(disk, at, 1, v->io) < 0 || info->lead_signature != FSINFO_LEAD ||
        info->struct_signature != FSINFO_STRUCT)
        return FREE_UNKNOWN;
    return info->free_count;
}

/* Count free clusters by reading the whole FAT: the count in memory only.
 * Looking (df, statfs) writes nothing; FSInfo gets the count when the
 * volume is next changed (a read-write mount that doesn't trust FSInfo
 * has marked it for rewriting already: see fat_mount). */
static int count_free(struct fat_volume *v)
{
    uint32_t free = 0;
    for (uint32_t c = 2; c <= v->max_cluster; c++) {
        uint32_t value;
        int err = fat_get(v, c, &value);
        if (err < 0)
            return err;
        free += value == 0;
    }
    v->free_count = free;
    return 0;
}

/* ------------------------------------------------------ directory slots -- */

/* Is `dir` FAT12/16's fixed root directory? */
static bool is_fixed_root(const struct fat_volume *v, uint32_t dir)
{
    return v->root_slots != 0 && dir == FIXED_ROOT;
}

/* Where is `slot` of directory `dir` on disk? -EIO past the end of its
 * chain or of a fixed root directory. */
static int slot_locate(struct fat_volume *v, uint32_t dir, struct chain_pos *pos,
                       uint32_t slot, uint64_t *sector, uint32_t *offset)
{
    uint64_t byte = (uint64_t)slot * 32;
    if (is_fixed_root(v, dir)) {
        if (slot >= v->root_slots)
            return -EIO;
        *sector = v->root_start + byte / SECTOR;
        *offset = (uint32_t)(byte % SECTOR);
        return 0;
    }
    uint32_t c;
    int r = chain_get(v, dir, pos, (uint32_t)(byte / v->cluster_size), &c);
    if (r != 0)
        return r < 0 ? r : -EIO;
    uint32_t inside = (uint32_t)(byte % v->cluster_size);
    *sector = cluster_sector(v, c) + inside / SECTOR;
    *offset = inside % SECTOR;
    return 0;
}

/* slot_locate for single accesses, continuing from the remembered
 * position when it is one of the last two directories (fat_volume.slot_pos). */
static int slot_locate_cached(struct fat_volume *v, uint32_t dir, uint32_t slot,
                              uint64_t *sector, uint32_t *offset)
{
    unsigned i = v->slot_dir[0] == dir ? 0 : v->slot_dir[1] == dir ? 1 : 2;
    if (i == 2) {
        i = v->slot_next;
        v->slot_dir[i] = dir;
        v->slot_pos[i] = (struct chain_pos){ 0, 0 };
    }
    v->slot_next = (uint8_t)(1 - i);     /* the other is the older now */
    int err = slot_locate(v, dir, &v->slot_pos[i], slot, sector, offset);
    if (err < 0)
        v->slot_dir[i] = 0;             /* don't keep a failed walk */
    return err;
}

/*
 * A lookup hint must stay an entry's first slot: then a scan that starts
 * there sees every entry from it on whole (a long name with its short
 * entry), as a scan from the directory's start does. Freeing slots keeps
 * that (a free slot is no part of a run); a run written from the hint on
 * starts at or after it. Only something written BEFORE it - a new run
 * that may reach over it, an end marker, a changed entry - might not, so
 * that forgets the hint (rare in the cases it is for: emptying a folder).
 */
static void hints_note_write(struct fat_volume *v, uint32_t dir, uint32_t slot,
                             const void *entry)
{
    if (((const uint8_t *)entry)[0] == SLOT_FREE)
        return;
    for (size_t i = 0; i < LOOKUP_HINTS; i++)
        if (v->hints[i].valid && v->hints[i].dir == dir && slot < v->hints[i].slot)
            v->hints[i].valid = false;
}

static int slot_write(struct fat_volume *v, uint32_t dir, uint32_t slot, const void *entry)
{
    hints_note_write(v, dir, slot, entry);
    uint64_t sector;
    uint32_t offset;
    int err = slot_locate_cached(v, dir, slot, &sector, &offset);
    if (err == 0)
        err = block_read(v->dev, sector, 1, v->io);
    if (err == 0) {
        memcpy(v->io + offset, entry, 32);
        err = block_write(v->dev, sector, 1, v->io);
    }
    return err;
}

static int slot_read(struct fat_volume *v, uint32_t dir, uint32_t slot, struct fat_dirent *out)
{
    uint64_t sector;
    uint32_t offset;
    int err = slot_locate_cached(v, dir, slot, &sector, &offset);
    if (err == 0)
        err = block_read(v->dev, sector, 1, v->io);
    if (err == 0)
        memcpy(out, v->io + offset, 32);
    return err;
}

static int slot_mark_free(struct fat_volume *v, uint32_t dir, uint32_t slot)
{
    struct fat_dirent d;
    int err = slot_read(v, dir, slot, &d);
    if (err == 0) {
        d.name[0] = SLOT_FREE;
        err = slot_write(v, dir, slot, &d);
    }
    return err;
}

/* Reading a directory slot by slot, one sector at a time. */
struct dir_scan {
    struct fat_volume *v;
    uint32_t          dir;
    struct chain_pos  pos;
    uint32_t          slot;             /* the next slot                      */
    uint64_t          loaded;           /* sector in `sector`; UINT64_MAX none */
    uint8_t           sector[SECTOR];
};

static void scan_start(struct dir_scan *s, struct fat_volume *v, uint32_t dir, uint32_t slot)
{
    s->v = v;
    s->dir = dir;
    s->pos = (struct chain_pos){ 0, 0 };
    s->slot = slot;
    s->loaded = UINT64_MAX;
}

/* The next raw slot: 1 (*d points into the scan's buffer), 0 at the end of
 * the directory's chain, or an error. */
static int scan_raw(struct dir_scan *s, struct fat_dirent **d, uint32_t *slot_out)
{
    if (s->slot >= MAX_DIR_SLOTS || (is_fixed_root(s->v, s->dir) && s->slot >= s->v->root_slots))
        return 0;
    uint64_t sector;
    uint32_t offset;
    s->v->slots_read++;                 /* (the volume's lock is held) */
    int r = slot_locate(s->v, s->dir, &s->pos, s->slot, &sector, &offset);
    if (r < 0) {
        /* slot_locate turns END_OF_CHAIN into -EIO; tell them apart. */
        uint32_t c;
        if (chain_get(s->v, s->dir, &s->pos,
                      (uint32_t)((uint64_t)s->slot * 32 / s->v->cluster_size), &c) == END_OF_CHAIN)
            return 0;
        return r;
    }
    if (sector != s->loaded) {
        int err = block_read(s->v->dev, sector, 1, s->sector);
        if (err < 0)
            return err;
        s->loaded = sector;
    }
    *d = (struct fat_dirent *)(s->sector + offset);
    *slot_out = s->slot++;
    return 1;
}

/* A file or directory found in a directory. */
struct fat_entry {
    uint32_t dir;                       /* the directory it is in             */
    uint32_t slot;                      /* its short entry                    */
    uint32_t first_slot;                /* its first LFN slot (= slot if none) */
    struct fat_dirent de;
};

static uint8_t short_checksum(const uint8_t name[11])
{
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++)
        sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + name[i]);
    return sum;
}

static bool is_dot_entry(const struct fat_dirent *d)
{
    return d->name[0] == '.' &&
           (memcmp(d->name + 1, "          ", 10) == 0 ||
            (d->name[1] == '.' && memcmp(d->name + 2, "         ", 9) == 0));
}

/*
 * One byte of a short name as text. The bytes come straight from the disk,
 * and a hostile (or merely broken) disk can contain anything: a '/' would
 * make the name look like a path, a '.' could build "." or ".." (so that
 * `rm -r` walks UP the tree), control bytes would garble the console.
 * Every such byte becomes '_'; bytes >= 0x80 are in an unknown OEM code
 * page and become '?'.
 */
static char short_name_char(uint8_t c)
{
    if (c >= 0x80)
        return '?';
    if (c < 0x20 || c == 0x7F || c == '/' || c == '\\' || c == '.')
        return '_';
    return (char)c;
}

/* "README  TXT" -> "README.TXT" (or "readme.txt" with the NT case bits). */
static void short_name_text(const struct fat_dirent *d, char out[13])
{
    size_t n = 0;
    int base_end = 8, ext_end = 11;
    while (base_end > 0 && d->name[base_end - 1] == ' ')
        base_end--;
    while (ext_end > 8 && d->name[ext_end - 1] == ' ')
        ext_end--;
    if (base_end == 0)
        out[n++] = '_';                     /* invalid empty base: not "" */
    for (int i = 0; i < base_end; i++) {
        uint8_t c = d->name[i];
        if (i == 0 && c == 0x05)
            c = 0xE5;                       /* 0x05 stands for a real 0xE5 */
        char ch = short_name_char(c);
        out[n++] = (d->nt_case & CASE_LOWER_BASE) ? ascii_lower(ch) : ch;
    }
    if (ext_end > 8) {
        out[n++] = '.';
        for (int i = 8; i < ext_end; i++) {
            char ch = short_name_char(d->name[i]);
            out[n++] = (d->nt_case & CASE_LOWER_EXT) ? ascii_lower(ch) : ch;
        }
    }
    out[n] = '\0';
}

/* Is a long name read from disk usable as one path component? */
static bool long_name_is_safe(const char *name)
{
    if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return false;
    for (const char *p = name; *p != '\0'; p++)
        if ((uint8_t)*p < 0x20 || *p == 0x7F || *p == '/' || *p == '\\')
            return false;
    return true;
}

/*
 * The next file or directory in a scan: skips deleted slots, the volume
 * label and "." / "..", and puts long-name pieces together. With `name`
 * (FILE_NAME_MAX bytes) it gets the name: the long name if there is a
 * valid one, otherwise the short name. Returns 1, 0 (end) or an error.
 */
static int scan_entry(struct dir_scan *s, struct fat_entry *e, char *name)
{
    struct fat_volume *v = s->v;
    int lfn_next = -1;          /* next LFN order expected; -1 = none, 0 = complete */
    uint8_t lfn_sum = 0;
    uint32_t lfn_count = 0, lfn_first = 0;
    for (;;) {
        struct fat_dirent *d;
        uint32_t slot;
        int r = scan_raw(s, &d, &slot);
        if (r <= 0)
            return r;
        const uint8_t *raw = (const uint8_t *)d;
        if (d->name[0] == SLOT_END)
            return 0;
        if (d->name[0] == SLOT_FREE) {
            lfn_next = -1;
            continue;
        }
        if ((d->attr & ATTR_LFN_MASK) == ATTR_LFN) {
            uint32_t order = raw[LFN_ORDER] & 0x1F;
            if (raw[LFN_ORDER] & LFN_LAST) {
                if (order == 0 || order > LFN_MAX_ENTRIES) {
                    lfn_next = -1;
                    continue;
                }
                lfn_count = order;
                lfn_sum = raw[LFN_CHECKSUM];
                lfn_first = slot;
                v->name16[order * LFN_CHARS] = 0;
            } else if (lfn_next <= 0 || order != (uint32_t)lfn_next ||
                       raw[LFN_CHECKSUM] != lfn_sum) {
                lfn_next = -1;              /* out of sequence: ignore it */
                continue;
            }
            for (int k = 0; k < LFN_CHARS; k++) {
                uint16_t ch;
                memcpy(&ch, raw + lfn_char_offset[k], 2);
                v->name16[(order - 1) * LFN_CHARS + k] = ch;
            }
            lfn_next = (int)order - 1;
            continue;
        }
        if ((d->attr & ATTR_VOLUME_ID) || is_dot_entry(d)) {
            lfn_next = -1;
            continue;
        }
        bool has_long = lfn_next == 0 && short_checksum(d->name) == lfn_sum;
        e->dir = s->dir;
        e->slot = slot;
        e->first_slot = has_long ? lfn_first : slot;
        e->de = *d;
        /* A long name that is not a safe single path component ("." or
         * "..", a '/', control characters - only a hostile disk has those)
         * is ignored in favour of the always-safe short name. */
        if (name != NULL &&
            !(has_long && utf16_to_utf8(v->name16, lfn_count * LFN_CHARS, name, FILE_NAME_MAX) &&
              long_name_is_safe(name)))
            short_name_text(d, name);
        return 1;
    }
}

static struct lookup_hint *hint_for(struct fat_volume *v, uint32_t dir)
{
    for (size_t i = 0; i < LOOKUP_HINTS; i++)
        if (v->hints[i].valid && v->hints[i].dir == dir)
            return &v->hints[i];
    return NULL;
}

static void hint_set(struct fat_volume *v, uint32_t dir, uint32_t slot,
                     const struct chain_pos *pos)
{
    struct lookup_hint *h = hint_for(v, dir);
    if (h == NULL) {
        h = &v->hints[v->hint_next];
        v->hint_next = (v->hint_next + 1) % LOOKUP_HINTS;
    }
    *h = (struct lookup_hint){ true, dir, slot, *pos };
}

/* Does the entry the scan found have `name`, by its own name or (if it
 * has a long one) its short alias? */
static bool entry_named(const struct fat_entry *e, const char *found, const char *name,
                        size_t length)
{
    if (name_equal(found, name, length))
        return true;
    if (e->first_slot != e->slot) {     /* it had a long name: try the alias too */
        char alias[13];
        short_name_text(&e->de, alias);
        return name_equal(alias, name, length);
    }
    return false;
}

/*
 * Find `name` (length `length`) in directory `dir`, by long or short name.
 * `found` (FILE_NAME_MAX bytes, or NULL) gets the entry's own name - the
 * long one if it has one - however it was asked for.
 *
 * With a hint for `dir` (K431), in two parts: from the hint to the end,
 * then from the start up to the hint (every entry that starts before it).
 * Together that is every entry once, each read whole (hints_note_write),
 * so a name is found exactly when a scan from the start finds it. Only a
 * damaged folder holding one name twice (Kovalen never writes that) may
 * give the later one where a scan from the start gave the earlier.
 */
static int dir_lookup_named(struct fat_volume *v, uint32_t dir, const char *name, size_t length,
                            struct fat_entry *e, char *found_out)
{
    struct dir_scan s;
    char buffer[FILE_NAME_MAX];
    char *found = found_out != NULL ? found_out : buffer;
    const struct lookup_hint *h = hint_for(v, dir);
    uint32_t from = h != NULL ? h->slot : 0;
    if (from > 0) {
        scan_start(&s, v, dir, from);
        if (valid_cluster(v, h->pos.cluster))
            s.pos = h->pos;             /* (else from the first cluster) */
        for (;;) {
            int r = scan_entry(&s, e, found);
            if (r < 0)
                return r;
            if (r == 0)
                break;
            if (entry_named(e, found, name, length)) {
                hint_set(v, dir, e->first_slot, &s.pos);
                return 0;
            }
        }
    }
    scan_start(&s, v, dir, 0);
    for (;;) {
        int r = scan_entry(&s, e, found);
        if (r < 0)
            return r;
        if (r == 0 || (from > 0 && e->first_slot >= from))
            return -ENOENT;
        if (entry_named(e, found, name, length)) {
            hint_set(v, dir, e->first_slot, &s.pos);
            return 0;
        }
    }
}

static int dir_lookup(struct fat_volume *v, uint32_t dir, const char *name, size_t length,
                      struct fat_entry *e)
{
    return dir_lookup_named(v, dir, name, length, e, NULL);
}

/* ---------------------------------------------------------- ownership -- */

/*
 * OWNERS ON A SYSTEM VOLUME (one with Kovalen/Home; session/homes.h)
 *
 *   the volume's root            root  rwx--x--x   (0711: pass through)
 *   Kovalen                      root  rwx--x--x
 *   Kovalen/Home                 root  rwxr-xr-x   (lists only your own)
 *   Kovalen/Home/NAME and all    NAME  rwx------   (root if no account
 *     that is inside it                             has that name)
 *   Kovalen/System and all       securityk  rwx------  (the security
 *     that is inside it                             store: its service's
 *                                                   own account, K142)
 *   everything else              root  rwx------
 *
 * Nothing is stored: it follows from the place, so no file can be
 * "given away", and moving something into or out of a home changes its
 * owner (only root can do that). On top of the permission bits, the Home
 * folder HIDES the homes of others: they are not in its listing, and
 * looking one up by name - any spelling, any alias - finds nothing
 * (-ENOENT), exactly as if it weren't there.
 *
 * Any other volume (a USB stick, a disk before Kovalen set it up)
 * belongs to whoever is logged in, rwxr-xr-x: it is theirs to use.
 */
#define FAT_MODE        0755u

static bool is_system(const struct fat_volume *v)
{
    return v->home_cluster != 0;
}

static struct fat_owner volume_owner(const struct fat_volume *v)
{
    if (is_system(v))
        return (struct fat_owner){ UID_ROOT, 0711 };
    return (struct fat_owner){ account_session_uid(), FAT_MODE };
}

/* The owner of entry `e`, named `name`, in directory `dir` whose owner is
 * `parent`. */
static struct fat_owner owner_below(const struct fat_volume *v, const struct fat_owner *parent,
                                    uint32_t dir, const struct fat_entry *e, const char *name)
{
    if (!is_system(v))
        return volume_owner(v);
    uint32_t cluster = (e->de.attr & ATTR_DIRECTORY) ? entry_cluster(&e->de) : 0;
    if (dir == v->root_cluster && cluster != 0 && cluster == v->kovalen_cluster)
        return (struct fat_owner){ UID_ROOT, 0711 };
    if (dir == v->kovalen_cluster && cluster != 0 && cluster == v->home_cluster)
        return (struct fat_owner){ UID_ROOT, 0755 };
    if (dir == v->kovalen_cluster && cluster != 0 && cluster == v->system_cluster)
        return (struct fat_owner){ ACCOUNT_SVC_UID_SECURITYK, 0700 };
    if (dir == v->home_cluster)
        return (struct fat_owner){ account_home_owner(name, strlen(name)), 0700 };
    return (struct fat_owner){ parent->uid, 0700 };
}

/* Is an entry with this owner, in directory `dir`, hidden from the
 * calling thread? Only the homes in the Home folder are. */
static bool hidden_from_caller(const struct fat_volume *v, uint32_t dir,
                               const struct fat_owner *owner)
{
    if (!is_system(v) || dir != v->home_cluster)
        return false;
    struct cred me = cred_current();
    return !cred_is_root(&me) && me.uid != owner->uid;
}

/* Find Kovalen and Kovalen/Home (after mounting, and whenever a folder
 * changes in the root or in Kovalen). */
static void detect_layout(struct fat_volume *v)
{
    v->kovalen_cluster = 0;
    v->home_cluster = 0;
    v->system_cluster = 0;
    struct fat_entry e;
    if (dir_lookup(v, v->root_cluster, "Kovalen", 7, &e) < 0 ||
        !(e.de.attr & ATTR_DIRECTORY) || !valid_cluster(v, entry_cluster(&e.de)))
        return;
    uint32_t kovalen = entry_cluster(&e.de);
    /* Kept even without a Home in it yet: making Home there (a change in
     * this folder) must find it at once, not at the next mount. */
    v->kovalen_cluster = kovalen;
    if (dir_lookup(v, kovalen, "System", 6, &e) == 0 && (e.de.attr & ATTR_DIRECTORY) &&
        valid_cluster(v, entry_cluster(&e.de)) && entry_cluster(&e.de) != kovalen)
        v->system_cluster = entry_cluster(&e.de);
    if (dir_lookup(v, kovalen, "Home", 4, &e) < 0 || !(e.de.attr & ATTR_DIRECTORY) ||
        !valid_cluster(v, entry_cluster(&e.de)) || entry_cluster(&e.de) == kovalen)
        return;
    v->home_cluster = entry_cluster(&e.de);
}

/* A change in directory `dir` may have made or moved Kovalen or Home. */
static void layout_changed(struct fat_volume *v, uint32_t dir)
{
    if (dir == v->root_cluster || (dir != 0 && dir == v->kovalen_cluster))
        detect_layout(v);
}

/*
 * Walk a relative path (first `length` bytes of `path`). The root itself
 * ("") sets *is_root. Every component but the last must be a directory.
 */
static int walk_owned(struct fat_volume *v, const char *path, size_t length,
                      struct fat_entry *e, bool *is_root, struct fat_owner *owner_out)
{
    *is_root = length == 0;
    uint32_t dir = v->root_cluster;
    struct fat_owner owner = volume_owner(v);
    char name[FILE_NAME_MAX];
    size_t i = 0;
    while (i < length) {
        size_t end = i;
        while (end < length && path[end] != '/')
            end++;
        int err = dir_lookup_named(v, dir, path + i, end - i, e, name);
        if (err < 0)
            return err;
        owner = owner_below(v, &owner, dir, e, name);
        if (hidden_from_caller(v, dir, &owner))
            return -ENOENT;
        if (end < length) {
            if (!(e->de.attr & ATTR_DIRECTORY))
                return -ENOTDIR;
            err = subdir_cluster(v, &e->de, &dir);
            if (err < 0)
                return err;
        }
        i = end + 1;
    }
    if (owner_out != NULL)
        *owner_out = owner;
    return 0;
}

static int walk(struct fat_volume *v, const char *path, size_t length,
                struct fat_entry *e, bool *is_root)
{
    return walk_owned(v, path, length, e, is_root, NULL);
}

/* The directory that should contain `path`'s last component, and that
 * component. */
static int walk_parent(struct fat_volume *v, const char *path, uint32_t *dir,
                       const char **name)
{
    const char *slash = strrchr(path, '/');
    if (slash == NULL) {
        *dir = v->root_cluster;
        *name = path;
        return 0;
    }
    struct fat_entry e;
    bool is_root;
    int err = walk(v, path, (size_t)(slash - path), &e, &is_root);
    if (err < 0)
        return err;
    if (!(e.de.attr & ATTR_DIRECTORY))
        return -ENOTDIR;
    err = subdir_cluster(v, &e.de, dir);
    if (err < 0)
        return err;
    *name = slash + 1;
    return 0;
}

/* Is a directory empty (except for "." and "..")? */
static int dir_check_empty(struct fat_volume *v, uint32_t dir)
{
    struct dir_scan s;
    struct fat_entry e;
    scan_start(&s, v, dir, 0);
    int r = scan_entry(&s, &e, NULL);
    return r < 0 ? r : r > 0 ? -ENOTEMPTY : 0;
}

/* ---------------------------------------------------- creating entries -- */

/* Can this name be stored on FAT? Windows forbids these characters, and
 * silently drops trailing dots and spaces - which would make two different
 * names the same, so we refuse them. */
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

static bool short_char_ok(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           (c != '\0' && strchr("$%'-_@~`!(){}^#&", c) != NULL);
}

/*
 * If `name` is a valid 8.3 name (possibly in lower case, like "readme.txt"),
 * fill in the 11-byte short name and the case bits and return true: it
 * needs no long-name entries.
 */
static bool fits_short(const char *name, size_t length, uint8_t raw[11], uint8_t *nt_case)
{
    const char *dot = NULL;
    for (size_t i = 0; i < length; i++) {
        if (name[i] == '.') {
            if (dot != NULL)
                return false;
            dot = name + i;
        }
    }
    size_t base = dot ? (size_t)(dot - name) : length;
    size_t ext = dot ? length - base - 1 : 0;
    if (base < 1 || base > 8 || ext > 3 || (dot && ext == 0))
        return false;
    memset(raw, ' ', 11);
    bool lower[2] = { false, false }, upper[2] = { false, false };
    for (size_t i = 0; i < length; i++) {
        if (name + i == dot)
            continue;
        int part = dot && name + i > dot;
        char c = name[i];
        if (c >= 'a' && c <= 'z')
            lower[part] = true;
        else if (c >= 'A' && c <= 'Z')
            upper[part] = true;
        c = ascii_upper(c);
        if (!short_char_ok(c))
            return false;
        raw[part ? 8 + (size_t)(name + i - dot - 1) : i] = (uint8_t)c;
    }
    if ((lower[0] && upper[0]) || (lower[1] && upper[1]))
        return false;                       /* "ReadMe": needs a long name */
    *nt_case = (uint8_t)((lower[0] ? CASE_LOWER_BASE : 0) | (lower[1] ? CASE_LOWER_EXT : 0));
    return true;
}

/* Windows' "basis name" for a long name: upper case, invalid characters
 * as '_', no spaces, up to 8 + 3 characters. */
static void basis_name(const char *name, size_t length, uint8_t raw[11])
{
    memset(raw, ' ', 11);
    size_t start = 0;
    while (start < length && name[start] == '.')
        start++;                            /* ".profile" -> "PROFILE" */
    size_t last_dot = length;
    for (size_t i = start; i < length; i++)
        if (name[i] == '.')
            last_dot = i;
    size_t n = 0;
    for (size_t i = start; i < last_dot && n < 8; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c == ' ' || c == '.' || (c & 0xC0) == 0x80)
            continue;                       /* drop spaces, dots, UTF-8 tails */
        char upper = ascii_upper((char)c);
        raw[n++] = (uint8_t)(c < 0x80 && short_char_ok(upper) ? upper : '_');
    }
    if (n == 0)
        raw[0] = '_';
    n = 0;
    for (size_t i = last_dot + 1; i < length && n < 3; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c == ' ' || (c & 0xC0) == 0x80)
            continue;
        char upper = ascii_upper((char)c);
        raw[8 + n++] = (uint8_t)(c < 0x80 && short_char_ok(upper) ? upper : '_');
    }
}

static size_t decimal_digits(uint32_t n)
{
    size_t d = 1;
    while (n >= 10) {
        n /= 10;
        d++;
    }
    return d;
}

/* Is raw (a short name in the directory) "<prefix>~<n>.<ext>" with our
 * basis? Returns n, or 0. */
static uint32_t alias_number(const uint8_t *raw, const uint8_t basis[11], size_t basis_length)
{
    if (memcmp(raw + 8, basis + 8, 3) != 0)
        return 0;
    int tilde = -1;
    for (int i = 7; i >= 0; i--) {
        if (raw[i] == '~') {
            tilde = i;
            break;
        }
    }
    if (tilde < 1)
        return 0;
    uint32_t n = 0;
    int i = tilde + 1;
    for (; i < 8 && raw[i] >= '0' && raw[i] <= '9'; i++)
        n = n * 10 + (uint32_t)(raw[i] - '0');
    for (int k = i; k < 8; k++)
        if (raw[k] != ' ')
            return 0;
    if (i == tilde + 1 || n == 0)
        return 0;
    size_t keep = 8 - 1 - decimal_digits(n);
    if (keep > basis_length)
        keep = basis_length;
    return (size_t)tilde == keep && memcmp(raw, basis, keep) == 0 ? n : 0;
}

/* Turn the basis name into a free "BASIS~N" alias for directory `dir`. */
static int pick_alias(struct fat_volume *v, uint32_t dir, uint8_t raw[11])
{
    size_t basis_length = 8;
    while (basis_length > 0 && raw[basis_length - 1] == ' ')
        basis_length--;
    /* One bit per possible number: a directory can't hold more entries. */
    uint8_t *used = kzalloc(MAX_DIR_SLOTS / 8 + 1);
    if (used == NULL)
        return -ENOMEM;
    struct dir_scan s;
    scan_start(&s, v, dir, 0);
    int r;
    for (;;) {
        struct fat_dirent *d;
        uint32_t slot;
        r = scan_raw(&s, &d, &slot);
        if (r <= 0 || d->name[0] == SLOT_END)
            break;
        if (d->name[0] == SLOT_FREE || (d->attr & ATTR_LFN_MASK) == ATTR_LFN)
            continue;
        uint32_t n = alias_number(d->name, raw, basis_length);
        if (n > 0 && n <= MAX_DIR_SLOTS)
            used[n / 8] |= (uint8_t)(1u << (n % 8));
    }
    uint32_t n = 1;
    while (r >= 0 && n <= MAX_DIR_SLOTS && (used[n / 8] & (1u << (n % 8))))
        n++;
    kfree(used);
    if (r < 0)
        return r;
    size_t digits = decimal_digits(n);
    size_t keep = 8 - 1 - digits;
    if (keep > basis_length)
        keep = basis_length;
    memset(raw + keep, ' ', 8 - keep);
    raw[keep] = '~';
    for (size_t k = digits; k > 0; k--, n /= 10)
        raw[keep + k] = (uint8_t)('0' + n % 10);
    return 0;
}

static int write_barrier(struct fat_volume *v);

/* Find `count` consecutive free slots in `dir`, growing it if needed. */
static int find_free_slots(struct fat_volume *v, uint32_t dir, uint32_t count, uint32_t *first)
{
    struct dir_scan s;
    scan_start(&s, v, dir, 0);
    uint32_t run = 0, start = 0;
    bool past_end = false;
    for (;;) {
        struct fat_dirent *d;
        uint32_t slot;
        int r = scan_raw(&s, &d, &slot);
        if (r < 0)
            return r;
        if (r == 0)
            break;
        /*
         * Everything after the first end marker (0x00) is free by
         * definition - readers stop there - but it is not guaranteed to be
         * ZERO: other systems may leave stale entries behind it. A new
         * entry placed over the marker would make those visible as
         * garbage files, so each one found is wiped as we pass. (Only
         * damaged or foreign directories have any; ours are zeroed.)
         */
        if (past_end && d->name[0] != SLOT_END) {
            static const struct fat_dirent zero_entry;
            int err = slot_write(v, dir, slot, &zero_entry);
            if (err < 0)
                return err;
            scan_start(&s, v, dir, slot + 1);   /* the buffer is stale now */
        }
        if (d->name[0] == SLOT_END)
            past_end = true;
        if (past_end || d->name[0] == SLOT_FREE) {
            if (run++ == 0)
                start = slot;
            if (run == count) {
                /* A run over the end marker moves the end: the slot after
                 * it is what readers look at next, so it must end the
                 * list too - a stale entry there would come back as a
                 * file, perhaps naming another file's clusters (audit 9,
                 * K1007). Past the directory's last cluster nothing
                 * needs marking. */
                if (past_end) {
                    r = scan_raw(&s, &d, &slot);
                    if (r < 0)
                        return r;
                    if (r > 0 && d->name[0] != SLOT_END) {
                        static const struct fat_dirent end_entry;
                        int err = slot_write(v, dir, slot, &end_entry);
                        if (err < 0)
                            return err;
                    }
                }
                *first = start;
                return 0;
            }
        } else {
            run = 0;
        }
    }
    /* Not enough room: add zeroed clusters at the end. FAT12/16's root
     * directory can't grow: full is full. */
    if (run == 0)
        start = s.slot;
    if ((uint64_t)start + count > MAX_DIR_SLOTS || is_fixed_root(v, dir))
        return -ENOSPC;
    uint32_t last;
    int err = dir_chain_last(v, dir, &last);
    while (err == 0 && run < count) {
        err = alloc_cluster(v, last, true, &last);
        run += v->cluster_size / 32;
    }
    if (err == 0)
        *first = start;
    return err;
}

/*
 * Create a directory entry called `name` in `dir`, copying everything but
 * the name from `template`. Long-name entries are written first and the
 * short one last: a crash in between leaves only unused LFN slots.
 */
static int entry_create(struct fat_volume *v, uint32_t dir, const char *name, size_t length,
                        const struct fat_dirent *template, struct fat_entry *out)
{
    uint8_t raw[11], nt_case = 0;
    size_t units = 0;
    uint32_t lfn_count = 0;
    if (!fits_short(name, length, raw, &nt_case)) {
        int err = utf8_to_utf16(name, length, v->name16, NAME16_MAX, &units);
        if (err < 0)
            return err;
        basis_name(name, length, raw);
        err = pick_alias(v, dir, raw);
        if (err < 0)
            return err;
        lfn_count = (uint32_t)((units + LFN_CHARS - 1) / LFN_CHARS);
    }
    uint32_t first = 0;
    int err = find_free_slots(v, dir, lfn_count + 1, &first);
    if (err < 0)
        return err;

    uint8_t sum = short_checksum(raw);
    for (uint32_t k = 0; k < lfn_count && err == 0; k++) {
        uint32_t order = lfn_count - k;     /* stored last piece first */
        uint8_t lfn[32];
        memset(lfn, 0, sizeof lfn);
        lfn[LFN_ORDER] = (uint8_t)(order | (k == 0 ? LFN_LAST : 0));
        lfn[LFN_ATTR] = ATTR_LFN;
        lfn[LFN_CHECKSUM] = sum;
        for (int c = 0; c < LFN_CHARS; c++) {
            size_t index = (order - 1) * LFN_CHARS + (size_t)c;
            /* After the name: one 0x0000, then 0xFFFF padding. */
            uint16_t ch = index < units ? v->name16[index] : index == units ? 0x0000 : 0xFFFF;
            memcpy(lfn + lfn_char_offset[c], &ch, 2);
        }
        err = slot_write(v, dir, first + k, lfn);
    }
    struct fat_dirent d = *template;
    memcpy(d.name, raw, 11);
    d.nt_case = nt_case;
    if (err == 0)
        err = slot_write(v, dir, first + lfn_count, &d);
    if (err < 0) {
        for (uint32_t k = 0; k < lfn_count; k++)
            slot_mark_free(v, dir, first + k);
        return err;
    }
    out->dir = dir;
    out->slot = first + lfn_count;
    out->first_slot = first;
    out->de = d;
    return 0;
}

/* Remove an entry: the short slot first (the file is gone in one write),
 * then its long-name slots. */
static int entry_delete(struct fat_volume *v, const struct fat_entry *e)
{
    int err = slot_mark_free(v, e->dir, e->slot);
    for (uint32_t s = e->first_slot; s < e->slot && err == 0; s++)
        err = slot_mark_free(v, e->dir, s);
    return err;
}

static void new_entry_template(struct fat_dirent *d, uint8_t attr, uint32_t cluster)
{
    memset(d, 0, sizeof *d);
    d->attr = attr;
    set_entry_cluster(d, cluster);
    uint16_t date, time;
    uint8_t tenth;
    fat_now(&date, &time, &tenth);
    d->created_date = d->modified_date = d->accessed_date = date;
    d->created_time = d->modified_time = time;
    d->created_tenth = tenth;
}

/* ---------------------------------------------------------- open nodes -- */

static struct fat_node *node_find(struct fat_volume *v, uint32_t dir, uint32_t slot)
{
    list_for_each(link, &v->nodes) {
        struct fat_node *n = list_entry(link, struct fat_node, link);
        if (n->slot == slot && (slot == NO_SLOT || n->dir == dir))
            return n;
    }
    return NULL;
}

static bool entry_is_open(struct fat_volume *v, const struct fat_entry *e)
{
    return node_find(v, e->dir, e->slot) != NULL;
}

/* The node for an entry (NULL = the root), shared if already open. */
static struct fat_node *node_get(struct fat_volume *v, const struct fat_entry *e)
{
    uint32_t dir = e ? e->dir : 0, slot = e ? e->slot : NO_SLOT;
    struct fat_node *n = node_find(v, dir, slot);
    if (n == NULL) {
        n = kzalloc(sizeof *n);
        if (n == NULL)
            return NULL;
        n->dir = dir;
        n->slot = slot;
        if (e != NULL) {
            n->de = e->de;
            n->disk_size = e->de.size;
        } else {
            n->de.attr = ATTR_DIRECTORY;
            set_entry_cluster(&n->de, v->root_cluster);
        }
        n->type = (n->de.attr & ATTR_DIRECTORY) ? FILE_TYPE_DIR : FILE_TYPE_FILE;
        list_push_back(&v->nodes, &n->link);
    }
    n->refs++;
    n->kept = false;
    return n;
}

static void node_put(struct fat_node *n)
{
    KASSERT(n->refs > 0);
    if (--n->refs == 0) {
        list_remove(&n->link);
        kfree(n);
    }
}

/* Write a node's directory entry back (size, first cluster, times). */
static int node_store(struct fat_volume *v, struct fat_node *n)
{
    if (n->slot == NO_SLOT)
        return 0;
    if (n->type != FILE_TYPE_FILE || n->de.size <= n->disk_size) {
        n->disk_size = n->de.size;
        return slot_write(v, n->dir, n->slot, &n->de);
    }
    /* Grown: the data under the new size may not be on the disk yet. The
     * entry keeps the size it has there (and, while that is 0, no first
     * cluster: a crash leaves the new clusters lost, never an empty file
     * pointing at a chain); the rest of it - times, attributes - is new.
     * sizes_settle writes the size once the data is down. */
    struct fat_dirent d = n->de;
    d.size = n->disk_size;
    if (d.size == 0)
        set_entry_cluster(&d, 0);
    return slot_write(v, n->dir, n->slot, &d);
}

/*
 * Every open file whose grown size is not in its entry yet: the data and
 * the FAT to the disk first (window and cache synced), then the entries
 * with their sizes, into the cache (the caller's sync writes them). One
 * sync for all of them; nothing to do (no sync) when none waits.
 */
static int sizes_settle(struct fat_volume *v)
{
    bool waiting = false;
    list_for_each(node, &v->nodes) {
        struct fat_node *n = list_entry(node, struct fat_node, link);
        waiting |= n->type == FILE_TYPE_FILE && n->de.size > n->disk_size;
    }
    if (!waiting)
        return 0;
    int err = window_flush(v);
    if (err == 0)
        err = block_sync(v->dev);
    list_for_each_safe(node, &v->nodes) {
        struct fat_node *n = list_entry(node, struct fat_node, link);
        if (err < 0)
            break;
        if (n->type == FILE_TYPE_FILE && n->de.size > n->disk_size) {
            n->disk_size = n->de.size;
            err = slot_write(v, n->dir, n->slot, &n->de);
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
static void drop_kept(struct fat_volume *v)
{
    list_for_each_safe(node, &v->nodes) {
        struct fat_node *n = list_entry(node, struct fat_node, link);
        KASSERT(n->kept && n->refs == 0);
        klog_warn("fat: %s: a file's new size (%u bytes) could not be written; it keeps %u",
                  v->dev->name, n->de.size, n->disk_size);
        list_remove(&n->link);
        kfree(n);
    }
}

/*
 * A name was added to, removed from or renamed in the directory that
 * holds `path`: that directory's "last modified" becomes now, as Windows
 * does, so that a program looking at a folder's time (the desktop and
 * Files, every 2 s) sees the change (PLAN.md K315). Through its node when
 * it is open, so that the open copy of its entry doesn't write the old
 * time back later. The root has no entry and so no time. The change
 * itself is done by then: a failure here is not returned as its.
 */
static void dir_changed(struct fat_volume *v, const char *path)
{
    const char *slash = strrchr(path, '/');
    if (slash == NULL)
        return;                         /* in the root */
    struct fat_entry e;
    bool is_root;
    if (walk(v, path, (size_t)(slash - path), &e, &is_root) < 0 || is_root ||
        !(e.de.attr & ATTR_DIRECTORY))
        return;
    struct fat_node *n = node_get(v, &e);
    if (n == NULL)
        return;
    touch_modified(&n->de);
    (void)node_store(v, n);
    node_put(n);
}

/* ------------------------------------------------------------ file data -- */

/*
 * Read or write `length` bytes at `offset` inside cluster `cluster`.
 * Whole sectors go straight to/from the caller's buffer; partial ones
 * through v->io. For writes, buffer NULL means zeros.
 */
static int cluster_io(struct fat_volume *v, uint32_t cluster, uint32_t offset, void *buffer,
                      uint32_t length, bool write)
{
    uint64_t sector = cluster_sector(v, cluster) + offset / SECTOR;
    uint32_t inside = offset % SECTOR;
    uint8_t *p = buffer;
    while (length > 0) {
        int err;
        uint32_t chunk;
        if (inside == 0 && length >= SECTOR) {
            uint32_t sectors = length / SECTOR;
            chunk = sectors * SECTOR;
            if (!write)
                err = block_read_file_data(v->dev, sector, sectors, p);
            else
                err = block_write(v->dev, sector, sectors, p ? p : v->zero);
            sector += sectors;
        } else {
            chunk = SECTOR - inside < length ? SECTOR - inside : length;
            /* (A write's read-modify-write goes through the cache.) */
            err = write ? block_read(v->dev, sector, 1, v->io)
                        : block_read_file_data(v->dev, sector, 1, v->io);
            if (err == 0 && write) {
                if (p)
                    memcpy(v->io + inside, p, chunk);
                else
                    memset(v->io + inside, 0, chunk);
                err = block_write(v->dev, sector, 1, v->io);
            } else if (err == 0) {
                memcpy(p, v->io + inside, chunk);
            }
            sector++;
            inside = 0;
        }
        if (err < 0)
            return err;
        if (p)
            p += chunk;
        length -= chunk;
    }
    return 0;
}

/*
 * Make a file's chain no longer than its size needs, giving back the rest.
 * After a write that failed half-way (the disk full, a write error) the
 * clusters it took but never filled would otherwise stay in the chain -
 * which fat_open then refuses as too long - or, for a file that had none,
 * stay marked used in no file at all once the entry isn't written (K70).
 * `new_chain`: the whole chain was allocated by this write, so the entry
 * on the disk doesn't point at it, and it may be freed before the entry
 * is written. Otherwise an emptied file's entry is written first (no
 * cluster), then the clusters freed: see the top of the file.
 */
static int fit_chain(struct fat_volume *v, struct fat_node *n, bool new_chain)
{
    uint32_t first = entry_cluster(&n->de);
    if (first == 0)
        return 0;
    uint32_t keep = clusters_for(v, n->de.size);
    n->pos = (struct chain_pos){ 0, 0 };
    if (keep == 0) {
        set_entry_cluster(&n->de, 0);
        if (new_chain)
            return free_chain(v, first);
        /* The emptied entry on the disk BEFORE its clusters are freed, as
         * remove_entry does: the cache writes back sorted by sector (the
         * FAT before the folders), and free_chain lowers next_free, so the
         * very next write takes the same clusters again. Without the
         * barrier a cut could leave the old entry, with its old size,
         * naming clusters already free or holding new bytes - two files
         * sharing data after the next allocation (audit 9, K1008). */
        int err = node_store(v, n);
        if (err == 0)
            err = write_barrier(v);
        return err < 0 ? err : free_chain(v, first);
    }
    uint32_t last, next;
    struct chain_pos pos = { 0, 0 };
    int r = chain_get(v, first, &pos, keep - 1, &last);
    if (r != 0)
        return r < 0 ? r : 0;               /* shorter already: nothing to cut */
    int err = fat_get(v, last, &next);
    if (err == 0 && next < FAT_EOC_MIN) {
        err = fat_set(v, last, FAT_EOC);
        if (err == 0 && valid_cluster(v, next))
            err = free_chain(v, next);
    }
    return err;
}

/*
 * The end of a write that changed the chain of `n`: write its entry back.
 * `complete`: everything asked for was written; if not, clusters taken
 * but not filled go back first (fit_chain). If the file had no cluster
 * before (`had_first` false) and its entry can't be written, the new
 * chain is freed again, and the entry left as it was on the disk: the
 * write failed, so nothing of it may stay allocated (K70).
 */
static int finish_write(struct fat_volume *v, struct fat_node *n, bool had_first,
                        uint32_t size_before, bool complete)
{
    bool new_chain = !had_first && entry_cluster(&n->de) != 0;
    int err = complete ? 0 : fit_chain(v, n, new_chain);
    touch_modified(&n->de);
    n->de.attr |= ATTR_ARCHIVE;
    int store = node_store(v, n);
    if (store < 0 && new_chain && entry_cluster(&n->de) != 0) {
        uint32_t first = entry_cluster(&n->de);
        set_entry_cluster(&n->de, 0);
        n->de.size = size_before;
        n->pos = (struct chain_pos){ 0, 0 };
        free_chain(v, first);               /* best effort: we report `store` */
    }
    return store < 0 ? store : err;
}

/*
 * Write `length` bytes (NULL: zeros) at `offset` of a file, growing its
 * chain as needed. Doesn't change the size in the entry. Returns the number
 * of bytes written (less than asked when the disk fills up) or an error.
 */
static long write_range(struct fat_volume *v, struct fat_node *n, uint64_t offset,
                        const void *buffer, uint64_t length)
{
    if (length == 0)
        return 0;
    uint32_t first = entry_cluster(&n->de), have;
    int err = chain_extend(v, &first, &n->pos, clusters_for(v, offset + length), false, &have);
    if (first != entry_cluster(&n->de))
        set_entry_cluster(&n->de, first);
    if (err == -ENOSPC) {
        uint64_t room = (uint64_t)have * v->cluster_size;
        if (room <= offset)
            return -ENOSPC;
        length = room - offset;
    } else if (err < 0) {
        return err;
    }
    const uint8_t *p = buffer;
    uint64_t done = 0;
    while (done < length) {
        uint64_t position = offset + done;
        uint32_t c;
        int r = chain_get(v, first, &n->pos, (uint32_t)(position / v->cluster_size), &c);
        if (r != 0)
            return done ? (long)done : -EIO;
        uint32_t inside = (uint32_t)(position % v->cluster_size);
        uint32_t chunk = v->cluster_size - inside;
        if (chunk > length - done)
            chunk = (uint32_t)(length - done);
        err = cluster_io(v, c, inside, p ? (void *)(p + done) : NULL, chunk, true);
        if (err < 0)
            return done ? (long)done : err;
        done += chunk;
    }
    return (long)done;
}

static int fat_read_op(struct fat_volume *v, struct fat_node *n, uint64_t offset, void *buffer,
                       size_t size, long *result)
{
    uint64_t file_size = n->de.size;
    *result = 0;
    if (offset >= file_size)
        return 0;
    if (size > file_size - offset)
        size = (size_t)(file_size - offset);
    uint8_t *out = buffer;
    size_t done = 0;
    uint32_t first = entry_cluster(&n->de);
    while (done < size) {
        uint64_t position = offset + done;
        uint32_t c;
        int r = chain_get(v, first, &n->pos, (uint32_t)(position / v->cluster_size), &c);
        if (r != 0) {
            /* The chain is shorter than the size says: a damaged file. */
            if (done == 0)
                return -EIO;
            break;
        }
        uint32_t inside = (uint32_t)(position % v->cluster_size);
        uint32_t chunk = v->cluster_size - inside;
        if (chunk > size - done)
            chunk = (uint32_t)(size - done);
        int err = cluster_io(v, c, inside, out + done, chunk, false);
        if (err < 0) {
            if (done == 0)
                return err;
            break;
        }
        done += chunk;
    }
    *result = (long)done;
    return 0;
}

/* Change a file's size: shrinking frees clusters, growing writes zeros. */
static int resize(struct fat_volume *v, struct fat_node *n, uint64_t size)
{
    if (size > MAX_FILE_SIZE)
        return -EFBIG;
    uint32_t old = n->de.size;
    int err = 0;
    if (size > old) {
        bool had_first = entry_cluster(&n->de) != 0;
        long written = write_range(v, n, old, NULL, size - old);
        if (written < 0)
            err = (int)written;
        else if ((uint64_t)written < size - old)
            err = -ENOSPC;
        if (written > 0)
            n->de.size = (uint32_t)(old + (uint64_t)written);
        int finish = finish_write(v, n, had_first, old, err == 0);
        return err < 0 ? err : finish;
    }
    if (size < old || entry_cluster(&n->de) != 0) {
        /* Shrinking: the chain is cut to the new size. */
        n->de.size = (uint32_t)size;
        err = fit_chain(v, n, false);
        if (err < 0)
            n->de.size = old;
    }
    touch_modified(&n->de);
    n->de.attr |= ATTR_ARCHIVE;
    int store = node_store(v, n);
    return err < 0 ? err : store;
}

/* ------------------------------------------------------------ fs_ops -- */

static uint32_t file_attributes(const struct fat_dirent *d)
{
    return ((d->attr & ATTR_READ_ONLY) ? FILE_ATTR_READ_ONLY : 0) |
           ((d->attr & ATTR_HIDDEN) ? FILE_ATTR_HIDDEN : 0) |
           ((d->attr & ATTR_SYSTEM) ? FILE_ATTR_SYSTEM : 0);
}

/*
 * Permissions on FAT (abi/file.h): FAT stores no owner and no mode, only a
 * READ-ONLY attribute (which Windows shows and obeys too). The owner and
 * the bits come from where the entry is (see "ownership" above); a
 * read-only file or folder has no w bits at all. chmod sets or clears
 * that attribute from the w bits (fat_chmod). Each account's group is its
 * own, of the same number.
 */
static void fill_info(const struct fat_volume *v, const struct fat_dirent *d, bool is_root,
                      const struct fat_owner *owner, struct file_info *out)
{
    bool dir = is_root || (d->attr & ATTR_DIRECTORY);
    /* Not a system volume: whoever is logged in NOW. */
    struct fat_owner o = is_system(v) ? *owner : volume_owner(v);
    out->type = dir ? FILE_TYPE_DIR : FILE_TYPE_FILE;
    out->mode = (!is_root && (d->attr & ATTR_READ_ONLY)) ? o.mode & ~FILE_MODE_ALL_W : o.mode;
    out->uid = o.uid;
    out->gid = o.uid;
    out->links = 1;
    out->attributes = is_root ? 0 : file_attributes(d);
    out->size = dir ? 0 : d->size;
    out->modified = is_root ? 0 : fat_to_unix(d->modified_date, d->modified_time);
    out->created = is_root ? 0 : fat_to_unix(d->created_date, d->created_time);
}

static int fat_open(struct filesystem *fs, const char *path, unsigned flags,
                    struct vfs_file *file)
{
    struct fat_volume *v = volume_of(fs);
    struct fat_entry e;
    bool is_root;
    struct fat_owner owner = { UID_ROOT, 0 };
    int err = walk_owned(v, path, strlen(path), &e, &is_root, &owner);
    if (err == -ENOENT && (flags & FILE_CREATE)) {
        uint32_t dir;
        const char *name;
        err = walk_parent(v, path, &dir, &name);
        if (err == 0)
            err = check_name(name, strlen(name));
        if (err == 0) {
            struct fat_dirent template;
            new_entry_template(&template, ATTR_ARCHIVE, 0);
            err = entry_create(v, dir, name, strlen(name), &template, &e);
        }
        if (err < 0)
            return err;
        dir_changed(v, path);
        /* Its owner, now that it exists. */
        err = walk_owned(v, path, strlen(path), &e, &is_root, &owner);
        if (err < 0)
            return err;
    } else if (err < 0) {
        return err;
    } else if ((flags & FILE_CREATE) && (flags & FILE_EXCLUSIVE)) {
        return -EEXIST;
    }
    bool is_dir = is_root || (e.de.attr & ATTR_DIRECTORY);
    if (!is_dir && (flags & FILE_WRITE) && (e.de.attr & ATTR_READ_ONLY))
        return -EACCES;                 /* even for root, as on Windows */

    struct fat_node *n = node_get(v, is_root ? NULL : &e);
    if (n == NULL)
        return -ENOMEM;
    /* The first opener checks the chain's length, once (K20): from then on
     * every walk of it is bounded by the size, and our own writes keep it
     * so. A file opened to be emptied (the VFS truncates it to 0 right
     * after: VFS_OPEN_EMPTYING) needn't be: free_chain stops at a loop by
     * itself, and that is how a damaged file gets replaced. */
    bool emptied = !is_dir && (flags & VFS_OPEN_EMPTYING);
    if (n->refs == 1 && !emptied) {
        err = chain_check_length(v, entry_cluster(&n->de),
                                 chain_limit(v, is_dir, n->de.size));
        if (err < 0) {
            klog_warn("fat: %s: %s has a damaged cluster chain (check the volume)",
                      v->dev->name, path[0] ? path : "/");
            node_put(n);
            return err;
        }
    }
    n->owner = owner;
    file->node = n;
    file->type = n->type;
    return 0;
}

static void fat_close(struct vfs_file *file)
{
    struct fat_node *n = file->node;
    struct fat_volume *v = volume_of(file->fs);
    /* The last close of a grown file: its size goes into its entry now
     * (after its data), or the node and the size with it would be gone. */
    if (n->refs == 1 && n->type == FILE_TYPE_FILE && n->de.size > n->disk_size &&
        !v->read_only) {
        int err = sizes_settle(v);
        if (err < 0 && n->de.size > n->disk_size) {
            /* The disk refused the data's sync: the node stays (refs 0)
             * with the size, for the next sync that works (sizes_settle
             * frees it then) - its data is kept by the block layer too. */
            klog_warn("fat: %s: a closed file's new size can't be written yet (%s); kept "
                      "until a sync can write it", v->dev->name, error_name(err));
            n->refs = 0;
            n->kept = true;
            return;
        }
    }
    node_put(n);
}

static long fat_read(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    long result;
    int err = fat_read_op(volume_of(file->fs), file->node, offset, buffer, size, &result);
    return err < 0 ? err : result;
}

static long fat_write(struct vfs_file *file, uint64_t offset, const void *buffer, size_t size)
{
    struct fat_volume *v = volume_of(file->fs);
    struct fat_node *n = file->node;
    if (offset >= MAX_FILE_SIZE)
        return -EFBIG;
    if (size > MAX_FILE_SIZE - offset)
        size = (size_t)(MAX_FILE_SIZE - offset);
    /* Writing past the end: the gap must read as zeros. */
    if (offset > n->de.size) {
        int err = resize(v, n, offset);
        if (err < 0)
            return err;
    }
    bool had_first = entry_cluster(&n->de) != 0;
    uint32_t size_before = n->de.size;
    long written = write_range(v, n, offset, buffer, size);
    if (written > 0 && offset + (uint64_t)written > n->de.size)
        n->de.size = (uint32_t)(offset + (uint64_t)written);
    if (written != 0) {
        int err = finish_write(v, n, had_first, size_before, (uint64_t)written == size);
        if (err < 0 && written > 0)
            return err;
    }
    return written;
}

static int fat_truncate(struct vfs_file *file, uint64_t size)
{
    struct fat_node *n = file->node;
    /* Empty with no cluster, emptied again (every FILE_TRUNCATE open of a
     * new file, vfs_open): nothing to change, nothing to write. */
    if (size == 0 && n->de.size == 0 && entry_cluster(&n->de) == 0)
        return 0;
    return resize(volume_of(file->fs), n, size);
}

static int fat_readdir(struct vfs_file *file, uint64_t *cookie, struct file_entry *out)
{
    struct fat_volume *v = volume_of(file->fs);
    struct fat_node *n = file->node;
    if (*cookie >= MAX_DIR_SLOTS)
        return 0;
    struct dir_scan s;
    struct fat_entry e;
    uint32_t dir = n->slot == NO_SLOT ? v->root_cluster : dir_cluster(v, &n->de);
    if (dir == 0)
        return -EIO;
    scan_start(&s, v, dir, (uint32_t)*cookie);
    /* Go on along the chain from where the last listing of this folder
     * stopped (chain_get starts over if the cookie is before it). */
    if (v->list_dir == dir && valid_cluster(v, v->list_pos.cluster))
        s.pos = v->list_pos;
    struct fat_owner owner;
    for (;;) {
        /* Cleared for each entry: a hidden one's longer name must not
         * show past the end of the visible one after it (audit 6: other
         * people's home folder names leaked through out->name's tail). */
        memset(out->name, 0, sizeof out->name);
        int r = scan_entry(&s, &e, out->name);
        v->list_dir = r < 0 ? 0 : dir;  /* never keep a failed walk */
        v->list_pos = s.pos;
        if (r <= 0)
            return r;
        owner = owner_below(v, &n->owner, dir, &e, out->name);
        if (!hidden_from_caller(v, dir, &owner))
            break;
        *cookie = (uint64_t)e.slot + 1;        /* someone else's home: skip */
    }
    struct file_info info;
    /* An open file's entry may not hold its grown size yet (node_store):
     * its node does. */
    struct fat_node *open = node_find(v, e.dir, e.slot);
    fill_info(v, open != NULL ? &open->de : &e.de, false, &owner, &info);
    out->type = info.type;
    out->attributes = info.attributes;
    out->size = info.size;
    out->modified = info.modified;
    out->mode = info.mode;
    out->uid = info.uid;
    out->gid = info.gid;
    out->reserved = 0;
    *cookie = (uint64_t)e.slot + 1;
    return 1;
}

static int fat_fstat(struct vfs_file *file, struct file_info *out)
{
    struct fat_node *n = file->node;
    fill_info(volume_of(file->fs), &n->de, n->slot == NO_SLOT, &n->owner, out);
    return 0;
}

static int fat_stat(struct filesystem *fs, const char *path, struct file_info *out)
{
    struct fat_entry e;
    bool is_root;
    struct fat_owner owner;
    struct fat_volume *v = volume_of(fs);
    int err = walk_owned(v, path, strlen(path), &e, &is_root, &owner);
    if (err < 0)
        return err;
    /* An open file's grown size may be in its node only (node_store). */
    struct fat_node *open = is_root ? NULL : node_find(v, e.dir, e.slot);
    fill_info(v, open != NULL ? &open->de : &e.de, is_root, &owner, out);
    return 0;
}

/* SYS_FILE_TIMES (K236; abi/file.h, FILE TIMES). The entry - through its
 * node, which holds the copy an open file writes back. The root folder
 * has no entry: no times (GET 0s, SET -ENOSYS). */
static int fat_times(struct filesystem *fs, const char *path, struct vfs_file *file,
                     struct file_times *out)
{
    struct fat_volume *v = volume_of(fs);
    struct fat_dirent de;
    bool is_root;
    if (path == NULL) {
        struct fat_node *n = file->node;
        is_root = n->slot == NO_SLOT;
        de = n->de;
    } else {
        struct fat_entry e;
        int err = walk(v, path, strlen(path), &e, &is_root);
        if (err < 0)
            return err;
        struct fat_node *open = is_root ? NULL : node_find(v, e.dir, e.slot);
        de = open != NULL ? open->de : e.de;
    }
    memset(out, 0, sizeof *out);
    if (is_root)
        return 0;
    out->modified = out->changed = fat_to_unix(de.modified_date, de.modified_time);
    out->accessed = fat_to_unix(de.accessed_date, 0);
    out->created = fat_to_unix(de.created_date, de.created_time);
    if (out->created != 0 && de.created_tenth < 200) {
        out->created += de.created_tenth / 100;
        out->created_ns = (uint32_t)(de.created_tenth % 100) * 10000000u;
    }
    out->kept = FILE_TIME_ACCESSED | FILE_TIME_MODIFIED | FILE_TIME_CREATED;
    return 0;
}

static int fat_set_times(struct filesystem *fs, const char *path, struct vfs_file *file,
                         const struct file_times *in)
{
    struct fat_volume *v = volume_of(fs);
    if (v->read_only)
        return -EROFS;
    uint16_t a_date = 0, a_time, m_date = 0, m_time;
    uint8_t tenth;
    if ((in->accessed_ns != FILE_TIME_OMIT &&
         !fat_stamp(in->accessed, in->accessed_ns, &a_date, &a_time, &tenth)) ||
        (in->modified_ns != FILE_TIME_OMIT &&
         !fat_stamp(in->modified, in->modified_ns, &m_date, &m_time, &tenth)))
        return -EINVAL;                 /* before 1980 or after 2107 */
    struct fat_node *n;
    if (path == NULL) {
        n = file->node;
        n->refs++;
    } else {
        struct fat_entry e;
        bool is_root;
        int err = walk(v, path, strlen(path), &e, &is_root);
        if (err < 0)
            return err;
        if (is_root)
            return -ENOSYS;
        n = node_get(v, &e);
        if (n == NULL)
            return -ENOMEM;
    }
    int err = -ENOSYS;
    if (n->slot != NO_SLOT) {
        if (in->accessed_ns != FILE_TIME_OMIT)
            n->de.accessed_date = a_date;           /* the day only */
        if (in->modified_ns != FILE_TIME_OMIT) {
            n->de.modified_date = m_date;
            n->de.modified_time = m_time;           /* 2 s steps */
        }
        err = node_store(v, n);
    }
    node_put(n);
    return err;
}

/* chmod: FAT keeps only "read-only" - set when the mode has no w bit at
 * all, cleared otherwise. The other bits can't be stored (see FAT_MODE);
 * stat shows what was kept. The root folder has no attributes. */
static int fat_chmod(struct filesystem *fs, const char *path, uint32_t mode)
{
    struct fat_volume *v = volume_of(fs);
    struct fat_entry e;
    bool is_root;
    int err = walk(v, path, strlen(path), &e, &is_root);
    if (err < 0)
        return err;
    if (is_root)
        return (mode & FILE_MODE_ALL_W) ? 0 : -ENOSYS;
    uint8_t attr = (mode & FILE_MODE_ALL_W) ? (uint8_t)(e.de.attr & ~ATTR_READ_ONLY)
                                            : (uint8_t)(e.de.attr | ATTR_READ_ONLY);
    if (attr == e.de.attr)
        return 0;
    /* Through the node: if the file is open, its node holds the copy of
     * the entry that is written back later - it must have the change. */
    struct fat_node *n = node_get(v, &e);
    if (n == NULL)
        return -ENOMEM;
    n->de.attr = (uint8_t)((n->de.attr & ~ATTR_READ_ONLY) | (attr & ATTR_READ_ONLY));
    err = node_store(v, n);
    node_put(n);
    return err;
}

static int fat_mkdir(struct filesystem *fs, const char *path)
{
    struct fat_volume *v = volume_of(fs);
    uint32_t parent;
    const char *name;
    int err = walk_parent(v, path, &parent, &name);
    if (err == 0)
        err = check_name(name, strlen(name));
    if (err < 0)
        return err;
    struct fat_entry e;
    err = dir_lookup(v, parent, name, strlen(name), &e);
    if (err == 0)
        return -EEXIST;
    if (err != -ENOENT)
        return err;

    uint32_t cluster;
    err = alloc_cluster(v, 0, true, &cluster);
    if (err < 0)
        return err;
    /* "." points to itself, ".." to the parent (0 if that's the root). */
    struct fat_dirent dot;
    new_entry_template(&dot, ATTR_DIRECTORY, cluster);
    memcpy(dot.name, ".          ", 11);
    err = slot_write(v, cluster, 0, &dot);
    if (err == 0) {
        memcpy(dot.name, "..         ", 11);
        set_entry_cluster(&dot, parent == v->root_cluster ? 0 : parent);
        err = slot_write(v, cluster, 1, &dot);
    }
    /* The new folder's cluster (zeros, "." and "..") and its FAT link on
     * the disk BEFORE the entry naming it: otherwise a cut can leave the
     * entry over a cluster still holding an old file's bytes, read as
     * folder entries naming random clusters (audit 9, K1008). */
    if (err == 0)
        err = write_barrier(v);
    if (err == 0) {
        struct fat_dirent template;
        new_entry_template(&template, ATTR_DIRECTORY, cluster);
        err = entry_create(v, parent, name, strlen(name), &template, &e);
    }
    if (err < 0) {
        free_chain(v, cluster);
    } else {
        layout_changed(v, parent);
        dir_changed(v, path);
    }
    return err;
}

/* Common part of unlink and rmdir. */

static int remove_entry(struct filesystem *fs, const char *path, bool want_dir)
{
    struct fat_volume *v = volume_of(fs);
    struct fat_entry e;
    bool is_root;
    int err = walk(v, path, strlen(path), &e, &is_root);
    if (err < 0)
        return err;
    if (is_root)
        return -EBUSY;
    bool is_dir = e.de.attr & ATTR_DIRECTORY;
    if (is_dir != want_dir)
        return want_dir ? -ENOTDIR : -EISDIR;
    if (entry_is_open(v, &e))
        return -EBUSY;
    if (e.de.attr & ATTR_READ_ONLY)
        return -EACCES;                 /* Windows refuses too */
    uint32_t first = entry_cluster(&e.de);
    if (is_dir) {
        if (!valid_cluster(v, first))
            return -EIO;
        err = dir_check_empty(v, first);
        if (err < 0)
            return err;
    }
    err = entry_delete(v, &e);
    if (err == 0)
        dir_changed(v, path);
    /* The entry gone on the disk BEFORE its clusters are freed: the cache
     * writes back sorted by sector, the FAT before the directory, and a
     * power cut between the two used to leave the entry pointing at freed
     * clusters - which the check could only cut to an empty file (found by
     * fs/powercut_test.c). With the barrier a cut leaves the whole file or
     * none, and at worst lost clusters. A file without clusters needs none. */
    if (err == 0 && first != 0)
        err = write_barrier(v);
    if (err == 0 && first != 0)
        err = free_chain(v, first);
    if (is_dir)
        layout_changed(v, e.dir);
    return err;
}

static int fat_unlink(struct filesystem *fs, const char *path)
{
    return remove_entry(fs, path, false);
}

static int fat_rmdir(struct filesystem *fs, const char *path)
{
    return remove_entry(fs, path, true);
}

/*
 * Is directory `dir` inside (or equal to) the directory starting at
 * `cluster`? Walks up through the ".." entries. The VFS already refuses
 * "move a directory into itself" by comparing paths, but FAT names are
 * case-insensitive and have 8.3 aliases: "/disk/dir" -> "/disk/DIR/sub"
 * looks harmless as text and would cut the directory off from the tree.
 */
static int dir_is_inside(struct fat_volume *v, uint32_t dir, uint32_t cluster, bool *inside)
{
    *inside = false;
    for (int depth = 0; depth < 4096; depth++) {
        if (dir == cluster) {
            *inside = true;
            return 0;
        }
        if (dir == v->root_cluster)
            return 0;
        struct fat_dirent dotdot;
        int err = slot_read(v, dir, 1, &dotdot);
        if (err < 0)
            return err;
        if (memcmp(dotdot.name, "..         ", 11) != 0)
            return -EIO;                    /* a directory without ".." */
        dir = dotdot_cluster(v, &dotdot);
        if (dir == 0)
            return -EIO;
    }
    return -EIO;                            /* deeper than possible: a loop */
}

/* Everything changed so far on the disk before the next write: the FAT
 * sector kept in memory into the cache, the cache to the disk. What
 * orders the steps of fat_rename and fat_replace. */
static int write_barrier(struct fat_volume *v)
{
    int err = window_flush(v);
    int err2 = block_sync(v->dev);
    return err < 0 ? err : err2;
}

static int fat_rename(struct filesystem *fs, const char *from, const char *to)
{
    struct fat_volume *v = volume_of(fs);
    struct fat_entry source, existing, created;
    bool is_root;
    int err = walk(v, from, strlen(from), &source, &is_root);
    if (err < 0)
        return err;
    if (is_root)
        return -EBUSY;
    if (entry_is_open(v, &source))
        return -EBUSY;
    uint32_t parent;
    const char *name;
    err = walk_parent(v, to, &parent, &name);
    if (err == 0)
        err = check_name(name, strlen(name));
    if (err < 0)
        return err;
    err = dir_lookup(v, parent, name, strlen(name), &existing);
    if (err == 0 && !(existing.dir == source.dir && existing.slot == source.slot))
        return -EEXIST;                     /* (the same entry: a case change) */
    if (err < 0 && err != -ENOENT)
        return err;
    if (source.de.attr & ATTR_DIRECTORY) {
        bool inside;
        uint32_t source_dir;
        err = subdir_cluster(v, &source.de, &source_dir);
        if (err == 0)
            err = dir_is_inside(v, parent, source_dir, &inside);
        if (err < 0)
            return err;
        if (inside)
            return -EINVAL;
    }

    /* New entry first, old one removed after: a crash in between leaves two
     * names for the file, which the check takes back to one (the second it
     * finds goes: repair_entry, when the first is a file whose clusters
     * start at the same one) - the rename then didn't happen, or did. An
     * empty file has no clusters to tell its names by, so a cut rename of
     * one leaves two empty files (nothing is lost; the check can't tell
     * them from two files made empty on purpose).
     * Barriers make that order the disk's too, as the cache writes sectors
     * back in its own order (found by agent_log_rotation_survives_power_
     * cuts, K430):
     *   - the new entry whole before the old one goes: else a cut that
     *     kept only the deletion lost the file under both names, or kept
     *     the new short entry without its long name;
     *   - the old short entry before its long-name slots, when they are
     *     in another sector: else a cut that kept only the long name's
     *     deletion left the old file under its 8.3 alias, a third name.
     *     Long-name slots orphaned by a cut name nothing (the slot after
     *     them is free, and a short entry put there later fails their
     *     checksum: scan_entry); they only keep their few slots.
     * One or two syncs per rename; a FAT rename is not on a hot path
     * (saves over a file use fat_replace). */
    err = entry_create(v, parent, name, strlen(name), &source.de, &created);
    if (err == 0)
        err = write_barrier(v);
    if (err == 0)
        err = slot_mark_free(v, source.dir, source.slot);
    if (err == 0 && source.first_slot < source.slot &&
        source.first_slot / (SECTOR / 32) != source.slot / (SECTOR / 32))
        err = write_barrier(v);
    for (uint32_t s = source.first_slot; s < source.slot && err == 0; s++)
        err = slot_mark_free(v, source.dir, s);
    if (err == 0 && (source.de.attr & ATTR_DIRECTORY) && parent != source.dir) {
        /* A moved directory's ".." must point to its new parent. */
        uint32_t cluster = entry_cluster(&source.de);
        struct fat_dirent dotdot;
        if (valid_cluster(v, cluster) && slot_read(v, cluster, 1, &dotdot) == 0 &&
            memcmp(dotdot.name, "..         ", 11) == 0) {
            set_entry_cluster(&dotdot, parent == v->root_cluster ? 0 : parent);
            err = slot_write(v, cluster, 1, &dotdot);
        }
    }
    if (source.de.attr & ATTR_DIRECTORY) {
        layout_changed(v, source.dir);
        layout_changed(v, parent);
    }
    if (err == 0) {
        dir_changed(v, from);
        dir_changed(v, to);
    }
    return err;
}

/*
 * Replace (struct fs_ops; docs/SAFE_SAVING.md): the file `from` takes the
 * place of the file `to`. Its directory entry is the one thing that
 * changes from old to new, and that is ONE 32-byte slot in one sector:
 *
 *   0. a barrier - the new file's data, its chain and its entry on the
 *      disk (the saver synced it already; this costs nothing then);
 *   1. the new file's own entry (and its long name) deleted, barrier: its
 *      clusters belong to no entry now. A cut here leaves the old file
 *      under its name and the new one's clusters lost (the volume is
 *      marked dirty: a check gives them back);
 *   2. the old file's short entry rewritten in place - its name, long
 *      name and creation time kept, the new file's first cluster, size,
 *      attributes and times in it - barrier. That one sector write is
 *      the moment the name changes: before it the name has the whole old
 *      file, after it the whole new one;
 *   3. the old file's clusters freed (only now: freed before the entry
 *      reached the disk, they could be reused under it).
 * No cut leaves two entries sharing clusters, and none leaves the name
 * missing. A rename that deletes the old file and renames would need two
 * directory writes in different places (FAT32 directories are clusters
 * anywhere on the disk), with a moment between them without the name.
 */
static int fat_replace(struct filesystem *fs, const char *from, const char *to)
{
    struct fat_volume *v = volume_of(fs);
    if (v->read_only)
        return -EROFS;
    struct fat_entry source, target;
    bool is_root;
    int err = walk(v, from, strlen(from), &source, &is_root);
    if (err == 0 && is_root)
        err = -EBUSY;
    if (err < 0)
        return err;
    err = walk(v, to, strlen(to), &target, &is_root);
    if (err == -ENOENT ||
        (err == 0 && target.dir == source.dir && target.slot == source.slot))
        return fat_rename(fs, from, to);    /* not there, or a case change */
    if (err == 0 && is_root)
        err = -EBUSY;
    if (err < 0)
        return err;
    if ((source.de.attr | target.de.attr) & ATTR_DIRECTORY)
        return -EISDIR;
    if (entry_is_open(v, &source) || entry_is_open(v, &target))
        return -EBUSY;
    if (target.de.attr & ATTR_READ_ONLY)
        return -EACCES;                     /* as deleting it */
    uint32_t old_first = entry_cluster(&target.de);

    err = write_barrier(v);                 /* 0 */
    if (err == 0)
        err = entry_delete(v, &source);     /* 1 */
    if (err == 0)
        err = write_barrier(v);
    if (err < 0)
        return err;
    struct fat_dirent d = source.de;        /* 2 */
    memcpy(d.name, target.de.name, sizeof d.name);
    d.nt_case = target.de.nt_case;
    d.created_tenth = target.de.created_tenth;
    d.created_time = target.de.created_time;
    d.created_date = target.de.created_date;
    err = slot_write(v, target.dir, target.slot, &d);
    if (err == 0)
        err = write_barrier(v);
    if (err < 0) {
        klog_warn("fat: %s: replacing %s failed half way (%s); a check gives back the space "
                  "it leaves", v->dev->name, to, error_name(err));
        return err;
    }
    dir_changed(v, from);
    dir_changed(v, to);
    if (old_first != 0 && old_first != entry_cluster(&d))
        err = free_chain(v, old_first);     /* 3 */
    return err;
}

static int fat_sync(struct filesystem *fs)
{
    struct fat_volume *v = volume_of(fs);
    if (v->read_only)
        return 0;
    int err = sizes_settle(v);
    if (err == 0)
        err = window_flush(v);
    int err2 = fsinfo_write(v);
    int err3 = block_sync(v->dev);
    return err < 0 ? err : err2 < 0 ? err2 : err3;
}

/* fsync (struct fs_ops): the data and the FAT first, then the grown size
 * in the entry (sizes_settle), then the cache again. FSInfo's
 * free count is only a hint (a check recounts it): left for the volume's
 * next sync, so a file's sync costs no extra sector. */
static int fat_fsync(struct vfs_file *file)
{
    struct fat_volume *v = volume_of(file->fs);
    if (v->read_only)
        return 0;
    int err = sizes_settle(v);
    if (err == 0)
        err = window_flush(v);
    int err2 = block_sync(v->dev);
    return err < 0 ? err : err2;
}

/* The file system's own name (fs_info.type). */
static const char *fat_type_name(const struct fat_volume *v)
{
    return v->fat_bits == 12 ? "fat12" : v->fat_bits == 16 ? "fat16" : "fat32";
}

static int fat_statfs(struct filesystem *fs, struct fs_info *out)
{
    struct fat_volume *v = volume_of(fs);
    if (v->free_count == FREE_UNKNOWN) {
        int err = count_free(v);
        if (err < 0)
            return err;
    }
    memset(out, 0, sizeof *out);
    strlcpy(out->type, fat_type_name(v), sizeof out->type);
    strlcpy(out->label, v->label, sizeof out->label);
    out->block_size = v->cluster_size;
    out->total_bytes = (uint64_t)v->cluster_count * v->cluster_size;
    out->free_bytes = (uint64_t)v->free_count * v->cluster_size;
    out->read_only = v->read_only;
    return 0;
}

/* Set or clear the "unmounted cleanly" bit in FAT[1] (FAT12 has none). */
static int set_clean(struct fat_volume *v, bool clean)
{
    uint32_t bit = fat1_clean_bit(v), raw;
    if (bit == 0)
        return 0;
    int err = fat_raw_get(v, 1, &raw);
    if (err == 0) {
        uint32_t updated = clean ? raw | bit : raw & ~bit;
        if (updated != raw)
            err = fat_raw_set(v, 1, updated);
    }
    return err;
}

static void free_volume(struct fat_volume *v)
{
    list_for_each_safe(link, &v->nodes)
        kfree(list_entry(link, struct fat_node, link));
    kfree(v->zero);
    kfree(v);
}

static void fat_unmount(struct filesystem *fs)
{
    struct fat_volume *v = volume_of(fs);
    list_for_each(node, &v->nodes)              /* only kept ones (fat_close) */
        KASSERT(list_entry(node, struct fat_node, link)->refs == 0);
    if (!v->read_only) {
        /* Order matters: first make EVERYTHING durable, then mark the
         * volume clean, then write that one bit. Setting "clean" first
         * would let it reach the disk before the data it vouches for -
         * FAT sector 0, which holds the bit, is the very first sector the
         * sorted cache sync writes - and a power cut in between would
         * leave a damaged volume that claims to be fine. */
        int err = fat_sync(fs);
        if (err == 0)
            err = set_clean(v, true);
        if (err == 0)
            err = fat_sync(fs);
        if (err < 0)
            klog_warn("fat: %s: writing failed while unmounting (%s)",
                    v->dev->name, error_name(err));
    }
    drop_kept(v);
    block_put_user(v->dev);
    free_volume(v);
}

static const struct fs_ops fat_ops = {
    .reads_from_media = true,       /* cluster_io's reads: block_read_file_data */
    .open = fat_open, .close = fat_close, .read = fat_read, .write = fat_write,
    .truncate = fat_truncate, .readdir = fat_readdir, .listing_keeps_place = true, .fstat = fat_fstat,
    .stat = fat_stat, .mkdir = fat_mkdir, .unlink = fat_unlink, .rmdir = fat_rmdir,
    .rename = fat_rename, .replace = fat_replace, .sync = fat_sync, .fsync = fat_fsync,
    .statfs = fat_statfs, .unmount = fat_unmount,
    .chmod = fat_chmod, .times = fat_times, .set_times = fat_set_times,                 /* no chown: FAT has no owners (-ENOSYS) */
};

/*
 * The system disk (storage_mount_system_disk) keeps its last clusters for
 * root and the services: 1% of the volume, at least 2 MiB, at most 64 MiB,
 * never more than an eighth of it. Decided for the owner (audit 9,
 * K1011): ext4 keeps 5% for root; a FAT32 system disk holds only small
 * stores and logs beside the people's files, so less does.
 */
void fat_reserve_for_system(struct filesystem *fs)
{
    struct fat_volume *v = volume_of(fs);
    uint64_t want = v->cluster_count / 100;
    uint64_t low = (2ull << 20) / v->cluster_size, high = (64ull << 20) / v->cluster_size;
    if (want < low)
        want = low;
    if (want > high)
        want = high;
    if (want > v->cluster_count / 8)
        want = v->cluster_count / 8;
    v->root_reserve = (uint32_t)want;
}

uint32_t fat_reserved_clusters(struct filesystem *fs)
{
    return volume_of(fs)->root_reserve;
}

bool fat_is_fat(const struct filesystem *fs)
{
    return fs->ops == &fat_ops;
}

bool fat_steps(struct filesystem *fs, uint64_t *slots_read, uint64_t *chain_steps)
{
    if (fs == NULL || !fat_is_fat(fs))
        return false;
    mutex_lock(&fs->lock);
    *slots_read = volume_of(fs)->slots_read;
    *chain_steps = volume_of(fs)->chain_steps;
    mutex_unlock(&fs->lock);
    return true;
}

/* --------------------------------------------------------------- mount -- */

/* Check a boot sector and work out the geometry. */
static int parse_boot_sector(const uint8_t *sector, uint64_t device_sectors,
                             struct fat_volume *v)
{
    const struct fat_bpb *b = (const struct fat_bpb *)sector;
    if (sector[510] != 0x55 || sector[511] != 0xAA)
        return -EINVAL;
    uint32_t spc = b->sectors_per_cluster;
    if (b->bytes_per_sector != SECTOR || spc == 0 || spc > 128 || (spc & (spc - 1)) ||
        b->reserved_sectors == 0 || b->fat_count == 0 || b->fat_count > 4)
        return -EINVAL;
    uint64_t total = b->total_sectors16 ? b->total_sectors16 : b->total_sectors32;
    if (total == 0)
        return -EINVAL;
    if (total > device_sectors)
        return -EIO;                        /* the volume says it's bigger than the device */

    /*
     * FAT32 the way Linux recognises it: no fixed root directory and no
     * 16-bit FAT size. Such a volume is FAT32 whatever its cluster count
     * (Linux's mkfs.fat makes small ones, and Kovalen always read them):
     * its FAT has 32-bit entries, which no rule about counts changes.
     */
    bool fat32 = b->root_entries == 0 && b->fat_size16 == 0;
    if (fat32 && (b->fat_size32 == 0 || b->version != 0))
        return -EINVAL;
    /* FAT12/16 have both, and a jump instruction and a media byte, as
     * every formatter writes them (the checks keep other data from being
     * taken for a FAT12 volume: its BPB has few other fields to check). */
    if (!fat32 && (b->root_entries == 0 || b->fat_size16 == 0 ||
                   !(sector[0] == 0xE9 || (sector[0] == 0xEB && sector[2] == 0x90)) ||
                   !(b->media == 0xF0 || b->media >= 0xF8)))
        return -EINVAL;
    uint32_t fat_size = fat32 ? b->fat_size32 : b->fat_size16;
    uint32_t root_sectors = ((uint32_t)b->root_entries * 32 + SECTOR - 1) / SECTOR;
    uint64_t root_start = b->reserved_sectors + (uint64_t)b->fat_count * fat_size;
    uint64_t data_start = root_start + root_sectors;
    if (data_start >= total)
        return -EINVAL;
    /* Microsoft's rule: the count of clusters decides the FAT's type. */
    uint64_t clusters = (total - data_start) / spc;
    uint32_t bits = fat32 ? 32 : clusters <= FAT12_MAX_CLUSTERS ? 12
                  : clusters <= FAT16_MAX_CLUSTERS ? 16 : 0;
    if (bits == 0)
        return -EINVAL;                     /* FAT32's count without FAT32's fields */
    uint64_t fat_capacity = bits == 32 ? (uint64_t)fat_size * (SECTOR / 4)
                          : bits == 16 ? (uint64_t)fat_size * (SECTOR / 2)
                          : (uint64_t)fat_size * SECTOR * 2 / 3;
    if (fat_capacity < 3)
        return -EINVAL;
    if (clusters + 2 > fat_capacity)
        clusters = fat_capacity - 2;        /* the FAT can't describe more */
    if (clusters == 0 || clusters > FAT_MAX_CLUSTERS)
        return -EINVAL;

    v->fat_bits = bits;
    v->sectors_per_cluster = spc;
    v->cluster_size = spc * SECTOR;
    v->reserved_sectors = b->reserved_sectors;
    v->fat_count = b->fat_count;
    v->fat_size = fat_size;
    v->data_start = (uint32_t)data_start;
    v->cluster_count = (uint32_t)clusters;
    v->max_cluster = (uint32_t)clusters + 1;
    if (!fat32) {
        /* No FSInfo, no backup boot sector, every FAT copy in use. */
        v->root_cluster = FIXED_ROOT;
        v->root_start = (uint32_t)root_start;
        v->root_slots = b->root_entries;
        v->fsinfo_sector = 0;
        v->mirror = true;
        v->active_fat = 0;
        return 0;
    }
    v->root_cluster = b->root_cluster;
    v->root_start = 0;
    v->root_slots = 0;
    v->fsinfo_sector = b->fsinfo_sector > 0 && b->fsinfo_sector < b->reserved_sectors
                       ? b->fsinfo_sector : 0;
    v->mirror = !(b->ext_flags & 0x80);
    v->active_fat = b->ext_flags & 0x0F;
    if (!valid_cluster(v, v->root_cluster) || (!v->mirror && v->active_fat >= v->fat_count))
        return -EINVAL;
    return 0;
}

/* The end of the BPB (label, serial number) of a parsed volume. */
static const struct fat_ebpb *boot_extension(const struct fat_volume *v, const uint8_t *boot)
{
    return (const struct fat_ebpb *)(boot + (v->fat_bits == 32 ? EBPB_FAT32 : EBPB_FAT16));
}

uint32_t fat_probe_bits(struct block_device *dev)
{
    uint8_t *sector = kmalloc(SECTOR);
    struct fat_volume *v = kzalloc(sizeof *v);
    bool ok = sector && v && block_read(dev, 0, 1, sector) == 0 &&
              parse_boot_sector(sector, dev->sectors, v) == 0;
    uint32_t bits = ok ? v->fat_bits : 0;
    kfree(sector);
    kfree(v);
    return bits;
}

bool fat_probe(struct block_device *dev)
{
    return fat_probe_bits(dev) != 0;
}

static void trim_label(const char *raw, char out[12])
{
    memcpy(out, raw, 11);
    out[11] = '\0';
    for (int i = 10; i >= 0 && out[i] == ' '; i--)
        out[i] = '\0';
    if (strcmp(out, "NO NAME") == 0)
        out[0] = '\0';
    for (int i = 0; out[i]; i++)
        if ((unsigned char)out[i] < 0x20 || (unsigned char)out[i] >= 0x80)
            out[i] = '?';
}

/* The label is in the root directory (where Windows writes it), or else in
 * the boot sector. */
static void read_label(struct fat_volume *v, const struct fat_ebpb *b)
{
    struct dir_scan s;
    scan_start(&s, v, v->root_cluster, 0);
    struct fat_dirent *d;
    uint32_t slot;
    while (scan_raw(&s, &d, &slot) > 0 && d->name[0] != SLOT_END) {
        if (d->name[0] != SLOT_FREE && (d->attr & ATTR_LFN_MASK) != ATTR_LFN &&
            (d->attr & (ATTR_VOLUME_ID | ATTR_DIRECTORY)) == ATTR_VOLUME_ID) {
            trim_label((const char *)d->name, v->label);
            return;
        }
    }
    if (b->boot_signature == 0x29)
        trim_label(b->volume_label, v->label);
}

static int mount_internal(struct block_device *dev, bool force_read_only,
                          struct filesystem **out)
{
    uint8_t *boot = kmalloc(SECTOR);
    struct fat_volume *v = kzalloc(sizeof *v);
    struct filesystem *fs = kzalloc(sizeof *fs);
    int err = boot && v && fs ? 0 : -ENOMEM;
    if (err == 0)
        err = block_read(dev, 0, 1, boot);
    if (err == 0)
        err = parse_boot_sector(boot, dev->sectors, v);
    if (err == 0) {
        v->zero = kzalloc(v->cluster_size);
        if (v->zero == NULL)
            err = -ENOMEM;
    }
    if (err < 0) {
        kfree(boot);
        if (v)
            kfree(v->zero);
        kfree(v);
        kfree(fs);
        return err;
    }
    v->dev = dev;
    v->read_only = dev->read_only || force_read_only;
    list_init(&v->nodes);
    v->free_count = FREE_UNKNOWN;
    v->next_free = 2;

    /* Was it unmounted cleanly? (FAT12 doesn't say: it is taken as clean.) */
    uint32_t fat1 = 0;
    err = fat1_clean_bit(v) ? fat_raw_get(v, 1, &fat1) : -ENOSYS;
    v->was_dirty = err == 0 && !(fat1 & fat1_clean_bit(v));
    if (err == 0 && !(fat1 & fat1_no_errors_bit(v)))
        klog_warn("fat: %s: the volume has recorded disk errors", dev->name);

    /* FSInfo is only a hint, and only believable after a clean unmount. */
    if (v->fsinfo_sector && block_read(dev, v->fsinfo_sector, 1, v->io) == 0) {
        const struct fat_fsinfo *info = (const struct fat_fsinfo *)v->io;
        if (info->lead_signature == FSINFO_LEAD && info->struct_signature == FSINFO_STRUCT) {
            if (!v->was_dirty && info->free_count <= v->cluster_count)
                v->free_count = info->free_count;
            if (valid_cluster(v, info->next_free))
                v->next_free = info->next_free;
        }
    }
    const struct fat_ebpb *ext = boot_extension(v, boot);
    read_label(v, ext);
    if (ext->boot_signature == 0x29)    /* else not valid */
        v->serial = ext->volume_id;
    kfree(boot);
    detect_layout(v);

    if (v->was_dirty)
        klog_warn("fat: %s was not unmounted cleanly; run \"fsck\" to check it",
                dev->name);
    /* A read-write mount that doesn't believe FSInfo's count makes it say
     * "unknown" (or the true count, once a change counted it) at the next
     * sync: a clean unmount must never leave behind a stale count that
     * the next mount would trust. */
    if (!v->read_only && v->fsinfo_sector != 0 && v->free_count == FREE_UNKNOWN)
        v->fsinfo_dirty = true;
    /* Mark it in use: if we crash now, the next mount will know. */
    if (!v->read_only && (set_clean(v, false) < 0 || window_flush(v) < 0)) {
        klog_warn("fat: %s: can't write to the volume; mounting read-only", dev->name);
        v->window_dirty = false;
        v->read_only = true;
    }

    vfs_filesystem_init(fs, &fat_ops, fat_type_name(v), v);
    fs->device = dev;
    fs->volume_serial = v->serial;
    fs->read_only = v->read_only;
    fs->ignore_case = true;
    block_get_user(dev);
    *out = fs;
    return 0;
}

int fat_mount(struct block_device *dev, struct filesystem **out)
{
    return mount_internal(dev, false, out);
}

int fat_mount_private(struct block_device *dev, bool read_only, struct filesystem **out)
{
    return mount_internal(dev, read_only, out);
}

void fat_unmount_private(struct filesystem *fs)
{
    KASSERT(fat_is_fat(fs));
    mutex_lock(&fs->lock);
    fat_unmount(fs);
    mutex_unlock(&fs->lock);
    kfree(fs);
}

/* -------------------------------------------------------------- format -- */

/* Cluster size for a volume size, from Microsoft's FAT32 table. */
static uint32_t format_cluster_sectors(uint64_t sectors)
{
    if (sectors <= 532480)              /* up to 260 MiB: 512 B  */
        return 1;
    if (sectors <= 16777216)            /* up to 8 GiB:   4 KiB  */
        return 8;
    if (sectors <= 33554432)            /* up to 16 GiB:  8 KiB  */
        return 16;
    if (sectors <= 67108864)            /* up to 32 GiB:  16 KiB */
        return 32;
    return 64;                          /* bigger:        32 KiB */
}

#define FORMAT_RESERVED 32
#define FORMAT_FATS     2
#define FORMAT_CHUNK    128             /* sectors zeroed per write (64 KiB) */

static int zero_sectors(struct block_device *dev, uint64_t start, uint64_t count,
                        const uint8_t *zero)
{
    while (count > 0) {
        size_t n = count < FORMAT_CHUNK ? (size_t)count : FORMAT_CHUNK;
        int err = block_write(dev, start, n, zero);
        if (err < 0)
            return err;
        start += n;
        count -= n;
    }
    return 0;
}

/* The layout of a new volume of `total` sectors whose FAT has room to
 * grow to `grow_limit` (see fat_format_ex). -ENOSPC if FAT32 can't be. */
struct format_layout {
    uint64_t total;
    uint32_t spc, fat_size;
    uint64_t data_start, clusters;
};

static int format_plan(uint64_t sectors, uint64_t grow_limit, struct format_layout *l)
{
    uint64_t total = sectors;
    if (total > 0xFFFFFFFFu)
        total = 0xFFFFFFFFu;                /* FAT32's limit: 2 TiB */
    if (total <= FORMAT_RESERVED + 64)
        return -ENOSPC;
    uint32_t spc = format_cluster_sectors(total);
    /* Microsoft's formula for the FAT size. */
    uint64_t tmp1 = total - FORMAT_RESERVED;
    uint64_t tmp2 = (256ull * spc + FORMAT_FATS) / 2;
    uint32_t fat_size = (uint32_t)((tmp1 + tmp2 - 1) / tmp2);
    /* Room to grow: entries for the clusters of `grow_limit` sectors, at
     * most 1/128 of the volume per copy, at most FAT32's cluster limit. */
    if (grow_limit > 0xFFFFFFFFu)
        grow_limit = 0xFFFFFFFFu;
    if (grow_limit > total) {
        uint64_t want = (grow_limit - FORMAT_RESERVED) / spc + 2;
        if (want > (uint64_t)FAT_MAX_CLUSTERS + 2)
            want = (uint64_t)FAT_MAX_CLUSTERS + 2;
        uint64_t big = (want * 4 + SECTOR - 1) / SECTOR;
        uint64_t cap = total / 128;
        if (big > cap)
            big = cap;
        if (big > fat_size) {
            uint64_t start = FORMAT_RESERVED + (uint64_t)FORMAT_FATS * big;
            /* Only if it still leaves a proper FAT32 volume. */
            if (total > start + spc && (total - start) / spc >= 65525)
                fat_size = (uint32_t)big;
        }
    }
    uint64_t data_start = FORMAT_RESERVED + (uint64_t)FORMAT_FATS * fat_size;
    if (total <= data_start + spc)
        return -ENOSPC;
    uint64_t clusters = (total - data_start) / spc;
    /* Below 65525 clusters, Windows would take it for FAT16. */
    if (clusters < 65525 || clusters > FAT_MAX_CLUSTERS)
        return -ENOSPC;
    l->total = total;
    l->spc = spc;
    l->fat_size = fat_size;
    l->data_start = data_start;
    l->clusters = clusters;
    return 0;
}

int fat_format_fits(uint64_t sectors)
{
    struct format_layout l;
    return format_plan(sectors, 0, &l);
}

static void say_progress(const struct fat_progress *p, uint32_t permille, const char *phase)
{
    if (p != NULL && p->report != NULL)
        p->report(p->context, permille > 1000 ? 1000 : permille, phase);
}

int fat_format(struct block_device *dev, const char *label)
{
    return fat_format_ex(dev, label, 0, NULL);
}

int fat_format_ex(struct block_device *dev, const char *label, uint64_t grow_limit,
                  const struct fat_progress *progress)
{
    if (dev->read_only)
        return -EROFS;
    if (block_in_use(dev))
        return -EBUSY;
    struct format_layout plan;
    int err = format_plan(dev->sectors, grow_limit, &plan);
    if (err < 0)
        return err;
    uint64_t total = plan.total, data_start = plan.data_start, clusters = plan.clusters;
    uint32_t spc = plan.spc, fat_size = plan.fat_size;

    uint8_t *zero = kzalloc(FORMAT_CHUNK * SECTOR);
    uint8_t *sector = kzalloc(SECTOR);
    if (zero == NULL || sector == NULL) {
        kfree(zero);
        kfree(sector);
        return -ENOMEM;
    }

    /* 1. Clear the reserved area, both FATs and the root cluster, so no old
     *    data can be mistaken for directory entries. (The bulk of the
     *    work: progress is reported as it goes.) */
    uint64_t to_zero = data_start + spc;
    for (uint64_t done = 0; err == 0 && done < to_zero;) {
        uint64_t n = to_zero - done < 16 * FORMAT_CHUNK ? to_zero - done : 16 * FORMAT_CHUNK;
        err = zero_sectors(dev, done, n, zero);
        done += n;
        say_progress(progress, (uint32_t)(done * 900 / to_zero),
                     "Clearing the file allocation tables");
    }

    /* 2. The boot sector. */
    char raw_label[11];
    memset(raw_label, ' ', sizeof raw_label);
    memcpy(raw_label, "NO NAME", 7);
    if (label != NULL && label[0] != '\0') {
        memset(raw_label, ' ', sizeof raw_label);
        for (size_t i = 0; i < 11 && label[i]; i++) {
            char c = ascii_upper(label[i]);
            raw_label[i] = (short_char_ok(c) || c == ' ') ? c : '_';
        }
    }
    int64_t now = 0;
    time_now(&now);
    struct fat_bpb *b = (struct fat_bpb *)sector;
    b->jump[0] = 0xEB; b->jump[1] = 0x58; b->jump[2] = 0x90;
    memcpy(b->oem, "KOVALEN ", 8);
    b->bytes_per_sector = SECTOR;
    b->sectors_per_cluster = (uint8_t)spc;
    b->reserved_sectors = FORMAT_RESERVED;
    b->fat_count = FORMAT_FATS;
    b->media = 0xF8;                        /* a fixed disk */
    b->sectors_per_track = 63;
    b->heads = 255;
    b->hidden_sectors = (uint32_t)(dev->parent ? dev->start : 0);
    b->total_sectors32 = (uint32_t)total;
    b->fat_size32 = fat_size;
    b->root_cluster = 2;
    b->fsinfo_sector = 1;
    b->backup_boot_sector = 6;
    b->drive_number = 0x80;
    b->boot_signature = 0x29;
    b->volume_id = (uint32_t)now ^ (uint32_t)(total * 2654435761u);
    memcpy(b->volume_label, raw_label, 11);
    memcpy(b->fs_type, "FAT32   ", 8);
    /* Boot code: this volume isn't bootable, so just stop the CPU
     * (hlt; jmp back to the hlt). */
    sector[90] = 0xF4; sector[91] = 0xEB; sector[92] = 0xFD;
    sector[510] = 0x55; sector[511] = 0xAA;
    if (err == 0)
        err = block_write(dev, 0, 1, sector);
    if (err == 0)
        err = block_write(dev, 6, 1, sector);       /* the backup copy */

    /* 3. FSInfo (and its backup), and the third boot sector Windows writes. */
    memset(sector, 0, SECTOR);
    struct fat_fsinfo *info = (struct fat_fsinfo *)sector;
    info->lead_signature = FSINFO_LEAD;
    info->struct_signature = FSINFO_STRUCT;
    info->free_count = (uint32_t)clusters - 1;      /* the root uses one */
    info->next_free = 3;
    info->trail_signature = FSINFO_TRAIL;
    if (err == 0)
        err = block_write(dev, 1, 1, sector);
    if (err == 0)
        err = block_write(dev, 7, 1, sector);
    memset(sector, 0, SECTOR);
    sector[510] = 0x55; sector[511] = 0xAA;
    if (err == 0)
        err = block_write(dev, 2, 1, sector);
    if (err == 0)
        err = block_write(dev, 8, 1, sector);

    /* 4. The first FAT sector of each copy: media byte, the clean and
     *    no-errors bits, and the root directory's one-cluster chain. */
    memset(sector, 0, SECTOR);
    uint32_t first_entries[3] = { 0x0FFFFF00u | 0xF8, FAT_EOC, FAT_EOC };
    memcpy(sector, first_entries, sizeof first_entries);
    for (uint32_t copy = 0; copy < FORMAT_FATS && err == 0; copy++)
        err = block_write(dev, FORMAT_RESERVED + (uint64_t)copy * fat_size, 1, sector);

    /* 5. The volume label as the root directory's first entry. */
    if (err == 0 && label != NULL && label[0] != '\0') {
        memset(sector, 0, SECTOR);
        struct fat_dirent *d = (struct fat_dirent *)sector;
        memcpy(d->name, raw_label, 11);
        d->attr = ATTR_VOLUME_ID;
        touch_modified(d);
        err = block_write(dev, data_start, 1, sector);
    }
    say_progress(progress, 950, "Writing everything to the disk");
    if (err == 0)
        err = block_sync(dev);
    if (err == 0)
        say_progress(progress, 1000, "Formatted");
    kfree(zero);
    kfree(sector);
    return err;
}

/* --------------------------------------------------------------- check -- */

struct check_state {
    struct fat_volume       *v;
    bool                     repair;
    uint8_t                 *seen;      /* one bit per cluster                */
    uint8_t                 *starts;    /* a file's first cluster (repair only;
                                         * NULL: none kept, every cross is
                                         * repaired by emptying)              */
    struct fat_check_report *report;
    const struct fat_progress *progress;
    uint32_t                 expected_used;  /* for the progress estimate  */
};

/* Stop? A check that changes nothing may stop anywhere (cancelled); a
 * repair only when asked to stop (stop_repair: the shutdown) and only at
 * the places that call this - before a folder, between the allocation
 * table's runs - where every fix made so far is whole. */
static bool stop_asked(const struct fat_progress *p, bool repair)
{
    if (p == NULL)
        return false;
    if (!repair)
        return p->cancelled != NULL && p->cancelled(p->context);
    return p->stop_repair != NULL && p->stop_repair(p->context);
}

static bool check_cancelled(const struct check_state *c)
{
    return stop_asked(c->progress, c->repair);
}

static bool seen(struct check_state *c, uint32_t cluster)
{
    return c->seen[cluster / 8] & (1u << (cluster % 8));
}

static void mark_seen(struct check_state *c, uint32_t cluster)
{
    c->seen[cluster / 8] |= (uint8_t)(1u << (cluster % 8));
}

enum chain_problem { CHAIN_OK, CHAIN_BAD, CHAIN_CROSS, CHAIN_LONG, CHAIN_SHORT };

/*
 * Walk and mark one chain. For files, `size` gives the expected length.
 * Returns the problem found; *kept / *last describe the good part of the
 * chain (the clusters before the problem).
 */
static int check_chain(struct check_state *c, uint32_t first, bool is_dir, uint32_t size,
                       enum chain_problem *problem, uint32_t *kept, uint32_t *last)
{
    struct fat_volume *v = c->v;
    uint32_t limit = chain_limit(v, is_dir, size);
    uint32_t n = 0, cluster = first;
    *problem = CHAIN_OK;
    *last = 0;
    while (first != 0) {
        if (n == limit) {
            *problem = CHAIN_LONG;
            break;
        }
        if (!valid_cluster(v, cluster)) {
            *problem = CHAIN_BAD;
            break;
        }
        if (seen(c, cluster)) {
            *problem = CHAIN_CROSS;
            break;
        }
        uint32_t next;
        int err = fat_get(v, cluster, &next);
        if (err < 0)
            return err;
        if (next == 0 || next == FAT_BAD) {
            *problem = CHAIN_BAD;           /* this cluster isn't really in use */
            break;
        }
        mark_seen(c, cluster);
        c->report->used_clusters++;
        n++;
        *last = cluster;
        if (next >= FAT_EOC_MIN)
            break;
        cluster = next;
    }
    if (*problem == CHAIN_OK && !is_dir && n < limit)
        *problem = CHAIN_SHORT;
    *kept = n;
    return 0;
}

/* Fix an entry whose chain has a problem: end the chain after the good
 * part and make the size fit. Returns true if the entry should be kept. */
static int repair_entry(struct check_state *c, struct fat_entry *e, enum chain_problem problem,
                        uint32_t kept, uint32_t last, bool *keep_entry)
{
    struct fat_volume *v = c->v;
    bool is_dir = e->de.attr & ATTR_DIRECTORY;
    *keep_entry = true;
    int err = 0;
    if (kept == 0) {
        if (is_dir) {
            *keep_entry = false;            /* a directory with no clusters */
            return entry_delete(v, e);
        }
        uint32_t first = entry_cluster(&e->de);
        if (problem == CHAIN_CROSS && c->starts != NULL && valid_cluster(v, first) &&
            (c->starts[first / 8] & (1u << (first % 8)))) {
            /* A second name for a file another FILE entry already has,
             * from the same first cluster: what a rename cut between its
             * two steps leaves (fat_rename). Taking the name away puts the
             * volume back as it was before the rename or after it;
             * emptying it would leave an empty file that never existed.
             * A cross into the middle of a chain, or into a directory's
             * (a damaged chain run into this file's clusters), is not
             * that: the name stays, emptied, as before (the clusters are
             * the other owner's now). */
            *keep_entry = false;
            return entry_delete(v, e);
        }
        set_entry_cluster(&e->de, 0);
        e->de.size = 0;
    } else {
        if (problem != CHAIN_SHORT)
            err = fat_set(v, last, FAT_EOC);
        uint64_t room = (uint64_t)kept * v->cluster_size;
        if (!is_dir && e->de.size > room)
            e->de.size = (uint32_t)room;
    }
    if (err == 0)
        err = slot_write(v, e->dir, e->slot, &e->de);
    return err;
}

static int check_directory_tree(struct check_state *c)
{
    struct fat_volume *v = c->v;
    size_t capacity = 64, depth = 0;
    uint32_t *stack = kmalloc(capacity * sizeof *stack);
    if (stack == NULL)
        return -ENOMEM;

    /* The root directory's own chain (FAT12/16's has none: it is a fixed
     * region of the volume). */
    enum chain_problem problem = CHAIN_OK;
    uint32_t kept, last;
    int err = 0;
    if (!is_fixed_root(v, v->root_cluster))
        err = check_chain(c, v->root_cluster, true, 0, &problem, &kept, &last);
    if (err == 0 && problem != CHAIN_OK) {
        c->report->bad_chains++;
        if (kept == 0) {
            kprintf("[warn] fsck: the root directory is unreadable\n");
            err = -EIO;
        } else if (c->repair && fat_set(v, last, FAT_EOC) == 0) {
            c->report->repaired++;
        }
    }
    if (err == 0)
        stack[depth++] = v->root_cluster;

    while (err == 0 && depth > 0) {
        uint32_t dir = stack[--depth];
        c->report->directories++;
        /* Walking the tree is the first 70%: estimated by the clusters
         * seen against how many are in use (FSInfo's count). */
        if (c->expected_used > 0)
            say_progress(c->progress, (uint32_t)((uint64_t)c->report->used_clusters * 700 /
                                                 c->expected_used),
                         "Checking folders and files");
        if (check_cancelled(c)) {
            err = -ECANCELED;
            break;
        }
        struct dir_scan s;
        struct fat_entry e;
        scan_start(&s, v, dir, 0);
        int r;
        while ((r = scan_entry(&s, &e, NULL)) > 0) {
            /* An open file whose grown size is not in its entry yet
             * (node_store) is checked as its node has it: the clusters it
             * took are its own. (A repair needs no node open.) */
            struct fat_node *open = node_find(v, e.dir, e.slot);
            if (open != NULL)
                e.de = open->de;
            bool is_dir = e.de.attr & ATTR_DIRECTORY;
            uint32_t first = entry_cluster(&e.de);
            if (is_dir)
                first = first ? first : 0xFFFFFFFFu;    /* a dir must have a cluster */
            err = check_chain(c, first, is_dir, e.de.size, &problem, &kept, &last);
            if (err < 0)
                break;
            if (!is_dir && kept > 0 && c->starts != NULL)
                c->starts[first / 8] |= (uint8_t)(1u << (first % 8));  /* its own */
            if (problem == CHAIN_BAD)
                c->report->bad_chains++;
            else if (problem == CHAIN_CROSS)
                c->report->cross_links++;
            else if (problem != CHAIN_OK)
                c->report->size_mismatches++;
            bool keep_entry = true;
            if (problem != CHAIN_OK && c->repair) {
                err = repair_entry(c, &e, problem, kept, last, &keep_entry);
                if (err < 0)
                    break;
                c->report->repaired++;
            }
            if (!keep_entry)
                continue;
            if (!is_dir) {
                c->report->files++;
                continue;
            }
            if (kept == 0)
                continue;
            if (depth == capacity) {
                uint32_t *grown = krealloc(stack, capacity * 2 * sizeof *stack);
                if (grown == NULL) {
                    err = -ENOMEM;
                    break;
                }
                stack = grown;
                capacity *= 2;
            }
            stack[depth++] = entry_cluster(&e.de);
        }
        if (err == 0 && r < 0)
            err = r;
    }
    kfree(stack);
    return err;
}

/*
 * Are the FAT's copies alike, sector for sector (G5)? The driver writes
 * every copy of a FAT sector it changes (window_flush), but a copy whose
 * write failed - quarantined by the block layer and then discarded
 * (block.h WHEN WRITES FAIL: `disk discard`), or a cut between the copies'
 * writes - leaves them different, and Windows' chkdsk would then see two
 * tables. The first copy is the one this driver reads and the one the
 * directory check above was made against, so a repair writes it over the
 * others: after it the volume has one table again, and the one the files
 * were checked with. Only for mirrored FATs (an unmirrored FAT32 uses one
 * copy alone; the others may differ by design). The sector held in memory
 * with changes (the window) is written to every copy by the next flush:
 * it is compared from the window, not from the disk.
 */
static int check_fat_copies(struct fat_volume *v, bool repair, struct fat_check_report *out,
                            const struct fat_progress *progress)
{
    if (!v->mirror || v->fat_count < 2)
        return 0;
    uint8_t *first = kmalloc(SECTOR), *other = kmalloc(SECTOR);
    int err = first != NULL && other != NULL ? 0 : -ENOMEM;
    for (uint32_t s = 0; err == 0 && s < v->fat_size; s++) {
        if (s % 8192 == 0 && stop_asked(progress, repair)) {
            err = -ECANCELED;
            break;
        }
        if (v->window_valid && v->window_dirty && v->window_sector == s)
            continue;                       /* every copy gets the window next */
        err = block_read(v->dev, fat_copy_sector(v, 0, s), 1, first);
        for (uint32_t copy = 1; err == 0 && copy < v->fat_count; copy++) {
            err = block_read(v->dev, fat_copy_sector(v, copy, s), 1, other);
            if (err < 0 || memcmp(first, other, SECTOR) == 0)
                continue;
            out->fat_copies_differ++;
            if (repair)
                err = block_write(v->dev, fat_copy_sector(v, copy, s), 1, first);
        }
    }
    kfree(first);
    kfree(other);
    return err;
}

int fat_check(struct filesystem *fs, bool repair, struct fat_check_report *out)
{
    return fat_check_ex(fs, repair, out, NULL);
}

int fat_check_ex(struct filesystem *fs, bool repair, struct fat_check_report *out,
                 const struct fat_progress *progress)
{
    KASSERT(fat_is_fat(fs));
    struct fat_volume *v = volume_of(fs);
    memset(out, 0, sizeof *out);
    out->was_dirty = v->was_dirty;
    if (repair && v->read_only)
        return -EROFS;
    if (repair && !list_empty(&v->nodes))
        return -EBUSY;
    struct check_state c = { .v = v, .repair = repair, .report = out, .progress = progress };
    c.expected_used = v->free_count != FREE_UNKNOWN && v->free_count < v->cluster_count
                      ? v->cluster_count - v->free_count : v->cluster_count;
    c.seen = kzalloc(v->max_cluster / 8 + 1);
    if (c.seen == NULL)
        return -ENOMEM;
    /* Which clusters begin a file, for telling a cut rename's second name
     * from a damaged chain (repair_entry): only a repair needs it, one
     * more bit per cluster. Without the memory a cross is emptied, never
     * deleted - the safe repair. */
    if (repair) {
        c.starts = kzalloc(v->max_cluster / 8 + 1);
        if (c.starts == NULL)
            kprintf("[warn] fsck: no memory to tell interrupted renames apart; their "
                    "second names are emptied, not removed\n");
    }
    int err = check_directory_tree(&c);

    /* Every used cluster in the FAT that no file owns is lost. */
    uint32_t free = 0;
    for (uint32_t cluster = 2; err == 0 && cluster <= v->max_cluster; cluster++) {
        if (cluster % 8192 == 0) {
            say_progress(progress, 700 + (uint32_t)((uint64_t)cluster * 300 / v->max_cluster),
                         "Checking the allocation table");
            if (check_cancelled(&c)) {
                err = -ECANCELED;
                break;
            }
        }
        uint32_t value;
        err = fat_get(v, cluster, &value);
        if (err < 0)
            break;
        if (value == 0) {
            free++;
        } else if (value != FAT_BAD && !seen(&c, cluster)) {
            out->lost_clusters++;
            if (repair) {
                err = fat_set(v, cluster, 0);
                free++;
            }
        }
    }
    kfree(c.seen);
    kfree(c.starts);
    if (err == 0)
        err = check_fat_copies(v, repair, out, progress);
    if (err == -ECANCELED && repair) {
        /* Stopped (the shutdown): what was fixed is whole - written now.
         * was_dirty stays as it was (the volume was not checked to the
         * end); the free count is left to be counted again. */
        v->free_count = FREE_UNKNOWN;
        v->fsinfo_dirty = true;
        int synced = fat_sync(fs);
        return synced < 0 ? synced : -ECANCELED;
    }
    if (err < 0)
        return err;
    if (repair && out->lost_clusters)
        out->repaired++;
    if (repair && out->fat_copies_differ)
        out->repaired++;
    out->free_clusters = free;
    if (v->free_count != FREE_UNKNOWN && v->free_count != free)
        out->free_count_wrong = true;
    /* A check only reports: the count in memory and FSInfo stay as they
     * are, so no later sync writes what a check found. A repair corrects
     * both, syncs, and reads FSInfo back to say whether it holds it. */
    if (!repair)
        return 0;
    if (v->free_count != free) {
        v->free_count = free;
        v->fsinfo_dirty = true;
    }
    err = fat_sync(fs);
    if (err == 0 && !out->bad_chains && !out->cross_links)
        v->was_dirty = false;               /* it is consistent again */
    if (err == 0 && out->free_count_wrong)
        out->free_count_saved = v->fsinfo_sector != 0 && fsinfo_on_disk(v) == free;
    return err;
}

/* ------------------------------- unmounted volumes: peek, resize, label -- */

/*
 * The functions below work on a volume that is NOT mounted (the disk
 * manager makes sure; block_in_use is checked again here). They read its
 * geometry straight from the boot sector into a private fat_volume, which
 * lets them use the FAT window code above. No VFS, no nodes.
 */
static int open_raw(struct block_device *dev, uint8_t *boot, struct fat_volume **out)
{
    struct fat_volume *v = kzalloc(sizeof *v);
    if (v == NULL)
        return -ENOMEM;
    int err = block_read(dev, 0, 1, boot);
    if (err == 0)
        err = parse_boot_sector(boot, dev->sectors, v);
    if (err < 0) {
        kfree(v);
        return err == -EIO ? -EIO : -EINVAL;
    }
    v->dev = dev;
    v->read_only = true;
    list_init(&v->nodes);
    v->free_count = FREE_UNKNOWN;
    v->next_free = 2;
    *out = v;
    return 0;
}

/* The most clusters the (FAT32) volume's FAT can describe. */
static uint64_t fat_capacity_clusters(const struct fat_volume *v)
{
    uint64_t entries = (uint64_t)v->fat_size * (SECTOR / 4);
    uint64_t clusters = entries > 2 ? entries - 2 : 0;
    return clusters > FAT_MAX_CLUSTERS ? FAT_MAX_CLUSTERS : clusters;
}

static uint64_t volume_total(const uint8_t *boot)
{
    const struct fat_bpb *b = (const struct fat_bpb *)boot;
    return b->total_sectors16 ? b->total_sectors16 : b->total_sectors32;
}

int fat_peek(struct block_device *dev, struct fat_peek *out)
{
    memset(out, 0, sizeof *out);
    uint8_t *boot = kmalloc(SECTOR);
    if (boot == NULL)
        return -ENOMEM;
    struct fat_volume *v;
    int err = open_raw(dev, boot, &v);
    if (err < 0) {
        kfree(boot);
        return err;
    }
    out->total_sectors = volume_total(boot);
    out->cluster_size = v->cluster_size;
    out->fat_bits = v->fat_bits;
    if (v->fat_bits == 32) {
        uint64_t max = v->data_start + fat_capacity_clusters(v) * v->sectors_per_cluster;
        out->max_sectors = max > 0xFFFFFFFFu ? 0xFFFFFFFFu : max;
        out->min_sectors = v->data_start + 65525ull * v->sectors_per_cluster;
    } else {
        out->max_sectors = out->min_sectors = out->total_sectors;  /* not resized */
    }
    bool clean;
    out->clean = volume_clean(v, &clean) == 0 && clean;
    read_label(v, boot_extension(v, boot));
    strlcpy(out->label, v->label, sizeof out->label);
    free_volume(v);
    kfree(boot);
    return 0;
}

static void say_why(char *why, size_t size, const char *text)
{
    if (why != NULL && size > 0)
        strlcpy(why, text, size);
}

/* Write boot sector `boot` at 0 and over its backup copy (if the volume
 * has one where it says: only FAT32 has one), then sync. */
static int write_boot_copies(struct fat_volume *v, const uint8_t *boot)
{
    const struct fat_bpb *b = (const struct fat_bpb *)boot;
    int err = block_write(v->dev, 0, 1, boot);
    if (err == 0 && v->fat_bits == 32 && b->backup_boot_sector > 0 &&
        b->backup_boot_sector < v->reserved_sectors &&
        b->backup_boot_sector != v->fsinfo_sector)
        err = block_write(v->dev, b->backup_boot_sector, 1, boot);
    if (err == 0)
        err = block_sync(v->dev);
    return err;
}

int fat_resize(struct block_device *dev, uint64_t sectors, char *why, size_t size)
{
    say_why(why, size, "");
    if (dev->read_only)
        return -EROFS;
    if (block_in_use(dev))
        return -EBUSY;
    uint8_t *boot = kmalloc(SECTOR);
    char text[160];
    if (boot == NULL)
        return -ENOMEM;
    struct fat_volume *v;
    int err = open_raw(dev, boot, &v);
    if (err < 0) {
        kfree(boot);
        say_why(why, size, "No FAT32 volume Kovalen can use was found there.");
        return err;
    }
    if (v->fat_bits != 32) {
        say_why(why, size, "Kovalen resizes only FAT32 volumes; this one is FAT12 or FAT16.");
        free_volume(v);
        kfree(boot);
        return -EINVAL;
    }
    v->read_only = false;
    uint32_t spc = v->sectors_per_cluster;
    uint64_t old_clusters = v->cluster_count;
    uint64_t new_clusters = sectors > v->data_start ? (sectors - v->data_start) / spc : 0;
    uint64_t capacity = fat_capacity_clusters(v);
    uint32_t fat1 = 0;

    if (sectors > dev->sectors) {
        say_why(why, size, "The partition is smaller than the size asked for.");
        err = -EINVAL;
    } else if (sectors > 0xFFFFFFFFu) {
        say_why(why, size, "A FAT32 volume can't be bigger than 2 TiB.");
        err = -ENOSPC;
    } else if (new_clusters < 65525) {
        ksnprintf(text, sizeof text, "That would be too small for FAT32 (at least %lu MiB).",
                  (unsigned long)((v->data_start + 65525ull * spc + 2047) / 2048));
        say_why(why, size, text);
        err = -ENOSPC;
    } else if (new_clusters > capacity) {
        uint64_t max = v->data_start + capacity * spc;
        ksnprintf(text, sizeof text, "This volume's allocation table has room for %lu MiB at "
                  "most: it was formatted without more room to grow.", max / 2048);
        say_why(why, size, text);
        err = -ENOSPC;
    } else if ((err = fat_raw_get(v, 1, &fat1)) < 0) {
        say_why(why, size, "The allocation table could not be read.");
    } else if (!(fat1 & FAT1_CLEAN)) {
        say_why(why, size, "The volume was not unmounted cleanly. Check and repair it first.");
        err = -EINVAL;
    }

    /* SHRINK: every cluster past the new end must be free. */
    if (err == 0 && new_clusters < old_clusters) {
        uint64_t highest = 0;
        for (uint64_t c = old_clusters + 1; err == 0 && c >= 2; c--) {
            uint32_t value;
            err = fat_raw_get(v, (uint32_t)c, &value);
            value &= FAT_MASK;
            if (err == 0 && value != 0 && value != FAT_BAD) {
                highest = c;
                break;
            }
        }
        if (err == 0 && highest >= new_clusters + 2) {
            uint64_t need = v->data_start + (highest - 1) * spc;
            ksnprintf(text, sizeof text, "Files are stored up to %lu MiB into the volume; it "
                      "can't be made smaller than that (nothing is ever moved).",
                      (need + 2047) / 2048);
            say_why(why, size, text);
            err = -ENOSPC;
        }
    }
    /* GROW: the entries of the new clusters must say "free". They are
     * past the old end, so nothing uses them; an old format may have left
     * something there, which is cleared (in every copy) and synced BEFORE
     * the boot sector makes those clusters part of the volume. */
    if (err == 0 && new_clusters > old_clusters) {
        for (uint64_t c = old_clusters + 2; err == 0 && c < new_clusters + 2; c++) {
            uint32_t value;
            err = fat_raw_get(v, (uint32_t)c, &value);
            if (err == 0 && (value & FAT_MASK) != 0)
                err = fat_raw_set(v, (uint32_t)c, value & ~FAT_MASK);
        }
        if (err == 0)
            err = window_flush(v);
        if (err == 0)
            err = block_sync(dev);
        if (err < 0)
            say_why(why, size, "Writing the allocation table failed; the volume is unchanged.");
    }
    /* The size, in the boot sector and its backup: one sector each. */
    if (err == 0) {
        struct fat_bpb *b = (struct fat_bpb *)boot;
        b->total_sectors16 = 0;
        b->total_sectors32 = (uint32_t)sectors;
        err = write_boot_copies(v, boot);
        if (err < 0)
            say_why(why, size, "Writing the new size to the boot sector failed. Check the "
                    "volume.");
    }
    /* FSInfo's free count is now wrong: say "unknown" (it is recounted). */
    if (err == 0 && v->fsinfo_sector != 0 && block_read(dev, v->fsinfo_sector, 1, v->io) == 0) {
        struct fat_fsinfo *info = (struct fat_fsinfo *)v->io;
        if (info->lead_signature == FSINFO_LEAD && info->struct_signature == FSINFO_STRUCT) {
            info->free_count = FREE_UNKNOWN;
            if (info->next_free >= new_clusters + 2)
                info->next_free = FREE_UNKNOWN;
            if (block_write(dev, v->fsinfo_sector, 1, info) == 0)
                block_sync(dev);
        }
    }
    /* Read it back from the disk itself: does it say the new size? */
    if (err == 0) {
        struct block_device *disk = dev->parent != NULL ? dev->parent : dev;
        uint64_t at = dev->parent != NULL ? dev->start : 0;
        struct fat_volume *check = kzalloc(sizeof *check);
        if (check == NULL) {
            err = -ENOMEM;
        } else {
            err = block_read_device(disk, at, 1, boot);
            if (err == 0)
                err = parse_boot_sector(boot, dev->sectors, check);
            if (err == 0 && check->cluster_count != new_clusters)
                err = -EIO;
            kfree(check);
        }
        if (err < 0)
            say_why(why, size, "The new size did not read back from the disk correctly.");
    }
    free_volume(v);
    kfree(boot);
    return err;
}

int fat_set_label(struct block_device *dev, const char *label)
{
    /* Label characters: what a short name may hold, and spaces. */
    char raw[11];
    memset(raw, ' ', sizeof raw);
    size_t length = strlen(label);
    if (length > 11)
        return -ENAMETOOLONG;
    for (size_t i = 0; i < length; i++) {
        char c = ascii_upper(label[i]);
        if (!short_char_ok(c) && c != ' ')
            return -EINVAL;
        raw[i] = c;
    }
    bool remove = length == 0;
    struct fat_peek peek;
    int err = fat_peek(dev, &peek);
    if (err < 0)
        return err;
    if (!peek.clean)
        return -EINVAL;                 /* check it first */

    struct filesystem *fs;
    err = mount_internal(dev, false, &fs);
    if (err < 0)
        return err;
    struct fat_volume *v = volume_of(fs);
    if (v->read_only) {
        fat_unmount_private(fs);
        return -EROFS;
    }
    /* 1. The root directory's volume-label entry (what Windows shows). */
    struct dir_scan s;
    struct fat_dirent *d;
    uint32_t slot, found = NO_SLOT;
    scan_start(&s, v, v->root_cluster, 0);
    int r;
    while ((r = scan_raw(&s, &d, &slot)) > 0 && d->name[0] != SLOT_END) {
        if (d->name[0] != SLOT_FREE && (d->attr & ATTR_LFN_MASK) != ATTR_LFN &&
            (d->attr & (ATTR_VOLUME_ID | ATTR_DIRECTORY)) == ATTR_VOLUME_ID) {
            found = slot;
            break;
        }
    }
    err = r < 0 ? r : 0;
    if (err == 0 && found != NO_SLOT) {
        if (remove) {
            err = slot_mark_free(v, v->root_cluster, found);
        } else {
            struct fat_dirent entry;
            err = slot_read(v, v->root_cluster, found, &entry);
            if (err == 0) {
                memcpy(entry.name, raw, 11);
                touch_modified(&entry);
                err = slot_write(v, v->root_cluster, found, &entry);
            }
        }
    } else if (err == 0 && !remove) {
        uint32_t free_slot;
        err = find_free_slots(v, v->root_cluster, 1, &free_slot);
        if (err == 0) {
            struct fat_dirent entry;
            memset(&entry, 0, sizeof entry);
            memcpy(entry.name, raw, 11);
            entry.attr = ATTR_VOLUME_ID;
            touch_modified(&entry);
            err = slot_write(v, v->root_cluster, free_slot, &entry);
        }
    }
    /* 2. The boot sector's copy (and its backup), where older tools look. */
    uint8_t *boot = kmalloc(SECTOR);
    if (err == 0 && boot == NULL)
        err = -ENOMEM;
    if (err == 0)
        err = block_read(dev, 0, 1, boot);
    if (err == 0) {
        struct fat_ebpb *b = (struct fat_ebpb *)boot_extension(v, boot);
        if (b->boot_signature == 0x29) {
            memcpy(b->volume_label, remove ? "NO NAME    " : raw, 11);
            err = write_boot_copies(v, boot);
        }
    }
    kfree(boot);
    if (err == 0)
        trim_label(raw, v->label);
    fat_unmount_private(fs);            /* syncs and marks it clean again */
    return err;
}
