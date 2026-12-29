/*
 * kheap.h - the kernel heap: kmalloc() and kfree(), the kernel's version of
 *           malloc() and free(). See kheap.c for how it works.
 *
 * Rules:
 *  - Memory from kmalloc is aligned to 16 bytes and NOT cleared.
 *    Use kzalloc() if you need zeros.
 *  - kmalloc returns NULL when memory runs out. ALWAYS check.
 *  - kfree(NULL) does nothing. Freeing anything else that didn't come from
 *    kmalloc, freeing twice, or freeing a block whose heap data was
 *    damaged is a kernel bug: it panics, saying which.
 *  - kmalloc(0) returns NULL (not counted as a failure).
 *  - All functions may be used from interrupt handlers (the heap lock
 *    keeps interrupts off while it is held).
 *  - Boot order: kheap_init() only after vmm_init(); kmalloc only after
 *    kheap_init(). Both are checked (panic: "boot order bug").
 */
#ifndef MM_KHEAP_H
#define MM_KHEAP_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

void  kheap_init(void);

void *kmalloc(size_t size);
void *kzalloc(size_t size);                     /* zero-filled            */
void *kcalloc(size_t count, size_t size);       /* zero-filled array,
                                                   overflow-checked       */
void *krealloc(void *ptr, size_t new_size);     /* resize, keeping data   */
void  kfree(void *ptr);

/* How many bytes the block at ptr occupies (>= the size asked for: the
 * slot or page-rounded size) - what it costs. Only the size asked for may
 * be written: a slab block's bytes after it are checked as poison when it
 * is freed (K841). Panics if ptr is not a LIVE kmalloc block. */
size_t ksize(const void *ptr);

/*
 * Check a pointer without using it. Never panics, changes nothing.
 *   KHEAP_OK         a live block from kmalloc, starting at ptr
 *   KHEAP_NOT_HEAP   not heap memory at all
 *   KHEAP_NOT_START  heap memory, but not where a block starts
 *   KHEAP_FREED      a block that is free now (double free / use after
 *                    free), or a large block that no longer exists
 *   KHEAP_CORRUPT    the heap's own data around ptr is damaged
 * kfree, ksize and krealloc run the same check and panic on anything but
 * KHEAP_OK, with kheap_status_name() in the message.
 */
enum kheap_status {
    KHEAP_OK = 0,
    KHEAP_NOT_HEAP,
    KHEAP_NOT_START,
    KHEAP_FREED,
    KHEAP_CORRUPT,
};
enum kheap_status kheap_check(const void *ptr);
const char *kheap_status_name(enum kheap_status status);

/*
 * Walk the whole heap: every slab header, bitmap, free list and poison
 * byte, every large block against the registry, every counter. True if
 * all is consistent; otherwise false with the first problem in
 * problem[size]. Takes the heap lock for the whole walk (milliseconds):
 * for tests, the shell and diagnostics, not hot paths.
 */
bool kheap_check_consistency(char *problem, size_t size);
/* Tests: the 2/4/8 KiB classes find no slot and no new span (true), as
 * with fragmented physical memory; kmalloc must fall back. */
void kheap_refuse_medium_slabs_for_tests(bool refuse);
/* The boot option `kheap_guard` (K841): blocks of 1025-8192 bytes as large
 * blocks, each behind an unmapped guard page, instead of in medium slabs -
 * slower, for chasing an overflow. Blocks already handed out keep their
 * kind. */
void kheap_set_medium_guard(bool on);
bool kheap_medium_guard(void);

/* The small-object size classes (16 ... 8192 bytes; K838); see kheap.c. */
#define KHEAP_CLASS_COUNT 10

struct kheap_stats {
    uint64_t live_allocations;  /* kmalloc'd and not yet freed             */
    uint64_t live_bytes;        /* their USABLE size: slot sizes, whole
                                   pages for large blocks (what they cost)  */
    uint64_t live_requested;    /* the sizes callers ASKED for; the gap to
                                   live_bytes is internal fragmentation     */
    uint64_t slab_pages;        /* pages used for small objects            */
    uint64_t large_pages;       /* pages used for large blocks             */
    uint64_t registry_pages;    /* pages of the heap's own tables: the
                                   large-block registry, the medium slabs'
                                   headers (kheap.c)                       */
    uint64_t large_live;        /* large blocks in use                     */
    uint64_t large_kept_pages;  /* freed large blocks kept mapped for reuse
                                   (kheap.c; kheap_trim gives them back)    */
    uint64_t peak_bytes;        /* the most live_bytes ever, since boot    */
    uint64_t failed_allocations;/* requests (size > 0) that got NULL: out of
                                   memory, or an impossible size           */
    uint64_t cpu_cached_objects;/* free small blocks waiting in the CPUs'
                                   own caches (kheap.c, PER-CPU CACHES):
                                   not in use, not in live_allocations     */
    /* Those caches since the boot, all CPUs and classes together (kheap.c,
     * PER-CPU CACHES): small allocations a CPU's cache served (hits) or
     * found empty (misses), and the batches it took from (refills) and
     * gave back to (drains) the slabs. */
    uint64_t cpu_cache_hits;
    uint64_t cpu_cache_misses;
    uint64_t cpu_cache_refills;
    uint64_t cpu_cache_drains;
    uint32_t class_size[KHEAP_CLASS_COUNT];   /* slot size of each class    */
    uint64_t class_live[KHEAP_CLASS_COUNT];   /* objects in use, per class  */
};
void kheap_get_stats(struct kheap_stats *stats);

/* Empty the CPUs' own caches of free blocks, then release the empty slabs
 * the size classes keep cached for reuse (one per class at most) and the freed large blocks kept mapped for reuse (a few
 * of up to 32 KiB each); returns how many pages went back. For leak tests
 * that compare free pages exactly (kheap.c explains why). */
size_t kheap_trim(void);

/* Give every free block waiting in a CPU's own cache (kheap.c, PER-CPU
 * CACHES) back to its slab; returns how many. kmalloc does it on its own
 * before it fails; kheap_trim does it first. */
size_t kheap_drain_cpu_caches(void);

#endif
