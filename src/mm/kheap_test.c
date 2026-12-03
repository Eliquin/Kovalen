/*
 * kheap_test.c - tests for kmalloc/kfree.
 */
#include <stdint.h>
#include "mm/kheap.h"
#include "mm/memory.h"
#include "arch/x86_64/probe.h"
#include "lib/errno.h"
#include "lib/string.h"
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
        KCHECK_EQ(kheap_validate(p), 0);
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
    KCHECK_EQ(kheap_validate(p), 0);
    KCHECK_EQ(kheap_validate(p + 8), -EINVAL);      /* middle of a block  */

    static uint64_t not_heap;
    KCHECK_EQ(kheap_validate(&not_heap), -EINVAL);  /* a global variable  */
    KCHECK_EQ(kheap_validate((void *)0x1000), -EINVAL); /* unmapped        */

    /* Keep a second block alive in the same slab so the slab isn't
     * released, then free p: it's now a free slot (use-after-free). */
    uint8_t *keep = kmalloc(64);
    KCHECK(keep != NULL);
    kfree(p);
    KCHECK_EQ(kheap_validate(p), -ENOENT);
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
