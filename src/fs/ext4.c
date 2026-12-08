/*
 * ext4.c - reading Linux ext4 volumes (and ext2, ext3), read-only. See
 * ext4.h.
 *
 * Written from the public description of the on-disk format (the Linux
 * kernel's "ext4 Data Structures and Algorithms" documentation); no code
 * was taken from Linux or e2fsprogs.
 *
 * EXT4 IN A FEW MINUTES
 * The volume is cut into BLOCKS (1, 2 or 4 KiB, sometimes 64 KiB) and the
 * blocks into GROUPS of usually 8 * block-size blocks (128 MiB for 4 KiB
 * blocks). The SUPERBLOCK, 1024 bytes at byte 1024, describes it all:
 * sizes, counts, which FEATURES the volume uses. Right after it come the
 * GROUP DESCRIPTORS, one per group: where the group's INODE TABLE is.
 *
 * Every file and folder is an INODE, known by its number (the root folder
 * is inode 2): its type and permissions (the Unix mode), owner and group,
 * size, times, link count, and where its data is. Inode n lives in group
 * (n - 1) / inodes-per-group of the table. Names are not in the inode: a
 * FOLDER is a file of directory entries (inode number, name, type), and a
 * HARD LINK is just a second entry with the same inode number.
 *
 * Where the data is, three ways:
 *   EXTENTS (ext4): "these N blocks of the file are blocks P..P+N-1 on
 *     disk". Four fit in the inode itself; more go into a small tree of
 *     extent blocks (depth at most 5). An UNINITIALISED extent is space
 *     reserved but never written: it reads as zeros.
 *   BLOCK MAPS (ext2, ext3, and old files on ext4): 12 direct block
 *     numbers, then one block full of block numbers, one of blocks of
 *     them, and a third level. 0 is a hole.
 *   INLINE DATA: a file (or folder) of up to about 60 bytes, plus what
 *     fits in the inode's extended attribute "system.data", kept in the
 *     inode itself.
 * A SPARSE file has holes: blocks never written read as zeros.
 *
 * Big folders get an HTREE (dir_index): their first block and some others
 * hold a hash index instead of entries. Those blocks are made to look like
 * entries nobody uses, so reading every block in order still sees every
 * name exactly once - which is what we do (no hashing).
 *
 * METADATA_CSUM: the superblock, group descriptors, inodes, extent blocks
 * and folder blocks each carry a CRC-32C (seeded with the volume's UUID,
 * the inode's number and generation). A wrong one makes that one object
 * fail with -EIO (and a kernel log line); the rest of the volume reads on.
 *
 * WHAT WE REFUSE (the volume is not mounted; the kernel log says why):
 * features we don't know that change how data is laid out (INCOMPAT),
 * encryption, compression, a block size over 64 KiB, and a journal that
 * still holds changes (the volume was not shut down cleanly: the newest
 * data is in the journal, not in place - e2fsck in Linux replays it).
 * Unknown "read-only compatible" features are fine: we only read.
 *
 * WHAT WE SHOW: owners, groups and Unix modes exactly as stored (Linux's
 * user and group numbers - Kovalen's accounts may number differently, and
 * that is expected), except that Kovalen has no set-user-ID or
 * set-group-ID, so those two bits are left out. Symbolic links are links
 * (FILE_TYPE_LINK; the VFS follows them, never this driver). Device files,
 * FIFOs and sockets are listed as files, but opening one is -EACCES:
 * there is nothing behind them here.
 *
 * Everything on the disk is untrusted (a USB stick can say anything):
 * every number is checked against the volume before use, every loop is
 * bounded, the tree walks have depth limits, and nothing recurses.
 */
#include <stdint.h>
#include <stdbool.h>
#include "fs/ext4.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "abi/file.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/crc32.h"
#include "lib/klog.h"

#define SUPERBLOCK_OFFSET   1024
#define SUPERBLOCK_SIZE     1024
#define MAGIC               0xEF53
#define ROOT_INODE          2

/* Superblock fields (byte offsets). */
#define SB_INODES_COUNT     0x00
#define SB_BLOCKS_LO        0x04
#define SB_FREE_INODES      0x10
#define SB_FIRST_DATA_BLOCK 0x14
#define SB_LOG_BLOCK_SIZE   0x18
#define SB_LOG_CLUSTER_SIZE 0x1C
#define SB_BLOCKS_PER_GROUP 0x20
#define SB_INODES_PER_GROUP 0x28
#define SB_MAGIC            0x38
#define SB_STATE            0x3A
#define SB_REV_LEVEL        0x4C
#define SB_FIRST_INO        0x54
#define SB_INODE_SIZE       0x58
#define SB_COMPAT           0x5C
#define SB_INCOMPAT         0x60
#define SB_RO_COMPAT        0x64
#define SB_UUID             0x68
#define SB_VOLUME_NAME      0x78
#define SB_DESC_SIZE        0xFE
#define SB_FIRST_META_BG    0x104
#define SB_BLOCKS_HI        0x150
#define SB_CHECKSUM_TYPE    0x175
#define SB_BACKUP_BGS       0x24C
#define SB_CHECKSUM_SEED    0x270
#define SB_CHECKSUM         0x3FC

#define STATE_ERRORS        0x0002

/* Features. */
#define COMPAT_SPARSE_SUPER2    0x0200

#define INCOMPAT_COMPRESSION    0x00001
#define INCOMPAT_FILETYPE       0x00002
#define INCOMPAT_RECOVER        0x00004
#define INCOMPAT_JOURNAL_DEV    0x00008
#define INCOMPAT_META_BG        0x00010
#define INCOMPAT_EXTENTS        0x00040
#define INCOMPAT_64BIT          0x00080
#define INCOMPAT_MMP            0x00100
#define INCOMPAT_FLEX_BG        0x00200
#define INCOMPAT_EA_INODE       0x00400
#define INCOMPAT_DIRDATA        0x01000
#define INCOMPAT_CSUM_SEED      0x02000
#define INCOMPAT_LARGEDIR       0x04000
#define INCOMPAT_INLINE_DATA    0x08000
#define INCOMPAT_ENCRYPT        0x10000
#define INCOMPAT_CASEFOLD       0x20000
/* What this driver reads. MMP (protection against two computers mounting
 * one shared disk) only matters to a writer; EA_INODE (big extended
 * attributes in inodes of their own) only to one who reads attributes;
 * casefold folders are read with their names as stored (see lookup). */
#define INCOMPAT_KNOWN (INCOMPAT_FILETYPE | INCOMPAT_RECOVER | INCOMPAT_META_BG |            \
                        INCOMPAT_EXTENTS | INCOMPAT_64BIT | INCOMPAT_MMP | INCOMPAT_FLEX_BG | \
                        INCOMPAT_EA_INODE | INCOMPAT_CSUM_SEED | INCOMPAT_LARGEDIR |         \
                        INCOMPAT_INLINE_DATA | INCOMPAT_CASEFOLD)

#define RO_COMPAT_SPARSE_SUPER  0x0001
#define RO_COMPAT_HUGE_FILE     0x0008
#define RO_COMPAT_GDT_CSUM      0x0010
#define RO_COMPAT_BIGALLOC      0x0200
#define RO_COMPAT_METADATA_CSUM 0x0400

/* Group descriptor fields. */
#define GD_INODE_TABLE_LO   0x08
#define GD_FREE_BLOCKS_LO   0x0C
#define GD_FLAGS            0x12
#define GD_ITABLE_UNUSED_LO 0x1C
#define GD_CHECKSUM         0x1E
#define GD_INODE_TABLE_HI   0x28
#define GD_FREE_BLOCKS_HI   0x2C
#define GD_ITABLE_UNUSED_HI 0x32
#define BG_INODE_UNINIT     0x0001

/* Inode fields. */
#define I_MODE              0x00
#define I_UID               0x02
#define I_SIZE_LO           0x04
#define I_CTIME             0x0C
#define I_MTIME             0x10
#define I_GID               0x18
#define I_LINKS             0x1A
#define I_BLOCKS_LO         0x1C
#define I_FLAGS             0x20
#define I_BLOCK             0x28        /* 60 bytes: extents, block map, or data */
#define I_GENERATION        0x64
#define I_FILE_ACL_LO       0x68
#define I_SIZE_HIGH         0x6C
#define I_BLOCKS_HIGH       0x74
#define I_FILE_ACL_HIGH     0x76
#define I_UID_HIGH          0x78
#define I_GID_HIGH          0x7A
#define I_CHECKSUM_LO       0x7C
#define I_EXTRA_ISIZE       0x80
#define I_CHECKSUM_HI       0x82
#define I_MTIME_EXTRA       0x88
#define I_CRTIME            0x90
#define I_CRTIME_EXTRA      0x94
#define GOOD_OLD_INODE_SIZE 128
#define I_BLOCK_SIZE        60

#define FL_HUGE_FILE        0x00040000u
#define FL_INDEX            0x00001000u     /* a folder with an htree */
#define FL_ENCRYPT          0x00000800u
#define FL_EXTENTS          0x00080000u
#define FL_EA_INODE         0x00200000u
#define FL_INLINE_DATA      0x10000000u
#define FL_CASEFOLD         0x40000000u

#define S_IFMT              0xF000u
#define S_IFIFO             0x1000u
#define S_IFCHR             0x2000u
#define S_IFDIR             0x4000u
#define S_IFBLK             0x6000u
#define S_IFREG             0x8000u
#define S_IFLNK             0xA000u
#define S_IFSOCK            0xC000u

/* Extents. */
#define EXTENT_MAGIC        0xF30A
#define EXTENT_MAX_DEPTH    5
#define EXTENT_INIT_MAX     32768       /* longer "lengths" mean uninitialised */

/* Directory entries. */
#define DIRENT_HEADER       8
#define DIRENT_MIN          12          /* a one-byte name, rounded up */
#define DIRENT_TAIL_SIZE    12
#define DIRENT_TAIL_TYPE    0xDE

/* Extended attributes in the inode (for inline data). */
#define XATTR_MAGIC         0xEA020000u
#define XATTR_INDEX_SYSTEM  7

#define SYMLINK_MAX         4096        /* Linux's limit for a link's text */

/* The host fuzzer (tools/fuzz/storage) changes images at random: hardly
 * any change would keep a checksum right, and the code behind the
 * checksums - which must survive a lying volume too - would never be
 * reached. There, and only there, a wrong checksum is let through (it is
 * still computed). */
#ifdef KOVALEN_HOST_FUZZ
#define CHECKSUMS_REQUIRED false
#else
#define CHECKSUMS_REQUIRED true
#endif

static bool csum_wrong(bool right)
{
    return !right && CHECKSUMS_REQUIRED;
}

struct group {
    uint64_t inode_table;
    uint32_t itable_unused;             /* inodes at the end never used */
    uint16_t flags;
    bool     bad;                       /* its descriptor is wrong: its inodes are -EIO */
};

struct volume {
    struct block_device *dev;
    uint32_t block_size, sectors_per_block;
    uint64_t blocks_count, first_data_block;
    uint32_t blocks_per_group, inodes_per_group, inodes_count;
    uint32_t inode_size, desc_size, groups, first_meta_bg;
    uint32_t compat, incompat, ro_compat;
    uint32_t backup_bgs[2];
    uint32_t cluster_size;
    bool     csum;                      /* metadata_csum: CRC-32C everywhere */
    bool     gdt_csum;                  /* the older CRC-16 of group descriptors */
    uint32_t csum_seed;
    uint8_t  uuid[16];
    char     label[17];
    uint64_t free_clusters;
    struct group *group;
    uint8_t *block;                     /* scratch: one block */
    uint8_t *raw;                       /* scratch: one inode */
};

struct node {
    uint32_t ino;
    uint16_t mode;                      /* the whole i_mode, type bits too */
    uint32_t flags;
    uint64_t size;
    uint32_t csum_seed;                 /* for its extent and folder blocks */
    uint8_t  iblock[I_BLOCK_SIZE];
    bool     fast_link;                 /* the link's text is in iblock */
    int      unreadable;                /* why its contents can't be read, or 0 */
    struct file_info info;
    /* Inline data: the bytes (a file), or the two areas of entries (a
     * folder: iblock after the parent's number, then system.data). */
    uint8_t *inline_data;
    size_t   inline_size;
    /* Caches (all per open, all loaded on first use). */
    uint8_t *ext[EXTENT_MAX_DEPTH];     /* an extent block of each level */
    uint64_t ext_block[EXTENT_MAX_DEPTH];
    uint8_t *ind;                       /* the last block of block numbers */
    uint64_t ind_block;
    uint8_t *data;                      /* one data block (folders, partial reads) */
    uint64_t data_block;                /* its logical number, UINT64_MAX = none */
};

/* What a logical block of a file is: `count` blocks from `physical` on,
 * or (zero) a hole / uninitialised space reading as zeros. */
struct mapping {
    uint64_t physical;
    uint64_t count;
    bool     zero;
};

struct dirent {
    uint32_t ino;
    uint8_t  type;
    uint8_t  name_length;
    char     name[256];
};

static uint16_t get16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static struct volume *volume_of(struct filesystem *fs)
{
    return fs->data;
}

/* ------------------------------------------------------------ blocks -- */

static int read_blocks(struct volume *v, uint64_t block, uint64_t count, void *buffer)
{
    if (block >= v->blocks_count || count > v->blocks_count - block)
        return -EIO;
    return block_read(v->dev, block * v->sectors_per_block,
                      (size_t)(count * v->sectors_per_block), buffer);
}

/* A physical block number taken from the disk: inside the volume, and not
 * the boot block or superblock. */
static bool block_ok(const struct volume *v, uint64_t block, uint64_t count)
{
    return block > v->first_data_block && block < v->blocks_count &&
           count <= v->blocks_count - block;
}

/* CRC-16 (polynomial 0xA001 reflected): the group descriptor checksum of
 * volumes from before metadata_csum ("uninit_bg"). */
static uint16_t crc16(uint16_t crc, const void *data, size_t length)
{
    const uint8_t *p = data;
    while (length--) {
        crc ^= *p++;
        for (int bit = 0; bit < 8; bit++)
            crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0xA001) : (uint16_t)(crc >> 1);
    }
    return crc;
}

/* ------------------------------------------------------------ inodes -- */

/* Seconds since 1970 from a 32-bit signed time and its "extra" field
 * (whose low two bits extend it past 2038). */
static int64_t ext4_time(const uint8_t *raw, uint32_t at, uint32_t extra_at, bool has_extra)
{
    int64_t seconds = (int32_t)get32(raw + at);
    if (has_extra)
        seconds += (int64_t)(get32(raw + extra_at) & 3) << 32;
    return seconds;
}

/* Does the inode's extra part reach field `offset` + `size`? */
static bool fits(const struct volume *v, const uint8_t *raw, uint32_t offset, uint32_t size)
{
    return v->inode_size > GOOD_OLD_INODE_SIZE &&
           GOOD_OLD_INODE_SIZE + (uint32_t)get16(raw + I_EXTRA_ISIZE) >= offset + size;
}

static uint32_t inode_seed(const struct volume *v, uint32_t ino, uint32_t generation)
{
    uint32_t c = crc32c_raw(v->csum_seed, &ino, 4);
    return crc32c_raw(c, &generation, 4);
}

/* The inode's CRC-32C: over the whole inode, its checksum fields as zeros.
 * The high half is kept only where the inode is big enough. */
static bool inode_csum_ok(const struct volume *v, uint32_t ino, const uint8_t *raw)
{
    static const uint8_t zeros[2];
    uint32_t c = inode_seed(v, ino, get32(raw + I_GENERATION));
    c = crc32c_raw(c, raw, I_CHECKSUM_LO);
    c = crc32c_raw(c, zeros, 2);
    c = crc32c_raw(c, raw + I_CHECKSUM_LO + 2, GOOD_OLD_INODE_SIZE - I_CHECKSUM_LO - 2);
    bool high = fits(v, raw, I_CHECKSUM_HI, 2);
    if (v->inode_size > GOOD_OLD_INODE_SIZE) {
        c = crc32c_raw(c, raw + GOOD_OLD_INODE_SIZE, I_CHECKSUM_HI - GOOD_OLD_INODE_SIZE);
        uint32_t rest = I_CHECKSUM_HI;
        if (high) {
            c = crc32c_raw(c, zeros, 2);
            rest += 2;
        }
        c = crc32c_raw(c, raw + rest, v->inode_size - rest);
    }
    uint32_t stored = get16(raw + I_CHECKSUM_LO);
    if (high)
        return c == (stored | (uint32_t)get16(raw + I_CHECKSUM_HI) << 16);
    return (c & 0xFFFF) == stored;
}

/* Read inode `ino` into v->raw. Only numbers of inodes in use are valid:
 * a folder entry naming another is damage (-EIO). */
static int read_inode(struct volume *v, uint32_t ino)
{
    if (ino == 0 || ino > v->inodes_count)
        return -EIO;
    uint32_t g = (ino - 1) / v->inodes_per_group, index = (ino - 1) % v->inodes_per_group;
    const struct group *group = &v->group[g];
    if (group->bad)
        return -EIO;
    /* Inodes past the used part of a lazily initialised table were never
     * written: whatever is there is not an inode. */
    if ((v->csum || v->gdt_csum) &&
        ((group->flags & BG_INODE_UNINIT) || index >= v->inodes_per_group - group->itable_unused))
        return -EIO;
    uint64_t byte = (uint64_t)index * v->inode_size;
    int err = read_blocks(v, group->inode_table + byte / v->block_size, 1, v->block);
    if (err < 0)
        return err;
    memcpy(v->raw, v->block + byte % v->block_size, v->inode_size);
    if (v->inode_size > GOOD_OLD_INODE_SIZE) {
        uint32_t extra = get16(v->raw + I_EXTRA_ISIZE);
        if (extra > v->inode_size - GOOD_OLD_INODE_SIZE || extra % 4 != 0)
            return -EIO;
    }
    if (v->csum && csum_wrong(inode_csum_ok(v, ino, v->raw))) {
        klog_warn("ext4: %s: inode %u has a wrong checksum", v->dev->name, ino);
        return -EIO;
    }
    if (get16(v->raw + I_LINKS) == 0 || get16(v->raw + I_MODE) == 0)
        return -EIO;                    /* a deleted (free) inode */
    return 0;
}

/* The inode's "system.data" extended attribute (inline data past the
 * first 60 bytes), from the attributes kept in the inode itself. Sets
 * *value / *size (NULL, 0 if there is none). -EIO if they are damaged. */
static int inline_attribute(const struct volume *v, const uint8_t *raw, const uint8_t **value,
                            uint32_t *size)
{
    *value = NULL;
    *size = 0;
    if (v->inode_size <= GOOD_OLD_INODE_SIZE)
        return 0;
    uint32_t start = GOOD_OLD_INODE_SIZE + get16(raw + I_EXTRA_ISIZE);
    uint32_t end = v->inode_size;
    if (start + 4 > end || get32(raw + start) != XATTR_MAGIC)
        return 0;
    uint32_t first = start + 4;             /* values count from here */
    for (uint32_t p = first; p + 4 <= end;) {
        if (get32(raw + p) == 0)
            break;                          /* the end of the list */
        if (p + 16 > end)
            return -EIO;
        uint8_t name_length = raw[p], index = raw[p + 1];
        uint32_t entry = (16u + name_length + 3) & ~3u;
        if (p + entry > end)
            return -EIO;
        if (index == XATTR_INDEX_SYSTEM && name_length == 4 &&
            memcmp(raw + p + 16, "data", 4) == 0) {
            uint32_t offset = get16(raw + p + 2), length = get32(raw + p + 8);
            if (get32(raw + p + 4) != 0)    /* kept in an inode of its own */
                return -EIO;
            if (first + offset > end || length > end - first - offset)
                return -EIO;
            *value = raw + first + offset;
            *size = length;
            return 0;
        }
        p += entry;
    }
    return 0;
}

static void node_free(struct node *n)
{
    if (n == NULL)
        return;
    kfree(n->inline_data);
    for (int i = 0; i < EXTENT_MAX_DEPTH; i++)
        kfree(n->ext[i]);
    kfree(n->ind);
    kfree(n->data);
    kfree(n);
}

static bool is_dir(const struct node *n)  { return (n->mode & S_IFMT) == S_IFDIR; }
static bool is_link(const struct node *n) { return (n->mode & S_IFMT) == S_IFLNK; }
static bool is_file(const struct node *n) { return (n->mode & S_IFMT) == S_IFREG; }

/* The extent tree's root, in the inode: a valid header? */
static bool extent_root_ok(const uint8_t *h)
{
    return get16(h) == EXTENT_MAGIC && get16(h + 2) <= get16(h + 4) && get16(h + 4) <= 4 &&
           get16(h + 6) <= EXTENT_MAX_DEPTH;
}

/* Load inode `ino` into a new node. */
static int node_load(struct volume *v, uint32_t ino, struct node **out)
{
    int err = read_inode(v, ino);
    if (err < 0)
        return err;
    const uint8_t *raw = v->raw;
    struct node *n = kzalloc(sizeof *n);
    if (n == NULL)
        return -ENOMEM;
    n->ino = ino;
    n->mode = get16(raw + I_MODE);
    n->flags = get32(raw + I_FLAGS);
    n->data_block = UINT64_MAX;
    for (int i = 0; i < EXTENT_MAX_DEPTH; i++)
        n->ext_block[i] = UINT64_MAX;
    n->ind_block = UINT64_MAX;
    memcpy(n->iblock, raw + I_BLOCK, I_BLOCK_SIZE);
    if (v->csum)
        n->csum_seed = inode_seed(v, ino, get32(raw + I_GENERATION));

    uint32_t type = n->mode & S_IFMT;
    if (type != S_IFREG && type != S_IFDIR && type != S_IFLNK && type != S_IFIFO &&
        type != S_IFCHR && type != S_IFBLK && type != S_IFSOCK) {
        node_free(n);
        return -EIO;
    }
    n->size = get32(raw + I_SIZE_LO);
    /* For folders the high half meant something else before "largedir". */
    if (type != S_IFDIR || (v->incompat & INCOMPAT_LARGEDIR))
        n->size |= (uint64_t)get32(raw + I_SIZE_HIGH) << 32;
    if (n->size > INT64_MAX) {
        node_free(n);
        return -EIO;
    }
    /* A folder can't be bigger than the volume: that bounds every walk
     * through one (a damaged size would have us read holes for ever). */
    if (type == S_IFDIR && n->size / v->block_size > v->blocks_count) {
        node_free(n);
        return -EIO;
    }

    bool has_extra = v->inode_size > GOOD_OLD_INODE_SIZE;
    struct file_info *info = &n->info;
    info->type = type == S_IFDIR ? FILE_TYPE_DIR : type == S_IFLNK ? FILE_TYPE_LINK
                                                                    : FILE_TYPE_FILE;
    info->attributes = FILE_ATTR_READ_ONLY;
    info->size = n->size;
    info->modified = ext4_time(raw, I_MTIME, I_MTIME_EXTRA, has_extra &&
                               fits(v, raw, I_MTIME_EXTRA, 4));
    if (has_extra && fits(v, raw, I_CRTIME, 4))
        info->created = ext4_time(raw, I_CRTIME, I_CRTIME_EXTRA, fits(v, raw, I_CRTIME_EXTRA, 4));
    info->mode = n->mode & FILE_MODE_BITS;     /* no set-user/group-ID in Kovalen */
    info->uid = get16(raw + I_UID) | (uint32_t)get16(raw + I_UID_HIGH) << 16;
    info->gid = get16(raw + I_GID) | (uint32_t)get16(raw + I_GID_HIGH) << 16;
    info->links = get16(raw + I_LINKS);

    if (n->flags & FL_ENCRYPT)
        n->unreadable = -EACCES;

    if (n->flags & FL_INLINE_DATA) {
        const uint8_t *value;
        uint32_t value_size;
        err = (v->incompat & INCOMPAT_INLINE_DATA) ? inline_attribute(v, raw, &value, &value_size)
                                                   : -EIO;
        if (err == 0) {
            if (type == S_IFDIR) {
                /* The parent's number, then entries; then more entries. */
                n->inline_size = I_BLOCK_SIZE - 4 + value_size;
                n->inline_data = kmalloc(n->inline_size);
                if (n->inline_data != NULL) {
                    memcpy(n->inline_data, n->iblock + 4, I_BLOCK_SIZE - 4);
                    if (value_size > 0)
                        memcpy(n->inline_data + I_BLOCK_SIZE - 4, value, value_size);
                }
            } else {
                n->inline_size = I_BLOCK_SIZE + value_size;
                if (n->size > n->inline_size)
                    err = -EIO;
                else
                    n->inline_data = kmalloc(n->inline_size);
                if (n->inline_data != NULL) {
                    memcpy(n->inline_data, n->iblock, I_BLOCK_SIZE);
                    if (value_size > 0)
                        memcpy(n->inline_data + I_BLOCK_SIZE, value, value_size);
                }
            }
            if (err == 0 && n->inline_data == NULL)
                err = -ENOMEM;
        }
        if (err < 0) {
            node_free(n);
            return err;
        }
    } else if (n->flags & FL_EXTENTS) {
        if (!(v->incompat & INCOMPAT_EXTENTS) || !extent_root_ok(n->iblock)) {
            node_free(n);
            return -EIO;
        }
    } else if (type == S_IFLNK) {
        /* A FAST link keeps its text in the inode, and has no blocks but
         * maybe one of extended attributes. */
        uint64_t blocks = get32(raw + I_BLOCKS_LO);
        if (v->ro_compat & RO_COMPAT_HUGE_FILE) {
            blocks |= (uint64_t)get16(raw + I_BLOCKS_HIGH) << 32;
            if (n->flags & FL_HUGE_FILE)
                blocks *= v->block_size / 512;
        }
        bool acl = get32(raw + I_FILE_ACL_LO) != 0 || get16(raw + I_FILE_ACL_HIGH) != 0;
        uint64_t acl_blocks = acl ? v->cluster_size / 512 : 0;
        n->fast_link = (n->flags & FL_EA_INODE) ? n->size < I_BLOCK_SIZE
                                                : blocks == acl_blocks;
        if (n->fast_link && n->size >= I_BLOCK_SIZE) {
            node_free(n);
            return -EIO;
        }
    }
    *out = n;
    return 0;
}

/* --------------------------------------------------------- block maps -- */

/* Read an extent tree block of level `level` (0 = leaves) into the node's
 * cache for that level, checking it. */
static int extent_block(struct volume *v, struct node *n, uint64_t block, int level,
                        const uint8_t **out)
{
    if (n->ext[level] != NULL && n->ext_block[level] == block) {
        *out = n->ext[level];
        return 0;
    }
    if (!block_ok(v, block, 1))
        return -EIO;
    if (n->ext[level] == NULL) {
        n->ext[level] = kmalloc(v->block_size);
        if (n->ext[level] == NULL)
            return -ENOMEM;
    }
    uint8_t *b = n->ext[level];
    n->ext_block[level] = UINT64_MAX;
    int err = read_blocks(v, block, 1, b);
    if (err < 0)
        return err;
    uint32_t max = get16(b + 4);
    if (get16(b) != EXTENT_MAGIC || get16(b + 2) > max || max > (v->block_size - 12) / 12 ||
        get16(b + 6) != level)
        return -EIO;
    /* The checksum follows the last possible entry. */
    if (v->csum) {
        uint32_t tail = 12 + 12 * max;
        if (tail + 4 > v->block_size)
            return -EIO;
        if (csum_wrong(crc32c_raw(n->csum_seed, b, tail) == get32(b + tail))) {
            klog_warn("ext4: %s: inode %u: an extent block has a wrong checksum",
                      v->dev->name, n->ino);
            return -EIO;
        }
    }
    n->ext_block[level] = block;
    *out = b;
    return 0;
}

/* Where logical block `lblk` is, by the extent tree. */
static int extent_map(struct volume *v, struct node *n, uint64_t lblk, struct mapping *m)
{
    const uint64_t limit = 1ull << 32;      /* extents count blocks in 32 bits */
    m->zero = true;
    m->physical = 0;
    if (lblk >= limit) {
        m->count = UINT64_MAX - lblk;
        return 0;
    }
    const uint8_t *h = n->iblock;
    uint64_t end = limit;                   /* where this subtree's part ends */
    int depth = get16(h + 6);
    for (int steps = 0; steps <= EXTENT_MAX_DEPTH; steps++) {
        uint32_t entries = get16(h + 2);
        if (get16(h + 6) != depth)
            return -EIO;
        if (depth == 0) {
            uint64_t previous_end = 0;
            for (uint32_t i = 0; i < entries; i++) {
                const uint8_t *e = h + 12 + 12 * i;
                uint64_t first = get32(e);
                uint32_t length = get16(e + 4);
                bool uninit = length > EXTENT_INIT_MAX;
                if (uninit)
                    length -= EXTENT_INIT_MAX;
                uint64_t start = (uint64_t)get16(e + 6) << 32 | get32(e + 8);
                if (length == 0 || first < previous_end || first + length > limit)
                    return -EIO;            /* empty, out of order, or overlapping */
                previous_end = first + length;
                if (lblk < first) {
                    m->count = first - lblk;
                    return 0;
                }
                if (lblk < first + length) {
                    if (!block_ok(v, start, length))
                        return -EIO;
                    m->physical = start + (lblk - first);
                    m->count = first + length - lblk;
                    m->zero = uninit;
                    return 0;
                }
            }
            m->count = end > lblk ? end - lblk : 1;
            return 0;
        }
        /* An index: the last entry starting at or before lblk. */
        int64_t found = -1;
        uint64_t previous = 0;
        for (uint32_t i = 0; i < entries; i++) {
            uint64_t first = get32(h + 12 + 12 * i);
            if (i > 0 && first <= previous)
                return -EIO;
            previous = first;
            if (first <= lblk)
                found = i;
            else {
                if (first < end)
                    end = first;
                break;
            }
        }
        if (found < 0) {
            m->count = (entries > 0 ? (uint64_t)get32(h + 12) : end) - lblk;
            if (m->count == 0 || m->count > end - lblk)
                m->count = end > lblk ? end - lblk : 1;
            return 0;
        }
        const uint8_t *e = h + 12 + 12 * (uint32_t)found;
        uint64_t child = (uint64_t)get16(e + 8) << 32 | get32(e + 4);
        int err = extent_block(v, n, child, depth - 1, &h);
        if (err < 0)
            return err;
        depth--;
    }
    return -EIO;
}

/* Read a block of block numbers (ext2-style maps), checked against the
 * volume. The last level is kept in the node's cache. */
static int indirect_block(struct volume *v, struct node *n, uint64_t block, bool last,
                          const uint8_t **out)
{
    if (!block_ok(v, block, 1))
        return -EIO;
    if (!last) {
        int err = read_blocks(v, block, 1, v->block);
        *out = v->block;
        return err;
    }
    if (n->ind != NULL && n->ind_block == block) {
        *out = n->ind;
        return 0;
    }
    if (n->ind == NULL) {
        n->ind = kmalloc(v->block_size);
        if (n->ind == NULL)
            return -ENOMEM;
    }
    n->ind_block = UINT64_MAX;
    int err = read_blocks(v, block, 1, n->ind);
    if (err < 0)
        return err;
    n->ind_block = block;
    *out = n->ind;
    return 0;
}

/* From entry `index` of a table of `size` block numbers: how many
 * following entries continue the run (holes: more zeros; data: the next
 * block on disk). */
static int run_in_table(const struct volume *v, const uint8_t *table, uint32_t size,
                        uint32_t index, struct mapping *m)
{
    uint32_t first = get32(table + 4 * index);
    uint32_t count = 1;
    while (index + count < size) {
        uint32_t next = get32(table + 4 * (index + count));
        if (first == 0 ? next != 0 : next != first + count)
            break;
        count++;
    }
    m->zero = first == 0;
    m->physical = first;
    m->count = count;
    if (first != 0 && !block_ok(v, first, count))
        return -EIO;
    return 0;
}

/* Where logical block `lblk` is, by the ext2-style block map. */
static int indirect_map(struct volume *v, struct node *n, uint64_t lblk, struct mapping *m)
{
    uint64_t per = v->block_size / 4;          /* block numbers per block */
    if (lblk < 12)
        return run_in_table(v, n->iblock, 12, (uint32_t)lblk, m);
    uint64_t relative = lblk - 12, span = per;
    int levels = 1;
    while (relative >= span) {
        relative -= span;
        if (++levels > 3) {
            m->zero = true;                     /* past what a map can reach */
            m->physical = 0;
            m->count = UINT64_MAX - lblk;
            return 0;
        }
        span *= per;
    }
    uint64_t block = get32(n->iblock + 4 * (11 + levels));
    /* Down the levels: `span` blocks hang under `block`. */
    for (int level = levels; level > 0; level--) {
        if (block == 0) {
            m->zero = true;
            m->physical = 0;
            m->count = span - relative;
            return 0;
        }
        const uint8_t *table;
        int err = indirect_block(v, n, block, level == 1, &table);
        if (err < 0)
            return err;
        span /= per;
        uint64_t index = relative / span;
        relative %= span;
        if (level == 1)
            return run_in_table(v, table, (uint32_t)per, (uint32_t)index, m);
        block = get32(table + 4 * index);
    }
    return -EIO;
}

static int map_block(struct volume *v, struct node *n, uint64_t lblk, struct mapping *m)
{
    if (n->flags & FL_EXTENTS)
        return extent_map(v, n, lblk, m);
    return indirect_map(v, n, lblk, m);
}

/* ------------------------------------------------------------- data -- */

/* Read [offset, offset + size) of a node's contents (clamped to its
 * size). Returns the bytes read, or an error. */
static long node_read(struct volume *v, struct node *n, uint64_t offset, uint8_t *out,
                      size_t size)
{
    if (offset >= n->size)
        return 0;
    if (size > n->size - offset)
        size = (size_t)(n->size - offset);
    if (size > INT64_MAX)
        size = INT64_MAX;
    if (n->inline_data != NULL) {
        memcpy(out, n->inline_data + offset, size);
        return (long)size;
    }
    uint32_t bs = v->block_size;
    size_t done = 0;
    while (done < size) {
        uint64_t lblk = offset / bs;
        uint32_t within = (uint32_t)(offset % bs);
        struct mapping m;
        int err = map_block(v, n, lblk, &m);
        if (err < 0)
            return err;
        size_t left = size - done;
        /* The run in bytes, from `offset` (capped: a hole may be huge). */
        uint64_t run = m.count > (left / bs) + 2 ? left + bs : m.count * bs - within;
        size_t chunk = run < left ? (size_t)run : left;
        if (m.zero) {
            memset(out + done, 0, chunk);
        } else if (within == 0 && chunk >= bs) {
            uint64_t blocks = chunk / bs;
            if (blocks > 256)
                blocks = 256;
            chunk = (size_t)blocks * bs;
            err = read_blocks(v, m.physical, blocks, out + done);
            if (err < 0)
                return err;
        } else {
            if (n->data == NULL) {
                n->data = kmalloc(bs);
                if (n->data == NULL)
                    return -ENOMEM;
            }
            n->data_block = UINT64_MAX;     /* the folder cache is reused */
            err = read_blocks(v, m.physical, 1, n->data);
            if (err < 0)
                return err;
            if (chunk > bs - within)
                chunk = bs - within;
            memcpy(out + done, n->data + within, chunk);
        }
        done += chunk;
        offset += chunk;
    }
    return (long)done;
}

/* -------------------------------------------------------- directories -- */

/* A directory entry's length: 64 KiB blocks need a 17th bit. */
static uint32_t record_length(const struct volume *v, const uint8_t *e)
{
    uint32_t length = get16(e + 4);
    if (v->block_size < 65536)
        return length;
    if (length == 65535 || length == 0)
        return 65536;
    return (length & 65532) | ((length & 3) << 16);
}

/* Check an htree index block's checksum: the counted entries, then the
 * tail with its checksum field as zeros. `at` is where the count/limit
 * pair is. */
static bool dx_csum_ok(const struct volume *v, const struct node *n, const uint8_t *b,
                       uint32_t at)
{
    static const uint8_t zeros[4];
    if (at + 4 > v->block_size)
        return false;
    uint32_t limit = get16(b + at), count = get16(b + at + 2);
    uint32_t tail = at + limit * 8;
    if (count > limit || tail + 8 > v->block_size)
        return false;
    uint32_t c = crc32c_raw(n->csum_seed, b, at + count * 8);
    c = crc32c_raw(c, b + tail, 4);
    c = crc32c_raw(c, zeros, 4);
    return c == get32(b + tail + 4);
}

/*
 * Load folder block `lblk` into n->data, checked. Sets *entries_end to
 * where its entries end (before the checksum tail), 0 for a block without
 * entries (an htree index block, or a hole).
 */
static int dir_block(struct volume *v, struct node *n, uint64_t lblk, uint32_t *entries_end)
{
    uint32_t bs = v->block_size;
    struct mapping m;
    int err = map_block(v, n, lblk, &m);
    if (err < 0)
        return err;
    if (m.zero) {
        *entries_end = 0;
        return 0;
    }
    if (n->data == NULL) {
        n->data = kmalloc(bs);
        if (n->data == NULL)
            return -ENOMEM;
    }
    uint8_t *b = n->data;
    if (n->data_block != lblk) {
        n->data_block = UINT64_MAX;
        err = read_blocks(v, m.physical, 1, b);
        if (err < 0)
            return err;
    }
    /* Htree index blocks: the root (block 0, after "." and "..") and the
     * inner nodes (one empty entry spanning the block). */
    bool root = (n->flags & FL_INDEX) && lblk == 0;
    bool inner = (n->flags & FL_INDEX) && lblk > 0 && get32(b) == 0 &&
                 record_length(v, b) == bs;
    if (root || inner) {
        uint32_t at = root ? 0x18u + b[0x1D] : 8u;
        if (root && b[0x1D] != 8)
            return -EIO;
        if (v->csum && n->data_block != lblk && csum_wrong(dx_csum_ok(v, n, b, at))) {
            klog_warn("ext4: %s: folder inode %u: an index block has a wrong checksum",
                      v->dev->name, n->ino);
            return -EIO;
        }
        n->data_block = lblk;
        *entries_end = 0;
        return 0;
    }
    uint32_t end = bs;
    if (v->csum) {
        const uint8_t *t = b + bs - DIRENT_TAIL_SIZE;
        if (get32(t) != 0 || get16(t + 4) != DIRENT_TAIL_SIZE || t[6] != 0 ||
            t[7] != DIRENT_TAIL_TYPE) {
            klog_warn("ext4: %s: folder inode %u: a block has no checksum", v->dev->name,
                      n->ino);
            return -EIO;
        }
        if (n->data_block != lblk &&
            csum_wrong(crc32c_raw(n->csum_seed, b, bs - DIRENT_TAIL_SIZE) == get32(t + 8))) {
            klog_warn("ext4: %s: folder inode %u: a block has a wrong checksum",
                      v->dev->name, n->ino);
            return -EIO;
        }
        end = bs - DIRENT_TAIL_SIZE;
    }
    n->data_block = lblk;
    *entries_end = end;
    return 0;
}

/*
 * The first entry in use at or after byte `from` of an area of entries
 * (`b`, `size` bytes, each entry's length leading to the next). The walk
 * always starts at the area's beginning, so a position from anywhere
 * lands on an entry. Returns 1 and sets *next (the byte after it), 0 if
 * there is none, -EIO if the chain is damaged.
 */
static int scan_entries(const struct volume *v, const uint8_t *b, uint32_t size, uint32_t from,
                        uint32_t *next, struct dirent *out)
{
    for (uint32_t at = 0; at < size;) {
        if (size - at < DIRENT_HEADER)
            return -EIO;
        const uint8_t *e = b + at;
        uint32_t length = record_length(v, e);
        uint8_t name_length = e[6];
        if (length < DIRENT_MIN || length % 4 != 0 || length > size - at ||
            length < ((DIRENT_HEADER + name_length + 3u) & ~3u))
            return -EIO;
        uint32_t ino = get32(e);
        if (at >= from && ino != 0 && name_length > 0) {
            if (ino > v->inodes_count)
                return -EIO;
            const char *name = (const char *)e + DIRENT_HEADER;
            bool dot = (name_length == 1 && name[0] == '.') ||
                       (name_length == 2 && name[0] == '.' && name[1] == '.');
            /* A '/' or '\0' in a name is damage: never shown. */
            if (!dot && memchr(name, '/', name_length) == NULL &&
                memchr(name, '\0', name_length) == NULL) {
                out->ino = ino;
                out->type = (v->incompat & INCOMPAT_FILETYPE) ? e[7] : 0;
                out->name_length = name_length;
                memcpy(out->name, name, name_length);
                out->name[name_length] = '\0';
                *next = at + length;
                return 1;
            }
        }
        at += length;
    }
    return 0;
}

/* The next entry of folder `n` from position *position (a byte offset in
 * the folder; 0 = the start), skipping "." and "..". 1, 0 at the end, or
 * an error. */
static int dir_next(struct volume *v, struct node *n, uint64_t *position, struct dirent *out)
{
    if (n->inline_data != NULL) {
        /* Two areas: in the inode (56 bytes), then system.data. */
        uint32_t first = I_BLOCK_SIZE - 4;
        while (*position < n->inline_size) {
            bool second = *position >= first;
            uint32_t base = second ? first : 0;
            uint32_t size = second ? (uint32_t)n->inline_size - first : first;
            uint32_t next;
            int r = scan_entries(v, n->inline_data + base, size, (uint32_t)*position - base,
                                 &next, out);
            if (r < 0)
                return r;
            if (r == 1) {
                *position = base + next;
                return 1;
            }
            *position = base + size;
        }
        return 0;
    }
    uint32_t bs = v->block_size;
    while (*position < n->size) {
        uint64_t lblk = *position / bs;
        uint32_t end;
        int err = dir_block(v, n, lblk, &end);
        if (err < 0)
            return err;
        if (end != 0) {
            uint32_t next;
            int r = scan_entries(v, n->data, end, (uint32_t)(*position % bs), &next, out);
            if (r < 0) {
                klog_warn("ext4: %s: folder inode %u: damaged entries in block %lu",
                          v->dev->name, n->ino, (unsigned long)lblk);
                return r;
            }
            if (r == 1) {
                *position = lblk * bs + next;
                return 1;
            }
        } else {
            /* A hole: skip all of it at once. */
            struct mapping m;
            if (map_block(v, n, lblk, &m) == 0 && m.zero && m.count > 1 &&
                m.count < (n->size / bs) + 1) {
                *position = (lblk + m.count) * bs;
                continue;
            }
        }
        *position = (lblk + 1) * bs;
    }
    return 0;
}

static bool ascii_same(const char *a, const char *b, size_t length)
{
    for (size_t i = 0; i < length; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z')
            x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z')
            y = (char)(y + 32);
        if (x != y)
            return false;
    }
    return true;
}

/* Find `name` (`length` bytes) in folder `dir`, reading it in order. In a
 * case-insensitive ("casefold") folder a name differing only in ASCII
 * case is found too. */
static int dir_lookup(struct volume *v, struct node *dir, const char *name, size_t length,
                      uint32_t *ino)
{
    if (length == 0 || length > 255)
        return -ENOENT;
    bool fold = (dir->flags & FL_CASEFOLD) != 0;
    uint32_t folded = 0;
    uint64_t position = 0;
    struct dirent *e = kmalloc(sizeof *e);
    if (e == NULL)
        return -ENOMEM;
    int r;
    while ((r = dir_next(v, dir, &position, e)) == 1) {
        if (e->name_length != length)
            continue;
        if (memcmp(e->name, name, length) == 0) {
            *ino = e->ino;
            kfree(e);
            return 0;
        }
        if (fold && folded == 0 && ascii_same(e->name, name, length))
            folded = e->ino;
    }
    kfree(e);
    if (r < 0)
        return r;
    if (folded != 0) {
        *ino = folded;
        return 0;
    }
    return -ENOENT;
}

/* Path (relative to the volume, "" = the root) -> its loaded node. A link
 * or a file on the way is -ENOTDIR: following links is the VFS's job. */
static int walk(struct volume *v, const char *path, struct node **out)
{
    struct node *n = NULL;
    int err = node_load(v, ROOT_INODE, &n);
    if (err == 0 && !is_dir(n))
        err = -EIO;
    size_t length = strlen(path), i = 0;
    while (err == 0 && i < length) {
        size_t end = i;
        while (end < length && path[end] != '/')
            end++;
        uint32_t ino = 0;
        if (!is_dir(n))
            err = -ENOTDIR;
        else if (n->unreadable)
            err = n->unreadable;
        else
            err = dir_lookup(v, n, path + i, end - i, &ino);
        node_free(n);
        n = NULL;
        if (err == 0)
            err = node_load(v, ino, &n);
        i = end + 1;
    }
    if (err < 0) {
        node_free(n);
        return err;
    }
    *out = n;
    return 0;
}

/* ---------------------------------------------------------- VFS glue -- */

static int ext4_open(struct filesystem *fs, const char *path, unsigned flags,
                     struct vfs_file *file)
{
    if (flags & (FILE_WRITE | FILE_CREATE | FILE_TRUNCATE | FILE_APPEND))
        return -EROFS;
    struct node *n = NULL;
    int err = walk(volume_of(fs), path, &n);
    if (err < 0)
        return err;
    if (is_link(n))
        err = -ELOOP;                   /* the VFS follows links, not us */
    else if (!is_dir(n) && !is_file(n))
        err = -EACCES;                  /* a device, FIFO or socket: nothing here */
    else if (n->unreadable)
        err = n->unreadable;
    if (err < 0) {
        node_free(n);
        return err;
    }
    file->node = n;
    /* Every open loads its own node: the inode number says which file it
     * is, so two opens (or two hard links) of one file share their locks
     * and page cache (fs/lock.h). */
    file->file_id = n->ino;
    file->type = is_dir(n) ? FILE_TYPE_DIR : FILE_TYPE_FILE;
    return 0;
}

static void ext4_close(struct vfs_file *file)
{
    node_free(file->node);
    file->node = NULL;
}

static long ext4_read(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    struct node *n = file->node;
    if (is_dir(n))
        return -EISDIR;
    return node_read(volume_of(file->fs), n, offset, buffer, size);
}

static long ext4_write(struct vfs_file *file, uint64_t offset, const void *buffer, size_t size)
{
    (void)file; (void)offset; (void)buffer; (void)size;
    return -EROFS;
}

static int ext4_truncate(struct vfs_file *file, uint64_t size)
{
    (void)file; (void)size;
    return -EROFS;
}

static int ext4_readdir(struct vfs_file *file, uint64_t *cookie, struct file_entry *out)
{
    struct node *n = file->node;
    if (!is_dir(n))
        return -ENOTDIR;
    struct volume *v = volume_of(file->fs);
    struct dirent *e = kmalloc(sizeof *e);
    if (e == NULL)
        return -ENOMEM;
    int r = dir_next(v, n, cookie, e);
    if (r == 1) {
        memset(out, 0, sizeof *out);
        memcpy(out->name, e->name, (size_t)e->name_length + 1);
        struct node *child;
        if (node_load(v, e->ino, &child) == 0) {
            out->type = child->info.type;
            out->attributes = child->info.attributes;
            out->size = child->info.size;
            out->modified = child->info.modified;
            out->mode = child->info.mode;
            out->uid = child->info.uid;
            out->gid = child->info.gid;
            node_free(child);
        } else {
            /* A damaged inode is still listed (what the entry says); it
             * fails when it is used. */
            out->type = e->type == 2 ? FILE_TYPE_DIR : e->type == 7 ? FILE_TYPE_LINK
                                                                    : FILE_TYPE_FILE;
            out->attributes = FILE_ATTR_READ_ONLY;
        }
    }
    kfree(e);
    return r;
}

static int ext4_fstat(struct vfs_file *file, struct file_info *out)
{
    *out = ((struct node *)file->node)->info;
    return 0;
}

static int ext4_stat(struct filesystem *fs, const char *path, struct file_info *out)
{
    struct node *n = NULL;
    int err = walk(volume_of(fs), path, &n);
    if (err < 0)
        return err;
    *out = n->info;
    node_free(n);
    return 0;
}

static int ext4_readlink(struct filesystem *fs, const char *path, char *out, size_t size)
{
    struct volume *v = volume_of(fs);
    struct node *n = NULL;
    int err = walk(v, path, &n);
    if (err < 0)
        return err;
    if (!is_link(n))
        err = -EINVAL;
    else if (n->size > SYMLINK_MAX)
        err = -EIO;
    else if (n->size + 1 > size)
        err = -ENAMETOOLONG;
    else if (n->unreadable)
        err = n->unreadable;
    else if (n->fast_link)
        memcpy(out, n->iblock, (size_t)n->size);
    else {
        long got = node_read(v, n, 0, (uint8_t *)out, (size_t)n->size);
        if (got >= 0 && (uint64_t)got != n->size)
            got = -EIO;
        if (got < 0)
            err = (int)got;
    }
    if (err == 0 && memchr(out, '\0', (size_t)n->size) != NULL)
        err = -EIO;                     /* a '\0' inside: damage */
    int length = (int)n->size;
    node_free(n);
    if (err < 0)
        return err;
    out[length] = '\0';
    return length;
}

static int read_only_op(struct filesystem *fs, const char *path)
{
    (void)fs; (void)path;
    return -EROFS;
}

static int read_only_pair(struct filesystem *fs, const char *from, const char *to)
{
    (void)fs; (void)from; (void)to;
    return -EROFS;
}

static int ext4_chmod(struct filesystem *fs, const char *path, uint32_t mode)
{
    (void)fs; (void)path; (void)mode;
    return -EROFS;
}

static int ext4_chown(struct filesystem *fs, const char *path, uint32_t uid, uint32_t gid)
{
    (void)fs; (void)path; (void)uid; (void)gid;
    return -EROFS;
}

static int ext4_sync(struct filesystem *fs)
{
    (void)fs;
    return 0;                           /* nothing is ever written */
}

static int ext4_statfs(struct filesystem *fs, struct fs_info *out)
{
    struct volume *v = volume_of(fs);
    memset(out, 0, sizeof *out);
    strlcpy(out->type, "ext4", sizeof out->type);
    strlcpy(out->label, v->label, sizeof out->label);
    out->total_bytes = v->blocks_count * v->block_size;
    out->free_bytes = v->free_clusters * v->cluster_size;
    if (out->free_bytes > out->total_bytes)
        out->free_bytes = out->total_bytes;
    out->block_size = v->block_size;
    out->read_only = 1;
    return 0;
}

static void volume_free(struct volume *v)
{
    if (v == NULL)
        return;
    kfree(v->group);
    kfree(v->block);
    kfree(v->raw);
    kfree(v);
}

static void ext4_unmount(struct filesystem *fs)
{
    struct volume *v = volume_of(fs);
    block_put_user(v->dev);
    volume_free(v);
    fs->data = NULL;
}

static const struct fs_ops ext4_ops = {
    .open = ext4_open, .close = ext4_close, .read = ext4_read, .write = ext4_write,
    .truncate = ext4_truncate, .readdir = ext4_readdir, .fstat = ext4_fstat,
    .stat = ext4_stat, .mkdir = read_only_op, .unlink = read_only_op, .rmdir = read_only_op,
    .rename = read_only_pair, .chmod = ext4_chmod, .chown = ext4_chown,
    .symlink = read_only_pair, .readlink = ext4_readlink, .link = read_only_pair,
    .sync = ext4_sync, .statfs = ext4_statfs, .unmount = ext4_unmount,
};

/* ------------------------------------------------------------- mount -- */

static int read_superblock(struct block_device *dev, uint8_t *sb)
{
    if (dev->sectors < (SUPERBLOCK_OFFSET + SUPERBLOCK_SIZE) / SECTOR_SIZE)
        return -EINVAL;
    return block_read(dev, SUPERBLOCK_OFFSET / SECTOR_SIZE, SUPERBLOCK_SIZE / SECTOR_SIZE, sb);
}

/* The few fields a volume can't do without, sane. */
static bool superblock_plausible(const uint8_t *sb)
{
    return get16(sb + SB_MAGIC) == MAGIC && get32(sb + SB_LOG_BLOCK_SIZE) <= 6 &&
           get32(sb + SB_REV_LEVEL) <= 1 && get32(sb + SB_INODES_PER_GROUP) != 0 &&
           get32(sb + SB_BLOCKS_PER_GROUP) != 0;
}

bool ext4_probe(struct block_device *dev)
{
    uint8_t *sb = kmalloc(SUPERBLOCK_SIZE);
    bool yes = sb != NULL && read_superblock(dev, sb) == 0 && superblock_plausible(sb);
    kfree(sb);
    return yes;
}

uint32_t ext4_volume_serial(struct block_device *dev)
{
    uint8_t *sb = kmalloc(SUPERBLOCK_SIZE);
    uint32_t serial = 0;
    if (sb != NULL && read_superblock(dev, sb) == 0 && superblock_plausible(sb))
        memcpy(&serial, sb + SB_UUID, 4);
    kfree(sb);
    return serial;
}

/* Does group g keep a copy of the superblock (and descriptors)? */
static bool has_super(const struct volume *v, uint32_t g)
{
    if (g == 0)
        return true;
    if (v->compat & COMPAT_SPARSE_SUPER2)
        return g == v->backup_bgs[0] || g == v->backup_bgs[1];
    if (g == 1 || !(v->ro_compat & RO_COMPAT_SPARSE_SUPER))
        return true;
    if (g % 2 == 0)
        return false;
    for (uint32_t base = 3; base <= 7; base += 2) {
        uint64_t p = base;
        while (p < g)
            p *= base;
        if (p == g)
            return true;
    }
    return false;
}

/* The block holding group g's descriptor. With meta_bg, the groups are
 * gathered in "meta groups" of one block of descriptors each, kept in the
 * meta group's first group. */
static uint64_t descriptor_block(const struct volume *v, uint32_t g)
{
    uint32_t per_block = v->block_size / v->desc_size;
    uint32_t meta = g / per_block;
    if (!(v->incompat & INCOMPAT_META_BG) || meta < v->first_meta_bg)
        return v->first_data_block + 1 + meta;
    uint32_t first = meta * per_block;
    uint64_t block = (uint64_t)first * v->blocks_per_group + v->first_data_block;
    return block + (has_super(v, first) ? 1 : 0);
}

static bool descriptor_csum_ok(const struct volume *v, uint32_t g, const uint8_t *d)
{
    static const uint8_t zeros[2];
    if (v->csum) {
        uint32_t c = crc32c_raw(v->csum_seed, &g, 4);
        c = crc32c_raw(c, d, GD_CHECKSUM);
        c = crc32c_raw(c, zeros, 2);
        c = crc32c_raw(c, d + GD_CHECKSUM + 2, v->desc_size - GD_CHECKSUM - 2);
        return (c & 0xFFFF) == get16(d + GD_CHECKSUM);
    }
    if (v->gdt_csum) {
        uint16_t c = crc16(0xFFFF, v->uuid, 16);
        c = crc16(c, &g, 4);
        c = crc16(c, d, GD_CHECKSUM);
        if ((v->incompat & INCOMPAT_64BIT) && v->desc_size > GD_CHECKSUM + 2)
            c = crc16(c, d + GD_CHECKSUM + 2, v->desc_size - GD_CHECKSUM - 2);
        return c == get16(d + GD_CHECKSUM);
    }
    return true;
}

/* Read every group descriptor. A wrong one marks its group bad. */
static int load_groups(struct volume *v)
{
    v->group = kcalloc(v->groups, sizeof *v->group);
    if (v->group == NULL)
        return -ENOMEM;
    uint64_t table_blocks = ((uint64_t)v->inodes_per_group * v->inode_size + v->block_size - 1) /
                            v->block_size;
    bool wide = (v->incompat & INCOMPAT_64BIT) != 0;
    uint64_t loaded = UINT64_MAX;
    uint32_t bad = 0;
    for (uint32_t g = 0; g < v->groups; g++) {
        uint64_t block = descriptor_block(v, g);
        if (block != loaded) {
            int err = read_blocks(v, block, 1, v->block);
            if (err < 0)
                return err;
            loaded = block;
        }
        const uint8_t *d = v->block + (g % (v->block_size / v->desc_size)) * v->desc_size;
        struct group *group = &v->group[g];
        group->inode_table = get32(d + GD_INODE_TABLE_LO);
        group->itable_unused = get16(d + GD_ITABLE_UNUSED_LO);
        uint64_t free = get16(d + GD_FREE_BLOCKS_LO);
        if (wide) {
            group->inode_table |= (uint64_t)get32(d + GD_INODE_TABLE_HI) << 32;
            group->itable_unused |= (uint32_t)get16(d + GD_ITABLE_UNUSED_HI) << 16;
            free |= (uint64_t)get16(d + GD_FREE_BLOCKS_HI) << 16;
        }
        group->flags = get16(d + GD_FLAGS);
        group->bad = csum_wrong(descriptor_csum_ok(v, g, d)) ||
                     !block_ok(v, group->inode_table, table_blocks) ||
                     group->itable_unused > v->inodes_per_group;
        if (group->bad)
            bad++;
        else
            v->free_clusters += free;
    }
    if (bad > 0)
        klog_warn("ext4: %s: %u group descriptor(s) damaged: their files can't be read",
                  v->dev->name, bad);
    return 0;
}

/* Fill the volume from the superblock, refusing what we can't read. */
static int take_superblock(struct volume *v, const uint8_t *sb)
{
    const char *name = v->dev->name;
    if (!superblock_plausible(sb))
        return -EINVAL;
    uint32_t log = get32(sb + SB_LOG_BLOCK_SIZE);
    v->block_size = 1024u << log;
    v->sectors_per_block = v->block_size / SECTOR_SIZE;
    bool rev0 = get32(sb + SB_REV_LEVEL) == 0;
    v->compat = rev0 ? 0 : get32(sb + SB_COMPAT);
    v->incompat = rev0 ? 0 : get32(sb + SB_INCOMPAT);
    v->ro_compat = rev0 ? 0 : get32(sb + SB_RO_COMPAT);
    memcpy(v->uuid, sb + SB_UUID, 16);
    memcpy(v->label, sb + SB_VOLUME_NAME, 16);
    v->label[16] = '\0';

    v->csum = (v->ro_compat & RO_COMPAT_METADATA_CSUM) != 0;
    v->gdt_csum = !v->csum && (v->ro_compat & RO_COMPAT_GDT_CSUM);
    if (v->csum) {
        if (sb[SB_CHECKSUM_TYPE] != 1) {
            klog_warn("ext4: %s: unknown checksum type %u: not mounted", name,
                      sb[SB_CHECKSUM_TYPE]);
            return -ENOSYS;
        }
        if (csum_wrong(crc32c_raw(~0u, sb, SB_CHECKSUM) == get32(sb + SB_CHECKSUM))) {
            klog_warn("ext4: %s: the superblock's checksum is wrong (damaged): not mounted",
                      name);
            return -EIO;
        }
        v->csum_seed = (v->incompat & INCOMPAT_CSUM_SEED) ? get32(sb + SB_CHECKSUM_SEED)
                                                          : crc32c_raw(~0u, v->uuid, 16);
    }
    uint32_t unknown = v->incompat & ~(uint32_t)INCOMPAT_KNOWN;
    if (v->incompat & INCOMPAT_ENCRYPT) {
        klog_warn("ext4: %s: uses Linux's encryption, which Kovalen can't read: not mounted",
                  name);
        return -ENOSYS;
    }
    if (unknown) {
        klog_warn("ext4: %s: uses features Kovalen doesn't know (incompat 0x%x): not mounted",
                  name, unknown);
        return -ENOSYS;
    }
    if (v->incompat & INCOMPAT_RECOVER) {
        klog_warn("ext4: %s: this disk was not shut down cleanly in Linux: let Linux check it "
                  "(e2fsck) first. Not mounted", name);
        return -ENOSYS;
    }
    if (get16(sb + SB_STATE) & STATE_ERRORS)
        klog_warn("ext4: %s: Linux found errors on this volume; e2fsck should check it", name);

    v->blocks_count = get32(sb + SB_BLOCKS_LO);
    if (v->incompat & INCOMPAT_64BIT)
        v->blocks_count |= (uint64_t)get32(sb + SB_BLOCKS_HI) << 32;
    v->first_data_block = get32(sb + SB_FIRST_DATA_BLOCK);
    v->blocks_per_group = get32(sb + SB_BLOCKS_PER_GROUP);
    v->inodes_per_group = get32(sb + SB_INODES_PER_GROUP);
    v->inodes_count = get32(sb + SB_INODES_COUNT);
    v->inode_size = rev0 ? GOOD_OLD_INODE_SIZE : get16(sb + SB_INODE_SIZE);
    uint32_t first_ino = rev0 ? 11 : get32(sb + SB_FIRST_INO);
    v->desc_size = (v->incompat & INCOMPAT_64BIT) ? get16(sb + SB_DESC_SIZE) : 32;
    v->first_meta_bg = get32(sb + SB_FIRST_META_BG);
    v->backup_bgs[0] = get32(sb + SB_BACKUP_BGS);
    v->backup_bgs[1] = get32(sb + SB_BACKUP_BGS + 4);
    v->cluster_size = v->block_size;
    if (v->ro_compat & RO_COMPAT_BIGALLOC) {
        uint32_t clog = get32(sb + SB_LOG_CLUSTER_SIZE);
        if (clog < log || clog > log + 16) {
            klog_warn("ext4: %s: impossible cluster size: not mounted", name);
            return -EIO;
        }
        v->cluster_size = 1024u << (clog > 20 ? 20 : clog);
    }

    /* Everything must agree, and the volume fit the device. Written as
     * divisions where a product of disk numbers could wrap. */
    uint32_t first = v->block_size == 1024 && !(v->ro_compat & RO_COMPAT_BIGALLOC) ? 1u : 0u;
    bool sane = v->blocks_count > v->first_data_block &&
                v->blocks_count <= v->dev->sectors / v->sectors_per_block &&
                v->first_data_block == first &&
                v->blocks_per_group >= 8 && v->blocks_per_group <= 8 * v->block_size &&
                v->inode_size >= GOOD_OLD_INODE_SIZE && v->inode_size <= v->block_size &&
                (v->inode_size & (v->inode_size - 1)) == 0 &&
                v->inodes_per_group <= 8 * v->block_size &&
                v->desc_size >= 32 && v->desc_size <= 1024 && v->desc_size <= v->block_size &&
                (v->desc_size & (v->desc_size - 1)) == 0 &&
                (!(v->incompat & INCOMPAT_64BIT) || v->desc_size >= 64);
    if (sane) {
        uint64_t groups = (v->blocks_count - v->first_data_block + v->blocks_per_group - 1) /
                          v->blocks_per_group;
        sane = groups <= UINT32_MAX / v->inodes_per_group &&
               (uint64_t)v->inodes_count == groups * v->inodes_per_group &&
               first_ino > ROOT_INODE && first_ino <= v->inodes_count;
        v->groups = (uint32_t)groups;
    }
    if (!sane) {
        klog_warn("ext4: %s: the superblock's numbers don't fit together (damaged): "
                  "not mounted", name);
        return -EIO;
    }
    return 0;
}

int ext4_mount(struct block_device *dev, struct filesystem **out)
{
    struct volume *v = kzalloc(sizeof *v);
    uint8_t *sb = kmalloc(SUPERBLOCK_SIZE);
    int err = v == NULL || sb == NULL ? -ENOMEM : read_superblock(dev, sb);
    if (err == 0) {
        v->dev = dev;
        err = take_superblock(v, sb);
    }
    kfree(sb);
    if (err == 0) {
        v->block = kmalloc(v->block_size);
        v->raw = kmalloc(v->inode_size);
        if (v->block == NULL || v->raw == NULL)
            err = -ENOMEM;
    }
    if (err == 0)
        err = load_groups(v);
    /* The root must be a readable folder. */
    struct node *root = NULL;
    if (err == 0) {
        err = node_load(v, ROOT_INODE, &root);
        if (err == 0 && !is_dir(root))
            err = -EIO;
        node_free(root);
        if (err < 0)
            klog_warn("ext4: %s: the root folder can't be read (%s): not mounted", dev->name,
                      error_name(err));
    }
    struct filesystem *fs = err == 0 ? kzalloc(sizeof *fs) : NULL;
    if (err == 0 && fs == NULL)
        err = -ENOMEM;
    if (err < 0) {
        volume_free(v);
        return err;
    }
    vfs_filesystem_init(fs, &ext4_ops, "ext4", v);
    fs->device = dev;
    memcpy(&fs->volume_serial, v->uuid, 4);
    fs->read_only = true;
    /* Mounted means "in use", as for the others: the device can't be
     * unregistered, repartitioned or formatted under the volume. */
    block_get_user(dev);
    *out = fs;
    return 0;
}
