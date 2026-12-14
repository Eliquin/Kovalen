/*
 * mm_stress_test.c - the memory manager under load from several threads.
 *
 * Four threads each keep up to 48 pieces of memory of every kind the
 * kernel hands out - single pages, runs of pages, heap blocks of every
 * size class and large ones, kernel blocks, DMA buffers - and at random
 * take a new one or give one back, 6000 times each. Every piece is filled
 * with a pattern that names its thread and slot, and checked just before
 * it is given back: a page or block handed to two owners at once, or
 * written after being freed, shows as somebody else's pattern.
 *
 * Afterwards: every page and every heap block came back (exact counts
 * after kheap_trim and the batched flush; pages counted with the kernel
 * area's page tables, as leakcheck.h explains), no empty table is kept, and the page allocator and the heap pass their own
 * consistency checks. With TEST_SMP=4 the threads really run at once.
 * `make test-one KTEST=mm_stress REPEAT=N` makes it a soak test.
 * (G1, from an outside review: "multi-CPU stress".)
 */
#include <stdint.h>
#include "test/ktest.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/vmm.h"
#include "mm/dma.h"
#include "mm/memory.h"
#include "sched/thread.h"
#include "lib/string.h"
#include "lib/kprintf.h"

#define STRESS_THREADS 4
#define STRESS_SLOTS   48
#define STRESS_STEPS   6000

enum piece_kind { PIECE_NONE, PIECE_PAGE, PIECE_RUN, PIECE_HEAP, PIECE_BLOCK, PIECE_DMA };

struct piece {
    enum piece_kind kind;
    void *at;                   /* where the pattern is written         */
    phys_addr_t phys;           /* pages and runs                       */
    size_t size;                /* bytes (pages * PAGE_SIZE for pages)  */
};

struct stress_thread {
    unsigned index;
    uint64_t seed;
    struct piece pieces[STRESS_SLOTS];
    int wrong;                  /* pieces found with another pattern    */
    int refused;                /* allocations refused (allowed; counted) */
};

static uint64_t next_random(uint64_t *seed)
{
    *seed = *seed * 6364136223846793005ull + 1442695040888963407ull;
    return *seed >> 17;
}

/* The pattern of thread t, slot s, at byte i: never the same for two
 * owners, and never 0 or the heap's poison everywhere. */
static inline uint8_t pattern(unsigned t, unsigned s, size_t i)
{
    return (uint8_t)(0x11 + t * 61 + s * 7 + (i >> 6) * 3);
}

/* Fill or check a piece: the first and last 64 bytes of each page, and
 * every byte of a small block - enough to see a second owner, cheap
 * enough for thousands of steps. */
static bool stamp(struct piece *p, unsigned t, unsigned s, bool check)
{
    uint8_t *b = p->at;
    for (size_t page = 0; page < p->size; page += PAGE_SIZE) {
        size_t end = p->size - page < PAGE_SIZE ? p->size - page : PAGE_SIZE;
        for (size_t i = 0; i < end; i++) {
            if (i == 64 && end > 128)
                i = end - 64;           /* skip the middle of the page */
            size_t at = page + i;
            if (!check)
                b[at] = pattern(t, s, at);
            else if (b[at] != pattern(t, s, at))
                return false;
        }
    }
    return true;
}

static void take(struct stress_thread *st, unsigned s)
{
    struct piece *p = &st->pieces[s];
    uint64_t r = next_random(&st->seed);
    memset(p, 0, sizeof *p);
    switch (r % 5) {
    case 0:
        p->phys = pmm_alloc_page();
        if (p->phys != PHYS_NULL) {
            p->kind = PIECE_PAGE;
            p->size = PAGE_SIZE;
            p->at = phys_to_virt(p->phys);
        }
        break;
    case 1: {
        size_t pages = 2 + (size_t)(r >> 8) % 15;
        p->phys = pmm_alloc_pages(pages);
        if (p->phys != PHYS_NULL) {
            p->kind = PIECE_RUN;
            p->size = pages * PAGE_SIZE;
            p->at = phys_to_virt(p->phys);
        }
        break;
    }
    case 2: {
        /* Mostly small (every class), now and then large. */
        size_t size = (r >> 8) % 8 == 0 ? 1025 + (size_t)(r >> 12) % (64 * 1024)
                                        : 1 + (size_t)(r >> 12) % 1024;
        p->at = kmalloc(size);
        if (p->at != NULL) {
            p->kind = PIECE_HEAP;
            p->size = size;
        }
        break;
    }
    case 3: {
        size_t pages = 1 + (size_t)(r >> 8) % 4;
        p->at = vmm_alloc(pages, VMM_WRITE);
        if (p->at != NULL) {
            p->kind = PIECE_BLOCK;
            p->size = pages * PAGE_SIZE;
        }
        break;
    }
    default: {
        dma_addr_t device;
        size_t bytes = 1 + (size_t)(r >> 8) % (3 * PAGE_SIZE);
        p->at = dma_alloc_coherent(NULL, bytes, 0, &device);
        if (p->at != NULL) {
            p->kind = PIECE_DMA;
            p->size = bytes;
        }
        break;
    }
    }
    if (p->kind == PIECE_NONE)
        st->refused++;
    else
        stamp(p, st->index, s, false);
}

static void give_back(struct stress_thread *st, unsigned s)
{
    struct piece *p = &st->pieces[s];
    if (p->kind == PIECE_NONE)
        return;
    if (!stamp(p, st->index, s, true))
        st->wrong++;
    switch (p->kind) {
    case PIECE_PAGE:  pmm_free_page(p->phys); break;
    case PIECE_RUN:   pmm_free_pages(p->phys, p->size / PAGE_SIZE); break;
    case PIECE_HEAP:  kfree(p->at); break;
    case PIECE_BLOCK: vmm_free(p->at, p->size / PAGE_SIZE); break;
    case PIECE_DMA:   dma_free_coherent(p->at, p->size); break;
    case PIECE_NONE:  break;
    }
    p->kind = PIECE_NONE;
}

static int stress_thread_main(void *argument)
{
    struct stress_thread *st = argument;
    for (int step = 0; step < STRESS_STEPS; step++) {
        unsigned s = (unsigned)(next_random(&st->seed) % STRESS_SLOTS);
        if (st->pieces[s].kind == PIECE_NONE)
            take(st, s);
        else
            give_back(st, s);
    }
    for (unsigned s = 0; s < STRESS_SLOTS; s++)
        give_back(st, s);
    return 0;
}

KTEST(mm_stress_four_threads_take_and_give_back_every_kind_of_memory)
{
    /* Pages are compared as leakcheck.h does it (3. and 8.): free pages
     * plus the kernel area's page tables. How many tables exist depends
     * on WHERE the live kernel blocks lie, and since freed blocks' addresses
     * are reused only after their batched flush (vmm.c, "DEFERRED FREES",
     * K355), a block someone else allocates meanwhile may land in a 2 MiB
     * stretch that had no table before: memory in use, not lost. */
    kheap_trim();
    vmm_kva_purge();
    struct pmm_stats before, after;
    struct kheap_stats heap_before, heap_after;
    struct vmm_stats vmm_before, vmm_after;
    uint64_t tables_before, tables_after, empty_tables_before, empty_tables_after;
    pmm_get_stats(&before);
    vmm_kva_table_census(&tables_before, &empty_tables_before);
    kheap_get_stats(&heap_before);
    vmm_get_stats(&vmm_before);

    struct stress_thread *threads = kzalloc(STRESS_THREADS * sizeof *threads);
    KCHECK(threads != NULL);
    struct thread *t[STRESS_THREADS];
    for (unsigned i = 0; i < STRESS_THREADS; i++) {
        threads[i].index = i;
        threads[i].seed = 0x5EED0000ull + i * 0x9E3779B97F4A7C15ull;
        t[i] = thread_create("mm stress", stress_thread_main, &threads[i]);
    }
    int wrong = 0, refused = 0;
    for (unsigned i = 0; i < STRESS_THREADS; i++) {
        KCHECK(t[i] != NULL);
        if (t[i] != NULL)
            thread_join(t[i]);
        wrong += threads[i].wrong;
        refused += threads[i].refused;
    }
    kfree(threads);
    /* The counts are the whole kernel's: something else running meanwhile
     * (the network's DHCP, a timer) may hold a few blocks or pages for a
     * moment. Give that up to 2 s to settle; what this test leaked never
     * does, so a leak still fails (G4: 1 run in ~10 failed on +3 heap
     * blocks once boot timing moved; the kernel before G4 passed 20/20). */
    for (int tries = 0;; tries++) {
        kheap_trim();
        vmm_kva_purge();
        pmm_get_stats(&after);
        vmm_kva_table_census(&tables_after, &empty_tables_after);
        kheap_get_stats(&heap_after);
        vmm_get_stats(&vmm_after);
        bool same = after.free_pages + tables_after == before.free_pages + tables_before &&
                    heap_after.live_allocations == heap_before.live_allocations;
        if (same || tries == 40)
            break;
        thread_sleep_ms(50);
    }

    char problem[192];
    KCHECK_EQ(wrong, 0);
    /* 1 GiB or 256 MiB: nothing here should run out. */
    KCHECK_EQ(refused, 0);
    KCHECK_EQ(heap_after.live_allocations, heap_before.live_allocations);
    /* Where a difference may hide, to tell a leak from memory merely
     * held elsewhere (deferred kernel frees, page tables, the heap's own
     * pages). */
    uint64_t comparable_before = before.free_pages + tables_before;
    uint64_t comparable_after = after.free_pages + tables_after;
    if (comparable_after != comparable_before)
        kprintf("\n    mm_stress: free pages + kernel tables %lu before, %lu after (%ld); "
                "deferred %lu/%lu, all page tables %lu/%lu, heap slab pages %lu/%lu, "
                "register %lu/%lu, kept %lu/%lu\n    ",
                (unsigned long)comparable_before, (unsigned long)comparable_after,
                (long)comparable_after - (long)comparable_before,
                (unsigned long)before.deferred_pages, (unsigned long)after.deferred_pages,
                (unsigned long)vmm_before.table_pages, (unsigned long)vmm_after.table_pages,
                (unsigned long)heap_before.slab_pages, (unsigned long)heap_after.slab_pages,
                (unsigned long)heap_before.registry_pages,
                (unsigned long)heap_after.registry_pages,
                (unsigned long)heap_before.large_kept_pages,
                (unsigned long)heap_after.large_kept_pages);
    KCHECK_EQ(comparable_after, comparable_before);
    KCHECK_EQ(empty_tables_before, 0);   /* no empty table kept linked */
    KCHECK_EQ(empty_tables_after, 0);
    KCHECK(pmm_check_consistency(problem, sizeof problem));
    KCHECK(kheap_check_consistency(problem, sizeof problem));
}
