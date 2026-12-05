/*
 * iommu_pt.c - building and walking VT-d second-level page tables.
 * See iommu_pt.h.
 *
 * Levels are numbered as in the VT-d specification: level 1 tables hold
 * the 4 KiB pages, level 2 entries cover 2 MiB, level 3 entries 1 GiB, and
 * the top table is level `levels`. Table pages come from the page
 * allocator and are reached through the direct map.
 */
#include "drivers/iommu/iommu_pt.h"
#include "mm/pmm.h"
#include "lib/errno.h"
#include "lib/string.h"

#define ENTRIES 512

static inline unsigned index_at(uint64_t iova, unsigned level)
{
    return (unsigned)(iova >> (12 + 9 * (level - 1))) & (ENTRIES - 1);
}

void iommu_flush_cache(const void *address, size_t length)
{
    /* 64 bytes is the cache line size of every x86-64 CPU LearnOS runs
     * on; flushing with a smaller step than the real line would only cost
     * time. The fences order the flushes against the stores before them
     * and against the register write (the invalidation) that follows. */
    uintptr_t line = (uintptr_t)address & ~(uintptr_t)63;
    uintptr_t end = (uintptr_t)address + length;
    __asm__ volatile("mfence" ::: "memory");
    for (; line < end; line += 64)
        __asm__ volatile("clflush (%0)" :: "r"(line) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

static void write_entry(const struct iommu_pagetable *pt, volatile uint64_t *entry,
                        uint64_t value)
{
    *entry = value;
    if (!pt->coherent)
        iommu_flush_cache((const void *)entry, sizeof *entry);
}

static phys_addr_t new_table(struct iommu_pagetable *pt)
{
    phys_addr_t table = pmm_alloc_page_zeroed();
    if (table == PHYS_NULL)
        return PHYS_NULL;
    if (!pt->coherent)
        iommu_flush_cache(phys_to_virt(table), PAGE_SIZE);
    pt->table_pages++;
    return table;
}

int iommu_pt_init(struct iommu_pagetable *pt, unsigned levels, bool coherent)
{
    memset(pt, 0, sizeof *pt);
    if (levels < 3 || levels > 5)
        return -EINVAL;
    pt->levels = levels;
    pt->coherent = coherent;
    pt->root = new_table(pt);
    return pt->root == PHYS_NULL ? -ENOMEM : 0;
}

/*
 * The entry for iova in the table of level `target`. On the way down,
 * missing tables are created if `create` (else NULL is returned). NULL
 * too if a superpage covers the address higher up (*blocked set): a
 * smaller mapping can't be put inside it.
 */
static volatile uint64_t *find_entry(struct iommu_pagetable *pt, uint64_t iova,
                                     unsigned target, bool create, bool *blocked,
                                     bool *out_of_memory)
{
    *blocked = false;
    *out_of_memory = false;
    volatile uint64_t *table = phys_to_virt(pt->root);
    for (unsigned level = pt->levels; level > target; level--) {
        volatile uint64_t *entry = &table[index_at(iova, level)];
        uint64_t value = *entry;
        if (value & (IOMMU_PTE_READ | IOMMU_PTE_WRITE)) {
            if (value & IOMMU_PTE_SUPER) {
                *blocked = true;
                return NULL;
            }
        } else {
            if (!create)
                return NULL;
            phys_addr_t next = new_table(pt);
            if (next == PHYS_NULL) {
                *out_of_memory = true;
                return NULL;
            }
            /* A table entry allows everything: the leaf decides. */
            value = next | IOMMU_PTE_READ | IOMMU_PTE_WRITE;
            write_entry(pt, entry, value);
        }
        table = phys_to_virt(value & IOMMU_PTE_ADDRESS);
    }
    return &table[index_at(iova, target)];
}

static uint64_t leaf_value(phys_addr_t phys, unsigned access, unsigned level)
{
    uint64_t value = phys & IOMMU_PTE_ADDRESS;
    if (access & IOMMU_ACCESS_READ)
        value |= IOMMU_PTE_READ;
    if (access & IOMMU_ACCESS_WRITE)
        value |= IOMMU_PTE_WRITE;
    if (level > 1)
        value |= IOMMU_PTE_SUPER;
    return value;
}

int iommu_pt_map(struct iommu_pagetable *pt, uint64_t iova, phys_addr_t phys, size_t pages,
                 unsigned access, unsigned page_shift)
{
    if (pt->root == PHYS_NULL || pages == 0 || access == 0 ||
        (access & ~(IOMMU_ACCESS_READ | IOMMU_ACCESS_WRITE)) != 0)
        return -EINVAL;
    unsigned level;
    switch (page_shift) {
    case 12: level = 1; break;
    case 21: level = 2; break;
    case 30: level = 3; break;
    default: return -EINVAL;
    }
    if (level > pt->levels)
        return -EINVAL;
    uint64_t size = 1ull << page_shift;
    unsigned bits = iommu_pt_address_bits(pt->levels);
    if ((iova & (size - 1)) != 0 || (phys & (size - 1)) != 0)
        return -EINVAL;
    if (pages > (1ull << bits) / size)
        return -EINVAL;
    uint64_t length = (uint64_t)pages * size;
    if (iova + length < iova || iova + length > (1ull << bits) ||
        phys + length < phys || phys + length > (1ull << 52))
        return -EINVAL;

    /* Pass 1: grow every table needed and check that nothing in the way
     * maps somewhere else. Only this pass can fail. */
    for (size_t i = 0; i < pages; i++) {
        bool blocked, oom;
        volatile uint64_t *entry = find_entry(pt, iova + i * size, level, true, &blocked, &oom);
        if (oom)
            return -ENOMEM;
        if (entry == NULL || blocked)
            return -EBUSY;
        uint64_t value = *entry;
        if ((value & (IOMMU_PTE_READ | IOMMU_PTE_WRITE)) != 0 &&
            value != leaf_value(phys + i * size, access, level))
            return -EBUSY;
    }
    /* Pass 2: write the leaves. The tables exist now; nothing can fail. */
    size_t added = 0;
    for (size_t i = 0; i < pages; i++) {
        bool blocked, oom;
        volatile uint64_t *entry = find_entry(pt, iova + i * size, level, false, &blocked, &oom);
        if (entry == NULL)
            return -EBUSY;          /* impossible after pass 1 */
        if ((*entry & (IOMMU_PTE_READ | IOMMU_PTE_WRITE)) == 0)
            added++;
        write_entry(pt, entry, leaf_value(phys + i * size, access, level));
    }
    pt->mapped_pages += added * (size / PAGE_SIZE);
    return 0;
}

int iommu_pt_unmap(struct iommu_pagetable *pt, uint64_t iova, size_t pages)
{
    if (pt->root == PHYS_NULL || pages == 0 || (iova & (PAGE_SIZE - 1)) != 0)
        return -EINVAL;
    unsigned bits = iommu_pt_address_bits(pt->levels);
    if (pages > (1ull << bits) / PAGE_SIZE || iova + pages * PAGE_SIZE > (1ull << bits))
        return -EINVAL;
    /* Check first, so a bad call changes nothing. */
    for (size_t i = 0; i < pages; i++) {
        bool blocked, oom;
        volatile uint64_t *entry = find_entry(pt, iova + i * PAGE_SIZE, 1, false, &blocked, &oom);
        if (entry == NULL || (*entry & (IOMMU_PTE_READ | IOMMU_PTE_WRITE)) == 0)
            return -EINVAL;
    }
    for (size_t i = 0; i < pages; i++) {
        bool blocked, oom;
        volatile uint64_t *entry = find_entry(pt, iova + i * PAGE_SIZE, 1, false, &blocked, &oom);
        write_entry(pt, entry, 0);
    }
    pt->mapped_pages -= pages;
    return 0;
}

bool iommu_pt_lookup(const struct iommu_pagetable *pt, uint64_t iova, phys_addr_t *phys,
                     unsigned *access)
{
    if (pt->root == PHYS_NULL || iova >= (1ull << iommu_pt_address_bits(pt->levels)))
        return false;
    const volatile uint64_t *table = phys_to_virt(pt->root);
    for (unsigned level = pt->levels; level >= 1; level--) {
        uint64_t value = table[index_at(iova, level)];
        if ((value & (IOMMU_PTE_READ | IOMMU_PTE_WRITE)) == 0)
            return false;
        if (level == 1 || (value & IOMMU_PTE_SUPER)) {
            uint64_t size = 1ull << (12 + 9 * (level - 1));
            *phys = (value & IOMMU_PTE_ADDRESS & ~(size - 1)) | (iova & (size - 1));
            *access = ((value & IOMMU_PTE_READ) ? IOMMU_ACCESS_READ : 0) |
                      ((value & IOMMU_PTE_WRITE) ? IOMMU_ACCESS_WRITE : 0);
            return true;
        }
        table = phys_to_virt(value & IOMMU_PTE_ADDRESS);
    }
    return false;
}

static void free_tables(phys_addr_t table, unsigned level)
{
    if (level > 1) {
        const uint64_t *entries = phys_to_virt(table);
        for (unsigned i = 0; i < ENTRIES; i++) {
            uint64_t value = entries[i];
            if ((value & (IOMMU_PTE_READ | IOMMU_PTE_WRITE)) && !(value & IOMMU_PTE_SUPER))
                free_tables(value & IOMMU_PTE_ADDRESS, level - 1);
        }
    }
    pmm_free_page(table);
}

void iommu_pt_destroy(struct iommu_pagetable *pt)
{
    if (pt->root != PHYS_NULL)
        free_tables(pt->root, pt->levels);
    memset(pt, 0, sizeof *pt);
}
