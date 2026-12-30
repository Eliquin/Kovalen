/*
 * ext4_internal.h - what the parts of the ext4 driver share. Not for the
 * rest of the kernel: fs/ext4.h is the driver's face.
 *
 * The driver is these files:
 *   ext4.c          mounting, and reading: inodes, extent trees, block
 *                   maps, folders, inline data (see the long comment there
 *                   for ext4 in a few minutes)
 *   ext4_htree.c    hashed folder indexes (dir_index): lookups through
 *                   them, and keeping them right as names come and go
 *   ext4_journal.c  the journal (jbd2): every change to the volume's
 *                   bookkeeping goes through a TRANSACTION written there
 *                   first; replaying it after a crash
 *   ext4_alloc.c    taking and giving back blocks and inodes (the bitmaps,
 *                   the group descriptors), changing extent trees, the
 *                   orphan list
 *   ext4_write.c    the file operations that change things: create, write,
 *                   truncate, delete, folders, rename, links, chmod, chown
 *   ext4_fsck.c     checking a volume
 *   ext4_mkfs.c     making a new volume (format --ext4)
 *   ext4_grow.c     growing a volume to fill its (enlarged) partition
 *
 * Every on-disk number is little-endian, except in the journal (jbd2
 * came from a big-endian world, and its blocks are big-endian).
 */
#ifndef FS_EXT4_INTERNAL_H
#define FS_EXT4_INTERNAL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/file.h"
#include "fs/vfs.h"
#include "lib/string.h"

struct block_device;

#define SUPERBLOCK_OFFSET   1024
#define SUPERBLOCK_SIZE     1024
#define MAGIC               0xEF53
#define ROOT_INODE          2
#define RESIZE_INODE        7
#define JOURNAL_INODE       8

/* Superblock fields (byte offsets). */
#define SB_INODES_COUNT     0x00
#define SB_BLOCKS_LO        0x04
#define SB_R_BLOCKS_LO      0x08
#define SB_FREE_BLOCKS_LO   0x0C
#define SB_FREE_INODES      0x10
#define SB_FIRST_DATA_BLOCK 0x14
#define SB_LOG_BLOCK_SIZE   0x18
#define SB_LOG_CLUSTER_SIZE 0x1C
#define SB_BLOCKS_PER_GROUP 0x20
#define SB_CLUSTERS_PER_GROUP 0x24
#define SB_INODES_PER_GROUP 0x28
#define SB_MTIME            0x2C
#define SB_WTIME            0x30
#define SB_MNT_COUNT        0x34
#define SB_MAGIC            0x38
#define SB_STATE            0x3A
#define SB_ERRORS           0x3C
#define SB_LASTCHECK        0x40
#define SB_CREATOR_OS       0x48
#define SB_REV_LEVEL        0x4C
#define SB_FIRST_INO        0x54
#define SB_INODE_SIZE       0x58
#define SB_BLOCK_GROUP_NR   0x5A
#define SB_COMPAT           0x5C
#define SB_INCOMPAT         0x60
#define SB_RO_COMPAT        0x64
#define SB_UUID             0x68
#define SB_VOLUME_NAME      0x78
#define SB_RESERVED_GDT     0xCE
#define SB_JOURNAL_UUID     0xD0
#define SB_JOURNAL_INUM     0xE0
#define SB_JOURNAL_DEV      0xE4
#define SB_LAST_ORPHAN      0xE8
#define SB_HASH_SEED        0xEC
#define SB_DEF_HASH_VERSION 0xFC
#define SB_JNL_BACKUP_TYPE  0xFD
#define SB_DESC_SIZE        0xFE
#define SB_DEFAULT_MOUNT_OPTS 0x100
#define SB_FIRST_META_BG    0x104
#define SB_MKFS_TIME        0x108
#define SB_JNL_BLOCKS       0x10C
#define SB_BLOCKS_HI        0x150
#define SB_R_BLOCKS_HI      0x154
#define SB_FREE_BLOCKS_HI   0x158
#define SB_MIN_EXTRA_ISIZE  0x15C
#define SB_WANT_EXTRA_ISIZE 0x15E
#define SB_FLAGS            0x160
#define SB_LOG_GROUPS_PER_FLEX 0x174
#define SB_CHECKSUM_TYPE    0x175
#define SB_KBYTES_WRITTEN   0x178
#define SB_BACKUP_BGS       0x24C
#define SB_CHECKSUM_SEED    0x270
#define SB_WTIME_HI         0x274
#define SB_MTIME_HI         0x275
#define SB_MKFS_TIME_HI     0x276
#define SB_LASTCHECK_HI     0x277
#define SB_ORPHAN_FILE_INUM 0x280
#define SB_CHECKSUM         0x3FC

#define STATE_VALID         0x0001      /* unmounted cleanly            */
#define STATE_ERRORS        0x0002      /* Linux found errors           */
#define STATE_ORPHANS       0x0004      /* orphans being cleaned up     */

/* Features. COMPAT ones may be ignored by a reader; RO_COMPAT ones by a
 * reader but not a writer; INCOMPAT ones by nobody. */
#define COMPAT_DIR_PREALLOC     0x0001
#define COMPAT_IMAGIC_INODES    0x0002
#define COMPAT_HAS_JOURNAL      0x0004
#define COMPAT_EXT_ATTR         0x0008
#define COMPAT_RESIZE_INODE     0x0010
#define COMPAT_DIR_INDEX        0x0020
#define COMPAT_SPARSE_SUPER2    0x0200
#define COMPAT_FAST_COMMIT      0x0400
#define COMPAT_STABLE_INODES    0x0800
#define COMPAT_ORPHAN_FILE      0x1000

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

#define RO_COMPAT_SPARSE_SUPER  0x0001
#define RO_COMPAT_LARGE_FILE    0x0002
#define RO_COMPAT_HUGE_FILE     0x0008
#define RO_COMPAT_GDT_CSUM      0x0010
#define RO_COMPAT_DIR_NLINK     0x0020
#define RO_COMPAT_EXTRA_ISIZE   0x0040
#define RO_COMPAT_QUOTA         0x0100
#define RO_COMPAT_BIGALLOC      0x0200
#define RO_COMPAT_METADATA_CSUM 0x0400
#define RO_COMPAT_READONLY      0x1000
#define RO_COMPAT_PROJECT       0x2000
#define RO_COMPAT_ORPHAN_PRESENT 0x10000

/* Group descriptor fields. */
#define GD_BLOCK_BITMAP_LO  0x00
#define GD_INODE_BITMAP_LO  0x04
#define GD_INODE_TABLE_LO   0x08
#define GD_FREE_BLOCKS_LO   0x0C
#define GD_FREE_INODES_LO   0x0E
#define GD_USED_DIRS_LO     0x10
#define GD_FLAGS            0x12
#define GD_BLOCK_CSUM_LO    0x18
#define GD_INODE_CSUM_LO    0x1A
#define GD_ITABLE_UNUSED_LO 0x1C
#define GD_CHECKSUM         0x1E
#define GD_BLOCK_BITMAP_HI  0x20
#define GD_INODE_BITMAP_HI  0x24
#define GD_INODE_TABLE_HI   0x28
#define GD_FREE_BLOCKS_HI   0x2C
#define GD_FREE_INODES_HI   0x2E
#define GD_USED_DIRS_HI     0x30
#define GD_ITABLE_UNUSED_HI 0x32
#define GD_BLOCK_CSUM_HI    0x38
#define GD_INODE_CSUM_HI    0x3A
#define BG_INODE_UNINIT     0x0001      /* the inode bitmap was never written */
#define BG_BLOCK_UNINIT     0x0002      /* the block bitmap was never written */
#define BG_INODE_ZEROED     0x0004      /* the inode table is all zeros     */

/* Inode fields. */
#define I_MODE              0x00
#define I_UID               0x02
#define I_SIZE_LO           0x04
#define I_ATIME             0x08
#define I_CTIME             0x0C
#define I_MTIME             0x10
#define I_DTIME             0x14
#define I_GID               0x18
#define I_LINKS             0x1A
#define I_BLOCKS_LO         0x1C
#define I_FLAGS             0x20
#define I_VERSION_LO        0x24        /* osd1: Linux's l_i_version        */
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
#define I_CTIME_EXTRA       0x84
#define I_MTIME_EXTRA       0x88
#define I_ATIME_EXTRA       0x8C
#define I_CRTIME            0x90
#define I_CRTIME_EXTRA      0x94
#define I_VERSION_HI        0x98
#define GOOD_OLD_INODE_SIZE 128
#define I_BLOCK_SIZE        60
#define EXTRA_ISIZE_NEW     32          /* what new inodes get: up to i_projid */

#define FL_HUGE_FILE        0x00040000u
#define FL_INDEX            0x00001000u     /* a folder with an htree */
#define FL_ENCRYPT          0x00000800u
#define FL_EXTENTS          0x00080000u
#define FL_EA_INODE         0x00200000u
#define FL_VERITY           0x00100000u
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
#define S_ISUID             04000u
#define S_ISGID             02000u

/* Extents. */
#define EXTENT_MAGIC        0xF30A
#define EXTENT_MAX_DEPTH    5
#define EXTENT_INIT_MAX     32768       /* longer "lengths" mean uninitialised */
#define EXTENT_UNINIT_MAX   32767

/* Directory entries. */
#define DIRENT_HEADER       8
#define DIRENT_MIN          12          /* a one-byte name, rounded up */
#define DIRENT_TAIL_SIZE    12
#define DIRENT_TAIL_TYPE    0xDE
#define FT_UNKNOWN          0
#define FT_REG              1
#define FT_DIR              2
#define FT_SYMLINK          7

/* Extended attributes (in the inode, for inline data; and blocks). */
#define XATTR_MAGIC         0xEA020000u
#define XATTR_INDEX_SYSTEM  7

#define SYMLINK_MAX         4096        /* Linux's limit for a link's text */
#define LINK_MAX            65000       /* past this a folder's count says 1 */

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

static inline bool csum_wrong(bool right)
{
    return !right && CHECKSUMS_REQUIRED;
}

static inline uint16_t get16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static inline void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
/* The journal's numbers are big-endian. */
static inline uint32_t get_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static inline uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}
static inline void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}

struct group {
    uint64_t block_bitmap, inode_bitmap, inode_table;
    uint32_t free_blocks, free_inodes, used_dirs;
    uint32_t itable_unused;             /* inodes at the end never used */
    uint16_t flags;
    bool     bad;                       /* its descriptor is wrong: its inodes are -EIO */
    bool     dirty;                     /* changed: stored again at the next commit */
};

/* A run of the journal's blocks: journal blocks lblk.. are pblk.. */
struct journal_run {
    uint32_t lblk, count;
    uint64_t pblk;
};

/* The journal (ext4_journal.c). Its blocks are counted from 0, the
 * journal's own superblock; the log is blocks `first` .. `maxlen` - 1,
 * used in a circle. */
struct journal {
    bool     present;                   /* the volume has one we can use  */
    struct journal_run *runs;
    uint32_t run_count;
    uint32_t maxlen, first;
    uint32_t sequence;                  /* the next transaction's number  */
    uint32_t head;                      /* where the next one is written  */
    uint32_t start;                     /* the oldest not yet checkpointed;
                                         * 0: the journal is empty        */
    uint32_t compat, incompat, ro_compat;
    bool     csum_v2, csum_v3, b64;     /* how its blocks look            */
    uint32_t seed;                      /* crc32c(~0, uuid)                */
    uint8_t  uuid[16];
    uint8_t *jsb;                       /* its superblock, one block       */
};

/* The running transaction: the metadata blocks changed since the last
 * commit, in memory until it commits (ext4_journal.c). */
struct tx_buffer {
    uint64_t block;
    uint8_t *data;
};
struct block_range {
    uint64_t start, count;
};
struct transaction {
    struct tx_buffer *buffers;
    uint32_t count, capacity;
    uint32_t *slots;                    /* hash table: index + 1, 0 = empty */
    uint32_t slot_count;
    uint64_t *revoked;                  /* freed metadata blocks          */
    uint32_t revoked_count, revoked_capacity;
    struct block_range *frees;          /* blocks freed: given back to the
                                         * bitmaps when it commits        */
    uint32_t free_count, free_capacity;
    uint64_t freed_blocks;              /* their total                    */
    uint32_t limit;                     /* commit before it grows past this */
};

struct node;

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
    uint32_t hash_seed[4];              /* for folder index hashes        */
    bool     hash_unsigned;             /* names hashed as unsigned chars */
    uint8_t  def_hash_version;          /* the hash new indexes use       */
    uint64_t free_clusters;
    struct group *group;
    uint8_t *block;                     /* scratch: one block */
    uint8_t *raw;                       /* scratch: one inode */

    /* Writing. */
    bool     writable;                  /* everything checked: we write it */
    bool     failed;                    /* a change failed half way: read-only
                                         * from now on, the change dropped  */
    char     why_read_only[128];        /* for people ("" when writable)  */
    uint8_t  sb[SUPERBLOCK_SIZE];       /* the superblock, kept current   */
    uint64_t sb_block;                  /* the block it is in, and where  */
    uint32_t sb_offset;
    bool     sb_dirty;                  /* stored at the next commit      */
    uint64_t free_blocks;               /* the superblock's counts        */
    uint32_t free_inodes;
    uint64_t reserved_blocks;           /* for root only                  */
    uint32_t first_ino;
    uint32_t reserved_gdt;              /* blocks after the descriptors   */
    uint32_t gdt_blocks;                /* blocks of group descriptors    */
    uint32_t generation;                /* for new inodes                 */
    uint32_t last_group;                /* where the last block came from */
    int64_t  stamp_second;              /* for nanosecond time stamps     */
    uint64_t stamp_base_ms;
    struct journal journal;
    struct transaction tx;
    struct node *nodes;                 /* every node in use              */
    /* The "system zone" (audit 9, K1002): the blocks the volume's own
     * bookkeeping lives in - superblocks and descriptor copies, bitmaps,
     * inode tables, the journal - sorted and merged, built when the
     * volume is mounted for writing. A bitmap that offers one of them as
     * free is damage: the allocator refuses it. NULL on read-only mounts. */
    struct block_range *zone;
    uint32_t zone_count;
};

struct node {
    struct node *next;                  /* in volume->nodes                 */
    uint32_t refs;
    uint32_t ino;
    uint8_t *raw;                       /* the inode as stored: changes are
                                         * made here, then stored         */
    uint8_t *iblock;                    /* raw + I_BLOCK                    */
    uint16_t mode;                      /* the whole i_mode, type bits too */
    uint32_t flags;
    uint64_t size;
    uint32_t csum_seed;                 /* for its extent and folder blocks */
    bool     fast_link;                 /* the link's text is in iblock */
    bool     orphan;                    /* on the orphan list             */
    int      unreadable;                /* why its contents can't be read, or 0 */
    struct file_info info;
    /* Inline data: the bytes (a file), or the two areas of entries (a
     * folder: iblock after the parent's number, then system.data). */
    uint8_t *inline_data;
    size_t   inline_size;
    /* Caches (loaded on first use, dropped by node_uncache). */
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
    bool     uninit;                    /* zero because uninitialised (not a hole) */
};

struct dirent {
    uint32_t ino;
    uint8_t  type;
    uint8_t  name_length;
    char     name[256];
};

/* A place in a folder block being changed (in the transaction): the
 * entry at `at`, the one before it in the block (UINT32_MAX: none). */
struct dir_place {
    uint8_t *b;
    uint64_t lblk;
    uint32_t at, before;
};

/* An htree index that can't be used (ext4_htree.c): readers read the
 * folder in order instead; writers drop the index. Never leaves the
 * driver. */
#define EXT4_BAD_INDEX      (-4095)

/* The bytes an entry with a name of `length` needs (rounded to 4). */
static inline uint32_t ext4_dirent_size(uint32_t length)
{
    return (DIRENT_HEADER + length + 3) & ~3u;
}

static inline struct volume *volume_of(struct filesystem *fs)
{
    return fs->data;
}

static inline bool is_dir(const struct node *n)  { return (n->mode & S_IFMT) == S_IFDIR; }
static inline bool is_link(const struct node *n) { return (n->mode & S_IFMT) == S_IFLNK; }
static inline bool is_file(const struct node *n) { return (n->mode & S_IFMT) == S_IFREG; }

/* ------------------------------------------------------------ ext4.c -- */
int  ext4_read_blocks(struct volume *v, uint64_t block, uint64_t count, void *buffer);
bool ext4_block_ok(const struct volume *v, uint64_t block, uint64_t count);
/* The system zone (ext4_alloc.c): (re)built from the group descriptors and
 * the journal; does [start, start + count) touch it? */
int  ext4_system_zone_build(struct volume *v);
/* Take "system.data" out of the attributes kept in the inode `raw`, every
 * entry checked first (ext4_write.c; -EIO and nothing changed if damaged;
 * check_only: only the check). */
int  ext4_inline_attribute_remove(const struct volume *v, uint8_t *raw, bool check_only);
bool ext4_system_zone_hits(const struct volume *v, uint64_t start, uint64_t count);
uint16_t ext4_crc16(uint16_t crc, const void *data, size_t length);
uint32_t ext4_inode_seed(const struct volume *v, uint32_t ino, uint32_t generation);
uint32_t ext4_inode_csum(const struct volume *v, uint32_t ino, const uint8_t *raw);
bool ext4_inode_fits(const struct volume *v, const uint8_t *raw, uint32_t offset, uint32_t size);
/* Where inode `ino` is: the block of the inode table, and the byte in it. */
int  ext4_inode_place(const struct volume *v, uint32_t ino, uint64_t *block, uint32_t *offset);
/* The node of inode `ino`: the one in use, or loaded. Give it back with
 * ext4_node_put. A deleted inode is -EIO. */
int  ext4_node_get(struct volume *v, uint32_t ino, struct node **out);
int  ext4_node_get_orphan(struct volume *v, uint32_t ino, struct node **out);
void ext4_node_hold(struct node *n);
void ext4_node_put(struct volume *v, struct node *n);
/* Work out the node's fields (mode, size, info, inline data...) from its
 * raw inode again, after a change. */
int  ext4_node_parse(struct volume *v, struct node *n);
void ext4_node_uncache(struct node *n);
int  ext4_map_block(struct volume *v, struct node *n, uint64_t lblk, struct mapping *m);
long ext4_node_read(struct volume *v, struct node *n, uint64_t offset, uint8_t *out, size_t size);
uint32_t ext4_record_length(const struct volume *v, const uint8_t *e);
void ext4_set_record_length(const struct volume *v, uint8_t *e, uint32_t length);
int  ext4_dir_lookup(struct volume *v, struct node *dir, const char *name, size_t length,
                     uint32_t *ino);
int  ext4_dir_next(struct volume *v, struct node *n, uint64_t *position, struct dirent *out);
/* Path (relative to the volume, "" = the root) -> its node. */
int  ext4_walk(struct volume *v, const char *path, struct node **out);
int  ext4_inline_attribute(const struct volume *v, const uint8_t *raw, const uint8_t **value,
                           uint32_t *size, uint32_t *entry_at);
bool ext4_has_super(const struct volume *v, uint32_t g);
uint64_t ext4_descriptor_block(const struct volume *v, uint32_t g);
uint16_t ext4_descriptor_csum(const struct volume *v, uint32_t g, const uint8_t *d);
uint64_t ext4_group_first(const struct volume *v, uint32_t g);
uint64_t ext4_group_blocks(const struct volume *v, uint32_t g);
uint32_t ext4_sb_csum(const uint8_t *sb);
/* The superblock's free counts and so on into v->sb, with its checksum. */
void ext4_sb_update(struct volume *v);
/* Write v->sb straight to the disk (only when no transaction is running). */
int  ext4_sb_write_now(struct volume *v);
/* Keep the volume from being changed from now on. */
void ext4_fail(struct volume *v, const char *why);
/* Now, in the volume's seconds and nanoseconds. */
void ext4_now(struct volume *v, int64_t *seconds, uint32_t *nanoseconds);

/* ---------------------------------------------------- ext4_journal.c -- */
/* Open the volume's journal (mount): check it, and replay it if it holds
 * committed changes and the device can be written. 0: fine (or no
 * journal); else the volume can't be written (why_read_only says why),
 * and -EIO if it must not even be read. *replayed: blocks were written. */
int  ext4_journal_open(struct volume *v, bool *replayed);
/* Ready the journal for writing (the volume is mounted writable). */
int  ext4_journal_start(struct volume *v);
void ext4_journal_free(struct volume *v);
/* Metadata blocks, through the running transaction. */
int  ext4_meta_read(struct volume *v, uint64_t block, void *out);
int  ext4_meta_write(struct volume *v, uint64_t block, uint8_t **out);
int  ext4_meta_fresh(struct volume *v, uint64_t block, uint8_t **out);
void ext4_meta_freed(struct volume *v, uint64_t block);
/* Before a step of a change that may add up to `blocks` blocks to the
 * transaction: commit first if it would grow too big. A SAFE POINT:
 * pointers from ext4_meta_write are void after it. */
int  ext4_tx_room(struct volume *v, uint32_t blocks);
/* The most blocks one transaction may hold on this volume (its log must
 * take them, with their descriptors). */
uint32_t ext4_tx_max(const struct volume *v);

/* ------------------------------------------------------- ext4_grow.c -- */
/* Tests only: a smaller cap on each grow step's transaction (0: none). */
extern uint32_t ext4_grow_step_limit;
/* Write the running transaction to the journal, then in place. */
int  ext4_commit(struct volume *v);
/* Make the journal empty: everything committed is in place on the disk. */
int  ext4_checkpoint(struct volume *v);
/* Blocks are free once the transaction freeing them commits. */
int  ext4_tx_free_blocks(struct volume *v, uint64_t start, uint64_t count);
bool ext4_tx_has_changes(const struct volume *v);

/* ------------------------------------------------------ ext4_alloc.c -- */
int  ext4_alloc_blocks(struct volume *v, uint64_t goal, uint64_t want, uint64_t *start,
                       uint64_t *count);
/* Give `count` blocks back (metadata: no older copy in the journal may be
 * replayed over them). */
int  ext4_free_blocks(struct volume *v, uint64_t start, uint64_t count, bool metadata);
/* Called by the commit: the freed blocks go back into the bitmaps, and
 * every changed group descriptor is stored with its checksums. */
int  ext4_apply_frees(struct volume *v, const struct block_range *ranges, uint32_t count);
int  ext4_store_groups(struct volume *v);
int  ext4_alloc_inode(struct volume *v, uint32_t parent, bool dir, uint32_t *ino);
int  ext4_free_inode(struct volume *v, uint32_t ino, bool dir);
/* Store the node's raw inode (with its checksum) in the transaction.
 * Every store counts one more change in the inode's i_version (struct
 * vfs_stamp: every change of a file, its data included, ends with one, or
 * fails the volume). */
int  ext4_inode_store(struct volume *v, struct node *n);
/* The inode's change count (i_version: low 32 bits, and the high ones
 * where the inode has room). */
uint64_t ext4_inode_version(const struct volume *v, const uint8_t *raw);
uint64_t ext4_inode_blocks(const struct volume *v, const struct node *n);
void ext4_inode_set_blocks(struct volume *v, struct node *n, uint64_t sectors);
void ext4_inode_add_blocks(struct volume *v, struct node *n, int64_t fs_blocks);
void ext4_inode_set_size(struct volume *v, struct node *n, uint64_t size);
void ext4_inode_set_links(struct node *n, uint32_t links);
#define TOUCH_A 1
#define TOUCH_C 2
#define TOUCH_M 4
#define TOUCH_CR 8                      /* the creation time (new inodes) */
void ext4_inode_touch(struct volume *v, struct node *n, unsigned which);
void ext4_inode_set_times(struct volume *v, struct node *n, const struct file_times *in);
/* Can an inode time hold `seconds`? 32 bits signed and two epoch bits
 * (with the extra fields): 1901-12-13 to 2446-05-10; without them only
 * the 32 bits. */
static inline bool ext4_time_fits(bool extra, int64_t seconds)
{
    int64_t high = extra ? (1ll << 34) - (1ll << 31) - 1 : INT32_MAX;
    return seconds >= INT32_MIN && seconds <= high;
}
/* Extent trees. Map [lblk, lblk + count) to physical blocks from pblk on
 * (the range must be a hole). */
int  ext4_extent_insert(struct volume *v, struct node *n, uint32_t lblk, uint64_t pblk,
                        uint32_t count, bool uninit);
/* Make [lblk, lblk + count) of an uninitialised extent initialised. */
int  ext4_extent_mark_init(struct volume *v, struct node *n, uint32_t lblk, uint32_t count);
/* Free every block of the file from `from` on; stops at a safe point when
 * the transaction is full (*more: call again). */
int  ext4_extent_truncate(struct volume *v, struct node *n, uint64_t from, bool *more);
/* Orphans: inodes with no name left (deleted while open) or being cut
 * short, freed or finished at the next mount if a crash comes first. */
int  ext4_orphan_add(struct volume *v, struct node *n);
int  ext4_orphan_remove(struct volume *v, struct node *n);
int  ext4_orphans_cleanup(struct volume *v);
/* Free an inode with no names left: its blocks, then itself. */
int  ext4_evict(struct volume *v, struct node *n);
/* Cut the node's blocks to what `size` needs (crash-safe, in steps). */
int  ext4_cut_blocks(struct volume *v, struct node *n, uint64_t size);

/* ------------------------------------------------------ ext4_htree.c -- */
/* The hash of a name, as folder indexes use it (version: the root's hash
 * kind, unsigned ones included). */
uint32_t ext4_dx_hash(const struct volume *v, uint32_t version, const char *name, size_t length);
bool ext4_dx_csum_ok(const struct volume *v, const struct node *n, const uint8_t *b, uint32_t at);
/* May a lookup go through the folder's index? */
bool ext4_dx_usable(const struct volume *v, const struct node *dir);
/* Through the index: 0, -ENOENT, an error, or EXT4_BAD_INDEX. */
int  ext4_dx_lookup(struct volume *v, struct node *dir, const char *name, size_t length,
                    uint32_t *ino);
/* Can an indexed folder be changed through its index? 0, EXT4_BAD_INDEX
 * (drop it first), or an error. */
int  ext4_dx_check(struct volume *v, struct node *dir);
/* Would one more name fit (-ENOSPC: the index is as deep as it may be,
 * and the leaf is full)? Changes nothing. */
int  ext4_dx_room(struct volume *v, struct node *dir, const char *name, size_t length);
int  ext4_dx_find(struct volume *v, struct node *dir, const char *name, size_t length,
                  struct dir_place *out);
int  ext4_dx_add(struct volume *v, struct node *dir, const char *name, size_t length,
                 uint32_t ino, uint8_t type);
/* A folder of one full block becomes indexed (block 0 the root, its
 * entries in a new block 1). */
int  ext4_dx_make_index(struct volume *v, struct node *dir);
/* Check a folder's whole index: the problems found (ext4_check). */
uint32_t ext4_dx_verify(struct volume *v, struct node *dir);
/* Point an indexed folder's ".." elsewhere. */
int  ext4_dx_set_parent(struct volume *v, struct node *dir, uint32_t parent);

/* ------------------------------------------------------ ext4_write.c -- */
/* Folder blocks, for ext4_htree.c. */
uint32_t ext4_dir_end(const struct volume *v);
void ext4_dir_seal(struct volume *v, struct node *dir, uint8_t *b);
void ext4_dir_put_entry(struct volume *v, uint8_t *e, uint32_t ino, uint32_t length,
                        const char *name, size_t name_length, uint8_t type);
bool ext4_dir_entry_ok(const struct volume *v, const uint8_t *e, uint32_t at, uint32_t end);
/* Folder block `lblk` with entries, in the transaction, checked (*b NULL
 * for a hole). */
int  ext4_dir_leaf_write(struct volume *v, struct node *dir, uint64_t lblk, uint8_t **b);
/* One more (zeroed) block at the folder's end, in the transaction. */
int  ext4_dir_append(struct volume *v, struct node *dir, uint64_t *lblk, uint8_t **b);
int  ext4_w_open(struct filesystem *fs, const char *path, unsigned flags,
                 struct vfs_file *file);
long ext4_w_write(struct vfs_file *file, uint64_t offset, const void *buffer, size_t size);
int  ext4_w_truncate(struct vfs_file *file, uint64_t size);
int  ext4_w_mkdir(struct filesystem *fs, const char *path);
int  ext4_w_unlink(struct filesystem *fs, const char *path);
int  ext4_w_rmdir(struct filesystem *fs, const char *path);
int  ext4_w_rename(struct filesystem *fs, const char *from, const char *to);
int  ext4_w_chmod(struct filesystem *fs, const char *path, uint32_t mode);
int  ext4_w_chown(struct filesystem *fs, const char *path, uint32_t uid, uint32_t gid);
/* SYS_FILE_TIMES: `path`'s times, or `open`'s (an open file's node). */
int  ext4_w_set_times(struct filesystem *fs, const char *path, struct node *open,
                      const struct file_times *in);
int  ext4_w_symlink(struct filesystem *fs, const char *path, const char *target);
int  ext4_w_link(struct filesystem *fs, const char *existing, const char *path);

#endif
