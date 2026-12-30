/*
 * mm_bench.c - benchmarks of the memory manager (src/test/kbench.h).
 *
 * `make bench KBENCH=mm` runs them. They are the "before" and "after" of
 * every change to src/mm: the page allocator, the kernel heap, page
 * tables and DMA buffers, each alone and with several threads at once
 * (lock contention). A suite leaves memory exactly as it found it.
 *
 * What each number means, and why it is here:
 *   mm.pmm      one page, a zeroed page, runs of 8-256 pages, and the
 *               worst case of a run search in fragmented memory (it runs
 *               with interrupts off: its latency is the interrupt latency
 *               it causes); the same for an aligned 8-page run (the
 *               heap's medium slabs, K842).
 *   mm.kheap    every slab class, the large blocks kept for reuse and the
 *               ones that are not, a burst that makes and frees slabs,
 *               krealloc growing a buffer.
 *   mm.vmm      kernel blocks (a guard page, mapping, a TLB shootdown on
 *               free), one user page mapped and unmapped, an address
 *               space made and destroyed, a lookup.
 *   mm.dma      a coherent buffer allocated and freed.
 *   mm.parallel the heap, the page allocator and kernel blocks from 1, 2
 *               and 4 threads at once.
 */
#include <stdint.h>
#include "test/kbench.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/vmm.h"
#include "mm/dma.h"
#include "mm/compressed.h"
#include "mm/memory.h"
#include "lib/string.h"

/* --------------------------------------------------------------- pmm -- */

static void pmm_one(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++) {
        phys_addr_t p = pmm_alloc_page();
        if (p != PHYS_NULL)
            pmm_free_page(p);
    }
}

static void pmm_one_zeroed(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++) {
        phys_addr_t p = pmm_alloc_page_zeroed();
        if (p != PHYS_NULL)
            pmm_free_page(p);
    }
}

static void pmm_run(void *arg, uint64_t n)
{
    size_t pages = (size_t)(uintptr_t)arg;
    for (uint64_t i = 0; i < n; i++) {
        phys_addr_t p = pmm_alloc_pages(pages);
        if (p != PHYS_NULL)
            pmm_free_pages(p, pages);
    }
}

static void pmm_aligned(void *arg, uint64_t n)
{
    size_t pages = (size_t)(uintptr_t)arg;
    for (uint64_t i = 0; i < n; i++) {
        phys_addr_t p = pmm_alloc_pages_aligned(pages);
        if (p != PHYS_NULL)
            pmm_free_pages(p, pages);
    }
}

/* Fragment FRAG_PAGES pages of memory: take them one by one, give back
 * every other one. The run searches then meet thousands of single holes
 * before memory where a run fits. */
#define FRAG_PAGES 8192         /* 32 MiB */

KBENCH(mm_pmm)
{
    kbench_time(kb, "alloc_free_page", pmm_one, NULL);
    kbench_time(kb, "alloc_free_page_zeroed", pmm_one_zeroed, NULL);
    kbench_time(kb, "alloc_free_run_8", pmm_run, (void *)(uintptr_t)8);
    kbench_time(kb, "alloc_free_run_64", pmm_run, (void *)(uintptr_t)64);
    kbench_time(kb, "alloc_free_run_256", pmm_run, (void *)(uintptr_t)256);

    phys_addr_t *held = kmalloc(FRAG_PAGES * sizeof *held);
    if (held == NULL) {
        kbench_fail(kb, "no memory for the fragmentation list");
        return;
    }
    size_t got = 0;
    while (got < FRAG_PAGES) {
        phys_addr_t p = pmm_alloc_page();
        if (p == PHYS_NULL)
            break;
        held[got++] = p;
    }
    for (size_t i = 0; i < got; i += 2)
        pmm_free_page(held[i]);
    if (got < FRAG_PAGES)
        kbench_fail(kb, "only %zu of %d pages to fragment", got, FRAG_PAGES);
    else {
        kbench_time(kb, "alloc_free_run_64_fragmented", pmm_run, (void *)(uintptr_t)64);
        /* Each search one by one: its worst case is time with interrupts
         * off on this processor. */
        kbench_latency_begin(kb);
        for (int i = 0; i < 2000; i++) {
            uint64_t start = kbench_now_ns();
            phys_addr_t p = pmm_alloc_pages(256);
            uint64_t took = kbench_now_ns() - start;
            if (p == PHYS_NULL) {
                kbench_fail(kb, "a 256-page run was refused");
                break;
            }
            pmm_free_pages(p, 256);
            kbench_record(kb, took);
        }
        kbench_latency_end(kb, "run_256_search_fragmented");
        /* The heap's medium slabs (K838): 8 pages at a multiple of 32 KiB,
         * one search at a time with interrupts off (K842). */
        kbench_time(kb, "alloc_free_aligned_8_fragmented", pmm_aligned, (void *)(uintptr_t)8);
        kbench_latency_begin(kb);
        for (int i = 0; i < 2000; i++) {
            uint64_t start = kbench_now_ns();
            phys_addr_t p = pmm_alloc_pages_aligned(8);
            uint64_t took = kbench_now_ns() - start;
            if (p == PHYS_NULL) {
                kbench_fail(kb, "an aligned 8-page run was refused");
                break;
            }
            pmm_free_pages(p, 8);
            kbench_record(kb, took);
        }
        kbench_latency_end(kb, "aligned_8_search_fragmented");
        /* The heap calls the aligned search with interrupts already off
         * (its cache lock), so for it a whole search is one stretch with
         * interrupts off, however often pmm_lock is let go. Its worst case
         * is a search that finds nothing: here over the bitmap of a 16 GiB
         * machine (the Legion's size) with every other page used, so no
         * word has an aligned 8-page field. */
        {
            const uint64_t words = (16ull << 30) / PAGE_SIZE / 64;
            uint64_t *map = kmalloc(words * sizeof *map);
            if (map == NULL)
                kbench_fail(kb, "no memory for the 16 GiB bitmap");
            else {
                for (uint64_t w = 0; w < words; w++)
                    map[w] = 0x5555555555555555ull;
                kbench_latency_begin(kb);
                for (int i = 0; i < 50; i++) {
                    uint64_t hints[2] = { 0, 0 };
                    uint64_t start = kbench_now_ns();
                    uint64_t found = pmm_aligned_search_for_tests(
                        map, words, (0x100000000ull / PAGE_SIZE / 64), hints, 8, 256);
                    uint64_t took = kbench_now_ns() - start;
                    if (found != UINT64_MAX) {
                        kbench_fail(kb, "the full bitmap had an aligned run");
                        break;
                    }
                    kbench_record(kb, took);
                }
                kbench_latency_end(kb, "aligned_8_search_miss_16gib");
                kfree(map);
            }
        }
        /* Single pages, one by one, while the holes fill: the hint and
         * the word scan. */
        kbench_latency_begin(kb);
        phys_addr_t *singles = kmalloc(FRAG_PAGES / 2 * sizeof *singles);
        size_t taken = 0;
        if (singles == NULL)
            kbench_fail(kb, "no memory for the single pages");
        while (singles != NULL && taken < FRAG_PAGES / 2) {
            uint64_t start = kbench_now_ns();
            phys_addr_t p = pmm_alloc_page();
            uint64_t took = kbench_now_ns() - start;
            if (p == PHYS_NULL)
                break;
            singles[taken++] = p;
            kbench_record(kb, took);
        }
        kbench_latency_end(kb, "single_page_into_holes");
        for (size_t i = 0; i < taken; i++)
            pmm_free_page(singles[i]);
        kfree(singles);
    }
    for (size_t i = 1; i < got; i += 2)
        pmm_free_page(held[i]);
    kfree(held);
}

/* ------------------------------------------------------------- kheap -- */

static void heap_one(void *arg, uint64_t n)
{
    size_t size = (size_t)(uintptr_t)arg;
    for (uint64_t i = 0; i < n; i++)
        kfree(kmalloc(size));
}

static void heap_zeroed_512(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++)
        kfree(kzalloc(512));
}

/* 256 objects of 64 bytes, then all freed: new slabs made and given
 * back, the partial lists walked. */
#define BURST 256
static void heap_burst(void *arg, uint64_t n)
{
    void **slots = arg;
    for (uint64_t i = 0; i < n; i++) {
        for (int k = 0; k < BURST; k++)
            slots[k] = kmalloc(64);
        for (int k = 0; k < BURST; k++)
            kfree(slots[k]);
    }
}

/* A buffer grown from 16 bytes to 64 KiB by doubling (as a growing list
 * or string would), then freed. */
static void heap_realloc_grow(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++) {
        void *p = NULL;
        for (size_t size = 16; size <= 65536; size *= 2) {
            void *q = krealloc(p, size);
            if (q == NULL)
                break;
            p = q;
        }
        kfree(p);
    }
}

KBENCH(mm_kheap)
{
    /* 2k-8k: large blocks kept for reuse until K838, medium slabs since
     * (the labels kept for comparison with older runs). */
    static const size_t sizes[] = { 16, 64, 256, 1024, 2048, 4096, 8192, 65536, 262144 };
    static const char *const labels[] = {
        "kmalloc_free_16", "kmalloc_free_64", "kmalloc_free_256", "kmalloc_free_1024",
        "kmalloc_free_2k_kept", "kmalloc_free_4k", "kmalloc_free_8k_kept",
        "kmalloc_free_64k_kept", "kmalloc_free_256k_mapped",
    };
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
        kbench_time(kb, labels[i], heap_one, (void *)(uintptr_t)sizes[i]);
    kbench_time(kb, "kzalloc_free_512", heap_zeroed_512, NULL);
    void *slots[BURST];
    kbench_time(kb, "burst_64x256", heap_burst, slots);
    kbench_time(kb, "krealloc_grow_16_to_64k", heap_realloc_grow, NULL);
    kheap_trim();
}

/* --------------------------------------------------------------- vmm -- */

static void vmm_block(void *arg, uint64_t n)
{
    size_t pages = (size_t)(uintptr_t)arg;
    for (uint64_t i = 0; i < n; i++) {
        void *p = vmm_alloc(pages, VMM_WRITE);
        if (p != NULL)
            vmm_free(p, pages);
    }
}

struct user_page {
    struct address_space *space;
    phys_addr_t frame;
};

#define BENCH_USER_VA 0x400000ull

static void vmm_user_map_unmap(void *arg, uint64_t n)
{
    struct user_page *u = arg;
    for (uint64_t i = 0; i < n; i++) {
        if (vmm_map_page(u->space, BENCH_USER_VA, u->frame, VMM_USER | VMM_WRITE) == 0)
            vmm_unmap_page(u->space, BENCH_USER_VA, NULL);
    }
}

static void vmm_space(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++)
        vmm_space_destroy(vmm_space_create());
}

static void vmm_lookup(void *arg, uint64_t n)
{
    struct user_page *u = arg;
    for (uint64_t i = 0; i < n; i++) {
        phys_addr_t pa;
        vmm_query(u->space, BENCH_USER_VA, &pa, NULL);
    }
}

KBENCH(mm_vmm)
{
    kbench_time(kb, "kernel_block_1_page", vmm_block, (void *)(uintptr_t)1);
    kbench_time(kb, "kernel_block_16_pages", vmm_block, (void *)(uintptr_t)16);
    struct user_page u = { .space = vmm_space_create(), .frame = pmm_alloc_page() };
    if (u.space == NULL || u.frame == PHYS_NULL) {
        kbench_fail(kb, "no address space or frame for the user-page benchmarks");
    } else {
        kbench_time(kb, "user_page_map_unmap", vmm_user_map_unmap, &u);
        if (vmm_map_page(u.space, BENCH_USER_VA, u.frame, VMM_USER | VMM_WRITE) == 0) {
            kbench_time(kb, "query", vmm_lookup, &u);
            vmm_unmap_page(u.space, BENCH_USER_VA, NULL);
        } else {
            kbench_fail(kb, "the user page could not be mapped for the lookup");
        }
    }
    if (u.space != NULL)
        vmm_space_destroy(u.space);
    if (u.frame != PHYS_NULL)
        pmm_free_page(u.frame);
    kbench_time(kb, "address_space_create_destroy", vmm_space, NULL);
}

/* --------------------------------------------------------------- dma -- */

static void dma_buffer(void *arg, uint64_t n)
{
    size_t bytes = (size_t)(uintptr_t)arg;
    for (uint64_t i = 0; i < n; i++) {
        dma_addr_t at;
        void *p = dma_alloc_coherent(NULL, bytes, 0, &at);
        if (p != NULL)
            dma_free_coherent(p, bytes);
    }
}

KBENCH(mm_dma)
{
    /* No device: the tests' pretend hardware (dma.h); with an IOMMU the
     * mapping would add the IOMMU's own cost, measured with the drivers. */
    kbench_time(kb, "coherent_4k", dma_buffer, (void *)(uintptr_t)4096);
    kbench_time(kb, "coherent_64k", dma_buffer, (void *)(uintptr_t)65536);
}

/* ---------------------------------------------------------- parallel -- */

static void par_heap(void *arg, unsigned thread, uint64_t n)
{
    (void)arg;
    (void)thread;
    for (uint64_t i = 0; i < n; i++)
        kfree(kmalloc(64));
}

static void par_pmm(void *arg, unsigned thread, uint64_t n)
{
    (void)arg;
    (void)thread;
    for (uint64_t i = 0; i < n; i++) {
        phys_addr_t p = pmm_alloc_page();
        if (p != PHYS_NULL)
            pmm_free_page(p);
    }
}

static void par_block(void *arg, unsigned thread, uint64_t n)
{
    (void)arg;
    (void)thread;
    for (uint64_t i = 0; i < n; i++) {
        void *p = vmm_alloc(1, VMM_WRITE);
        if (p != NULL)
            vmm_free(p, 1);
    }
}

KBENCH(mm_parallel)
{
    static const unsigned counts[] = { 1, 2, 4 };
    static const char *const heap[] = { "kmalloc_64_1_thread", "kmalloc_64_2_threads",
                                        "kmalloc_64_4_threads" };
    static const char *const pmm[] = { "page_1_thread", "page_2_threads", "page_4_threads" };
    static const char *const block[] = { "kernel_block_1_thread", "kernel_block_2_threads",
                                         "kernel_block_4_threads" };
    for (int i = 0; i < 3; i++)
        kbench_parallel(kb, heap[i], counts[i], par_heap, NULL);
    for (int i = 0; i < 3; i++)
        kbench_parallel(kb, pmm[i], counts[i], par_pmm, NULL);
    for (int i = 0; i < 3; i++)
        kbench_parallel(kb, block[i], counts[i], par_block, NULL);
    kheap_trim();
}

/* -------------------------------------------------------- compressed -- */
/*
 * K851 (docs/COMPRESSED_MEMORY.md): what a cold page costs to compress,
 * what bringing it back costs, and the whole fault-side step (decompress
 * into a fresh frame and map it) through the vmm. Text compresses about
 * 3:1, like most program data; an all-zero page takes no pool space.
 */
struct compress_bench {
    uint8_t *page;                  /* the source page (text)              */
    uint8_t *zero;                  /* an all-zero page                    */
    uint8_t *out;                   /* where loads go                      */
    uint64_t handle;                /* one stored copy of `page`           */
    struct address_space *space;
    phys_addr_t frame;              /* `page`'s frame                      */
};

static void compress_store_free(void *arg, uint64_t n)
{
    struct compress_bench *b = arg;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t h;
        if (compressed_store(b->page, &h) == 0)
            compressed_free(h);
    }
}

static void compress_store_zero(void *arg, uint64_t n)
{
    struct compress_bench *b = arg;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t h;
        if (compressed_store(b->zero, &h) == 0)
            compressed_free(h);
    }
}

static void compress_load(void *arg, uint64_t n)
{
    struct compress_bench *b = arg;
    for (uint64_t i = 0; i < n; i++)
        (void)compressed_load(b->handle, b->out);
}

/* Park the mapped page, store it, then bring it back as a fault would. */
static void compress_round_trip(void *arg, uint64_t n)
{
    struct compress_bench *b = arg;
    const unsigned flags = VMM_USER | VMM_WRITE;
    for (uint64_t i = 0; i < n; i++) {
        struct vmm_parked_page list[1];
        struct vmm_unmap_batch batch = { 0 };
        uintptr_t next = 0;
        int64_t parked = vmm_park_scan(b->space, BENCH_USER_VA, 1, true, &batch, list, 1, &next);
        vmm_unmap_batch_flush(&batch);
        uint64_t h;
        if (parked != 1 || compressed_store(b->page, &h) != 0) {
            (void)vmm_park_restore(b->space, BENCH_USER_VA, b->frame, flags, false);
            continue;
        }
        if (vmm_park_finish(b->space, BENCH_USER_VA, b->frame, h) != 0) {
            compressed_free(h);
            continue;
        }
        /* The same frame stands in for the fresh one a fault would take. */
        if (vmm_unpark_compressed(b->space, BENCH_USER_VA, h, b->frame, flags,
                                  compressed_load) == 0)
            compressed_free(h);
    }
}

KBENCH(mm_compressed)
{
    struct compress_bench b = { 0 };
    phys_addr_t zero_frame = pmm_alloc_page_zeroed(), out_frame = pmm_alloc_page();
    b.frame = pmm_alloc_page();
    b.space = vmm_space_create();
    if (zero_frame == PHYS_NULL || out_frame == PHYS_NULL || b.frame == PHYS_NULL ||
        b.space == NULL) {
        kbench_fail(kb, "no pages or address space for the compression benchmarks");
    } else {
        b.page = phys_to_virt(b.frame);
        b.zero = phys_to_virt(zero_frame);
        b.out = phys_to_virt(out_frame);
        static const char words[] = "cold program data, squeezed while nobody looks ";
        for (size_t i = 0; i < PAGE_SIZE; i++)
            b.page[i] = (uint8_t)words[(i * 7 + i / 64) % (sizeof words - 1)];
        kbench_time(kb, "store_free_text_page", compress_store_free, &b);
        kbench_time(kb, "store_free_zero_page", compress_store_zero, &b);
        if (compressed_store(b.page, &b.handle) == 0) {
            kbench_time(kb, "load_text_page", compress_load, &b);
            compressed_free(b.handle);
        } else {
            kbench_fail(kb, "the text page did not compress");
        }
        if (vmm_map_page(b.space, BENCH_USER_VA, b.frame, VMM_USER | VMM_WRITE) == 0) {
            kbench_time(kb, "park_store_bring_back", compress_round_trip, &b);
            vmm_unmap_page(b.space, BENCH_USER_VA, NULL);
        } else {
            kbench_fail(kb, "the page could not be mapped for the round trip");
        }
    }
    if (b.space != NULL)
        vmm_space_destroy(b.space);
    if (b.frame != PHYS_NULL)
        pmm_free_page(b.frame);
    if (zero_frame != PHYS_NULL)
        pmm_free_page(zero_frame);
    if (out_frame != PHYS_NULL)
        pmm_free_page(out_frame);
}
