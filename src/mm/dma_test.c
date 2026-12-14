/*
 * dma_test.c - the DMA memory API, on its own.
 *
 * These use no real device (NULL: the tests' pretend hardware), so they
 * check the bookkeeping on any machine: zeroed buffers, the 32-bit limit,
 * every page back after a free, bad requests refused - and that the same
 * NULL is refused outside the tests (K359). What an IOMMU does with a
 * real device is in drivers/iommu/iommu_test.c.
 */
#include "test/ktest.h"
#include "mm/dma.h"
#include "mm/pmm.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"

static uint64_t free_pages(void)
{
    struct pmm_stats s;
    pmm_get_stats(&s);
    return s.free_pages;
}

KTEST(dma_buffers_are_zeroed_counted_and_given_back)
{
    struct dma_stats before, during, after;
    dma_get_stats(&before);
    uint64_t pages = free_pages();

    dma_addr_t a = 1, b = 1;
    uint8_t *one = dma_alloc_coherent(NULL, 100, 0, &a);
    uint8_t *three = dma_alloc_coherent(NULL, 3 * PAGE_SIZE - 5, 0, &b);
    KCHECK(one != NULL && three != NULL);
    KCHECK(a != 0 && b != 0);
    KCHECK(IS_ALIGNED(a, PAGE_SIZE) && IS_ALIGNED((uintptr_t)one, PAGE_SIZE));
    /* Without a device to translate for, the device address is the
     * physical one; the CPU uses the pointer. */
    KCHECK_EQ(a, virt_to_phys(one));
    KCHECK_EQ(b, virt_to_phys(three));
    for (size_t i = 0; i < 3 * PAGE_SIZE; i++)
        KCHECK(three[i] == 0);
    memset(three, 0xEE, 3 * PAGE_SIZE);         /* all of it is ours */

    dma_get_stats(&during);
    KCHECK_EQ(during.buffers, before.buffers + 2);
    KCHECK_EQ(during.buffer_pages, before.buffer_pages + 4);
    KCHECK_EQ(free_pages(), pages - 4);

    dma_free_coherent(three, 3 * PAGE_SIZE - 5);
    dma_free_coherent(one, 100);
    dma_free_coherent(NULL, 7);                 /* ignored, like kfree(NULL) */
    dma_get_stats(&after);
    KCHECK_EQ(after.buffers, before.buffers);
    KCHECK_EQ(after.buffer_pages, before.buffer_pages);
    KCHECK_EQ(free_pages(), pages);
}

KTEST(dma_32bit_buffers_stay_below_4_gib)
{
    dma_addr_t a;
    void *p = dma_alloc_coherent(NULL, 64 * 1024, DMA_32BIT, &a);
    KCHECK(p != NULL);
    KCHECK(a + 64 * 1024 <= (1ull << 32));
    dma_free_coherent(p, 64 * 1024);
}

KTEST(dma_refuses_bad_requests)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    dma_addr_t a = 1;
    KCHECK(dma_alloc_coherent(NULL, 0, 0, &a) == NULL);
    KCHECK_EQ(a, 0);
    a = 1;
    KCHECK(dma_alloc_coherent(NULL, 4096, 0x80, &a) == NULL);      /* unknown flag */
    KCHECK_EQ(a, 0);
    KCHECK(dma_alloc_coherent(NULL, (size_t)1 << 62, 0, &a) == NULL); /* too large */
    /* Sizes whose rounding up to pages would wrap around, and the cap. */
    a = 1;
    KCHECK(dma_alloc_coherent(NULL, SIZE_MAX, 0, &a) == NULL);
    KCHECK_EQ(a, 0);
    KCHECK(dma_alloc_coherent(NULL, SIZE_MAX - PAGE_SIZE + 2, 0, &a) == NULL);
    KCHECK(dma_alloc_coherent(NULL, DMA_MAX_BYTES + 1, 0, &a) == NULL);

    phys_addr_t page = pmm_alloc_page();
    KCHECK(page != PHYS_NULL);
    KCHECK_EQ(dma_map_phys(NULL, page, 0, DMA_TO_DEVICE, &a), -EINVAL);
    KCHECK_EQ(dma_map_phys(NULL, page, 16, 0, &a), -EINVAL);
    KCHECK_EQ(dma_map_phys(NULL, page, 16, 8, &a), -EINVAL);
    KCHECK_EQ(dma_map_phys(NULL, PHYS_NULL, 16, DMA_TO_DEVICE, &a), -EINVAL);
    KCHECK_EQ(dma_map_phys(NULL, ~0ull - 8, 16, DMA_TO_DEVICE, &a), -EINVAL);
    KCHECK_EQ(dma_map_phys(NULL, page, SIZE_MAX, DMA_TO_DEVICE, &a), -EINVAL);
    KCHECK_EQ(dma_map_phys(NULL, page, DMA_MAX_BYTES + 1, DMA_TO_DEVICE, &a), -EINVAL);
    KCHECK_EQ(dma_map_phys(NULL, (1ull << 52) - 8, 16, DMA_TO_DEVICE, &a), -EINVAL);
    dma_get_stats(&after);
    KCHECK_EQ(after.failures, before.failures + 14);
    KCHECK_EQ(after.buffers, before.buffers);
    pmm_free_page(page);
}

KTEST(dma_map_phys_keeps_the_offset_and_refuses_a_second_mapping)
{
    struct dma_stats before, during, after;
    dma_get_stats(&before);
    phys_addr_t page = pmm_alloc_pages(2);
    KCHECK(page != PHYS_NULL);
    dma_addr_t a, b;
    /* 100 bytes across a page boundary: both pages are mapped. */
    KCHECK_EQ(dma_map_phys(NULL, page + PAGE_SIZE - 50, 100, DMA_BIDIRECTIONAL, &a), 0);
    KCHECK_EQ(a, page + PAGE_SIZE - 50);
    dma_get_stats(&during);
    KCHECK_EQ(during.mappings, before.mappings + 1);
    KCHECK_EQ(during.mapped_pages, before.mapped_pages + 2);
    /* Overlapping the same pages for the same device: refused (the first
     * unmap would take both away). */
    KCHECK_EQ(dma_map_phys(NULL, page, 16, DMA_FROM_DEVICE, &b), -EBUSY);
    dma_unmap_phys(NULL, a, 100);
    KCHECK_EQ(dma_map_phys(NULL, page, 16, DMA_FROM_DEVICE, &b), 0);
    KCHECK_EQ(b, page);
    dma_unmap_phys(NULL, b, 16);
    dma_get_stats(&after);
    KCHECK_EQ(after.mappings, before.mappings);
    KCHECK_EQ(after.mapped_pages, before.mapped_pages);
    pmm_free_pages(page, 2);
}

/*
 * No device outside the tests (dma.h, K359): a driver passing NULL by
 * mistake is refused - a buffer mapped for no device would be out of its
 * real device's reach behind an IOMMU. The test steps out of "tests
 * running" for the two calls only (a panic in between would then not end
 * QEMU at once; the run would still fail, by its time-out).
 */
KTEST(dma_refuses_no_device_outside_the_tests)
{
    struct dma_stats before, after;
    dma_get_stats(&before);
    phys_addr_t page = pmm_alloc_page();
    KCHECK(page != PHYS_NULL);
    dma_addr_t a = 1, b = 1;
    kprintf("(two refusals logged as [FAILED] next: expected) ");
    ktest_mark_running(false);
    void *p = dma_alloc_coherent(NULL, PAGE_SIZE, 0, &a);
    int mapped = dma_map_phys(NULL, page, 16, DMA_TO_DEVICE, &b);
    ktest_mark_running(true);
    KCHECK(p == NULL);
    KCHECK_EQ(a, 0);
    KCHECK_EQ(mapped, -EINVAL);
    KCHECK_EQ(b, 0);
    dma_get_stats(&after);
    KCHECK_EQ(after.failures, before.failures + 2);
    KCHECK_EQ(after.buffers, before.buffers);
    KCHECK_EQ(after.mappings, before.mappings);
    /* And inside the tests the same calls are served (the pretend
     * hardware above relies on it). */
    p = dma_alloc_coherent(NULL, PAGE_SIZE, 0, &a);
    KCHECK(p != NULL);
    dma_free_coherent(p, PAGE_SIZE);
    if (page != PHYS_NULL)
        pmm_free_page(page);
}
