/*
 * dma_test.c - the DMA memory API, on its own.
 *
 * These use no real device (NULL: the tests' pretend hardware), so they
 * check the bookkeeping on any machine: zeroed buffers, the 32-bit limit,
 * every page back after a free, bad requests refused - and that the same
 * NULL is refused outside the tests (K359). What an IOMMU does with a
 * real device is in drivers/iommu/iommu_test.c.
 *
 * dma_records_stay_listed_while_their_iommu_call_runs holds a map, an
 * unmap, a buffer's allocation and its free at the moment before their
 * IOMMU call (dma_set_test_hook) and checks that the pages count as
 * taken all along: before G1b an unmap took its record off the list
 * first, and a second mapping of the same pages passed the check then.
 */
#include "test/ktest.h"
#include "mm/dma.h"
#include "mm/pmm.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "sched/thread.h"
#include "drivers/timer.h"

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
    KCHECK_EQ(dma_unmap_phys(NULL, a, 100), 0);
    KCHECK_EQ(dma_map_phys(NULL, page, 16, DMA_FROM_DEVICE, &b), 0);
    KCHECK_EQ(b, page);
    KCHECK_EQ(dma_unmap_phys(NULL, b, 16), 0);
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

/* ---- a caller held just before its IOMMU call ---------------------------- */

/* The call to hold: the tests' pretend hardware (NULL device) only, at
 * `hold_point`, for `hold_address` - or, with hold_any, the first such
 * call at all (a new buffer, whose address the hook learns). Real
 * devices' calls (drivers running meanwhile) are never held. */
static dma_addr_t hold_address;
static enum dma_test_point hold_point;
static bool hold_any;
static dma_addr_t seen_address;
static volatile bool held, release_held;
static uint32_t hold_timeouts;          /* the main side never let go       */

static void hold_here(enum dma_test_point point, const struct pci_device *dev,
                      dma_addr_t device_address)
{
    if (dev != NULL || point != hold_point)
        return;
    if (__atomic_load_n(&hold_any, __ATOMIC_ACQUIRE)) {
        /* Only the first: whoever comes second goes on at once. */
        if (!__atomic_exchange_n(&hold_any, false, __ATOMIC_ACQ_REL))
            return;
    } else if (device_address != hold_address) {
        return;
    }
    __atomic_store_n(&seen_address, device_address, __ATOMIC_RELEASE);
    __atomic_store_n(&held, true, __ATOMIC_RELEASE);
    uint64_t deadline = timer_uptime_ns() + 5000000000ull;
    while (!__atomic_load_n(&release_held, __ATOMIC_ACQUIRE)) {
        if (timer_uptime_ns() > deadline) {
            __atomic_add_fetch(&hold_timeouts, 1, __ATOMIC_RELAXED);
            break;
        }
        thread_yield();
    }
}

/* Wait (up to 5 s) for the other thread to reach the hook. */
static bool wait_until_held(void)
{
    uint64_t deadline = timer_uptime_ns() + 5000000000ull;
    while (!__atomic_load_n(&held, __ATOMIC_ACQUIRE)) {
        if (timer_uptime_ns() > deadline)
            return false;
        thread_yield();
    }
    return true;
}

/* Arm the hook (address 0 with `any`: the first call at `point`). */
static void hold(enum dma_test_point point, dma_addr_t address, bool any)
{
    hold_point = point;
    hold_address = address;
    __atomic_store_n(&held, false, __ATOMIC_RELAXED);
    __atomic_store_n(&release_held, false, __ATOMIC_RELAXED);
    __atomic_store_n(&hold_any, any, __ATOMIC_RELEASE);
}

static void let_go(void)
{
    __atomic_store_n(&release_held, true, __ATOMIC_RELEASE);
}

/* The calls the held thread makes. */
enum held_call { CALL_MAP, CALL_UNMAP, CALL_ALLOC, CALL_FREE };
static struct {
    enum held_call call;
    phys_addr_t phys;
    dma_addr_t address;
    void *buffer;
    int result;
} held_job;

static int run_held_call(void *argument)
{
    (void)argument;
    switch (held_job.call) {
    case CALL_MAP:
        held_job.result = dma_map_phys(NULL, held_job.phys, 100, DMA_BIDIRECTIONAL,
                                       &held_job.address);
        break;
    case CALL_UNMAP:
        held_job.result = dma_unmap_phys(NULL, held_job.address, 100);
        break;
    case CALL_ALLOC:
        held_job.buffer = dma_alloc_coherent(NULL, 2 * PAGE_SIZE, 0, &held_job.address);
        break;
    case CALL_FREE:
        dma_free_coherent(held_job.buffer, 2 * PAGE_SIZE);
        break;
    }
    return 0;
}

KTEST(dma_records_stay_listed_while_their_iommu_call_runs)
{
    struct dma_stats before, s;
    dma_get_stats(&before);
    phys_addr_t page = pmm_alloc_pages(2);
    KCHECK(page != PHYS_NULL);
    hold_timeouts = 0;
    dma_test_hook saved = dma_set_test_hook(hold_here);
    dma_addr_t other;
    int tidy = 0;               /* the clean-up unmaps (checked at the end:
                                   no check may return while a thread is held) */
    struct thread *t;

    /* 1. A map held before its iommu_map: the pages are taken already,
     *    but it is not a mapping yet (not counted, can't be unmapped). */
    held_job.call = CALL_MAP;
    held_job.phys = page + 50;
    hold(DMA_TEST_BEFORE_MAP, page + 50, false);
    t = thread_create("dma held map", run_held_call, NULL);
    bool map_held = t != NULL && wait_until_held();
    int map_clash = dma_map_phys(NULL, page, 16, DMA_TO_DEVICE, &other);
    if (map_clash == 0)
        tidy |= dma_unmap_phys(NULL, other, 16);        /* (a failure: tidy up) */
    bool map_listed_early = dma_is_mapped(NULL, page + 50, 100);
    dma_get_stats(&s);
    size_t mappings_while_mapping = s.mappings;
    let_go();
    if (t != NULL)
        thread_join(t);
    int map_result = held_job.result;
    dma_addr_t a = held_job.address;
    /* Matched exactly: the address the map gave, and its size. */
    bool exact = dma_is_mapped(NULL, page + 50, 100) && !dma_is_mapped(NULL, page, 100) &&
                 !dma_is_mapped(NULL, page + 50, 99) && !dma_is_mapped(NULL, page + 51, 100);

    /* 2. Its unmap held before iommu_unmap: still taken (the bug: the
     *    record was off the list here, and this second map passed). */
    held_job.call = CALL_UNMAP;
    hold(DMA_TEST_BEFORE_UNMAP, a, false);
    t = map_result == 0 ? thread_create("dma held unmap", run_held_call, NULL) : NULL;
    bool unmap_held = t != NULL && wait_until_held();
    int unmap_clash = dma_map_phys(NULL, page, 16, DMA_FROM_DEVICE, &other);
    if (unmap_clash == 0)
        tidy |= dma_unmap_phys(NULL, other, 16);
    bool mapped_while_unmapping = dma_is_mapped(NULL, a, 100);
    dma_get_stats(&s);
    size_t mappings_while_unmapping = s.mappings;
    let_go();
    if (t != NULL)
        thread_join(t);
    int after_unmap = dma_map_phys(NULL, page, 16, DMA_FROM_DEVICE, &other);
    if (after_unmap == 0)
        tidy |= dma_unmap_phys(NULL, other, 16);

    /* 3. The same for a buffer: its pages are taken from before its
     *    iommu_map until after its iommu_unmap. */
    held_job.call = CALL_ALLOC;
    held_job.buffer = NULL;
    hold(DMA_TEST_BEFORE_MAP, 0, true); /* its address: from the hook */
    t = thread_create("dma held alloc", run_held_call, NULL);
    bool alloc_held = t != NULL && wait_until_held();
    dma_addr_t buffer_address = __atomic_load_n(&seen_address, __ATOMIC_ACQUIRE);
    int alloc_clash = alloc_held ? dma_map_phys(NULL, buffer_address + PAGE_SIZE, 8,
                                                DMA_TO_DEVICE, &other) : 0;
    if (alloc_held && alloc_clash == 0)
        tidy |= dma_unmap_phys(NULL, other, 8);
    dma_get_stats(&s);
    size_t buffers_while_mapping = s.buffers;
    let_go();
    if (t != NULL)
        thread_join(t);
    __atomic_store_n(&hold_any, false, __ATOMIC_RELEASE);  /* (if never reached) */
    bool allocated = held_job.buffer != NULL && held_job.address == buffer_address;

    held_job.call = CALL_FREE;
    hold(DMA_TEST_BEFORE_UNMAP, buffer_address, false);
    t = allocated ? thread_create("dma held free", run_held_call, NULL) : NULL;
    bool free_held = t != NULL && wait_until_held();
    int free_clash = free_held ? dma_map_phys(NULL, buffer_address, 8, DMA_TO_DEVICE, &other)
                               : 0;
    if (free_held && free_clash == 0)
        tidy |= dma_unmap_phys(NULL, other, 8);
    dma_get_stats(&s);
    size_t buffers_while_freeing = s.buffers;
    let_go();
    if (t != NULL)
        thread_join(t);

    dma_set_test_hook(saved);
    struct dma_stats after;
    dma_get_stats(&after);
    if (page != PHYS_NULL)
        pmm_free_pages(page, 2);

    KCHECK(map_held);
    KCHECK_EQ(map_clash, -EBUSY);
    KCHECK(!map_listed_early);
    KCHECK_EQ(mappings_while_mapping, before.mappings);
    KCHECK_EQ(map_result, 0);
    KCHECK_EQ(a, page + 50);
    KCHECK(exact);
    KCHECK(unmap_held);
    KCHECK_EQ(unmap_clash, -EBUSY);
    KCHECK(!mapped_while_unmapping);
    KCHECK_EQ(mappings_while_unmapping, before.mappings + 1);   /* until the IOMMU is done */
    KCHECK_EQ(after_unmap, 0);
    KCHECK(alloc_held);
    KCHECK_EQ(alloc_clash, -EBUSY);
    KCHECK_EQ(buffers_while_mapping, before.buffers);
    KCHECK(allocated);
    KCHECK(free_held);
    KCHECK_EQ(free_clash, -EBUSY);
    KCHECK_EQ(buffers_while_freeing, before.buffers + 1);
    KCHECK_EQ(hold_timeouts, 0);
    KCHECK_EQ(after.mappings, before.mappings);
    KCHECK_EQ(after.mapped_pages, before.mapped_pages);
    KCHECK_EQ(after.buffers, before.buffers);
    KCHECK_EQ(after.failures, before.failures + 4);     /* the four clashes */
    KCHECK_EQ(tidy, 0);
}

/*
 * K826: a freed DMA buffer leaves nothing of what the device moved in free
 * memory (a disk's sectors may be an encrypted volume's plain text).
 */
KTEST(a_freed_dma_buffer_leaves_no_data_in_free_memory)
{
    dma_addr_t device = 0;
    uint8_t *buffer = dma_alloc_coherent(NULL, 2 * PAGE_SIZE, 0, &device);
    KCHECK(buffer != NULL);
    if (buffer == NULL)
        return;
    memset(buffer, 0xA5, 2 * PAGE_SIZE);
    const uint8_t *after = phys_to_virt((phys_addr_t)device);   /* identity: no IOMMU here */
    dma_free_coherent(buffer, 2 * PAGE_SIZE);
    size_t left = 0;
    for (size_t i = 0; i < 2 * PAGE_SIZE; i++)
        left += after[i] == 0xA5;
    KCHECK_EQ(left, 0);
}
