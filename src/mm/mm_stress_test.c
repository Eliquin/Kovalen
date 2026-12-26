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
 * area's page tables and the heap's large-block registry, as leakcheck.h
 * explains), no empty table is kept, and the page allocator and the heap pass their own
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
#include "mm/leakcheck.h"
#include "drivers/timer.h"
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

/*
 * THE COUNTS ARE THE WHOLE KERNEL'S (K374). Other kernel threads keep
 * running during the test and hold heap blocks and pages for a moment.
 * Measured (December 2026, 4 CPUs, QEMU, a caller ring in kheap for the
 * test windows): in 25 of 55 windows the "acpi thermal" thread was
 * evaluating AML (its 2 s poll: some 20 heap blocks per pass, a few live
 * at once) - starting as the stress threads started, held up by them for
 * the CPUs, and ending just before or (once) after they were joined.
 * Sampled every millisecond over 4 idle seconds, the kernel's live block
 * count left its resting value once or twice, by up to +3 - the +3 of
 * K374. Others seen: "acpi power", "firewall", "disk flusher". So both
 * readings are taken when the counts are at rest: "before" when two
 * readings 20 ms apart agree, "after" when it equals "before" again
 * (up to 2 s). A leak by this test never comes back, so it still fails.
 */
struct mm_counts {
    /* Pages as leakcheck.h compares them (3. and 8.): free pages plus the
     * kernel area's page tables. How many tables exist depends on WHERE
     * the live kernel blocks lie, and since freed blocks' addresses are
     * reused only after their batched flush (vmm.c, "DEFERRED FREES",
     * K355), a block someone else allocates meanwhile may land in a 2 MiB
     * stretch that had no table before: memory in use, not lost.
     * And the heap's large-block registry (K590): kmalloc rebuilds that
     * table when it fills up with live and deleted records, sized for the
     * blocks live AT THAT MOMENT (registry_make_room) - in the middle of
     * this test, with its threads' large blocks live, it can come out a
     * page smaller or larger than it was before. That moved "free" by one
     * page (a 3-page table rebuilt as 2: one page MORE free; in the second
     * repetition of the mm, musl and Rust set it did so every time) with
     * nothing lost, so its pages are counted with the free ones, as
     * mem_snapshot_now does. */
    uint64_t pages;
    uint64_t live_blocks;
    uint64_t empty_tables;      /* emptied kernel tables still linked: 0 */
    /* For the diagnosis only (not compared). */
    uint64_t free_pages, tables, deferred_pages, table_pages, slab_pages, registry_pages;
};

static void read_counts(struct mm_counts *c)
{
    struct pmm_stats p;
    struct kheap_stats h;
    struct vmm_stats v;
    kheap_trim();               /* empty slabs back: exact page counts   */
    vmm_kva_purge();            /* deferred kernel frees done: the same  */
    /* One hold of the kernel area's lock for both (vmm.h, K450): read
     * apart, a block freed in between by another thread took its page
     * table out of both counts - "tables 7/6, free pages equal". */
    vmm_kva_table_census(&c->tables, &c->empty_tables, &p);
    kheap_get_stats(&h);
    vmm_get_stats(&v);
    c->free_pages = p.free_pages;
    c->pages = p.free_pages + c->tables + h.registry_pages;
    c->live_blocks = h.live_allocations;
    c->deferred_pages = p.deferred_pages;
    c->table_pages = v.table_pages;
    c->slab_pages = h.slab_pages;
    c->registry_pages = h.registry_pages;
}

static bool same_counts(const struct mm_counts *a, const struct mm_counts *b)
{
    return a->pages == b->pages && a->live_blocks == b->live_blocks;
}

KTEST(mm_stress_four_threads_take_and_give_back_every_kind_of_memory)
{
    struct mm_counts before, after, again;
    /* At rest: two readings 20 ms apart agree (up to 2 s; if the kernel
     * never rests, the last reading is used and the check below says). */
    /* Background work the tests before left behind first: the firewall
     * writes a rule a test added in its own thread, after the test (two
     * full runs saw its buffers in these counts, 16 December 2026), and
     * an earlier test's program may still be giving its memory back. */
    mem_wait_for_ended_work();          /* and programs being taken apart (K450) */
    read_counts(&before);
    for (int tries = 0; tries < 100; tries++) {
        thread_sleep_ms(20);
        read_counts(&again);
        if (same_counts(&again, &before))
            break;
        before = again;
    }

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
    /* Back at rest, and where it was: up to 2 s for the others to finish
     * what they were doing (see the top). */
    uint64_t waited_ms = 0;
    mem_wait_for_ended_work();
    for (;;) {
        read_counts(&after);
        if (same_counts(&after, &before) || waited_ms >= 2000)
            break;
        thread_sleep_ms(50);
        waited_ms += 50;
    }
    if (waited_ms > 0 && same_counts(&after, &before))
        kprintf("(counts back at rest after %lu ms) ", (unsigned long)waited_ms);

    char problem[192];
    KCHECK_EQ(wrong, 0);
    /* 1 GiB or 256 MiB: nothing here should run out. */
    KCHECK_EQ(refused, 0);
    if (!same_counts(&after, &before))
        kprintf("\n    mm_stress: heap blocks %lu before, %lu after; free pages + kernel "
                "tables + registry %lu before, %lu after (free %lu/%lu, tables %lu/%lu, deferred "
                "%lu/%lu, all page tables %lu/%lu, heap slab pages %lu/%lu, large-block registry pages %lu/%lu)\n    ",
                (unsigned long)before.live_blocks, (unsigned long)after.live_blocks,
                (unsigned long)before.pages, (unsigned long)after.pages,
                (unsigned long)before.free_pages, (unsigned long)after.free_pages,
                (unsigned long)before.tables, (unsigned long)after.tables,
                (unsigned long)before.deferred_pages, (unsigned long)after.deferred_pages,
                (unsigned long)before.table_pages, (unsigned long)after.table_pages,
                (unsigned long)before.slab_pages, (unsigned long)after.slab_pages,
                (unsigned long)before.registry_pages, (unsigned long)after.registry_pages);
    KCHECK_EQ(after.live_blocks, before.live_blocks);
    KCHECK_EQ(after.pages, before.pages);
    KCHECK_EQ(before.empty_tables, 0);   /* no empty table kept linked */
    KCHECK_EQ(after.empty_tables, 0);
    KCHECK(pmm_check_consistency(problem, sizeof problem));
    KCHECK(kheap_check_consistency(problem, sizeof problem));
}

/*
 * mem_settle_like waits for earlier tests' ended work once, then retries
 * only the counts (fresh review, 25 December 2026). Each wait can take
 * seconds (the firewall, a program's sound, programs being taken apart,
 * ended threads), and running it at each 20 ms retry made a settle that
 * never matched run many times over its time-out. Counts that can never
 * match: the settle gives up after its 300 ms, having waited once.
 */
KTEST(mem_settle_like_waits_for_ended_work_once_and_keeps_its_time_out)
{
    struct mem_snapshot before, after;
    mem_snapshot_now(&before);
    struct mem_snapshot unreachable = before;
    unreachable.comparable_pages += 1000000;
    unreachable.heap_allocations += 1000000;
    uint64_t waits = mem_test_ended_work_waits();
    uint64_t start = timer_uptime_ms();
    KCHECK(mem_settle_like(&unreachable, 300, &after));
    uint64_t took = timer_uptime_ms() - start;
    uint64_t waited = mem_test_ended_work_waits() - waits;
    kprintf("(%lu ms, %lu waits) ", (unsigned long)took, (unsigned long)waited);
    KCHECK_EQ(waited, 1);
    KCHECK(after.comparable_pages != unreachable.comparable_pages);
}
