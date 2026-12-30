/*
 * ext4_alloc.c - giving blocks and inodes out and taking them back,
 * changing extent trees, and the orphan list. See ext4_internal.h.
 *
 * BITMAPS AND COUNTS
 * Each group has a block bitmap (bit n: block first + n is in use) and an
 * inode bitmap. The group descriptor counts the free ones and the folders,
 * and with metadata_csum carries a CRC-32C of each bitmap; the superblock
 * counts the whole volume's free blocks and inodes. All of it changes
 * together, in one transaction (ext4_journal.c): the bitmaps when a block
 * or inode is taken, the descriptors and the superblock just before the
 * transaction commits (ext4_store_groups, ext4_sb_update).
 *
 * LAZY GROUPS: mkfs leaves the bitmaps of groups nobody uses yet unwritten
 * (flags BLOCK_UNINIT, INODE_UNINIT; "uninit_bg" or metadata_csum). Such a
 * block bitmap is worked out the first time the group is used: the group's
 * copy of the superblock and descriptors (if it has one), its bitmaps and
 * inode table where they lie in it - and checked against the free count
 * the descriptor says. An inode bitmap starts all free. ITABLE_UNUSED
 * says how many inodes at the end of the group's table were never used:
 * whatever is there is not an inode, so it moves only past an inode we
 * take.
 *
 * EXTENT TREES
 * A file's extents are kept sorted in a tree whose root is in the inode
 * (four entries) and whose other nodes are blocks (340 entries with 4 KiB
 * blocks). Leaves hold extents (logical block, length, physical block);
 * index nodes hold (first logical block below, child block). Inserting
 * into a full node SPLITS it: the entries after the new one move to a new
 * block, which gets its own entry in the parent - so appending (the usual
 * case) fills nodes completely. A full root GROWS the tree a level: its
 * entries move to a new block, and it points at that one block. Every key
 * in an index equals the first key of its child (e2fsck checks that), so
 * a change to a node's first entry is passed up. Cutting a file removes
 * extents from its end, frees nodes that empty, and pulls a lone child
 * back into the root while it fits.
 *
 * ORPHANS
 * A file deleted while open keeps its blocks until it is closed; a file
 * being cut short loses them over several transactions. Both are put on
 * the ORPHAN LIST first - the superblock names the newest orphan, each
 * orphan's i_dtime the next - in the same transaction that removes the
 * name or sets the new size. If the power goes before they are done, the
 * next mount (ours or Linux's) finishes the job: frees the inodes with no
 * names, cuts the others to their size.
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

static bool bit_test(const uint8_t *b, uint32_t i) { return (b[i / 8] >> (i % 8)) & 1; }
static void bit_set(uint8_t *b, uint32_t i)        { b[i / 8] |= (uint8_t)(1u << (i % 8)); }
static void bit_clear(uint8_t *b, uint32_t i)      { b[i / 8] &= (uint8_t)~(1u << (i % 8)); }

static bool lazy_groups(const struct volume *v)
{
    return v->csum || v->gdt_csum;
}

/* ------------------------------------------------------------ bitmaps -- */

static uint64_t table_blocks(const struct volume *v)
{
    return ((uint64_t)v->inodes_per_group * v->inode_size + v->block_size - 1) / v->block_size;
}

/* Mark [start, start + count) of the volume in group g's bitmap `b`, the
 * part of it inside the group. */
static void mark_range(const struct volume *v, uint32_t g, uint8_t *b, uint64_t start,
                       uint64_t count)
{
    uint64_t first = ext4_group_first(v, g), n = ext4_group_blocks(v, g);
    for (uint64_t x = start; x < start + count; x++)
        if (x >= first && x < first + n)
            bit_set(b, (uint32_t)(x - first));
}

/* A never-written block bitmap, worked out. Returns how many blocks of
 * the group it marks used. */
static uint64_t build_block_bitmap(const struct volume *v, uint32_t g, uint8_t *b)
{
    const struct group *grp = &v->group[g];
    uint64_t first = ext4_group_first(v, g), n = ext4_group_blocks(v, g);
    memset(b, 0, v->block_size);
    if (ext4_has_super(v, g))
        mark_range(v, g, b, first, 1 + (uint64_t)v->gdt_blocks + v->reserved_gdt);
    mark_range(v, g, b, grp->block_bitmap, 1);
    mark_range(v, g, b, grp->inode_bitmap, 1);
    mark_range(v, g, b, grp->inode_table, table_blocks(v));
    uint64_t used = 0;
    for (uint32_t i = 0; i < n; i++)
        used += bit_test(b, i);
    /* The bits past the group's end are always set. */
    for (uint64_t i = n; i < (uint64_t)v->block_size * 8; i++)
        bit_set(b, (uint32_t)i);
    return used;
}

/* Group g's block bitmap, in the transaction, to change. */
static int block_bitmap(struct volume *v, uint32_t g, uint8_t **out)
{
    struct group *grp = &v->group[g];
    if (grp->bad || !ext4_block_ok(v, grp->block_bitmap, 1))
        return -EIO;
    if (lazy_groups(v) && (grp->flags & BG_BLOCK_UNINIT)) {
        uint8_t *built = kmalloc(v->block_size);
        if (built == NULL)
            return -ENOMEM;
        uint64_t used = build_block_bitmap(v, g, built);
        if (ext4_group_blocks(v, g) - used != grp->free_blocks) {
            klog_warn("ext4: %s: group %u's free count (%u) doesn't match its layout",
                      v->dev->name, g, grp->free_blocks);
            kfree(built);
            return -EIO;
        }
        uint8_t *b;
        int err = ext4_meta_fresh(v, grp->block_bitmap, &b);
        if (err == 0) {
            memcpy(b, built, v->block_size);
            grp->flags &= (uint16_t)~BG_BLOCK_UNINIT;
            grp->dirty = true;
            *out = b;
        }
        kfree(built);
        return err;
    }
    return ext4_meta_write(v, grp->block_bitmap, out);
}

static int inode_bitmap(struct volume *v, uint32_t g, uint8_t **out)
{
    struct group *grp = &v->group[g];
    if (grp->bad || !ext4_block_ok(v, grp->inode_bitmap, 1))
        return -EIO;
    if (lazy_groups(v) && (grp->flags & BG_INODE_UNINIT)) {
        uint8_t *b;
        int err = ext4_meta_fresh(v, grp->inode_bitmap, &b);
        if (err < 0)
            return err;
        for (uint64_t i = v->inodes_per_group; i < (uint64_t)v->block_size * 8; i++)
            bit_set(b, (uint32_t)i);
        grp->flags &= (uint16_t)~BG_INODE_UNINIT;
        grp->dirty = true;
        *out = b;
        return 0;
    }
    return ext4_meta_write(v, grp->inode_bitmap, out);
}

/* The first clear bit in [from, end), or `end`. */
static uint32_t first_clear(const uint8_t *b, uint32_t from, uint32_t end)
{
    uint32_t i = from;
    while (i < end) {
        if (i % 8 == 0 && i + 8 <= end && b[i / 8] == 0xFF) {
            i += 8;
            continue;
        }
        if (!bit_test(b, i))
            return i;
        i++;
    }
    return end;
}

/* -------------------------------------------------------- system zone -- */

/* Sort ranges by start (a heap sort: no recursion, no extra memory, and
 * n log n for the thousands of ranges a big volume has). */
static void zone_sift(struct block_range *r, uint32_t at, uint32_t n)
{
    for (;;) {
        uint32_t big = at, l = 2 * at + 1, rt = l + 1;
        if (l < n && r[l].start > r[big].start)
            big = l;
        if (rt < n && r[rt].start > r[big].start)
            big = rt;
        if (big == at)
            return;
        struct block_range t = r[at];
        r[at] = r[big];
        r[big] = t;
        at = big;
    }
}

static void zone_sort(struct block_range *r, uint32_t n)
{
    for (uint32_t i = n / 2; i-- > 0;)
        zone_sift(r, i, n);
    for (uint32_t end = n; end-- > 1;) {
        struct block_range t = r[0];
        r[0] = r[end];
        r[end] = t;
        zone_sift(r, 0, end);
    }
}

static void zone_put(struct block_range *r, uint32_t *n, uint64_t start, uint64_t count)
{
    if (count > 0) {
        r[*n].start = start;
        r[*n].count = count;
        (*n)++;
    }
}

/*
 * The volume's own blocks, as Linux's block_validity keeps them
 * (fs/ext4/block_validity.c builds an rbtree of the same ranges; we keep
 * a sorted array, searched by halves): each group's superblock copy and
 * descriptor blocks (with the room kept for growing), its two bitmaps
 * and inode table, and every block of the journal. Groups marked damaged
 * are left out (their numbers can't be trusted, and nothing is ever
 * allocated in them). Built on a writable mount and after each step of
 * an online grow; the old table stays if memory runs out.
 */
int ext4_system_zone_build(struct volume *v)
{
    uint64_t n_max = 4ull * v->groups + v->journal.run_count;
    if (n_max > UINT32_MAX / sizeof(struct block_range))
        return -ENOMEM;
    struct block_range *r = kmalloc((size_t)(n_max ? n_max : 1) * sizeof *r);
    if (r == NULL)
        return -ENOMEM;
    uint32_t n = 0;
    uint64_t table = table_blocks(v);
    for (uint32_t g = 0; g < v->groups; g++) {
        const struct group *grp = &v->group[g];
        if (ext4_has_super(v, g))
            zone_put(r, &n, ext4_group_first(v, g),
                     1 + (uint64_t)v->gdt_blocks + v->reserved_gdt);
        if (grp->bad)
            continue;
        zone_put(r, &n, grp->block_bitmap, 1);
        zone_put(r, &n, grp->inode_bitmap, 1);
        zone_put(r, &n, grp->inode_table, table);
    }
    for (uint32_t i = 0; i < v->journal.run_count; i++)
        zone_put(r, &n, v->journal.runs[i].pblk, v->journal.runs[i].count);
    zone_sort(r, n);
    /* Merged: overlapping or touching ranges become one. */
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (m > 0 && r[i].start <= r[m - 1].start + r[m - 1].count) {
            uint64_t end = r[i].start + r[i].count;
            if (end > r[m - 1].start + r[m - 1].count)
                r[m - 1].count = end - r[m - 1].start;
        } else {
            r[m++] = r[i];
        }
    }
    kfree(v->zone);
    v->zone = r;
    v->zone_count = m;
    return 0;
}

bool ext4_system_zone_hits(const struct volume *v, uint64_t start, uint64_t count)
{
    if (v->zone == NULL || count == 0)
        return false;
    /* The last range starting before start + count, if it reaches start. */
    uint64_t end = start + count;
    uint32_t low = 0, high = v->zone_count;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        if (v->zone[mid].start < end)
            low = mid + 1;
        else
            high = mid;
    }
    return low > 0 && v->zone[low - 1].start + v->zone[low - 1].count > start;
}

/* ------------------------------------------------------------- blocks -- */

/*
 * Take up to `want` blocks in one run, as near after `goal` as there are
 * (the group of the goal first, then the next ones, round). At least one,
 * or -ENOSPC. The last blocks of the volume ("reserved", usually 5%) are
 * for root only, as in Linux.
 */
int ext4_alloc_blocks(struct volume *v, uint64_t goal, uint64_t want, uint64_t *start,
                      uint64_t *count)
{
    if (want == 0)
        want = 1;
    struct cred me = cred_current();
    uint64_t usable = v->free_blocks;
    if (!cred_is_root(&me))
        usable = usable > v->reserved_blocks ? usable - v->reserved_blocks : 0;
    if (usable == 0)
        return -ENOSPC;
    if (want > usable)
        want = usable;
    if (goal <= v->first_data_block || goal >= v->blocks_count)
        goal = ext4_group_first(v, v->last_group < v->groups ? v->last_group : 0);
    uint32_t g0 = (uint32_t)((goal - v->first_data_block) / v->blocks_per_group);
    for (uint32_t i = 0; i <= v->groups; i++) {
        uint32_t g = (g0 + i) % v->groups;
        struct group *grp = &v->group[g];
        if (grp->bad || grp->free_blocks == 0)
            continue;
        uint8_t *b;
        int err = block_bitmap(v, g, &b);
        if (err == -EIO)
            continue;
        if (err < 0)
            return err;
        uint64_t first = ext4_group_first(v, g);
        uint32_t n = (uint32_t)ext4_group_blocks(v, g);
        uint32_t from = i == 0 ? (uint32_t)(goal - first) : 0;
        uint32_t x = first_clear(b, from, n);
        if (x == n)
            continue;
        uint32_t length = 1;
        while (length < want && x + length < n && !bit_test(b, x + length))
            length++;
        if (!ext4_block_ok(v, first + x, length))
            continue;                   /* a bitmap offering the superblock: damage */
        if (ext4_system_zone_hits(v, first + x, length)) {
            /* The bitmap says a bitmap, an inode table, a descriptor
             * block or the journal is free: handing it out would write
             * file data over the volume's own bookkeeping (K1002). */
            klog_warn("ext4: %s: group %u's block bitmap offers the volume's own blocks "
                      "(%llu..): damaged", v->dev->name, g,
                      (unsigned long long)(first + x));
            ext4_fail(v, "a block bitmap offers the volume's own metadata as free");
            return -EIO;
        }
        for (uint32_t k = 0; k < length; k++)
            bit_set(b, x + k);
        grp->free_blocks -= length < grp->free_blocks ? length : grp->free_blocks;
        grp->dirty = true;
        v->free_blocks -= length;
        v->last_group = g;
        *start = first + x;
        *count = length;
        return 0;
    }
    return -ENOSPC;
}

int ext4_free_blocks(struct volume *v, uint64_t start, uint64_t count, bool metadata)
{
    if (count == 0)
        return 0;
    if (!ext4_block_ok(v, start, count))
        return -EIO;
    if (ext4_system_zone_hits(v, start, count)) {
        /* An extent or a block map naming the volume's own blocks: freeing
         * them would let them be handed out as data (K1002). */
        ext4_fail(v, "a file's map names the volume's own metadata");
        return -EIO;
    }
    if (metadata)
        for (uint64_t i = 0; i < count; i++)
            ext4_meta_freed(v, start + i);
    return ext4_tx_free_blocks(v, start, count);
}

int ext4_apply_frees(struct volume *v, const struct block_range *ranges, uint32_t count)
{
    uint32_t doubles = 0;
    for (uint32_t r = 0; r < count; r++) {
        uint64_t x = ranges[r].start, end = ranges[r].start + ranges[r].count;
        while (x < end) {
            uint32_t g = (uint32_t)((x - v->first_data_block) / v->blocks_per_group);
            uint64_t first = ext4_group_first(v, g);
            uint64_t group_end = first + ext4_group_blocks(v, g);
            uint64_t stop = end < group_end ? end : group_end;
            uint8_t *b;
            int err = block_bitmap(v, g, &b);
            if (err < 0)
                return err;
            uint32_t freed = 0;
            for (uint64_t k = x; k < stop; k++) {
                uint32_t bit = (uint32_t)(k - first);
                if (bit_test(b, bit)) {
                    bit_clear(b, bit);
                    freed++;
                } else {
                    doubles++;
                }
            }
            v->group[g].free_blocks += freed;
            v->group[g].dirty = true;
            v->free_blocks += freed;
            x = stop;
        }
    }
    if (doubles > 0)
        klog_warn("ext4: %s: %u block(s) freed that were free already (damage?)",
                  v->dev->name, doubles);
    return 0;
}

/* Each changed group's descriptor, with its bitmaps' checksums. */
int ext4_store_groups(struct volume *v)
{
    uint8_t *scratch = NULL;
    for (uint32_t g = 0; g < v->groups; g++) {
        struct group *grp = &v->group[g];
        if (!grp->dirty)
            continue;
        uint32_t block_csum = 0, inode_csum = 0;
        if (v->csum) {
            if (scratch == NULL && (scratch = kmalloc(v->block_size)) == NULL)
                return -ENOMEM;
            int err = 0;
            if (!(grp->flags & BG_BLOCK_UNINIT)) {
                err = ext4_meta_read(v, grp->block_bitmap, scratch);
                block_csum = crc32c_raw(v->csum_seed, scratch, v->blocks_per_group / 8);
            }
            if (err == 0 && !(grp->flags & BG_INODE_UNINIT)) {
                err = ext4_meta_read(v, grp->inode_bitmap, scratch);
                inode_csum = crc32c_raw(v->csum_seed, scratch, v->inodes_per_group / 8);
            }
            if (err < 0) {
                kfree(scratch);
                return err;
            }
        }
        uint8_t *b;
        int err = ext4_meta_write(v, ext4_descriptor_block(v, g), &b);
        if (err < 0) {
            kfree(scratch);
            return err;
        }
        uint8_t *d = b + (g % (v->block_size / v->desc_size)) * v->desc_size;
        bool wide = v->desc_size >= 64;
        put16(d + GD_FREE_BLOCKS_LO, (uint16_t)grp->free_blocks);
        put16(d + GD_FREE_INODES_LO, (uint16_t)grp->free_inodes);
        put16(d + GD_USED_DIRS_LO, (uint16_t)grp->used_dirs);
        put16(d + GD_FLAGS, grp->flags);
        if (lazy_groups(v))
            put16(d + GD_ITABLE_UNUSED_LO, (uint16_t)grp->itable_unused);
        if (wide) {
            put16(d + GD_FREE_BLOCKS_HI, (uint16_t)(grp->free_blocks >> 16));
            put16(d + GD_FREE_INODES_HI, (uint16_t)(grp->free_inodes >> 16));
            put16(d + GD_USED_DIRS_HI, (uint16_t)(grp->used_dirs >> 16));
            if (lazy_groups(v))
                put16(d + GD_ITABLE_UNUSED_HI, (uint16_t)(grp->itable_unused >> 16));
        }
        if (v->csum) {
            if (!(grp->flags & BG_BLOCK_UNINIT)) {
                put16(d + GD_BLOCK_CSUM_LO, (uint16_t)block_csum);
                if (wide)
                    put16(d + GD_BLOCK_CSUM_HI, (uint16_t)(block_csum >> 16));
            }
            if (!(grp->flags & BG_INODE_UNINIT)) {
                put16(d + GD_INODE_CSUM_LO, (uint16_t)inode_csum);
                if (wide)
                    put16(d + GD_INODE_CSUM_HI, (uint16_t)(inode_csum >> 16));
            }
        }
        if (lazy_groups(v))
            put16(d + GD_CHECKSUM, ext4_descriptor_csum(v, g, d));
        grp->dirty = false;
    }
    kfree(scratch);
    return 0;
}

/* ------------------------------------------------------------- inodes -- */

/*
 * Take a free inode: in the parent's group if it has one, else the next
 * group with one. Its place in the table is zeroed; the caller fills it.
 */
int ext4_alloc_inode(struct volume *v, uint32_t parent, bool dir, uint32_t *ino)
{
    if (v->free_inodes == 0)
        return -ENOSPC;
    uint32_t g0 = parent > 0 && parent <= v->inodes_count ? (parent - 1) / v->inodes_per_group : 0;
    for (uint32_t i = 0; i < v->groups; i++) {
        uint32_t g = (g0 + i) % v->groups;
        struct group *grp = &v->group[g];
        if (grp->bad || grp->free_inodes == 0)
            continue;
        uint8_t *b;
        int err = inode_bitmap(v, g, &b);
        if (err == -EIO)
            continue;
        if (err < 0)
            return err;
        uint32_t from = g == 0 ? v->first_ino - 1 : 0;
        uint32_t index = first_clear(b, from, v->inodes_per_group);
        if (index == v->inodes_per_group)
            continue;
        uint32_t number = g * v->inodes_per_group + index + 1;
        uint64_t block;
        uint32_t offset;
        uint8_t *table;
        err = ext4_inode_place(v, number, &block, &offset);
        if (err == 0)
            err = ext4_meta_write(v, block, &table);
        if (err < 0)
            return err;
        /* An inode the bitmap calls free but whose table entry still has
         * links (in the part of the table that was ever written) is in
         * use: taking it would give two files one inode (K1002). Linux
         * checks the same in __ext4_new_inode ("inode bitmap ... in use"). */
        bool written = !(lazy_groups(v) && (grp->flags & BG_INODE_UNINIT)) &&
                       (!lazy_groups(v) || index < v->inodes_per_group - grp->itable_unused);
        if (written && get16(table + offset + I_LINKS) != 0 &&
            get16(table + offset + I_MODE) != 0) {
            klog_warn("ext4: %s: inode %u is free in its bitmap but still linked: damaged",
                      v->dev->name, number);
            ext4_fail(v, "an inode bitmap offers an inode that is still in use");
            return -EIO;
        }
        memset(table + offset, 0, v->inode_size);
        bit_set(b, index);
        grp->free_inodes--;
        if (v->free_inodes > 0)
            v->free_inodes--;
        if (dir)
            grp->used_dirs++;
        if (lazy_groups(v) && index >= v->inodes_per_group - grp->itable_unused)
            grp->itable_unused = v->inodes_per_group - index - 1;
        grp->dirty = true;
        *ino = number;
        return 0;
    }
    return -ENOSPC;
}

int ext4_free_inode(struct volume *v, uint32_t ino, bool dir)
{
    if (ino < v->first_ino || ino > v->inodes_count)
        return -EIO;
    uint32_t g = (ino - 1) / v->inodes_per_group, index = (ino - 1) % v->inodes_per_group;
    struct group *grp = &v->group[g];
    uint8_t *b;
    int err = inode_bitmap(v, g, &b);
    if (err < 0)
        return err;
    if (!bit_test(b, index)) {
        klog_warn("ext4: %s: inode %u freed that was free already (damage?)", v->dev->name,
                  ino);
        return 0;
    }
    bit_clear(b, index);
    grp->free_inodes++;
    v->free_inodes++;
    if (dir && grp->used_dirs > 0)
        grp->used_dirs--;
    grp->dirty = true;
    return 0;
}

uint64_t ext4_inode_version(const struct volume *v, const uint8_t *raw)
{
    uint64_t version = get32(raw + I_VERSION_LO);
    if (ext4_inode_fits(v, raw, I_VERSION_HI, 4))
        version |= (uint64_t)get32(raw + I_VERSION_HI) << 32;
    return version;
}

/* One more change in i_version, as Linux counts it with "iversion" (it
 * only has to grow; Linux reads it as an opaque number). */
static void count_change(const struct volume *v, uint8_t *raw)
{
    uint64_t version = ext4_inode_version(v, raw) + 1;
    put32(raw + I_VERSION_LO, (uint32_t)version);
    if (ext4_inode_fits(v, raw, I_VERSION_HI, 4))
        put32(raw + I_VERSION_HI, (uint32_t)(version >> 32));
}

int ext4_inode_store(struct volume *v, struct node *n)
{
    uint64_t block;
    uint32_t offset;
    uint8_t *b;
    int err = ext4_inode_place(v, n->ino, &block, &offset);
    if (err == 0)
        err = ext4_meta_write(v, block, &b);
    if (err < 0)
        return err;
    count_change(v, n->raw);
    if (v->csum) {
        uint32_t c = ext4_inode_csum(v, n->ino, n->raw);
        put16(n->raw + I_CHECKSUM_LO, (uint16_t)c);
        if (ext4_inode_fits(v, n->raw, I_CHECKSUM_HI, 2))
            put16(n->raw + I_CHECKSUM_HI, (uint16_t)(c >> 16));
    }
    memcpy(b + offset, n->raw, v->inode_size);
    return 0;
}

/* i_blocks counts 512-byte sectors (with huge_file and its flag, blocks:
 * we never set the flag, and clear it when we change the count). */
void ext4_inode_set_blocks(struct volume *v, struct node *n, uint64_t sectors)
{
    put32(n->raw + I_BLOCKS_LO, (uint32_t)sectors);
    if (v->ro_compat & RO_COMPAT_HUGE_FILE)
        put16(n->raw + I_BLOCKS_HIGH, (uint16_t)(sectors >> 32));
    if (n->flags & FL_HUGE_FILE) {
        n->flags &= ~FL_HUGE_FILE;
        put32(n->raw + I_FLAGS, n->flags);
    }
}

void ext4_inode_add_blocks(struct volume *v, struct node *n, int64_t fs_blocks)
{
    int64_t sectors = (int64_t)ext4_inode_blocks(v, n) + fs_blocks * (v->block_size / 512);
    ext4_inode_set_blocks(v, n, sectors < 0 ? 0 : (uint64_t)sectors);
}

void ext4_inode_set_size(struct volume *v, struct node *n, uint64_t size)
{
    put32(n->raw + I_SIZE_LO, (uint32_t)size);
    if (!is_dir(n) || (v->incompat & INCOMPAT_LARGEDIR))
        put32(n->raw + I_SIZE_HIGH, (uint32_t)(size >> 32));
    n->size = size;
    n->info.size = size;
    if (size >= (1ull << 31) && !(v->ro_compat & RO_COMPAT_LARGE_FILE)) {
        v->ro_compat |= RO_COMPAT_LARGE_FILE;
        v->sb_dirty = true;
    }
}

void ext4_inode_set_links(struct node *n, uint32_t links)
{
    put16(n->raw + I_LINKS, (uint16_t)links);
    n->info.links = links;
}

/* A time and its "extra" field: two more bits of seconds (past 2038) and
 * the nanoseconds. */
static void put_time(struct volume *v, struct node *n, uint32_t at, uint32_t extra_at,
                     int64_t seconds, uint32_t ns)
{
    put32(n->raw + at, (uint32_t)seconds);
    if (ext4_inode_fits(v, n->raw, extra_at, 4)) {
        int64_t low = (int32_t)(uint32_t)seconds;
        uint32_t epoch = (uint32_t)((seconds - low) >> 32) & 3;
        put32(n->raw + extra_at, epoch | ns << 2);
    }
}

/* The times SYS_FILE_TIMES sets (K236): the access and modification
 * times unless FILE_TIME_OMIT, and the change time (in->changed). The
 * caller checked they fit (ext4_time_fits). */
void ext4_inode_set_times(struct volume *v, struct node *n, const struct file_times *in)
{
    if (in->accessed_ns != FILE_TIME_OMIT)
        put_time(v, n, I_ATIME, I_ATIME_EXTRA, in->accessed, in->accessed_ns);
    if (in->modified_ns != FILE_TIME_OMIT) {
        put_time(v, n, I_MTIME, I_MTIME_EXTRA, in->modified, in->modified_ns);
        n->info.modified = in->modified;
    }
    put_time(v, n, I_CTIME, I_CTIME_EXTRA, in->changed, in->changed_ns);
}

void ext4_inode_touch(struct volume *v, struct node *n, unsigned which)
{
    int64_t now;
    uint32_t ns;
    ext4_now(v, &now, &ns);
    if (which & TOUCH_A)
        put_time(v, n, I_ATIME, I_ATIME_EXTRA, now, ns);
    if (which & TOUCH_C)
        put_time(v, n, I_CTIME, I_CTIME_EXTRA, now, ns);
    if (which & TOUCH_M) {
        put_time(v, n, I_MTIME, I_MTIME_EXTRA, now, ns);
        n->info.modified = now;
    }
    if ((which & TOUCH_CR) && ext4_inode_fits(v, n->raw, I_CRTIME, 4)) {
        put_time(v, n, I_CRTIME, I_CRTIME_EXTRA, now, ns);
        n->info.created = now;
    }
}

/* ------------------------------------------------------- extent trees -- */

struct level {
    uint8_t *h;                         /* the node: in the inode, or a block */
    uint64_t block;                     /* 0 for the root in the inode */
    uint32_t index;                     /* the entry taken below (index nodes) */
};

struct path {
    int depth;
    struct level at[EXTENT_MAX_DEPTH + 2];
};

static uint32_t node_capacity(const struct volume *v)
{
    return (v->block_size - 12) / 12;
}

static uint8_t *entry(uint8_t *h, uint32_t i)
{
    return h + 12 + 12 * i;
}

static uint16_t entries(const uint8_t *h) { return get16(h + 2); }
static uint16_t max_entries(const uint8_t *h) { return get16(h + 4); }

static uint64_t index_child(const uint8_t *e)
{
    return (uint64_t)get16(e + 8) << 32 | get32(e + 4);
}

static void set_index(uint8_t *e, uint32_t lblk, uint64_t child)
{
    put32(e, lblk);
    put32(e + 4, (uint32_t)child);
    put16(e + 8, (uint16_t)(child >> 32));
    put16(e + 10, 0);
}

struct extent {
    uint32_t lblk, length;
    uint64_t pblk;
    bool uninit;
};

static struct extent get_extent(const uint8_t *e)
{
    struct extent x;
    x.lblk = get32(e);
    uint32_t length = get16(e + 4);
    x.uninit = length > EXTENT_INIT_MAX;
    x.length = x.uninit ? length - EXTENT_INIT_MAX : length;
    x.pblk = (uint64_t)get16(e + 6) << 32 | get32(e + 8);
    return x;
}

static void set_extent(uint8_t *e, const struct extent *x)
{
    put32(e, x->lblk);
    put16(e + 4, (uint16_t)(x->uninit ? x->length + EXTENT_INIT_MAX : x->length));
    put16(e + 6, (uint16_t)(x->pblk >> 32));
    put32(e + 8, (uint32_t)x->pblk);
}

static void init_header(uint8_t *h, uint16_t count, uint16_t max, uint16_t depth)
{
    put16(h, EXTENT_MAGIC);
    put16(h + 2, count);
    put16(h + 4, max);
    put16(h + 6, depth);
    put32(h + 8, 0);
}

/* An extent block's checksum (after its last possible entry). */
static void seal(struct volume *v, struct node *n, const struct level *l)
{
    if (l->block == 0 || !v->csum)
        return;
    uint32_t tail = 12 + 12 * max_entries(l->h);
    put32(l->h + tail, crc32c_raw(n->csum_seed, l->h, tail));
}

/* Read a tree block to change it, checking it as the reader does. */
static int tree_block(struct volume *v, struct node *n, uint64_t block, int depth, uint8_t **out)
{
    if (!ext4_block_ok(v, block, 1))
        return -EIO;
    uint8_t *b;
    int err = ext4_meta_write(v, block, &b);
    if (err < 0)
        return err;
    uint32_t max = max_entries(b);
    if (get16(b) != EXTENT_MAGIC || entries(b) > max || max != node_capacity(v) ||
        get16(b + 6) != depth)
        return -EIO;
    if (v->csum) {
        uint32_t tail = 12 + 12 * max;
        if (csum_wrong(crc32c_raw(n->csum_seed, b, tail) == get32(b + tail)))
            return -EIO;
    }
    *out = b;
    return 0;
}

/* The path from the root to the leaf where `lblk` is or would be. With
 * `rightmost`, always the last entry (for cutting from the end). */
static int find_path(struct volume *v, struct node *n, uint32_t lblk, bool rightmost,
                     struct path *p)
{
    uint8_t *h = n->iblock;
    if (get16(h) != EXTENT_MAGIC || entries(h) > max_entries(h) || max_entries(h) > 4)
        return -EIO;
    int depth = get16(h + 6);
    if (depth > EXTENT_MAX_DEPTH)
        return -EIO;
    p->depth = depth;
    p->at[0] = (struct level){ h, 0, 0 };
    for (int d = 0; d < depth; d++) {
        uint32_t count = entries(h);
        if (count == 0)
            return -EIO;
        uint32_t i = 0;
        if (rightmost) {
            i = count - 1;
        } else {
            while (i + 1 < count && get32(entry(h, i + 1)) <= lblk)
                i++;
        }
        p->at[d].index = i;
        uint64_t child = index_child(entry(h, i));
        int err = tree_block(v, n, child, depth - d - 1, &h);
        if (err < 0)
            return err;
        p->at[d + 1] = (struct level){ h, child, 0 };
    }
    return 0;
}

/* After the first entry of the node at level d changed: the keys above. */
static void fix_keys(struct volume *v, struct node *n, struct path *p, int d)
{
    for (; d > 0; d--) {
        struct level *parent = &p->at[d - 1];
        uint32_t key = get32(entry(p->at[d].h, 0));
        put32(entry(parent->h, parent->index), key);
        seal(v, n, parent);
        if (parent->index != 0)
            break;
    }
}

/* Insert one extent (at most the longest an extent can be). */
static int insert_one(struct volume *v, struct node *n, const struct extent *x)
{
    struct path p;
    int err = find_path(v, n, x->lblk, false, &p);
    if (err < 0)
        return err;
    struct level *leaf = &p.at[p.depth];
    uint8_t *h = leaf->h;
    uint32_t count = entries(h), pos = 0;
    while (pos < count && get32(entry(h, pos)) < x->lblk)
        pos++;
    uint32_t max_length = x->uninit ? EXTENT_UNINIT_MAX : EXTENT_INIT_MAX;
    if (pos > 0) {
        struct extent left = get_extent(entry(h, pos - 1));
        if ((uint64_t)left.lblk + left.length > x->lblk)
            return -EIO;                /* not a hole: damage or a bug */
        if (left.uninit == x->uninit && left.lblk + left.length == x->lblk &&
            left.pblk + left.length == x->pblk && left.length + x->length <= max_length) {
            left.length += x->length;
            set_extent(entry(h, pos - 1), &left);
            seal(v, n, leaf);
            return 0;
        }
    }
    if (pos < count) {
        struct extent right = get_extent(entry(h, pos));
        if ((uint64_t)x->lblk + x->length > right.lblk)
            return -EIO;
        if (right.uninit == x->uninit && x->lblk + x->length == right.lblk &&
            x->pblk + x->length == right.pblk && right.length + x->length <= max_length) {
            right.lblk = x->lblk;
            right.pblk = x->pblk;
            right.length += x->length;
            set_extent(entry(h, pos), &right);
            seal(v, n, leaf);
            if (pos == 0)
                fix_keys(v, n, &p, p.depth);
            return 0;
        }
    }

    /* A new entry. How many new blocks: one per full node from the leaf
     * up, and one more to grow the tree if the root is full too. */
    uint32_t needed = 0;
    int d = p.depth;
    while (d >= 0 && entries(p.at[d].h) == max_entries(p.at[d].h)) {
        needed++;
        d--;
    }
    bool grow = d < 0;
    if (grow && p.depth + 1 > EXTENT_MAX_DEPTH)
        return -EFBIG;
    uint64_t fresh[EXTENT_MAX_DEPTH + 2];
    uint32_t got = 0;
    for (; got < needed; got++) {
        uint64_t count1;
        err = ext4_alloc_blocks(v, x->pblk, 1, &fresh[got], &count1);
        if (err < 0)
            break;
    }
    uint8_t *buffers[EXTENT_MAX_DEPTH + 2];
    for (uint32_t i = 0; err == 0 && i < got; i++)
        err = ext4_meta_fresh(v, fresh[i], &buffers[i]);
    if (err < 0) {
        for (uint32_t i = 0; i < got; i++)
            ext4_free_blocks(v, fresh[i], 1, true);
        return err;
    }
    ext4_inode_add_blocks(v, n, got);
    uint32_t next_fresh = 0;

    if (grow) {
        /* The root's entries move to a new block; the root points at it. */
        uint8_t *b = buffers[next_fresh];
        uint64_t block = fresh[next_fresh++];
        uint8_t *root = p.at[0].h;
        uint16_t root_count = entries(root), root_depth = get16(root + 6);
        init_header(b, root_count, (uint16_t)node_capacity(v), root_depth);
        memcpy(entry(b, 0), entry(root, 0), 12u * root_count);
        uint32_t key = root_count > 0 ? get32(entry(root, 0)) : x->lblk;
        init_header(root, 1, 4, (uint16_t)(root_depth + 1));
        set_index(entry(root, 0), key, block);
        for (int k = p.depth; k >= 1; k--)
            p.at[k + 1] = p.at[k];
        p.at[1] = (struct level){ b, block, p.at[0].index };
        p.at[0].index = 0;
        p.depth++;
        seal(v, n, &p.at[1]);
    }

    /* From the leaf up: insert; a full node splits at the new entry. */
    uint8_t item[12];
    set_extent(item, x);
    d = p.depth;
    for (;;) {
        struct level *l = &p.at[d];
        uint8_t *node = l->h;
        uint32_t used = entries(node);
        if (used < max_entries(node)) {
            memmove(entry(node, pos + 1), entry(node, pos), 12u * (used - pos));
            memcpy(entry(node, pos), item, 12);
            put16(node + 2, (uint16_t)(used + 1));
            seal(v, n, l);
            if (pos == 0)
                fix_keys(v, n, &p, d);
            break;
        }
        /* Split: entries from pos on go to a new node, the new entry
         * stays at the end of this one (or starts the new one, when it
         * goes last - an append). */
        uint8_t *b = buffers[next_fresh];
        uint64_t block = fresh[next_fresh++];
        uint32_t moved = used - pos;
        init_header(b, 0, (uint16_t)node_capacity(v), get16(node + 6));
        uint32_t key;
        if (moved == 0) {
            memcpy(entry(b, 0), item, 12);
            put16(b + 2, 1);
            key = get32(item);
        } else {
            memcpy(entry(b, 0), entry(node, pos), 12u * moved);
            put16(b + 2, (uint16_t)moved);
            key = get32(entry(node, pos));
            memcpy(entry(node, pos), item, 12);
            put16(node + 2, (uint16_t)(pos + 1));
        }
        struct level fresh_level = { b, block, 0 };
        seal(v, n, &fresh_level);
        seal(v, n, l);
        if (moved != 0 && pos == 0)
            fix_keys(v, n, &p, d);
        /* The new node's entry in the parent, after this node's. */
        set_index(item, key, block);
        pos = p.at[d - 1].index + 1;
        d--;
    }
    return 0;
}

int ext4_extent_insert(struct volume *v, struct node *n, uint32_t lblk, uint64_t pblk,
                       uint32_t count, bool uninit)
{
    int err = 0;
    while (err == 0 && count > 0) {
        uint32_t piece = uninit ? EXTENT_UNINIT_MAX : EXTENT_INIT_MAX;
        if (piece > count)
            piece = count;
        struct extent x = { lblk, piece, pblk, uninit };
        err = insert_one(v, n, &x);
        lblk += piece;
        pblk += piece;
        count -= piece;
    }
    ext4_node_uncache(n);
    if (err == 0)
        err = ext4_inode_store(v, n);
    return err;
}

/*
 * Written into space set aside: [lblk, lblk + count) of an uninitialised
 * extent becomes initialised. The extent keeps the part before (still
 * uninitialised); the written part and the part after are inserted as
 * extents of their own.
 */
int ext4_extent_mark_init(struct volume *v, struct node *n, uint32_t lblk, uint32_t count)
{
    struct path p;
    int err = find_path(v, n, lblk, false, &p);
    if (err < 0)
        return err;
    struct level *leaf = &p.at[p.depth];
    uint32_t used = entries(leaf->h), i = 0;
    while (i < used) {
        struct extent x = get_extent(entry(leaf->h, i));
        if (lblk >= x.lblk && lblk < x.lblk + x.length)
            break;
        i++;
    }
    if (i == used)
        return -EIO;
    struct extent x = get_extent(entry(leaf->h, i));
    if (!x.uninit || (uint64_t)lblk + count > (uint64_t)x.lblk + x.length)
        return -EIO;
    /* Up to two inserts follow; each may split every level and grow. */
    if (v->free_blocks < 2u * (EXTENT_MAX_DEPTH + 2))
        return -ENOSPC;
    struct extent after = { lblk + count, x.lblk + x.length - (lblk + count),
                            x.pblk + (lblk + count - x.lblk), true };
    struct extent written = { lblk, count, x.pblk + (lblk - x.lblk), false };
    if (lblk == x.lblk) {
        /* The extent itself becomes the written part. */
        set_extent(entry(leaf->h, i), &written);
    } else {
        x.length = lblk - x.lblk;
        set_extent(entry(leaf->h, i), &x);
    }
    seal(v, n, leaf);
    ext4_node_uncache(n);
    if (lblk != x.lblk || lblk != written.lblk)
        err = insert_one(v, n, &written);
    if (err == 0 && after.length > 0) {
        ext4_node_uncache(n);
        err = insert_one(v, n, &after);
    }
    ext4_node_uncache(n);
    if (err == 0)
        err = ext4_inode_store(v, n);
    else
        ext4_fail(v, "changing an extent tree failed");
    return err;
}

/*
 * Free the file's blocks from logical block `from` on, from the end, at
 * most a budget of extents per call (*more: there is more to do). The
 * tree stays valid after every step.
 */
/* A leaf's extents in order: each starts after the one before ends, none
 * empty. extent_map checks the same on every lookup; truncate frees from
 * the right end without a lookup, so it checks here (audit 9, K1009). */
static bool leaf_in_order(const uint8_t *h, uint32_t used)
{
    uint64_t end = 0;
    for (uint32_t i = 0; i < used; i++) {
        struct extent x = get_extent(entry((uint8_t *)h, i));
        if (x.length == 0 || x.lblk < end)
            return false;
        end = (uint64_t)x.lblk + x.length;
    }
    return true;
}

int ext4_extent_truncate(struct volume *v, struct node *n, uint64_t from, bool *more)
{
    bool meta = is_dir(n) || is_link(n);   /* Linux revokes these too */
    uint32_t budget = 64;
    int err = 0;
    *more = false;
    while (err == 0) {
        if (entries(n->iblock) == 0) {
            put16(n->iblock + 6, 0);    /* an empty tree has depth 0 */
            break;
        }
        if (budget-- == 0) {
            *more = true;
            break;
        }
        struct path p;
        err = find_path(v, n, 0, true, &p);
        if (err < 0)
            break;
        struct level *leaf = &p.at[p.depth];
        uint32_t used = entries(leaf->h);
        if (used == 0) {
            /* An empty leaf (left by Linux, or damage): drop it below. */
            if (p.depth == 0)
                break;
        } else {
            if (!leaf_in_order(leaf->h, used)) {
                klog_warn("ext4: %s: inode %u: extents out of order: damaged", v->dev->name,
                          n->ino);
                ext4_fail(v, "a file's extents are out of order");
                err = -EIO;
                break;
            }
            struct extent x = get_extent(entry(leaf->h, used - 1));
            if (x.lblk + (uint64_t)x.length <= from)
                break;                  /* everything left is kept */
            if (x.lblk >= from) {
                err = ext4_free_blocks(v, x.pblk, x.length, meta);
                if (err < 0)
                    break;
                ext4_inode_add_blocks(v, n, -(int64_t)x.length);
                put16(leaf->h + 2, (uint16_t)--used);
            } else {
                uint32_t keep = (uint32_t)(from - x.lblk);
                err = ext4_free_blocks(v, x.pblk + keep, x.length - keep, meta);
                if (err < 0)
                    break;
                ext4_inode_add_blocks(v, n, -(int64_t)(x.length - keep));
                x.length = keep;
                set_extent(entry(leaf->h, used - 1), &x);
            }
            seal(v, n, leaf);
        }
        /* Nodes that emptied go, from the leaf up (never the root). */
        for (int d = p.depth; d > 0 && entries(p.at[d].h) == 0; d--) {
            err = ext4_free_blocks(v, p.at[d].block, 1, true);
            if (err < 0)
                break;
            ext4_inode_add_blocks(v, n, -1);
            struct level *parent = &p.at[d - 1];
            put16(parent->h + 2, (uint16_t)(entries(parent->h) - 1));
            seal(v, n, parent);
        }
    }
    /* A root with one child that fits in it takes the child's place. */
    while (err == 0 && !*more && get16(n->iblock + 6) > 0 && entries(n->iblock) == 1) {
        uint64_t child = index_child(entry(n->iblock, 0));
        uint8_t *b;
        err = tree_block(v, n, child, get16(n->iblock + 6) - 1, &b);
        if (err < 0 || entries(b) > 4)
            break;
        uint16_t count = entries(b), depth = get16(b + 6);
        memcpy(entry(n->iblock, 0), entry(b, 0), 12u * count);
        init_header(n->iblock, count, 4, depth);
        err = ext4_free_blocks(v, child, 1, true);
        ext4_inode_add_blocks(v, n, -1);
    }
    if (err == 0 && entries(n->iblock) == 0)
        put16(n->iblock + 6, 0);
    ext4_node_uncache(n);
    if (err == 0)
        err = ext4_inode_store(v, n);
    return err;
}

/* -------------------------------------------- block maps (ext3 files) -- */

/* Free a table of block numbers `levels` deep under `block`, and the
 * table. Three small functions instead of recursion. */
static int free_table1(struct volume *v, uint64_t block, bool meta, uint64_t *freed)
{
    if (!ext4_block_ok(v, block, 1))
        return -EIO;
    uint8_t *t = kmalloc(v->block_size);
    if (t == NULL)
        return -ENOMEM;
    int err = ext4_meta_read(v, block, t);
    for (uint32_t i = 0; err == 0 && i < v->block_size / 4; i++) {
        uint32_t b = get32(t + 4 * i);
        if (b != 0) {
            err = ext4_free_blocks(v, b, 1, meta);
            (*freed)++;
        }
    }
    kfree(t);
    if (err == 0) {
        err = ext4_free_blocks(v, block, 1, true);
        (*freed)++;
    }
    return err;
}

static int free_table2(struct volume *v, uint64_t block, bool meta, uint64_t *freed)
{
    if (!ext4_block_ok(v, block, 1))
        return -EIO;
    uint8_t *t = kmalloc(v->block_size);
    if (t == NULL)
        return -ENOMEM;
    int err = ext4_meta_read(v, block, t);
    for (uint32_t i = 0; err == 0 && i < v->block_size / 4; i++)
        if (get32(t + 4 * i) != 0)
            err = free_table1(v, get32(t + 4 * i), meta, freed);
    kfree(t);
    if (err == 0) {
        err = ext4_free_blocks(v, block, 1, true);
        (*freed)++;
    }
    return err;
}

static int free_table3(struct volume *v, uint64_t block, bool meta, uint64_t *freed)
{
    if (!ext4_block_ok(v, block, 1))
        return -EIO;
    uint8_t *t = kmalloc(v->block_size);
    if (t == NULL)
        return -ENOMEM;
    int err = ext4_meta_read(v, block, t);
    for (uint32_t i = 0; err == 0 && i < v->block_size / 4; i++)
        if (get32(t + 4 * i) != 0)
            err = free_table2(v, get32(t + 4 * i), meta, freed);
    kfree(t);
    if (err == 0) {
        err = ext4_free_blocks(v, block, 1, true);
        (*freed)++;
    }
    return err;
}

/* Every block of a block-mapped file, in one transaction (the map is only
 * cleared at the end, so it must not commit half way). */
static int free_block_map(struct volume *v, struct node *n)
{
    bool meta = is_dir(n) || is_link(n);   /* Linux revokes these too */
    uint64_t freed = 0;
    int err = 0;
    for (uint32_t i = 0; err == 0 && i < 12; i++) {
        uint32_t b = get32(n->iblock + 4 * i);
        if (b != 0) {
            err = ext4_free_blocks(v, b, 1, meta);
            freed++;
        }
    }
    if (err == 0 && get32(n->iblock + 48) != 0)
        err = free_table1(v, get32(n->iblock + 48), meta, &freed);
    if (err == 0 && get32(n->iblock + 52) != 0)
        err = free_table2(v, get32(n->iblock + 52), meta, &freed);
    if (err == 0 && get32(n->iblock + 56) != 0)
        err = free_table3(v, get32(n->iblock + 56), meta, &freed);
    if (err < 0)
        return err;
    memset(n->iblock, 0, I_BLOCK_SIZE);
    ext4_inode_add_blocks(v, n, -(int64_t)freed);
    ext4_node_uncache(n);
    return ext4_inode_store(v, n);
}

/* --------------------------------------------------------------- orphans -- */

int ext4_orphan_add(struct volume *v, struct node *n)
{
    if (n->orphan)
        return 0;
    put32(n->raw + I_DTIME, get32(v->sb + SB_LAST_ORPHAN));
    int err = ext4_inode_store(v, n);
    if (err < 0)
        return err;
    put32(v->sb + SB_LAST_ORPHAN, n->ino);
    v->sb_dirty = true;
    n->orphan = true;
    return 0;
}

int ext4_orphan_remove(struct volume *v, struct node *n)
{
    if (!n->orphan)
        return 0;
    uint32_t next = get32(n->raw + I_DTIME);
    uint32_t current = get32(v->sb + SB_LAST_ORPHAN);
    int err = 0;
    if (current == n->ino) {
        put32(v->sb + SB_LAST_ORPHAN, next);
        v->sb_dirty = true;
    } else {
        /* Find the orphan before it (the list is short). */
        for (uint32_t steps = 0; current != 0 && steps < v->inodes_count; steps++) {
            struct node *o;
            err = ext4_node_get_orphan(v, current, &o);
            if (err < 0)
                break;
            uint32_t after = get32(o->raw + I_DTIME);
            if (after == n->ino) {
                put32(o->raw + I_DTIME, next);
                err = ext4_inode_store(v, o);
                ext4_node_put(v, o);
                break;
            }
            ext4_node_put(v, o);
            current = after;
        }
    }
    if (err < 0)
        return err;
    put32(n->raw + I_DTIME, 0);
    n->orphan = false;
    return ext4_inode_store(v, n);
}

/* The extended attribute block, if the inode has one: one reference less
 * (it may be shared by inodes with the same attributes). */
static int release_xattr_block(struct volume *v, struct node *n)
{
    uint64_t block = get32(n->raw + I_FILE_ACL_LO) |
                     (uint64_t)get16(n->raw + I_FILE_ACL_HIGH) << 32;
    if (block == 0)
        return 0;
    put32(n->raw + I_FILE_ACL_LO, 0);
    put16(n->raw + I_FILE_ACL_HIGH, 0);
    if (!ext4_block_ok(v, block, 1))
        return 0;                       /* damage: forget it, e2fsck sorts it */
    uint8_t *b;
    int err = ext4_meta_write(v, block, &b);
    if (err < 0)
        return err;
    if (get32(b) != XATTR_MAGIC)
        return 0;
    ext4_inode_add_blocks(v, n, -1);
    uint32_t refs = get32(b + 4);
    if (refs <= 1)
        return ext4_free_blocks(v, block, 1, true);
    put32(b + 4, refs - 1);
    if (v->csum) {
        uint8_t number[8];
        put64(number, block);
        put32(b + 0x10, 0);
        put32(b + 0x10, crc32c_raw(crc32c_raw(v->csum_seed, number, 8), b, v->block_size));
    }
    return 0;
}

/*
 * Cut the node's blocks to what `size` (already its size) needs. On the
 * orphan list meanwhile (unless it is there already), so that a crash
 * between two of the steps is finished at the next mount.
 */
int ext4_cut_blocks(struct volume *v, struct node *n, uint64_t size)
{
    if (n->inline_data != NULL || (is_link(n) && n->fast_link))
        return 0;
    uint64_t from = (size + v->block_size - 1) / v->block_size;
    if (!(n->flags & FL_EXTENTS)) {
        if (from != 0)
            return -EROFS;              /* cutting block maps short: not done */
        return free_block_map(v, n);
    }
    bool was_orphan = n->orphan;
    int err = ext4_tx_room(v, 16);
    if (err == 0)
        err = ext4_orphan_add(v, n);
    bool more = true;
    while (err == 0 && more) {
        err = ext4_extent_truncate(v, n, from, &more);
        if (err == 0 && more)
            err = ext4_tx_room(v, 64);
    }
    if (err == 0 && !was_orphan)
        err = ext4_orphan_remove(v, n);
    return err;
}

/* Free an inode with no names left: its blocks, its attribute block, then
 * the inode itself. */
int ext4_evict(struct volume *v, struct node *n)
{
    int err = ext4_tx_room(v, 16);
    if (err == 0)
        err = ext4_orphan_add(v, n);
    if (err == 0)
        err = ext4_cut_blocks(v, n, 0);
    if (err == 0)
        err = ext4_tx_room(v, 16);
    if (err == 0)
        err = release_xattr_block(v, n);
    if (err == 0)
        err = ext4_orphan_remove(v, n);
    if (err < 0)
        return err;
    int64_t now;
    uint32_t ns;
    ext4_now(v, &now, &ns);
    put32(n->raw + I_DTIME, (uint32_t)now);
    ext4_inode_set_size(v, n, 0);
    ext4_inode_set_links(n, 0);
    err = ext4_inode_store(v, n);
    if (err == 0)
        err = ext4_free_inode(v, n->ino, is_dir(n));
    if (err < 0)
        ext4_fail(v, "freeing a deleted file failed");
    return err;
}

/*
 * At mount: the orphans Linux (or we) left - a crash came before they
 * were done with. No names left: freed. Names left: cut to their size.
 */
int ext4_orphans_cleanup(struct volume *v)
{
    uint32_t ino = get32(v->sb + SB_LAST_ORPHAN), done = 0;
    int err = 0;
    for (uint32_t steps = 0; ino != 0 && steps < v->inodes_count; steps++) {
        struct node *n;
        if (ino < v->first_ino || ext4_node_get_orphan(v, ino, &n) < 0) {
            klog_warn("ext4: %s: the orphan list is damaged at inode %u; e2fsck should "
                      "check this volume", v->dev->name, ino);
            put32(v->sb + SB_LAST_ORPHAN, 0);
            v->sb_dirty = true;
            break;
        }
        uint32_t next = get32(n->raw + I_DTIME);
        n->orphan = true;
        put32(v->sb + SB_LAST_ORPHAN, ino);     /* it is the head now */
        if (get16(n->raw + I_LINKS) == 0) {
            ext4_node_put(v, n);        /* the last reference frees it */
        } else {
            err = ext4_cut_blocks(v, n, n->size);
            if (err == 0)
                err = ext4_orphan_remove(v, n);
            ext4_node_put(v, n);
        }
        if (err < 0 || v->failed)
            return err < 0 ? err : -EIO;
        /* Whatever happened to it, it is off the list: go on. */
        if (get32(v->sb + SB_LAST_ORPHAN) == ino) {
            put32(v->sb + SB_LAST_ORPHAN, next);
            v->sb_dirty = true;
        }
        ino = next;
        done++;
    }
    if (done > 0)
        klog_info("ext4: %s: cleaned up %u orphan inode(s) left by a crash", v->dev->name,
                  done);
    return ext4_commit(v);
}
