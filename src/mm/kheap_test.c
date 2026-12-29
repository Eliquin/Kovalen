/*
 * kheap_test.c - tests for kmalloc/kfree.
 */
#include "arch/x86_64/smp.h"
#include <stdint.h>
#include "mm/kheap.h"
#include "mm/kheap_internal.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "arch/x86_64/cpu.h"
#include "mm/memory.h"
#include "arch/x86_64/probe.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "test/ktest.h"

static uint64_t live_allocations(void)
{
    struct kheap_stats stats;
    kheap_get_stats(&stats);
    return stats.live_allocations;
}

KTEST(kheap_every_size_is_usable_and_aligned)
{
    uint64_t before = live_allocations();
    /* Sizes around each class boundary, plus large ones. */
    static const size_t sizes[] = { 1, 15, 16, 17, 31, 32, 33, 100, 128, 129,
                                    511, 512, 513, 1023, 1024, 1025, 4000,
                                    4096, 10000, 65536 };
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        uint8_t *p = kmalloc(sizes[i]);
        KCHECK(p != NULL);
        KCHECK(IS_ALIGNED((uintptr_t)p, 16));
        KCHECK(ksize(p) >= sizes[i]);
        KCHECK_EQ(kheap_check(p), KHEAP_OK);
        memset(p, 0xA5, sizes[i]);               /* every byte writable */
        KCHECK_EQ(p[sizes[i] - 1], 0xA5);
        kfree(p);
    }
    KCHECK_EQ(live_allocations(), before);
}

KTEST(kheap_allocations_never_overlap)
{
    /* Many live allocations of mixed sizes, each filled with its own
     * pattern; afterwards every pattern must be intact. */
    enum { N = 300 };
    static uint8_t *ptrs[N];
    static size_t lens[N];
    uint64_t before = live_allocations();

    for (int i = 0; i < N; i++) {
        lens[i] = 1 + (size_t)((i * 37) % 2000);
        ptrs[i] = kmalloc(lens[i]);
        KCHECK(ptrs[i] != NULL);
        memset(ptrs[i], (uint8_t)i, lens[i]);
    }
    for (int i = 0; i < N; i++) {
        for (size_t j = 0; j < lens[i]; j++)
            KCHECK_EQ(ptrs[i][j], (uint8_t)i);
    }
    /* Free every other one, allocate again, check nothing was disturbed. */
    for (int i = 0; i < N; i += 2)
        kfree(ptrs[i]);
    for (int i = 0; i < N; i += 2) {
        ptrs[i] = kmalloc(lens[i]);
        KCHECK(ptrs[i] != NULL);
        memset(ptrs[i], (uint8_t)i, lens[i]);
    }
    for (int i = 0; i < N; i++) {
        for (size_t j = 0; j < lens[i]; j++)
            KCHECK_EQ(ptrs[i][j], (uint8_t)i);
        kfree(ptrs[i]);
    }
    KCHECK_EQ(live_allocations(), before);
}

KTEST(kheap_zeroing_variants)
{
    /* Dirty a block, free it, then kzalloc the same size: likely the same
     * slot, so this really tests the zeroing. */
    uint8_t *dirty = kmalloc(200);
    KCHECK(dirty != NULL);
    memset(dirty, 0xFF, 200);
    kfree(dirty);

    uint8_t *z = kzalloc(200);
    KCHECK(z != NULL);
    for (int i = 0; i < 200; i++)
        KCHECK_EQ(z[i], 0);
    kfree(z);

    uint32_t *arr = kcalloc(50, sizeof(uint32_t));
    KCHECK(arr != NULL);
    for (int i = 0; i < 50; i++)
        KCHECK_EQ(arr[i], 0);
    kfree(arr);
}

KTEST(kheap_rejects_bad_sizes)
{
    KCHECK(kmalloc(0) == NULL);
    /* count * size overflows 64 bits: must fail, not allocate a tiny block. */
    KCHECK(kcalloc(SIZE_MAX / 2, 4) == NULL);
    KCHECK(kmalloc(SIZE_MAX) == NULL);
    KCHECK(kmalloc((size_t)1 << 40) == NULL);    /* 1 TiB */
    kfree(NULL);                                 /* allowed, does nothing */
}

KTEST(kheap_realloc_keeps_data)
{
    uint8_t *p = kmalloc(20);
    KCHECK(p != NULL);
    for (int i = 0; i < 20; i++)
        p[i] = (uint8_t)i;

    /* Grow through several classes and into a large block. */
    size_t sizes[] = { 40, 300, 1000, 5000, 20000 };
    for (size_t s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
        p = krealloc(p, sizes[s]);
        KCHECK(p != NULL);
        for (int i = 0; i < 20; i++)
            KCHECK_EQ(p[i], i);
    }
    /* Shrinking keeps the same block. */
    uint8_t *same = krealloc(p, 10);
    KCHECK(same == p);
    KCHECK(krealloc(same, 0) == NULL);         /* = kfree */

    uint8_t *fresh = krealloc(NULL, 64);        /* = kmalloc */
    KCHECK(fresh != NULL);
    kfree(fresh);
}

KTEST(kheap_detects_invalid_and_freed_pointers)
{
    uint8_t *p = kmalloc(64);
    KCHECK(p != NULL);
    KCHECK_EQ(kheap_check(p), KHEAP_OK);
    KCHECK_EQ(kheap_check(p + 8), KHEAP_NOT_START);      /* middle of a block  */

    static uint64_t not_heap;
    KCHECK_EQ(kheap_check(&not_heap), KHEAP_NOT_HEAP);  /* a global variable  */
    KCHECK_EQ(kheap_check((void *)0x1000), KHEAP_NOT_HEAP); /* unmapped        */

    /* Keep a second block alive in the same slab so the slab isn't
     * released, then free p: it's now a free slot (use-after-free). */
    uint8_t *keep = kmalloc(64);
    KCHECK(keep != NULL);
    kfree(p);
    KCHECK_EQ(kheap_check(p), KHEAP_FREED);
    kfree(keep);
}

KTEST(kheap_large_blocks_are_guarded)
{
    /* A large block is followed (after its last page) by the next block's
     * guard page or unused space: overrunning it faults immediately. */
    uint8_t *big = kmalloc(3 * PAGE_SIZE);
    KCHECK(big != NULL);
    size_t usable = ksize(big);
    KCHECK(usable >= 3 * PAGE_SIZE);
    KCHECK_EQ(probe_write_u64(big + usable - 8, 1), 0);     /* last word: ok */
    KCHECK_EQ(probe_write_u64(big + usable, 1), -EFAULT);   /* one past: fault */
    kfree(big);
}

KTEST(kheap_stress_mixed_alloc_free)
{
    /* A pseudo-random sequence of allocations and frees, checking
     * contents along the way. Simple "xorshift" random generator. */
    enum { SLOTS = 64, ROUNDS = 4000 };
    static uint8_t *slot_ptr[SLOTS];
    static uint32_t slot_len[SLOTS];
    uint64_t before = live_allocations();
    uint64_t rng = 0x9E3779B97F4A7C15ull;

    for (int r = 0; r < ROUNDS; r++) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        int i = (int)(rng % SLOTS);
        if (slot_ptr[i]) {
            uint8_t expected = (uint8_t)(slot_len[i] * 31);
            KCHECK_EQ(slot_ptr[i][0], expected);
            KCHECK_EQ(slot_ptr[i][slot_len[i] - 1], expected);
            kfree(slot_ptr[i]);
            slot_ptr[i] = NULL;
        } else {
            slot_len[i] = 1 + (uint32_t)((rng >> 20) % 3000);
            slot_ptr[i] = kmalloc(slot_len[i]);
            KCHECK(slot_ptr[i] != NULL);
            memset(slot_ptr[i], (uint8_t)(slot_len[i] * 31), slot_len[i]);
        }
    }
    for (int i = 0; i < SLOTS; i++) {
        kfree(slot_ptr[i]);
        slot_ptr[i] = NULL;
    }
    KCHECK_EQ(live_allocations(), before);
}

/* ---------------------------------------------------------------------
 * The independent review: class mapping, authoritative metadata, damage
 * detection, exhaustion, statistics. The damage tests overwrite REAL heap
 * structures, check that the damage is seen, and repair them - all with
 * interrupts off, so no interrupt handler can use the heap meanwhile.
 * --------------------------------------------------------------------- */

static struct kheap_stats heap_stats(void)
{
    struct kheap_stats s;
    kheap_get_stats(&s);
    return s;
}

static uint64_t free_pages_now(void)
{
    struct pmm_stats s;
    pmm_get_stats(&s);
    return s.free_pages;
}

/* Take pages until only `keep` are free; a list threaded through them. */
static pmm_shortage_handler drained_handler;

static phys_addr_t drain_until(uint64_t keep)
{
    /* While drained, the page cache gives the allocator nothing back
     * (pmm_set_shortage_handler): the counts here must stay exact. */
    drained_handler = pmm_set_shortage_handler(NULL);
    phys_addr_t list = PHYS_NULL;
    while (free_pages_now() > keep) {
        phys_addr_t page = pmm_alloc_page();
        if (page == PHYS_NULL)
            break;
        *(phys_addr_t *)phys_to_virt(page) = list;
        list = page;
    }
    return list;
}

static void give_back(phys_addr_t list)
{
    while (list != PHYS_NULL) {
        phys_addr_t next = *(phys_addr_t *)phys_to_virt(list);
        pmm_free_page(list);
        list = next;
    }
    pmm_set_shortage_handler(drained_handler);
}

static bool heap_consistent(void)
{
    char problem[160];
    bool ok = kheap_check_consistency(problem, sizeof problem);
    if (!ok)
        kprintf("    heap problem: %s\n", problem);
    return ok;
}

KTEST(kheap_sizes_map_to_the_right_class)
{
    void *a = kmalloc(16), *b = kmalloc(100), *c = kmalloc(1024), *d = kmalloc(1025);
    void *e = kmalloc(8192), *f = kmalloc(8193);
    KCHECK(a && b && c && d && e && f);
    KCHECK_EQ(ksize(a), 16);
    KCHECK_EQ(ksize(b), 128);
    KCHECK_EQ(ksize(c), 1024);
    /* 1025 to 8192: the medium slab classes (K838), in the direct map. */
    KCHECK_EQ(ksize(d), 2048);
    KCHECK_EQ(ksize(e), 8192);
    KCHECK(!vmm_in_kernel_area((uintptr_t)d) && !vmm_in_kernel_area((uintptr_t)e));
    /* 8193 is the first large size: whole pages in the kernel area. */
    KCHECK(vmm_in_kernel_area((uintptr_t)f));
    KCHECK_EQ(ksize(f), 3 * PAGE_SIZE - LARGE_HEADER_SIZE);
    KCHECK(!vmm_in_kernel_area((uintptr_t)c));
    kfree(a); kfree(b); kfree(c); kfree(d); kfree(e); kfree(f);

    /* A freed slot is the next one handed out (last in, first out). The
     * other CPUs stand still meanwhile: one of them could take the slot. */
    smp_pause_others();
    void *first = kmalloc(200);
    kfree(first);
    void *again = kmalloc(200);
    smp_resume_others();
    KCHECK(first == again);
    kfree(again);
    KCHECK(heap_consistent());
}

KTEST(kheap_statistics_separate_requested_from_usable)
{
    struct kheap_stats before = heap_stats();
    void *small = kmalloc(100);                 /* 128-byte slot         */
    void *large = kmalloc(9000);                /* three pages           */
    KCHECK(small && large);
    struct kheap_stats during = heap_stats();
    KCHECK_EQ(during.live_requested - before.live_requested, 100 + 9000);
    KCHECK_EQ(during.live_bytes - before.live_bytes, 128 + 3 * PAGE_SIZE - LARGE_HEADER_SIZE);

    /* Shrinking in place only changes what was requested. */
    KCHECK(krealloc(small, 40) == small);
    KCHECK_EQ(heap_stats().live_requested - before.live_requested, 40 + 9000);
    kfree(small);
    kfree(large);
    struct kheap_stats after = heap_stats();
    KCHECK_EQ(after.live_requested, before.live_requested);
    KCHECK_EQ(after.live_bytes, before.live_bytes);

    /* Every NULL for a real request counts as a failure - also the
     * impossible sizes refused before any memory is touched. */
    KCHECK(kmalloc((size_t)1 << 40) == NULL);
    KCHECK(kcalloc(SIZE_MAX / 2, 4) == NULL);
    KCHECK(kmalloc(0) == NULL);                 /* nothing asked: not one */
    KCHECK_EQ(heap_stats().failed_allocations, after.failed_allocations + 2);
}

KTEST(kheap_rejects_damaged_slab_headers)
{
    uint8_t *p = kmalloc(64);
    KCHECK(p != NULL);
    struct slab *s = (struct slab *)ALIGN_DOWN((uintptr_t)p, PAGE_SIZE);
    struct slab saved;
    enum kheap_status magic, cls, zero_size, capacity, free_count, seal, intact;

    /* The damage is visible to every CPU: the others stand still until it
     * is repaired (another CPU allocating from this slab would panic). */
    smp_pause_others();
    memcpy(&saved, s, sizeof saved);
    s->magic = 0;                  magic = kheap_check(p);      *s = saved;
    s->class_index = 15;           cls = kheap_check(p);        *s = saved;
    s->slot_size = 0;              zero_size = kheap_check(p);  *s = saved;  /* no / 0 */
    s->capacity = 9999;            capacity = kheap_check(p);   *s = saved;
    s->free_count = 9999;          free_count = kheap_check(p); *s = saved;
    s->seal ^= 1;                  seal = kheap_check(p);       *s = saved;
    intact = kheap_check(p);
    smp_resume_others();

    KCHECK_EQ(magic, KHEAP_NOT_HEAP);           /* no magic: not a slab   */
    KCHECK_EQ(cls, KHEAP_CORRUPT);
    KCHECK_EQ(zero_size, KHEAP_CORRUPT);
    KCHECK_EQ(capacity, KHEAP_CORRUPT);
    KCHECK_EQ(free_count, KHEAP_CORRUPT);
    KCHECK_EQ(seal, KHEAP_CORRUPT);
    KCHECK_EQ(intact, KHEAP_OK);
    kfree(p);
    KCHECK(heap_consistent());
}

KTEST(kheap_detects_damaged_free_lists_and_poison)
{
    /* The damage below is visible to every CPU: the others stand still
     * until it is repaired. No KCHECK in between: a failed one returns at
     * once, and the others would never be resumed. */
    smp_pause_others();

    /* Two blocks in one slab: free `victim`, keep `keep` so the slab stays.
     * Two allocations in a row usually share a slab; when `keep` took the
     * last slot of one, try again (the misses are freed at the end). */
    enum { TRIES = 32 };
    uint8_t *misses[TRIES];
    size_t missed = 0;
    uint8_t *keep = kmalloc(256);
    uint8_t *victim = kmalloc(256);
    while (keep != NULL && victim != NULL && missed < TRIES &&
           ALIGN_DOWN((uintptr_t)keep, PAGE_SIZE) != ALIGN_DOWN((uintptr_t)victim, PAGE_SIZE)) {
        misses[missed++] = keep;
        keep = victim;
        victim = kmalloc(256);
    }
    bool same_slab = keep != NULL && victim != NULL &&
        ALIGN_DOWN((uintptr_t)keep, PAGE_SIZE) == ALIGN_DOWN((uintptr_t)victim, PAGE_SIZE);
    if (!same_slab) {
        smp_resume_others();
        while (missed > 0)
            kfree(misses[--missed]);
        kfree(keep);
        kfree(victim);
        KCHECK(same_slab);
    }
    kfree(victim);

    /* 1. A use-after-free write into the poison. */
    victim[100] = 0;
    bool poison_seen = !kheap_check_consistency(NULL, 0);
    victim[100] = POISON_BYTE;

    /* 2. A use-after-free write into the 8 bytes the poison can't cover:
     *    the free-list link. Pointing it into the middle of a slot, or at
     *    an allocated slot, must both be seen. */
    void *link = *(void **)victim;
    *(void **)victim = keep + 8;
    bool middle_seen = !kheap_check_consistency(NULL, 0);
    *(void **)victim = keep;
    bool allocated_seen = !kheap_check_consistency(NULL, 0);
    *(void **)victim = link;
    bool repaired = kheap_check_consistency(NULL, 0);
    smp_resume_others();
    while (missed > 0)
        kfree(misses[--missed]);

    KCHECK(poison_seen);
    KCHECK(middle_seen);
    KCHECK(allocated_seen);
    KCHECK(repaired);
    KCHECK_EQ(kheap_check(victim), KHEAP_FREED);    /* ksize/kfree: panic */
    kfree(keep);
    KCHECK(heap_consistent());
}

KTEST(kheap_large_blocks_follow_the_registry_not_the_header)
{
    uint8_t *big = kmalloc(3 * PAGE_SIZE);
    KCHECK(big != NULL);
    struct large_header *h = (struct large_header *)(big - LARGE_HEADER_SIZE);
    KCHECK_EQ(kheap_check(big), KHEAP_OK);
    KCHECK_EQ(kheap_check(big + 16), KHEAP_NOT_START);

    /* An underflow that rewrites the page count (2 -> 200, as in the
     * review), or the magic: detected, never used. */
    smp_pause_others();                 /* see the test above */
    uint64_t pages = h->pages;
    h->pages = 200;
    enum kheap_status grown = kheap_check(big);
    bool grown_seen = !kheap_check_consistency(NULL, 0);
    h->pages = pages;
    h->magic ^= 1;
    enum kheap_status no_magic = kheap_check(big);
    h->magic ^= 1;
    smp_resume_others();
    KCHECK_EQ(grown, KHEAP_CORRUPT);
    KCHECK(grown_seen);
    KCHECK_EQ(no_magic, KHEAP_CORRUPT);
    KCHECK_EQ(kheap_check(big), KHEAP_OK);

    /* Freed: no longer in the registry, so a second kfree is caught. */
    kfree(big);
    KCHECK_EQ(kheap_check(big), KHEAP_FREED);
    KCHECK(heap_consistent());
}

KTEST(kheap_out_of_memory_returns_null_and_leaks_nothing)
{
    struct kheap_stats before = heap_stats();
    uint64_t free_before = free_pages_now();

    /* No free pages at all: small requests use up the slabs' free slots,
     * then fail; large ones fail at once. */
    phys_addr_t taken = drain_until(0);
    void *chain = NULL;
    int got = 0;
    for (; got < 100000; got++) {
        void **p = kmalloc(1024);
        if (p == NULL)
            break;
        *p = chain;
        chain = p;
    }
    void *large = kmalloc(64 * 1024);
    while (chain != NULL) {
        void *next = *(void **)chain;
        kfree(chain);
        chain = next;
    }
    give_back(taken);

    KCHECK(got < 100000);
    KCHECK(large == NULL);
    struct kheap_stats after = heap_stats();
    KCHECK(after.failed_allocations >= before.failed_allocations + 2);
    KCHECK_EQ(after.live_allocations, before.live_allocations);
    KCHECK_EQ(after.live_requested, before.live_requested);
    /* Every page is back - except at most an empty slab kept for reuse. */
    KCHECK_EQ(free_pages_now() + (after.slab_pages - before.slab_pages), free_before);
    KCHECK(heap_consistent());
}

KTEST(kheap_failed_realloc_keeps_the_original)
{
    uint8_t *p = kmalloc(100);
    KCHECK(p != NULL);
    for (int i = 0; i < 100; i++)
        p[i] = (uint8_t)i;

    phys_addr_t taken = drain_until(0);
    uint8_t *q = krealloc(p, 256 * 1024);       /* can't: no memory      */
    give_back(taken);

    KCHECK(q == NULL);
    KCHECK_EQ(kheap_check(p), KHEAP_OK);        /* still allocated...    */
    for (int i = 0; i < 100; i++)
        KCHECK_EQ(p[i], (uint8_t)i);            /* ...and unchanged      */

    /* Growth that works copies exactly what was asked for. */
    q = krealloc(p, 3000);
    KCHECK(q != NULL && q != p);
    for (int i = 0; i < 100; i++)
        KCHECK_EQ(q[i], (uint8_t)i);
    KCHECK_EQ(kheap_check(p), KHEAP_FREED);
    kfree(q);
    KCHECK(heap_consistent());
}

/* LARGE BLOCKS KEPT FOR REUSE (kheap.c, PLAN.md K254): a freed large block
 * of a few pages stays mapped, poisoned, and the next request of that size
 * gets it back zeroed - no unmap, so no TLB shootdown. A write after the
 * free is still caught; kheap_trim gives everything back. The other CPUs
 * stand still meanwhile (one of them could take the block). */
KTEST(kheap_freed_large_blocks_are_kept_poisoned_and_reused)
{
    smp_pause_others();
    kheap_trim();                               /* nothing kept to start */
    uint64_t kept_at_start = heap_stats().large_kept_pages;
    uint8_t *a = kmalloc(9000);                 /* three pages           */
    if (a == NULL) {
        smp_resume_others();
        KCHECK(a != NULL);
    }
    memset(a, 0x5A, 9000);
    kfree(a);
    uint64_t kept = heap_stats().large_kept_pages;
    uint8_t *b = kmalloc(10000);                /* three pages: it again */
    if (b == NULL) {
        smp_resume_others();
        KCHECK(b != NULL);
    }
    bool zeroed = true;
    for (size_t i = 0; zeroed && i < 10000; i++)
        zeroed = b[i] == 0;
    enum kheap_status live = kheap_check(b);
    kfree(b);

    /* A write after the free: found in the poison, then repaired. With
     * interrupts off, so no handler takes the damaged block meanwhile. */
    char problem[160];
    uint64_t flags = irq_save();
    uint8_t saved = b[100];
    b[100] = 0;
    bool found = !kheap_check_consistency(problem, sizeof problem);
    b[100] = saved;
    bool repaired = kheap_check_consistency(problem, sizeof problem);
    irq_restore(flags);

    size_t released = kheap_trim();
    uint64_t value;
    int gone = probe_read_u64(b, &value);       /* unmapped now          */
    smp_resume_others();

    KCHECK(a != NULL);
    KCHECK_EQ(kept_at_start, 0);
    KCHECK_EQ(kept, 3);
    KCHECK(b == a);
    KCHECK(zeroed);
    KCHECK_EQ(live, KHEAP_OK);
    KCHECK(found);
    KCHECK(repaired);
    KCHECK(released >= 3);
    KCHECK_EQ(heap_stats().large_kept_pages, 0);
    KCHECK_EQ(gone, -EFAULT);
    KCHECK(heap_consistent());
}

/*
 * K838: the medium classes' slabs (2048, 4096, 8192 bytes) keep their
 * headers outside the slots. A block whose bytes look like a slab header
 * - here a copy of a real one, at the start of a page - never makes the
 * heap read it as one: the blocks stay OK, free and check clean. (Read
 * from the slot, the copy's seal, made for another address, would have
 * reported damage.)
 */
KTEST(kheap_medium_blocks_never_read_their_contents_as_a_header)
{
    uint8_t *small = kmalloc(64);
    uint8_t *page_a = kmalloc(4096), *page_b = kmalloc(4096);
    uint8_t *half_a = kmalloc(2048), *half_b = kmalloc(2048);
    KCHECK(small && page_a && page_b && half_a && half_b);
    if (!small || !page_a || !page_b || !half_a || !half_b) {
        kfree(small); kfree(page_a); kfree(page_b); kfree(half_a); kfree(half_b);
        return;
    }
    /* 4096-byte slots start pages; a 2048-byte one at an odd slot has a
     * page start inside its neighbour. */
    const uint8_t *header = (const uint8_t *)ALIGN_DOWN((uintptr_t)small, PAGE_SIZE);
    bool page_aligned = IS_ALIGNED((uintptr_t)page_a, PAGE_SIZE) &&
                        IS_ALIGNED((uintptr_t)page_b, PAGE_SIZE);
    memcpy(page_a, header, SLAB_HEADER_SIZE);
    memcpy(page_b, header, SLAB_HEADER_SIZE);
    memcpy(half_a, header, SLAB_HEADER_SIZE);
    memcpy(half_b, header, SLAB_HEADER_SIZE);
    enum kheap_status a = kheap_check(page_a), b = kheap_check(page_b);
    enum kheap_status c = kheap_check(half_a), d = kheap_check(half_b);
    bool consistent = heap_consistent();
    kfree(page_a);
    kfree(page_b);
    kfree(half_a);
    kfree(half_b);
    kfree(small);
    KCHECK(page_aligned);
    KCHECK_EQ(a, KHEAP_OK);
    KCHECK_EQ(b, KHEAP_OK);
    KCHECK_EQ(c, KHEAP_OK);
    KCHECK_EQ(d, KHEAP_OK);
    KCHECK(consistent);
    KCHECK(heap_consistent());
}

/*
 * Review of K838: with no 32 KiB aligned run to be had (physical memory
 * in scattered pages), a 2/4/8 KiB kmalloc falls back to a large block
 * rather than fail with memory free.
 */
KTEST(kheap_medium_sizes_fall_back_when_no_span_can_be_had)
{
    kheap_refuse_medium_slabs_for_tests(true);
    kheap_drain_cpu_caches();
    static const size_t sizes[] = { 1500, 4096, 8000 };
    void *blocks[3];
    bool all = true, usable = true;
    for (int i = 0; i < 3; i++) {
        blocks[i] = kmalloc(sizes[i]);
        all = all && blocks[i] != NULL;
        if (blocks[i] != NULL) {
            memset(blocks[i], 0xA5, sizes[i]);
            usable = usable && kheap_check(blocks[i]) == KHEAP_OK;
        }
    }
    for (int i = 0; i < 3; i++)
        kfree(blocks[i]);
    kheap_refuse_medium_slabs_for_tests(false);
    char problem[160];
    bool consistent = kheap_check_consistency(problem, sizeof problem);
    KCHECK(all);
    KCHECK(usable);
    KCHECK(consistent);
}

/*
 * K841: the bytes of a slab slot after the size asked for are poison
 * until the block is freed; writing one is an overflow, caught by
 * kheap_check, ksize/krealloc/kfree (which panic) and the consistency
 * walk. In every slab class, medium ones included. krealloc moves the
 * tail with the size. (The panics themselves aren't run: the checks they
 * act on are.)
 */
KTEST(writing_past_a_slab_blocks_end_is_caught)
{
    static const size_t sizes[] = { 10, 100, 1000, 1500, 3000, 6000 };
    char problem[200];
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        uint8_t *p = kmalloc(sizes[i]);
        KCHECK(p != NULL);
        if (p == NULL)
            continue;
        KCHECK(ksize(p) > sizes[i]);        /* a tail to check */
        memset(p, 0xA5, sizes[i]);          /* every byte asked for is the caller's */
        KCHECK_EQ(kheap_check(p), KHEAP_OK);
        uint8_t was = p[sizes[i]];
        p[sizes[i]] = 0x00;                 /* one byte too far */
        KCHECK_EQ(kheap_check(p), KHEAP_CORRUPT);
        bool walk_ok = kheap_check_consistency(problem, sizeof problem);
        KCHECK(!walk_ok);
        KCHECK(strstr(problem, "past its end") != NULL);
        p[sizes[i]] = was;                  /* repaired: whole again */
        KCHECK_EQ(kheap_check(p), KHEAP_OK);
        /* Shrunk in place: the bytes given up are the tail now. */
        uint8_t *q = krealloc(p, sizes[i] / 2);
        KCHECK(q == p);
        KCHECK_EQ(kheap_check(q), KHEAP_OK);
        q[sizes[i] / 2] = 0x00;
        KCHECK_EQ(kheap_check(q), KHEAP_CORRUPT);
        q[sizes[i] / 2] = was;
        /* Grown back in place: the new bytes are the caller's. */
        q = krealloc(q, sizes[i]);
        KCHECK(q == p);
        memset(q, 0x5A, sizes[i]);
        KCHECK_EQ(kheap_check(q), KHEAP_OK);
        kfree(q);
    }
    KCHECK(kheap_check_consistency(problem, sizeof problem));
}

/* K841: with `kheap_guard`, a block of 1025-8192 bytes is a large block,
 * ending at a page's end with nothing mapped right behind it (the next
 * block's guard page, or no block). */
KTEST(kheap_guard_puts_medium_blocks_behind_guard_pages)
{
    bool was = kheap_medium_guard();
    kheap_set_medium_guard(true);
    uint8_t *p = kmalloc(4096), *small = kmalloc(512);
    kheap_set_medium_guard(was);
    KCHECK(p != NULL && small != NULL);
    if (p != NULL) {
        KCHECK(vmm_in_kernel_area((uintptr_t)p));       /* a large block */
        size_t usable = ksize(p);
        uintptr_t after = ALIGN_UP((uintptr_t)p + usable, PAGE_SIZE);
        uint64_t beyond;
        KCHECK(usable >= 4096);
        KCHECK_EQ(after, (uintptr_t)p + usable);         /* it ends at a page's end */
        KCHECK(probe_read_u64((const void *)after, &beyond) < 0);   /* nothing there */
        memset(p, 1, 4096);
        kfree(p);
    }
    if (small != NULL) {
        KCHECK(!vmm_in_kernel_area((uintptr_t)small));  /* small ones stay slabs */
        kfree(small);
    }
    /* Off again: a medium block is a slab slot. */
    uint8_t *m = kmalloc(4096);
    KCHECK(m != NULL);
    if (m != NULL) {
        KCHECK(!vmm_in_kernel_area((uintptr_t)m) || was);
        kfree(m);
    }
}
