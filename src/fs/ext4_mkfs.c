/*
 * ext4_mkfs.c - making a new, empty ext4 volume ("format --ext4").
 *
 * A small mkfs: it makes the kind of volume this driver writes, the way
 * mke2fs 1.47 would with a few options turned off:
 *
 *   features   has_journal ext_attr dir_index resize_inode | filetype
 *              extents 64bit flex_bg | sparse_super large_file huge_file
 *              dir_nlink extra_isize metadata_csum
 *   blocks     1 KiB below 512 MiB (one group per 8 MiB), else 4 KiB
 *              (one group per 128 MiB), like mke2fs's "small" and default
 *   inodes     256 bytes each; one per 4 KiB (small) or 16 KiB of space
 *   journal    1024 to 16384 blocks, in one extent, all zeros
 *
 * Not made (optional, and e2fsck is happy without): orphan_file (the
 * classic orphan list is used). With dir_index a folder gets a hashed
 * index when it outgrows its first block (ext4_htree.c).
 *
 * THE LAYOUT. The volume is cut into GROUPS of 8 * block_size blocks.
 * Groups 0, 1 and the powers of 3, 5 and 7 ("sparse_super") start with a
 * copy of the superblock, the table of group descriptors and the blocks
 * set aside for more descriptors when the volume grows (resize_inode,
 * see ext4_grow.c). With flex_bg the bitmaps and inode tables of up to
 * 16 groups sit together in the first of them, so the others are all
 * data. Group 0's data starts with the root folder, lost+found, the
 * journal and the resize inode's list. Only the bitmaps of group 0, of
 * the last group and of groups holding others' tables are written: the
 * others are flagged BLOCK_UNINIT / INODE_UNINIT ("never used; work them
 * out"), and their inode tables are left as they are - nothing in them
 * is an inode until it is used.
 */
#include <stdint.h>
#include <stdbool.h>
#include "fs/ext4.h"
#include "fs/ext4_internal.h"
#include "block/block.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/crc32.h"
#include "lib/random.h"
#include "lib/time.h"

#define FIRST_INO       11
#define LOST_FOUND_INO  11
#define INODE_SIZE      256

static uint32_t journal_blocks_for(uint64_t blocks)
{
    if (blocks < 32768)
        return 1024;
    if (blocks < 256 * 1024)
        return 4096;
    if (blocks < 512 * 1024)
        return 8192;
    return 16384;
}

static int write_blocks(struct volume *v, uint64_t block, uint64_t count, const void *data)
{
    return block_write(v->dev, block * v->sectors_per_block,
                       (size_t)(count * v->sectors_per_block), data);
}

/* Zeros over [block, block + count), a chunk at a time. */
static int zero_blocks(struct volume *v, uint64_t block, uint64_t count, uint8_t *zeros,
                       uint32_t chunk)
{
    int err = 0;
    while (err == 0 && count > 0) {
        uint32_t n = count < chunk ? (uint32_t)count : chunk;
        err = write_blocks(v, block, n, zeros);
        block += n;
        count -= n;
    }
    return err;
}

/* A new inode's common fields; its checksum is set by seal_inode. */
static void make_inode(struct volume *v, uint8_t *raw, uint16_t mode, uint16_t links,
                       uint64_t size, uint64_t blocks, int64_t now)
{
    memset(raw, 0, INODE_SIZE);
    put16(raw + I_MODE, mode);
    put32(raw + I_SIZE_LO, (uint32_t)size);
    put32(raw + I_SIZE_HIGH, (uint32_t)(size >> 32));
    put32(raw + I_ATIME, (uint32_t)now);
    put32(raw + I_CTIME, (uint32_t)now);
    put32(raw + I_MTIME, (uint32_t)now);
    put32(raw + I_CRTIME, (uint32_t)now);
    put16(raw + I_LINKS, links);
    uint64_t sectors = blocks * (v->block_size / 512);
    put32(raw + I_BLOCKS_LO, (uint32_t)sectors);
    put16(raw + I_BLOCKS_HIGH, (uint16_t)(sectors >> 32));
    put32(raw + I_FLAGS, FL_EXTENTS);
    put16(raw + I_EXTRA_ISIZE, EXTRA_ISIZE_NEW);
    /* An extent tree with one extent, in the inode. */
    uint8_t *h = raw + I_BLOCK;
    put16(h, EXTENT_MAGIC);
    put16(h + 2, blocks > 0 ? 1 : 0);
    put16(h + 4, 4);
}

static void inode_extent(uint8_t *raw, uint32_t count, uint64_t start)
{
    uint8_t *e = raw + I_BLOCK + 12;
    put32(e, 0);
    put16(e + 4, (uint16_t)count);
    put16(e + 6, (uint16_t)(start >> 32));
    put32(e + 8, (uint32_t)start);
}

static void seal_inode(struct volume *v, uint32_t ino, uint8_t *raw)
{
    uint32_t c = ext4_inode_csum(v, ino, raw);
    put16(raw + I_CHECKSUM_LO, (uint16_t)c);
    put16(raw + I_CHECKSUM_HI, (uint16_t)(c >> 16));
}

static void dir_entry(uint8_t *e, uint32_t ino, uint32_t length, const char *name, uint8_t type)
{
    put32(e, ino);
    put16(e + 4, (uint16_t)length);
    e[6] = (uint8_t)strlen(name);
    e[7] = type;
    memcpy(e + 8, name, strlen(name));
}

static void dir_tail(struct volume *v, uint8_t *b, uint32_t ino)
{
    uint8_t *t = b + v->block_size - DIRENT_TAIL_SIZE;
    put16(t + 4, DIRENT_TAIL_SIZE);
    t[7] = DIRENT_TAIL_TYPE;
    uint32_t seed = ext4_inode_seed(v, ino, 0);
    put32(t + 8, crc32c_raw(seed, b, v->block_size - DIRENT_TAIL_SIZE));
}

static void set_bits(uint8_t *b, uint64_t from, uint64_t count)
{
    for (uint64_t i = from; i < from + count; i++)
        b[i / 8] |= (uint8_t)(1u << (i % 8));
}
/* Blocks of group descriptors to set aside for growing the volume, as
 * mke2fs does: room for 1024 times the size, or 2^32 blocks, whichever is
 * less (the resize inode can only name 32-bit blocks), at most a block of
 * block numbers' worth. */
static uint32_t reserved_gdt_for(const struct volume *v)
{
    uint64_t max = 0xFFFFFFFFull;
    if (v->blocks_count < max / 1024)
        max = v->blocks_count * 1024;
    uint64_t groups = (max - v->first_data_block + v->blocks_per_group - 1) / v->blocks_per_group;
    uint32_t per_block = v->block_size / v->desc_size;
    uint64_t want = (groups + per_block - 1) / per_block;
    uint64_t rsv = want > v->gdt_blocks ? want - v->gdt_blocks : 0;
    if (rsv > v->block_size / 4)
        rsv = v->block_size / 4;
    return (uint32_t)rsv;
}

/* The blocks the superblock copy, descriptors and reserved descriptors
 * take at the start of group g. */
static uint64_t super_area(const struct volume *v, uint32_t g)
{
    return ext4_has_super(v, g) ? 1 + (uint64_t)v->gdt_blocks + v->reserved_gdt : 0;
}

static uint32_t group_of(const struct volume *v, uint64_t block)
{
    return (uint32_t)((block - v->first_data_block) / v->blocks_per_group);
}

int ext4_format(struct block_device *dev, const char *label)
{
    if (dev->read_only)
        return -EROFS;
    struct volume *v = kzalloc(sizeof *v);
    if (v == NULL)
        return -ENOMEM;
    v->dev = dev;
    uint64_t bytes = dev->sectors * 512;
    v->block_size = bytes < (512ull << 20) ? 1024 : 4096;
    uint32_t bs = v->block_size, ratio = bs == 1024 ? 4096 : 16384;
    v->sectors_per_block = bs / 512;
    v->first_data_block = bs == 1024 ? 1 : 0;
    v->blocks_per_group = 8 * bs;
    v->inode_size = INODE_SIZE;
    v->desc_size = 64;
    v->incompat = INCOMPAT_FILETYPE | INCOMPAT_EXTENTS | INCOMPAT_64BIT | INCOMPAT_FLEX_BG;
    v->ro_compat = RO_COMPAT_SPARSE_SUPER | RO_COMPAT_LARGE_FILE | RO_COMPAT_HUGE_FILE |
                   RO_COMPAT_DIR_NLINK | RO_COMPAT_EXTRA_ISIZE | RO_COMPAT_METADATA_CSUM;
    v->compat = COMPAT_HAS_JOURNAL | COMPAT_EXT_ATTR | COMPAT_DIR_INDEX | COMPAT_RESIZE_INODE;
    v->csum = true;
    v->cluster_size = bs;
    v->first_ino = FIRST_INO;
    random_bytes(v->uuid, 16);
    v->uuid[6] = (uint8_t)((v->uuid[6] & 0x0F) | 0x40);    /* a version 4 UUID */
    v->uuid[8] = (uint8_t)((v->uuid[8] & 0x3F) | 0x80);
    v->csum_seed = crc32c_raw(~0u, v->uuid, 16);

    /* Inodes per group: whole blocks of the table, at most a bitmap's. */
    uint32_t per_block = bs / INODE_SIZE;
    uint32_t ipg = (uint32_t)((uint64_t)v->blocks_per_group * bs / ratio);
    ipg = (ipg + per_block - 1) / per_block * per_block;
    if (ipg > 8 * bs)
        ipg = 8 * bs;
    v->inodes_per_group = ipg;
    uint32_t table = ipg / per_block;

    v->blocks_count = bytes / bs;
    if (v->blocks_count > (1ull << 32) * 8)
        v->blocks_count = (1ull << 32) * 8;     /* inodes count in 32 bits too */
    if (v->blocks_count >= (1ull << 32))
        v->compat &= ~(uint32_t)COMPAT_RESIZE_INODE;    /* it names 32-bit blocks only */
    uint64_t data_blocks = v->blocks_count - v->first_data_block;
    v->groups = (uint32_t)((data_blocks + v->blocks_per_group - 1) / v->blocks_per_group);
    v->gdt_blocks = (v->groups * v->desc_size + bs - 1) / bs;
    if (v->compat & COMPAT_RESIZE_INODE)
        v->reserved_gdt = reserved_gdt_for(v);
    /* A last group too small for its own bookkeeping is left out. */
    uint64_t last = data_blocks - (uint64_t)(v->groups - 1) * v->blocks_per_group;
    if (v->groups > 1 && last < 2 + table + 1 + v->gdt_blocks + v->reserved_gdt + 64) {
        v->groups--;
        v->blocks_count = v->first_data_block + (uint64_t)v->groups * v->blocks_per_group;
        v->gdt_blocks = (v->groups * v->desc_size + bs - 1) / bs;
    }
    uint32_t journal = journal_blocks_for(v->blocks_count);
    /* The journal lies in group 0, which with 1 KiB blocks has only 8192
     * blocks: 4 MiB of journal at most there (mke2fs would give volumes
     * of 256 to 512 MiB 8 MiB, spilling into group 1). */
    if (bs == 1024 && journal > 4096)
        journal = 4096;
    uint64_t group0 = ext4_group_blocks(v, 0);
    bool resize = (v->compat & COMPAT_RESIZE_INODE) != 0;
    uint64_t extras = 2 + journal + (resize ? 1 : 0);  /* root, lost+found, journal, list */
    if (v->blocks_count < 4096 || group0 < super_area(v, 0) + 2 + table + extras + 16) {
        kfree(v);
        return -ENOSPC;                 /* too small (ext4 wants 4 MiB at least) */
    }
    v->inodes_count = v->groups * ipg;
    /* FLEX_BG: the bitmaps and inode tables of up to 16 groups together in
     * the first of them - fewer if they wouldn't fit there (with group 0's
     * folders and journal). */
    uint32_t flex = 16;
    while (flex > 1 && super_area(v, 0) + (uint64_t)(flex < v->groups ? flex : v->groups) *
                                              (2 + table) + extras + 16 > group0)
        flex /= 2;
    uint32_t log_flex = 0;
    while ((1u << log_flex) < flex)
        log_flex++;

    v->group = kzalloc(v->groups * sizeof *v->group);
    uint64_t *used = kzalloc(v->groups * sizeof *used);
    bool *foreign = kzalloc(v->groups * sizeof *foreign);
    uint8_t *sb = kzalloc(SUPERBLOCK_SIZE);
    uint8_t *gdt = kzalloc((size_t)v->gdt_blocks * bs);
    uint8_t *b = kzalloc(bs);
    const uint32_t chunk = 64;
    uint8_t *zeros = kzalloc((size_t)chunk * bs);
    int err = v->group && used && foreign && sb && gdt && b && zeros ? 0 : -ENOMEM;

    /* Where everything goes: each flex group's bitmaps and tables in its
     * first group, after the superblock area; in each group itself where
     * that first group is too small (the volume's last). */
    uint64_t data0 = 0;
    for (uint32_t f = 0; err == 0 && f < v->groups; f += flex) {
        uint32_t n = v->groups - f < flex ? v->groups - f : flex;
        uint64_t at = ext4_group_first(v, f) + super_area(v, f);
        uint64_t need = (uint64_t)n * (2 + table) + (f == 0 ? extras : 0) + 1;
        bool together = at + need <= ext4_group_first(v, f) + ext4_group_blocks(v, f);
        for (uint32_t i = 0; i < n; i++) {
            struct group *grp = &v->group[f + i];
            if (together) {
                grp->block_bitmap = at + i;
                grp->inode_bitmap = at + n + i;
                grp->inode_table = at + 2 * n + (uint64_t)i * table;
            } else {
                uint64_t own = ext4_group_first(v, f + i) + super_area(v, f + i);
                grp->block_bitmap = own;
                grp->inode_bitmap = own + 1;
                grp->inode_table = own + 2;
                if (own + 2 + table + 1 > ext4_group_first(v, f + i) + ext4_group_blocks(v, f + i))
                    err = -ENOSPC;
            }
        }
        if (f == 0)
            data0 = together ? at + (uint64_t)n * (2 + table) : v->group[0].inode_table + table;
    }
    uint64_t root_block = data0, lpf_block = data0 + 1, journal_start = data0 + 2;
    uint64_t dind_block = journal_start + journal;
    if (err == 0 && dind_block + 1 > ext4_group_first(v, 0) + group0)
        err = -ENOSPC;

    /* What each group's blocks are used for. */
    for (uint32_t g = 0; err == 0 && g < v->groups; g++) {
        const struct group *grp = &v->group[g];
        used[g] += super_area(v, g);
        uint32_t gb = group_of(v, grp->block_bitmap), gi = group_of(v, grp->inode_bitmap);
        uint32_t gt = group_of(v, grp->inode_table);
        used[gb]++;
        used[gi]++;
        used[gt] += table;
        foreign[gb] |= gb != g;
        foreign[gi] |= gi != g;
        foreign[gt] |= gt != g;
    }
    if (err == 0)
        used[0] += extras;
    uint64_t free_total = 0;
    for (uint32_t g = 0; err == 0 && g < v->groups; g++) {
        struct group *grp = &v->group[g];
        uint64_t n = ext4_group_blocks(v, g);
        if (used[g] + 1 > n) {
            err = -ENOSPC;
            break;
        }
        grp->free_blocks = (uint32_t)(n - used[g]);
        grp->free_inodes = g == 0 ? ipg - (FIRST_INO) : ipg;
        grp->used_dirs = g == 0 ? 2 : 0;
        grp->itable_unused = g == 0 ? ipg - FIRST_INO : ipg;
        /* A group holding other groups' bitmaps or tables has its block
         * bitmap written: "work it out" would see only its own. */
        if (g == 0)
            grp->flags = BG_INODE_ZEROED;
        else
            grp->flags = BG_INODE_UNINIT |
                         (g + 1 < v->groups && !foreign[g] ? BG_BLOCK_UNINIT : 0);
        free_total += grp->free_blocks;
    }

    int64_t now = 0;
    if (!time_now(&now))
        now = 0;
    /* The superblock. */
    if (err == 0) {
        put32(sb + SB_INODES_COUNT, v->inodes_count);
        put32(sb + SB_BLOCKS_LO, (uint32_t)v->blocks_count);
        put32(sb + SB_BLOCKS_HI, (uint32_t)(v->blocks_count >> 32));
        uint64_t reserved = v->blocks_count / 20;
        put32(sb + SB_R_BLOCKS_LO, (uint32_t)reserved);
        put32(sb + SB_R_BLOCKS_HI, (uint32_t)(reserved >> 32));
        put32(sb + SB_FREE_BLOCKS_LO, (uint32_t)free_total);
        put32(sb + SB_FREE_BLOCKS_HI, (uint32_t)(free_total >> 32));
        put32(sb + SB_FREE_INODES, v->inodes_count - FIRST_INO);
        put32(sb + SB_FIRST_DATA_BLOCK, (uint32_t)v->first_data_block);
        put32(sb + SB_LOG_BLOCK_SIZE, bs == 1024 ? 0 : 2);
        put32(sb + SB_LOG_CLUSTER_SIZE, bs == 1024 ? 0 : 2);
        put32(sb + SB_BLOCKS_PER_GROUP, v->blocks_per_group);
        put32(sb + SB_CLUSTERS_PER_GROUP, v->blocks_per_group);
        put32(sb + SB_INODES_PER_GROUP, ipg);
        put32(sb + SB_WTIME, (uint32_t)now);
        put16(sb + SB_MNT_COUNT, 0);
        put16(sb + 0x36, 0xFFFF);       /* the maximum mount count: never checked */
        put16(sb + SB_MAGIC, MAGIC);
        put16(sb + SB_STATE, STATE_VALID);
        put16(sb + SB_ERRORS, 1);       /* on errors: carry on */
        put32(sb + SB_LASTCHECK, (uint32_t)now);
        put32(sb + SB_REV_LEVEL, 1);
        put32(sb + SB_FIRST_INO, FIRST_INO);
        put16(sb + SB_INODE_SIZE, INODE_SIZE);
        put32(sb + SB_COMPAT, v->compat);
        put32(sb + SB_INCOMPAT, v->incompat);
        put32(sb + SB_RO_COMPAT, v->ro_compat);
        memcpy(sb + SB_UUID, v->uuid, 16);
        if (label != NULL)
            memcpy(sb + SB_VOLUME_NAME, label, strlen(label) < 16 ? strlen(label) : 16);
        put16(sb + SB_RESERVED_GDT, (uint16_t)v->reserved_gdt);
        put32(sb + SB_JOURNAL_INUM, JOURNAL_INODE);
        random_bytes(sb + SB_HASH_SEED, 16);
        sb[SB_DEF_HASH_VERSION] = 1;    /* half MD4, as mke2fs */
        sb[SB_JNL_BACKUP_TYPE] = 1;     /* s_jnl_blocks holds the journal's map */
        put16(sb + SB_DESC_SIZE, (uint16_t)v->desc_size);
        put32(sb + SB_DEFAULT_MOUNT_OPTS, 0x000C);  /* user_xattr, acl */
        put32(sb + SB_MKFS_TIME, (uint32_t)now);
        put16(sb + SB_MIN_EXTRA_ISIZE, EXTRA_ISIZE_NEW);
        put16(sb + SB_WANT_EXTRA_ISIZE, EXTRA_ISIZE_NEW);
        put32(sb + SB_FLAGS, 0x0001);   /* signed directory hash (x86) */
        sb[SB_LOG_GROUPS_PER_FLEX] = (uint8_t)log_flex;
        sb[SB_CHECKSUM_TYPE] = 1;       /* CRC-32C */
        sb[SB_WTIME_HI] = (uint8_t)(now >> 32);
        sb[SB_MKFS_TIME_HI] = (uint8_t)(now >> 32);
        sb[SB_LASTCHECK_HI] = (uint8_t)(now >> 32);
    }

    /* The journal inode's map, backed up in the superblock. */
    uint8_t *raw = kzalloc(INODE_SIZE);
    if (raw == NULL && err == 0)
        err = -ENOMEM;
    if (err == 0) {
        make_inode(v, raw, S_IFREG | 0600, 1, (uint64_t)journal * bs, journal, now);
        inode_extent(raw, journal, journal_start);
        memcpy(sb + SB_JNL_BLOCKS, raw + I_BLOCK, I_BLOCK_SIZE);
        put32(sb + SB_JNL_BLOCKS + 60, get32(raw + I_SIZE_HIGH));
        put32(sb + SB_JNL_BLOCKS + 64, get32(raw + I_SIZE_LO));
    }

    /* The group descriptors, and the bitmaps that are written. */
    for (uint32_t g = 0; err == 0 && g < v->groups; g++) {
        struct group *grp = &v->group[g];
        uint8_t *d = gdt + (size_t)g * v->desc_size;
        put32(d + GD_BLOCK_BITMAP_LO, (uint32_t)grp->block_bitmap);
        put32(d + GD_BLOCK_BITMAP_HI, (uint32_t)(grp->block_bitmap >> 32));
        put32(d + GD_INODE_BITMAP_LO, (uint32_t)grp->inode_bitmap);
        put32(d + GD_INODE_BITMAP_HI, (uint32_t)(grp->inode_bitmap >> 32));
        put32(d + GD_INODE_TABLE_LO, (uint32_t)grp->inode_table);
        put32(d + GD_INODE_TABLE_HI, (uint32_t)(grp->inode_table >> 32));
        put16(d + GD_FREE_BLOCKS_LO, (uint16_t)grp->free_blocks);
        put16(d + GD_FREE_BLOCKS_HI, (uint16_t)(grp->free_blocks >> 16));
        put16(d + GD_FREE_INODES_LO, (uint16_t)grp->free_inodes);
        put16(d + GD_FREE_INODES_HI, (uint16_t)(grp->free_inodes >> 16));
        put16(d + GD_USED_DIRS_LO, (uint16_t)grp->used_dirs);
        put16(d + GD_FLAGS, grp->flags);
        put16(d + GD_ITABLE_UNUSED_LO, (uint16_t)grp->itable_unused);
        put16(d + GD_ITABLE_UNUSED_HI, (uint16_t)(grp->itable_unused >> 16));

        /* Its block bitmap: its superblock area, every group's bitmaps and
         * table that lie in it, group 0's folders and journal. */
        uint64_t first = ext4_group_first(v, g), n = ext4_group_blocks(v, g);
        memset(b, 0, bs);
        set_bits(b, 0, super_area(v, g));
        for (uint32_t h = 0; h < v->groups; h++) {
            const struct group *o = &v->group[h];
            if (group_of(v, o->block_bitmap) == g)
                set_bits(b, o->block_bitmap - first, 1);
            if (group_of(v, o->inode_bitmap) == g)
                set_bits(b, o->inode_bitmap - first, 1);
            if (group_of(v, o->inode_table) == g)
                set_bits(b, o->inode_table - first, table);
        }
        if (g == 0)
            set_bits(b, data0 - first, extras);
        set_bits(b, n, 8ull * bs - n);
        uint32_t c = crc32c_raw(v->csum_seed, b, v->blocks_per_group / 8);
        put16(d + GD_BLOCK_CSUM_LO, (uint16_t)c);
        put16(d + GD_BLOCK_CSUM_HI, (uint16_t)(c >> 16));
        if (!(grp->flags & BG_BLOCK_UNINIT))
            err = write_blocks(v, grp->block_bitmap, 1, b);
        /* Its inode bitmap. */
        memset(b, 0, bs);
        if (g == 0)
            set_bits(b, 0, FIRST_INO);
        set_bits(b, ipg, 8ull * bs - ipg);
        c = crc32c_raw(v->csum_seed, b, ipg / 8);
        put16(d + GD_INODE_CSUM_LO, (uint16_t)c);
        put16(d + GD_INODE_CSUM_HI, (uint16_t)(c >> 16));
        if (err == 0 && !(grp->flags & BG_INODE_UNINIT))
            err = write_blocks(v, grp->inode_bitmap, 1, b);
        put16(d + GD_CHECKSUM, ext4_descriptor_csum(v, g, d));
    }

    /* The superblock and descriptors, in group 0 and every backup group. */
    uint32_t backups = 0;
    for (uint32_t g = 0; err == 0 && g < v->groups; g++) {
        if (!ext4_has_super(v, g))
            continue;
        if (g > 0)
            backups++;
        uint64_t first = ext4_group_first(v, g);
        memset(b, 0, bs);
        put16(sb + SB_BLOCK_GROUP_NR, (uint16_t)g);
        put32(sb + SB_CHECKSUM, ext4_sb_csum(sb));
        if (g == 0) {
            /* 4 KiB blocks: the superblock is at byte 1024 of block 0;
             * 1 KiB blocks: it is block 1 (block 0 is the boot block). */
            if (bs == 1024) {
                err = write_blocks(v, 0, 1, b);
                memcpy(b, sb, SUPERBLOCK_SIZE);
            } else {
                memcpy(b + SUPERBLOCK_OFFSET, sb, SUPERBLOCK_SIZE);
            }
        } else {
            memcpy(b, sb, SUPERBLOCK_SIZE);
        }
        if (err == 0)
            err = write_blocks(v, first, 1, b);
        if (err == 0)
            err = write_blocks(v, first + 1, v->gdt_blocks, gdt);
    }
    put16(sb + SB_BLOCK_GROUP_NR, 0);

    /*
     * THE RESIZE INODE (7) keeps the reserved descriptor blocks, so that
     * nothing else takes them, in Linux's odd way: a block-mapped file
     * whose "double indirect" block lists group 0's reserved blocks, each
     * of which lists its copies in the backup groups. Growing the volume
     * (ext4_grow.c) turns them into descriptor blocks one by one.
     */
    uint8_t *resize_raw = NULL;
    if (err == 0 && resize) {
        resize_raw = kzalloc(INODE_SIZE);
        if (resize_raw == NULL)
            err = -ENOMEM;
    }
    if (err == 0 && resize) {
        uint32_t apb = bs / 4;
        uint8_t *dind = kzalloc(bs);
        err = dind == NULL ? -ENOMEM : 0;
        for (uint32_t r = 0; err == 0 && r < v->reserved_gdt; r++) {
            uint64_t primary = v->first_data_block + 1 + v->gdt_blocks + r;
            put32(dind + 4 * ((v->gdt_blocks + r) % apb), (uint32_t)primary);
            memset(b, 0, bs);
            uint32_t k = 0;
            for (uint32_t g = 1; g < v->groups && k < apb; g++)
                if (ext4_has_super(v, g))
                    put32(b + 4 * k++, (uint32_t)(primary + (uint64_t)g * v->blocks_per_group));
            err = write_blocks(v, primary, 1, b);
        }
        if (err == 0)
            err = write_blocks(v, dind_block, 1, dind);
        kfree(dind);
        uint64_t blocks = 1 + (uint64_t)v->reserved_gdt * (1 + backups);
        uint64_t size = ((uint64_t)apb * apb + apb + 12) * bs;
        make_inode(v, resize_raw, S_IFREG | 0600, 1, size, blocks, now);
        put32(resize_raw + I_FLAGS, 0);
        memset(resize_raw + I_BLOCK, 0, I_BLOCK_SIZE);
        put32(resize_raw + I_BLOCK + 4 * 13, (uint32_t)dind_block);
    }

    /* Group 0's inode table: zeros, then the inodes we make. */
    if (err == 0)
        err = zero_blocks(v, v->group[0].inode_table, table, zeros, chunk);
    uint8_t *itable = err == 0 ? kzalloc(bs) : NULL;
    if (err == 0 && itable == NULL)
        err = -ENOMEM;
    /* The root (2), the resize inode (7), the journal (8), lost+found
     * (11): with 1 KiB blocks four inodes a block, so blocks 0, 1 and 2
     * of the table. */
    for (uint32_t ino = 1; err == 0 && ino <= FIRST_INO; ino++) {
        uint32_t index = ino - 1;
        uint64_t block = v->group[0].inode_table + index / per_block;
        uint8_t *slot = itable + (index % per_block) * INODE_SIZE;
        if (index % per_block == 0)
            memset(itable, 0, bs);
        if (ino == ROOT_INODE) {
            make_inode(v, slot, S_IFDIR | 0755, 3, bs, 1, now);
            inode_extent(slot, 1, root_block);
        } else if (ino == JOURNAL_INODE) {
            memcpy(slot, raw, INODE_SIZE);
        } else if (ino == RESIZE_INODE && resize_raw != NULL) {
            memcpy(slot, resize_raw, INODE_SIZE);
        } else if (ino == LOST_FOUND_INO) {
            make_inode(v, slot, S_IFDIR | 0700, 2, bs, 1, now);
            inode_extent(slot, 1, lpf_block);
        } else {
            /* The other reserved inodes stay empty, but (as Linux's mkfs
             * does) each gets the extra-size field and a checksum, so
             * that reading one doesn't look like damage. */
            put16(slot + I_EXTRA_ISIZE, EXTRA_ISIZE_NEW);
        }
        seal_inode(v, ino, slot);
        if (index % per_block == per_block - 1 || ino == FIRST_INO)
            err = write_blocks(v, block, 1, itable);
    }
    kfree(itable);
    kfree(resize_raw);

    /* The two folders. */
    if (err == 0) {
        uint32_t end = bs - DIRENT_TAIL_SIZE;
        memset(b, 0, bs);
        dir_entry(b, ROOT_INODE, 12, ".", FT_DIR);
        dir_entry(b + 12, ROOT_INODE, 12, "..", FT_DIR);
        dir_entry(b + 24, LOST_FOUND_INO, end - 24, "lost+found", FT_DIR);
        dir_tail(v, b, ROOT_INODE);
        err = write_blocks(v, root_block, 1, b);
        if (err == 0) {
            memset(b, 0, bs);
            dir_entry(b, LOST_FOUND_INO, 12, ".", FT_DIR);
            dir_entry(b + 12, ROOT_INODE, end - 12, "..", FT_DIR);
            dir_tail(v, b, LOST_FOUND_INO);
            err = write_blocks(v, lpf_block, 1, b);
        }
    }

    /* The journal: zeros, then its superblock (version 2, empty). */
    if (err == 0)
        err = zero_blocks(v, journal_start, journal, zeros, chunk);
    if (err == 0) {
        memset(b, 0, bs);
        put_be32(b, 0xC03B3998u);
        put_be32(b + 4, 4);             /* a version 2 journal superblock */
        put_be32(b + 0xC, bs);
        put_be32(b + 0x10, journal);
        put_be32(b + 0x14, 1);          /* the log starts after it */
        put_be32(b + 0x18, 1);          /* the first transaction's number */
        put_be32(b + 0x1C, 0);          /* empty */
        memcpy(b + 0x30, v->uuid, 16);
        put_be32(b + 0x40, 1);          /* one file system uses it */
        err = write_blocks(v, journal_start, 1, b);
    }
    if (err == 0)
        err = block_sync(dev);

    kfree(raw);
    kfree(zeros);
    kfree(b);
    kfree(gdt);
    kfree(sb);
    kfree(used);
    kfree(foreign);
    kfree(v->group);
    kfree(v);
    return err;
}
