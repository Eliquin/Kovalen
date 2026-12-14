/*
 * region_tree.h - a process's memory regions indexed by address (K373).
 *
 * process_memory.c keeps every region of a process on a list sorted by
 * address (cheap to walk in order) and, beside it, in this tree, so a
 * page fault, an overlap check or the search for a free range costs
 * O(log n) instead of a walk over up to PROCESS_MAX_REGIONS regions.
 *
 * The tree is an AVL tree keyed by the region's start (regions never
 * overlap, so the order of starts is also the order of ends), intrusive -
 * its links live in the region, so inserting and removing never allocate
 * and never fail - and AUGMENTED with the free space before each region:
 *
 *   gap(r)       the pages a new mapping could take between r's
 *                predecessor and r with an unmapped guard page on either
 *                side: (r->start - prev_end) / PAGE_SIZE - 2, or 0. For the
 *                lowest region, prev_end is 0.
 *   max_gap(r)   the largest gap() in r's subtree.
 *
 * so the lowest gap that fits is found by descending only into subtrees
 * whose max_gap is big enough (region_tree_first_gap_after). The gaps
 * are stored in pages as 32-bit numbers, clamped: no mapping asks for
 * 2^32 pages (16 TiB; SYS_MEMORY maps at most 4 GiB at once), so a
 * clamped gap still answers every question asked of it.
 *
 * Every function expects the caller to hold the owner's memory_lock.
 * A region's start never changes while it is in the tree; when its size
 * changes (a split, a merge) the caller says so with region_tree_resized.
 */
#ifndef PROC_REGION_TREE_H
#define PROC_REGION_TREE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

struct vm_region;

/* The links of one region (in struct vm_region). */
struct region_tree_node {
    struct vm_region *parent, *left, *right;
    uint32_t          gap;          /* pages (see the top)                 */
    uint32_t          max_gap;      /* the largest gap in this subtree     */
    int32_t           height;       /* of this subtree: a leaf is 1        */
};

struct region_tree {
    struct vm_region *root;
    size_t            count;
};

void region_tree_init(struct region_tree *t);

/* Add r (r->start and r->pages set; overlapping no region in t). */
void region_tree_insert(struct region_tree *t, struct vm_region *r);

/* Take r out of t. */
void region_tree_remove(struct region_tree *t, struct vm_region *r);

/* r->pages changed (its start did not): the gap after it is updated. */
void region_tree_resized(struct region_tree *t, struct vm_region *r);

/* The region holding `address`, or NULL. */
struct vm_region *region_tree_find(const struct region_tree *t, uintptr_t address);

/* The lowest region whose end lies above `address` - the one holding it,
 * or else the first one after it - or NULL. Range operations start here. */
struct vm_region *region_tree_first_ending_after(const struct region_tree *t,
                                                 uintptr_t address);

/* The lowest region starting above `after` whose gap() is at least
 * `pages` (> 0), or NULL. */
struct vm_region *region_tree_first_gap_after(const struct region_tree *t, uintptr_t after,
                                              size_t pages);

/* The lowest and the highest region, or NULL; a region's neighbours in
 * address order, or NULL. */
struct vm_region *region_tree_first(const struct region_tree *t);
struct vm_region *region_tree_last(const struct region_tree *t);
struct vm_region *region_tree_next(const struct vm_region *r);
struct vm_region *region_tree_prev(const struct vm_region *r);

/* Check every invariant: order, no overlap, the parent links, the AVL
 * balance and heights, every gap and max_gap, and the count. True if all
 * hold (the tests; a debugging aid). */
bool region_tree_check(const struct region_tree *t);

#endif
