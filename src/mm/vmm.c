/*
 * vmm.c - Virtual Memory Manager.
 *
 * WHY OUR OWN PAGE TABLES?
 * Limine left us running on ITS page tables, which live in memory we want
 * to reclaim, and which give every part of the kernel the same generous
 * permissions. Here we build our own, with exactly the access each area
 * needs, then switch the CPU over to them (by writing CR3).
 * (arch/x86_64/paging.h explains how page tables work.)
 *
 * THE KERNEL'S ADDRESS SPACE (upper half)
 *
 *   0xffff800000000000  HHDM: all of physical RAM, mapped 1:1 (offset from
 *                       Limine). Read/write, never executable. Uses 2 MiB
 *                       "huge" pages where possible: faster, fewer tables.
 *   0xffffc00000000000  KVA ("kernel virtual area", 1 GiB): vmm_alloc()
 *                       hands out memory here, each block behind a guard
 *                       page. Thread stacks will come from here (Stage 3).
 *   0xffffffff80000000  the kernel image, each part with its own rights:
 *                          .text    read + execute
 *                          .rodata  read only
 *                          .data    read + write
 *                       ("W^X": never writable AND executable)
 *
 * The lower half (0x0000...) stays empty: it's for user programs (Stage 4).
 *
 * SAFETY FEATURES TURNED ON HERE
 *  - NX ("no execute"): data can't be run as code.
 *  - CR0.WP: read-only pages are read-only for the kernel too. Without it
 *    the CPU lets the kernel write anywhere, ignoring the read-only bit!
 *  - Guard pages around every vmm_alloc() block.
 *
 * CACHING: THE PAT
 * Each mapping also chooses HOW the CPU caches that memory, via the "Page
 * Attribute Table" (PAT): 8 caching modes, selected by bits in the entry.
 * We set up the PAT so that:
 *   index 0 (no bits)    = write-back:   normal RAM, fully cached (fastest)
 *   index 1 (PWT)        = write-combining: the framebuffer. Writes are
 *                          collected and sent in bursts. Typically makes
 *                          drawing on screen MANY times faster than uncached.
 *   index 3 (PWT + PCD)  = uncached: device registers (every access must
 *                          really reach the device, in order).
 */
#include <stdint.h>
#include <stdbool.h>
#include "mm/vmm.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "arch/x86_64/paging.h"
#include "arch/x86_64/cpu.h"
#include "boot/boot_info.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "sync/spinlock.h"

/* ---------------------------------------------------------- the layout -- */

#define KVA_BASE   0xffffc00000000000ull
#define KVA_SIZE   (1ull << 30)                     /* 1 GiB               */
#define KVA_PAGES  (KVA_SIZE / PAGE_SIZE)           /* 262144 pages        */
#define UPPER_HALF 0xffff800000000000ull

/* From linker.ld: where each part of the kernel image starts and ends. */
extern const char __kernel_start[], __kernel_end[];
extern const char __kernel_requests_start[], __kernel_requests_end[];
extern const char __kernel_text_start[], __kernel_text_end[];
extern const char __kernel_rodata_start[], __kernel_rodata_end[];
extern const char __kernel_data_start[], __kernel_data_end[];

/* Our PAT: index 0 WB, 1 WC, 2 UC-, 3 UC, 4 WB, 5 WT, 6 UC-, 7 UC. */
#define PAT_VALUE 0x0007040600070106ull

static struct address_space kernel_space = {
    .pml4 = PHYS_NULL,
    .lock = SPINLOCK_INIT("kernel page tables"),
};

/* Once true, no new top-level (PML4) entries may appear in the kernel half.
 * Stage 4 copies the kernel half's PML4 entries into every process's page
 * tables; if a new one appeared later, processes wouldn't see it. */
static bool kernel_pml4_fixed;

static bool nx_supported;

struct address_space *vmm_kernel_space(void)
{
    return &kernel_space;
}

/* ------------------------------------------------------ entry encoding -- */

static uint64_t flags_to_pte(uintptr_t va, unsigned flags)
{
    uint64_t pte = PTE_PRESENT;
    if (flags & VMM_WRITE)
        pte |= PTE_WRITABLE;
    if (flags & VMM_USER)
        pte |= PTE_USER;
    if (flags & VMM_SHARED)
        pte |= PTE_SHARED;
    if (!(flags & VMM_EXEC) && nx_supported)
        pte |= PTE_NX;
    if (flags & VMM_UNCACHED)
        pte |= PTE_PWT | PTE_PCD;           /* PAT index 3: uncached       */
    else if (flags & VMM_WRITE_COMBINE)
        pte |= PTE_PWT;                     /* PAT index 1: write-combining */
    /* Kernel mappings are the same in every address space, so they can
     * stay in the TLB when switching processes. */
    if (va >= UPPER_HALF)
        pte |= PTE_GLOBAL;
    return pte;
}

static unsigned pte_to_flags(uint64_t pte)
{
    unsigned flags = 0;
    if (pte & PTE_WRITABLE)
        flags |= VMM_WRITE;
    if (pte & PTE_USER)
        flags |= VMM_USER;
    if (pte & PTE_SHARED)
        flags |= VMM_SHARED;
    if (!(pte & PTE_NX))
        flags |= VMM_EXEC;
    if ((pte & (PTE_PWT | PTE_PCD)) == (PTE_PWT | PTE_PCD))
        flags |= VMM_UNCACHED;
    else if (pte & PTE_PWT)
        flags |= VMM_WRITE_COMBINE;
    return flags;
}

static inline uint64_t *table_at(uint64_t entry)
{
    return phys_to_virt(entry & PTE_ADDRESS_MASK);
}

/* Check the arguments every mapping function needs. */
static bool valid_mapping_request(uintptr_t va, unsigned flags)
{
    if (!IS_ALIGNED(va, PAGE_SIZE) || !is_canonical(va))
        return false;
    /* User pages only in the lower half, kernel pages only in the upper. */
    bool user = (flags & VMM_USER) != 0;
    return user == (va < UPPER_HALF);
}

/* ------------------------------------------------------------- walking -- */

/*
 * Find (and if `create`, build) the path of tables down to the level-1
 * entry for `va`. Returns 0 and sets *entry_out, or a negative error.
 * Called with the address space lock held.
 */
static int walk_to_pte(struct address_space *space, uintptr_t va, bool create,
                       bool user, uint64_t **entry_out)
{
    uint64_t *table = phys_to_virt(space->pml4);
    unsigned indexes[3] = { pml4_index(va), pdpt_index(va), pd_index(va) };

    for (int level = 0; level < 3; level++) {
        uint64_t *entry = &table[indexes[level]];

        if (!(*entry & PTE_PRESENT)) {
            if (!create)
                return -ENOENT;
            if (level == 0 && va >= UPPER_HALF && kernel_pml4_fixed)
                panic("vmm: new kernel PML4 entry for %p after boot", (void *)va);

            phys_addr_t new_table = pmm_alloc_page_zeroed();
            if (new_table == PHYS_NULL)
                return -ENOMEM;
            /*
             * Intermediate entries are permissive (present + writable,
             * + user for user mappings): the real rights are decided by
             * the final entry. The CPU combines all levels, so a missing
             * permission here would block every page below it.
             */
            *entry = new_table | PTE_PRESENT | PTE_WRITABLE | (user ? PTE_USER : 0);
        } else if (*entry & PTE_HUGE) {
            /* A 2 MiB page already covers this address: there is no
             * level-1 table to walk into. */
            return -EEXIST;
        } else if (user && !(*entry & PTE_USER)) {
            *entry |= PTE_USER;
        }
        table = table_at(*entry);
    }

    *entry_out = &table[pt_index(va)];
    return 0;
}

/* Is a page table completely empty? */
static bool table_is_empty(const uint64_t *table)
{
    for (int i = 0; i < PAGE_TABLE_ENTRIES; i++) {
        if (table[i] & PTE_PRESENT)
            return false;
    }
    return true;
}

/*
 * After an unmap in the LOWER half, give back page tables that became
 * empty, so a process that maps and unmaps a lot doesn't leak memory.
 * Kernel-half tables are kept forever (they're shared and few).
 */
static void free_empty_tables(struct address_space *space, uintptr_t va)
{
    if (va >= UPPER_HALF)
        return;

    uint64_t *pml4 = phys_to_virt(space->pml4);
    uint64_t *pml4e = &pml4[pml4_index(va)];
    uint64_t *pdpt = table_at(*pml4e);
    uint64_t *pdpte = &pdpt[pdpt_index(va)];
    uint64_t *pd = table_at(*pdpte);
    uint64_t *pde = &pd[pd_index(va)];
    uint64_t *pt = table_at(*pde);

    if (!table_is_empty(pt))
        return;
    pmm_free_page(*pde & PTE_ADDRESS_MASK);
    *pde = 0;

    if (!table_is_empty(pd))
        return;
    pmm_free_page(*pdpte & PTE_ADDRESS_MASK);
    *pdpte = 0;

    if (!table_is_empty(pdpt))
        return;
    pmm_free_page(*pml4e & PTE_ADDRESS_MASK);
    *pml4e = 0;
}

/* ------------------------------------------------------------ mapping -- */

int vmm_map_page(struct address_space *space, uintptr_t va, phys_addr_t pa,
                 unsigned flags)
{
    if (!valid_mapping_request(va, flags) || !IS_ALIGNED(pa, PAGE_SIZE) ||
        (pa & ~PTE_ADDRESS_MASK) != 0)
        return -EINVAL;

    uint64_t lock_flags = spin_lock_irqsave(&space->lock);

    uint64_t *pte;
    int err = walk_to_pte(space, va, true, (flags & VMM_USER) != 0, &pte);
    if (err == 0 && (*pte & PTE_PRESENT))
        err = -EEXIST;
    if (err == 0)
        *pte = pa | flags_to_pte(va, flags);
    /* No TLB flush needed: the CPU never caches "not present" entries. */

    spin_unlock_irqrestore(&space->lock, lock_flags);
    return err;
}

int vmm_unmap_page(struct address_space *space, uintptr_t va, phys_addr_t *pa_out)
{
    if (!IS_ALIGNED(va, PAGE_SIZE) || !is_canonical(va))
        return -EINVAL;

    uint64_t lock_flags = spin_lock_irqsave(&space->lock);

    uint64_t *pte;
    int err = walk_to_pte(space, va, false, false, &pte);
    if (err == -EEXIST)
        err = -EINVAL;              /* part of a 2 MiB page: not unmappable */
    if (err == 0 && !(*pte & PTE_PRESENT))
        err = -ENOENT;
    if (err == 0) {
        if (pa_out)
            *pa_out = *pte & PTE_ADDRESS_MASK;
        *pte = 0;
        /* The CPU may still have the old translation cached: drop it.
         * (With several CPUs we'd have to tell the others too - a "TLB
         * shootdown". We have one CPU.) */
        invlpg(va);
        free_empty_tables(space, va);
    }

    spin_unlock_irqrestore(&space->lock, lock_flags);
    return err;
}

bool vmm_query(struct address_space *space, uintptr_t va,
               phys_addr_t *pa_out, unsigned *flags_out)
{
    if (!is_canonical(va))
        return false;

    uint64_t lock_flags = spin_lock_irqsave(&space->lock);
    bool found = false;
    uint64_t entry = 0;
    uint64_t page_size = PAGE_SIZE;

    uint64_t *table = phys_to_virt(space->pml4);
    unsigned indexes[4] = { pml4_index(va), pdpt_index(va), pd_index(va), pt_index(va) };
    for (int level = 0; level < 4; level++) {
        entry = table[indexes[level]];
        if (!(entry & PTE_PRESENT))
            break;
        if (level == 3 || (level == 2 && (entry & PTE_HUGE))) {
            found = true;
            page_size = level == 3 ? PAGE_SIZE : HUGE_PAGE_SIZE;
            break;
        }
        table = table_at(entry);
    }

    spin_unlock_irqrestore(&space->lock, lock_flags);

    if (found) {
        /* In a 2 MiB page entry, the address field also contains the PAT
         * bit (bit 12) for huge pages; we never set it, so masking to the
         * 2 MiB boundary is correct. */
        phys_addr_t base = (entry & PTE_ADDRESS_MASK) & ~(page_size - 1);
        if (pa_out)
            *pa_out = base + (va & (page_size - 1));
        if (flags_out)
            *flags_out = pte_to_flags(entry);
    }
    return found;
}

/* -------------------------------------------- process address spaces -- */

/* The address space loaded in CR3 right now. */
static struct address_space *active_space = &kernel_space;

struct address_space *vmm_space_create(void)
{
    KASSERT(kernel_pml4_fixed);
    struct address_space *space = kzalloc(sizeof *space);
    if (space == NULL)
        return NULL;
    space->pml4 = pmm_alloc_page_zeroed();
    if (space->pml4 == PHYS_NULL) {
        kfree(space);
        return NULL;
    }
    space->lock = (struct spinlock)SPINLOCK_INIT("process page tables");

    /*
     * Share the kernel: copy the upper half of the top-level table (entries
     * 256-511). Both tables then point to the SAME lower-level tables, so
     * every later change inside the kernel half is seen everywhere. That
     * only works because no NEW top-level kernel entry can appear after
     * boot (kernel_pml4_fixed).
     */
    const uint64_t *kernel_pml4 = phys_to_virt(kernel_space.pml4);
    uint64_t *pml4 = phys_to_virt(space->pml4);
    for (int i = PAGE_TABLE_ENTRIES / 2; i < PAGE_TABLE_ENTRIES; i++)
        pml4[i] = kernel_pml4[i];
    return space;
}

/* Free a level-1 table and every page it maps (unless shared). */
static void free_page_table(uint64_t *pt)
{
    for (int i = 0; i < PAGE_TABLE_ENTRIES; i++) {
        uint64_t entry = pt[i];
        if ((entry & PTE_PRESENT) && !(entry & PTE_SHARED))
            pmm_free_page(entry & PTE_ADDRESS_MASK);
    }
}

void vmm_space_destroy(struct address_space *space)
{
    KASSERT(space != &kernel_space);
    if (space == active_space)
        panic("vmm: destroying the active address space");

    /* Walk the lower half (entries 0-255) and free everything. User
     * mappings never use 2 MiB pages, so every PD entry is a table. */
    uint64_t *pml4 = phys_to_virt(space->pml4);
    for (int i = 0; i < PAGE_TABLE_ENTRIES / 2; i++) {
        if (!(pml4[i] & PTE_PRESENT))
            continue;
        uint64_t *pdpt = table_at(pml4[i]);
        for (int j = 0; j < PAGE_TABLE_ENTRIES; j++) {
            if (!(pdpt[j] & PTE_PRESENT))
                continue;
            uint64_t *pd = table_at(pdpt[j]);
            for (int k = 0; k < PAGE_TABLE_ENTRIES; k++) {
                if (!(pd[k] & PTE_PRESENT))
                    continue;
                KASSERT(!(pd[k] & PTE_HUGE));
                free_page_table(table_at(pd[k]));
                pmm_free_page(pd[k] & PTE_ADDRESS_MASK);
            }
            pmm_free_page(pdpt[j] & PTE_ADDRESS_MASK);
        }
        pmm_free_page(pml4[i] & PTE_ADDRESS_MASK);
    }
    pmm_free_page(space->pml4);
    space->pml4 = PHYS_NULL;
    kfree(space);
}

void vmm_activate(struct address_space *space)
{
    if (space == NULL)
        space = &kernel_space;
    uint64_t flags = irq_save();
    if (space != active_space) {
        /* Loading CR3 also empties the TLB of every non-global entry -
         * exactly the user-half translations of the previous process. */
        write_cr3(space->pml4);
        active_space = space;
    }
    irq_restore(flags);
}

struct address_space *vmm_active_space(void)
{
    return active_space;
}

/* ------------------------------------------------- building the tables -- */

/* Map one 2 MiB page at the PD level (boot only, lock not needed yet). */
static int map_huge_page(uintptr_t va, phys_addr_t pa, unsigned flags)
{
    uint64_t *table = phys_to_virt(kernel_space.pml4);
    unsigned indexes[2] = { pml4_index(va), pdpt_index(va) };
    for (int level = 0; level < 2; level++) {
        uint64_t *entry = &table[indexes[level]];
        if (!(*entry & PTE_PRESENT)) {
            phys_addr_t new_table = pmm_alloc_page_zeroed();
            if (new_table == PHYS_NULL)
                return -ENOMEM;
            *entry = new_table | PTE_PRESENT | PTE_WRITABLE;
        }
        table = table_at(*entry);
    }
    uint64_t *pde = &table[pd_index(va)];
    if (*pde & PTE_PRESENT)
        return -EEXIST;
    *pde = pa | flags_to_pte(va, flags) | PTE_HUGE;
    return 0;
}

/*
 * Map physical [start, end) into the direct map. Uses 2 MiB pages wherever
 * a whole aligned 2 MiB block fits, 4 KiB pages at the edges. Pages that
 * are already mapped (memory map entries can share a page or a 2 MiB
 * block) are skipped: the direct map is the same everywhere, so an
 * existing mapping is already the right one.
 */
static void map_direct_range(phys_addr_t start, phys_addr_t end, unsigned flags)
{
    phys_addr_t pa = ALIGN_DOWN(start, PAGE_SIZE);
    end = ALIGN_UP(end, PAGE_SIZE);

    while (pa < end) {
        uintptr_t va = pa + hhdm_offset;
        int err;
        uint64_t step;

        if (IS_ALIGNED(pa, HUGE_PAGE_SIZE) && end - pa >= HUGE_PAGE_SIZE &&
            IS_ALIGNED(va, HUGE_PAGE_SIZE)) {
            err = map_huge_page(va, pa, flags);
            step = HUGE_PAGE_SIZE;
            if (err == -EEXIST) {
                /* Part of this block was already mapped with small pages:
                 * fill in the rest page by page instead. */
                err = 0;
                for (uint64_t off = 0; off < HUGE_PAGE_SIZE && err == 0; off += PAGE_SIZE) {
                    err = vmm_map_page(&kernel_space, va + off, pa + off, flags);
                    if (err == -EEXIST)
                        err = 0;
                }
            }
        } else {
            err = vmm_map_page(&kernel_space, va, pa, flags);
            step = PAGE_SIZE;
            if (err == -EEXIST) {
                /* Already covered by a small page or a 2 MiB page. */
                err = 0;
            }
        }
        if (err < 0)
            panic("vmm: could not build the direct map at 0x%lx: %s", pa, error_name(err));
        pa += step;
    }
}

/* Map a part of the kernel image with the given rights. */
static void map_kernel_section(const char *start, const char *end, unsigned flags)
{
    const struct boot_info *boot = boot_info();
    for (uintptr_t va = (uintptr_t)start; va < (uintptr_t)end; va += PAGE_SIZE) {
        phys_addr_t pa = boot->kernel_physical_base + (va - boot->kernel_virtual_base);
        int err = vmm_map_page(&kernel_space, va, pa, flags);
        if (err < 0)
            panic("vmm: could not map the kernel at %p: %s", (void *)va, error_name(err));
    }
}

/* ----------------------------------------- the kernel virtual area -- */
/*
 * Which KVA pages are in use: two bitmaps, one bit per page.
 *   kva_used:  page is taken (by an allocation or its guard page)
 *   kva_start: page is the GUARD page at the start of an allocation
 * The guard page bit lets vmm_free() check that it was given the real start
 * of an allocation, and lets crash reports recognise guard page hits.
 */
static uint64_t *kva_used;
static uint64_t *kva_start;
static uint64_t  kva_used_pages;
static uint64_t  kva_allocations;
static uint64_t  kva_hint;          /* where the next search begins */
static struct spinlock kva_lock = SPINLOCK_INIT("kva");

static inline bool bit_get(const uint64_t *bits, uint64_t i) { return (bits[i / 64] >> (i % 64)) & 1; }
static inline void bit_set(uint64_t *bits, uint64_t i)       { bits[i / 64] |= 1ull << (i % 64); }
static inline void bit_clear(uint64_t *bits, uint64_t i)     { bits[i / 64] &= ~(1ull << (i % 64)); }

static void kva_init(void)
{
    uint64_t bitmap_bytes = KVA_PAGES / 8;                    /* 32 KiB    */
    size_t bitmap_pages = bitmap_bytes / PAGE_SIZE;
    phys_addr_t used = pmm_alloc_pages(bitmap_pages);
    phys_addr_t start = pmm_alloc_pages(bitmap_pages);
    if (used == PHYS_NULL || start == PHYS_NULL)
        panic("vmm: no memory for the kernel virtual area bitmaps");
    kva_used = phys_to_virt(used);
    kva_start = phys_to_virt(start);
    memset(kva_used, 0, bitmap_bytes);
    memset(kva_start, 0, bitmap_bytes);
}

/* Find and reserve `count` consecutive free KVA pages. Returns the first
 * page index, or -1. Caller holds kva_lock. */
static int64_t kva_reserve(uint64_t count)
{
    if (count == 0 || count > KVA_PAGES)
        return -1;

    /* Two passes: from the hint to the end, then from 0 to the hint. */
    for (int pass = 0; pass < 2; pass++) {
        uint64_t from = pass == 0 ? kva_hint : 0;
        uint64_t to = pass == 0 ? KVA_PAGES : kva_hint + count;
        if (to > KVA_PAGES)
            to = KVA_PAGES;

        uint64_t run = 0;
        for (uint64_t i = from; i < to; i++) {
            /* Skip 64 used pages at once. */
            if (i % 64 == 0 && kva_used[i / 64] == ~0ull && i + 64 <= to) {
                run = 0;
                i += 63;
                continue;
            }
            if (bit_get(kva_used, i)) {
                run = 0;
                continue;
            }
            if (++run == count) {
                uint64_t first = i + 1 - count;
                for (uint64_t j = first; j <= i; j++)
                    bit_set(kva_used, j);
                kva_used_pages += count;
                kva_hint = i + 1 < KVA_PAGES ? i + 1 : 0;
                return (int64_t)first;
            }
        }
    }
    return -1;
}

/* Give back KVA pages [first, first+count). Caller holds kva_lock. */
static void kva_release(uint64_t first, uint64_t count)
{
    for (uint64_t i = first; i < first + count; i++)
        bit_clear(kva_used, i);
    kva_used_pages -= count;
    if (first < kva_hint)
        kva_hint = first;
}

/* Unmap and free the pages of an allocation (or a partly-built one). */
static void unmap_and_free(uintptr_t va, size_t pages)
{
    for (size_t i = 0; i < pages; i++) {
        phys_addr_t pa;
        if (vmm_unmap_page(&kernel_space, va + i * PAGE_SIZE, &pa) == 0)
            pmm_free_page(pa);
    }
}

void *vmm_alloc(size_t pages, unsigned flags)
{
    if (pages == 0 || pages >= KVA_PAGES || (flags & VMM_USER))
        return NULL;

    /* 1. Reserve virtual space: the guard page + the pages. */
    uint64_t lock_flags = spin_lock_irqsave(&kva_lock);
    int64_t first = kva_reserve(pages + 1);
    if (first >= 0) {
        bit_set(kva_start, (uint64_t)first);
        kva_allocations++;
    }
    spin_unlock_irqrestore(&kva_lock, lock_flags);
    if (first < 0)
        return NULL;

    /* The guard page (index `first`) stays unmapped on purpose. */
    uintptr_t va = KVA_BASE + ((uint64_t)first + 1) * PAGE_SIZE;

    /* 2. Back each page with a fresh, zeroed physical page. If anything
     *    fails halfway, undo everything: never leave half an allocation. */
    for (size_t i = 0; i < pages; i++) {
        phys_addr_t pa = pmm_alloc_page_zeroed();
        int err = pa == PHYS_NULL ? -ENOMEM
                                  : vmm_map_page(&kernel_space, va + i * PAGE_SIZE, pa, flags);
        if (err < 0) {
            if (pa != PHYS_NULL)
                pmm_free_page(pa);
            unmap_and_free(va, i);
            lock_flags = spin_lock_irqsave(&kva_lock);
            bit_clear(kva_start, (uint64_t)first);
            kva_release((uint64_t)first, pages + 1);
            kva_allocations--;
            spin_unlock_irqrestore(&kva_lock, lock_flags);
            return NULL;
        }
    }
    return (void *)va;
}

void vmm_free(void *address, size_t pages)
{
    uintptr_t va = (uintptr_t)address;

    /* Validate EVERYTHING before changing anything. */
    if (va < KVA_BASE + PAGE_SIZE || va >= KVA_BASE + KVA_SIZE ||
        !IS_ALIGNED(va, PAGE_SIZE) || pages == 0 ||
        pages > (KVA_BASE + KVA_SIZE - va) / PAGE_SIZE)
        panic("vmm_free: invalid address %p / size %zu", address, pages);

    uint64_t guard = (va - KVA_BASE) / PAGE_SIZE - 1;
    uint64_t lock_flags = spin_lock_irqsave(&kva_lock);

    /* The page before must be this allocation's guard page... */
    bool ok = bit_get(kva_start, guard);
    /* ...all pages must be in use and not the start of another block... */
    for (uint64_t i = guard + 1; ok && i <= guard + pages; i++)
        ok = bit_get(kva_used, i) && !bit_get(kva_start, i);
    /* ...and the size must be exact: the next page is free, the next
     * allocation's guard, or the end of the area. */
    uint64_t after = guard + pages + 1;
    if (ok && after < KVA_PAGES)
        ok = !bit_get(kva_used, after) || bit_get(kva_start, after);

    if (!ok) {
        spin_unlock_irqrestore(&kva_lock, lock_flags);
        panic("vmm_free: %p (%zu pages) is not a vmm_alloc() block "
              "(double free or wrong size?)", address, pages);
    }
    /* Claim the block (so a second free of it fails the check above). */
    bit_clear(kva_start, guard);
    kva_allocations--;
    spin_unlock_irqrestore(&kva_lock, lock_flags);

    unmap_and_free(va, pages);

    lock_flags = spin_lock_irqsave(&kva_lock);
    kva_release(guard, pages + 1);
    spin_unlock_irqrestore(&kva_lock, lock_flags);
}

/*
 * Device memory ("memory-mapped I/O"): a device's registers appear at a
 * PHYSICAL address, like RAM, but they are not RAM. To use them we map
 * that physical range at a fresh kernel address - normally uncached, so
 * every read and write really reaches the device, in order.
 * The physical pages are not ours: unmapping never frees them.
 */
void *vmm_map_physical(phys_addr_t pa, size_t size, unsigned flags)
{
    if (size == 0 || (flags & (VMM_USER | VMM_EXEC)) || pa + size < pa)
        return NULL;
    phys_addr_t first = ALIGN_DOWN(pa, PAGE_SIZE);
    size_t pages = (ALIGN_UP(pa + size, PAGE_SIZE) - first) / PAGE_SIZE;
    if (pages >= KVA_PAGES)
        return NULL;

    uint64_t lock_flags = spin_lock_irqsave(&kva_lock);
    int64_t slot = kva_reserve(pages + 1);
    if (slot >= 0) {
        bit_set(kva_start, (uint64_t)slot);
        kva_allocations++;
    }
    spin_unlock_irqrestore(&kva_lock, lock_flags);
    if (slot < 0)
        return NULL;

    uintptr_t va = KVA_BASE + ((uint64_t)slot + 1) * PAGE_SIZE;
    for (size_t i = 0; i < pages; i++) {
        if (vmm_map_page(&kernel_space, va + i * PAGE_SIZE, first + i * PAGE_SIZE,
                         flags | VMM_SHARED) < 0) {
            for (size_t j = 0; j < i; j++)
                vmm_unmap_page(&kernel_space, va + j * PAGE_SIZE, NULL);
            lock_flags = spin_lock_irqsave(&kva_lock);
            bit_clear(kva_start, (uint64_t)slot);
            kva_release((uint64_t)slot, pages + 1);
            kva_allocations--;
            spin_unlock_irqrestore(&kva_lock, lock_flags);
            return NULL;
        }
    }
    return (void *)(va + (pa - first));
}

void vmm_unmap_physical(void *address, size_t size)
{
    uintptr_t start = ALIGN_DOWN((uintptr_t)address, PAGE_SIZE);
    size_t pages = (ALIGN_UP((uintptr_t)address + size, PAGE_SIZE) - start) / PAGE_SIZE;
    if (start < KVA_BASE + PAGE_SIZE || start >= KVA_BASE + KVA_SIZE || size == 0)
        panic("vmm_unmap_physical: invalid address %p", address);
    uint64_t guard = (start - KVA_BASE) / PAGE_SIZE - 1;
    uint64_t lock_flags = spin_lock_irqsave(&kva_lock);
    bool ok = bit_get(kva_start, guard);
    bit_clear(kva_start, guard);
    if (ok)
        kva_allocations--;
    spin_unlock_irqrestore(&kva_lock, lock_flags);
    if (!ok)
        panic("vmm_unmap_physical: %p is not a mapping", address);
    for (size_t i = 0; i < pages; i++)
        vmm_unmap_page(&kernel_space, start + i * PAGE_SIZE, NULL);
    lock_flags = spin_lock_irqsave(&kva_lock);
    kva_release(guard, pages + 1);
    spin_unlock_irqrestore(&kva_lock, lock_flags);
}

bool vmm_is_guard_page(uintptr_t va)
{
    /* No lock: this is called from crash reports, and only reads. */
    if (kva_start == NULL || va < KVA_BASE || va >= KVA_BASE + KVA_SIZE)
        return false;
    return bit_get(kva_start, (va - KVA_BASE) / PAGE_SIZE);
}

bool vmm_in_kernel_area(uintptr_t va)
{
    return va >= KVA_BASE && va < KVA_BASE + KVA_SIZE;
}

void vmm_get_stats(struct vmm_stats *stats)
{
    /* During a panic, read without the lock: the crash may have happened
     * while it was held, and a slightly stale number beats a hang. */
    bool locked = !panic_in_progress();
    uint64_t lock_flags = locked ? spin_lock_irqsave(&kva_lock) : 0;
    stats->kva_total_pages = KVA_PAGES;
    stats->kva_used_pages = kva_used_pages;
    stats->kva_allocations = kva_allocations;
    stats->nx_supported = nx_supported;
    if (locked)
        spin_unlock_irqrestore(&kva_lock, lock_flags);
}

/* ---------------------------------------------------------------- init -- */

void vmm_init(void)
{
    const struct boot_info *boot = boot_info();
    KASSERT(kernel_space.pml4 == PHYS_NULL);

    /* 1. CPU features. NX: CPUID leaf 0x80000001, EDX bit 20. Using the NX
     *    bit on a CPU without it would make every such entry "invalid". */
    uint32_t eax, ebx, ecx, edx;
    cpuid(0x80000000, &eax, &ebx, &ecx, &edx);
    if (eax >= 0x80000001) {
        cpuid(0x80000001, &eax, &ebx, &ecx, &edx);
        nx_supported = (edx & (1u << 20)) != 0;
    }
    if (nx_supported)
        wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_NXE);

    /* 2. An empty top-level table. */
    kernel_space.pml4 = pmm_alloc_page_zeroed();
    if (kernel_space.pml4 == PHYS_NULL)
        panic("vmm: no memory for the kernel page table");

    /* 3. The kernel image, with exact permissions per section. */
    map_kernel_section(__kernel_requests_start, __kernel_requests_end, 0);
    map_kernel_section(__kernel_text_start, __kernel_text_end, VMM_EXEC);
    map_kernel_section(__kernel_rodata_start, __kernel_rodata_end, 0);
    map_kernel_section(__kernel_data_start, __kernel_data_end, VMM_WRITE);

    /* 4. The direct map of physical memory. Only RAM-like regions: never
     *    "reserved" areas, which may be device registers (reading those
     *    through the cache could confuse the device). The kernel image is
     *    NOT included, so its code has no writable alias (W^X). */
    for (size_t i = 0; i < boot->memory_count; i++) {
        const struct boot_memory_region *r = &boot->memory[i];
        switch (r->type) {
        case BOOT_MEMORY_USABLE:
        case BOOT_MEMORY_BOOTLOADER_RECLAIMABLE:
        case BOOT_MEMORY_ACPI_RECLAIMABLE:
        case BOOT_MEMORY_ACPI_NVS:
            map_direct_range(r->base, r->base + r->length, VMM_WRITE);
            break;
        default:
            break;
        }
    }
    /* The bootloader's modules (program files): read-only, never
     * executable. Programs are COPIED out of them into their own memory,
     * so nothing ever needs to write here. */
    for (size_t i = 0; i < boot->module_count; i++) {
        const struct boot_module *m = &boot->modules[i];
        if (m->size > 0)
            map_direct_range(m->physical, m->physical + m->size, 0);
    }
    /* The screen, with write-combining. */
    if (boot->framebuffer_present) {
        uint64_t size = boot->framebuffer_pitch * boot->framebuffer_height;
        map_direct_range(boot->framebuffer_physical,
                         boot->framebuffer_physical + size,
                         VMM_WRITE | VMM_WRITE_COMBINE);
    }

    /* 5. The kernel virtual area: create its top-level entry now (by
     *    mapping and unmapping one page), so the kernel half's PML4 entries
     *    are complete before we freeze them. */
    phys_addr_t probe_page = pmm_alloc_page();
    if (probe_page == PHYS_NULL ||
        vmm_map_page(&kernel_space, KVA_BASE, probe_page, VMM_WRITE) < 0)
        panic("vmm: could not set up the kernel virtual area");
    vmm_unmap_page(&kernel_space, KVA_BASE, NULL);
    pmm_free_page(probe_page);
    kernel_pml4_fixed = true;

    /* 6. Caching modes (see "CACHING" at the top). Intel requires flushing
     *    the caches when changing the PAT. */
    wbinvd();
    wrmsr(MSR_PAT, PAT_VALUE);

    /* 7. Make read-only pages read-only for the kernel too, and allow
     *    global pages. */
    write_cr0(read_cr0() | CR0_WP);
    write_cr4(read_cr4() | CR4_PGE);

    /* 8. Switch! From this instruction on, the CPU uses our tables. */
    write_cr3(kernel_space.pml4);

    /* Writing CR3 doesn't flush "global" TLB entries, and Limine's tables
     * may have had some. Turning PGE off and on flushes everything. */
    write_cr4(read_cr4() & ~CR4_PGE);
    write_cr4(read_cr4() | CR4_PGE);

    kva_init();
}
