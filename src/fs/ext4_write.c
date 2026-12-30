/*
 * ext4_write.c - the file operations that change an ext4 volume: create,
 * write, truncate, delete, folders, rename, links, chmod and chown.
 *
 * Everything here is built from the pieces in ext4_alloc.c (blocks,
 * inodes, extent trees, the orphan list) and ext4_journal.c (the running
 * transaction). The rules every operation keeps:
 *
 *   - Each operation first makes sure the transaction has room for it
 *     (ext4_tx_room, which may commit the one before). After that it does
 *     not commit half way, so the change reaches the disk whole or not at
 *     all - except deleting and cutting files short, which may take many
 *     transactions and use the orphan list to be finished after a crash.
 *   - It checks there is space (blocks and inodes) BEFORE it changes
 *     anything, so running out of space is a plain -ENOSPC and the volume
 *     stays as it was. A failure after the change started is a bug or a
 *     failing disk: ext4_fail drops the whole transaction and the volume
 *     becomes read-only (the disk keeps what was committed).
 *   - File DATA is written straight to the disk, before the transaction
 *     naming the blocks commits ("data=ordered", as Linux does by default):
 *     after a crash a file may have old contents in blocks it already
 *     owned, but never another file's data.
 *
 * Unlike FAT and exFAT, a file may be deleted or renamed while it is open,
 * as on Linux: the name goes at once, the inode and its blocks when the
 * last open goes (it waits on the orphan list).
 *
 * What is refused (-EROFS) on a writable volume, and why:
 *   - writing to or cutting short a BLOCK-MAPPED file (ext2/ext3 style):
 *     its blocks can still be read, and it can be deleted or renamed;
 *     a block-mapped folder can still get entries, but not grow;
 *   - encrypted, verity or "immutable" / "append only" inodes.
 *
 * Folders with an HTREE (a hashed index over their entries) are changed
 * through the index, which is kept right (ext4_htree.c); a folder that
 * outgrows its first block gets one, as on Linux, when the volume has
 * dir_index. Only an index this driver can't use (an unknown hash, damage)
 * is dropped instead: INDEX_FL is cleared and the index blocks become
 * empty blocks of entries, which Linux and e2fsck accept.
 *
 * What is changed to keep things simple:
 *   - an INLINE DATA file or folder (contents inside the inode) is moved
 *     into a block of its own the first time it is changed.
 */
#include <stdint.h>
#include <stdbool.h>
#include "fs/ext4_internal.h"
#include "block/block.h"
#include "proc/cred.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/crc32.h"
#include "lib/klog.h"

#define FL_IMMUTABLE        0x00000010u
#define FL_APPEND_ONLY      0x00000020u

/* The last block an extent can name (logical numbers are 32 bits). */
#define MAX_LBLK            0xFFFFFFFEull

/* Directory entry types, by the inode's type. */
static uint8_t file_type(uint16_t mode)
{
    switch (mode & S_IFMT) {
    case S_IFREG:  return FT_REG;
    case S_IFDIR:  return FT_DIR;
    case S_IFCHR:  return 3;
    case S_IFBLK:  return 4;
    case S_IFIFO:  return 5;
    case S_IFSOCK: return 6;
    case S_IFLNK:  return FT_SYMLINK;
    }
    return FT_UNKNOWN;
}

#define entry_size ext4_dirent_size

/* What adding one name to a folder may take at most: blocks of the
 * transaction (a split leaf, index blocks split or grown a level, their
 * extent tree), and new blocks. */
#define DIR_ADD_TX          (16 + 4 * EXTENT_MAX_DEPTH)
#define DIR_ADD_BLOCKS      (4 + 2 * EXTENT_MAX_DEPTH)

/* Data blocks go straight to the device (through its cache). */
static int data_write(struct volume *v, uint64_t block, uint64_t count, const void *buffer)
{
    if (!ext4_block_ok(v, block, count))
        return -EIO;
    return block_write(v->dev, block * v->sectors_per_block,
                       (size_t)(count * v->sectors_per_block), buffer);
}

/* Free blocks the calling user may take (the reserved ones are root's). */
static uint64_t usable_blocks(const struct volume *v)
{
    struct cred me = cred_current();
    uint64_t usable = v->free_blocks;
    if (!cred_is_root(&me))
        usable = usable > v->reserved_blocks ? usable - v->reserved_blocks : 0;
    return usable;
}

/* Blocks freed in this transaction come back only when it commits (until
 * then the journal may still need them as they were). When space is short
 * and some are waiting, commit now - this is called only where a commit
 * is safe, right after ext4_tx_room - so a file deleted a moment ago
 * gives its space back to the next write. */
static int reclaim(struct volume *v, uint64_t blocks)
{
    if (v->tx.freed_blocks == 0 || usable_blocks(v) >= blocks)
        return 0;
    return ext4_commit(v);
}

/* Is there room for `blocks` more blocks and `inodes` more inodes (for
 * the calling user: the reserved blocks are root's)? */
static int need_space(struct volume *v, uint64_t blocks, uint32_t inodes)
{
    int err = reclaim(v, blocks);
    if (err < 0)
        return err;
    if (usable_blocks(v) < blocks || v->free_inodes < inodes)
        return -ENOSPC;
    return 0;
}

/* Inodes we never change, whatever the volume. */
static int may_change(const struct node *n)
{
    if (n->flags & (FL_IMMUTABLE | FL_APPEND_ONLY))
        return -EPERM;
    if (n->flags & (FL_ENCRYPT | FL_VERITY | FL_EA_INODE))
        return -EROFS;
    return n->unreadable;
}

/* Split "a/b/c" into the folder "a/b" (copied into `parent`, which holds
 * FILE_PATH_MAX bytes) and the name "c". */
static int split(const char *path, char *parent, const char **name, size_t *length)
{
    size_t total = strlen(path);
    if (total == 0)
        return -EBUSY;                  /* the root itself */
    if (total >= FILE_PATH_MAX)
        return -ENAMETOOLONG;
    const char *slash = NULL;
    for (const char *p = path; *p != '\0'; p++)
        if (*p == '/')
            slash = p;
    size_t at = slash == NULL ? 0 : (size_t)(slash - path);
    memcpy(parent, path, at);
    parent[at] = '\0';
    *name = slash == NULL ? path : slash + 1;
    *length = strlen(*name);
    if (*length == 0)
        return -EINVAL;
    if (*length > 255)
        return -ENAMETOOLONG;
    return 0;
}

/* The folder a path's last part is in, ready to be changed. */
static int open_parent(struct volume *v, const char *path, struct node **dir, const char **name,
                       size_t *length)
{
    char parent[FILE_PATH_MAX];
    int err = split(path, parent, name, length);
    if (err < 0)
        return err;
    err = ext4_walk(v, parent, dir);
    if (err < 0)
        return err;
    if (!is_dir(*dir))
        err = -ENOTDIR;
    else
        err = may_change(*dir);
    if (err < 0) {
        ext4_node_put(v, *dir);
        *dir = NULL;
    }
    return err;
}

/* The node named `name` in folder `dir` (-ENOENT if there is none). */
static int child(struct volume *v, struct node *dir, const char *name, size_t length,
                 struct node **out)
{
    uint32_t ino;
    int err = ext4_dir_lookup(v, dir, name, length, &ino);
    if (err == 0)
        err = ext4_node_get(v, ino, out);
    return err;
}

/* Link counts. A folder past LINK_MAX subfolders counts 1 ("dir_nlink"),
 * and a folder never drops below 2 by losing a subfolder - Linux's rules. */
static uint32_t links_of(const struct node *n)
{
    return get16(n->raw + I_LINKS);
}

static int link_up(struct volume *v, struct node *n)
{
    uint32_t links = links_of(n);
    if (is_dir(n)) {
        if (links == 1)
            return 0;                   /* counted no more */
        if (links + 1 >= LINK_MAX) {
            if (!(v->ro_compat & RO_COMPAT_DIR_NLINK)) {
                v->ro_compat |= RO_COMPAT_DIR_NLINK;
                v->sb_dirty = true;
            }
            ext4_inode_set_links(n, 1);
            return 0;
        }
    } else if (links >= LINK_MAX) {
        return -EMLINK;
    }
    ext4_inode_set_links(n, links + 1);
    return 0;
}

static void link_down(struct node *n)
{
    uint32_t links = links_of(n);
    if (is_dir(n) && links <= 2)
        return;
    if (links > 0)
        ext4_inode_set_links(n, links - 1);
}

/* ------------------------------------------- inline data, extents -- */

/*
 * Take the "system.data" attribute (inline data past the first 60 bytes)
 * out of the attributes kept in the inode. Entries are packed from the
 * front; values from the back, each 4-byte aligned. Removing one closes
 * both gaps.
 *
 * ext4_inline_attribute checks the entries only up to "system.data"; the
 * ones after it come from the disk unchecked, and the moves below use
 * every entry's place and its value's size rounded up to 4. So the whole
 * list is checked first (audit 9, K1001): each entry's header and name
 * inside the inode, its value (rounded up) inside the value area, and the
 * end mark inside the inode too. -EIO, nothing changed, if any is not.
 * With check_only, nothing is changed either way: the callers check before
 * they allocate anything, so a damaged inode costs no blocks.
 */
int ext4_inline_attribute_remove(const struct volume *v, uint8_t *raw, bool check_only)
{
    const uint8_t *value;
    uint32_t size, p;
    int err = ext4_inline_attribute(v, raw, &value, &size, &p);
    if (err < 0)
        return err;
    if (p == 0)
        return 0;
    uint32_t start = GOOD_OLD_INODE_SIZE + get16(raw + I_EXTRA_ISIZE);
    uint32_t first = start + 4, end = v->inode_size;
    uint32_t length = (16u + raw[p] + 3) & ~3u;
    uint32_t offset = get16(raw + p + 2), size4 = (get32(raw + p + 8) + 3) & ~3u;

    /* The other entries; where the list ends. Checked, all of them. */
    uint32_t others = 0, list_end = 0, lowest = end - first;
    for (uint32_t q = first; q + 4 <= end;) {
        if (get32(raw + q) == 0) {
            list_end = q;
            break;
        }
        uint32_t entry = (16u + raw[q] + 3) & ~3u;
        if (q + 16 > end || entry > end - q)
            return -EIO;
        uint32_t at = get16(raw + q + 2), bytes = get32(raw + q + 8);
        uint32_t bytes4 = bytes > end ? end : (bytes + 3) & ~3u;
        if (get32(raw + q + 4) == 0 && bytes != 0 &&
            (at > end - first || bytes4 > end - first - at))
            return -EIO;                /* a value past the inode's end */
        if (q != p) {
            others++;
            if (bytes != 0 && at < lowest)
                lowest = at;
        }
        q += entry;
    }
    if (list_end == 0 || list_end + 4 > end)
        return -EIO;                    /* no end mark inside the inode */
    if (check_only)
        return 0;
    if (others == 0) {
        memset(raw + start, 0, end - start);
        return 0;
    }
    /* The values below this one (lower offsets) move up over it. */
    if (size4 > 0 && lowest < offset) {
        memmove(raw + first + lowest + size4, raw + first + lowest, offset - lowest);
        memset(raw + first + lowest, 0, size4);
        for (uint32_t q = first; q < list_end; q += (16u + raw[q] + 3) & ~3u)
            if (q != p && get32(raw + q + 8) != 0 && get16(raw + q + 2) < offset)
                put16(raw + q + 2, (uint16_t)(get16(raw + q + 2) + size4));
    } else if (size4 > 0) {
        memset(raw + first + offset, 0, size4);
    }
    /* The entry itself: the ones after it (and the end mark) move down. */
    memmove(raw + p, raw + p + length, list_end + 4 - (p + length));
    memset(raw + list_end + 4 - length, 0, length);
    return 0;
}

/* An empty extent tree in the inode. */
static void extent_root_init(struct node *n)
{
    memset(n->iblock, 0, I_BLOCK_SIZE);
    put16(n->iblock, EXTENT_MAGIC);
    put16(n->iblock + 4, 4);
}

static void set_flags(struct node *n, uint32_t flags)
{
    n->flags = flags;
    put32(n->raw + I_FLAGS, flags);
}

/* Seal a folder block: its checksum tail (metadata_csum only). */
void ext4_dir_seal(struct volume *v, struct node *dir, uint8_t *b)
{
    if (!v->csum)
        return;
    uint8_t *t = b + v->block_size - DIRENT_TAIL_SIZE;
    memset(t, 0, DIRENT_TAIL_SIZE);
    put16(t + 4, DIRENT_TAIL_SIZE);
    t[7] = DIRENT_TAIL_TYPE;
    put32(t + 8, crc32c_raw(dir->csum_seed, b, v->block_size - DIRENT_TAIL_SIZE));
}

uint32_t ext4_dir_end(const struct volume *v)
{
    return v->block_size - (v->csum ? DIRENT_TAIL_SIZE : 0);
}

void ext4_dir_put_entry(struct volume *v, uint8_t *e, uint32_t ino, uint32_t length,
                        const char *name, size_t name_length, uint8_t type)
{
    put32(e, ino);
    ext4_set_record_length(v, e, length);
    e[6] = (uint8_t)name_length;
    e[7] = type;
    memcpy(e + DIRENT_HEADER, name, name_length);
}

/* A block for a file's logical block `lblk`, near the file's other ones. */
static int block_near(struct volume *v, struct node *n, uint64_t lblk, uint64_t want,
                      uint64_t *start, uint64_t *count)
{
    uint64_t goal = 0;
    struct mapping m;
    if (lblk > 0 && ext4_map_block(v, n, lblk - 1, &m) == 0 && !m.zero)
        goal = m.physical + 1;
    else if (v->group != NULL)
        goal = ext4_group_first(v, (n->ino - 1) / v->inodes_per_group);
    return ext4_alloc_blocks(v, goal, want, start, count);
}

/* An inline file's bytes move into a block of their own. */
static int inline_file_to_extents(struct volume *v, struct node *n)
{
    uint64_t size = n->size;
    uint8_t *copy = kzalloc(v->block_size);
    if (copy == NULL)
        return -ENOMEM;
    if (size > v->block_size) {
        kfree(copy);
        return -EIO;
    }
    memcpy(copy, n->inline_data, (size_t)size);
    int err = ext4_inline_attribute_remove(v, n->raw, true);
    if (err == 0)
        err = need_space(v, size > 0 ? 1 : 0, 0);
    if (err == 0)
        err = ext4_tx_room(v, 16);
    uint64_t block = 0, got;
    if (err == 0 && size > 0)
        err = block_near(v, n, 0, 1, &block, &got);
    if (err == 0 && size > 0)
        err = data_write(v, block, 1, copy);
    kfree(copy);
    if (err == 0)
        err = ext4_inline_attribute_remove(v, n->raw, false);
    if (err < 0)
        return err;
    extent_root_init(n);
    set_flags(n, (n->flags & ~FL_INLINE_DATA) | FL_EXTENTS);
    kfree(n->inline_data);
    n->inline_data = NULL;
    n->inline_size = 0;
    if (size > 0) {
        err = ext4_extent_insert(v, n, 0, block, 1, false);
        if (err == 0)
            ext4_inode_add_blocks(v, n, 1);
    }
    if (err == 0)
        err = ext4_inode_store(v, n);
    if (err == 0)
        err = ext4_node_parse(v, n);
    if (err < 0)
        ext4_fail(v, "moving a small file out of its inode failed");
    return err;
}

/* An inline folder's entries move into a block: ".", "..", then each
 * entry of the two areas (in the inode, then system.data). */
static int inline_dir_to_extents(struct volume *v, struct node *n)
{
    uint32_t bs = v->block_size, end = ext4_dir_end(v);
    uint8_t *b = kzalloc(bs);
    if (b == NULL)
        return -ENOMEM;
    uint32_t parent = get32(n->iblock);
    ext4_dir_put_entry(v, b, n->ino, 12, ".", 1, FT_DIR);
    ext4_dir_put_entry(v, b + 12, parent, end - 12, "..", 2, FT_DIR);
    uint8_t *last = b + 12;
    uint32_t at = 24;
    int err = ext4_inline_attribute_remove(v, n->raw, true);
    uint32_t split_at = I_BLOCK_SIZE - 4;
    for (int area = 0; area < 2 && err == 0; area++) {
        uint32_t base = area == 0 ? 0 : split_at;
        uint32_t size = area == 0 ? split_at : (uint32_t)n->inline_size - split_at;
        if (n->inline_size < split_at)
            size = area == 0 ? (uint32_t)n->inline_size : 0;
        const uint8_t *a = n->inline_data + base;
        for (uint32_t p = 0; p < size && err == 0;) {
            const uint8_t *e = a + p;
            uint32_t length = size - p >= DIRENT_HEADER ? ext4_record_length(v, e) : 0;
            if (length < DIRENT_HEADER || length % 4 != 0 || length > size - p ||
                length < entry_size(e[6])) {
                err = -EIO;
                break;
            }
            if (get32(e) != 0 && e[6] > 0) {
                uint32_t need = entry_size(e[6]);
                if (at + need > end) {
                    err = -EIO;
                    break;
                }
                ext4_set_record_length(v, last, (uint32_t)(b + at - last));
                ext4_dir_put_entry(v, b + at, get32(e), end - at, (const char *)e + DIRENT_HEADER, e[6],
                          e[7]);
                last = b + at;
                at += need;
            }
            p += length;
        }
    }
    if (err == 0)
        err = need_space(v, 1, 0);
    if (err == 0)
        err = ext4_tx_room(v, 16);
    uint64_t block = 0, got;
    if (err == 0)
        err = block_near(v, n, 0, 1, &block, &got);
    uint8_t *dst;
    if (err == 0) {
        err = ext4_meta_fresh(v, block, &dst);
        if (err == 0) {
            memcpy(dst, b, bs);
            ext4_dir_seal(v, n, dst);
        }
    }
    kfree(b);
    if (err == 0)
        err = ext4_inline_attribute_remove(v, n->raw, false);
    if (err < 0)
        return err;
    extent_root_init(n);
    set_flags(n, (n->flags & ~FL_INLINE_DATA) | FL_EXTENTS);
    kfree(n->inline_data);
    n->inline_data = NULL;
    n->inline_size = 0;
    err = ext4_extent_insert(v, n, 0, block, 1, false);
    if (err == 0) {
        ext4_inode_add_blocks(v, n, 1);
        ext4_inode_set_size(v, n, bs);
        err = ext4_inode_store(v, n);
    }
    if (err == 0)
        err = ext4_node_parse(v, n);
    if (err < 0)
        ext4_fail(v, "moving a small folder out of its inode failed");
    return err;
}

/* ------------------------------------------------------- folders -- */

/*
 * The htree index goes: INDEX_FL is cleared, the root block keeps "." and
 * ".." (which now spans the block), each inner index block becomes one
 * empty entry. The entries themselves are in the leaf blocks already.
 */
static int drop_htree(struct volume *v, struct node *dir)
{
    uint32_t bs = v->block_size, end = ext4_dir_end(v);
    uint64_t blocks = dir->size / bs;
    uint8_t *scratch = kmalloc(bs);
    if (scratch == NULL)
        return -ENOMEM;
    /* Pass 1: which blocks are index blocks (a few per thousand). */
    uint32_t index_blocks = 0;
    int err = 0;
    for (int pass = 0; pass < 2 && err == 0; pass++) {
        if (pass == 1) {
            if (index_blocks + 16 > v->tx.limit)
                err = -EROFS;           /* an index too big to drop at once */
            else
                err = ext4_tx_room(v, index_blocks + 16);
        }
        for (uint64_t lblk = 0; lblk < blocks && err == 0; lblk++) {
            struct mapping m;
            err = ext4_map_block(v, dir, lblk, &m);
            if (err < 0 || m.zero)
                continue;
            err = ext4_meta_read(v, m.physical, scratch);
            if (err < 0)
                break;
            bool root = lblk == 0;
            bool inner = !root && get32(scratch) == 0 && ext4_record_length(v, scratch) == bs;
            if (!root && !inner)
                continue;
            if (pass == 0) {
                index_blocks++;
                continue;
            }
            uint8_t *b;
            err = ext4_meta_write(v, m.physical, &b);
            if (err < 0)
                break;
            if (root) {
                if (get32(b) != dir->ino || b[6] != 1 || ext4_record_length(v, b) != 12) {
                    err = -EIO;
                    break;
                }
                memset(b + 24, 0, bs - 24);
                ext4_set_record_length(v, b + 12, end - 12);
            } else {
                memset(b, 0, bs);
                ext4_set_record_length(v, b, end);
            }
            ext4_dir_seal(v, dir, b);
        }
    }
    kfree(scratch);
    if (err < 0)
        return err;
    set_flags(dir, dir->flags & ~FL_INDEX);
    ext4_node_uncache(dir);
    err = ext4_inode_store(v, dir);
    if (err < 0)
        ext4_fail(v, "dropping a folder's index failed");
    return err;
}

/* Make a folder ready to be changed: no inline data, and an htree only
 * if we can keep it (else it goes). */
static int dir_prepare(struct volume *v, struct node *dir)
{
    int err = may_change(dir);
    if (err == 0 && dir->inline_data != NULL)
        err = inline_dir_to_extents(v, dir);
    if (err == 0 && (dir->flags & FL_INDEX)) {
        err = ext4_dx_check(v, dir);
        if (err == EXT4_BAD_INDEX) {
            klog_info("ext4: %s: folder inode %u: an index Kovalen can't keep; dropped",
                      v->dev->name, dir->ino);
            err = drop_htree(v, dir);
        }
    }
    return err;
}

/* Folder block `lblk` in the transaction, checked; *b = NULL for a hole. */
int ext4_dir_leaf_write(struct volume *v, struct node *dir, uint64_t lblk, uint8_t **b)
{
    struct mapping m;
    *b = NULL;
    int err = ext4_map_block(v, dir, lblk, &m);
    if (err < 0 || m.zero)
        return err;
    err = ext4_meta_write(v, m.physical, b);
    if (err < 0)
        return err;
    if (v->csum) {
        const uint8_t *t = *b + v->block_size - DIRENT_TAIL_SIZE;
        if (get32(t) != 0 || get16(t + 4) != DIRENT_TAIL_SIZE || t[7] != DIRENT_TAIL_TYPE ||
            csum_wrong(crc32c_raw(dir->csum_seed, *b, v->block_size - DIRENT_TAIL_SIZE) ==
                       get32(t + 8)))
            return -EIO;
    }
    return 0;
}

/* Check one entry of a block (as the reader does). */
bool ext4_dir_entry_ok(const struct volume *v, const uint8_t *e, uint32_t at, uint32_t end)
{
    if (end - at < DIRENT_HEADER)
        return false;
    uint32_t length = ext4_record_length(v, e);
    return length >= DIRENT_MIN && length % 4 == 0 && length <= end - at &&
           length >= entry_size(e[6]) && get32(e) <= v->inodes_count;
}

/* One more block at the folder's end (zeroed, in the transaction). The
 * space was checked by the operation (need_space). */
int ext4_dir_append(struct volume *v, struct node *dir, uint64_t *lblk, uint8_t **b)
{
    uint64_t blocks = dir->size / v->block_size;
    if (!(dir->flags & FL_EXTENTS))
        return -EROFS;                  /* growing a block-mapped folder: not done */
    if (blocks >= MAX_LBLK)
        return -ENOSPC;
    uint64_t block, got;
    int err = block_near(v, dir, blocks, 1, &block, &got);
    if (err < 0)
        return err;
    err = ext4_meta_fresh(v, block, b);
    if (err == 0)
        err = ext4_extent_insert(v, dir, (uint32_t)blocks, block, 1, false);
    if (err == 0) {
        ext4_inode_add_blocks(v, dir, 1);
        ext4_inode_set_size(v, dir, (blocks + 1) * v->block_size);
        err = ext4_inode_store(v, dir);
    }
    ext4_node_uncache(dir);
    *lblk = blocks;
    return err;
}

/*
 * Find `name` in a (prepared) folder: the block, the entry's place and
 * the one before it in the block (UINT32_MAX: it is the first). "." and
 * ".." are found too (but not in an indexed folder: see dir_set).
 */
static int dir_find(struct volume *v, struct node *dir, const char *name, size_t length,
                    struct dir_place *out)
{
    if (dir->flags & FL_INDEX)
        return ext4_dx_find(v, dir, name, length, out);
    uint64_t blocks = dir->size / v->block_size;
    uint32_t end = ext4_dir_end(v);
    for (uint64_t lblk = 0; lblk < blocks; lblk++) {
        uint8_t *b;
        int err = ext4_dir_leaf_write(v, dir, lblk, &b);
        if (err < 0)
            return err;
        if (b == NULL)
            continue;
        uint32_t before = UINT32_MAX;
        for (uint32_t at = 0; at < end;) {
            uint8_t *e = b + at;
            if (!ext4_dir_entry_ok(v, e, at, end))
                return -EIO;
            if (get32(e) != 0 && e[6] == length && memcmp(e + DIRENT_HEADER, name, length) == 0) {
                *out = (struct dir_place){ b, lblk, at, before };
                return 0;
            }
            before = at;
            at += ext4_record_length(v, e);
        }
    }
    return -ENOENT;
}

/* Before a change that adds `name` to a (prepared) folder: will it fit?
 * Only an index as deep as Linux allows, with the leaf full, says no. */
static int dir_room(struct volume *v, struct node *dir, const char *name, size_t length)
{
    if (dir->flags & FL_INDEX)
        return ext4_dx_room(v, dir, name, length);
    return 0;
}

/* Add the entry `name` -> ino. The name must not be there already. */
static int dir_add(struct volume *v, struct node *dir, const char *name, size_t length,
                   uint32_t ino, uint8_t type)
{
    if (dir->flags & FL_INDEX)
        return ext4_dx_add(v, dir, name, length, ino, type);
    uint32_t bs = v->block_size, end = ext4_dir_end(v), need = entry_size((uint32_t)length);
    uint64_t blocks = dir->size / bs;
    for (uint64_t lblk = 0; lblk < blocks; lblk++) {
        uint8_t *b;
        int err = ext4_dir_leaf_write(v, dir, lblk, &b);
        if (err < 0)
            return err;
        if (b == NULL)
            continue;
        for (uint32_t at = 0; at < end;) {
            uint8_t *e = b + at;
            if (!ext4_dir_entry_ok(v, e, at, end))
                return -EIO;
            uint32_t record = ext4_record_length(v, e);
            uint32_t used = get32(e) != 0 ? entry_size(e[6]) : 0;
            if (record - used >= need) {
                if (used > 0) {
                    ext4_set_record_length(v, e, used);
                    e += used;
                }
                memset(e, 0, record - used);
                ext4_dir_put_entry(v, e, ino, record - used, name, length, type);
                ext4_dir_seal(v, dir, b);
                ext4_node_uncache(dir);
                return 0;
            }
            at += record;
        }
    }
    /* No room. A folder of one block gets an index, as on Linux (when
     * the volume has dir_index); then the name goes in through it. */
    if (blocks == 1 && (v->compat & COMPAT_DIR_INDEX) && (dir->flags & FL_EXTENTS) &&
        !(dir->flags & FL_CASEFOLD)) {
        int err = ext4_dx_make_index(v, dir);
        if (err == 0)
            err = ext4_dx_add(v, dir, name, length, ino, type);
        return err;
    }
    /* Else one more block. */
    uint64_t lblk;
    uint8_t *b;
    int err = ext4_dir_append(v, dir, &lblk, &b);
    if (err == 0) {
        ext4_dir_put_entry(v, b, ino, end, name, length, type);
        ext4_dir_seal(v, dir, b);
    }
    ext4_node_uncache(dir);
    return err;
}

/* Remove the entry `name`; its inode number in *ino. */
static int dir_remove(struct volume *v, struct node *dir, const char *name, size_t length)
{
    struct dir_place p;
    int err = dir_find(v, dir, name, length, &p);
    if (err < 0)
        return err;
    uint8_t *e = p.b + p.at;
    if (p.before != UINT32_MAX) {
        /* The entry before swallows it. */
        uint8_t *prev = p.b + p.before;
        ext4_set_record_length(v, prev, ext4_record_length(v, prev) + ext4_record_length(v, e));
        memset(e, 0, DIRENT_HEADER + e[6]);
    } else {
        put32(e, 0);                    /* the first of a block: just unused */
    }
    ext4_dir_seal(v, dir, p.b);
    ext4_node_uncache(dir);
    return 0;
}

/* Point the entry `name` at another inode. */
static int dir_set(struct volume *v, struct node *dir, const char *name, size_t length,
                   uint32_t ino, uint8_t type)
{
    if ((dir->flags & FL_INDEX) && length == 2 && memcmp(name, "..", 2) == 0)
        return ext4_dx_set_parent(v, dir, ino);     /* in the index root */
    struct dir_place p;
    int err = dir_find(v, dir, name, length, &p);
    if (err < 0)
        return err;
    put32(p.b + p.at, ino);
    p.b[p.at + 7] = type;
    ext4_dir_seal(v, dir, p.b);
    ext4_node_uncache(dir);
    return 0;
}

/* Has the folder any entry but "." and ".."? */
static int dir_has_entries(struct volume *v, struct node *dir)
{
    struct dirent *e = kmalloc(sizeof *e);
    if (e == NULL)
        return -ENOMEM;
    uint64_t position = 0;
    int r = ext4_dir_next(v, dir, &position, e);
    kfree(e);
    return r;
}

/* Times of a folder whose entries changed. */
static int dir_touch(struct volume *v, struct node *dir)
{
    ext4_inode_touch(v, dir, TOUCH_M | TOUCH_C);
    return ext4_inode_store(v, dir);
}

/* -------------------------------------------------------- inodes -- */

/* A new inode of `mode` (type and permissions), owned by the caller, in
 * the transaction; its node in *out. */
static int new_inode(struct volume *v, struct node *parent, uint16_t mode, struct node **out)
{
    bool dir = (mode & S_IFMT) == S_IFDIR;
    uint32_t ino;
    int err = ext4_alloc_inode(v, parent->ino, dir, &ino);
    if (err < 0)
        return err;
    struct node tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.ino = ino;
    tmp.raw = kzalloc(v->inode_size);
    if (tmp.raw == NULL)
        return -ENOMEM;
    uint8_t *raw = tmp.raw;
    tmp.iblock = raw + I_BLOCK;
    struct cred me = cred_current();
    put16(raw + I_MODE, mode);
    put16(raw + I_UID, (uint16_t)me.uid);
    put16(raw + I_UID_HIGH, (uint16_t)(me.uid >> 16));
    put16(raw + I_GID, (uint16_t)me.gid);
    put16(raw + I_GID_HIGH, (uint16_t)(me.gid >> 16));
    put16(raw + I_LINKS, dir ? 2 : 1);
    put32(raw + I_GENERATION, v->generation++);
    if (v->inode_size > GOOD_OLD_INODE_SIZE) {
        uint32_t extra = v->inode_size - GOOD_OLD_INODE_SIZE;
        put16(raw + I_EXTRA_ISIZE, (uint16_t)(extra < EXTRA_ISIZE_NEW ? extra : EXTRA_ISIZE_NEW));
    }
    if (dir || (mode & S_IFMT) == S_IFREG) {
        tmp.flags = FL_EXTENTS;
        put32(raw + I_FLAGS, FL_EXTENTS);
        extent_root_init(&tmp);
    }
    ext4_inode_touch(v, &tmp, TOUCH_A | TOUCH_C | TOUCH_M | TOUCH_CR);
    err = ext4_inode_store(v, &tmp);
    kfree(raw);
    if (err == 0)
        err = ext4_node_get(v, ino, out);
    return err;
}

/* -------------------------------------------------------- writing -- */

/* Ready a regular file to have its blocks changed. */
static int file_prepare(struct volume *v, struct node *n)
{
    int err = may_change(n);
    if (err < 0)
        return err;
    if (n->inline_data != NULL)
        return inline_file_to_extents(v, n);
    if (!(n->flags & FL_EXTENTS))
        return -EROFS;                  /* block-mapped: read-only (see above) */
    return 0;
}

/* Zeros from byte `size` to the end of its block (if it is written):
 * what lies past the end of a file must read as zeros when it grows. */
static int zero_tail(struct volume *v, struct node *n, uint64_t size)
{
    uint32_t bs = v->block_size, within = (uint32_t)(size % bs);
    if (within == 0)
        return 0;
    struct mapping m;
    int err = ext4_map_block(v, n, size / bs, &m);
    if (err < 0 || m.zero)
        return err;
    uint8_t *b = kmalloc(bs);
    if (b == NULL)
        return -ENOMEM;
    err = ext4_read_blocks(v, m.physical, 1, b);
    if (err == 0) {
        memset(b + within, 0, bs - within);
        err = data_write(v, m.physical, 1, b);
    }
    kfree(b);
    return err;
}

/*
 * Write the part of [offset, offset + size) of `buffer` that falls in the
 * file's blocks lblk .. lblk + count - 1, which are physical blocks from
 * `physical` on. `fresh`: the blocks hold nothing yet (new, or set aside
 * and uninitialised), so what the write doesn't cover becomes zeros.
 */
static int write_run(struct volume *v, uint64_t physical, uint64_t lblk, uint64_t count,
                     bool fresh, uint64_t offset, const uint8_t *buffer, size_t size)
{
    uint32_t bs = v->block_size;
    uint8_t *staging = NULL;
    int err = 0;
    uint64_t i = 0;
    while (i < count && err == 0) {
        uint64_t block_start = (lblk + i) * bs;
        uint64_t from = offset > block_start ? offset : block_start;
        uint64_t to = offset + size < block_start + bs ? offset + size : block_start + bs;
        if (from == block_start && to == block_start + bs) {
            /* Whole blocks: straight from the buffer, as many as follow. */
            uint64_t run = 1;
            while (i + run < count && (lblk + i + run + 1) * bs <= offset + size && run < 256)
                run++;
            err = data_write(v, physical + i, run, buffer + (block_start - offset));
            i += run;
            continue;
        }
        if (staging == NULL && (staging = kmalloc(bs)) == NULL)
            return -ENOMEM;
        if (fresh)
            memset(staging, 0, bs);
        else
            err = ext4_read_blocks(v, physical + i, 1, staging);
        if (err == 0) {
            memcpy(staging + (from - block_start), buffer + (from - offset), (size_t)(to - from));
            err = data_write(v, physical + i, 1, staging);
        }
        i++;
    }
    kfree(staging);
    return err;
}

long ext4_w_write(struct vfs_file *file, uint64_t offset, const void *buffer, size_t size)
{
    struct volume *v = volume_of(file->fs);
    struct node *n = file->node;
    if (is_dir(n))
        return -EISDIR;
    if (!is_file(n))
        return -EINVAL;
    if (size == 0)
        return 0;
    uint32_t bs = v->block_size;
    uint64_t max = (MAX_LBLK + 1) * bs;
    if (offset >= max)
        return -EFBIG;
    if (size > max - offset)
        size = (size_t)(max - offset);
    if (size > INT64_MAX)
        size = INT64_MAX;
    int err = file_prepare(v, n);
    if (err < 0)
        return err;
    /* Bytes may change in place before anything of the inode does: once
     * a block may have been written, the inode is stored at the end even
     * if nothing counts as done, so its change count (i_version) says so. */
    bool touched = offset > n->size;
    if (offset > n->size)
        err = zero_tail(v, n, n->size);
    const uint8_t *data = buffer;
    size_t done = 0;
    uint64_t last = (offset + size - 1) / bs;
    while (err == 0 && done < size) {
        uint64_t at = offset + done;
        uint64_t lblk = at / bs;
        err = ext4_tx_room(v, 16 + 2 * EXTENT_MAX_DEPTH);
        if (err < 0)
            break;
        struct mapping m;
        err = ext4_map_block(v, n, lblk, &m);
        if (err < 0)
            break;
        uint64_t want = last - lblk + 1;
        if (want > m.count)
            want = m.count;
        if (want > 2048)
            want = 2048;                /* one step: at most 8 MiB with 4 KiB blocks */
        uint64_t physical = m.physical;
        bool fresh = m.zero;
        if (m.zero && !m.uninit) {
            /* A hole: new blocks (and room for the extent tree to grow). */
            err = reclaim(v, want + EXTENT_MAX_DEPTH + 1);
            if (err == 0)
                err = need_space(v, 1 + EXTENT_MAX_DEPTH + 1, 0);
            uint64_t got = 0;
            if (err == 0)
                err = block_near(v, n, lblk, want, &physical, &got);
            if (err < 0)
                break;
            want = got;
        }
        uint64_t end = (lblk + want) * bs;
        if (end > offset + size)
            end = offset + size;
        touched = true;
        err = write_run(v, physical, lblk, want, fresh, offset, data, size);
        if (err == 0 && m.zero && !m.uninit) {
            err = ext4_extent_insert(v, n, (uint32_t)lblk, physical, (uint32_t)want, false);
            if (err == 0)
                ext4_inode_add_blocks(v, n, (int64_t)want);
            else if (err == -ENOSPC || err == -EFBIG)
                ext4_free_blocks(v, physical, want, false);
        } else if (err == 0 && m.uninit) {
            err = ext4_extent_mark_init(v, n, (uint32_t)lblk, (uint32_t)want);
        }
        if (err < 0)
            break;
        done = (size_t)(end - offset);
        if (offset + done > n->size)
            ext4_inode_set_size(v, n, offset + done);
    }
    if (done > 0 || touched) {
        ext4_inode_touch(v, n, TOUCH_M | TOUCH_C);
        int store = ext4_inode_store(v, n);
        if (store < 0) {
            ext4_fail(v, "storing a file's inode failed");
            return store;
        }
    }
    if (err < 0 && err != -ENOSPC && err != -EFBIG && err != -ENOMEM)
        ext4_fail(v, "writing a file failed");
    if (done > 0 && (err == -ENOSPC || err == -EFBIG))
        return (long)done;              /* a short write: the rest didn't fit */
    return err < 0 ? err : (long)done;
}

/* Set a file's size: longer (the new part reads as zeros: a hole) or
 * shorter (the blocks past it are freed, crash-safely). */
static int set_file_size(struct volume *v, struct node *n, uint64_t size)
{
    if (size == n->size)
        return 0;
    uint32_t bs = v->block_size;
    if (size > (MAX_LBLK + 1) * bs)
        return -EFBIG;
    int err = ext4_tx_room(v, 16);
    if (err < 0)
        return err;
    if (size > n->size) {
        err = zero_tail(v, n, n->size);
        if (err == 0) {
            ext4_inode_set_size(v, n, size);
            ext4_inode_touch(v, n, TOUCH_M | TOUCH_C);
            err = ext4_inode_store(v, n);
        }
        return err;
    }
    /* Shorter: on the orphan list in the same transaction as the new
     * size, so a crash part way is finished at the next mount. */
    bool was_orphan = n->orphan;
    err = ext4_orphan_add(v, n);
    if (err == 0) {
        ext4_inode_set_size(v, n, size);
        ext4_inode_touch(v, n, TOUCH_M | TOUCH_C);
        err = ext4_inode_store(v, n);
    }
    if (err == 0)
        err = zero_tail(v, n, size);
    if (err == 0)
        err = ext4_cut_blocks(v, n, size);
    if (err == 0 && !was_orphan)
        err = ext4_orphan_remove(v, n);
    return err;
}

int ext4_w_truncate(struct vfs_file *file, uint64_t size)
{
    struct volume *v = volume_of(file->fs);
    struct node *n = file->node;
    if (is_dir(n))
        return -EISDIR;
    if (!is_file(n))
        return -EINVAL;
    int err = file_prepare(v, n);
    if (err == 0)
        err = set_file_size(v, n, size);
    if (err < 0 && err != -EFBIG && err != -ENOMEM && err != -EROFS)
        ext4_fail(v, "changing a file's size failed");
    return err;
}

/* ------------------------------------------------- names and nodes -- */

/* Create a file of `mode` at name in dir; its node in *out. */
static int create_file(struct volume *v, struct node *dir, const char *name, size_t length,
                       struct node **out)
{
    int err = dir_prepare(v, dir);
    if (err == 0)
        err = ext4_tx_room(v, 24 + 2 * EXTENT_MAX_DEPTH + DIR_ADD_TX);
    if (err == 0)
        err = need_space(v, 1 + DIR_ADD_BLOCKS, 1);
    if (err == 0)
        err = dir_room(v, dir, name, length);
    if (err < 0)
        return err;
    struct node *n = NULL;
    err = new_inode(v, dir, S_IFREG | 0644, &n);
    if (err == 0)
        err = dir_add(v, dir, name, length, n->ino, FT_REG);
    if (err == 0)
        err = dir_touch(v, dir);
    if (err < 0) {
        ext4_fail(v, "creating a file failed");
        ext4_node_put(v, n);
        return err;
    }
    *out = n;
    return 0;
}

int ext4_w_open(struct filesystem *fs, const char *path, unsigned flags, struct vfs_file *file)
{
    struct volume *v = volume_of(fs);
    struct node *n = NULL;
    int err = ext4_walk(v, path, &n);
    if (err == -ENOENT && (flags & FILE_CREATE)) {
        struct node *dir;
        const char *name;
        size_t length;
        err = open_parent(v, path, &dir, &name, &length);
        if (err < 0)
            return err;
        err = child(v, dir, name, length, &n);  /* walked: it isn't there */
        if (err == -ENOENT)
            err = create_file(v, dir, name, length, &n);
        else if (err == 0)
            err = -EEXIST;
        ext4_node_put(v, dir);
        if (err < 0) {
            ext4_node_put(v, n);
            return err;
        }
    } else if (err == 0 && (flags & FILE_CREATE) && (flags & FILE_EXCLUSIVE)) {
        err = -EEXIST;
    }
    if (err == 0) {
        if (is_link(n))
            err = -ELOOP;
        else if (is_dir(n))
            err = (flags & (FILE_WRITE | FILE_TRUNCATE | FILE_APPEND)) ? -EISDIR : 0;
        else if (!is_file(n))
            err = -EACCES;
        else if (flags & (FILE_WRITE | FILE_TRUNCATE | FILE_APPEND))
            err = file_prepare(v, n);
        else
            err = n->unreadable;
    }
    /* (FILE_TRUNCATE never reaches a driver: the VFS empties the file
     * with a truncate after the open - vfs_open.) */
    if (err < 0) {
        ext4_node_put(v, n);
        return err;
    }
    file->node = n;
    file->file_id = n->ino;
    file->type = is_dir(n) ? FILE_TYPE_DIR : FILE_TYPE_FILE;
    return 0;
}

int ext4_w_mkdir(struct filesystem *fs, const char *path)
{
    struct volume *v = volume_of(fs);
    struct node *dir, *n = NULL;
    const char *name;
    size_t length;
    int err = open_parent(v, path, &dir, &name, &length);
    if (err < 0)
        return err;
    err = child(v, dir, name, length, &n);
    if (err == 0) {
        ext4_node_put(v, n);
        ext4_node_put(v, dir);
        return -EEXIST;
    }
    /* (No -EMLINK for folders: past LINK_MAX the count becomes 1.) */
    if (err == -ENOENT)
        err = dir_prepare(v, dir);
    if (err == 0)
        err = ext4_tx_room(v, 32 + 2 * EXTENT_MAX_DEPTH + DIR_ADD_TX);
    if (err == 0)
        err = need_space(v, 2 + EXTENT_MAX_DEPTH + DIR_ADD_BLOCKS, 1);
    if (err == 0)
        err = dir_room(v, dir, name, length);
    if (err < 0) {
        ext4_node_put(v, dir);
        return err;
    }
    uint32_t bs = v->block_size, end = ext4_dir_end(v);
    err = new_inode(v, dir, S_IFDIR | 0755, &n);
    uint64_t block = 0, got;
    if (err == 0)
        err = block_near(v, n, 0, 1, &block, &got);
    uint8_t *b;
    if (err == 0)
        err = ext4_meta_fresh(v, block, &b);
    if (err == 0) {
        ext4_dir_put_entry(v, b, n->ino, 12, ".", 1, FT_DIR);
        ext4_dir_put_entry(v, b + 12, dir->ino, end - 12, "..", 2, FT_DIR);
        ext4_dir_seal(v, n, b);
        err = ext4_extent_insert(v, n, 0, block, 1, false);
    }
    if (err == 0) {
        ext4_inode_add_blocks(v, n, 1);
        ext4_inode_set_size(v, n, bs);
        err = ext4_inode_store(v, n);
    }
    if (err == 0)
        err = dir_add(v, dir, name, length, n->ino, FT_DIR);
    if (err == 0)
        err = link_up(v, dir);
    if (err == 0)
        err = dir_touch(v, dir);
    if (err < 0)
        ext4_fail(v, "making a folder failed");
    ext4_node_put(v, n);
    ext4_node_put(v, dir);
    return err;
}

/* Remove a name of a file (want_dir false) or an empty folder. */
static int remove_name(struct filesystem *fs, const char *path, bool want_dir)
{
    struct volume *v = volume_of(fs);
    struct node *dir, *n = NULL;
    const char *name;
    size_t length;
    int err = open_parent(v, path, &dir, &name, &length);
    if (err < 0)
        return err;
    err = child(v, dir, name, length, &n);
    if (err == 0 && is_dir(n) != want_dir)
        err = want_dir ? -ENOTDIR : -EISDIR;
    if (err == 0 && n->ino == ROOT_INODE)
        err = -EBUSY;
    if (err == 0 && (n->flags & (FL_IMMUTABLE | FL_APPEND_ONLY)))
        err = -EPERM;
    if (err == 0 && want_dir) {
        int r = dir_has_entries(v, n);
        err = r == 1 ? -ENOTEMPTY : r;
    }
    if (err == 0)
        err = dir_prepare(v, dir);
    if (err == 0)
        err = ext4_tx_room(v, 24);
    if (err < 0) {
        ext4_node_put(v, n);
        ext4_node_put(v, dir);
        return err;
    }
    err = dir_remove(v, dir, name, length);
    if (err == 0) {
        if (want_dir) {
            ext4_inode_set_links(n, 0);
            link_down(dir);             /* its ".." pointed here */
        } else {
            link_down(n);
        }
        ext4_inode_touch(v, n, TOUCH_C);
        /* No names left: an orphan until its last open goes (now, if
         * none) - so a crash before then frees it at the next mount. */
        if (links_of(n) == 0)
            err = ext4_orphan_add(v, n);
        if (err == 0)
            err = ext4_inode_store(v, n);
    }
    if (err == 0)
        err = dir_touch(v, dir);
    if (err < 0)
        ext4_fail(v, "removing a name failed");
    ext4_node_put(v, dir);
    ext4_node_put(v, n);                /* the last reference frees it */
    return err;
}

int ext4_w_unlink(struct filesystem *fs, const char *path)
{
    return remove_name(fs, path, false);
}

int ext4_w_rmdir(struct filesystem *fs, const char *path)
{
    return remove_name(fs, path, true);
}

/* A folder's parent, from its ".." entry: the second entry of block 0
 * (or, inline, the number before the entries). Only read. */
static int parent_of(struct volume *v, struct node *n, uint32_t *up)
{
    if (!is_dir(n))
        return -EIO;
    if (n->inline_data != NULL) {
        *up = get32(n->iblock);
        return 0;
    }
    struct mapping m;
    int err = ext4_map_block(v, n, 0, &m);
    if (err < 0)
        return err;
    if (m.zero)
        return -EIO;
    uint8_t *b = kmalloc(v->block_size);
    if (b == NULL)
        return -ENOMEM;
    err = ext4_meta_read(v, m.physical, b);
    uint32_t first = err == 0 ? ext4_record_length(v, b) : 0;
    if (err == 0 && (first < DIRENT_MIN || first + DIRENT_MIN > v->block_size ||
                     b[first + 6] != 2 || memcmp(b + first + DIRENT_HEADER, "..", 2) != 0))
        err = -EIO;
    if (err == 0)
        *up = get32(b + first);
    kfree(b);
    return err;
}

/* Is folder `inner` inside folder `outer` (or the same)? Walks up the
 * ".." entries from inner. */
static int inside(struct volume *v, struct node *outer, struct node *inner)
{
    uint32_t ino = inner->ino;
    for (uint32_t steps = 0; steps < 4096; steps++) {
        if (ino == outer->ino)
            return 1;
        if (ino == ROOT_INODE)
            return 0;
        struct node *n;
        int err = ext4_node_get(v, ino, &n);
        if (err < 0)
            return err;
        uint32_t up = 0;
        err = parent_of(v, n, &up);
        ext4_node_put(v, n);
        if (err < 0)
            return err;
        ino = up;
    }
    return -EIO;
}

int ext4_w_rename(struct filesystem *fs, const char *from, const char *to)
{
    struct volume *v = volume_of(fs);
    struct node *sdir = NULL, *ddir = NULL, *n = NULL, *old = NULL;
    const char *sname, *dname;
    size_t slength, dlength;
    bool moving_dir = false;
    uint8_t type;
    int err = open_parent(v, from, &sdir, &sname, &slength);
    if (err == 0)
        err = open_parent(v, to, &ddir, &dname, &dlength);
    if (err == 0)
        err = child(v, sdir, sname, slength, &n);
    if (err == 0)
        err = may_change(n) == -EPERM ? -EPERM : 0;
    if (err == 0) {
        err = child(v, ddir, dname, dlength, &old);
        if (err == -ENOENT)
            err = 0;
    }
    if (err == 0 && old != NULL) {
        if (old == n)
            goto done;                  /* two names of one file: nothing to do */
        if (is_dir(n) && !is_dir(old))
            err = -ENOTDIR;
        else if (!is_dir(n) && is_dir(old))
            err = -EISDIR;
        else if (is_dir(old)) {
            int r = dir_has_entries(v, old);
            err = r == 1 ? -ENOTEMPTY : r;
        }
        if (err == 0 && (old->flags & (FL_IMMUTABLE | FL_APPEND_ONLY)))
            err = -EPERM;
    }
    moving_dir = err == 0 && is_dir(n) && sdir != ddir;
    if (moving_dir) {
        int r = inside(v, n, ddir);     /* a folder can't go inside itself */
        err = r == 1 ? -EINVAL : r;
    }
    if (err == 0)
        err = dir_prepare(v, sdir);
    if (err == 0)
        err = dir_prepare(v, ddir);
    if (err == 0 && moving_dir)
        err = dir_prepare(v, n);
    if (err == 0)
        err = ext4_tx_room(v, 48 + 2 * EXTENT_MAX_DEPTH + DIR_ADD_TX);
    if (err == 0 && old == NULL)
        err = need_space(v, DIR_ADD_BLOCKS, 0);
    if (err == 0 && old == NULL)
        err = dir_room(v, ddir, dname, dlength);
    if (err < 0)
        goto done;

    /* The change, in one transaction: the new name first, then the old
     * one goes, then ".." and the link counts. */
    type = file_type(n->mode);
    if (old != NULL)
        err = dir_set(v, ddir, dname, dlength, n->ino, type);
    else
        err = dir_add(v, ddir, dname, dlength, n->ino, type);
    if (err == 0)
        err = dir_remove(v, sdir, sname, slength);
    if (err == 0 && moving_dir) {
        err = dir_set(v, n, "..", 2, ddir->ino, FT_DIR);
        if (err == 0) {
            link_down(sdir);
            if (old == NULL)
                err = link_up(v, ddir);
        }
    } else if (err == 0 && is_dir(n) && old != NULL) {
        link_down(ddir);                /* the replaced folder's ".." */
    }
    if (err == 0 && old != NULL) {
        if (is_dir(old))
            ext4_inode_set_links(old, 0);
        else
            link_down(old);
        ext4_inode_touch(v, old, TOUCH_C);
        if (links_of(old) == 0)
            err = ext4_orphan_add(v, old);
        if (err == 0)
            err = ext4_inode_store(v, old);
    }
    if (err == 0) {
        ext4_inode_touch(v, n, TOUCH_C);
        err = ext4_inode_store(v, n);
    }
    if (err == 0)
        err = dir_touch(v, sdir);
    if (err == 0 && ddir != sdir)
        err = dir_touch(v, ddir);
    if (err < 0)
        ext4_fail(v, "renaming failed");
done:
    ext4_node_put(v, old);              /* a replaced file with no names goes */
    ext4_node_put(v, n);
    ext4_node_put(v, ddir);
    ext4_node_put(v, sdir);
    return err;
}

int ext4_w_link(struct filesystem *fs, const char *existing, const char *path)
{
    struct volume *v = volume_of(fs);
    struct node *n = NULL, *dir = NULL, *there = NULL;
    const char *name;
    size_t length;
    int err = ext4_walk(v, existing, &n);
    if (err == 0 && !is_file(n))
        err = is_dir(n) ? -EPERM : -EINVAL;
    if (err == 0 && (n->flags & (FL_IMMUTABLE | FL_APPEND_ONLY)))
        err = -EPERM;
    if (err == 0 && links_of(n) >= LINK_MAX)
        err = -EMLINK;
    if (err == 0)
        err = open_parent(v, path, &dir, &name, &length);
    if (err == 0) {
        err = child(v, dir, name, length, &there);
        err = err == 0 ? -EEXIST : err == -ENOENT ? 0 : err;
    }
    if (err == 0)
        err = dir_prepare(v, dir);
    if (err == 0)
        err = ext4_tx_room(v, 24 + 2 * EXTENT_MAX_DEPTH + DIR_ADD_TX);
    if (err == 0)
        err = need_space(v, DIR_ADD_BLOCKS, 0);
    if (err == 0)
        err = dir_room(v, dir, name, length);
    if (err == 0) {
        err = dir_add(v, dir, name, length, n->ino, FT_REG);
        if (err == 0)
            err = link_up(v, n);
        if (err == 0) {
            ext4_inode_touch(v, n, TOUCH_C);
            err = ext4_inode_store(v, n);
        }
        if (err == 0)
            err = dir_touch(v, dir);
        if (err < 0)
            ext4_fail(v, "adding a link failed");
    }
    ext4_node_put(v, there);
    ext4_node_put(v, dir);
    ext4_node_put(v, n);
    return err;
}

int ext4_w_symlink(struct filesystem *fs, const char *path, const char *target)
{
    struct volume *v = volume_of(fs);
    size_t size = strlen(target);
    if (size == 0)
        return -EINVAL;
    if (size >= SYMLINK_MAX || size >= v->block_size)
        return -ENAMETOOLONG;
    struct node *dir, *n = NULL;
    const char *name;
    size_t length;
    int err = open_parent(v, path, &dir, &name, &length);
    if (err < 0)
        return err;
    err = child(v, dir, name, length, &n);
    if (err == 0) {
        ext4_node_put(v, n);
        ext4_node_put(v, dir);
        return -EEXIST;
    }
    if (err == -ENOENT)
        err = dir_prepare(v, dir);
    if (err == 0)
        err = ext4_tx_room(v, 32 + 2 * EXTENT_MAX_DEPTH + DIR_ADD_TX);
    if (err == 0)
        err = need_space(v, 2 + EXTENT_MAX_DEPTH + DIR_ADD_BLOCKS, 1);
    if (err == 0)
        err = dir_room(v, dir, name, length);
    if (err < 0) {
        ext4_node_put(v, dir);
        return err;
    }
    n = NULL;
    err = new_inode(v, dir, S_IFLNK | 0777, &n);
    if (err == 0 && size < I_BLOCK_SIZE) {
        /* A fast link: the text in the inode itself. */
        memcpy(n->iblock, target, size);
    } else if (err == 0) {
        /* In a block of its own, written as data (as Linux does). */
        uint8_t *b = kzalloc(v->block_size);
        uint64_t block = 0, got;
        err = b == NULL ? -ENOMEM : block_near(v, n, 0, 1, &block, &got);
        if (err == 0) {
            memcpy(b, target, size);
            err = data_write(v, block, 1, b);
        }
        kfree(b);
        if (err == 0) {
            extent_root_init(n);
            set_flags(n, n->flags | FL_EXTENTS);
            err = ext4_extent_insert(v, n, 0, block, 1, false);
        }
        if (err == 0)
            ext4_inode_add_blocks(v, n, 1);
    }
    if (err == 0) {
        ext4_inode_set_size(v, n, size);
        err = ext4_inode_store(v, n);
    }
    if (err == 0)
        err = ext4_node_parse(v, n);
    if (err == 0)
        err = dir_add(v, dir, name, length, n->ino, FT_SYMLINK);
    if (err == 0)
        err = dir_touch(v, dir);
    if (err < 0)
        ext4_fail(v, "making a link failed");
    ext4_node_put(v, n);
    ext4_node_put(v, dir);
    return err;
}

/* chmod and chown: the type bits stay; set-user-ID and set-group-ID go
 * (Kovalen has neither, and a new owner must not inherit them). */
static int change_inode(struct filesystem *fs, const char *path, bool set_mode, uint32_t mode,
                        uint32_t uid, uint32_t gid)
{
    struct volume *v = volume_of(fs);
    struct node *n;
    int err = ext4_walk(v, path, &n);
    if (err < 0)
        return err;
    if (n->flags & FL_IMMUTABLE)
        err = -EPERM;
    if (err == 0)
        err = ext4_tx_room(v, 8);
    if (err == 0) {
        uint16_t m = n->mode & ~(S_ISUID | S_ISGID);
        if (set_mode)
            m = (uint16_t)((n->mode & S_IFMT) | (mode & FILE_MODE_BITS));
        put16(n->raw + I_MODE, m);
        if (!set_mode) {
            put16(n->raw + I_UID, (uint16_t)uid);
            put16(n->raw + I_UID_HIGH, (uint16_t)(uid >> 16));
            put16(n->raw + I_GID, (uint16_t)gid);
            put16(n->raw + I_GID_HIGH, (uint16_t)(gid >> 16));
        }
        ext4_inode_touch(v, n, TOUCH_C);
        err = ext4_inode_store(v, n);
        if (err == 0)
            err = ext4_node_parse(v, n);
        if (err < 0)
            ext4_fail(v, "changing an inode failed");
    }
    ext4_node_put(v, n);
    return err;
}

int ext4_w_set_times(struct filesystem *fs, const char *path, struct node *open,
                     const struct file_times *in)
{
    struct volume *v = volume_of(fs);
    struct node *n = open;
    int err = 0;
    if (n != NULL)
        ext4_node_hold(n);
    else
        err = ext4_walk(v, path, &n);
    if (err < 0)
        return err;
    /* Inside the inode's own size: whether the high epoch bits are there. */
    bool extra = ext4_inode_fits(v, n->raw, I_MTIME_EXTRA, 4) &&
                 ext4_inode_fits(v, n->raw, I_ATIME_EXTRA, 4);
    if ((in->accessed_ns != FILE_TIME_OMIT && !ext4_time_fits(extra, in->accessed)) ||
        (in->modified_ns != FILE_TIME_OMIT && !ext4_time_fits(extra, in->modified)) ||
        !ext4_time_fits(extra, in->changed))
        err = -EINVAL;
    if (err == 0 && (n->flags & FL_IMMUTABLE))
        err = -EPERM;
    /* An append-only file's times may only move to now (as Linux): an
     * explicit time would rewrite its history, which append-only forbids
     * as it forbids rewriting its bytes. */
    if (err == 0 && (n->flags & FL_APPEND_ONLY) && in->kept != 0)
        err = -EPERM;
    if (err == 0)
        err = ext4_tx_room(v, 8);
    if (err == 0) {
        ext4_inode_set_times(v, n, in);
        err = ext4_inode_store(v, n);
        if (err < 0)
            ext4_fail(v, "setting an inode's times failed");
    }
    ext4_node_put(v, n);
    return err;
}

/* For tests (ext4.h): an inode's append-only flag on or off, as Linux's
 * chattr +a / -a would leave it (Kovalen itself never sets it). The
 * file system's lock held (vfs_with_filesystem). */
int ext4_test_set_append_only(struct filesystem *fs, const char *path, bool on)
{
    struct volume *v = volume_of(fs);
    if (!v->writable || v->failed)
        return -EROFS;
    struct node *n;
    int err = ext4_walk(v, path, &n);
    if (err < 0)
        return err;
    err = ext4_tx_room(v, 8);
    if (err == 0) {
        set_flags(n, on ? n->flags | FL_APPEND_ONLY : n->flags & ~FL_APPEND_ONLY);
        err = ext4_inode_store(v, n);
    }
    ext4_node_put(v, n);
    return err;
}

int ext4_w_chmod(struct filesystem *fs, const char *path, uint32_t mode)
{
    return change_inode(fs, path, true, mode, 0, 0);
}

int ext4_w_chown(struct filesystem *fs, const char *path, uint32_t uid, uint32_t gid)
{
    return change_inode(fs, path, false, 0, uid, gid);
}
