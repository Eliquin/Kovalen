/*
 * kheap_internal.h - the kernel heap's on-page data structures.
 *
 * Only for kheap.c and its tests (kheap_test.c, which deliberately damages
 * these structures to prove the damage is detected). Nothing else may
 * include this: the rest of the kernel sees only kheap.h.
 */
#ifndef MM_KHEAP_INTERNAL_H
#define MM_KHEAP_INTERNAL_H

#include <stdint.h>
#include "mm/kheap.h"
#include "mm/memory.h"

#define SLAB_MAGIC   0x534C41424C4F434Bull   /* "SLABLOCK" in ASCII */
#define LARGE_MAGIC  0x4C41524745424C4Bull   /* "LARGEBLK"          */
#define LARGE_KEPT_MAGIC 0x4B4550544C415247ull /* "KEPTLARG": freed, kept
                                                 mapped for reuse      */
#define POISON_BYTE  0x6B                    /* fills every free slot */

/*
 * A SMALL SLAB (classes up to 1024 bytes) is one 4 KiB page from the page
 * allocator, laid out as:
 *
 *   +-------------+--------------------+---------+------+-- ... --+------+
 *   | struct slab | requested[capacity]| padding | slot | slot    | slot |
 *   |  (128 B)    |  (2 B per slot)    | to 16 B |      |         |      |
 *   +-------------+--------------------+---------+------+-- ... --+------+
 *
 * requested[i] is the size the caller asked for when slot i was handed
 * out (statistics, krealloc). Every slot starts 16-byte aligned.
 *
 * A MEDIUM SLAB (2048, 4096 and 8192 bytes; K838) is MEDIUM_SPAN bytes of
 * slots only - 8 pages at a 32 KiB boundary - and its header, with the
 * same requested[] after it, lives OUTSIDE it, in the heap's own table of
 * medium headers (kheap.c, MEDIUM SLABS): nothing a block's user can write
 * is ever read as a header.
 *
 * Fields marked FIXED are set once when the slab is made and covered by
 * `seal`; a header whose seal doesn't match was damaged.
 */
struct slab {
    uint64_t     magic;         /* FIXED: SLAB_MAGIC                       */
    uint64_t     seal;          /* hash of the FIXED fields + own address  */
    struct slab *next;          /* class list of slabs with free slots     */
    struct slab *prev;
    struct slab *all_next;      /* list of EVERY slab (consistency check)  */
    struct slab *all_prev;
    void        *free_list;     /* first free slot, or NULL when full      */
    uint32_t     class_index;   /* FIXED                                   */
    uint32_t     slot_size;     /* FIXED: class_sizes[class_index]         */
    uint32_t     capacity;      /* FIXED: number of slots                  */
    uint32_t     first_slot;    /* FIXED: offset of slot 0 in the page     */
    uint32_t     free_count;
    uint32_t     reserved;
    uint64_t     allocated[4];  /* 1 bit per slot (at most 256 slots)      */
    uint8_t     *slots;         /* FIXED: slot 0 (small: the header's page
                                   + first_slot; medium: the span)         */
};
#define SLAB_HEADER_SIZE 128
_Static_assert(sizeof(struct slab) <= SLAB_HEADER_SIZE, "slab header too big");

#define MEDIUM_SPAN_PAGES 8
#define MEDIUM_SPAN       (MEDIUM_SPAN_PAGES * 4096u)
#define MEDIUM_MAX_SLOTS  16    /* 32 KiB of 2048-byte slots */
/* One medium header in the table: the header and its requested[]. */
#define MEDIUM_ENTRY_SIZE (SLAB_HEADER_SIZE + MEDIUM_MAX_SLOTS * 2)

static inline uint16_t *slab_requested(struct slab *s)
{
    return (uint16_t *)((uint8_t *)s + SLAB_HEADER_SIZE);
}

/*
 * A LARGE block (over 8192 bytes) is whole pages from vmm_alloc(), behind
 * a guard page. This header sits at its start; the caller's memory begins
 * LARGE_HEADER_SIZE bytes later. The header is only a DIAGNOSTIC copy: the
 * authoritative record of every large block is the heap's own registry,
 * which the caller cannot reach by overrunning a buffer. A header that
 * disagrees with the registry means memory before the block was damaged.
 */
struct large_header {
    uint64_t magic;             /* LARGE_MAGIC                             */
    uint64_t pages;             /* as passed to vmm_alloc                  */
    uint64_t requested;         /* bytes the caller asked for              */
    uint64_t seal;              /* hash of the above + the block address   */
};
#define LARGE_HEADER_SIZE 64

#endif
