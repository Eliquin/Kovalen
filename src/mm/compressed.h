/*
 * compressed.h - the compressed-memory pool (K851, docs/COMPRESSED_MEMORY.md).
 *
 * Cold program pages are stored here, LZ4-compressed, while their page-
 * table entries are "parked" (vmm.h, PARKED PAGES): the frame goes back
 * to the page allocator and a touch brings the page back from its handle.
 *
 * THE POOL
 * Pool pages are kernel pages from the page allocator. Each holds slots
 * of one size class and nothing else: what the pool knows about it (the
 * class, which slots are used, its place in its class's list of pages
 * with room) is in a descriptor in the kernel's own memory (K877), so
 * damage to a pool page can only spoil stored bytes, never the pool.
 * The classes are "n slots per page" for n = 2..63, so a stored page costs
 * at most half a pool page and the space lost to rounding is small. A
 * page that compresses to more than half a page is not stored (-E2BIG):
 * it would save nothing. An all-zero page is stored as a handle alone
 * (COMPRESSED_ZERO), with no pool space. A pool page goes back to the
 * page allocator as soon as its last slot is freed. The pool never grows
 * past a quarter of RAM (-ENOSPC).
 *
 * HANDLES
 * A handle is generation << 32 | descriptor index << 6 | slot: 51 bits at
 * most, so it fits a parked entry's bits 12-62 (PTE_PARK_HANDLE_MASK,
 * K1771). The generation (19 bits) is a descriptor's: bumped each time
 * its pool page empties and the descriptor goes back for reuse, so a
 * stale or damaged handle fails decode instead of naming another's slot.
 * It never wraps: a descriptor freed at the top generation is retired -
 * never reused, its index never handed out again (48 bytes of table per
 * 2^19 reuses; compressed_stats.retired) - so no handle can decode again
 * once its page's descriptor was freed. 0 is never a handle; COMPRESSED_ZERO
 * (index 0, slot 1: index 0 is never a descriptor) is the zero page. A
 * handle is checked against the descriptors alone: no frame is read for
 * one the pool doesn't own. The
 * owner of a handle (the parked entry that holds it) is the only one who
 * loads or frees it: loading needs no lock.
 *
 * THE PROMISE (owner, 28 December 2026)
 * A compressed page has no RAM but stays promised, so mm/user_memory.c
 * counts it as a page still to give. compressed_counted_pages() is added
 * to what may still be promised: the pool pages (they come back when the
 * pages do, so with them the promise stays exactly as before - strict
 * promises, compressed_set_strict or the boot option memory.strict), plus
 * by default half of the measured saving (pages stored minus pool pages):
 * that half is what lets more programs fit.
 *
 * Thread context or with spinlocks held; never sleeps. One compression at
 * a time per caller: compressed_store uses a scratch area it locks.
 */
#ifndef MM_COMPRESSED_H
#define MM_COMPRESSED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define COMPRESSED_ZERO       1ull          /* the all-zero page          */
#define COMPRESSED_HANDLE_MAX ((1ull << 51) - 1)
/* A handle's generation: bits 32-50 (HANDLES, above). */
#define COMPRESSED_GEN_SHIFT  32
#define COMPRESSED_GEN_MAX    ((1u << 19) - 1)

/* Store one 4 KiB page. 0 and *handle; -E2BIG (it doesn't compress to half
 * a page), -ENOSPC (the pool is at its cap), -ENOMEM (no pool page). */
int  compressed_store(const void *page, uint64_t *handle);
/* Fill `page` (4 KiB) from `handle`: 0, or -EIO if the stored data does
 * not decompress to exactly one page (the pool's memory was damaged; the
 * handle stays the caller's to free). */
int  compressed_load(uint64_t handle, void *page);
/* Give a handle's space back. */
void compressed_free(uint64_t handle);

struct compressed_stats {
    uint64_t pages;         /* pages stored (zero pages included)          */
    uint64_t zero_pages;    /* of them, all-zero (no pool space)           */
    uint64_t pool_pages;    /* pool pages holding them                     */
    uint64_t meta_pages;    /* the pool's descriptor pages (kept)          */
    uint64_t bytes;         /* compressed bytes stored                     */
    uint64_t counted;       /* compressed_counted_pages()                  */
    uint64_t stored_total;  /* stores since boot                           */
    uint64_t loaded_total;  /* loads since boot                            */
    uint64_t refused_total; /* pages that didn't compress (-E2BIG)         */
    uint64_t cap_pages;     /* the pool's cap                              */
    uint64_t retired;       /* descriptors retired at the top generation   */
    bool     strict;
};
void compressed_get_stats(struct compressed_stats *stats);

/* At boot, once RAM can be had (kernel.c): the pool's first table pages
 * made now, so the first compression - which comes when RAM is short -
 * needs none for its bookkeeping (K1175). */
void compressed_init(void);

/* What compression adds to what may be promised (THE PROMISE, above). */
uint64_t compressed_counted_pages(void);
/* Pool pages in use now (cheap: one load). */
uint64_t compressed_pool_pages(void);
bool compressed_strict(void);
void compressed_set_strict(bool strict);

/* Tests only (K1175): did compressed_init make the first table pages? */
bool compressed_boot_pages_made_for_tests(void);
/* Tests only: the pool's cap in pages (0: back to a quarter of RAM). */
void compressed_set_cap_for_tests(uint64_t pages);
/* Tests only: where a stored page's slot is, and its size in bytes (it
 * stays readable while another slot keeps its pool page). */
const uint8_t *compressed_slot_for_tests(uint64_t handle, size_t *bytes);
/* Tests only: damage the stored bytes of `handle` (not COMPRESSED_ZERO),
 * so that loading it fails. */
void compressed_damage_for_tests(uint64_t handle);
/* Tests only (K854): set a slot's stored length; the old one returned. */
uint16_t compressed_set_length_for_tests(uint64_t handle, uint16_t len);
/* Tests only (K877): stores open new pool pages, never ones others left
 * room in, while on; so a test's pages hold only its own slots. */
void compressed_fresh_pages_for_tests(bool on);
/* Tests only (K877): overwrite every used slot of the pool page holding
 * `handle` with `byte` (lengths and data). Only on a page of the test's
 * own (compressed_fresh_pages_for_tests). */
void compressed_scribble_pool_page_for_tests(uint64_t handle, uint8_t byte);
/* Tests only (K1771): raise the generation of `handle`'s descriptor to
 * `gen` (never lowered: that could make a stale handle valid again, so a
 * lower `gen` is a kernel bug and panics); returns the handle that now
 * names the same slot. Every handle with the old generation is stale. */
uint64_t compressed_set_generation_for_tests(uint64_t handle, uint32_t gen);
/* Tests only (K1771): while nonzero, a descriptor taken for a new pool
 * page gets at least this generation (so handles with high generation
 * bits go through the real compress and fault paths). 0: off. */
void compressed_generation_floor_for_tests(uint32_t gen);

#endif
