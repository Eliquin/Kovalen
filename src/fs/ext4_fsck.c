/*
 * ext4_fsck.c - checking an ext4 volume, read-only ("fsck" for ext4).
 *
 * The check works the way e2fsck's passes do, in a smaller way:
 *
 *   1. Every block the volume's bookkeeping takes (the superblock and
 *      descriptor copies, each group's bitmaps and inode table) is marked
 *      in a map of the whole volume, held in memory.
 *   2. Every inode the inode bitmaps say is in use is read and checked
 *      (its checksum, its type); its blocks - extent tree nodes, data,
 *      block-map tables, an attribute block - are marked too. A block
 *      marked twice is CLAIMED TWICE (two owners: real damage). The
 *      number of blocks counted must be what the inode says it has.
 *   3. Every folder is read: each entry adds one to its inode's count of
 *      names (and a subfolder one to its parent's, for its ".."). Each
 *      inode's link count must be that number. A folder's htree index is
 *      walked whole: every block reached once, every name where its hash
 *      says (ext4_dx_verify).
 *   4. The map is compared with the block bitmaps, and every free count
 *      (each group's, the superblock's) with what was counted.
 *
 * Nothing is written. A mounted writable volume first commits its running
 * transaction, so that what is on the disk is all there is.
 *
 * The journal is not touched either. A volume whose journal still holds
 * committed changes (a damaged transaction stopped the replay, or the disk
 * could not be written: ext4_journal.c) is mounted read-only and checked
 * as it is on the disk, without them; the report says so
 * (journal_pending), so that problems found there are not taken for the
 * whole story. The journal is never "repaired" by emptying it - that
 * would throw the changes away; e2fsck in Linux decides.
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
#include "lib/klog.h"

#define MAX_CHECKED_BLOCKS  (64ull << 20)       /* an 8 MiB map: 256 GiB at 4 KiB */
#define MAX_CHECKED_INODES  (16u << 20)
#define SAY_AT_MOST         12                  /* problems written to the log */

struct checker {
    struct volume *v;
    struct ext4_check_report *r;
    uint8_t *used;                      /* a bit per block of the volume   */
    uint16_t *names;                    /* names found, per inode          */
    uint8_t *kind;                      /* per inode: 0 free, 1 file, 2 folder */
    uint8_t *block;                     /* scratch                          */
    uint32_t said;
};

static void problem(struct checker *c, uint32_t *counter, const char *what, uint64_t a,
                    uint64_t b)
{
    (*counter)++;
    c->r->problems++;
    if (c->said++ < SAY_AT_MOST)
        klog_warn("ext4 check: %s: %s (%lu, %lu)", c->v->dev->name, what, (unsigned long)a,
                  (unsigned long)b);
}

static bool test_bit(const uint8_t *b, uint64_t i) { return (b[i / 8] >> (i % 8)) & 1; }

/* Mark [start, start + count) as used by `owner`; twice is damage. */
static void claim(struct checker *c, uint64_t start, uint64_t count, uint32_t owner)
{
    struct volume *v = c->v;
    if (start >= v->blocks_count || count > v->blocks_count - start) {
        problem(c, &c->r->bad_blocks, "blocks outside the volume (inode, block)", owner, start);
        return;
    }
    for (uint64_t i = start; i < start + count; i++) {
        if (test_bit(c->used, i)) {
            problem(c, &c->r->claimed_twice, "a block claimed twice (inode, block)", owner, i);
            continue;
        }
        c->used[i / 8] |= (uint8_t)(1u << (i % 8));
    }
}

static uint64_t table_blocks(const struct volume *v)
{
    return ((uint64_t)v->inodes_per_group * v->inode_size + v->block_size - 1) / v->block_size;
}

/* The bookkeeping of every group. */
static void claim_metadata(struct checker *c)
{
    struct volume *v = c->v;
    if (v->first_data_block > 0)
        claim(c, 0, v->first_data_block, 0);    /* the boot block */
    for (uint32_t g = 0; g < v->groups; g++) {
        const struct group *grp = &v->group[g];
        if (ext4_has_super(v, g)) {
            uint64_t first = ext4_group_first(v, g);
            uint64_t n = 1 + (uint64_t)v->gdt_blocks + v->reserved_gdt;
            if (v->incompat & INCOMPAT_META_BG)
                n = 1;                  /* meta_bg descriptors are claimed below */
            claim(c, first, n, 0);
        }
        claim(c, grp->block_bitmap, 1, 0);
        claim(c, grp->inode_bitmap, 1, 0);
        claim(c, grp->inode_table, table_blocks(v), 0);
    }
    if (v->incompat & INCOMPAT_META_BG) {
        uint32_t per_block = v->block_size / v->desc_size;
        for (uint32_t g = 0; g < v->groups; g += per_block)
            if (g / per_block >= v->first_meta_bg)
                claim(c, ext4_descriptor_block(v, g), 1, 0);
            else if (g == 0)
                claim(c, v->first_data_block + 1,
                      v->first_meta_bg + (uint64_t)v->reserved_gdt, 0);
    }
}

/* An extent tree's blocks: index and leaf nodes, and the extents. A small
 * stack instead of recursion. Returns the blocks counted. */
static uint64_t claim_extents(struct checker *c, struct node *n)
{
    struct volume *v = c->v;
    struct frame {
        uint8_t *b;
        uint32_t next;
    } stack[EXTENT_MAX_DEPTH + 1];
    uint8_t *blocks[EXTENT_MAX_DEPTH];
    for (int i = 0; i < EXTENT_MAX_DEPTH; i++)
        blocks[i] = NULL;
    uint64_t counted = 0;
    int top = 0;
    stack[0] = (struct frame){ n->iblock, 0 };
    while (top >= 0) {
        struct frame *f = &stack[top];
        uint8_t *h = f->b;
        uint16_t count = get16(h + 2), depth = get16(h + 6);
        if (f->next >= count) {
            top--;
            continue;
        }
        const uint8_t *e = h + 12 + 12 * f->next++;
        if (depth == 0) {
            uint32_t length = get16(e + 4);
            if (length > EXTENT_INIT_MAX)
                length -= EXTENT_INIT_MAX;
            uint64_t start = (uint64_t)get16(e + 6) << 32 | get32(e + 8);
            claim(c, start, length, n->ino);
            counted += length;
            continue;
        }
        uint64_t child = (uint64_t)get16(e + 8) << 32 | get32(e + 4);
        claim(c, child, 1, n->ino);
        counted++;
        if (top + 1 > EXTENT_MAX_DEPTH || child >= v->blocks_count) {
            problem(c, &c->r->bad_inodes, "an extent tree too deep or broken (inode, block)",
                    n->ino, child);
            continue;
        }
        if (blocks[top] == NULL && (blocks[top] = kmalloc(v->block_size)) == NULL)
            break;
        uint8_t *b = blocks[top];
        bool ok = ext4_meta_read(v, child, b) == 0 && get16(b) == EXTENT_MAGIC &&
                  get16(b + 6) == depth - 1 && get16(b + 2) <= get16(b + 4) &&
                  12u + 12u * get16(b + 4) + 4 <= v->block_size;
        if (ok && v->csum) {
            uint32_t tail = 12 + 12 * get16(b + 4);
            ok = crc32c_raw(n->csum_seed, b, tail) == get32(b + tail);
        }
        if (!ok) {
            problem(c, &c->r->bad_inodes, "a damaged extent block (inode, block)", n->ino, child);
            continue;
        }
        top++;
        stack[top] = (struct frame){ b, 0 };
    }
    for (int i = 0; i < EXTENT_MAX_DEPTH; i++)
        kfree(blocks[i]);
    return counted;
}

/* A block map's tables, `levels` deep under `block`. */
static uint64_t claim_table(struct checker *c, struct node *n, uint64_t block, int levels)
{
    struct volume *v = c->v;
    claim(c, block, 1, n->ino);
    if (block >= v->blocks_count)
        return 1;
    uint8_t *t = kmalloc(v->block_size);
    if (t == NULL)
        return 1;
    uint64_t counted = 1;
    if (ext4_meta_read(v, block, t) == 0) {
        for (uint32_t i = 0; i < v->block_size / 4; i++) {
            uint32_t b = get32(t + 4 * i);
            if (b == 0)
                continue;
            if (levels == 1) {
                claim(c, b, 1, n->ino);
                counted++;
            } else {
                counted += claim_table(c, n, b, levels - 1);
            }
        }
    }
    kfree(t);
    return counted;
}

static uint64_t claim_block_map(struct checker *c, struct node *n)
{
    uint64_t counted = 0;
    for (int i = 0; i < 12; i++)
        if (get32(n->iblock + 4 * i) != 0) {
            claim(c, get32(n->iblock + 4 * i), 1, n->ino);
            counted++;
        }
    for (int level = 1; level <= 3; level++)
        if (get32(n->iblock + 44 + 4 * level) != 0)
            counted += claim_table(c, n, get32(n->iblock + 44 + 4 * level), level);
    return counted;
}

/* Pass 2: one inode in use. */
static void check_inode(struct checker *c, uint32_t ino)
{
    struct volume *v = c->v;
    struct node *n;
    if (ext4_node_get_orphan(v, ino, &n) < 0) {
        /* Reserved inodes (below the first ordinary one) may be all zeros:
         * marked in use, never used. */
        if (ino >= v->first_ino || ino == ROOT_INODE || ino == JOURNAL_INODE)
            problem(c, &c->r->bad_inodes, "an inode in use can't be read (inode, 0)", ino, 0);
        return;
    }
    c->r->inodes++;
    c->kind[ino] = is_dir(n) ? 2 : 1;
    if (is_dir(n))
        c->r->folders++;
    uint64_t counted = 0;
    bool resize = ino == RESIZE_INODE;  /* its blocks are the reserved descriptors */
    if (resize) {
        /* The resize inode (made by Linux's mkfs) keeps the reserved
         * descriptor blocks of every group, which claim_metadata already
         * counted; only its "double indirect" block, the list of them,
         * is a block of its own. */
        uint32_t dind = get32(n->iblock + 4 * 13);
        if (dind != 0)
            claim(c, dind, 1, ino);
    } else if (ino == 1) {
        /* the bad blocks list: nothing to claim */
    } else if (n->inline_data != NULL || n->fast_link) {
        /* the contents are in the inode */
    } else if (n->flags & FL_EXTENTS) {
        counted = claim_extents(c, n);
    } else if (is_dir(n) || is_file(n) || is_link(n)) {
        counted = claim_block_map(c, n);
    }
    uint64_t acl = get32(n->raw + I_FILE_ACL_LO) | (uint64_t)get16(n->raw + I_FILE_ACL_HIGH) << 32;
    if (acl != 0 && !resize) {
        /* Attribute blocks may be shared by many inodes: claimed once. */
        if (acl < v->blocks_count && !test_bit(c->used, acl))
            claim(c, acl, 1, ino);
        counted++;
    }
    if (!resize && ino != 1 && ext4_inode_blocks(v, n) != counted * (v->block_size / 512))
        problem(c, &c->r->bad_counts, "an inode's block count is wrong (inode, blocks)", ino,
                counted);
    ext4_node_put(v, n);
}

/* Pass 3: the names in one folder. */
static void count_names(struct checker *c, uint32_t ino)
{
    struct volume *v = c->v;
    struct node *n;
    if (ext4_node_get(v, ino, &n) < 0)
        return;
    struct dirent *e = kmalloc(sizeof *e);
    uint64_t position = 0;
    int r = e == NULL ? -ENOMEM : 0;
    while (r == 0 && (r = ext4_dir_next(v, n, &position, e)) == 1) {
        r = 0;
        if (e->ino == 0 || e->ino > v->inodes_count || c->kind[e->ino] == 0) {
            problem(c, &c->r->bad_entries, "an entry names an inode not in use (folder, inode)",
                    ino, e->ino);
            continue;
        }
        if (c->names[e->ino] < UINT16_MAX)
            c->names[e->ino]++;
        if (c->kind[e->ino] == 2 && c->names[ino] < UINT16_MAX)
            c->names[ino]++;            /* the subfolder's ".." */
    }
    if (r < 0)
        problem(c, &c->r->bad_entries, "a folder can't be read (folder, error)", ino,
                (uint64_t)-r);
    if (r == 0 && ext4_dx_usable(v, n) && !(n->flags & FL_CASEFOLD)) {
        uint32_t wrong = ext4_dx_verify(v, n);
        if (wrong > 0)
            problem(c, &c->r->bad_entries, "a folder's index is wrong (folder, problems)", ino,
                    wrong);
    }
    kfree(e);
    ext4_node_put(v, n);
}

int ext4_check(struct filesystem *fs, struct ext4_check_report *out)
{
    memset(out, 0, sizeof *out);
    if (fs == NULL || strcmp(fs->type, "ext4") != 0)
        return -EINVAL;
    struct volume *v = volume_of(fs);
    if (v->writable && !v->failed) {
        int err = ext4_commit(v);
        if (err < 0)
            return err;
    }
    if (v->blocks_count > MAX_CHECKED_BLOCKS || v->inodes_count > MAX_CHECKED_INODES)
        return -EFBIG;
    struct checker c = { v, out, NULL, NULL, NULL, NULL, 0 };
    c.used = kzalloc((size_t)(v->blocks_count + 7) / 8);
    c.names = kzalloc(((size_t)v->inodes_count + 1) * sizeof *c.names);
    c.kind = kzalloc((size_t)v->inodes_count + 1);
    c.block = kmalloc(v->block_size);
    int err = c.used && c.names && c.kind && c.block ? 0 : -ENOMEM;

    if (err == 0)
        claim_metadata(&c);

    /* Pass 2: the inodes the bitmaps say are in use. */
    uint64_t free_inodes = 0;
    for (uint32_t g = 0; err == 0 && g < v->groups; g++) {
        struct group *grp = &v->group[g];
        bool lazy = v->csum || v->gdt_csum;
        uint32_t free_here = 0;
        if (lazy && (grp->flags & BG_INODE_UNINIT)) {
            free_here = v->inodes_per_group;
        } else if (ext4_meta_read(v, grp->inode_bitmap, c.block) == 0) {
            uint32_t limit = v->inodes_per_group - (lazy ? grp->itable_unused : 0);
            for (uint32_t i = 0; i < v->inodes_per_group; i++) {
                if (!test_bit(c.block, i)) {
                    free_here++;
                    continue;
                }
                if (i >= limit) {
                    problem(&c, &out->bad_counts, "an inode in use past the used table (group, "
                            "inode)", g, i);
                    continue;
                }
                check_inode(&c, g * v->inodes_per_group + i + 1);  /* leaves c.block be */
            }
        } else {
            problem(&c, &out->bad_counts, "an inode bitmap can't be read (group, 0)", g, 0);
        }
        if (free_here != grp->free_inodes)
            problem(&c, &out->bad_counts, "a group's free inode count is wrong (group, counted)",
                    g, free_here);
        free_inodes += free_here;
    }
    if (err == 0 && free_inodes != v->free_inodes)
        problem(&c, &out->bad_counts, "the free inode count is wrong (0, counted)", 0,
                free_inodes);

    /* Pass 3: names and links. */
    for (uint32_t ino = 1; err == 0 && ino <= v->inodes_count; ino++)
        if (c.kind[ino] == 2)
            count_names(&c, ino);
    for (uint32_t ino = 1; err == 0 && ino <= v->inodes_count; ino++) {
        if (c.kind[ino] == 0 || (ino < v->first_ino && ino != ROOT_INODE))
            continue;
        if ((v->compat & COMPAT_ORPHAN_FILE) && ino == get32(v->sb + SB_ORPHAN_FILE_INUM))
            continue;                   /* Linux's orphan file has no name */
        struct node *n;
        if (ext4_node_get_orphan(v, ino, &n) < 0)
            continue;
        uint32_t links = get16(n->raw + I_LINKS);
        uint32_t expected = c.names[ino];
        if (is_dir(n))
            expected += 1 + (ino == ROOT_INODE ? 1 : 0);   /* ".", and the root's ".." */
        bool overflowed = is_dir(n) && links == 1;
        if (links == 0 && n->orphan) {
            /* deleted while open: fine */
        } else if (links == 0 && expected == 0) {
            problem(&c, &out->bad_links, "an inode in use has no names (inode, 0)", ino, 0);
        } else if (!overflowed && links != expected) {
            problem(&c, &out->bad_links, "a link count is wrong (inode, names)", ino, expected);
        }
        ext4_node_put(v, n);
    }

    /* Pass 4: the block bitmaps and counts. */
    uint64_t free_blocks = 0;
    for (uint32_t g = 0; err == 0 && g < v->groups; g++) {
        struct group *grp = &v->group[g];
        uint64_t first = ext4_group_first(v, g), n = ext4_group_blocks(v, g);
        bool uninit = (v->csum || v->gdt_csum) && (grp->flags & BG_BLOCK_UNINIT);
        if (!uninit && ext4_meta_read(v, grp->block_bitmap, c.block) < 0) {
            problem(&c, &out->bad_counts, "a block bitmap can't be read (group, 0)", g, 0);
            continue;
        }
        uint32_t free_here = 0;
        for (uint64_t i = 0; i < n; i++) {
            bool in_use = test_bit(c.used, first + i);
            if (!in_use)
                free_here++;
            if (uninit)
                continue;               /* worked out from the layout: compared below */
            bool marked = test_bit(c.block, i);
            if (in_use && !marked)
                problem(&c, &out->used_but_free, "a block in use is marked free (group, block)",
                        g, first + i);
            else if (!in_use && marked)
                problem(&c, &out->lost_blocks, "a block marked used belongs to nothing (group, "
                        "block)", g, first + i);
        }
        out->used_blocks += n - free_here;
        if (free_here != grp->free_blocks)
            problem(&c, &out->bad_counts, "a group's free block count is wrong (group, counted)",
                    g, free_here);
        free_blocks += free_here;
    }
    out->free_blocks = free_blocks;
    uint64_t stated = v->writable ? v->free_blocks + v->tx.freed_blocks : v->free_clusters;
    if (err == 0 && free_blocks != stated)
        problem(&c, &out->bad_counts, "the free block count is wrong (counted, stated)",
                free_blocks, stated);
    out->free_inodes = free_inodes;
    out->was_dirty = !(get16(v->sb + SB_STATE) & STATE_VALID) && !v->writable;
    out->has_errors = (get16(v->sb + SB_STATE) & STATE_ERRORS) != 0;
    out->journal_pending = !v->journal.present && v->journal.start != 0;
    if (out->journal_pending)
        klog_warn("ext4 check: %s: its journal still holds changes that were not replayed; "
                  "checked without them", v->dev->name);

    kfree(c.used);
    kfree(c.names);
    kfree(c.kind);
    kfree(c.block);
    return err;
}
