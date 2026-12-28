/*
 * region_tree_test.c - tests of a process's region index (K373):
 * proc/region_tree.c alone, and the region operations of
 * proc/process_memory.c built on it.
 *
 *   - the tree against a plain array (the reference), through thousands
 *     of random inserts, removes and resizes, and through sorted and
 *     reverse-sorted orders that make it rotate at every level: every
 *     invariant (region_tree_check) and every query after each change;
 *   - SYS_MEMORY on a real process (a sleeping `spin`) against a page by
 *     page model: MEMORY_FIXED maps that replace, MEMORY_FIXED_NOREPLACE,
 *     unmapping and protecting ranges that split regions, unmapping a whole
 *     mapping by its start (all its pieces, wherever they are), and page
 *     faults - each change followed by a check that the list and the tree
 *     hold the same regions and that every page looks as the model says;
 *   - the free-range search against the old linear first fit, and hints
 *     taken or refused at the guard-page edges;
 *   - the region cap: exactly PROCESS_MAX_REGIONS, and a split refused at
 *     the cap with nothing changed.
 *
 * Every name has "memory_region" in it (`make test-one KTEST=memory`).
 * Random sequences use a fixed seed, so a failure repeats.
 */
#include "test/ktest.h"
#include "proc/region_tree.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "abi/memory.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "lib/errno.h"
#include "lib/string.h"

static uint64_t rng;

static uint64_t rnd(void)
{
    /* xorshift64*: plenty for picking test cases. */
    rng ^= rng >> 12;
    rng ^= rng << 25;
    rng ^= rng >> 27;
    return rng * 0x2545f4914f6cdd1dull;
}

static uint64_t below(uint64_t n)
{
    return rnd() % n;
}

static uintptr_t end_of(const struct vm_region *r)
{
    return r->start + r->pages * PAGE_SIZE;
}

/* ===================================================== the tree alone == */

#define T_BASE   0x10000000ull       /* where the test regions lie       */
#define T_PAGES  4096                /* the span they are placed in       */
#define T_MAX    1100                /* regions at most                   */

struct reference {
    struct vm_region *live[T_MAX];
    size_t            count;
};

static struct vm_region *new_region(uintptr_t start, size_t pages)
{
    struct vm_region *r = kzalloc(sizeof *r);
    if (r != NULL) {
        r->start = start;
        r->pages = pages;
    }
    return r;
}

static bool ref_overlaps(const struct reference *ref, uintptr_t start, uintptr_t end,
                         const struct vm_region *except)
{
    for (size_t i = 0; i < ref->count; i++)
        if (ref->live[i] != except && start < end_of(ref->live[i]) && ref->live[i]->start < end)
            return true;
    return false;
}

static struct vm_region *ref_find(const struct reference *ref, uintptr_t address)
{
    for (size_t i = 0; i < ref->count; i++)
        if (address >= ref->live[i]->start && address < end_of(ref->live[i]))
            return ref->live[i];
    return NULL;
}

static struct vm_region *ref_first_ending_after(const struct reference *ref, uintptr_t address)
{
    struct vm_region *best = NULL;
    for (size_t i = 0; i < ref->count; i++)
        if (end_of(ref->live[i]) > address && (best == NULL || ref->live[i]->start < best->start))
            best = ref->live[i];
    return best;
}

/* gap() as region_tree.h defines it, from scratch. */
static uint64_t ref_gap(const struct reference *ref, const struct vm_region *r)
{
    uintptr_t prev_end = 0;
    for (size_t i = 0; i < ref->count; i++)
        if (end_of(ref->live[i]) <= r->start && end_of(ref->live[i]) > prev_end)
            prev_end = end_of(ref->live[i]);
    return r->start >= prev_end + 2 * PAGE_SIZE ? (r->start - prev_end) / PAGE_SIZE - 2 : 0;
}

static struct vm_region *ref_first_gap_after(const struct reference *ref, uintptr_t after,
                                             size_t pages)
{
    struct vm_region *best = NULL;
    for (size_t i = 0; i < ref->count; i++) {
        struct vm_region *r = ref->live[i];
        if (r->start > after && ref_gap(ref, r) >= pages && (best == NULL || r->start < best->start))
            best = r;
    }
    return best;
}

/* Every query of the tree agrees with the reference, and the in-order
 * walk visits the regions sorted. 0, or the line that disagreed. */
static int compare(const struct region_tree *t, const struct reference *ref, int probes)
{
    if (!region_tree_check(t) || t->count != ref->count)
        return __LINE__;
    size_t seen = 0;
    const struct vm_region *prev = NULL;
    for (const struct vm_region *r = region_tree_first(t); r != NULL; r = region_tree_next(r)) {
        if (prev != NULL && (prev->start >= r->start || region_tree_prev(r) != prev))
            return __LINE__;
        prev = r;
        seen++;
    }
    if (seen != ref->count || region_tree_last(t) != prev)
        return __LINE__;
    for (int i = 0; i < probes; i++) {
        uintptr_t a = T_BASE - 4 * PAGE_SIZE + below((T_PAGES + 8) * PAGE_SIZE);
        if (region_tree_find(t, a) != ref_find(ref, a))
            return __LINE__;
        if (region_tree_first_ending_after(t, a) != ref_first_ending_after(ref, a))
            return __LINE__;
        size_t need = 1 + below(below(4) == 0 ? 64 : 6);
        if (region_tree_first_gap_after(t, a, need) != ref_first_gap_after(ref, a, need))
            return __LINE__;
    }
    return 0;
}

static void ref_drop_all(struct region_tree *t, struct reference *ref)
{
    for (size_t i = 0; i < ref->count; i++) {
        region_tree_remove(t, ref->live[i]);
        kfree(ref->live[i]);
    }
    ref->count = 0;
}

static int random_tree_changes(struct region_tree *t, struct reference *ref)
{
    for (int step = 0; step < 6000; step++) {
        uint64_t what = below(10);
        if (what < 5 && ref->count < T_MAX) {
            /* Insert, if the place is free. */
            size_t pages = 1 + below(below(8) == 0 ? 24 : 4);
            uintptr_t start = T_BASE + below(T_PAGES - pages) * PAGE_SIZE;
            if (ref_overlaps(ref, start, start + pages * PAGE_SIZE, NULL))
                continue;
            struct vm_region *r = new_region(start, pages);
            if (r == NULL)
                return __LINE__;
            region_tree_insert(t, r);
            ref->live[ref->count++] = r;
        } else if (what < 8 && ref->count > 0) {
            size_t i = below(ref->count);
            region_tree_remove(t, ref->live[i]);
            kfree(ref->live[i]);
            ref->live[i] = ref->live[--ref->count];
        } else if (ref->count > 0) {
            /* Resize: shrink, or grow into free space. */
            struct vm_region *r = ref->live[below(ref->count)];
            size_t pages = 1 + below(12);
            if (pages > r->pages &&
                ref_overlaps(ref, r->start, r->start + pages * PAGE_SIZE, r))
                continue;
            r->pages = pages;
            region_tree_resized(t, r);
        }
        int line = compare(t, ref, step % 16 == 0 ? 24 : 2);
        if (line != 0)
            return line;
    }
    return 0;
}

KTEST(memory_region_tree_matches_a_reference_through_random_changes)
{
    static struct reference ref;
    struct region_tree t;
    region_tree_init(&t);
    ref.count = 0;
    rng = 0x6b373a2023;
    KCHECK_EQ(compare(&t, &ref, 8), 0);
    int line = random_tree_changes(&t, &ref);
    ref_drop_all(&t, &ref);
    KCHECK_EQ(line, 0);
    KCHECK(t.root == NULL && t.count == 0);
}

/* Sorted orders: an unbalanced tree would be a chain; removing from the
 * front, the back and every other one rotates at every level. */
static int ordered(struct region_tree *t, struct reference *ref, bool descending)
{
    const size_t n = 1000;
    for (size_t i = 0; i < n; i++) {
        size_t slot = descending ? n - 1 - i : i;
        struct vm_region *r = new_region(T_BASE + slot * 3 * PAGE_SIZE, 1 + slot % 2);
        if (r == NULL)
            return __LINE__;
        region_tree_insert(t, r);
        ref->live[ref->count++] = r;
        if (i % 64 == 0 && compare(t, ref, 4) != 0)
            return __LINE__;
    }
    /* At most 1.44 log2(n + 2) deep: 15 for 1000. */
    if (t->root->tree.height > 15)
        return __LINE__;
    int line = compare(t, ref, 64);
    if (line != 0)
        return line;
    /* Every other one, then from both ends. */
    for (size_t i = 0; i < ref->count; i++) {
        if ((ref->live[i]->start / PAGE_SIZE) % 2 == 0) {
            region_tree_remove(t, ref->live[i]);
            kfree(ref->live[i]);
            ref->live[i] = ref->live[--ref->count];
            i--;
        }
    }
    line = compare(t, ref, 64);
    if (line != 0)
        return line;
    while (ref->count > 0) {
        struct vm_region *r = ref->count % 2 ? region_tree_first(t) : region_tree_last(t);
        size_t i = 0;
        while (ref->live[i] != r)
            i++;
        region_tree_remove(t, r);
        kfree(r);
        ref->live[i] = ref->live[--ref->count];
        if (ref->count % 50 == 0 && compare(t, ref, 4) != 0)
            return __LINE__;
    }
    return t->root == NULL ? 0 : __LINE__;
}

KTEST(memory_region_tree_stays_balanced_in_sorted_orders)
{
    static struct reference ref;
    struct region_tree t;
    region_tree_init(&t);
    ref.count = 0;
    rng = 99;
    int line = ordered(&t, &ref, false);
    ref_drop_all(&t, &ref);
    KCHECK_EQ(line, 0);
    line = ordered(&t, &ref, true);
    ref_drop_all(&t, &ref);
    KCHECK_EQ(line, 0);
}

/* A gap too large for 32 bits is clamped, and still found. */
KTEST(memory_region_tree_clamps_huge_gaps)
{
    struct region_tree t;
    region_tree_init(&t);
    struct vm_region *low = new_region(USER_IMAGE_START, 1);
    struct vm_region *high = new_region(USER_STACK_TOP - PAGE_SIZE, 1);
    KCHECK(low != NULL && high != NULL);
    region_tree_insert(&t, high);
    region_tree_insert(&t, low);
    bool ok = region_tree_check(&t) && high->tree.gap == UINT32_MAX &&
              region_tree_first_gap_after(&t, low->start, UINT32_MAX) == high &&
              region_tree_first_gap_after(&t, low->start, (size_t)UINT32_MAX + 1) == NULL &&
              region_tree_first_gap_after(&t, high->start, 1) == NULL;
    region_tree_remove(&t, low);
    ok = ok && region_tree_check(&t) && t.count == 1;
    region_tree_remove(&t, high);
    kfree(low);
    kfree(high);
    KCHECK(ok);
    KCHECK(t.root == NULL);
}

/* ================================================= on a real process == */

/* A test area far above anything `spin` maps (first fit from its base). */
#define AREA        (USER_MAP_END - (1ull << 36))
#define AREA_PAGES  256

/* `spin sleep` maps nothing of its own once started (its thread-local
 * storage is static); still, wait until its region count has stayed put
 * for a while, so its start-up can't race the counts checked here. */
static struct process *sleeper(void)
{
    const char *argv[] = { "spin", "sleep" };
    struct cred user = CRED_USER;
    struct process *p = NULL;
    if (process_spawn_as("spin", argv, 2, NULL, "/", 0, &user, &p) < 0)
        return NULL;
    size_t last = SIZE_MAX;
    for (int same = 0, tries = 0; same < 3 && tries < 100; tries++) {
        thread_sleep_ms(20);
        size_t now = __atomic_load_n(&p->region_count, __ATOMIC_RELAXED);
        same = now == last ? same + 1 : 0;
        last = now;
    }
    return p;
}

static void end_sleeper(struct process *p)
{
    int code;
    process_kill(p);
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
}

static int map_at(struct process *p, uintptr_t address, size_t pages, uint32_t prot,
                  uint32_t flags, uintptr_t *out)
{
    struct memory_map_request rq = {
        .address = address, .length = pages * PAGE_SIZE, .protection = prot,
        .flags = MEMORY_PRIVATE | MEMORY_ANONYMOUS | flags, .handle = -1,
    };
    uintptr_t ignored;
    return process_map(p, &rq, NULL, 0, out != NULL ? out : &ignored);
}

/* The list and the tree hold the same regions in the same order, the
 * count agrees, and the tree's invariants hold. Takes the lock. */
static int consistent(struct process *p)
{
    rwsem_write_lock(&p->memory_lock);
    int line = 0;
    if (!region_tree_check(&p->region_tree) || p->region_tree.count != p->region_count)
        line = __LINE__;
    const struct vm_region *t = region_tree_first(&p->region_tree);
    size_t listed = 0;
    list_for_each(node, &p->regions) {
        const struct vm_region *r = list_entry(node, struct vm_region, node);
        if (line == 0 && r != t)
            line = __LINE__;
        t = t != NULL ? region_tree_next(t) : NULL;
        listed++;
    }
    if (line == 0 && (t != NULL || listed != p->region_count))
        line = __LINE__;
    rwsem_write_unlock(&p->memory_lock);
    return line;
}

/* What each page of the area should be: unmapped, or mapped with a
 * protection and as a piece of mapping `id`. */
struct page_model {
    bool     mapped;
    uint32_t prot;
    uint64_t id;
};

static int matches_model(struct process *p, const struct page_model *m)
{
    int line = consistent(p);
    if (line != 0)
        return line;
    rwsem_write_lock(&p->memory_lock);
    for (size_t i = 0; i < AREA_PAGES && line == 0; i++) {
        const struct vm_region *r = region_tree_find(&p->region_tree, AREA + i * PAGE_SIZE);
        if ((r != NULL) != m[i].mapped)
            line = __LINE__;
        else if (r != NULL && (r->prot != m[i].prot || r->mapping_id != m[i].id))
            line = __LINE__;
    }
    rwsem_write_unlock(&p->memory_lock);
    return line;
}

static uint64_t id_at(struct process *p, uintptr_t address)
{
    rwsem_write_lock(&p->memory_lock);
    const struct vm_region *r = region_tree_find(&p->region_tree, address);
    uint64_t id = r != NULL ? r->mapping_id : 0;
    rwsem_write_unlock(&p->memory_lock);
    return id;
}

static bool any_mapped(const struct page_model *m, size_t first, size_t pages)
{
    for (size_t i = first; i < first + pages; i++)
        if (m[i].mapped)
            return true;
    return false;
}

static int random_memory_changes(struct process *p, struct page_model *m)
{
    static const uint32_t prots[] = { MEMORY_NONE, MEMORY_READ, MEMORY_READ | MEMORY_WRITE };
    for (int step = 0; step < 1500; step++) {
        size_t first = below(AREA_PAGES);
        size_t pages = 1 + below(AREA_PAGES - first < 24 ? AREA_PAGES - first : 24);
        uintptr_t a = AREA + first * PAGE_SIZE;
        uint32_t prot = prots[below(3)];
        int err;
        switch (below(7)) {
        case 0: {                               /* MEMORY_FIXED: replaces */
            if (map_at(p, a, pages, prot, MEMORY_FIXED, NULL) != 0)
                return __LINE__;
            uint64_t id = id_at(p, a);
            for (size_t i = first; i < first + pages; i++)
                m[i] = (struct page_model){ true, prot, id };
            break;
        }
        case 1: {                               /* MEMORY_FIXED_NOREPLACE */
            bool taken = any_mapped(m, first, pages);
            err = map_at(p, a, pages, prot, MEMORY_FIXED_NOREPLACE, NULL);
            if (err != (taken ? -EEXIST : 0))
                return __LINE__;
            if (!taken) {
                uint64_t id = id_at(p, a);
                for (size_t i = first; i < first + pages; i++)
                    m[i] = (struct page_model){ true, prot, id };
            }
            break;
        }
        case 2:                                 /* unmap a range */
            if (process_unmap_range(p, a, pages * PAGE_SIZE) != 0)
                return __LINE__;
            for (size_t i = first; i < first + pages; i++)
                m[i].mapped = false;
            break;
        case 3: {                               /* protect a range */
            bool hole = false;
            for (size_t i = first; i < first + pages; i++)
                hole = hole || !m[i].mapped;
            err = process_protect(p, a, pages * PAGE_SIZE, prot);
            if (err != (hole ? -ENOMEM : 0))
                return __LINE__;
            if (!hole)
                for (size_t i = first; i < first + pages; i++)
                    m[i].prot = prot;
            break;
        }
        case 4: {                               /* a whole mapping, by its start */
            if (!m[first].mapped)
                break;
            rwsem_write_lock(&p->memory_lock);
            const struct vm_region *r = region_tree_find(&p->region_tree, a);
            uintptr_t start = r->start;
            uint64_t id = r->mapping_id;
            rwsem_write_unlock(&p->memory_lock);
            if (process_unmap(p, start) != 0)
                return __LINE__;
            for (size_t i = 0; i < AREA_PAGES; i++)
                if (m[i].mapped && m[i].id == id)
                    m[i].mapped = false;
            break;
        }
        case 5: {                               /* a page fault: the lookup */
            bool write = below(2) == 0;
            int want = !m[first].mapped ? -EFAULT
                     : !(m[first].prot & (write ? MEMORY_WRITE : MEMORY_READ)) ? -EACCES : 0;
            if (process_handle_fault(p, a + below(PAGE_SIZE), write, false) != want)
                return __LINE__;
            break;
        }
        default: {                              /* not a region's start */
            rwsem_write_lock(&p->memory_lock);
            const struct vm_region *r = region_tree_find(&p->region_tree, a);
            bool start = r != NULL && r->start == a;
            rwsem_write_unlock(&p->memory_lock);
            if (!start && process_unmap(p, a) != -EINVAL)
                return __LINE__;            /* (refused, nothing changed) */
            break;
        }
        }
        int line = matches_model(p, m);
        if (line != 0)
            return line;
    }
    return 0;
}

KTEST(memory_regions_split_merge_and_unmap_like_a_page_model)
{
    static struct page_model m[AREA_PAGES];
    memset(m, 0, sizeof m);
    struct process *p = sleeper();
    KCHECK(p != NULL);
    rng = 0x4b333733;
    int line = random_memory_changes(p, m);
    int cleaned = process_unmap_range(p, AREA, AREA_PAGES * PAGE_SIZE);
    int after = line == 0 ? consistent(p) : 0;
    end_sleeper(p);
    KCHECK_EQ(line, 0);
    KCHECK_EQ(cleaned, 0);
    KCHECK_EQ(after, 0);
}

/* The first fit as it was before K373: a walk of the whole list. */
static int linear_first_fit(struct process *p, size_t pages, uintptr_t *out)
{
    uintptr_t base = p->map_base >= USER_MAP_START && p->map_base < USER_MAP_END
                   ? p->map_base : USER_MAP_START;
    uintptr_t candidate = base;
    list_for_each(node, &p->regions) {
        const struct vm_region *r = list_entry(node, struct vm_region, node);
        if (end_of(r) + PAGE_SIZE <= base)
            continue;
        if (r->start >= candidate + (pages + 1) * PAGE_SIZE)
            break;
        if (end_of(r) + PAGE_SIZE > candidate)
            candidate = end_of(r) + PAGE_SIZE;
    }
    if (pages > (USER_MAP_END - USER_MAP_START) / PAGE_SIZE ||
        candidate + pages * PAGE_SIZE > USER_MAP_END)
        return -ENOMEM;
    *out = candidate;
    return 0;
}

static int free_range_matches(struct process *p, size_t pages)
{
    uintptr_t fast = 0, slow = 0;
    rwsem_write_lock(&p->memory_lock);
    int a = process_memory_free_range_locked(p, pages, &fast);
    int b = linear_first_fit(p, pages, &slow);
    rwsem_write_unlock(&p->memory_lock);
    return a == b && fast == slow ? 0 : __LINE__;
}

#define FIT_MAPS 400

static int fit_changes(struct process *p, uintptr_t *maps)
{
    for (int step = 0; step < 3000; step++) {
        size_t i = below(FIT_MAPS);
        size_t pages = 1 + below(below(4) == 0 ? 40 : 3);
        int line = free_range_matches(p, pages);
        if (line != 0)
            return line;
        if (step % 50 == 0 && (free_range_matches(p, 1000) != 0 ||
                                free_range_matches(p, 1u << 18) != 0))
            return __LINE__;
        if (maps[i] != 0) {
            if (process_unmap(p, maps[i]) != 0)
                return __LINE__;
            maps[i] = 0;
        } else if (map_at(p, 0, pages, MEMORY_READ | MEMORY_WRITE, 0, &maps[i]) != 0) {
            return __LINE__;
        }
        if (step % 100 == 0 && consistent(p) != 0)
            return __LINE__;
    }
    return consistent(p);
}

KTEST(memory_region_free_range_search_matches_the_linear_first_fit)
{
    static uintptr_t maps[FIT_MAPS];
    memset(maps, 0, sizeof maps);
    struct process *p = sleeper();
    KCHECK(p != NULL);
    rng = 0xf17f17;
    int line = fit_changes(p, maps);
    int unmapped = 0;
    for (size_t i = 0; i < FIT_MAPS; i++)
        if (maps[i] != 0 && process_unmap(p, maps[i]) != 0)
            unmapped++;
    end_sleeper(p);
    KCHECK_EQ(line, 0);
    KCHECK_EQ(unmapped, 0);
}

/* A hint is taken only with a free guard page on either side. */
static int hints(struct process *p)
{
    const uintptr_t a = AREA + 64 * PAGE_SIZE;
    uintptr_t got;
    if (map_at(p, a, 4, MEMORY_READ, MEMORY_FIXED, NULL) != 0)
        return __LINE__;
    /* Right after it (no guard): refused, placed elsewhere. */
    if (map_at(p, a + 4 * PAGE_SIZE, 1, MEMORY_READ, 0, &got) != 0 || got == a + 4 * PAGE_SIZE)
        return __LINE__;
    process_unmap(p, got);
    /* One guard page after it: taken. */
    if (map_at(p, a + 5 * PAGE_SIZE, 2, MEMORY_READ, 0, &got) != 0 || got != a + 5 * PAGE_SIZE)
        return __LINE__;
    /* Below the first: a page just under it, or two pages ending right
     * at it, leave no guard page: refused. Two pages ending one page
     * under it: taken. */
    if (map_at(p, a - PAGE_SIZE, 1, MEMORY_READ, 0, &got) != 0 || got == a - PAGE_SIZE)
        return __LINE__;
    process_unmap(p, got);
    if (map_at(p, a - 2 * PAGE_SIZE, 2, MEMORY_READ, 0, &got) != 0 || got == a - 2 * PAGE_SIZE)
        return __LINE__;
    process_unmap(p, got);
    if (map_at(p, a - 3 * PAGE_SIZE, 2, MEMORY_READ, 0, &got) != 0 || got != a - 3 * PAGE_SIZE)
        return __LINE__;
    /* NOREPLACE exactly touching an edge is no overlap; one page over is. */
    if (map_at(p, a + 7 * PAGE_SIZE, 1, MEMORY_READ, MEMORY_FIXED_NOREPLACE, NULL) != 0)
        return __LINE__;
    if (map_at(p, a + 3 * PAGE_SIZE, 2, MEMORY_READ, MEMORY_FIXED_NOREPLACE, NULL) != -EEXIST)
        return __LINE__;
    if (map_at(p, a - 5 * PAGE_SIZE, 2, MEMORY_READ, MEMORY_FIXED_NOREPLACE, NULL) != 0)
        return __LINE__;
    if (map_at(p, a - 6 * PAGE_SIZE, 2, MEMORY_READ, MEMORY_FIXED_NOREPLACE, NULL) != -EEXIST)
        return __LINE__;
    return consistent(p);
}

KTEST(memory_region_hints_need_a_guard_page_on_each_side)
{
    struct process *p = sleeper();
    KCHECK(p != NULL);
    int line = hints(p);
    int cleaned = process_unmap_range(p, AREA, AREA_PAGES * PAGE_SIZE);
    end_sleeper(p);
    KCHECK_EQ(line, 0);
    KCHECK_EQ(cleaned, 0);
}

/* Fill p up to the region cap with one-page mappings (the last one three
 * pages) in the area and beyond; then a split must be refused, while an
 * unmap that needs no split still works. */
static int at_the_cap(struct process *p)
{
    size_t have = __atomic_load_n(&p->region_count, __ATOMIC_RELAXED);
    uintptr_t a = AREA;
    while (have < PROCESS_MAX_REGIONS) {
        size_t pages = have + 1 == PROCESS_MAX_REGIONS ? 3 : 1;
        if (map_at(p, a, pages, MEMORY_READ, MEMORY_FIXED, NULL) != 0)
            return __LINE__;
        a += (pages + 1) * PAGE_SIZE;
        have++;
    }
    if (p->region_count != PROCESS_MAX_REGIONS || consistent(p) != 0)
        return __LINE__;
    /* One more: refused. */
    if (map_at(p, a, 1, MEMORY_READ, MEMORY_FIXED, NULL) != -ENOMEM)
        return __LINE__;
    uintptr_t last = a - 4 * PAGE_SIZE;                 /* the 3-page one */
    /* Protecting its middle needs two more regions: refused, unchanged. */
    if (process_protect(p, last + PAGE_SIZE, PAGE_SIZE, MEMORY_NONE) != -ENOMEM ||
        p->region_count != PROCESS_MAX_REGIONS)
        return __LINE__;
    /* At the cap, unmapping whole regions (no split) still works... */
    if (process_unmap_range(p, AREA, 4 * PAGE_SIZE) != 0 ||
        p->region_count != PROCESS_MAX_REGIONS - 2)
        return __LINE__;
    /* ...and with two places free the 3-page one is cut in three. */
    if (process_protect(p, last + PAGE_SIZE, PAGE_SIZE, MEMORY_NONE) != 0 ||
        p->region_count != PROCESS_MAX_REGIONS)
        return __LINE__;
    /* And back: the three merge again. */
    if (process_protect(p, last + PAGE_SIZE, PAGE_SIZE, MEMORY_READ) != 0 ||
        p->region_count != PROCESS_MAX_REGIONS - 2)
        return __LINE__;
    return consistent(p);
}

KTEST(memory_region_cap_is_exact_and_a_split_at_it_is_refused)
{
    struct process *p = sleeper();
    KCHECK(p != NULL);
    size_t before = __atomic_load_n(&p->region_count, __ATOMIC_RELAXED);
    int line = at_the_cap(p);
    /* All of them, in one call (the area's span and what lies past it). */
    int cleaned = process_unmap_range(p, AREA, 2 * PROCESS_MAX_REGIONS * PAGE_SIZE + 8 * PAGE_SIZE);
    size_t after = __atomic_load_n(&p->region_count, __ATOMIC_RELAXED);
    end_sleeper(p);
    KCHECK_EQ(line, 0);
    KCHECK_EQ(cleaned, 0);
    KCHECK_EQ(after, before);
}
