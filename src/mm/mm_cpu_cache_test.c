/*
 * mm_cpu_cache_test.c - the per-CPU caches of the page allocator and the
 * heap (pmm.c "PER-CPU PAGE CACHES", kheap.c "PER-CPU CACHES"; PLAN.md
 * K356).
 *
 * What the caches must not change, checked here:
 *  - a freed page or block waits in its CPU's cache, and is FREE for every
 *    check (a second free is refused, kheap_check says freed), and the
 *    statistics stay exact: free_pages counts it as free, live_allocations
 *    leaves it out;
 *  - the consistency checks look into the caches: a write into a cached
 *    block's poison - its first 8 bytes included - is found;
 *  - pages or blocks waiting in ANOTHER CPU's cache are not lost when
 *    memory runs out: the allocator empties every cache before it fails;
 *  - several CPUs allocating, freeing each other's memory and running the
 *    consistency checks at the same time end with exact counts;
 *  - the caches' counters (hits, misses, refills, drains; G1b) count
 *    exactly what happened;
 *  - memory running out while pages wait in another CPU's caches AND in
 *    the kernel area's deferred frees (vmm.c, DEFERRED FREES) at once:
 *    every one of them is handed out before an allocation fails (G1b).
 * With TEST_SMP=1 the cross-CPU parts run on one CPU (and still pass).
 */
#include <stdint.h>
#include "mm/reclaim.h"
#include "test/ktest.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/kheap_internal.h"
#include "mm/memory.h"
#include "mm/vmm.h"
#include "mm/page_cache.h"
#include "mm/leakcheck.h"
#include "net/firewall.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "sched/thread.h"
#include "lib/string.h"
#include "lib/kprintf.h"

static struct pmm_stats pmm_now(void)
{
    struct pmm_stats s;
    pmm_get_stats(&s);
    return s;
}

static struct kheap_stats heap_now(void)
{
    struct kheap_stats s;
    kheap_get_stats(&s);
    return s;
}

/* Take every page there is (the page cache may give none back meanwhile:
 * the shortage handler is set aside), threaded into a list through the
 * pages themselves. */
static pmm_shortage_handler saved_handler;

static phys_addr_t take_every_page(uint64_t *taken)
{
    saved_handler = pmm_set_shortage_handler(NULL);
    phys_addr_t list = PHYS_NULL;
    *taken = 0;
    for (;;) {
        phys_addr_t page = pmm_alloc_page();
        if (page == PHYS_NULL)
            break;
        *(phys_addr_t *)phys_to_virt(page) = list;
        list = page;
        (*taken)++;
    }
    return list;
}

static bool list_holds(phys_addr_t list, phys_addr_t page)
{
    for (; list != PHYS_NULL; list = *(phys_addr_t *)phys_to_virt(list))
        if (list == page)
            return true;
    return false;
}

static void give_back_every_page(phys_addr_t list)
{
    while (list != PHYS_NULL) {
        phys_addr_t next = *(phys_addr_t *)phys_to_virt(list);
        pmm_free_page(list);
        list = next;
    }
    pmm_set_shortage_handler(saved_handler);
}

/*
 * Are the free pages (and, given `heap`, the live heap blocks and their
 * requested bytes) back to what they were? The counts are the whole
 * kernel's: other work (the network, a timer) may hold or let go of a
 * few pages for a moment, so this gives it up to 2 s to settle - as
 * mm_stress does. A leak never settles.
 */
static bool settled(uint64_t free_pages, const struct kheap_stats *heap)
{
    for (int tries = 0;; tries++) {
        kheap_trim();
        struct pmm_stats p = pmm_now();
        struct kheap_stats h = heap_now();
        bool same = p.free_pages == free_pages &&
                    (heap == NULL || (h.live_allocations == heap->live_allocations &&
                                      h.live_requested == heap->live_requested));
        if (same)
            return true;
        if (tries == 40) {
            struct vmm_stats v;
            vmm_get_stats(&v);
            kprintf("    still %lu free pages (%lu before), %lu heap blocks; now %lu deferred, "
                    "%lu in CPU caches, %zu page cache pages, %lu kernel area pages; vmm: "
                    "%lu deferred blocks, %lu pages\n    ",
                    p.free_pages, free_pages, h.live_allocations, p.deferred_pages,
                    p.cpu_cached_pages, page_cache_pages(), v.kva_used_pages,
                    v.kva_deferred_blocks, v.kva_deferred_pages);
            return false;
        }
        thread_sleep_ms(50);
    }
}

/* ------------------------------------------------------------ pages -- */

KTEST(mm_cpu_cache_a_freed_page_waits_in_this_cpus_cache_and_counts_as_free)
{
    /* The other CPUs stand still and interrupts are off: nothing else
     * takes or gives pages on this CPU meanwhile. No KCHECK in between (a
     * failed one returns at once, leaving the others paused). */
    smp_pause_others();
    uint64_t flags = irq_save();
    pmm_drain_cpu_caches();
    struct pmm_stats empty = pmm_now();
    phys_addr_t p = pmm_alloc_page();           /* fills this CPU's cache */
    struct pmm_stats taken = pmm_now();
    pmm_free_page(p);
    struct pmm_stats freed = pmm_now();
    enum pmm_free_status locked = pmm_check_free(p, 1);
    enum pmm_free_status unlocked = pmm_check_free_page_unlocked(p);
    char problem[160];
    bool consistent = pmm_check_consistency(problem, sizeof problem);
    phys_addr_t again = pmm_alloc_page();       /* last in, first out */
    pmm_free_page(again);
    pmm_drain_cpu_caches();
    struct pmm_stats drained = pmm_now();
    irq_restore(flags);
    smp_resume_others();

    KCHECK(p != PHYS_NULL);
    KCHECK_EQ(empty.cpu_cached_pages, 0);
    KCHECK(taken.cpu_cached_pages > 0);         /* a batch came at once  */
    KCHECK_EQ(taken.free_pages, empty.free_pages - 1);
    KCHECK_EQ(freed.cpu_cached_pages, taken.cpu_cached_pages + 1);
    KCHECK_EQ(freed.free_pages, empty.free_pages);
    KCHECK_EQ(locked, PMM_FREE_NOT_ALLOCATED);  /* a second free: refused */
    KCHECK_EQ(unlocked, PMM_FREE_NOT_ALLOCATED);
    if (!consistent)
        kprintf("    pmm problem: %s\n", problem);
    KCHECK(consistent);
    KCHECK_EQ(again, p);
    KCHECK_EQ(drained.cpu_cached_pages, 0);
    KCHECK_EQ(drained.free_pages, empty.free_pages);
}

/* A thread that fills its CPU's page cache: it takes and frees PAGES
 * pages with interrupts off, so they all land in the same CPU's cache. */
enum { HELPER_PAGES = 48 };
struct page_helper {
    phys_addr_t pages[HELPER_PAGES];
    uint32_t cpu;
};

static int fill_page_cache(void *argument)
{
    struct page_helper *h = argument;
    uint64_t flags = irq_save();
    h->cpu = this_cpu_index();
    for (int i = 0; i < HELPER_PAGES; i++)
        h->pages[i] = pmm_alloc_page();
    for (int i = HELPER_PAGES; i-- > 0;)
        if (h->pages[i] != PHYS_NULL)
            pmm_free_page(h->pages[i]);
    irq_restore(flags);
    return 0;
}

KTEST(mm_cpu_cache_pages_in_another_cpus_cache_are_handed_out_before_failing)
{
    /* It drains RAM: the memory keeper (K834) would give cache back
     * meanwhile, and the count at the end would not be the start's. */
    reclaim_hold_keeper_for_tests(true);
    /* Counted before anything is made: the helper's memory (its thread,
     * this table and the slab under it) is all given back by the end.
     * Counted at rest, as the leak tests count (mm/leakcheck.h): after the
     * firewall's save, programs being taken apart and ended threads (the
     * one-CPU failure of K450 had 52 pages of freed kernel blocks - 13
     * thread stacks - land in its window, free pages ending 38-48 above
     * the start), with the kernel tables and the caches in use counted
     * as in use. */
    struct mem_snapshot mem_before, mem_after;
    mem_snapshot_now(&mem_before);
    {
        struct vmm_stats v;
        vmm_get_stats(&v);
        struct pmm_stats p = pmm_now();
        kprintf("[before: %lu deferred (vmm %lu), %lu cached, %zu page cache, %lu kva] ",
                p.deferred_pages, v.kva_deferred_pages, p.cpu_cached_pages, page_cache_pages(),
                v.kva_used_pages);
    }
    struct page_helper *h = kzalloc(sizeof *h);
    KCHECK(h != NULL);
    struct thread *t = thread_create("pcp fill", fill_page_cache, h);
    KCHECK(t != NULL);
    thread_join(t);
    bool all_taken = true;
    for (int i = 0; i < HELPER_PAGES; i++)
        all_taken &= h->pages[i] != PHYS_NULL;

    /* Now every page: those in the helper's CPU's cache must come too. */
    uint64_t taken;
    phys_addr_t list = take_every_page(&taken);
    int ours = 0, elsewhere = 0;
    for (int i = 0; i < HELPER_PAGES; i++) {
        if (list_holds(list, h->pages[i]))
            ours++;
        else if (pmm_check_free(h->pages[i], 1) == PMM_FREE_OK)
            elsewhere++;    /* taken meanwhile by something on that CPU */
    }
    give_back_every_page(list);
    kprintf("    helper on CPU %u: %d of its %d pages came back here, %d in use elsewhere\n    ",
            h->cpu, ours, HELPER_PAGES, elsewhere);
    kfree(h);

    KCHECK(all_taken);
    KCHECK(taken > 0);
    KCHECK_EQ(ours + elsewhere, HELPER_PAGES);  /* none stuck in a cache  */
    KCHECK(ours > 0);
    /* No disk work of its own: the block cache is left out (leakcheck.h, 9.). */
    bool rested = mem_settle_like_apart_from_disk_cache(&mem_before, 2000, &mem_after);
    if (mem_pages_apart_from_disk_cache(&mem_after) != mem_pages_apart_from_disk_cache(&mem_before))
        kprintf("    pages %lu before, %lu after (free %lu/%lu, kernel tables %lu/%lu, cache "
                "pages %lu/%lu)\n    ", mem_pages_apart_from_disk_cache(&mem_before),
                mem_pages_apart_from_disk_cache(&mem_after), mem_before.free_pages,
                mem_after.free_pages, mem_before.kernel_tables, mem_after.kernel_tables,
                mem_before.cache_pages, mem_after.cache_pages);
    KCHECK(rested);
    KCHECK_EQ(mem_pages_apart_from_disk_cache(&mem_after),
              mem_pages_apart_from_disk_cache(&mem_before));
    KCHECK_EQ(mem_heap_apart_from_disk_cache(&mem_after),
              mem_heap_apart_from_disk_cache(&mem_before));
    reclaim_hold_keeper_for_tests(false);
}

/* ------------------------------------------------------------- heap -- */

KTEST(mm_cpu_cache_a_freed_block_waits_in_this_cpus_cache_poisoned_whole)
{
    smp_pause_others();                         /* (as above) */
    uint64_t flags = irq_save();
    kheap_drain_cpu_caches();
    struct kheap_stats empty = heap_now();
    uint8_t *p = kmalloc(64);                   /* fills this CPU's cache */
    struct kheap_stats taken = heap_now();
    enum kheap_status live = p != NULL ? kheap_check(p) : KHEAP_NOT_HEAP;
    if (p != NULL)
        memset(p, 0x3C, 64);
    kfree(p);
    struct kheap_stats freed = heap_now();
    enum kheap_status after_free = kheap_check(p);
    bool poisoned = true;
    for (int i = 0; i < 64; i++)                /* the first 8 bytes too  */
        poisoned &= p[i] == POISON_BYTE;
    bool consistent = kheap_check_consistency(NULL, 0);
    /* A write after the free - into the 8 bytes a slab's free list would
     * use for its link, then further on - is found, and repaired. */
    p[0] = 0;
    bool first_seen = !kheap_check_consistency(NULL, 0);
    p[0] = POISON_BYTE;
    p[40] = 0;
    bool later_seen = !kheap_check_consistency(NULL, 0);
    p[40] = POISON_BYTE;
    bool repaired = kheap_check_consistency(NULL, 0);
    uint8_t *again = kmalloc(60);               /* last in, first out */
    struct kheap_stats again_stats = heap_now();
    kfree(again);
    size_t drained_count = kheap_drain_cpu_caches();
    struct kheap_stats drained = heap_now();
    irq_restore(flags);
    smp_resume_others();

    KCHECK(p != NULL);
    KCHECK_EQ(live, KHEAP_OK);
    KCHECK_EQ(empty.cpu_cached_objects, 0);
    KCHECK(taken.cpu_cached_objects > 0);       /* a batch came at once  */
    KCHECK_EQ(taken.live_allocations, empty.live_allocations + 1);
    KCHECK_EQ(taken.live_requested, empty.live_requested + 64);
    KCHECK_EQ(freed.cpu_cached_objects, taken.cpu_cached_objects + 1);
    KCHECK_EQ(freed.live_allocations, empty.live_allocations);
    KCHECK_EQ(freed.live_bytes, empty.live_bytes);
    KCHECK_EQ(freed.live_requested, empty.live_requested);
    KCHECK_EQ(after_free, KHEAP_FREED);         /* kfree/ksize would panic */
    KCHECK(poisoned);
    KCHECK(consistent);
    KCHECK(first_seen);
    KCHECK(later_seen);
    KCHECK(repaired);
    KCHECK(again == p);
    KCHECK_EQ(again_stats.live_requested, empty.live_requested + 60);
    KCHECK(drained_count > 0);
    KCHECK_EQ(drained.cpu_cached_objects, 0);
    KCHECK_EQ(drained.live_allocations, empty.live_allocations);
    KCHECK_EQ(drained.live_requested, empty.live_requested);
}

/* As fill_page_cache, for 1024-byte blocks: its CPU's cache of that class
 * holds 8, and all 8 freed blocks stay in it. */
enum { HELPER_BLOCKS = 8 };
struct heap_helper {
    void *blocks[HELPER_BLOCKS];
    uint32_t cpu;
};

static int fill_heap_cache(void *argument)
{
    struct heap_helper *h = argument;
    uint64_t flags = irq_save();
    h->cpu = this_cpu_index();
    for (int i = 0; i < HELPER_BLOCKS; i++)
        h->blocks[i] = kmalloc(1024);
    for (int i = 0; i < HELPER_BLOCKS; i++)
        kfree(h->blocks[i]);
    irq_restore(flags);
    return 0;
}

KTEST(mm_cpu_cache_blocks_in_another_cpus_cache_are_handed_out_before_failing)
{
    /* It drains RAM: the memory keeper (K834) would give cache back
     * meanwhile, and the count at the end would not be the start's. */
    reclaim_hold_keeper_for_tests(true);
    firewall_test_settle(5000);         /* (as above) */
    kheap_trim();
    struct kheap_stats before = heap_now();
    uint64_t free_before = pmm_now().free_pages;
    struct heap_helper *h = kzalloc(sizeof *h);
    KCHECK(h != NULL);
    struct thread *t = thread_create("heap fill", fill_heap_cache, h);
    KCHECK(t != NULL);
    thread_join(t);
    bool all_made = true;
    for (int i = 0; i < HELPER_BLOCKS; i++)
        all_made &= h->blocks[i] != NULL;

    /* No page left: 1024-byte blocks come only from free slots - in the
     * slabs, and in every CPU's cache. Take them all. */
    uint64_t taken;
    phys_addr_t pages = take_every_page(&taken);
    void *chain = NULL;
    int got = 0;
    for (; got < 100000; got++) {
        void **p = kmalloc(1024);
        if (p == NULL)
            break;
        *p = chain;
        chain = p;
    }
    struct kheap_stats exhausted = heap_now();
    int ours = 0, elsewhere = 0;
    for (int i = 0; i < HELPER_BLOCKS; i++) {
        bool found = false;
        for (void *c = chain; c != NULL && !found; c = *(void **)c)
            found = c == h->blocks[i];
        if (found)
            ours++;
        else if (kheap_check(h->blocks[i]) == KHEAP_OK)
            elsewhere++;    /* taken meanwhile by something on that CPU */
    }
    while (chain != NULL) {
        void *next = *(void **)chain;
        kfree(chain);
        chain = next;
    }
    give_back_every_page(pages);
    kprintf("    helper on CPU %u: %d of its %d blocks came back here, %d in use elsewhere\n    ",
            h->cpu, ours, HELPER_BLOCKS, elsewhere);
    kfree(h);
    kheap_trim();

    KCHECK(all_made);
    KCHECK(got < 100000);
    int c1024 = 0;                              /* the 1024-byte class */
    while (c1024 < KHEAP_CLASS_COUNT - 1 && before.class_size[c1024] != 1024)
        c1024++;
    KCHECK_EQ(before.class_size[c1024], 1024);
    KCHECK(exhausted.class_live[c1024] >= before.class_live[c1024] + (uint64_t)got);
    KCHECK_EQ(ours + elsewhere, HELPER_BLOCKS); /* none stuck in a cache  */
    KCHECK(ours > 0);
    KCHECK(settled(free_before, &before));
    reclaim_hold_keeper_for_tests(false);
}

/* --------------------------------------------------------- counters -- */

KTEST(mm_cpu_cache_counters_count_hits_misses_refills_and_drains)
{
    /* As above: nothing else allocates on any CPU meanwhile, so the
     * counts are exact. No KCHECK until the others run again. */
    smp_pause_others();
    uint64_t flags = irq_save();
    pmm_drain_cpu_caches();
    kheap_drain_cpu_caches();
    struct pmm_stats p0 = pmm_now();
    phys_addr_t a = pmm_alloc_page();           /* empty: a miss, a refill */
    phys_addr_t b = pmm_alloc_page();           /* from the cache: a hit   */
    pmm_free_page(b);
    pmm_free_page(a);
    pmm_drain_cpu_caches();                     /* one cache had pages    */
    struct pmm_stats p1 = pmm_now();
    struct kheap_stats h0 = heap_now();
    void *x = kmalloc(64);                      /* the same, for the heap */
    void *y = kmalloc(64);
    kfree(y);
    kfree(x);
    kheap_drain_cpu_caches();
    struct kheap_stats h1 = heap_now();
    irq_restore(flags);
    smp_resume_others();

    KCHECK(a != PHYS_NULL && b != PHYS_NULL);
    KCHECK_EQ(p1.cpu_cache_misses, p0.cpu_cache_misses + 1);
    KCHECK_EQ(p1.cpu_cache_refills, p0.cpu_cache_refills + 1);
    KCHECK_EQ(p1.cpu_cache_hits, p0.cpu_cache_hits + 1);
    KCHECK_EQ(p1.cpu_cache_drains, p0.cpu_cache_drains + 1);
    KCHECK(x != NULL && y != NULL);
    KCHECK_EQ(h1.cpu_cache_misses, h0.cpu_cache_misses + 1);
    KCHECK_EQ(h1.cpu_cache_refills, h0.cpu_cache_refills + 1);
    KCHECK_EQ(h1.cpu_cache_hits, h0.cpu_cache_hits + 1);
    KCHECK_EQ(h1.cpu_cache_drains, h0.cpu_cache_drains + 1);
    kprintf("    since the boot: pages %lu hits / %lu misses, heap %lu / %lu\n    ",
            p1.cpu_cache_hits, p1.cpu_cache_misses, h1.cpu_cache_hits, h1.cpu_cache_misses);
}

/* ---------------------------------- pressure with everything waiting -- */

struct pressure_helper {
    struct page_helper pages;
    struct heap_helper blocks;
};

static int fill_both_caches(void *argument)
{
    struct pressure_helper *h = argument;
    /* One CPU for both: interrupts off from the first to the last. */
    uint64_t flags = irq_save();
    fill_page_cache(&h->pages);
    fill_heap_cache(&h->blocks);
    irq_restore(flags);
    return 0;
}

enum { PRESSURE_BLOCKS = 4, PRESSURE_BLOCK_PAGES = 8 };

KTEST(mm_cpu_cache_pressure_takes_deferred_frees_and_remote_caches_together)
{
    /* It drains RAM: the memory keeper (K834) would give cache back
     * meanwhile, and the count at the end would not be the start's. */
    reclaim_hold_keeper_for_tests(true);
    firewall_test_settle(5000);         /* no save of an earlier test meanwhile */
    vmm_kva_purge();
    kheap_trim();
    uint64_t free_before = pmm_now().free_pages;
    struct kheap_stats heap_before = heap_now();

    /* 1. Pages and 1024-byte blocks in another CPU's caches. */
    struct pressure_helper *h = kzalloc(sizeof *h);
    KCHECK(h != NULL);
    struct thread *t = thread_create("pressure fill", fill_both_caches, h);
    KCHECK(t != NULL);
    thread_join(t);
    bool all_made = true;
    for (int i = 0; i < HELPER_PAGES; i++)
        all_made &= h->pages.pages[i] != PHYS_NULL;
    for (int i = 0; i < HELPER_BLOCKS; i++)
        all_made &= h->blocks.blocks[i] != NULL;

    /* 2. Kernel blocks freed, their frames waiting for the batched TLB
     *    flush (deferred: allocated, counted as free). */
    static phys_addr_t frames[PRESSURE_BLOCKS * PRESSURE_BLOCK_PAGES];
    static uint8_t *blocks[PRESSURE_BLOCKS];
    bool deferred_ok = true;
    for (int b = 0; b < PRESSURE_BLOCKS; b++) {
        blocks[b] = vmm_alloc(PRESSURE_BLOCK_PAGES, VMM_WRITE);
        deferred_ok &= blocks[b] != NULL;
        for (int i = 0; i < PRESSURE_BLOCK_PAGES; i++) {
            phys_addr_t *f = &frames[b * PRESSURE_BLOCK_PAGES + i];
            *f = PHYS_NULL;
            if (blocks[b] != NULL)
                deferred_ok &= vmm_query(vmm_kernel_space(),
                                         (uintptr_t)blocks[b] + i * PAGE_SIZE, f, NULL);
        }
    }
    /* Paused, so no other CPU's purge comes between the frees and the
     * count (as in vmm_test.c). */
    smp_pause_others();
    for (int b = 0; b < PRESSURE_BLOCKS; b++)
        if (blocks[b] != NULL)
            vmm_free(blocks[b], PRESSURE_BLOCK_PAGES);
    struct pmm_stats waiting = pmm_now();
    smp_resume_others();

    /* 3. Every page there is: the other CPU's cached pages, the deferred
     *    frames (by the flush the allocator forces) and the rest. */
    uint64_t taken;
    phys_addr_t list = take_every_page(&taken);
    struct pmm_stats dry = pmm_now();
    /* ...and every 1024-byte block, with no page left for a new slab. */
    void *chain = NULL;
    int got = 0;
    for (; got < 100000; got++) {
        void **p = kmalloc(1024);
        if (p == NULL)
            break;
        *p = chain;
        chain = p;
    }
    struct kheap_stats heap_dry = heap_now();

    int pages_here = 0, pages_elsewhere = 0, frames_here = 0, frames_elsewhere = 0;
    int blocks_here = 0, blocks_elsewhere = 0;
    for (int i = 0; i < HELPER_PAGES; i++) {
        if (list_holds(list, h->pages.pages[i]))
            pages_here++;
        else if (pmm_check_free(h->pages.pages[i], 1) == PMM_FREE_OK)
            pages_elsewhere++;          /* taken meanwhile by other work */
    }
    for (int i = 0; i < PRESSURE_BLOCKS * PRESSURE_BLOCK_PAGES; i++) {
        if (frames[i] == PHYS_NULL)
            continue;
        if (list_holds(list, frames[i]))
            frames_here++;
        else if (pmm_check_free(frames[i], 1) == PMM_FREE_OK)
            frames_elsewhere++;         /* (nothing is deferred now: in use) */
    }
    for (int i = 0; i < HELPER_BLOCKS; i++) {
        bool found = false;
        for (void *c = chain; c != NULL && !found; c = *(void **)c)
            found = c == h->blocks.blocks[i];
        if (found)
            blocks_here++;
        else if (kheap_check(h->blocks.blocks[i]) == KHEAP_OK)
            blocks_elsewhere++;
    }
    while (chain != NULL) {
        void *next = *(void **)chain;
        kfree(chain);
        chain = next;
    }
    give_back_every_page(list);
    kprintf("    %lu pages taken; %lu were deferred, %lu in CPU caches; came back: %d/%d "
            "cached pages, %d/%d deferred frames, %d/%d cached blocks\n    ", taken,
            waiting.deferred_pages, waiting.cpu_cached_pages, pages_here, HELPER_PAGES,
            frames_here, PRESSURE_BLOCKS * PRESSURE_BLOCK_PAGES, blocks_here, HELPER_BLOCKS);
    kfree(h);

    KCHECK(all_made);
    KCHECK(deferred_ok);
    KCHECK(waiting.deferred_pages >= PRESSURE_BLOCKS * PRESSURE_BLOCK_PAGES);
    KCHECK(taken > 0);
    /* Nothing was left waiting anywhere when the allocator said no. */
    KCHECK_EQ(dry.free_pages, 0);
    KCHECK_EQ(dry.deferred_pages, 0);
    KCHECK_EQ(dry.cpu_cached_pages, 0);
    KCHECK_EQ(heap_dry.cpu_cached_objects, 0);
    KCHECK(got < 100000);
    KCHECK_EQ(pages_here + pages_elsewhere, HELPER_PAGES);
    KCHECK_EQ(frames_here + frames_elsewhere, PRESSURE_BLOCKS * PRESSURE_BLOCK_PAGES);
    KCHECK_EQ(blocks_here + blocks_elsewhere, HELPER_BLOCKS);
    KCHECK(pages_here > 0);
    KCHECK(frames_here > 0);
    KCHECK(blocks_here > 0);
    KCHECK(settled(free_before, &heap_before));
    reclaim_hold_keeper_for_tests(false);
}

/* -------------------------------------------- several CPUs at once -- */

/*
 * Four threads share one table of blocks and one of pages. Each step
 * puts a new piece into a random entry with an atomic exchange and frees
 * whatever it took out - so a block is freed by another thread (another
 * CPU, with TEST_SMP=4) than the one that made it, and the caches pass
 * memory around. Every piece carries a pattern made from its size or
 * address, checked before it is freed. A fifth thread runs both
 * consistency checks and reads the statistics all the while.
 */
enum { SHARED_BLOCKS = 192, SHARED_PAGES = 96, SHARED_THREADS = 4, SHARED_STEPS = 5000 };

struct shared_tables {
    void *blocks[SHARED_BLOCKS];
    phys_addr_t pages[SHARED_PAGES];
    int wrong;                      /* pieces found with a wrong pattern */
    int refused;
    int inconsistent;
    int checks;
    bool done;
};

struct shared_worker {
    struct shared_tables *tables;
    uint64_t seed;
};

static uint64_t shared_random(uint64_t *seed)
{
    *seed = *seed * 6364136223846793005ull + 1442695040888963407ull;
    return *seed >> 17;
}

/* A block of `size` (>= 2) bytes: its size in the first two bytes, then a byte
 * made from the size everywhere else. */
static void *make_block(size_t size)
{
    uint8_t *b = kmalloc(size);
    if (b == NULL)
        return NULL;
    b[0] = (uint8_t)size;
    b[1] = (uint8_t)(size >> 8);
    memset(b + 2, (uint8_t)(size * 7 + 1), size - 2);
    return b;
}

static bool block_intact(const uint8_t *b)
{
    size_t size = (size_t)b[0] | (size_t)b[1] << 8;
    if (size < 2 || size > ksize(b))
        return false;
    for (size_t i = 2; i < size; i++)
        if (b[i] != (uint8_t)(size * 7 + 1))
            return false;
    return true;
}

static int shared_worker_main(void *argument)
{
    struct shared_worker *w = argument;
    struct shared_tables *t = w->tables;
    for (int step = 0; step < SHARED_STEPS; step++) {
        uint64_t r = shared_random(&w->seed);
        if (r % 3 != 0) {
            /* Blocks of 2..1024 bytes (2+, so the size fits the header). */
            size_t size = 2 + (size_t)(r >> 8) % 1023;
            void *fresh = (r >> 4) % 4 == 0 ? NULL : make_block(size);
            if (fresh == NULL && (r >> 4) % 4 != 0)
                __atomic_fetch_add(&t->refused, 1, __ATOMIC_RELAXED);
            void *old = __atomic_exchange_n(&t->blocks[(r >> 20) % SHARED_BLOCKS], fresh,
                                            __ATOMIC_ACQ_REL);
            if (old != NULL) {
                if (!block_intact(old))
                    __atomic_fetch_add(&t->wrong, 1, __ATOMIC_RELAXED);
                kfree(old);
            }
        } else {
            phys_addr_t fresh = (r >> 4) % 4 == 0 ? PHYS_NULL : pmm_alloc_page();
            if (fresh != PHYS_NULL)
                *(uint64_t *)phys_to_virt(fresh) = fresh ^ 0x5A5A5A5A5A5A5A5Aull;
            else if ((r >> 4) % 4 != 0)
                __atomic_fetch_add(&t->refused, 1, __ATOMIC_RELAXED);
            phys_addr_t old = __atomic_exchange_n(&t->pages[(r >> 20) % SHARED_PAGES], fresh,
                                                  __ATOMIC_ACQ_REL);
            if (old != PHYS_NULL) {
                if (*(uint64_t *)phys_to_virt(old) != (old ^ 0x5A5A5A5A5A5A5A5Aull))
                    __atomic_fetch_add(&t->wrong, 1, __ATOMIC_RELAXED);
                pmm_free_page(old);
            }
        }
    }
    return 0;
}

static int shared_checker_main(void *argument)
{
    struct shared_tables *t = argument;
    char problem[160];
    while (!__atomic_load_n(&t->done, __ATOMIC_ACQUIRE)) {
        struct pmm_stats p;
        struct kheap_stats h;
        pmm_get_stats(&p);
        kheap_get_stats(&h);
        if (!pmm_check_consistency(problem, sizeof problem) ||
            !kheap_check_consistency(problem, sizeof problem)) {
            kprintf("    during the run: %s\n    ", problem);
            t->inconsistent++;
        }
        t->checks++;
        thread_yield();
    }
    return 0;
}

KTEST(mm_cpu_cache_several_cpus_free_each_others_memory_and_counts_stay_exact)
{
    /* Counted at rest, as the leak tests count (mm/leakcheck.h; K846):
     * the raw free-page count this test compared before moved with
     * everything else the kernel does - slab and kernel-table pages
     * placed differently, page and block caches filled by services still
     * starting (it failed once, 5 pages short, as the first test after
     * boot on one CPU). The snapshot counts those pages as in use, waits
     * for ended threads and earlier tests' work, and leaves the block
     * cache out (this test does no disk work); the heap's objects are
     * still counted one by one, so a lost block or page still shows. The
     * memory keeper is held still, as in the test above, so it can't
     * empty a cache inside the window. */
    reclaim_hold_keeper_for_tests(true);
    struct mem_snapshot mem_before, mem_after;
    mem_snapshot_now(&mem_before);
    struct kheap_stats heap_before = heap_now();

    struct shared_tables *t = kzalloc(sizeof *t);
    struct shared_worker *w = kzalloc(SHARED_THREADS * sizeof *w);
    KCHECK(t != NULL && w != NULL);
    struct thread *checker = thread_create("mm check", shared_checker_main, t);
    struct thread *workers[SHARED_THREADS];
    for (unsigned i = 0; i < SHARED_THREADS; i++) {
        w[i].tables = t;
        w[i].seed = 0xCAC4E000ull + i * 0x9E3779B97F4A7C15ull;
        workers[i] = thread_create("mm share", shared_worker_main, &w[i]);
    }
    bool started = checker != NULL;
    for (unsigned i = 0; i < SHARED_THREADS; i++) {
        started &= workers[i] != NULL;
        if (workers[i] != NULL)
            thread_join(workers[i]);
    }
    __atomic_store_n(&t->done, true, __ATOMIC_RELEASE);
    if (checker != NULL)
        thread_join(checker);
    for (unsigned i = 0; i < SHARED_BLOCKS; i++) {
        if (t->blocks[i] != NULL) {
            if (!block_intact(t->blocks[i]))
                t->wrong++;
            kfree(t->blocks[i]);
        }
    }
    for (unsigned i = 0; i < SHARED_PAGES; i++)
        if (t->pages[i] != PHYS_NULL)
            pmm_free_page(t->pages[i]);
    int wrong = t->wrong, refused = t->refused, inconsistent = t->inconsistent;
    int checks = t->checks;
    kfree(t);
    kfree(w);

    bool rested = mem_settle_like_apart_from_disk_cache(&mem_before, 2000, &mem_after);
    kheap_trim();                       /* the CPUs' caches given back, as before */
    struct kheap_stats heap_after = heap_now();
    if (mem_pages_apart_from_disk_cache(&mem_after) != mem_pages_apart_from_disk_cache(&mem_before) ||
        mem_heap_apart_from_disk_cache(&mem_after) != mem_heap_apart_from_disk_cache(&mem_before))
        kprintf("    pages %lu before, %lu after (free %lu/%lu, kernel tables %lu/%lu, cache "
                "pages %lu/%lu); heap objects %lu/%lu\n    ",
                mem_pages_apart_from_disk_cache(&mem_before),
                mem_pages_apart_from_disk_cache(&mem_after), mem_before.free_pages,
                mem_after.free_pages, mem_before.kernel_tables, mem_after.kernel_tables,
                mem_before.cache_pages, mem_after.cache_pages,
                mem_heap_apart_from_disk_cache(&mem_before),
                mem_heap_apart_from_disk_cache(&mem_after));
    reclaim_hold_keeper_for_tests(false);
    kprintf("    %d consistency checks ran meanwhile\n    ", checks);

    KCHECK(started);
    KCHECK_EQ(wrong, 0);
    KCHECK_EQ(refused, 0);
    KCHECK_EQ(inconsistent, 0);
    KCHECK(checks > 0);
    KCHECK(rested);
    KCHECK_EQ(mem_pages_apart_from_disk_cache(&mem_after),
              mem_pages_apart_from_disk_cache(&mem_before));
    KCHECK_EQ(mem_heap_apart_from_disk_cache(&mem_after),
              mem_heap_apart_from_disk_cache(&mem_before));
    /* The bytes asked for too, when no cache record came or went in the
     * window (each is a heap block of its own; their count is above). */
    if (mem_after.cache_pages == mem_before.cache_pages &&
        mem_after.disk_cache_blocks == mem_before.disk_cache_blocks &&
        heap_after.live_allocations == heap_before.live_allocations)
        KCHECK_EQ(heap_after.live_requested, heap_before.live_requested);
    KCHECK_EQ(heap_after.cpu_cached_objects, 0);
}
