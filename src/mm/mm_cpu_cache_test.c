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
 *    consistency checks at the same time end with exact counts.
 * With TEST_SMP=1 the cross-CPU parts run on one CPU (and still pass).
 */
#include <stdint.h>
#include "test/ktest.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/kheap_internal.h"
#include "mm/memory.h"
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
            kprintf("    still %lu free pages (%lu before), %lu heap blocks\n    ",
                    p.free_pages, free_pages, h.live_allocations);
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
    /* Counted before anything is made: the helper's memory (its thread,
     * this table and the slab under it) is all given back by the end. */
    kheap_trim();
    uint64_t before = pmm_now().free_pages;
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
    KCHECK(settled(before, NULL));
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
    KCHECK(exhausted.class_live[KHEAP_CLASS_COUNT - 1] >=
           before.class_live[KHEAP_CLASS_COUNT - 1] + (uint64_t)got);
    KCHECK_EQ(ours + elsewhere, HELPER_BLOCKS); /* none stuck in a cache  */
    KCHECK(ours > 0);
    KCHECK(settled(free_before, &before));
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
    kheap_trim();
    struct pmm_stats before = pmm_now();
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

    /* As mm_stress: other kernel work may hold a few blocks or pages for
     * a moment; give it up to 2 s to settle. A leak never does. */
    struct pmm_stats after;
    struct kheap_stats heap_after;
    for (int tries = 0;; tries++) {
        kheap_trim();
        pmm_get_stats(&after);
        kheap_get_stats(&heap_after);
        if ((after.free_pages == before.free_pages &&
             heap_after.live_allocations == heap_before.live_allocations) || tries == 40)
            break;
        thread_sleep_ms(50);
    }
    kprintf("    %d consistency checks ran meanwhile\n    ", checks);

    KCHECK(started);
    KCHECK_EQ(wrong, 0);
    KCHECK_EQ(refused, 0);
    KCHECK_EQ(inconsistent, 0);
    KCHECK(checks > 0);
    KCHECK_EQ(heap_after.live_allocations, heap_before.live_allocations);
    KCHECK_EQ(heap_after.live_requested, heap_before.live_requested);
    KCHECK_EQ(heap_after.cpu_cached_objects, 0);
    KCHECK_EQ(after.free_pages, before.free_pages);
}
