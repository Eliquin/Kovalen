/*
 * iommu_pt.h - VT-d "second-level" page tables: one device's view of memory.
 *
 * A device behind an IOMMU uses addresses that are not physical
 * addresses but "IO virtual addresses" (IOVAs), translated by page tables
 * very much like the CPU's own (paging.h): 512 eight-byte entries per 4 KiB
 * table, 9 bits of the address per level, 3, 4 or 5 levels. An entry has
 * a READ bit (bit 0) and a WRITE bit (bit 1) instead of the CPU's present
 * bit: an entry with neither is "not present", and a device access to it
 * is refused and reported as a fault. Bit 7 in a level-2 or level-3 entry
 * makes it a 2 MiB or 1 GiB page ("superpage").
 *
 * These tables are only memory: building and reading them needs no IOMMU,
 * so they are tested on their own (iommu_test.c). One more twist: some
 * IOMMUs read the tables straight from RAM, past the CPU's caches
 * ("not coherent", ECAP.C = 0 - common for the graphics unit on Intel
 * laptops). Then every entry written must be pushed out of the cache
 * (clflush) before the IOMMU may look at it; `coherent` says whether that
 * is needed.
 */
#ifndef DRIVERS_IOMMU_IOMMU_PT_H
#define DRIVERS_IOMMU_IOMMU_PT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "mm/memory.h"

#define IOMMU_PTE_READ      (1ull << 0)
#define IOMMU_PTE_WRITE     (1ull << 1)
#define IOMMU_PTE_SUPER     (1ull << 7)         /* level 2: 2 MiB, level 3: 1 GiB */
#define IOMMU_PTE_ADDRESS   0x000FFFFFFFFFF000ull

/* What a device may do with a mapping. */
#define IOMMU_ACCESS_READ   1u
#define IOMMU_ACCESS_WRITE  2u

struct iommu_pagetable {
    phys_addr_t root;           /* the top table; PHYS_NULL until init       */
    unsigned    levels;         /* 3, 4 or 5                                 */
    bool        coherent;       /* false: clflush every entry written        */
    size_t      table_pages;    /* how many table pages it uses (for stats)  */
    size_t      mapped_pages;   /* 4 KiB pages reachable (a superpage counts
                                 * as 512 or 262144)                         */
};

/* The address bits a page table with this many levels translates. */
static inline unsigned iommu_pt_address_bits(unsigned levels)
{
    return 12 + 9 * levels;
}

/* An empty table (every access refused). -ENOMEM, or -EINVAL for a level
 * count other than 3, 4 or 5. */
int  iommu_pt_init(struct iommu_pagetable *pt, unsigned levels, bool coherent);

/*
 * Map `pages` pages of size 2^page_shift (12, 21 or 30) at iova to phys,
 * with access IOMMU_ACCESS_*. All or nothing: on an error nothing new is
 * mapped (the tables it grew stay, empty). An address that is already
 * mapped is refused, even to the same place (G6): two owners of one leaf
 * would mean the first unmap takes it from the other while it still
 * uses it, and mapped_pages would count it once. -EEXIST for the same
 * place, -EBUSY for somewhere else (or a large page in the way); callers
 * that may overlap themselves (two firmware regions) map only what
 * iommu_pt_lookup says is not mapped yet. -EINVAL for misaligned or
 * out-of-range addresses, -ENOMEM.
 */
int  iommu_pt_map(struct iommu_pagetable *pt, uint64_t iova, phys_addr_t phys, size_t pages,
                  unsigned access, unsigned page_shift);

/* Remove 4 KiB mappings. -EINVAL (and nothing changed) if any page in the
 * range is not mapped by a 4 KiB entry. The caller must then flush the
 * IOMMU's translation cache (IOTLB) before reusing the memory. */
int  iommu_pt_unmap(struct iommu_pagetable *pt, uint64_t iova, size_t pages);

/* Walk the tables as the IOMMU would. True if iova is mapped; then the
 * physical address and IOMMU_ACCESS_* rights. */
bool iommu_pt_lookup(const struct iommu_pagetable *pt, uint64_t iova, phys_addr_t *phys,
                     unsigned *access);

/* Give every table page back. The IOMMU must no longer use the tables. */
void iommu_pt_destroy(struct iommu_pagetable *pt);

/* Push [address, address + length) out of the CPU caches to RAM, for an
 * IOMMU that does not snoop them. */
void iommu_flush_cache(const void *address, size_t length);

#endif
