/*
 * memory.h - basic memory definitions used everywhere.
 *
 * PHYSICAL vs VIRTUAL ADDRESSES
 * - A PHYSICAL address is the real location of a byte in the RAM chips
 *   (0 = the first byte of RAM).
 * - A VIRTUAL address is what the code actually uses. The CPU translates it
 *   to a physical address using "page tables" (Stage 2 is all about them).
 *
 * Code can't use a physical address directly - every memory access goes
 * through the translation. So how do we read physical page 0x5000?
 * Limine gives us the "HHDM" (Higher Half Direct Map): ALL of physical RAM
 * is also visible at virtual address  hhdm_offset + physical_address.
 *
 *     physical 0x5000  ->  virtual 0xffff800000005000   (if the offset is
 *                                                         0xffff800000000000)
 *
 * phys_to_virt() does that conversion.
 */
#ifndef MM_MEMORY_H
#define MM_MEMORY_H

#include <stdint.h>
#include <stddef.h>

/* The CPU manages memory in 4 KiB blocks called "pages". */
#define PAGE_SHIFT 12
#define PAGE_SIZE  (1ul << PAGE_SHIFT)      /* 4096 bytes */

/* A physical address. A separate name makes code clearer: it reminds you
 * that this number can NOT be used as a pointer directly. */
typedef uint64_t phys_addr_t;

/* "No address". Physical page 0 is never handed out, so 0 can mean
 * "nothing" / "allocation failed", just like a NULL pointer. */
#define PHYS_NULL ((phys_addr_t)0)

/* Round down / up to a multiple of `align` (which must be a power of 2).
 * Example: ALIGN_UP(5000, 4096) = 8192,  ALIGN_DOWN(5000, 4096) = 4096. */
#define ALIGN_DOWN(value, align) ((value) & ~((uint64_t)(align) - 1))
#define ALIGN_UP(value, align)   ALIGN_DOWN((value) + (uint64_t)(align) - 1, (align))
#define IS_ALIGNED(value, align) (((value) & ((uint64_t)(align) - 1)) == 0)

/* Set once at boot by kmain(). */
extern uint64_t hhdm_offset;

/* Physical address -> a pointer we can use to read/write that RAM. */
static inline void *phys_to_virt(phys_addr_t phys)
{
    return (void *)(phys + hhdm_offset);
}

/* The reverse, for an address IN THE DIRECT MAP only (phys_to_virt's
 * results, or pages from the page allocator seen through it). Any other
 * kernel address (the kernel image, vmm_alloc memory) has no such simple
 * relation: use vmm_query() for those. */
static inline phys_addr_t virt_to_phys(const void *virt)
{
    return (phys_addr_t)((uintptr_t)virt - hhdm_offset);
}

#endif
