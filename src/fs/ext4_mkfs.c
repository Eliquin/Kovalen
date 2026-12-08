/*
 * ext4_mkfs.c - making a new, empty ext4 volume ("format --ext4").
 *
 * A small mkfs: it makes the kind of volume this driver writes, the way
 * mke2fs 1.47 would with a few options turned off:
 *
 *   features   has_journal ext_attr dir_index | filetype extents 64bit |
 *              sparse_super large_file huge_file dir_nlink extra_isize
 *              metadata_csum
 *   blocks     1 KiB below 512 MiB (one group per 8 MiB), else 4 KiB
 *              (one group per 128 MiB), like mke2fs's "small" and default
 *   inodes     256 bytes each; one per 4 KiB (small) or 16 KiB of space
 *   journal    1024 to 16384 blocks, in one extent, all zeros
 *
 * Not made (each is optional, and e2fsck is happy without): flex_bg
 * (every group keeps its own bitmaps and inode table, as in ext3),
 * resize_inode (the volume can't be grown in place), orphan_file (the
 * classic orphan list is used). With dir_index a folder gets a hashed
 * index when it outgrows its first block (ext4_htree.c).
 *
 * THE LAYOUT. The volume is cut into GROUPS of 8 * block_size blocks.
 * Groups 0, 1 and the powers of 3, 5 and 7 ("sparse_super") start with a
 * copy of the superblock and the table of group descriptors. Then each
 * group has its block bitmap, inode bitmap and inode table; the rest is
 * for data. Group 0's data starts with the root folder, lost+found and
 * the journal. Only group 0's and the last group's bitmaps are written:
 * the others are flagged BLOCK_UNINIT / INODE_UNINIT ("never used; work
 * them out"), and their inode tables are left as they are - nothing in
 * them is an inode until it is used.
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
    v->incompat = INCOMPAT_FILETYPE | INCOMPAT_EXTENTS | INCOMPAT_64BIT;
    v->ro_compat = RO_COMPAT_SPARSE_SUPER | RO_COMPAT_LARGE_FILE | RO_COMPAT_HUGE_FILE |
                   RO_COMPAT_DIR_NLINK | RO_COMPAT_EXTRA_ISIZE | RO_COMPAT_METADATA_CSUM;
    v->compat = COMPAT_HAS_JOURNAL | COMPAT_EXT_ATTR | COMPAT_DIR_INDEX;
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
    uint64_t data_blocks = v->blocks_count - v->first_data_block;
    v->groups = (uint32_t)((data_blocks + v->blocks_per_group - 1) / v->blocks_per_group);
    v->gdt_blocks = (v->groups * v->desc_size + bs - 1) / bs;
    /* A last group too small for its own bookkeeping is left out. */
    uint64_t last = data_blocks - (uint64_t)(v->groups - 1) * v->blocks_per_group;
    if (v->groups > 1 && last < 2 + table + 1 + v->gdt_blocks + 64) {
        v->groups--;
        v->blocks_count = v->first_data_block + (uint64_t)v->groups * v->blocks_per_group;
        v->gdt_blocks = (v->groups * v->desc_size + bs - 1) / bs;
    }
    uint32_t journal = journal_blocks_for(v->blocks_count);
    uint64_t group0 = ext4_group_blocks(v, 0);
    if (v->blocks_count < 4096 || group0 < 1 + v->gdt_blocks + 2 + table + 2 + journal + 16) {
        kfree(v);
        return -ENOSPC;                 /* too small (ext4 wants 4 MiB at least) */
    }
    v->inodes_count = v->groups * ipg;
    v->group = kzalloc(v->groups * sizeof *v->group);
    uint8_t *sb = kzalloc(SUPERBLOCK_SIZE);
    uint8_t *gdt = kzalloc((size_t)v->gdt_blocks * bs);
    uint8_t *b = kzalloc(bs);
    const uint32_t chunk = 64;
    uint8_t *zeros = kzalloc((size_t)chunk * bs);
    int err = v->group && sb && gdt && b && zeros ? 0 : -ENOMEM;

    /* Where everything goes. */
    uint64_t free_total = 0;
    for (uint32_t g = 0; err == 0 && g < v->groups; g++) {
        struct group *grp = &v->group[g];
        uint64_t first = ext4_group_first(v, g), n = ext4_group_blocks(v, g);
        uint64_t at = first + (ext4_has_super(v, g) ? 1 + v->gdt_blocks : 0);
        grp->block_bitmap = at;
        grp->inode_bitmap = at + 1;
        grp->inode_table = at + 2;
        uint64_t used = at + 2 + table - first;
        if (g == 0)
            used += 2 + journal;        /* root, lost+found, the journal */
        if (used + 1 > n) {
            err = -ENOSPC;
            break;
        }
        grp->free_blocks = (uint32_t)(n - used);
        grp->free_inodes = g == 0 ? ipg - (FIRST_INO) : ipg;
        grp->used_dirs = g == 0 ? 2 : 0;
        grp->itable_unused = g == 0 ? ipg - FIRST_INO : ipg;
        if (g == 0)
            grp->flags = BG_INODE_ZEROED;
        else
            grp->flags = BG_INODE_UNINIT | (g + 1 < v->groups ? BG_BLOCK_UNINIT : 0);
        free_total += grp->free_blocks;
    }
    uint64_t data0 = v->group[0].inode_table + table;
    uint64_t root_block = data0, lpf_block = data0 + 1, journal_start = data0 + 2;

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

    /* The group descriptors. */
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

        /* Its block bitmap (written for group 0 and the last group). */
        uint64_t first = ext4_group_first(v, g), n = ext4_group_blocks(v, g);
        memset(b, 0, bs);
        set_bits(b, 0, grp->block_bitmap + 2 + table - first);
        if (g == 0)
            set_bits(b, data0 - first, 2 + journal);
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
    for (uint32_t g = 0; err == 0 && g < v->groups; g++) {
        if (!ext4_has_super(v, g))
            continue;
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

    /* Group 0's inode table: zeros, then the inodes we make. */
    if (err == 0)
        err = zero_blocks(v, v->group[0].inode_table, table, zeros, chunk);
    uint8_t *itable = err == 0 ? kzalloc(bs) : NULL;
    if (err == 0 && itable == NULL)
        err = -ENOMEM;
    /* The root (2), the journal (8), lost+found (11): with 1 KiB blocks
     * four inodes a block, so blocks 0, 1 and 2 of the table. */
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
    kfree(v->group);
    kfree(v);
    return err;
}
