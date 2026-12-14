/*
 * region_tree.c - see region_tree.h: an AVL tree of a process's memory
 * regions, keyed by start address and augmented with the free gaps
 * between them (K373).
 *
 * WHY AN AVL TREE
 * The tree is read far more often than it changes: every page fault looks
 * a region up, while only a map, an unmap or a split changes the tree. An
 * AVL tree is the more strictly balanced of the usual binary trees (at
 * most 1.44 log2(n) deep: 19 levels for PROCESS_MAX_REGIONS), so lookups
 * are as short as a binary tree's get; its rebalancing costs a little
 * more than a red-black tree's, on the rarer path. A sorted array was the
 * other choice: as fast to search, but every insert and remove moves up
 * to 8192 pointers, it must grow (an allocation that can fail half-way
 * through a split), and the free-range search would still be linear.
 *
 * KEEPING THE AUGMENTATION RIGHT
 * height and max_gap of a node depend only on the node and its two
 * children, so they are recomputed (update()) for a rotated node and for
 * every node on the path from a change up to the root (fix_up(), which
 * rebalances on the way: one pass does both). gap() of a node depends on
 * its predecessor's end, so it changes for a new node, and for the node
 * AFTER one that was inserted, removed or resized: each of those
 * operations recomputes that successor's gap and fixes up from it.
 *
 * The recursion in first_gap_after() goes at most one level per tree
 * level (below 20 frames), so it is safe on a kernel stack.
 */
#include "proc/region_tree.h"
#include "proc/process.h"
#include "mm/memory.h"
#include "lib/panic.h"

#define L(n) ((n)->tree.left)
#define R(n) ((n)->tree.right)
#define P(n) ((n)->tree.parent)

static uintptr_t end_of(const struct vm_region *r)
{
    return r->start + r->pages * PAGE_SIZE;
}

static int32_t height(const struct vm_region *n)
{
    return n != NULL ? n->tree.height : 0;
}

static uint32_t max_gap(const struct vm_region *n)
{
    return n != NULL ? n->tree.max_gap : 0;
}

static uint32_t max3(uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t m = a > b ? a : b;
    return m > c ? m : c;
}

/* height and max_gap of n from its children (which are up to date). */
static void update(struct vm_region *n)
{
    int32_t hl = height(L(n)), hr = height(R(n));
    n->tree.height = 1 + (hl > hr ? hl : hr);
    n->tree.max_gap = max3(n->tree.gap, max_gap(L(n)), max_gap(R(n)));
}

void region_tree_init(struct region_tree *t)
{
    t->root = NULL;
    t->count = 0;
}

/* ------------------------------------------------------- walking -- */

static struct vm_region *leftmost(struct vm_region *n)
{
    while (n != NULL && L(n) != NULL)
        n = L(n);
    return n;
}

static struct vm_region *rightmost(struct vm_region *n)
{
    while (n != NULL && R(n) != NULL)
        n = R(n);
    return n;
}

struct vm_region *region_tree_first(const struct region_tree *t)
{
    return leftmost(t->root);
}

struct vm_region *region_tree_last(const struct region_tree *t)
{
    return rightmost(t->root);
}

struct vm_region *region_tree_next(const struct vm_region *r)
{
    if (R(r) != NULL)
        return leftmost(R(r));
    const struct vm_region *n = r;
    while (P(n) != NULL && R(P(n)) == n)
        n = P(n);
    return P(n);
}

struct vm_region *region_tree_prev(const struct vm_region *r)
{
    if (L(r) != NULL)
        return rightmost(L(r));
    const struct vm_region *n = r;
    while (P(n) != NULL && L(P(n)) == n)
        n = P(n);
    return P(n);
}

/* gap(r) from its predecessor (see region_tree.h). */
static uint32_t gap_of(const struct vm_region *r)
{
    const struct vm_region *prev = region_tree_prev(r);
    uintptr_t prev_end = prev != NULL ? end_of(prev) : 0;
    if (r->start < prev_end + 2 * PAGE_SIZE)
        return 0;
    uint64_t pages = (r->start - prev_end) / PAGE_SIZE - 2;
    return pages > UINT32_MAX ? UINT32_MAX : (uint32_t)pages;
}

/* ---------------------------------------------------- rebalancing -- */

/* Put `child` where `old` hangs from its parent (or at the root). */
static void replace_child(struct region_tree *t, struct vm_region *old,
                          struct vm_region *child)
{
    struct vm_region *parent = P(old);
    if (parent == NULL)
        t->root = child;
    else if (L(parent) == old)
        L(parent) = child;
    else
        R(parent) = child;
    if (child != NULL)
        P(child) = parent;
}

/* x's right child y takes x's place; x becomes y's left child. */
static struct vm_region *rotate_left(struct region_tree *t, struct vm_region *x)
{
    struct vm_region *y = R(x);
    R(x) = L(y);
    if (L(y) != NULL)
        P(L(y)) = x;
    replace_child(t, x, y);
    L(y) = x;
    P(x) = y;
    update(x);
    update(y);
    return y;
}

static struct vm_region *rotate_right(struct region_tree *t, struct vm_region *x)
{
    struct vm_region *y = L(x);
    L(x) = R(y);
    if (R(y) != NULL)
        P(R(y)) = x;
    replace_child(t, x, y);
    R(y) = x;
    P(x) = y;
    update(x);
    update(y);
    return y;
}

/* From n up to the root: recompute each node and restore the AVL balance
 * (heights of the two subtrees differ by at most one). */
static void fix_up(struct region_tree *t, struct vm_region *n)
{
    while (n != NULL) {
        update(n);
        int32_t balance = height(L(n)) - height(R(n));
        if (balance > 1) {
            if (height(L(L(n))) < height(R(L(n))))
                rotate_left(t, L(n));           /* left-right case */
            n = rotate_right(t, n);
        } else if (balance < -1) {
            if (height(R(R(n))) < height(L(R(n))))
                rotate_right(t, R(n));          /* right-left case */
            n = rotate_left(t, n);
        }
        n = P(n);
    }
}

/* n's gap may have changed (its predecessor did): store it, fix up. */
static void refresh_gap(struct region_tree *t, struct vm_region *n)
{
    if (n == NULL)
        return;
    n->tree.gap = gap_of(n);
    fix_up(t, n);
}

/* ---------------------------------------------------- changing it -- */

void region_tree_insert(struct region_tree *t, struct vm_region *r)
{
    KASSERT(r->pages > 0);
    struct vm_region *parent = NULL, **link = &t->root;
    while (*link != NULL) {
        parent = *link;
        /* Regions never overlap: the new one lies wholly on one side. */
        KASSERT(end_of(r) <= parent->start || r->start >= end_of(parent));
        link = r->start < parent->start ? &L(parent) : &R(parent);
    }
    *link = r;
    r->tree.parent = parent;
    r->tree.left = NULL;
    r->tree.right = NULL;
    r->tree.gap = gap_of(r);
    t->count++;
    fix_up(t, r);
    refresh_gap(t, region_tree_next(r));
}

void region_tree_remove(struct region_tree *t, struct vm_region *r)
{
    KASSERT(t->count > 0);
    struct vm_region *after = region_tree_next(r);
    struct vm_region *fix_from;
    if (L(r) == NULL || R(r) == NULL) {
        fix_from = P(r);
        replace_child(t, r, L(r) != NULL ? L(r) : R(r));
    } else {
        /* Two children: r's successor s (the leftmost of its right
         * subtree, so without a left child) takes r's place. */
        struct vm_region *s = after;
        if (P(s) != r) {
            fix_from = P(s);
            replace_child(t, s, R(s));
            R(s) = R(r);
            P(R(s)) = s;
        } else {
            fix_from = s;
        }
        replace_child(t, r, s);
        L(s) = L(r);
        P(L(s)) = s;
    }
    r->tree.parent = r->tree.left = r->tree.right = NULL;
    t->count--;
    fix_up(t, fix_from);        /* (passes through s, which lies above it) */
    refresh_gap(t, after);      /* its predecessor is r's now */
}

void region_tree_resized(struct region_tree *t, struct vm_region *r)
{
    KASSERT(r->pages > 0);
    refresh_gap(t, region_tree_next(r));
}

/* ------------------------------------------------------ searching -- */

struct vm_region *region_tree_find(const struct region_tree *t, uintptr_t address)
{
    struct vm_region *n = t->root;
    while (n != NULL) {
        if (address < n->start)
            n = L(n);
        else if (address >= end_of(n))
            n = R(n);
        else
            return n;
    }
    return NULL;
}

struct vm_region *region_tree_first_ending_after(const struct region_tree *t,
                                                 uintptr_t address)
{
    /* Ends rise with starts (no overlaps), so this is a plain descent. */
    struct vm_region *best = NULL, *n = t->root;
    while (n != NULL) {
        if (end_of(n) > address) {
            best = n;
            n = L(n);
        } else {
            n = R(n);
        }
    }
    return best;
}

static struct vm_region *gap_after(struct vm_region *n, uintptr_t after, uint32_t need)
{
    if (n == NULL || n->tree.max_gap < need)
        return NULL;
    /* Only a node above `after` - and its left subtree - can qualify on
     * the left; once a whole subtree lies above `after`, its max_gap
     * says truly whether the descent finds something. */
    if (n->start > after) {
        struct vm_region *found = gap_after(L(n), after, need);
        if (found != NULL)
            return found;
        if (n->tree.gap >= need)
            return n;
    }
    return gap_after(R(n), after, need);
}

struct vm_region *region_tree_first_gap_after(const struct region_tree *t, uintptr_t after,
                                              size_t pages)
{
    KASSERT(pages > 0);
    if (pages > UINT32_MAX)
        return NULL;            /* (no gap is counted that large) */
    return gap_after(t->root, after, (uint32_t)pages);
}

/* -------------------------------------------------------- checking -- */

/* Deeper than any AVL tree of PROCESS_MAX_REGIONS nodes can be (about
 * 19): a broken tree is reported, not followed down a long chain. */
#define CHECK_DEPTH_MAX 32

/* Check n's subtree, all of whose starts lie in [low, high); counts its
 * nodes into *count. The height, or -1 if something is wrong. */
static int32_t check_subtree(const struct vm_region *n, const struct vm_region *parent,
                             uintptr_t low, uintptr_t high, size_t *count, int depth)
{
    if (n == NULL)
        return 0;
    if (P(n) != parent || n->pages == 0 || n->start < low || n->start >= high ||
        depth > CHECK_DEPTH_MAX)
        return -1;
    (*count)++;
    int32_t hl = check_subtree(L(n), n, low, n->start, count, depth + 1);
    int32_t hr = check_subtree(R(n), n, end_of(n), high, count, depth + 1);
    if (hl < 0 || hr < 0 || hl - hr > 1 || hr - hl > 1)
        return -1;
    int32_t h = 1 + (hl > hr ? hl : hr);
    if (n->tree.height != h || n->tree.gap != gap_of(n) ||
        n->tree.max_gap != max3(n->tree.gap, max_gap(L(n)), max_gap(R(n))))
        return -1;
    return h;
}

bool region_tree_check(const struct region_tree *t)
{
    size_t count = 0;
    if (check_subtree(t->root, NULL, 0, UINTPTR_MAX, &count, 1) < 0)
        return false;
    /* Neighbours in order never overlap (the bounds above check starts
     * against ends on the way down; this checks each pair directly). */
    for (const struct vm_region *r = region_tree_first(t), *next; r != NULL; r = next) {
        next = region_tree_next(r);
        if (next != NULL && end_of(r) > next->start)
            return false;
    }
    return count == t->count;
}
