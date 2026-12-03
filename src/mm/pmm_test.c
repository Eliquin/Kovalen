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
    uint64_t before = free_pages_now();

    KCHECK_EQ(pmm_alloc_pages(0), PHYS_NULL);
    /* More pages than exist: must fail cleanly, not crash or partially
     * allocate. */
    KCHECK_EQ(pmm_alloc_pages(before + 1), PHYS_NULL);
    KCHECK_EQ(free_pages_now(), before);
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

    KCHECK_EQ(allocated, before);
    KCHECK_EQ(free_pages_now(), 0);
    KCHECK_EQ(pmm_alloc_page(), PHYS_NULL);     /* still empty, no crash */
    KCHECK_EQ(pmm_alloc_pages(2), PHYS_NULL);

    while (list != PHYS_NULL) {
        phys_addr_t next = *(phys_addr_t *)phys_to_virt(list);
        pmm_free_page(list);
        list = next;
    }
    KCHECK_EQ(free_pages_now(), before);

    /* And allocation works again afterwards. */
    phys_addr_t page = pmm_alloc_page();
    KCHECK(page != PHYS_NULL);
    pmm_free_page(page);
}
