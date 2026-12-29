/*
 * pmm_test.c - tests for the physical memory manager.
 *
 * Every test must give back everything it allocates, and checks that the
 * free page count is exactly the same at the end: that catches leaks.
 */
#include <stdint.h>
#include "mm/pmm.h"
#include "mm/memory.h"
#include "lib/string.h"
#include "test/ktest.h"
#include "drivers/timer.h"
#include "lib/kprintf.h"

static uint64_t free_pages_now(void)
{
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    return stats.free_pages;
}

KTEST(pmm_single_page_alloc_and_free)
{
    uint64_t before = free_pages_now();

    phys_addr_t page = pmm_alloc_page();
    KCHECK(page != PHYS_NULL);
    KCHECK(IS_ALIGNED(page, PAGE_SIZE));
    KCHECK_EQ(free_pages_now(), before - 1);
    KCHECK_EQ(pmm_check_free(page, 1), PMM_FREE_OK);

    /* The page must be real, writable RAM. */
    uint64_t *p = phys_to_virt(page);
    p[0] = 0x1122334455667788ull;
    p[PAGE_SIZE / 8 - 1] = 0x8877665544332211ull;
    KCHECK_EQ(p[0], 0x1122334455667788ull);
    KCHECK_EQ(p[PAGE_SIZE / 8 - 1], 0x8877665544332211ull);

    pmm_free_page(page);
    KCHECK_EQ(free_pages_now(), before);
    KCHECK_EQ(pmm_check_free(page, 1), PMM_FREE_NOT_ALLOCATED);
}

KTEST(pmm_zeroed_page_is_zero)
{
    /* Dirty a page, free it, and ask for a zeroed one: likely the same
     * page comes back, so this really checks the clearing. */
    phys_addr_t dirty = pmm_alloc_page();
    KCHECK(dirty != PHYS_NULL);
    memset(phys_to_virt(dirty), 0xAB, PAGE_SIZE);
    pmm_free_page(dirty);

    phys_addr_t page = pmm_alloc_page_zeroed();
    KCHECK(page != PHYS_NULL);
    const uint64_t *p = phys_to_virt(page);
    for (size_t i = 0; i < PAGE_SIZE / 8; i++)
        KCHECK_EQ(p[i], 0);
    pmm_free_page(page);
}

KTEST(pmm_pages_are_distinct)
{
    /* Allocate many pages, stamp each with its own number, then check no
     * stamp was overwritten: two allocations never share a page. */
    enum { N = 512 };
    static phys_addr_t pages[N];
    uint64_t before = free_pages_now();

    for (int i = 0; i < N; i++) {
        pages[i] = pmm_alloc_page();
        KCHECK(pages[i] != PHYS_NULL);
        *(uint64_t *)phys_to_virt(pages[i]) = 0xC0DE000000000000ull | (uint64_t)i;
    }
    for (int i = 0; i < N; i++)
        KCHECK_EQ(*(uint64_t *)phys_to_virt(pages[i]), 0xC0DE000000000000ull | (uint64_t)i);

    /* Free in a scrambled order to exercise the search hint logic. */
    for (int i = 0; i < N; i += 2)
        pmm_free_page(pages[i]);
    for (int i = 1; i < N; i += 2)
        pmm_free_page(pages[i]);

    KCHECK_EQ(free_pages_now(), before);
}

KTEST(pmm_contiguous_allocation)
{
    uint64_t before = free_pages_now();

    phys_addr_t block = pmm_alloc_pages(64);
    KCHECK(block != PHYS_NULL);
    KCHECK(IS_ALIGNED(block, PAGE_SIZE));
    KCHECK_EQ(free_pages_now(), before - 64);

    /* All 64 pages are marked allocated, and are usable as one block. */
    KCHECK_EQ(pmm_check_free(block, 64), PMM_FREE_OK);
    memset(phys_to_virt(block), 0x3C, 64 * PAGE_SIZE);
    const uint8_t *bytes = phys_to_virt(block);
    KCHECK_EQ(bytes[0], 0x3C);
    KCHECK_EQ(bytes[64 * PAGE_SIZE - 1], 0x3C);

    /* Freeing part of a block is allowed (e.g. give back the tail). */
    pmm_free_pages(block + 32 * PAGE_SIZE, 32);
    KCHECK_EQ(free_pages_now(), before - 32);
    pmm_free_pages(block, 32);
    KCHECK_EQ(free_pages_now(), before);
}

KTEST(pmm_rejects_impossible_requests)
{
    /* (The page cache would give pages back when memory runs out: not
     * here, where the count must stay exact.) */
    pmm_shortage_handler saved = pmm_set_shortage_handler(NULL);
    uint64_t before = free_pages_now();

    phys_addr_t none = pmm_alloc_pages(0);
    /* More pages than exist: must fail cleanly, not crash or partially
     * allocate. */
    phys_addr_t too_many = pmm_alloc_pages(before + 1);
    uint64_t after = free_pages_now();
    pmm_set_shortage_handler(saved);
    KCHECK_EQ(none, PHYS_NULL);
    KCHECK_EQ(too_many, PHYS_NULL);
    KCHECK_EQ(after, before);
}

KTEST(pmm_free_validation)
{
    phys_addr_t page = pmm_alloc_page();
    KCHECK(page != PHYS_NULL);

    KCHECK_EQ(pmm_check_free(page, 1), PMM_FREE_OK);
    KCHECK_EQ(pmm_check_free(page + 1, 1), PMM_FREE_MISALIGNED);
    KCHECK_EQ(pmm_check_free(page, 0), PMM_FREE_INVALID_COUNT);
    KCHECK_EQ(pmm_check_free(page, UINT64_MAX / 2), PMM_FREE_INVALID_COUNT);
    KCHECK_EQ(pmm_check_free(0, 1), PMM_FREE_NOT_MANAGED);
    /* Far beyond any RAM we have. */
    KCHECK_EQ(pmm_check_free(0x7f0000000000ull, 1), PMM_FREE_NOT_MANAGED);

    pmm_free_page(page);
    /* Now it's free: freeing again would be a double free. */
    KCHECK_EQ(pmm_check_free(page, 1), PMM_FREE_NOT_ALLOCATED);
}

KTEST(pmm_survives_running_out_of_memory)
{
    /*
     * Allocate EVERY free page until the PMM says "no more", then give them
     * all back. The pages themselves store the list (each page holds the
     * address of the previous one), so the test needs no extra memory.
     */
    pmm_shortage_handler saved = pmm_set_shortage_handler(NULL);    /* (as above) */
    uint64_t before = free_pages_now();
    phys_addr_t list = PHYS_NULL;
    uint64_t allocated = 0;

    for (;;) {
        phys_addr_t page = pmm_alloc_page();
        if (page == PHYS_NULL)
            break;
        *(phys_addr_t *)phys_to_virt(page) = list;
        list = page;
        allocated++;
    }

    /* Read everything while the memory is all taken, give it back, and
     * only then check: a failed check returns from the test, and it must
     * never return holding every page (it once did, on 4 CPUs, and every
     * test after it failed for want of memory - K591). */
    uint64_t free_when_empty = free_pages_now();
    phys_addr_t one_more = pmm_alloc_page();     /* still empty, no crash */
    phys_addr_t two_more = pmm_alloc_pages(2);
    if (one_more != PHYS_NULL)
        pmm_free_page(one_more);
    if (two_more != PHYS_NULL)
        pmm_free_pages(two_more, 2);
    while (list != PHYS_NULL) {
        phys_addr_t next = *(phys_addr_t *)phys_to_virt(list);
        pmm_free_page(list);
        list = next;
    }
    uint64_t free_after = free_pages_now();
    pmm_set_shortage_handler(saved);

    /* Background threads (on several CPUs, the boot's last work) may take
     * or give back a page or two meanwhile: within 8 pages of `before`. */
    KCHECK(allocated + 8 >= before && allocated <= before + 8);
    KCHECK(free_when_empty <= 8);
    KCHECK(one_more == PHYS_NULL || free_when_empty != 0);
    KCHECK(two_more == PHYS_NULL || free_when_empty != 0);
    KCHECK(free_after + 8 >= before && free_after <= before + 8);

    /* And allocation works again afterwards. */
    phys_addr_t page = pmm_alloc_page();
    KCHECK(page != PHYS_NULL);
    pmm_free_page(page);
}

/* ===================================================================
 * The region clean-up (pmm_layout_build), fed memory maps no sane
 * bootloader produces - which is exactly why it must handle them.
 * ================================================================= */

/* A static layout: it is ~1.6 KiB, too big for comfort on a test stack. */
static struct pmm_layout test_layout;

KTEST(pmm_layout_aligns_without_wrapping_around)
{
    /* A base just below 2^64: ALIGN_UP would wrap it to 0 and turn this
     * into a region covering ALL of memory. It must simply vanish. */
    struct pmm_region near_top[] = {
        { 0xFFFFFFFFFFFFF001ull, 0x100, false },
        { UINT64_MAX - 0x10, UINT64_MAX, false },
    };
    KCHECK(pmm_layout_build(near_top, 2, &test_layout));
    KCHECK_EQ(test_layout.count, 0);

    /* Partial pages are cut off at both ends: [0x1001, 0x4001) holds the
     * two whole pages 0x2000 and 0x3000. */
    struct pmm_region partial[] = { { 0x1001, 0x3000, false } };
    KCHECK(pmm_layout_build(partial, 1, &test_layout));
    KCHECK_EQ(test_layout.count, 1);
    KCHECK_EQ(test_layout.regions[0].base, 0x2000);
    KCHECK_EQ(test_layout.regions[0].end, 0x4000);

    /* Less than a page, and nothing at all. */
    struct pmm_region tiny[] = { { 0x5010, 0xF00, false }, { 0x9000, 0, false } };
    KCHECK(pmm_layout_build(tiny, 2, &test_layout));
    KCHECK_EQ(test_layout.count, 0);
    KCHECK(pmm_layout_build(NULL, 0, &test_layout));
    KCHECK_EQ(test_layout.count, 0);
}

KTEST(pmm_layout_ignores_memory_beyond_the_physical_limit)
{
    /* 64 KiB straddling 2^52: the 8 KiB below stays, the 56 KiB above is
     * counted as lost; a region entirely above is lost as a whole. */
    struct pmm_region map[] = {
        { PMM_PHYS_LIMIT - 0x2000, 0x10000, false },
        { PMM_PHYS_LIMIT + 0x100000, 0x4000, false },
    };
    KCHECK(pmm_layout_build(map, 2, &test_layout));
    KCHECK_EQ(test_layout.count, 1);
    KCHECK_EQ(test_layout.regions[0].end, PMM_PHYS_LIMIT);
    KCHECK_EQ(test_layout.lost_pages, 14 + 4);
}

KTEST(pmm_layout_sorts_merges_and_keeps_kinds_apart)
{
    struct pmm_region map[] = {
        { 0x300000, 0x100000, false },      /* given out of order       */
        { 0x100000, 0x100000, false },
        { 0x200000, 0x100000, false },      /* touches both: one region */
        { 0x400000, 0x100000, true },       /* touches, other kind      */
    };
    KCHECK(pmm_layout_build(map, 4, &test_layout));
    KCHECK_EQ(test_layout.count, 2);
    KCHECK_EQ(test_layout.regions[0].base, 0x100000);
    KCHECK_EQ(test_layout.regions[0].end, 0x400000);
    KCHECK(!test_layout.regions[0].waiting);
    KCHECK_EQ(test_layout.regions[1].base, 0x400000);
    KCHECK(test_layout.regions[1].waiting);

    /* OVERLAPPING regions of different kinds: a broken map, refused. */
    struct pmm_region broken[] = {
        { 0x100000, 0x200000, false },
        { 0x200000, 0x100000, true },
    };
    KCHECK(!pmm_layout_build(broken, 2, &test_layout));
    KCHECK(test_layout.conflict);
}

KTEST(pmm_free_accepts_runs_that_cross_touching_regions)
{
    /* A usable region touching a reclaimed one: memtest's 2 MiB run
     * crossed such a border on a real machine and freeing it panicked. */
    struct pmm_region map[] = {
        { 0x100000, 0x100000, false },
        { 0x200000, 0x100000, true },
        { 0x400000, 0x100000, false },       /* a gap before this one */
    };
    KCHECK(pmm_layout_build(map, 3, &test_layout));
    KCHECK_EQ(test_layout.count, 3);
    KCHECK(pmm_layout_covers(&test_layout, 0x100000, 0x200000));
    /* Still waiting: the crossing run is not ours yet. */
    KCHECK(!pmm_layout_covers(&test_layout, 0x1F0000, 0x210000));
    test_layout.regions[1].waiting = false;          /* as pmm_reclaim does */
    KCHECK(pmm_layout_covers(&test_layout, 0x1F0000, 0x210000));
    KCHECK(pmm_layout_covers(&test_layout, 0x100000, 0x300000));
    /* Across the gap, or past the end: never. */
    KCHECK(!pmm_layout_covers(&test_layout, 0x2F0000, 0x410000));
    KCHECK(!pmm_layout_covers(&test_layout, 0x4F0000, 0x510000));
    KCHECK(!pmm_layout_covers(&test_layout, 0x0F0000, 0x110000));
}

/* Audit MM-13: the cover check starts from a binary search. Over a long
 * table of regions with gaps, every edge answers as a walk from the start
 * would: inside each region, at both its ends, across each gap, before
 * the first and after the last. */
KTEST(pmm_layout_covers_finds_the_region_at_every_edge_of_a_long_table)
{
    test_layout.count = 0;
    for (size_t i = 0; i < 200; i++) {
        test_layout.regions[i].base = 0x1000000 + i * 0x20000;   /* 128 KiB apart */
        test_layout.regions[i].end = test_layout.regions[i].base + 0x10000;
        test_layout.regions[i].waiting = false;
    }
    test_layout.count = 200;
    bool right = true;
    for (size_t i = 0; i < 200; i++) {
        phys_addr_t b = test_layout.regions[i].base, e = test_layout.regions[i].end;
        right = right && pmm_layout_covers(&test_layout, b, e);
        right = right && pmm_layout_covers(&test_layout, b, b + 0x1000);
        right = right && pmm_layout_covers(&test_layout, e - 0x1000, e);
        right = right && !pmm_layout_covers(&test_layout, b - 0x1000, b + 0x1000);
        right = right && !pmm_layout_covers(&test_layout, e - 0x1000, e + 0x1000);
        right = right && !pmm_layout_covers(&test_layout, e, e + 0x1000);
    }
    KCHECK(right);
    KCHECK(!pmm_layout_covers(&test_layout, 0x1000, 0x2000));
    KCHECK(!pmm_layout_covers(&test_layout, 0x1000000 + 200 * 0x20000, 0x1000000 + 200 * 0x20000 + 0x1000));
    /* Two touching regions are crossed. */
    test_layout.regions[5].end = test_layout.regions[6].base;
    KCHECK(pmm_layout_covers(&test_layout, test_layout.regions[6].base - 0x1000,
                             test_layout.regions[6].base + 0x1000));
}

KTEST(pmm_layout_merges_even_when_the_table_is_full)
{
    /* PMM_MAX_REGIONS separate regions of 2 pages, 1 MiB apart. */
    static struct pmm_region map[PMM_MAX_REGIONS + 2];
    for (size_t i = 0; i < PMM_MAX_REGIONS; i++)
        map[i] = (struct pmm_region){ 0x1000000 + i * 0x100000, 0x2000, false };
    /* One more that TOUCHES the first: it must merge, costing no slot. */
    map[PMM_MAX_REGIONS] = (struct pmm_region){ 0x1002000, 0x3000, false };
    KCHECK(pmm_layout_build(map, PMM_MAX_REGIONS + 1, &test_layout));
    KCHECK_EQ(test_layout.count, PMM_MAX_REGIONS);
    KCHECK_EQ(test_layout.lost_pages, 0);
    KCHECK_EQ(test_layout.regions[0].end, 0x1005000);

    /* A truly separate extra one: the SMALLEST region is left out - here
     * the new 1-page one - and only its pages are counted as lost. */
    const uint64_t apart = 0x1000000 + (PMM_MAX_REGIONS + 8) * 0x100000ull;   /* past them all */
    map[PMM_MAX_REGIONS + 1] = (struct pmm_region){ apart, 0x1000, false };
    KCHECK(pmm_layout_build(map, PMM_MAX_REGIONS + 2, &test_layout));
    KCHECK_EQ(test_layout.count, PMM_MAX_REGIONS);
    KCHECK_EQ(test_layout.lost_pages, 1);
    for (size_t i = 0; i < test_layout.count; i++)
        KCHECK(test_layout.regions[i].base != apart);
}

/* ===================================================================
 * The live allocator: bitmap and counters must always agree.
 * ================================================================= */

KTEST(pmm_bitmap_matches_counters_through_alloc_and_free)
{
    char problem[128];
    KCHECK(pmm_check_consistency(problem, sizeof problem));

    /* A mix: single pages, contiguous runs, frees in a different order
     * (fragmentation), checked after every phase. */
    enum { SINGLES = 40 };
    phys_addr_t singles[SINGLES];
    for (int i = 0; i < SINGLES; i++) {
        singles[i] = pmm_alloc_page();
        KCHECK(singles[i] != PHYS_NULL);
    }
    phys_addr_t run = pmm_alloc_pages(17);
    KCHECK(run != PHYS_NULL);
    KCHECK(pmm_check_consistency(problem, sizeof problem));

    for (int i = 0; i < SINGLES; i += 2)       /* every other: holes */
        pmm_free_page(singles[i]);
    phys_addr_t run2 = pmm_alloc_pages(3);
    KCHECK(run2 != PHYS_NULL);
    KCHECK(pmm_check_consistency(problem, sizeof problem));

    pmm_free_pages(run, 17);
    pmm_free_pages(run2, 3);
    for (int i = 1; i < SINGLES; i += 2)
        pmm_free_page(singles[i]);
    KCHECK(pmm_check_consistency(problem, sizeof problem));

    /* After the boot, all bootloader memory has been reclaimed. */
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    KCHECK_EQ(stats.waiting_pages, 0);
    KCHECK_EQ(stats.lost_pages, 0);
}

/*
 * Runs of every length around a word's 64 pages, started from a word
 * that is partly used: the whole-word fast path in alloc_pages_once must
 * neither hand out a page twice nor stop a page short. Also times the
 * search, so a change to it shows in the log.
 */
KTEST(pmm_runs_across_whole_free_words_are_exact)
{
    char problem[128];
    uint64_t before = free_pages_now();

    /* One page taken first, so the next run starts inside a word. */
    phys_addr_t odd = pmm_alloc_page();
    KCHECK(odd != PHYS_NULL);

    static const size_t sizes[] = { 1, 2, 63, 64, 65, 127, 128, 129, 191, 256, 300 };
    enum { N = sizeof sizes / sizeof sizes[0] };
    phys_addr_t runs[N];
    for (size_t i = 0; i < N; i++) {
        runs[i] = pmm_alloc_pages(sizes[i]);
        KCHECK(runs[i] != PHYS_NULL);
        if (runs[i] == PHYS_NULL)
            continue;
        KCHECK_EQ(pmm_check_free(runs[i], sizes[i]), PMM_FREE_OK);
        /* No run overlaps an earlier one, or the single page. */
        phys_addr_t end = runs[i] + sizes[i] * PAGE_SIZE;
        KCHECK(odd < runs[i] || odd >= end);
        for (size_t j = 0; j < i; j++) {
            if (runs[j] == PHYS_NULL)
                continue;
            phys_addr_t jend = runs[j] + sizes[j] * PAGE_SIZE;
            KCHECK(end <= runs[j] || runs[i] >= jend);
        }
    }
    KCHECK_EQ(free_pages_now(), before - 1 - (1 + 2 + 63 + 64 + 65 + 127 + 128 + 129 + 191 + 256 + 300));
    KCHECK(pmm_check_consistency(problem, sizeof problem));

    for (size_t i = 0; i < N; i++)
        if (runs[i] != PHYS_NULL)
            pmm_free_pages(runs[i], sizes[i]);
    pmm_free_page(odd);
    KCHECK_EQ(free_pages_now(), before);
    KCHECK(pmm_check_consistency(problem, sizeof problem));

    /* The time a 256-page search takes (allocated and freed again). */
    enum { ROUNDS = 200 };
    uint64_t start = timer_uptime_ns();
    for (int i = 0; i < ROUNDS; i++) {
        phys_addr_t r = pmm_alloc_pages(256);
        KCHECK(r != PHYS_NULL);
        if (r != PHYS_NULL)
            pmm_free_pages(r, 256);
    }
    uint64_t took = timer_uptime_ns() - start;
    kprintf("    pmm: a 256-page run found and freed in %lu ns on average\n",
            took / ROUNDS);
    KCHECK_EQ(free_pages_now(), before);
}

/*
 * Audit MM-8: the run searches take mixed bitmap words by their runs, not
 * bit by bit. A block is cut into holes of many lengths (inside a word,
 * across word edges, exactly 63 and 64 and more) between used pages of
 * 1-4; the word-wise largest run and the first fit for many counts must
 * be exactly what a plain bit-by-bit walk of the same bitmap finds.
 */
/* Cut a fresh block into holes (lengths from `holes`, in turn) between
 * used pages of 1-4 and compare the searches over it; then free it all. */
static bool cut_and_compare(const uint64_t *holes, size_t nholes)
{
    enum { BLOCK = 2048 };
    phys_addr_t block = pmm_alloc_pages(BLOCK);
    if (block == PHYS_NULL)
        return false;
    static const uint64_t gaps[] = { 1, 2, 3, 4 };
    static uint64_t used_at[1100], used_len[1100];  /* one or two per hole; not on the stack */
    size_t used = 0;
    uint64_t at = 0;
    for (size_t i = 0; at < BLOCK && used < 1096; i++) {
        uint64_t gap = gaps[i % 4];
        if (at + gap > BLOCK)
            gap = BLOCK - at;
        used_at[used] = at;
        used_len[used++] = gap;
        at += gap;
        uint64_t hole = holes[i % nholes];
        if (at + hole > BLOCK)
            hole = BLOCK - at;
        if (hole >= 2) {        /* one page would go to a CPU's stash, not the bitmap */
            pmm_free_pages(block + at * PAGE_SIZE, hole);
        } else if (hole == 1) {
            used_at[used] = at;
            used_len[used++] = 1;
        }
        at += hole;
    }
    if (at < BLOCK) {           /* the rest stays used, freed below */
        used_at[used] = at;
        used_len[used++] = BLOCK - at;
    }
    static const uint64_t counts[] = { 1, 2, 3, 4, 5, 6, 8, 13, 14, 31, 32, 40, 41, 62, 63,
                                       64, 65, 66, 70, 71, 100, 127, 128, 129, 300 };
    bool agree = pmm_runs_agree_for_tests(block, BLOCK, counts,
                                          sizeof counts / sizeof counts[0]);
    for (size_t i = 0; i < used; i++)
        pmm_free_pages(block + used_at[i] * PAGE_SIZE, used_len[i]);
    return agree;
}

KTEST(free_runs_are_found_word_by_word_exactly_as_bit_by_bit)
{
    /* Holes inside a word, across word edges, exactly 63 and 64 and more. */
    static const uint64_t mixed[] = { 2, 3, 5, 7, 13, 31, 62, 63, 64, 65, 70, 2, 127, 9 };
    KCHECK(cut_and_compare(mixed, sizeof mixed / sizeof mixed[0]));
    /* Only holes smaller than a word: the largest is inside one. */
    static const uint64_t small[] = { 2, 5, 3, 40, 7, 13, 2, 31 };
    KCHECK(cut_and_compare(small, sizeof small / sizeof small[0]));
}

/*
 * K824: a run below a limit comes from the bitmap below it - one page
 * too, never a CPU's stash (a stashed page can be anywhere, and a 32-bit
 * device got a high one and failed with low memory free).
 */
KTEST(pages_below_a_limit_are_found_there_one_page_too)
{
    /* The lowest free run of two, as a known free place. */
    phys_addr_t a = pmm_alloc_pages_below(2, 1ull << 32);
    KCHECK(a != PHYS_NULL);
    if (a == PHYS_NULL)
        return;
    phys_addr_t limit = ALIGN_UP(a + 2 * PAGE_SIZE, 64 * PAGE_SIZE);
    /* A page surely above the limit, into this CPU's stash, where a
     * one-page allocation from the stash would find it first: the last
     * page of a free run of 128 (lower than a no such run can start, a
     * being the lowest run of two). */
    phys_addr_t big = pmm_alloc_pages(128);
    KCHECK(big != PHYS_NULL && big > a);
    if (big == PHYS_NULL) {
        pmm_free_pages(a, 2);
        return;
    }
    phys_addr_t high = big + 127 * PAGE_SIZE;
    KCHECK(high >= limit);
    pmm_free_pages(big, 127);
    pmm_free_pages(a, 2);                       /* two pages: back to the bitmap */
    pmm_free_pages(high, 1);                    /* one: into a stash */
    /* One page, then (given back) two, below a limit just above that
     * place: first fit, so at or below it - wherever the stashes' pages
     * are. Each with a's two pages free again (taking both at once could
     * leave no second run below the limit: the test then failed by
     * itself, 2 runs in 5). */
    phys_addr_t one = pmm_alloc_pages_below(1, limit);
    KCHECK(one != PHYS_NULL && one <= a);
    if (one != PHYS_NULL)
        pmm_free_pages(one, 1);
    pmm_drain_cpu_caches();             /* (a one-page free goes to a stash) */
    phys_addr_t two = pmm_alloc_pages_below(2, limit);
    KCHECK(two != PHYS_NULL && two <= a);
    if (two != PHYS_NULL)
        pmm_free_pages(two, 2);
    /* Nothing fits below one page (page 0 is never given), nor more pages
     * than lie below the limit. */
    KCHECK_EQ(pmm_alloc_pages_below(1, PAGE_SIZE), PHYS_NULL);
    KCHECK_EQ(pmm_alloc_pages_below(65, 64 * PAGE_SIZE), PHYS_NULL);
    KCHECK_EQ(pmm_alloc_pages_below(0, 1ull << 32), PHYS_NULL);

    /* K855: a limit that is no multiple of 64 pages still offers every
     * page below it. The lowest free page whose index is not the last of
     * its bitmap word (those we hold meanwhile), then a limit one page
     * above it: the page itself must come back. */
    phys_addr_t held[8];
    size_t n_held = 0;
    phys_addr_t low = pmm_alloc_pages_below(1, 1ull << 32);
    while (low != PHYS_NULL && (low / PAGE_SIZE) % 64 == 63 && n_held < 8) {
        held[n_held++] = low;
        low = pmm_alloc_pages_below(1, 1ull << 32);
    }
    KCHECK(low != PHYS_NULL && (low / PAGE_SIZE) % 64 != 63);
    phys_addr_t again = PHYS_NULL;
    if (low != PHYS_NULL) {
        pmm_free_pages(low, 1);         /* back to the bitmap (one page: a stash?) */
        pmm_drain_cpu_caches();
        again = pmm_alloc_pages_below(1, low + PAGE_SIZE);
        if (again != PHYS_NULL)
            pmm_free_pages(again, 1);
    }
    for (size_t i = 0; i < n_held; i++)
        pmm_free_pages(held[i], 1);
    KCHECK(again != PHYS_NULL && again <= low);
}

/*
 * K827: the consistency check must not change what the lockless status
 * check (kfree's double-free guard) sees. It used to clear each stashed
 * page's mark while it looked, so during a check a stashed - free - page
 * read as allocated, and a double free of it could slip through.
 */
static phys_addr_t check_hook_page;
static enum pmm_free_status check_hook_status;

static void status_during_check(void)
{
    check_hook_status = pmm_check_free_page_unlocked(check_hook_page);
}

KTEST(the_consistency_check_leaves_stashed_pages_free_to_the_lockless_check)
{
    phys_addr_t two = pmm_alloc_pages(2);
    KCHECK(two != PHYS_NULL);
    if (two == PHYS_NULL)
        return;
    check_hook_page = two + PAGE_SIZE;
    pmm_free_pages(two + PAGE_SIZE, 1);         /* one page: into a stash */
    enum pmm_free_status before = pmm_check_free_page_unlocked(check_hook_page);
    check_hook_status = PMM_FREE_INVALID_COUNT; /* (not a status it can return) */
    pmm_set_check_hook_for_tests(status_during_check);
    static char problem[160];
    bool ok = pmm_check_consistency(problem, sizeof problem);
    pmm_set_check_hook_for_tests(NULL);
    pmm_free_pages(two, 1);
    KCHECK(ok);
    KCHECK_EQ(before, PMM_FREE_NOT_ALLOCATED);
    KCHECK_EQ(check_hook_status, PMM_FREE_NOT_ALLOCATED);   /* not OK: "allocated" */
}

/* K838: runs of 2-64 pages at a multiple of their own size (the heap's
 * medium slabs: 8 pages at 32 KiB); anything else refused. */
KTEST(aligned_page_runs_start_at_a_multiple_of_their_size)
{
    phys_addr_t a = pmm_alloc_pages_aligned(8), b = pmm_alloc_pages_aligned(8);
    phys_addr_t big = pmm_alloc_pages_aligned(64);
    bool refused = pmm_alloc_pages_aligned(0) == PHYS_NULL &&
                   pmm_alloc_pages_aligned(1) == PHYS_NULL &&
                   pmm_alloc_pages_aligned(12) == PHYS_NULL &&
                   pmm_alloc_pages_aligned(128) == PHYS_NULL;
    bool held = a != PHYS_NULL && pmm_check_free(a, 8) == PMM_FREE_OK &&
                b != PHYS_NULL && pmm_check_free(b, 8) == PMM_FREE_OK;
    if (a != PHYS_NULL)
        pmm_free_pages(a, 8);
    if (b != PHYS_NULL)
        pmm_free_pages(b, 8);
    if (big != PHYS_NULL)
        pmm_free_pages(big, 64);
    KCHECK(a != PHYS_NULL && b != PHYS_NULL && big != PHYS_NULL);
    KCHECK_EQ(a % (8 * PAGE_SIZE), 0);
    KCHECK_EQ(b % (8 * PAGE_SIZE), 0);
    KCHECK_EQ(big % (64 * PAGE_SIZE), 0);
    KCHECK(a != b);
    KCHECK(held);
    KCHECK(refused);
}

/* K842: the aligned search finds exactly the fields a bit-by-bit look
 * finds, prefers high memory, starts from the zone's hint and goes around,
 * and gives the same answer however small its steps (the lock is let go
 * between steps). On bitmaps of the test's own: the real one's layout
 * (one zone on a QEMU machine with 1-2 GiB) can't show the order. */
static unsigned naive_field(uint64_t word, unsigned count)
{
    for (unsigned shift = 0; shift < 64; shift += count) {
        uint64_t mask = count == 64 ? ~0ull : (1ull << count) - 1;
        if (((word >> shift) & mask) == 0)
            return shift;
    }
    return 64;
}

KTEST(aligned_runs_prefer_high_memory_and_start_from_the_last_one)
{
    /* Every field, against the plain loop, on words of many shapes. */
    uint64_t x = 0x9E3779B97F4A7C15ull;
    bool fields_agree = true;
    for (int i = 0; i < 4000 && fields_agree; i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        /* Mostly used words with holes of every size. */
        uint64_t word = i % 4 == 0 ? x : (i % 4 == 1 ? x | (x >> 3) : x & (x << 5));
        if (i < 64)
            word = ~0ull ^ (((i % 2) ? 0xFFull : 0xFFFFull) << i);
        for (unsigned count = 2; count <= 64 && fields_agree; count <<= 1) {
            uint64_t map[1] = { word };
            uint64_t hints[2] = { 0, 0 };
            uint64_t page = pmm_aligned_search_for_tests(map, 1, 1, hints, count, 1);
            unsigned want = naive_field(word, count);
            fields_agree = want == 64 ? page == UINT64_MAX : page == want;
        }
    }
    KCHECK(fields_agree);

    /* Words 0-7 low memory, 8-15 high (split at word 8). A free 8-field
     * in word 2 (low) and in words 9 and 13 (high). */
    uint64_t map[16];
    for (int i = 0; i < 16; i++)
        map[i] = ~0ull;
    map[2] = ~0ull ^ (0xFFull << 16);       /* pages 128 + 16 .. +23 */
    map[9] = ~0ull ^ (0xFFull << 40);
    map[13] = ~0ull ^ (0xFFull << 8);
    for (uint64_t budget = 1; budget <= 64; budget *= 4) {
        uint64_t hints[2] = { 0, 0 };
        KCHECK_EQ(pmm_aligned_search_for_tests(map, 16, 8, hints, 8, budget), 9 * 64 + 40);
        KCHECK_EQ(hints[0], 9u);
        /* From the hint: word 9 again while it has room ... */
        KCHECK_EQ(pmm_aligned_search_for_tests(map, 16, 8, hints, 8, budget), 9 * 64 + 40);
        /* ... then onward to 13, and around to 9 from a hint past it. */
        hints[0] = 10;
        KCHECK_EQ(pmm_aligned_search_for_tests(map, 16, 8, hints, 8, budget), 13 * 64 + 8);
        hints[0] = 14;
        KCHECK_EQ(pmm_aligned_search_for_tests(map, 16, 8, hints, 8, budget), 9 * 64 + 40);
        /* High memory full: low memory, from its own hint. */
        uint64_t full[16];
        for (int i = 0; i < 16; i++)
            full[i] = map[i];
        full[9] = full[13] = ~0ull;
        hints[1] = 5;
        KCHECK_EQ(pmm_aligned_search_for_tests(full, 16, 8, hints, 8, budget), 2 * 64 + 16);
        KCHECK_EQ(hints[1], 2u);
        /* Nothing anywhere. */
        full[2] = ~0ull;
        KCHECK_EQ(pmm_aligned_search_for_tests(full, 16, 8, hints, 8, budget), UINT64_MAX);
        /* No high memory at all (split past the end): one zone. */
        hints[0] = hints[1] = 0;
        KCHECK_EQ(pmm_aligned_search_for_tests(map, 16, 64, hints, 8, budget), 2 * 64 + 16);
    }
    /* A field never straddles a word, and never a misaligned one: free
     * pages 60-67 hold no aligned 8-run (60 is not a multiple of 8). */
    uint64_t edge[2] = { ~0ull ^ (0xFull << 60), ~0ull ^ 0xFull };
    uint64_t hints[2] = { 0, 0 };
    KCHECK_EQ(pmm_aligned_search_for_tests(edge, 2, 2, hints, 8, 64), UINT64_MAX);
    KCHECK_EQ(pmm_aligned_search_for_tests(edge, 2, 2, hints, 4, 64), 60u);
}
