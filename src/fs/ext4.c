/*
 * ext4.c - Linux ext4 volumes (and ext2, ext3): mounting them, and
 * reading. See ext4.h; writing is in ext4_write.c, ext4_alloc.c and
 * ext4_journal.c (ext4_internal.h says which file does what).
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
 * GROUP DESCRIPTORS, one per group: where the group's INODE TABLE is, and
 * its two BITMAPS - one bit per block and one per inode: in use or free.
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
 * name exactly once - which is how a folder is listed. Looking a name up
 * goes through the index (ext4_htree.c): a few blocks instead of all.
 *
 * METADATA_CSUM: the superblock, group descriptors, bitmaps, inodes,
 * extent blocks and folder blocks each carry a CRC-32C (seeded with the
 * volume's UUID, the inode's number and generation). A wrong one makes
 * that one object fail with -EIO (and a kernel log line); the rest of the
 * volume reads on.
 *
 * THE JOURNAL (ext4_journal.c): a change to the volume's bookkeeping -
 * a new file is a bitmap bit, an inode, a folder entry, counts in the
 * group descriptor and the superblock - touches several blocks, and a
 * power cut between two of them would leave the volume inconsistent. So
 * every change is written first, whole, to the journal (a reserved file),
 * and only then in place. After a crash the journal is REPLAYED at the
 * next mount: what was committed there is written in place again.
 *
 * WHAT WE REFUSE (the volume is not mounted; the kernel log says why):
 * features we don't know that change how data is laid out (INCOMPAT),
 * encryption, compression, a block size over 64 KiB, and a damaged
 * superblock or root folder.
 *
 * WHAT WE READ BUT DON'T WRITE (mounted read-only, the reason in the
 * kernel log and in why_read_only): ext2 and ext3 (no extents or no
 * journal), volumes Linux found errors on, a journal we can't replay or
 * write, and features a writer must understand that we don't (quotas,
 * bigalloc, meta_bg, MMP, casefolding, ...). Devices that may not be
 * written (USB disks without usbdisk=rw, the NVMe SSD) are read-only
 * whatever they hold.
 *
 * WHAT WE SHOW: owners, groups and Unix modes exactly as stored (Linux's
 * user and group numbers - Kovalen's accounts may number differently, and
 * that is expected), except that Kovalen has no set-user-ID or
 * set-group-ID, so those two bits are left out. Symbolic links are links
 * (FILE_TYPE_LINK; the VFS follows them, never this driver). Device files,
 * FIFOs and sockets are listed as files, but opening one is -EACCES:
 * there is nothing behind them here.
 *
 * ONE NODE PER INODE: every open of a file, and every lookup on the way to
 * one, uses the same in-memory node (struct node), counted by refs. So a
 * size or an extent changed through one open is what every other sees,
 * and two names of one file (hard links) are one node.
 *
 * Everything on the disk is untrusted (a USB stick can say anything):
 * every number is checked against the volume before use, every loop is
 * bounded, the tree walks have depth limits, and nothing recurses.
 */
#include <stdint.h>
#include <stdbool.h>
#include "fs/ext4.h"
#include "fs/ext4_internal.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "abi/file.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/crc32.h"
#include "lib/klog.h"
#include "lib/time.h"
#include "drivers/timer.h"

/* What this driver reads. MMP (protection against two computers mounting
 * one shared disk) only matters to a writer; EA_INODE (big extended
 * attributes in inodes of their own) only to one who reads attributes;
 * casefold folders are read with their names as stored (see lookup). */
#define INCOMPAT_KNOWN (INCOMPAT_FILETYPE | INCOMPAT_RECOVER | INCOMPAT_META_BG |            \
                        INCOMPAT_EXTENTS | INCOMPAT_64BIT | INCOMPAT_MMP | INCOMPAT_FLEX_BG | \
                        INCOMPAT_EA_INODE | INCOMPAT_CSUM_SEED | INCOMPAT_LARGEDIR |         \
                        INCOMPAT_INLINE_DATA | INCOMPAT_CASEFOLD)

/* What this driver WRITES: a volume using anything else stays read-only.
 * (ext4_write.c and ext4_alloc.c say how each is handled.) */
#define COMPAT_WRITE   (COMPAT_DIR_PREALLOC | COMPAT_HAS_JOURNAL | COMPAT_EXT_ATTR |       \
                        COMPAT_RESIZE_INODE | COMPAT_DIR_INDEX | COMPAT_SPARSE_SUPER2 |     \
                        COMPAT_STABLE_INODES | COMPAT_ORPHAN_FILE)
#define INCOMPAT_WRITE (INCOMPAT_FILETYPE | INCOMPAT_RECOVER | INCOMPAT_EXTENTS |          \
                        INCOMPAT_64BIT | INCOMPAT_FLEX_BG | INCOMPAT_CSUM_SEED |           \
                        INCOMPAT_LARGEDIR | INCOMPAT_INLINE_DATA)
#define RO_COMPAT_WRITE (RO_COMPAT_SPARSE_SUPER | RO_COMPAT_LARGE_FILE | RO_COMPAT_HUGE_FILE | \
                         RO_COMPAT_GDT_CSUM | RO_COMPAT_DIR_NLINK | RO_COMPAT_EXTRA_ISIZE |   \
                         RO_COMPAT_METADATA_CSUM)

/* ------------------------------------------------------------ blocks -- */

/* Data blocks, straight from the device (through the block cache). The
 * volume's bookkeeping goes through ext4_meta_read instead, which sees
 * the running transaction's changes. */
int ext4_read_blocks(struct volume *v, uint64_t block, uint64_t count, void *buffer)
{
    if (block >= v->blocks_count || count > v->blocks_count - block)
        return -EIO;
    return block_read(v->dev, block * v->sectors_per_block,
                      (size_t)(count * v->sectors_per_block), buffer);
}

/* A file's contents (ext4_node_read only): as ext4_read_blocks, or from
 * the disk itself for a FILE_FROM_MEDIA read (K4, block_read_file_data).
 * Never for the volume's bookkeeping. */
static int ext4_read_data_blocks(struct volume *v, uint64_t block, uint64_t count, void *buffer)
{
    if (block >= v->blocks_count || count > v->blocks_count - block)
        return -EIO;
    return block_read_file_data(v->dev, block * v->sectors_per_block,
                                (size_t)(count * v->sectors_per_block), buffer);
}

/* A physical block number taken from the disk: inside the volume, and not
 * the boot block or superblock. */
bool ext4_block_ok(const struct volume *v, uint64_t block, uint64_t count)
{
    return block > v->first_data_block && block < v->blocks_count &&
           count <= v->blocks_count - block;
}

/* CRC-16 (polynomial 0xA001 reflected): the group descriptor checksum of
 * volumes from before metadata_csum ("uninit_bg"). */
uint16_t ext4_crc16(uint16_t crc, const void *data, size_t length)
{
    const uint8_t *p = data;
    while (length--) {
        crc ^= *p++;
        for (int bit = 0; bit < 8; bit++)
            crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0xA001) : (uint16_t)(crc >> 1);
    }
    return crc;
}

/* The superblock's CRC-32C: everything before the checksum field. */
uint32_t ext4_sb_csum(const uint8_t *sb)
{
    return crc32c_raw(~0u, sb, SB_CHECKSUM);
}

/* The first block of group g, and how many it has (the last one is
 * usually shorter). */
uint64_t ext4_group_first(const struct volume *v, uint32_t g)
{
    return v->first_data_block + (uint64_t)g * v->blocks_per_group;
}

uint64_t ext4_group_blocks(const struct volume *v, uint32_t g)
{
    uint64_t first = ext4_group_first(v, g);
    uint64_t left = v->blocks_count - first;
    return left < v->blocks_per_group ? left : v->blocks_per_group;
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
bool ext4_inode_fits(const struct volume *v, const uint8_t *raw, uint32_t offset, uint32_t size)
{
    return v->inode_size > GOOD_OLD_INODE_SIZE &&
           GOOD_OLD_INODE_SIZE + (uint32_t)get16(raw + I_EXTRA_ISIZE) >= offset + size;
}

uint32_t ext4_inode_seed(const struct volume *v, uint32_t ino, uint32_t generation)
{
    uint32_t c = crc32c_raw(v->csum_seed, &ino, 4);
    return crc32c_raw(c, &generation, 4);
}

/* The inode's CRC-32C: over the whole inode, its checksum fields as zeros.
 * The high half is kept only where the inode is big enough. */
uint32_t ext4_inode_csum(const struct volume *v, uint32_t ino, const uint8_t *raw)
{
    static const uint8_t zeros[2];
    uint32_t c = ext4_inode_seed(v, ino, get32(raw + I_GENERATION));
    c = crc32c_raw(c, raw, I_CHECKSUM_LO);
    c = crc32c_raw(c, zeros, 2);
    c = crc32c_raw(c, raw + I_CHECKSUM_LO + 2, GOOD_OLD_INODE_SIZE - I_CHECKSUM_LO - 2);
    bool high = ext4_inode_fits(v, raw, I_CHECKSUM_HI, 2);
    if (v->inode_size > GOOD_OLD_INODE_SIZE) {
        c = crc32c_raw(c, raw + GOOD_OLD_INODE_SIZE, I_CHECKSUM_HI - GOOD_OLD_INODE_SIZE);
        uint32_t rest = I_CHECKSUM_HI;
        if (high) {
            c = crc32c_raw(c, zeros, 2);
            rest += 2;
        }
        c = crc32c_raw(c, raw + rest, v->inode_size - rest);
    }
    return high ? c : (c & 0xFFFF);
}

static bool inode_csum_ok(const struct volume *v, uint32_t ino, const uint8_t *raw)
{
    uint32_t stored = get16(raw + I_CHECKSUM_LO);
    if (ext4_inode_fits(v, raw, I_CHECKSUM_HI, 2))
        stored |= (uint32_t)get16(raw + I_CHECKSUM_HI) << 16;
    return ext4_inode_csum(v, ino, raw) == stored;
}

int ext4_inode_place(const struct volume *v, uint32_t ino, uint64_t *block, uint32_t *offset)
{
    if (ino == 0 || ino > v->inodes_count)
        return -EIO;
    uint32_t g = (ino - 1) / v->inodes_per_group, index = (ino - 1) % v->inodes_per_group;
    const struct group *group = &v->group[g];
    if (group->bad)
        return -EIO;
    uint64_t byte = (uint64_t)index * v->inode_size;
    *block = group->inode_table + byte / v->block_size;
    *offset = (uint32_t)(byte % v->block_size);
    return 0;
}

/* Read inode `ino` into v->raw. Only numbers of inodes in use are valid:
 * a folder entry naming another is damage (-EIO). */
static int read_inode(struct volume *v, uint32_t ino, bool deleted_ok)
{
    uint64_t block;
    uint32_t offset;
    int err = ext4_inode_place(v, ino, &block, &offset);
    if (err < 0)
        return err;
    uint32_t g = (ino - 1) / v->inodes_per_group, index = (ino - 1) % v->inodes_per_group;
    const struct group *group = &v->group[g];
    /* Inodes past the used part of a lazily initialised table were never
     * written: whatever is there is not an inode. */
    if ((v->csum || v->gdt_csum) &&
        ((group->flags & BG_INODE_UNINIT) || index >= v->inodes_per_group - group->itable_unused))
        return -EIO;
    err = ext4_meta_read(v, block, v->block);
    if (err < 0)
        return err;
    memcpy(v->raw, v->block + offset, v->inode_size);
    if (v->inode_size > GOOD_OLD_INODE_SIZE) {
        uint32_t extra = get16(v->raw + I_EXTRA_ISIZE);
        if (extra > v->inode_size - GOOD_OLD_INODE_SIZE || extra % 4 != 0)
            return -EIO;
    }
    if (v->csum && csum_wrong(inode_csum_ok(v, ino, v->raw))) {
        klog_warn("ext4: %s: inode %u has a wrong checksum", v->dev->name, ino);
        return -EIO;
    }
    if ((get16(v->raw + I_LINKS) == 0 && !deleted_ok) || get16(v->raw + I_MODE) == 0)
        return -EIO;                    /* a deleted (free) inode */
    return 0;
}

/*
 * The inode's "system.data" extended attribute (inline data past the
 * first 60 bytes), from the attributes kept in the inode itself. Sets
 * *value / *size (NULL, 0 if there is none) and *entry_at (where its
 * entry is in the inode, 0 if none; may be NULL). -EIO if they are
 * damaged.
 *
 * The attributes in an inode: after the extra fields, a magic number,
 * then entries (name length, name index, where the value is, its size,
 * a hash, the name), ended by four zero bytes; the values are further
 * on, counted from the first entry.
 */
int ext4_inline_attribute(const struct volume *v, const uint8_t *raw, const uint8_t **value,
                          uint32_t *size, uint32_t *entry_at)
{
    *value = NULL;
    *size = 0;
    if (entry_at != NULL)
        *entry_at = 0;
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
            if (entry_at != NULL)
                *entry_at = p;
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
    kfree(n->raw);
    kfree(n);
}

/* Forget what was read of the node's extent tree, block map and folder
 * blocks: after a change they would be out of date. */
void ext4_node_uncache(struct node *n)
{
    for (int i = 0; i < EXTENT_MAX_DEPTH; i++)
        n->ext_block[i] = UINT64_MAX;
    n->ind_block = UINT64_MAX;
    n->data_block = UINT64_MAX;
}

/* The extent tree's root, in the inode: a valid header? */
static bool extent_root_ok(const uint8_t *h)
{
    return get16(h) == EXTENT_MAGIC && get16(h + 2) <= get16(h + 4) && get16(h + 4) <= 4 &&
           get16(h + 6) <= EXTENT_MAX_DEPTH;
}

uint64_t ext4_inode_blocks(const struct volume *v, const struct node *n)
{
    const uint8_t *raw = n->raw;
    uint64_t blocks = get32(raw + I_BLOCKS_LO);
    if (v->ro_compat & RO_COMPAT_HUGE_FILE) {
        blocks |= (uint64_t)get16(raw + I_BLOCKS_HIGH) << 32;
        if (n->flags & FL_HUGE_FILE)
            blocks *= v->block_size / 512;
    }
    return blocks;
}

int ext4_node_parse(struct volume *v, struct node *n)
{
    const uint8_t *raw = n->raw;
    kfree(n->inline_data);
    n->inline_data = NULL;
    n->inline_size = 0;
    n->fast_link = false;
    n->unreadable = 0;
    n->mode = get16(raw + I_MODE);
    n->flags = get32(raw + I_FLAGS);
    n->iblock = n->raw + I_BLOCK;
    if (v->csum)
        n->csum_seed = ext4_inode_seed(v, n->ino, get32(raw + I_GENERATION));

    uint32_t type = n->mode & S_IFMT;
    if (type != S_IFREG && type != S_IFDIR && type != S_IFLNK && type != S_IFIFO &&
        type != S_IFCHR && type != S_IFBLK && type != S_IFSOCK)
        return -EIO;
    n->size = get32(raw + I_SIZE_LO);
    /* For folders the high half meant something else before "largedir". */
    if (type != S_IFDIR || (v->incompat & INCOMPAT_LARGEDIR))
        n->size |= (uint64_t)get32(raw + I_SIZE_HIGH) << 32;
    if (n->size > INT64_MAX)
        return -EIO;
    /* A folder can't be bigger than the volume: that bounds every walk
     * through one (a damaged size would have us read holes for ever). */
    if (type == S_IFDIR && n->size / v->block_size > v->blocks_count)
        return -EIO;

    bool has_extra = v->inode_size > GOOD_OLD_INODE_SIZE;
    struct file_info *info = &n->info;
    memset(info, 0, sizeof *info);
    info->type = type == S_IFDIR ? FILE_TYPE_DIR : type == S_IFLNK ? FILE_TYPE_LINK
                                                                    : FILE_TYPE_FILE;
    info->attributes = v->writable && !v->failed ? 0 : FILE_ATTR_READ_ONLY;
    info->size = n->size;
    info->modified = ext4_time(raw, I_MTIME, I_MTIME_EXTRA, has_extra &&
                               ext4_inode_fits(v, raw, I_MTIME_EXTRA, 4));
    if (has_extra && ext4_inode_fits(v, raw, I_CRTIME, 4))
        info->created = ext4_time(raw, I_CRTIME, I_CRTIME_EXTRA,
                                  ext4_inode_fits(v, raw, I_CRTIME_EXTRA, 4));
    info->mode = n->mode & FILE_MODE_BITS;     /* no set-user/group-ID in Kovalen */
    info->uid = get16(raw + I_UID) | (uint32_t)get16(raw + I_UID_HIGH) << 16;
    info->gid = get16(raw + I_GID) | (uint32_t)get16(raw + I_GID_HIGH) << 16;
    info->links = get16(raw + I_LINKS);

    if (n->flags & FL_ENCRYPT)
        n->unreadable = -EACCES;

    if (n->flags & FL_INLINE_DATA) {
        const uint8_t *value;
        uint32_t value_size;
        int err = (v->incompat & INCOMPAT_INLINE_DATA)
                      ? ext4_inline_attribute(v, raw, &value, &value_size, NULL) : -EIO;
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
        if (err < 0)
            return err;
    } else if (n->flags & FL_EXTENTS) {
        if (!(v->incompat & INCOMPAT_EXTENTS) || !extent_root_ok(n->iblock))
            return -EIO;
    } else if (type == S_IFLNK) {
        /* A FAST link keeps its text in the inode, and has no blocks but
         * maybe one of extended attributes. */
        uint64_t blocks = ext4_inode_blocks(v, n);
        bool acl = get32(raw + I_FILE_ACL_LO) != 0 || get16(raw + I_FILE_ACL_HIGH) != 0;
        uint64_t acl_blocks = acl ? v->cluster_size / 512 : 0;
        n->fast_link = (n->flags & FL_EA_INODE) ? n->size < I_BLOCK_SIZE
                                                : blocks == acl_blocks;
        if (n->fast_link && n->size >= I_BLOCK_SIZE)
            return -EIO;
    }
    return 0;
}

/* Load inode `ino` into a new node (not on the volume's list). */
static int node_load(struct volume *v, uint32_t ino, bool deleted_ok, struct node **out)
{
    int err = read_inode(v, ino, deleted_ok);
    if (err < 0)
        return err;
    struct node *n = kzalloc(sizeof *n);
    if (n == NULL)
        return -ENOMEM;
    n->raw = kmalloc(v->inode_size);
    if (n->raw == NULL) {
        kfree(n);
        return -ENOMEM;
    }
    memcpy(n->raw, v->raw, v->inode_size);
    n->ino = ino;
    n->refs = 1;
    ext4_node_uncache(n);
    err = ext4_node_parse(v, n);
    if (err < 0) {
        node_free(n);
        return err;
    }
    *out = n;
    return 0;
}

static int node_get(struct volume *v, uint32_t ino, bool deleted_ok, struct node **out)
{
    for (struct node *n = v->nodes; n != NULL; n = n->next)
        if (n->ino == ino) {
            n->refs++;
            *out = n;
            return 0;
        }
    struct node *n;
    int err = node_load(v, ino, deleted_ok, &n);
    if (err < 0)
        return err;
    n->next = v->nodes;
    v->nodes = n;
    *out = n;
    return 0;
}

int ext4_node_get(struct volume *v, uint32_t ino, struct node **out)
{
    return node_get(v, ino, false, out);
}

/* The same for an inode on the orphan list, which may have no names
 * (link count 0) left: what the cleanup after a crash needs. */
int ext4_node_get_orphan(struct volume *v, uint32_t ino, struct node **out)
{
    return node_get(v, ino, true, out);
}

void ext4_node_hold(struct node *n)
{
    n->refs++;
}

/* The last reference to a node with no names left frees the inode: it was
 * deleted while open (or just now), and kept on the orphan list until now
 * (ext4_alloc.c). */
void ext4_node_put(struct volume *v, struct node *n)
{
    if (n == NULL || --n->refs > 0)
        return;
    if (get16(n->raw + I_LINKS) == 0 && v->writable && !v->failed) {
        n->refs++;                      /* still ours while it is freed */
        int err = ext4_evict(v, n);
        if (err < 0)
            klog_warn("ext4: %s: freeing inode %u failed (%s)", v->dev->name, n->ino,
                      error_name(err));
        n->refs--;
    }
    for (struct node **p = &v->nodes; *p != NULL; p = &(*p)->next)
        if (*p == n) {
            *p = n->next;
            break;
        }
    node_free(n);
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
    if (!ext4_block_ok(v, block, 1))
        return -EIO;
    if (n->ext[level] == NULL) {
        n->ext[level] = kmalloc(v->block_size);
        if (n->ext[level] == NULL)
            return -ENOMEM;
    }
    uint8_t *b = n->ext[level];
    n->ext_block[level] = UINT64_MAX;
    int err = ext4_meta_read(v, block, b);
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
    m->uninit = false;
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
                    if (!ext4_block_ok(v, start, length))
                        return -EIO;
                    m->physical = start + (lblk - first);
                    m->count = first + length - lblk;
                    m->zero = uninit;
                    m->uninit = uninit;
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
    if (!ext4_block_ok(v, block, 1))
        return -EIO;
    if (!last) {
        int err = ext4_meta_read(v, block, v->block);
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
    int err = ext4_meta_read(v, block, n->ind);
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
    m->uninit = false;
    m->physical = first;
    m->count = count;
    if (first != 0 && !ext4_block_ok(v, first, count))
        return -EIO;
    return 0;
}

/* Where logical block `lblk` is, by the ext2-style block map. */
static int indirect_map(struct volume *v, struct node *n, uint64_t lblk, struct mapping *m)
{
    uint64_t per = v->block_size / 4;          /* block numbers per block */
    m->uninit = false;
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

int ext4_map_block(struct volume *v, struct node *n, uint64_t lblk, struct mapping *m)
{
    if (n->flags & FL_EXTENTS)
        return extent_map(v, n, lblk, m);
    return indirect_map(v, n, lblk, m);
}

/* ------------------------------------------------------------- data -- */

/* Read [offset, offset + size) of a node's contents (clamped to its
 * size). Returns the bytes read, or an error. */
long ext4_node_read(struct volume *v, struct node *n, uint64_t offset, uint8_t *out, size_t size)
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
        int err = ext4_map_block(v, n, lblk, &m);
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
            err = ext4_read_data_blocks(v, m.physical, blocks, out + done);
            if (err < 0)
                return err;
        } else {
            if (n->data == NULL) {
                n->data = kmalloc(bs);
                if (n->data == NULL)
                    return -ENOMEM;
            }
            n->data_block = UINT64_MAX;     /* the folder cache is reused */
            err = ext4_read_data_blocks(v, m.physical, 1, n->data);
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
uint32_t ext4_record_length(const struct volume *v, const uint8_t *e)
{
    uint32_t length = get16(e + 4);
    if (v->block_size < 65536)
        return length;
    if (length == 65535 || length == 0)
        return 65536;
    return (length & 65532) | ((length & 3) << 16);
}

void ext4_set_record_length(const struct volume *v, uint8_t *e, uint32_t length)
{
    if (v->block_size < 65536)
        put16(e + 4, (uint16_t)length);
    else if (length == 65536)
        put16(e + 4, 65535);
    else
        put16(e + 4, (uint16_t)((length & 65532) | ((length >> 16) & 3)));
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
    int err = ext4_map_block(v, n, lblk, &m);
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
        err = ext4_meta_read(v, m.physical, b);
        if (err < 0)
            return err;
    }
    /* Htree index blocks: the root (block 0, after "." and "..") and the
     * inner nodes (one empty entry spanning the block). */
    bool root = (n->flags & FL_INDEX) && lblk == 0;
    bool inner = (n->flags & FL_INDEX) && lblk > 0 && get32(b) == 0 &&
                 ext4_record_length(v, b) == bs;
    if (root || inner) {
        uint32_t at = root ? 0x18u + b[0x1D] : 8u;
        if (root && b[0x1D] != 8)
            return -EIO;
        if (v->csum && n->data_block != lblk && csum_wrong(ext4_dx_csum_ok(v, n, b, at))) {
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
        uint32_t length = ext4_record_length(v, e);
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
int ext4_dir_next(struct volume *v, struct node *n, uint64_t *position, struct dirent *out)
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
            if (ext4_map_block(v, n, lblk, &m) == 0 && m.zero && m.count > 1 &&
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

/* Find `name` (`length` bytes) in folder `dir`: through its index if it
 * has one we can use, else reading it in order. In a case-insensitive
 * ("casefold") folder a name differing only in ASCII case is found too
 * (in order: such folders hash names differently). */
int ext4_dir_lookup(struct volume *v, struct node *dir, const char *name, size_t length,
                    uint32_t *ino)
{
    if (length == 0 || length > 255)
        return -ENOENT;
    bool fold = (dir->flags & FL_CASEFOLD) != 0;
    if (!fold && ext4_dx_usable(v, dir) &&
        !(length <= 2 && name[0] == '.' && (length == 1 || name[1] == '.'))) {
        int r = ext4_dx_lookup(v, dir, name, length, ino);
        if (r != EXT4_BAD_INDEX)
            return r;
        klog_warn("ext4: %s: folder inode %u: its index can't be used; read in order",
                  v->dev->name, dir->ino);
    }
    uint32_t folded = 0;
    uint64_t position = 0;
    struct dirent *e = kmalloc(sizeof *e);
    if (e == NULL)
        return -ENOMEM;
    int r;
    while ((r = ext4_dir_next(v, dir, &position, e)) == 1) {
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

/* Path (relative to the volume, "" = the root) -> its node. A link or a
 * file on the way is -ENOTDIR: following links is the VFS's job. */
int ext4_walk(struct volume *v, const char *path, struct node **out)
{
    struct node *n = NULL;
    int err = ext4_node_get(v, ROOT_INODE, &n);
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
            err = ext4_dir_lookup(v, n, path + i, end - i, &ino);
        ext4_node_put(v, n);
        n = NULL;
        if (err == 0)
            err = ext4_node_get(v, ino, &n);
        i = end + 1;
    }
    if (err < 0) {
        ext4_node_put(v, n);
        return err;
    }
    *out = n;
    return 0;
}

/* ---------------------------------------------------------- VFS glue -- */

static bool can_write(const struct volume *v)
{
    return v->writable && !v->failed;
}

static int ext4_open(struct filesystem *fs, const char *path, unsigned flags,
                     struct vfs_file *file)
{
    struct volume *v = volume_of(fs);
    if (flags & (FILE_WRITE | FILE_CREATE | FILE_TRUNCATE | FILE_APPEND)) {
        if (!can_write(v))
            return -EROFS;
        return ext4_w_open(fs, path, flags, file);
    }
    struct node *n = NULL;
    int err = ext4_walk(v, path, &n);
    if (err < 0)
        return err;
    if (is_link(n))
        err = -ELOOP;                   /* the VFS follows links, not us */
    else if (!is_dir(n) && !is_file(n))
        err = -EACCES;                  /* a device, FIFO or socket: nothing here */
    else if (n->unreadable)
        err = n->unreadable;
    if (err < 0) {
        ext4_node_put(v, n);
        return err;
    }
    file->node = n;
    /* The inode number says which file it is: two names of one file
     * (hard links) share their locks and page cache (fs/lock.h). */
    file->file_id = n->ino;
    file->type = is_dir(n) ? FILE_TYPE_DIR : FILE_TYPE_FILE;
    return 0;
}

static void ext4_close(struct vfs_file *file)
{
    ext4_node_put(volume_of(file->fs), file->node);
    file->node = NULL;
}

static long ext4_read(struct vfs_file *file, uint64_t offset, void *buffer, size_t size)
{
    struct node *n = file->node;
    if (is_dir(n))
        return -EISDIR;
    return ext4_node_read(volume_of(file->fs), n, offset, buffer, size);
}

static long ext4_write(struct vfs_file *file, uint64_t offset, const void *buffer, size_t size)
{
    if (!can_write(volume_of(file->fs)))
        return -EROFS;
    return ext4_w_write(file, offset, buffer, size);
}

static int ext4_truncate(struct vfs_file *file, uint64_t size)
{
    if (!can_write(volume_of(file->fs)))
        return -EROFS;
    return ext4_w_truncate(file, size);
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
    int r = ext4_dir_next(v, n, cookie, e);
    if (r == 1) {
        memset(out, 0, sizeof *out);
        memcpy(out->name, e->name, (size_t)e->name_length + 1);
        struct node *child;
        if (ext4_node_get(v, e->ino, &child) == 0) {
            out->type = child->info.type;
            out->attributes = child->info.attributes;
            out->size = child->info.size;
            out->modified = child->info.modified;
            out->mode = child->info.mode;
            out->uid = child->info.uid;
            out->gid = child->info.gid;
            ext4_node_put(v, child);
        } else {
            /* A damaged inode is still listed (what the entry says); it
             * fails when it is used. */
            out->type = e->type == FT_DIR ? FILE_TYPE_DIR : e->type == FT_SYMLINK
                                                                ? FILE_TYPE_LINK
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
    struct volume *v = volume_of(fs);
    struct node *n = NULL;
    int err = ext4_walk(v, path, &n);
    if (err < 0)
        return err;
    *out = n->info;
    ext4_node_put(v, n);
    return 0;
}

static int ext4_readlink(struct filesystem *fs, const char *path, char *out, size_t size)
{
    struct volume *v = volume_of(fs);
    struct node *n = NULL;
    int err = ext4_walk(v, path, &n);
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
        long got = ext4_node_read(v, n, 0, (uint8_t *)out, (size_t)n->size);
        if (got >= 0 && (uint64_t)got != n->size)
            got = -EIO;
        if (got < 0)
            err = (int)got;
    }
    if (err == 0 && memchr(out, '\0', (size_t)n->size) != NULL)
        err = -EIO;                     /* a '\0' inside: damage */
    int length = (int)n->size;
    ext4_node_put(v, n);
    if (err < 0)
        return err;
    out[length] = '\0';
    return length;
}

/* The operations that change things: refused on a read-only volume, else
 * handed to ext4_write.c. */
static int ext4_mkdir(struct filesystem *fs, const char *path)
{
    return can_write(volume_of(fs)) ? ext4_w_mkdir(fs, path) : -EROFS;
}

static int ext4_unlink(struct filesystem *fs, const char *path)
{
    return can_write(volume_of(fs)) ? ext4_w_unlink(fs, path) : -EROFS;
}

static int ext4_rmdir(struct filesystem *fs, const char *path)
{
    return can_write(volume_of(fs)) ? ext4_w_rmdir(fs, path) : -EROFS;
}

static int ext4_rename(struct filesystem *fs, const char *from, const char *to)
{
    return can_write(volume_of(fs)) ? ext4_w_rename(fs, from, to) : -EROFS;
}

static int ext4_sync(struct filesystem *fs);

/* Replace (struct fs_ops): ext4's rename over an existing file already is
 * one journal transaction (the name set to the new inode, the old one's
 * link dropped - an orphan freed at the next mount if the cut comes
 * before its last open goes): after a cut, the journal's replay makes it
 * all or nothing. The commit makes it durable before this returns. */
static int ext4_replace(struct filesystem *fs, const char *from, const char *to)
{
    if (!can_write(volume_of(fs)))
        return -EROFS;
    int err = ext4_w_rename(fs, from, to);
    return err < 0 ? err : ext4_sync(fs);
}

/* An inode time with its nanoseconds (a hostile disk's out-of-range
 * nanoseconds read as 0). */
static void time_of(const struct volume *v, const uint8_t *raw, uint32_t at, uint32_t extra_at,
                    int64_t *seconds, uint32_t *ns)
{
    bool extra = ext4_inode_fits(v, raw, extra_at, 4);
    *seconds = ext4_time(raw, at, extra_at, extra);
    uint32_t frac = extra ? get32(raw + extra_at) >> 2 : 0;
    *ns = frac < 1000000000u ? frac : 0;
}

static int ext4_times(struct filesystem *fs, const char *path, struct vfs_file *file,
                      struct file_times *out)
{
    struct volume *v = volume_of(fs);
    struct node *n = NULL;
    if (path == NULL) {
        n = file->node;
        ext4_node_hold(n);
    } else {
        int err = ext4_walk(v, path, &n);
        if (err < 0)
            return err;
    }
    memset(out, 0, sizeof *out);
    time_of(v, n->raw, I_ATIME, I_ATIME_EXTRA, &out->accessed, &out->accessed_ns);
    time_of(v, n->raw, I_MTIME, I_MTIME_EXTRA, &out->modified, &out->modified_ns);
    time_of(v, n->raw, I_CTIME, I_CTIME_EXTRA, &out->changed, &out->changed_ns);
    out->kept = FILE_TIME_ACCESSED | FILE_TIME_MODIFIED | FILE_TIME_CHANGED;
    if (ext4_inode_fits(v, n->raw, I_CRTIME, 4)) {
        time_of(v, n->raw, I_CRTIME, I_CRTIME_EXTRA, &out->created, &out->created_ns);
        out->kept |= FILE_TIME_CREATED;
    }
    ext4_node_put(v, n);
    return 0;
}

static int ext4_set_times(struct filesystem *fs, const char *path, struct vfs_file *file,
                          const struct file_times *in)
{
    return can_write(volume_of(fs)) ? ext4_w_set_times(fs, path, path == NULL ? file->node : NULL,
                                                       in)
                                    : -EROFS;
}

static int ext4_chmod(struct filesystem *fs, const char *path, uint32_t mode)
{
    return can_write(volume_of(fs)) ? ext4_w_chmod(fs, path, mode) : -EROFS;
}

static int ext4_chown(struct filesystem *fs, const char *path, uint32_t uid, uint32_t gid)
{
    return can_write(volume_of(fs)) ? ext4_w_chown(fs, path, uid, gid) : -EROFS;
}

static int ext4_symlink(struct filesystem *fs, const char *path, const char *target)
{
    return can_write(volume_of(fs)) ? ext4_w_symlink(fs, path, target) : -EROFS;
}

static int ext4_link(struct filesystem *fs, const char *existing, const char *path)
{
    return can_write(volume_of(fs)) ? ext4_w_link(fs, existing, path) : -EROFS;
}

/* Sync: the running transaction is committed - after that, everything
 * written so far survives a crash (the journal holds it). */
static int ext4_sync(struct filesystem *fs)
{
    struct volume *v = volume_of(fs);
    if (!v->writable)
        return 0;
    if (v->failed)
        return -EIO;
    return ext4_commit(v);
}

/* fsync: ext4 changes go into one running transaction, so a file's sync
 * is its commit - which first writes the file data the new metadata
 * points at (ext4_journal.c, step 2). */
static int ext4_fsync(struct vfs_file *file)
{
    return ext4_sync(file->fs);
}

/* struct vfs_stamp: the inode's number and generation (a number reused
 * after a deletion gets another generation: v->generation counts up), and
 * its i_version, which every ext4_inode_store counts up. A volume that
 * failed a change half way may hold one not stored: no stamps then. */
static int ext4_stamp(struct vfs_file *file, uint64_t *identity, uint64_t *changes)
{
    struct volume *v = volume_of(file->fs);
    struct node *n = file->node;
    if (v->failed)
        return -EIO;
    *identity = (uint64_t)n->ino | (uint64_t)get32(n->raw + I_GENERATION) << 32;
    *changes = ext4_inode_version(v, n->raw);
    return 0;
}

static int ext4_statfs(struct filesystem *fs, struct fs_info *out)
{
    struct volume *v = volume_of(fs);
    memset(out, 0, sizeof *out);
    strlcpy(out->type, "ext4", sizeof out->type);
    strlcpy(out->label, v->label, sizeof out->label);
    out->total_bytes = v->blocks_count * v->block_size;
    /* Writable: the live count, with what the running transaction frees
     * (free from its commit on). */
    uint64_t free = v->writable ? v->free_blocks + v->tx.freed_blocks : v->free_clusters;
    out->free_bytes = free * v->cluster_size;
    if (out->free_bytes > out->total_bytes)
        out->free_bytes = out->total_bytes;
    out->block_size = v->block_size;
    out->read_only = can_write(v) ? 0 : 1;
    return 0;
}

static void volume_free(struct volume *v)
{
    if (v == NULL)
        return;
    while (v->nodes != NULL) {
        struct node *n = v->nodes;
        v->nodes = n->next;
        node_free(n);
    }
    ext4_journal_free(v);
    kfree(v->zone);
    kfree(v->group);
    kfree(v->block);
    kfree(v->raw);
    kfree(v);
}

/*
 * Unmounting a writable volume, as Linux does: commit, checkpoint (so the
 * journal is empty and everything is in place), then mark the superblock
 * clean - "needs recovery" off, "valid" on - and sync. A volume whose
 * change failed half way is left as it is: its journal holds the last
 * committed state, and the next mount replays it.
 */
static void ext4_unmount(struct filesystem *fs)
{
    struct volume *v = volume_of(fs);
    if (v->writable && !v->failed) {
        int err = ext4_commit(v);
        if (err == 0)
            err = ext4_checkpoint(v);
        if (err == 0) {
            int64_t now;
            uint32_t ns;
            ext4_now(v, &now, &ns);
            put32(v->sb + SB_WTIME, (uint32_t)now);
            v->sb[SB_WTIME_HI] = (uint8_t)(now >> 32);
            put32(v->sb + SB_INCOMPAT, get32(v->sb + SB_INCOMPAT) & ~(uint32_t)INCOMPAT_RECOVER);
            put16(v->sb + SB_STATE, get16(v->sb + SB_STATE) | STATE_VALID);
            ext4_sb_update(v);
            err = ext4_sb_write_now(v);
            if (err == 0)
                err = block_sync(v->dev);
        }
        if (err < 0)
            klog_warn("ext4: %s: unmounting failed to write everything (%s)", v->dev->name,
                      error_name(err));
    } else if (v->writable) {
        block_sync(v->dev);             /* what was committed, in place */
    }
    block_put_user(v->dev);
    volume_free(v);
    fs->data = NULL;
}

static const struct fs_ops ext4_ops = {
    .reads_from_media = true,       /* ext4_node_read: ext4_read_data_blocks */
    .open = ext4_open, .close = ext4_close, .read = ext4_read, .write = ext4_write,
    .truncate = ext4_truncate, .readdir = ext4_readdir, .listing_keeps_place = true, .fstat = ext4_fstat,
    .stat = ext4_stat, .mkdir = ext4_mkdir, .unlink = ext4_unlink, .rmdir = ext4_rmdir,
    .rename = ext4_rename, .replace = ext4_replace, .chmod = ext4_chmod, .chown = ext4_chown, .times = ext4_times,
    .set_times = ext4_set_times,
    .symlink = ext4_symlink, .readlink = ext4_readlink, .link = ext4_link,
    .sync = ext4_sync, .statfs = ext4_statfs, .unmount = ext4_unmount,
    .fsync = ext4_fsync, .stamp = ext4_stamp,
};

/* ------------------------------------------------------------- state -- */

void ext4_fail(struct volume *v, const char *why)
{
    if (v->failed)
        return;
    v->failed = true;
    klog_warn("ext4: %s: %s; the volume is read-only from now on, and the changes since the "
              "last commit are dropped (the disk holds what was committed)", v->dev->name, why);
    strlcpy(v->why_read_only, why, sizeof v->why_read_only);
}

/* Seconds, and nanoseconds made up from the timer within each second, so
 * that times of changes in one second still come in order. */
void ext4_now(struct volume *v, int64_t *seconds, uint32_t *nanoseconds)
{
    int64_t now = 0;
    if (!time_now(&now))
        now = 0;
    uint64_t ms = timer_uptime_ms();
    if (now != v->stamp_second) {
        v->stamp_second = now;
        v->stamp_base_ms = ms;
    }
    uint64_t within = ms - v->stamp_base_ms;
    *seconds = now;
    *nanoseconds = within >= 1000 ? 999999999u : (uint32_t)(within * 1000000u);
}

/* The superblock's counts and flags into v->sb, with its checksum. */
void ext4_sb_update(struct volume *v)
{
    uint8_t *sb = v->sb;
    put32(sb + SB_FREE_BLOCKS_LO, (uint32_t)v->free_blocks);
    if (v->incompat & INCOMPAT_64BIT)
        put32(sb + SB_FREE_BLOCKS_HI, (uint32_t)(v->free_blocks >> 32));
    put32(sb + SB_FREE_INODES, v->free_inodes);
    put32(sb + SB_RO_COMPAT, v->ro_compat);
    if (v->csum)
        put32(sb + SB_CHECKSUM, ext4_sb_csum(sb));
}

int ext4_sb_write_now(struct volume *v)
{
    return block_write(v->dev, SUPERBLOCK_OFFSET / SECTOR_SIZE, SUPERBLOCK_SIZE / SECTOR_SIZE,
                       v->sb);
}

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
bool ext4_has_super(const struct volume *v, uint32_t g)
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
uint64_t ext4_descriptor_block(const struct volume *v, uint32_t g)
{
    uint32_t per_block = v->block_size / v->desc_size;
    uint32_t meta = g / per_block;
    if (!(v->incompat & INCOMPAT_META_BG) || meta < v->first_meta_bg)
        return v->first_data_block + 1 + meta;
    uint32_t first = meta * per_block;
    uint64_t block = (uint64_t)first * v->blocks_per_group + v->first_data_block;
    return block + (ext4_has_super(v, first) ? 1 : 0);
}

/* A group descriptor's checksum: the low 16 bits of a CRC-32C with
 * metadata_csum, the CRC-16 of uninit_bg before it. */
uint16_t ext4_descriptor_csum(const struct volume *v, uint32_t g, const uint8_t *d)
{
    static const uint8_t zeros[2];
    if (v->csum) {
        uint32_t c = crc32c_raw(v->csum_seed, &g, 4);
        c = crc32c_raw(c, d, GD_CHECKSUM);
        c = crc32c_raw(c, zeros, 2);
        c = crc32c_raw(c, d + GD_CHECKSUM + 2, v->desc_size - GD_CHECKSUM - 2);
        return (uint16_t)(c & 0xFFFF);
    }
    uint16_t c = ext4_crc16(0xFFFF, v->uuid, 16);
    c = ext4_crc16(c, &g, 4);
    c = ext4_crc16(c, d, GD_CHECKSUM);
    if ((v->incompat & INCOMPAT_64BIT) && v->desc_size > GD_CHECKSUM + 2)
        c = ext4_crc16(c, d + GD_CHECKSUM + 2, v->desc_size - GD_CHECKSUM - 2);
    return c;
}

static bool descriptor_csum_ok(const struct volume *v, uint32_t g, const uint8_t *d)
{
    if (!v->csum && !v->gdt_csum)
        return true;
    return ext4_descriptor_csum(v, g, d) == get16(d + GD_CHECKSUM);
}

/* Read every group descriptor. A wrong one marks its group bad. */
static int load_groups(struct volume *v)
{
    kfree(v->group);
    v->free_clusters = 0;
    v->free_blocks = 0;
    v->free_inodes = 0;
    v->group = kcalloc(v->groups, sizeof *v->group);
    if (v->group == NULL)
        return -ENOMEM;
    uint64_t table_blocks = ((uint64_t)v->inodes_per_group * v->inode_size + v->block_size - 1) /
                            v->block_size;
    bool wide = (v->incompat & INCOMPAT_64BIT) != 0;
    uint64_t loaded = UINT64_MAX;
    uint32_t bad = 0;
    for (uint32_t g = 0; g < v->groups; g++) {
        uint64_t block = ext4_descriptor_block(v, g);
        if (block != loaded) {
            int err = ext4_read_blocks(v, block, 1, v->block);
            if (err < 0)
                return err;
            loaded = block;
        }
        const uint8_t *d = v->block + (g % (v->block_size / v->desc_size)) * v->desc_size;
        struct group *group = &v->group[g];
        group->block_bitmap = get32(d + GD_BLOCK_BITMAP_LO);
        group->inode_bitmap = get32(d + GD_INODE_BITMAP_LO);
        group->inode_table = get32(d + GD_INODE_TABLE_LO);
        group->itable_unused = get16(d + GD_ITABLE_UNUSED_LO);
        group->free_blocks = get16(d + GD_FREE_BLOCKS_LO);
        group->free_inodes = get16(d + GD_FREE_INODES_LO);
        group->used_dirs = get16(d + GD_USED_DIRS_LO);
        if (wide) {
            group->block_bitmap |= (uint64_t)get32(d + GD_BLOCK_BITMAP_HI) << 32;
            group->inode_bitmap |= (uint64_t)get32(d + GD_INODE_BITMAP_HI) << 32;
            group->inode_table |= (uint64_t)get32(d + GD_INODE_TABLE_HI) << 32;
            group->itable_unused |= (uint32_t)get16(d + GD_ITABLE_UNUSED_HI) << 16;
            group->free_blocks |= (uint32_t)get16(d + GD_FREE_BLOCKS_HI) << 16;
            group->free_inodes |= (uint32_t)get16(d + GD_FREE_INODES_HI) << 16;
            group->used_dirs |= (uint32_t)get16(d + GD_USED_DIRS_HI) << 16;
        }
        group->flags = get16(d + GD_FLAGS);
        group->bad = csum_wrong(descriptor_csum_ok(v, g, d)) ||
                     !ext4_block_ok(v, group->inode_table, table_blocks) ||
                     group->itable_unused > v->inodes_per_group;
        if (group->bad) {
            bad++;
        } else {
            v->free_clusters += group->free_blocks;
            v->free_blocks += group->free_blocks;
            v->free_inodes += group->free_inodes;
        }
    }
    if (bad > 0) {
        klog_warn("ext4: %s: %u group descriptor(s) damaged: their files can't be read",
                  v->dev->name, bad);
        if (v->why_read_only[0] == '\0')
            strlcpy(v->why_read_only, "some of its group descriptors are damaged (check it "
                    "with e2fsck in Linux)", sizeof v->why_read_only);
    }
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
        if (csum_wrong(ext4_sb_csum(sb) == get32(sb + SB_CHECKSUM))) {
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

    v->blocks_count = get32(sb + SB_BLOCKS_LO);
    if (v->incompat & INCOMPAT_64BIT)
        v->blocks_count |= (uint64_t)get32(sb + SB_BLOCKS_HI) << 32;
    v->reserved_blocks = get32(sb + SB_R_BLOCKS_LO);
    if (v->incompat & INCOMPAT_64BIT)
        v->reserved_blocks |= (uint64_t)get32(sb + SB_R_BLOCKS_HI) << 32;
    v->first_data_block = get32(sb + SB_FIRST_DATA_BLOCK);
    v->blocks_per_group = get32(sb + SB_BLOCKS_PER_GROUP);
    v->inodes_per_group = get32(sb + SB_INODES_PER_GROUP);
    v->inodes_count = get32(sb + SB_INODES_COUNT);
    v->inode_size = rev0 ? GOOD_OLD_INODE_SIZE : get16(sb + SB_INODE_SIZE);
    uint32_t first_ino = rev0 ? 11 : get32(sb + SB_FIRST_INO);
    v->first_ino = first_ino;
    v->desc_size = (v->incompat & INCOMPAT_64BIT) ? get16(sb + SB_DESC_SIZE) : 32;
    v->first_meta_bg = get32(sb + SB_FIRST_META_BG);
    v->backup_bgs[0] = get32(sb + SB_BACKUP_BGS);
    v->backup_bgs[1] = get32(sb + SB_BACKUP_BGS + 4);
    v->reserved_gdt = (v->compat & COMPAT_RESIZE_INODE) ? get16(sb + SB_RESERVED_GDT) : 0;
    for (int i = 0; i < 4; i++)
        v->hash_seed[i] = get32(sb + SB_HASH_SEED + 4 * i);
    v->hash_unsigned = (get32(sb + SB_FLAGS) & 0x0002) != 0;
    v->def_hash_version = sb[SB_DEF_HASH_VERSION];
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
        v->gdt_blocks = (uint32_t)(((uint64_t)v->groups * v->desc_size + v->block_size - 1) /
                                   v->block_size);
    }
    if (!sane) {
        klog_warn("ext4: %s: the superblock's numbers don't fit together (damaged): "
                  "not mounted", name);
        return -EIO;
    }
    v->sb_block = SUPERBLOCK_OFFSET / v->block_size;
    v->sb_offset = SUPERBLOCK_OFFSET % v->block_size;
    return 0;
}

/* Can we write this volume? If not, why_read_only says why (for people)
 * and the kernel log too. The device's own gates (usbdisk=rw, nvme=rw,
 * the boot stick) come first and speak for themselves. */
static void decide_writable(struct volume *v)
{
    const char *why = NULL;
    uint32_t extra_compat = v->compat & ~(uint32_t)COMPAT_WRITE;
    uint32_t extra_incompat = v->incompat & ~(uint32_t)INCOMPAT_WRITE;
    uint32_t extra_ro = v->ro_compat & ~(uint32_t)RO_COMPAT_WRITE;
    uint16_t state = get16(v->sb + SB_STATE);
    if (v->dev->read_only)
        return;                         /* the device says why */
    if (v->why_read_only[0] != '\0')
        why = v->why_read_only;
    else if (!(v->compat & COMPAT_HAS_JOURNAL) || (v->incompat & INCOMPAT_JOURNAL_DEV) ||
             get32(v->sb + SB_JOURNAL_INUM) == 0)
        why = (v->incompat & INCOMPAT_EXTENTS)
                  ? "it has no journal of its own; Kovalen writes ext4 only with its journal"
                  : "it is ext2 (no journal, no extents); Kovalen writes only ext4";
    else if (!(v->incompat & INCOMPAT_EXTENTS))
        why = "it is ext3 (files kept by block maps, not extents); Kovalen writes only ext4";
    else if (state & STATE_ERRORS)
        why = "Linux found errors on it; check it with e2fsck in Linux first";
    else if (v->ro_compat & RO_COMPAT_ORPHAN_PRESENT)
        why = "Linux left files to clean up in its orphan file; let Linux or e2fsck finish";
    else if (v->ro_compat & (RO_COMPAT_QUOTA | RO_COMPAT_PROJECT))
        why = "it keeps disk quotas, which Kovalen doesn't update";
    else if (v->ro_compat & RO_COMPAT_BIGALLOC)
        why = "it allocates in clusters (bigalloc), which Kovalen doesn't write";
    else if (v->ro_compat & RO_COMPAT_READONLY)
        why = "it is marked read-only";
    else if (v->incompat & INCOMPAT_META_BG)
        why = "its group descriptors are kept in meta groups, which Kovalen doesn't write";
    else if (v->incompat & INCOMPAT_MMP)
        why = "it is protected against use by two computers (MMP), which Kovalen doesn't do";
    else if (v->incompat & INCOMPAT_CASEFOLD)
        why = "it has case-insensitive folders, which Kovalen doesn't write";
    else if (v->incompat & INCOMPAT_EA_INODE)
        why = "it keeps extended attributes in inodes of their own, which Kovalen doesn't "
              "write";
    else if (v->compat & COMPAT_FAST_COMMIT)
        why = "its journal uses fast commits, which Kovalen doesn't write";
    else if (extra_compat || extra_incompat || extra_ro)
        why = "it uses features Kovalen doesn't write";
    else if (!(v->incompat & INCOMPAT_FILETYPE))
        why = "its folder entries don't record file types (an old format)";
    else if (v->inode_size < GOOD_OLD_INODE_SIZE || v->block_size > 65536)
        why = "its layout is one Kovalen doesn't write";
    if (why != NULL) {
        if (why != v->why_read_only)
            strlcpy(v->why_read_only, why, sizeof v->why_read_only);
        klog_info("ext4: %s: read-only: %s (compat 0x%x, incompat 0x%x, ro_compat 0x%x)",
                  v->dev->name, v->why_read_only, v->compat, v->incompat, v->ro_compat);
        return;
    }
    v->writable = true;
}

/* Mounted for writing, as Linux marks it: not "valid" (cleanly
 * unmounted) while in use, "needs recovery" set (the journal may hold
 * changes), one more mount, the time. Written at once, before any change. */
static int mark_mounted(struct volume *v)
{
    int64_t now;
    uint32_t ns;
    ext4_now(v, &now, &ns);
    uint8_t *sb = v->sb;
    put16(sb + SB_STATE, get16(sb + SB_STATE) & ~STATE_VALID);
    put16(sb + SB_MNT_COUNT, (uint16_t)(get16(sb + SB_MNT_COUNT) + 1));
    put32(sb + SB_MTIME, (uint32_t)now);
    sb[SB_MTIME_HI] = (uint8_t)(now >> 32);
    put32(sb + SB_WTIME, (uint32_t)now);
    sb[SB_WTIME_HI] = (uint8_t)(now >> 32);
    v->incompat |= INCOMPAT_RECOVER;
    put32(sb + SB_INCOMPAT, v->incompat);
    ext4_sb_update(v);
    int err = ext4_sb_write_now(v);
    if (err == 0)
        err = block_sync(v->dev);
    return err;
}

/* The superblock and the group descriptors, (again) from the disk.
 *
 * Read again after a journal replay, the superblock may be one the
 * journal wrote - a hostile log can hold any superblock that passes
 * take_superblock (audit 9, K1000). The scratch buffers, the journal's
 * own block and every node in use were sized and found with the first
 * one's numbers, so a second superblock must keep them: the same block,
 * inode and descriptor sizes and the same journal inode, checked BEFORE
 * anything is read with the new numbers. */
static int load_volume(struct volume *v)
{
    bool again = v->block != NULL;
    uint32_t block_size = v->block_size, inode_size = v->inode_size;
    uint32_t desc_size = v->desc_size, journal_inum = get32(v->sb + SB_JOURNAL_INUM);
    int err = read_superblock(v->dev, v->sb);
    if (err == 0)
        err = take_superblock(v, v->sb);
    if (err == 0 && again &&
        (v->block_size != block_size || v->inode_size != inode_size ||
         v->desc_size != desc_size || get32(v->sb + SB_JOURNAL_INUM) != journal_inum)) {
        klog_warn("ext4: %s: the journal's replay changed the volume's shape (block size "
                  "%u -> %u, inode size %u -> %u): damaged, not mounted", v->dev->name,
                  block_size, v->block_size, inode_size, v->inode_size);
        /* The buffers keep the sizes they were made with. */
        v->block_size = block_size;
        v->inode_size = inode_size;
        v->desc_size = desc_size;
        err = -EIO;
    }
    if (err == 0 && !again) {
        v->block = kmalloc(v->block_size);
        v->raw = kmalloc(v->inode_size);
        if (v->block == NULL || v->raw == NULL)
            err = -ENOMEM;
    }
    if (err == 0)
        err = load_groups(v);
    return err;
}

int ext4_mount(struct block_device *dev, struct filesystem **out)
{
    struct volume *v = kzalloc(sizeof *v);
    int err = v == NULL ? -ENOMEM : 0;
    if (err == 0) {
        v->dev = dev;
        err = load_volume(v);
    }
    /* The journal: replayed if it holds committed changes (the volume was
     * not shut down cleanly), then the volume is read again - the replay
     * may have changed every block we read. */
    if (err == 0 && (v->compat & COMPAT_HAS_JOURNAL)) {
        bool replayed = false;
        err = ext4_journal_open(v, &replayed);
        if (err == 0 && replayed) {
            char why[sizeof v->why_read_only];
            strlcpy(why, v->why_read_only, sizeof why);
            err = load_volume(v);
            strlcpy(v->why_read_only, why, sizeof v->why_read_only);
        }
    }
    if (err == 0 && (v->incompat & INCOMPAT_RECOVER) && !v->journal.present &&
        v->why_read_only[0] == '\0') {
        /* "Needs recovery" with no journal we could open: what we read is
         * the state before Linux's last changes. */
        strlcpy(v->why_read_only, "its journal could not be replayed", sizeof v->why_read_only);
    }
    if (err == 0 && (get16(v->sb + SB_STATE) & STATE_ERRORS))
        klog_warn("ext4: %s: Linux found errors on this volume; e2fsck should check it",
                  dev->name);
    if (err == 0 && (v->incompat & INCOMPAT_RECOVER) && v->journal.present &&
        v->journal.start == 0)
        klog_info("ext4: %s: was not unmounted cleanly; its journal was replayed", dev->name);
    /* The root must be a readable folder. */
    struct node *root = NULL;
    if (err == 0) {
        err = ext4_node_get(v, ROOT_INODE, &root);
        if (err == 0 && !is_dir(root))
            err = -EIO;
        ext4_node_put(v, root);
        if (err < 0)
            klog_warn("ext4: %s: the root folder can't be read (%s): not mounted", dev->name,
                      error_name(err));
    }
    if (err == 0) {
        decide_writable(v);
        if (v->writable) {
            v->generation = (uint32_t)timer_uptime_ms() * 2654435761u ^ get32(v->uuid);
            int werr = ext4_system_zone_build(v);
            if (werr == 0)
                werr = ext4_journal_start(v);
            if (werr == 0)
                werr = mark_mounted(v);
            if (werr == 0)
                werr = ext4_orphans_cleanup(v);
            if (werr < 0) {
                klog_warn("ext4: %s: can't be written (%s): read-only", dev->name,
                          error_name(werr));
                v->writable = false;
                strlcpy(v->why_read_only, "writing to it failed when it was mounted",
                        sizeof v->why_read_only);
            }
        }
    }
    struct filesystem *fs = err == 0 ? kzalloc(sizeof *fs) : NULL;
    if (err == 0 && fs == NULL)
        err = -ENOMEM;
    if (err < 0) {
        volume_free(v);
        return err;
    }
    vfs_filesystem_init(fs, &ext4_ops, "ext4", v);
    fs->one_name = true;                /* a casefold folder folds ASCII only */
    fs->device = dev;
    memcpy(&fs->volume_serial, v->uuid, 4);
    fs->read_only = !v->writable;
    /* Mounted means "in use", as for the others: the device can't be
     * unregistered, repartitioned or formatted under the volume. */
    block_get_user(dev);
    *out = fs;
    return 0;
}

const char *ext4_why_read_only(struct filesystem *fs)
{
    struct volume *v = volume_of(fs);
    return v->why_read_only;
}
