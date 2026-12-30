/*
 * ext4_grow.c - making an unmounted ext4 volume bigger, to fill the
 * partition it was given (`disk resize`, `disk grow`).
 *
 * WHAT GROWING IS. New block groups are added after the last one (and the
 * last one, if it was cut short, is filled out first). Each new group
 * keeps its own bitmaps and inode table at its start, after its copy of
 * the superblock if it is one of the groups that have one; its inodes and
 * blocks are flagged "never used" (INODE_UNINIT, BLOCK_UNINIT), as mke2fs
 * does, so nothing but the last group's block bitmap has to be written.
 * Each group needs a descriptor: they sit in the blocks after the
 * superblock, and when those are full the next block of them comes from
 * the RESERVED GDT BLOCKS that mkfs set aside (resize_inode). Those are
 * kept by the resize inode (7), in Linux's odd way: its double indirect
 * block lists group 0's reserved blocks, and each of those lists its
 * copies in the backup groups. Taking one means: its entry in the double
 * indirect block cleared, the superblock's count one less, the inode's
 * block count lowered; a new backup group means a new entry at the end
 * of every list. All of it exactly as resize2fs leaves it, so e2fsck -fn
 * finds the result clean.
 *
 * WHAT IS REFUSED, in words: meta_bg, bigalloc and sparse_super2 volumes
 * (other layouts, not grown here); growing past 2^32 blocks (16 TiB with
 * 4 KiB blocks: that needs meta_bg) or 2^32 inodes; growing past what the
 * reserved descriptor blocks allow; volumes Kovalen won't write anyway
 * (what ext4_mount says); volumes without uninit_bg or metadata_csum (the
 * new groups' tables would have to be zeroed); shrinking.
 *
 * CRASH SAFETY. The volume is mounted (its journal replayed if needed)
 * and grown in STEPS, each one transaction of the journal that leaves a
 * whole, valid volume: the superblock, the descriptors, the resize inode
 * and its lists, the old last group's bitmap - all metadata of the old
 * volume - commit together or not at all. The one block outside the old
 * volume, the new last group's block bitmap, is written and synced
 * before the commit that makes it part of the volume: a power cut before
 * that commit leaves only an unused block past the end. A step is as big
 * as the journal can take at once; a big grow takes several. The backup
 * superblocks and descriptors are brought up to date at the end - they
 * are only read when the main ones are damaged, and are rewritten by the
 * next grow or by e2fsck.
 */
#include <stdint.h>
#include <stdbool.h>
#include "fs/ext4.h"
#include "fs/ext4_internal.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/klog.h"

#define MAX_BLOCKS      0xFFFFFFFFull   /* past this: meta_bg's job */
#define LAST_GROUP_MIN  64              /* data blocks a new last group must
                                         * have to be worth adding */

/* Tests: the most blocks a step's transaction may hold (0: as many as
 * the journal takes), to make a grow take many steps. */
uint32_t ext4_grow_step_limit;

/* -------------------------------------------------------------- peek -- */

/* The superblock's numbers growing needs. */
struct shape {
    uint32_t bs, bpg, ipg, desc_size, first, rsv, gdt, groups, per_block;
    uint64_t blocks;
    uint32_t compat, incompat, ro_compat;
};

static int read_shape(struct block_device *dev, struct shape *s)
{
    uint8_t *sb = kmalloc(SUPERBLOCK_SIZE);
    if (sb == NULL)
        return -ENOMEM;
    int err = dev->sectors < 4 ? -EINVAL : block_read(dev, 2, 2, sb);
    if (err == 0 && (get16(sb + SB_MAGIC) != MAGIC || get32(sb + SB_LOG_BLOCK_SIZE) > 6 ||
                     get32(sb + SB_BLOCKS_PER_GROUP) == 0 || get32(sb + SB_INODES_PER_GROUP) == 0))
        err = -EINVAL;
    if (err == 0) {
        s->bs = 1024u << get32(sb + SB_LOG_BLOCK_SIZE);
        s->bpg = get32(sb + SB_BLOCKS_PER_GROUP);
        s->ipg = get32(sb + SB_INODES_PER_GROUP);
        s->first = get32(sb + SB_FIRST_DATA_BLOCK);
        s->compat = get32(sb + SB_COMPAT);
        s->incompat = get32(sb + SB_INCOMPAT);
        s->ro_compat = get32(sb + SB_RO_COMPAT);
        s->blocks = get32(sb + SB_BLOCKS_LO);
        s->desc_size = 32;
        if (s->incompat & INCOMPAT_64BIT) {
            s->blocks |= (uint64_t)get32(sb + SB_BLOCKS_HI) << 32;
            s->desc_size = get16(sb + SB_DESC_SIZE);
        }
        s->rsv = (s->compat & COMPAT_RESIZE_INODE) ? get16(sb + SB_RESERVED_GDT) : 0;
        if (s->desc_size < 32 || s->desc_size > s->bs || s->blocks <= s->first)
            err = -EINVAL;
    }
    if (err == 0) {
        s->per_block = s->bs / s->desc_size;
        s->groups = (uint32_t)((s->blocks - s->first + s->bpg - 1) / s->bpg);
        s->gdt = (s->groups + s->per_block - 1) / s->per_block;
    }
    kfree(sb);
    return err;
}

static void size_words(uint64_t bytes, char *out, size_t size)
{
    static const char *const units[] = { "bytes", "KiB", "MiB", "GiB", "TiB" };
    int u = 0;
    while (bytes >= 10240 && u < 4) {
        bytes /= 1024;
        u++;
    }
    ksnprintf(out, size, "%lu %s", bytes, units[u]);
}

int ext4_grow_peek(struct block_device *dev, struct ext4_grow_info *out)
{
    memset(out, 0, sizeof *out);
    struct shape s = { 0 };
    int err = read_shape(dev, &s);
    if (err < 0)
        return err;
    uint32_t spb = s.bs / 512;
    out->sectors = s.blocks * spb;
    out->max_sectors = out->sectors;
    const char *why = NULL;
    if (s.incompat & INCOMPAT_META_BG)
        why = "it uses meta_bg, a layout Kovalen doesn't grow (Linux's resize2fs can)";
    else if (s.ro_compat & RO_COMPAT_BIGALLOC)
        why = "it uses bigalloc, which Kovalen doesn't grow (Linux's resize2fs can)";
    else if (s.compat & COMPAT_SPARSE_SUPER2)
        why = "it uses sparse_super2, which Kovalen doesn't grow (Linux's resize2fs can)";
    if (why != NULL) {
        strlcpy(out->why_not, why, sizeof out->why_not);
        return 0;
    }
    /* The descriptors' room, the 32-bit inode count, 2^32 blocks. */
    uint64_t groups = (uint64_t)(s.gdt + s.rsv) * s.per_block;
    bool by_table = true;
    if (groups > 0xFFFFFFFFull / s.ipg) {
        groups = 0xFFFFFFFFull / s.ipg;
        by_table = false;
    }
    uint64_t blocks = s.first + groups * s.bpg;
    bool by_size = false;
    if (blocks > MAX_BLOCKS) {
        blocks = MAX_BLOCKS;
        by_size = true;
        by_table = false;
    }
    if (blocks < s.blocks)
        blocks = s.blocks;
    out->max_sectors = blocks * spb;
    char most[24];
    size_words(blocks * s.bs, most, sizeof most);
    if (by_size)
        ksnprintf(out->why_not, sizeof out->why_not, "%s is the most ext4 reaches without "
                  "meta_bg, which Kovalen doesn't use", most);
    else if (!by_table)
        ksnprintf(out->why_not, sizeof out->why_not, "at %s it would have more than 2^32 "
                  "inodes", most);
    else if (s.rsv == 0)
        ksnprintf(out->why_not, sizeof out->why_not, "it was formatted without room set "
                  "aside for growing (no resize_inode), so its table of block groups is "
                  "full at %s", most);
    else
        ksnprintf(out->why_not, sizeof out->why_not, "it was formatted with room to grow "
                  "to %s (its reserved table of block groups is full there)", most);
    return 0;
}

/* -------------------------------------------------- the resize inode -- */

static uint32_t backups_below(const struct volume *v, uint32_t groups)
{
    uint32_t n = 0;
    for (uint32_t g = 1; g < groups; g++)
        n += ext4_has_super(v, g);
    return n;
}

static uint64_t reserved_block(const struct volume *v, uint32_t r)
{
    return v->first_data_block + 1 + v->gdt_blocks + r;
}

static uint64_t dind_of(const struct node *n)
{
    return get32(n->raw + I_BLOCK + 4 * 13);
}

static uint64_t resize_inode_sectors(const struct volume *v, uint32_t rsv, uint32_t groups)
{
    return (1 + (uint64_t)rsv * (1 + backups_below(v, groups))) * (v->block_size / 512);
}

/* Is the resize inode as mke2fs and resize2fs leave it? Then growing can
 * take its blocks. */
static bool resize_inode_ok(struct volume *v, struct node *n, uint8_t *b)
{
    uint32_t apb = v->block_size / 4;
    uint64_t dind = dind_of(n);
    if (!is_file(n) || (n->flags & FL_EXTENTS) || dind == 0 ||
        !ext4_block_ok(v, dind, 1) || v->reserved_gdt > apb)
        return false;
    for (int i = 0; i < 15; i++)
        if (i != 13 && get32(n->raw + I_BLOCK + 4 * i) != 0)
            return false;
    if (ext4_inode_blocks(v, n) != resize_inode_sectors(v, v->reserved_gdt, v->groups))
        return false;
    if (ext4_meta_read(v, dind, b) < 0)
        return false;
    uint8_t *list = kmalloc(v->block_size);
    if (list == NULL)
        return false;
    bool ok = true;
    for (uint32_t r = 0; ok && r < v->reserved_gdt; r++) {
        uint64_t primary = reserved_block(v, r);
        ok = get32(b + 4 * ((v->gdt_blocks + r) % apb)) == primary &&
             ext4_meta_read(v, primary, list) == 0;
        uint32_t k = 0;
        for (uint32_t g = 1; ok && g < v->groups; g++)
            if (ext4_has_super(v, g))
                ok = k < apb && get32(list + 4 * k++) ==
                     primary + (uint64_t)g * v->blocks_per_group;
    }
    kfree(list);
    return ok;
}

/* ------------------------------------------------------------ a step -- */

static uint64_t super_area(const struct volume *v, uint32_t g)
{
    return ext4_has_super(v, g) ? 1 + (uint64_t)v->gdt_blocks + v->reserved_gdt : 0;
}

static uint64_t table_blocks(const struct volume *v)
{
    return ((uint64_t)v->inodes_per_group * v->inode_size + v->block_size - 1) / v->block_size;
}

static void set_bits(uint8_t *b, uint64_t from, uint64_t count)
{
    for (uint64_t i = from; i < from + count; i++)
        b[i / 8] |= (uint8_t)(1u << (i % 8));
}

static void clear_bits(uint8_t *b, uint64_t from, uint64_t count)
{
    for (uint64_t i = from; i < from + count; i++)
        b[i / 8] &= (uint8_t)~(1u << (i % 8));
}

/* Blocks the transaction of a step to `groups` groups holds. */
static uint64_t step_cost(const struct volume *v, uint32_t groups)
{
    uint32_t per_block = v->block_size / v->desc_size;
    uint64_t cost = 8;  /* superblock, resize inode, its list, bitmaps, slack */
    uint32_t gdt = (groups + per_block - 1) / per_block;
    cost += gdt - (v->groups - 1) / per_block;
    if (backups_below(v, groups) > backups_below(v, v->groups))
        cost += v->reserved_gdt;
    return cost;
}

/* Grow the mounted volume to `groups` groups and `blocks` blocks, in the
 * running transaction (empty when called). */
static int step(struct volume *v, struct node *resize, uint32_t groups, uint64_t blocks)
{
    uint32_t bs = v->block_size, apb = bs / 4, per_block = bs / v->desc_size;
    uint32_t old_groups = v->groups, old_gdt = v->gdt_blocks, rsv = v->reserved_gdt;
    uint64_t old_blocks = v->blocks_count;
    uint32_t gdt = (groups + per_block - 1) / per_block, taken = gdt - old_gdt;
    uint32_t backups_old = backups_below(v, old_groups), backups_new = backups_below(v, groups);
    uint64_t table = table_blocks(v);
    int err = 0;

    struct group *more = kcalloc(groups, sizeof *more);
    if (more == NULL)
        return -ENOMEM;
    memcpy(more, v->group, old_groups * sizeof *more);

    /* 1. The new last group's block bitmap, past the old end: written and
     *    synced before anything points to it. */
    uint32_t last = groups - 1;
    uint64_t last_first = v->first_data_block + (uint64_t)last * v->blocks_per_group;
    uint64_t last_n = blocks - last_first;
    if (last >= old_groups) {
        /* The layout as it will be: descriptors and reserved blocks
         * together keep their sum. */
        uint64_t area = ext4_has_super(v, last) ? 1 + (uint64_t)old_gdt + rsv : 0;
        uint8_t *b = kzalloc(bs);
        err = b == NULL ? -ENOMEM : 0;
        if (err == 0) {
            set_bits(b, 0, area + 2 + table);
            set_bits(b, last_n, 8ull * bs - last_n);
            err = block_write(v->dev, (last_first + area) * v->sectors_per_block,
                              v->sectors_per_block, b);
        }
        if (err == 0)
            err = block_sync(v->dev);
        kfree(b);
    }
    if (err < 0) {
        kfree(more);
        return err;
    }

    /* 2. The resize inode: the blocks taken leave it, new backup groups
     *    join every list. */
    if (resize != NULL) {
        uint8_t *b;
        err = taken > 0 ? ext4_meta_write(v, dind_of(resize), &b) : 0;
        for (uint32_t r = 0; err == 0 && r < taken; r++)
            put32(b + 4 * ((old_gdt + r) % apb), 0);
        for (uint32_t r = taken; err == 0 && r < rsv && backups_new > backups_old; r++) {
            uint64_t primary = reserved_block(v, r);
            err = ext4_meta_write(v, primary, &b);
            uint32_t k = backups_old;
            for (uint32_t g = old_groups; err == 0 && g < groups; g++)
                if (ext4_has_super(v, g) && k < apb)
                    put32(b + 4 * k++, (uint32_t)(primary + (uint64_t)g * v->blocks_per_group));
        }
        if (err == 0) {
            ext4_inode_set_blocks(v, resize, resize_inode_sectors(v, rsv - taken, groups));
            err = ext4_inode_store(v, resize);
        }
    }
    /* The reserved blocks taken become descriptor blocks. */
    for (uint32_t r = 0; err == 0 && r < taken; r++) {
        uint8_t *b;
        err = ext4_meta_fresh(v, reserved_block(v, r), &b);
    }
    if (err < 0) {
        kfree(more);
        return err;
    }

    /* 3. The new shape. */
    kfree(v->group);
    v->group = more;
    v->groups = groups;
    v->blocks_count = blocks;
    v->gdt_blocks = gdt;
    v->reserved_gdt = rsv - taken;
    v->inodes_count = groups * v->inodes_per_group;

    /* 4. The old last group, if it was cut short, grows. */
    struct group *old = &v->group[old_groups - 1];
    uint64_t old_first = ext4_group_first(v, old_groups - 1);
    uint64_t was = old_blocks - old_first, now = ext4_group_blocks(v, old_groups - 1);
    if (now > was) {
        if (!(old->flags & BG_BLOCK_UNINIT)) {
            uint8_t *b;
            err = ext4_meta_write(v, old->block_bitmap, &b);
            if (err == 0)
                clear_bits(b, was, now - was);
        }
        old->free_blocks += (uint32_t)(now - was);
        old->dirty = true;
        v->free_blocks += now - was;
        v->free_clusters += now - was;
    }

    /* 5. The new groups: their descriptors. */
    bool wide = v->desc_size >= 64;
    for (uint32_t g = old_groups; err == 0 && g < groups; g++) {
        struct group *grp = &v->group[g];
        uint64_t own = ext4_group_first(v, g) + super_area(v, g);
        grp->block_bitmap = own;
        grp->inode_bitmap = own + 1;
        grp->inode_table = own + 2;
        grp->free_blocks = (uint32_t)(ext4_group_blocks(v, g) - super_area(v, g) - 2 - table);
        grp->free_inodes = v->inodes_per_group;
        grp->itable_unused = v->inodes_per_group;
        grp->flags = BG_INODE_UNINIT | (g == last ? 0 : BG_BLOCK_UNINIT);
        grp->dirty = true;
        v->free_blocks += grp->free_blocks;
        v->free_clusters += grp->free_blocks;
        v->free_inodes += grp->free_inodes;
        uint8_t *b;
        err = ext4_meta_write(v, ext4_descriptor_block(v, g), &b);
        if (err == 0) {
            uint8_t *d = b + (g % per_block) * v->desc_size;
            memset(d, 0, v->desc_size);
            put32(d + GD_BLOCK_BITMAP_LO, (uint32_t)grp->block_bitmap);
            put32(d + GD_INODE_BITMAP_LO, (uint32_t)grp->inode_bitmap);
            put32(d + GD_INODE_TABLE_LO, (uint32_t)grp->inode_table);
            if (wide) {
                put32(d + GD_BLOCK_BITMAP_HI, (uint32_t)(grp->block_bitmap >> 32));
                put32(d + GD_INODE_BITMAP_HI, (uint32_t)(grp->inode_bitmap >> 32));
                put32(d + GD_INODE_TABLE_HI, (uint32_t)(grp->inode_table >> 32));
            }
            /* The rest (counts, flags, checksums) when it commits. */
        }
    }

    /* 6. The superblock (stored when it commits). The space kept for root
     *    grows in proportion. */
    if (err == 0) {
        uint8_t *sb = v->sb;
        uint64_t reserved = v->reserved_blocks +
                            v->reserved_blocks * (blocks - old_blocks) / old_blocks;
        v->reserved_blocks = reserved;
        put32(sb + SB_INODES_COUNT, v->inodes_count);
        put32(sb + SB_BLOCKS_LO, (uint32_t)blocks);
        put32(sb + SB_R_BLOCKS_LO, (uint32_t)reserved);
        if (v->incompat & INCOMPAT_64BIT) {
            put32(sb + SB_BLOCKS_HI, (uint32_t)(blocks >> 32));
            put32(sb + SB_R_BLOCKS_HI, (uint32_t)(reserved >> 32));
        }
        put16(sb + SB_RESERVED_GDT, (uint16_t)v->reserved_gdt);
        v->sb_dirty = true;
    }
    return err;
}

/* The backup superblocks and descriptor tables, as the main ones are
 * now (the journal empty, everything in place). */
static int write_backups(struct volume *v)
{
    uint32_t bs = v->block_size;
    uint8_t *gdt = kmalloc((size_t)v->gdt_blocks * bs), *b = kzalloc(bs);
    int err = gdt == NULL || b == NULL ? -ENOMEM : 0;
    if (err == 0)
        err = ext4_read_blocks(v, v->first_data_block + 1, v->gdt_blocks, gdt);
    for (uint32_t g = 1; err == 0 && g < v->groups; g++) {
        if (!ext4_has_super(v, g))
            continue;
        uint64_t first = ext4_group_first(v, g);
        memset(b, 0, bs);
        memcpy(b, v->sb, SUPERBLOCK_SIZE);
        put16(b + SB_BLOCK_GROUP_NR, (uint16_t)g);
        put16(b + SB_STATE, get16(b + SB_STATE) | STATE_VALID);
        put32(b + SB_INCOMPAT, get32(b + SB_INCOMPAT) & ~(uint32_t)INCOMPAT_RECOVER);
        if (v->csum)
            put32(b + SB_CHECKSUM, ext4_sb_csum(b));
        err = block_write(v->dev, first * v->sectors_per_block, v->sectors_per_block, b);
        if (err == 0)
            err = block_write(v->dev, (first + 1) * v->sectors_per_block,
                              (size_t)v->gdt_blocks * v->sectors_per_block, gdt);
    }
    if (err == 0)
        err = block_sync(v->dev);
    kfree(gdt);
    kfree(b);
    return err;
}

/* ------------------------------------------------------------- grow -- */

#define SAY(...) ksnprintf(why, why_size, __VA_ARGS__)

static int grow_mounted(struct volume *v, uint64_t sectors, char *why, size_t why_size)
{
    uint32_t bs = v->block_size, per_block = bs / v->desc_size;
    if (!(v->csum || v->gdt_csum)) {
        SAY("it has neither metadata_csum nor uninit_bg, so every new inode table would have "
            "to be written out; Linux's resize2fs can grow it.");
        return -EINVAL;
    }
    /* What it grows to: whole blocks, and a last group only if it is big
     * enough to be worth its bookkeeping. */
    uint64_t blocks = sectors / v->sectors_per_block;
    if (blocks > MAX_BLOCKS)
        blocks = MAX_BLOCKS;
    uint64_t table = table_blocks(v);
    uint32_t groups = (uint32_t)((blocks - v->first_data_block + v->blocks_per_group - 1) /
                                 v->blocks_per_group);
    if (groups > v->groups) {
        uint64_t last_n = blocks - ext4_group_first(v, groups - 1);
        uint64_t area = ext4_has_super(v, groups - 1)
                            ? 1 + (uint64_t)v->gdt_blocks + v->reserved_gdt : 0;
        if (last_n < area + 2 + table + LAST_GROUP_MIN) {
            groups--;
            blocks = ext4_group_first(v, groups);
        }
    }
    if (blocks <= v->blocks_count)
        return 0;                       /* too little new room to use */
    uint32_t gdt = (groups + per_block - 1) / per_block;
    if (gdt > v->gdt_blocks + v->reserved_gdt) {
        SAY("its table of block groups has no room for that many (internal check).");
        return -ENOSPC;
    }

    /* The resize inode, if blocks are reserved: as Linux leaves it? */
    struct node *resize = NULL;
    if (v->reserved_gdt > 0) {
        int err = ext4_node_get(v, RESIZE_INODE, &resize);
        uint8_t *scratch = kmalloc(bs);
        bool ok = err == 0 && scratch != NULL && resize_inode_ok(v, resize, scratch);
        kfree(scratch);
        if (!ok) {
            if (resize != NULL)
                ext4_node_put(v, resize);
            SAY("its resize inode (which keeps the room for growing) isn't as Linux's tools "
                "leave it; check the volume with e2fsck in Linux first.");
            return -EINVAL;
        }
    }

    /* Steps, each as big as one transaction may be. */
    int err = ext4_commit(v);
    if (err == 0)
        err = ext4_checkpoint(v);
    uint64_t room = ext4_tx_max(v);
    if (ext4_grow_step_limit != 0 && room > ext4_grow_step_limit)
        room = ext4_grow_step_limit;
    while (err == 0 && v->blocks_count < blocks) {
        uint32_t to = v->groups;
        while (to < groups && step_cost(v, to + 1) <= room)
            to++;
        if (to == v->groups && groups > v->groups && step_cost(v, to + 1) > room) {
            SAY("its journal is too small to add a block group safely.");
            err = -ENOSPC;
            break;
        }
        uint64_t until = to == groups ? blocks : ext4_group_first(v, to);
        err = step(v, resize, to, until);
        if (err == 0)
            err = ext4_commit(v);
        /* The new groups' bitmaps and tables join the system zone before
         * anything is allocated in them (K1002). The step is committed: a
         * failed rebuild (no memory) keeps the old zone - the new groups'
         * bitmaps are ours, just written - and must not end the grow
         * before its checkpoint and backups (fresh review of audit 9). */
        if (err == 0 && ext4_system_zone_build(v) < 0)
            klog_warn("ext4: %s: no memory to add the new groups to the damage guard "
                      "(system zone); they join it at the next mount", v->dev->name);
        if (err == 0)
            err = ext4_checkpoint(v);
    }
    if (resize != NULL)
        ext4_node_put(v, resize);
    if (err == 0)
        err = write_backups(v);
    if (err < 0 && why[0] == '\0')
        SAY("writing to it failed (%s).", error_name(err));
    return err;
}

int ext4_grow(struct block_device *dev, uint64_t sectors, char *why, size_t why_size)
{
    why[0] = '\0';
    struct ext4_grow_info info;
    int err = ext4_grow_peek(dev, &info);
    if (err < 0) {
        SAY("it holds no ext4 volume Kovalen can read.");
        return err;
    }
    if (sectors > dev->sectors) {
        SAY("the partition isn't that big.");
        return -EINVAL;
    }
    if (sectors < info.sectors) {
        SAY("Kovalen can only make ext4 volumes bigger, not smaller.");
        return -EINVAL;
    }
    if (sectors > info.max_sectors) {
        char most[24];
        size_words(info.max_sectors * 512, most, sizeof most);
        if (info.max_sectors == info.sectors)
            SAY("it can't grow: %s.", info.why_not);
        else
            SAY("it can grow to %s at most: %s.", most, info.why_not);
        return -ENOSPC;
    }
    struct filesystem *fs = NULL;
    err = ext4_mount(dev, &fs);
    if (err < 0) {
        SAY("it could not be mounted (%s); check it with e2fsck in Linux.", error_name(err));
        return err;
    }
    if (fs->read_only) {
        SAY("Kovalen can't write it: %s.", ext4_why_read_only(fs));
        err = -EROFS;
    } else {
        uint64_t before = volume_of(fs)->blocks_count;
        err = grow_mounted(volume_of(fs), sectors, why, why_size);
        if (err == 0)
            klog_info("ext4: %s: grown from %lu to %lu blocks", dev->name, before,
                      volume_of(fs)->blocks_count);
    }
    fs->ops->unmount(fs);
    kfree(fs);
    return err;
}
