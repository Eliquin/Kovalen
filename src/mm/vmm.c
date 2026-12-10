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
 *                       and vmm_map_physical() hand out addresses here,
 *                       each block behind an unmapped guard page.
 *   0xffffffff80000000  the kernel image, each part with its own rights:
 *                          .text    read + execute
 *                          .rodata  read only
 *                          .data    read + write
 *
 * The lower half (0x0000...) is for user programs: one per process.
 *
 * THE RULES THIS FILE ENFORCES (not just documents)
 *
 *  W^X      No mapping is ever writable AND executable: a request with
 *           VMM_WRITE | VMM_EXEC is refused (-EINVAL), as is any flag bit
 *           this file doesn't know, and asking for two cache types at once.
 *
 *  FROZEN KERNEL LAYOUT
 *           Once vmm_init() has finished, only the KVA may change in the
 *           kernel half. Mapping or unmapping anything else up there (the
 *           kernel image, the direct map) is refused with -EPERM: no bug
 *           elsewhere can unmap the kernel's own code from under it.
 *
 *  LOCKING  The two halves have different owners:
 *             lower half (user)   -> that address space's own lock
 *             upper half (kernel) -> kernel_space.lock, ALWAYS
 *           The kernel half's tables are SHARED by every address space
 *           (vmm_space_create copies the top-level entries), so they must
 *           have one lock, whichever space a caller came through. Every
 *           function here picks the lock by the ADDRESS, never by the
 *           space it was handed: walking a process's tables for a kernel
 *           address takes the kernel lock.
 *
 *  ALL OR NOTHING
 *           A mapping call that fails leaves the tables exactly as they
 *           were: page tables it created on the way are removed and freed
 *           again (no leak when memory runs out halfway).
 *
 *  OWNERSHIP OF KVA BLOCKS
 *           Every KVA block remembers where it starts (its guard page),
 *           how long it is (the run of used pages behind the guard) and
 *           what KIND it is (RAM from vmm_alloc, or device memory from
 *           vmm_map_physical). vmm_free() and vmm_unmap_physical() check
 *           all three before touching anything: a wrong size, a double
 *           free or freeing a device mapping as RAM (which would hand
 *           device addresses to the page allocator!) panics instead.
 *
 *  TLB      Every invalidation goes through arch/x86_64/tlb.h, which also
 *           tells the other CPUs that may cache the translation (a
 *           "shootdown"). Page tables and frames are freed only AFTER the
 *           invalidation: the CPU also caches the upper levels of a walk
 *           ("paging-structure caches"), and must not keep a path into a
 *           page that is being reused. Each address space knows which CPUs
 *           have it loaded (active_cpus), so a user-half change disturbs
 *           only those; a CPU asleep in its idle thread is not disturbed
 *           at all but catches up as it wakes - unless the change freed
 *           page tables (tlb.h, "LAZY CPUS"). Every invalidation says
 *           what it is for (enum tlb_cause), and vmm_free and
 *           vmm_unmap_physical note who called them: `cpus tlb`.
 *
 * SAFETY FEATURES TURNED ON HERE (each only if CPUID says it exists)
 *  - NX ("no execute"): data can't be run as code.
 *  - CR0.WP: read-only pages are read-only for the kernel too. Without it
 *    the CPU lets the kernel write anywhere, ignoring the read-only bit!
 *  - Global pages (CR4.PGE): kernel translations survive process switches.
 *  - Guard pages around every KVA block.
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
 * Without a PAT (CPUID leaf 1, EDX bit 16), the same bits mean the CPU's
 * fixed defaults: index 1 is then write-THROUGH (correct, only slower for
 * the screen) and index 3 is still uncached. So the encodings stay safe.
 */
#include <stdint.h>
#include <stdbool.h>
#include "mm/vmm.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "arch/x86_64/paging.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/tlb.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "boot/boot_info.h"
#include "lib/errno.h"
#include "lib/klog.h"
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

/* CPUID leaf 1, EDX: feature bits we depend on. */
#define CPUID_1_EDX_PGE (1u << 13)
#define CPUID_1_EDX_PAT (1u << 16)
/* CPUID leaf 0x80000001, EDX bit 20: NX. */
#define CPUID_EXT_EDX_NX (1u << 20)

static struct address_space kernel_space = {
    .pml4 = PHYS_NULL,
    .lock = SPINLOCK_INIT("kernel page tables"),
};

/* Once true, no new top-level (PML4) entries may appear in the kernel half.
 * Every process's page tables share the kernel half by COPYING its PML4
 * entries; an entry that appeared later would be missing in them. */
static bool kernel_pml4_fixed;

/* Once true (end of vmm_init), the kernel half is frozen except the KVA. */
static bool vmm_ready;

/* The address space loaded in CR3 on THIS CPU (percpu.h). Before vmm_init
 * switched to our tables, the kernel space stands in for the bootloader's. */
static inline struct address_space *active_here(void)
{
    struct address_space *active = this_cpu()->active_space;
    return active != NULL ? active : &kernel_space;
}

/* What the CPU supports (CPUID), decided once in vmm_init. */
static bool nx_supported;
static bool pat_supported;
static bool pge_supported;

struct address_space *vmm_kernel_space(void)
{
    return &kernel_space;
}

static inline bool in_upper_half(uintptr_t va)
{
    return va >= UPPER_HALF;
}

static inline bool in_kva(uintptr_t va)
{
    return va >= KVA_BASE && va - KVA_BASE < KVA_SIZE;
}

/*
 * The address space whose tables (and lock) govern `va`: the kernel's for
 * the upper half (shared by everyone), the given one for the lower half.
 * See LOCKING at the top.
 */
static inline struct address_space *owner_of(struct address_space *space, uintptr_t va)
{
    return in_upper_half(va) ? &kernel_space : space;
}

/* Is this address space usable at all (not NULL, not destroyed)? */
static inline bool space_valid(const struct address_space *space)
{
    return space != NULL && space->pml4 != PHYS_NULL;
}

/* ------------------------------------------------------ entry encoding -- */

/*
 * Are these VMM_ flags a legal combination? Unknown bits, W+X and two
 * cache types at once are not. (Where the mapping may go is checked
 * separately, in valid_mapping_request.)
 */
static bool valid_flags(unsigned flags)
{
    if (flags & ~VMM_ALL_FLAGS)
        return false;
    if ((flags & VMM_WRITE) && (flags & VMM_EXEC))
        return false;                       /* W^X                          */
    if ((flags & VMM_UNCACHED) && (flags & VMM_WRITE_COMBINE))
        return false;                       /* one cache type per page      */
    return true;
}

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
     * stay in the TLB when switching processes. Only with PGE: without
     * it the bit is merely ignored, but we don't claim what isn't true. */
    if (in_upper_half(va) && pge_supported)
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

/* Just the cache-type part of a set of VMM_ flags. */
static inline unsigned cache_type(unsigned flags)
{
    return flags & (VMM_UNCACHED | VMM_WRITE_COMBINE);
}

static inline uint64_t *table_at(uint64_t entry)
{
    return phys_to_virt(entry & PTE_ADDRESS_MASK);
}

/*
 * Check the arguments every mapping function needs: legal flags, a
 * page-aligned canonical address, and the right half for the kind of
 * page (user pages only below, kernel pages only above).
 */
static bool valid_mapping_request(uintptr_t va, unsigned flags)
{
    if (!valid_flags(flags))
        return false;
    if (!IS_ALIGNED(va, PAGE_SIZE) || !is_canonical(va))
        return false;
    bool user = (flags & VMM_USER) != 0;
    return user == !in_upper_half(va);
}

/*
 * May the mapping at kernel address `va` change? Before vmm_init has
 * finished, yes (it is building the layout); afterwards only inside the
 * KVA. Lower-half addresses are always changeable.
 */
static bool changeable(uintptr_t va)
{
    return !in_upper_half(va) || !vmm_ready || in_kva(va);
}

/* ------------------------------------------------------------- walking -- */

/*
 * The page tables a walk created, so that a failed request can remove
 * them again ("all or nothing"). At most one per level above the last.
 */
struct created_tables {
    uint64_t *entry[3];         /* the entries that now point to a new table */
    int count;
};

/*
 * PAGE-TABLE PAGES are counted as they come and go, so a task manager can
 * show how much RAM the page tables of all address spaces take
 * (vmm_stats.table_pages, SYS_STATS). Every table page is taken and given
 * back through these two; an atomic counter, because tables of different
 * address spaces change under different locks.
 */
static uint64_t table_pages;

static phys_addr_t table_alloc(void)
{
    phys_addr_t pa = pmm_alloc_page_zeroed();
    if (pa != PHYS_NULL)
        __atomic_add_fetch(&table_pages, 1, __ATOMIC_RELAXED);
    return pa;
}

static void table_free(phys_addr_t pa)
{
    __atomic_sub_fetch(&table_pages, 1, __ATOMIC_RELAXED);
    pmm_free_page(pa);
}

/*
 * Undo a walk's new tables: clear the entries (deepest first), make the
 * CPU forget any cached path through them, and only then free the pages.
 * Caller holds the owning lock.
 */
static void remove_created_tables(struct created_tables *created, uintptr_t va,
                                  struct address_space *owner)
{
    if (created->count == 0)
        return;
    phys_addr_t pages[3];
    for (int i = created->count - 1; i >= 0; i--) {
        pages[i] = *created->entry[i] & PTE_ADDRESS_MASK;
        *created->entry[i] = 0;
    }
    /* invlpg also drops the cached upper levels of the walk for va. */
    tlb_invalidate_page(va, in_upper_half(va), &owner->active_cpus,
                        in_upper_half(va) ? TLB_CAUSE_KERNEL_OTHER : TLB_CAUSE_USER_UNMAP, true);
    for (int i = 0; i < created->count; i++)
        table_free(pages[i]);
    created->count = 0;
}

/*
 * Walk `depth` table levels down from the PML4 towards `va` and return a
 * pointer to the entry reached: depth 3 = the level-1 (4 KiB page) entry,
 * depth 2 = the PD entry (a 2 MiB page). With `create`, missing tables are
 * made (zeroed) and recorded in *created; without, a missing level is
 * -ENOENT. A huge page on the way is -EEXIST: there is no table below it.
 * On ANY failure the tables this call created are removed again.
 * Called with the owning lock held (or during vmm_init, single-threaded).
 */
static int walk(struct address_space *owner, uintptr_t va, int depth, bool create,
                bool user, uint64_t **entry_out)
{
    uint64_t *table = phys_to_virt(owner->pml4);
    const unsigned indexes[3] = { pml4_index(va), pdpt_index(va), pd_index(va) };
    struct created_tables created = { .count = 0 };

    for (int level = 0; level < depth; level++) {
        uint64_t *entry = &table[indexes[level]];

        if (!(*entry & PTE_PRESENT)) {
            if (!create)
                return -ENOENT;
            if (level == 0 && in_upper_half(va) && kernel_pml4_fixed)
                panic("vmm: new kernel PML4 entry for %p after boot", (void *)va);

            phys_addr_t new_table = table_alloc();
            if (new_table == PHYS_NULL) {
                remove_created_tables(&created, va, owner);
                return -ENOMEM;
            }
            /*
             * Intermediate entries are permissive (present + writable,
             * + user for user mappings): the real rights are decided by
             * the final entry. The CPU combines all levels, so a missing
             * permission here would block every page below it.
             */
            *entry = new_table | PTE_PRESENT | PTE_WRITABLE | (user ? PTE_USER : 0);
            created.entry[created.count++] = entry;
        } else if (*entry & PTE_HUGE) {
            /* A 1 GiB or 2 MiB page already covers this address. (Can't
             * have created anything: a new table has no huge entries.) */
            remove_created_tables(&created, va, owner);
            return -EEXIST;
        } else if (user && !(*entry & PTE_USER)) {
            /* Widening an intermediate entry is harmless (see above) and
             * is not undone on failure: the leaf still decides. */
            *entry |= PTE_USER;
        }
        table = table_at(*entry);
    }

    /* The entry at the level below the last table walked: the PT entry
     * (depth 3) or the PD entry (depth 2). */
    *entry_out = &table[depth == 3 ? pt_index(va) : pd_index(va)];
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
 * After an unmap, unlink the page tables that became empty, so that code
 * which maps and unmaps a lot doesn't slowly turn free memory into empty
 * page tables. The unlinked tables are returned in pages[] (up to 3): the
 * caller frees them AFTER the TLB invalidation.
 *
 * In the LOWER half (a process) every level can go. In the KERNEL half
 * only the last level, and only inside the KVA: its level-1 tables come
 * and go with vmm_alloc blocks (thread stacks, large heap blocks), and
 * before this was done each 2 MiB stretch of the KVA ever touched kept its
 * table forever - up to 512 pages lost for good, a few more after every
 * burst of allocations (debt K6; it also made exact free-page checks in
 * leak tests flaky, K11). The levels above stay: the KVA's top-level entry
 * is copied into every process's tables (vmm_space_create) and must never
 * change, and its one directory page covers the whole KVA.
 *
 * Freeing a KERNEL table is safe for the same reason as a user one: the
 * caller invalidates the address on every CPU (kernel addresses are
 * "shared", so the shootdown goes to all of them - sleeping ones too:
 * the caller says `tables_freed`, which is never deferred, tlb.h) before
 * the page is reused, and invlpg also drops the cached upper levels of
 * the walk.
 * Everything else that walks the kernel half holds kernel_space.lock, as
 * we do here.
 */
static int unlink_empty_tables(struct address_space *space, uintptr_t va, phys_addr_t pages[3])
{
    if (in_upper_half(va)) {
        if (!in_kva(va) || !vmm_ready)
            return 0;
        uint64_t *pde;
        if (walk(space, va, 2, false, false, &pde) != 0 || !(*pde & PTE_PRESENT) ||
            (*pde & PTE_HUGE))
            return 0;
        if (!table_is_empty(table_at(*pde)))
            return 0;
        pages[0] = *pde & PTE_ADDRESS_MASK;
        *pde = 0;
        return 1;
    }

    uint64_t *pml4 = phys_to_virt(space->pml4);
    uint64_t *pml4e = &pml4[pml4_index(va)];
    uint64_t *pdpt = table_at(*pml4e);
    uint64_t *pdpte = &pdpt[pdpt_index(va)];
    uint64_t *pd = table_at(*pdpte);
    uint64_t *pde = &pd[pd_index(va)];
    uint64_t *pt = table_at(*pde);
    int count = 0;

    if (!table_is_empty(pt))
        return count;
    pages[count++] = *pde & PTE_ADDRESS_MASK;
    *pde = 0;

    if (!table_is_empty(pd))
        return count;
    pages[count++] = *pdpte & PTE_ADDRESS_MASK;
    *pdpte = 0;

    if (!table_is_empty(pdpt))
        return count;
    pages[count++] = *pml4e & PTE_ADDRESS_MASK;
    *pml4e = 0;
    return count;
}

/* ------------------------------------------------------------ mapping -- */

int vmm_map_page(struct address_space *space, uintptr_t va, phys_addr_t pa,
                 unsigned flags)
{
    if (!space_valid(space) || !valid_mapping_request(va, flags) ||
        !IS_ALIGNED(pa, PAGE_SIZE) || (pa & ~PTE_ADDRESS_MASK) != 0)
        return -EINVAL;
    if (!changeable(va))
        return -EPERM;

    struct address_space *owner = owner_of(space, va);
    uint64_t lock_flags = spin_lock_irqsave(&owner->lock);

    uint64_t *pte;
    int err = walk(owner, va, 3, true, (flags & VMM_USER) != 0, &pte);
    /* A fresh path can't hold a present entry, so -EEXIST here never
     * leaves new tables behind. */
    if (err == 0 && (*pte & PTE_PRESENT))
        err = -EEXIST;
    if (err == 0)
        *pte = pa | flags_to_pte(va, flags);
    /* No TLB invalidation needed: the CPU never caches "not present". */

    spin_unlock_irqrestore(&owner->lock, lock_flags);
    return err;
}

int vmm_unmap_page(struct address_space *space, uintptr_t va, phys_addr_t *pa_out)
{
    if (!space_valid(space) || !IS_ALIGNED(va, PAGE_SIZE) || !is_canonical(va))
        return -EINVAL;
    if (!changeable(va))
        return -EPERM;

    struct address_space *owner = owner_of(space, va);
    phys_addr_t empty_tables[3];
    int empty_count = 0;
    uint64_t lock_flags = spin_lock_irqsave(&owner->lock);

    uint64_t *pte;
    int err = walk(owner, va, 3, false, false, &pte);
    if (err == -EEXIST)
        err = -EINVAL;              /* part of a huge page: not unmappable */
    if (err == 0 && !(*pte & PTE_PRESENT))
        err = -ENOENT;
    if (err == 0) {
        if (pa_out)
            *pa_out = *pte & PTE_ADDRESS_MASK;
        *pte = 0;
        empty_count = unlink_empty_tables(owner, va, empty_tables);
        /* The CPU may still have the old translation (and the path to it)
         * cached: drop them, then the tables may be reused. */
        tlb_invalidate_page(va, in_upper_half(va), &owner->active_cpus,
                            in_upper_half(va) ? TLB_CAUSE_KERNEL_OTHER : TLB_CAUSE_USER_UNMAP,
                            empty_count > 0);
    }

    spin_unlock_irqrestore(&owner->lock, lock_flags);
    for (int i = 0; i < empty_count; i++)
        table_free(empty_tables[i]);
    return err;
}

/* How many pages the range functions below handle per lock hold and
 * invalidation: bounds the time interrupts are off, and the pages
 * remembered on the stack until they may be reported. */
#define UNMAP_BATCH 64

/* Check a lower-or-upper-half range for the range functions: aligned,
 * canonical, inside one half, changeable. 0, -EINVAL or -EPERM. */
static int check_range(struct address_space *space, uintptr_t va, size_t pages)
{
    if (!space_valid(space) || !IS_ALIGNED(va, PAGE_SIZE) || !is_canonical(va) ||
        pages > (UINT64_MAX - va) / PAGE_SIZE)
        return -EINVAL;
    uintptr_t end = va + pages * PAGE_SIZE;
    if (pages > 0 && (!is_canonical(end - 1) || in_upper_half(va) != in_upper_half(end - 1)))
        return -EINVAL;                 /* must stay inside one half */
    if (pages > 0 && (!changeable(va) || !changeable(end - 1)))
        return -EPERM;
    return 0;
}

static void fill_info(struct vmm_page_info *info, uintptr_t va, uint64_t pte)
{
    info->va = va;
    info->pa = pte & PTE_ADDRESS_MASK;
    info->flags = pte_to_flags(pte);
    info->dirty = (pte & PTE_DIRTY) != 0;
}

/*
 * The one unmapping loop: vmm_unmap_range and vmm_unmap_range_each.
 * Each page that was mapped is reported (to `each` with everything, or to
 * `release` with the frame) AFTER the invalidation, outside the lock.
 * `kernel_cause`: what a kernel-half unmap is counted as (tlb_stats.h).
 */
static int64_t unmap_range_core(struct address_space *space, uintptr_t va, size_t pages,
                                void (*release)(phys_addr_t pa, void *context),
                                vmm_page_fn each, void *context,
                                enum tlb_cause kernel_cause)
{
    int err = check_range(space, va, pages);
    if (err < 0)
        return err;
    uintptr_t end = va + pages * PAGE_SIZE;
    struct address_space *owner = owner_of(space, va);
    int64_t unmapped = 0;
    for (uintptr_t batch = va; batch < end; batch += UNMAP_BATCH * PAGE_SIZE) {
        size_t count = (end - batch) / PAGE_SIZE < UNMAP_BATCH ? (end - batch) / PAGE_SIZE
                                                               : UNMAP_BATCH;
        struct vmm_page_info infos[UNMAP_BATCH];
        phys_addr_t tables[UNMAP_BATCH * 3];
        size_t found = 0, table_count = 0;

        uint64_t lock_flags = spin_lock_irqsave(&owner->lock);
        for (size_t i = 0; i < count; i++) {
            uintptr_t page = batch + i * PAGE_SIZE;
            uint64_t *pte;
            if (walk(owner, page, 3, false, false, &pte) != 0 || !(*pte & PTE_PRESENT))
                continue;               /* not mapped (or part of a huge page) */
            /* Atomically: the CPU may be setting the dirty bit right now
             * on another processor (it does so with a locked operation). */
            uint64_t old = __atomic_exchange_n(pte, 0, __ATOMIC_SEQ_CST);
            fill_info(&infos[found++], page, old);
            table_count += (size_t)unlink_empty_tables(owner, page, &tables[table_count]);
        }
        if (found > 0)
            tlb_invalidate_range(batch, count, in_upper_half(batch), &owner->active_cpus,
                                 in_upper_half(batch) ? kernel_cause : TLB_CAUSE_USER_UNMAP,
                                 table_count > 0);
        spin_unlock_irqrestore(&owner->lock, lock_flags);

        for (size_t i = 0; i < found; i++) {
            if (each != NULL)
                each(&infos[i], context);
            else if (release != NULL)
                release(infos[i].pa, context);
        }
        for (size_t i = 0; i < table_count; i++)
            table_free(tables[i]);
        unmapped += (int64_t)found;
    }
    return unmapped;
}

int64_t vmm_unmap_range(struct address_space *space, uintptr_t va, size_t pages,
                        void (*release)(phys_addr_t pa, void *context), void *context)
{
    return unmap_range_core(space, va, pages, release, NULL, context, TLB_CAUSE_KERNEL_OTHER);
}

int64_t vmm_unmap_range_each(struct address_space *space, uintptr_t va, size_t pages,
                             vmm_page_fn each, void *context)
{
    return unmap_range_core(space, va, pages, NULL, each, context, TLB_CAUSE_KERNEL_OTHER);
}

/* Walk to the level-1 entry of user page `va` (no tables made). Caller
 * holds space->lock. NULL if there is none or it is not present. */
static uint64_t *user_pte(struct address_space *space, uintptr_t va)
{
    uint64_t *pte;
    if (walk(space, va, 3, false, false, &pte) != 0 || !(*pte & PTE_PRESENT))
        return NULL;
    return pte;
}

static bool user_page_request_ok(struct address_space *space, uintptr_t va)
{
    return space_valid(space) && space != &kernel_space && IS_ALIGNED(va, PAGE_SIZE) &&
           va < USER_SPACE_END;
}

int vmm_unmap_if(struct address_space *space, uintptr_t va, phys_addr_t expected,
                 bool *dirty_out)
{
    if (!user_page_request_ok(space, va))
        return -EINVAL;
    phys_addr_t empty_tables[3];
    int empty_count = 0;
    int err = -ENOENT;
    uint64_t lock_flags = spin_lock_irqsave(&space->lock);
    uint64_t *pte = user_pte(space, va);
    if (pte != NULL && (*pte & PTE_ADDRESS_MASK) == expected) {
        uint64_t old = __atomic_exchange_n(pte, 0, __ATOMIC_SEQ_CST);
        if (dirty_out != NULL)
            *dirty_out = (old & PTE_DIRTY) != 0;
        empty_count = unlink_empty_tables(space, va, empty_tables);
        tlb_invalidate_page(va, false, &space->active_cpus, TLB_CAUSE_USER_UNMAP, empty_count > 0);
        err = 0;
    }
    spin_unlock_irqrestore(&space->lock, lock_flags);
    for (int i = 0; i < empty_count; i++)
        table_free(empty_tables[i]);
    return err;
}

int vmm_replace_page(struct address_space *space, uintptr_t va, phys_addr_t expected,
                     phys_addr_t pa, unsigned flags, bool *dirty_out)
{
    if (!user_page_request_ok(space, va) || !valid_mapping_request(va, flags) ||
        !(flags & VMM_USER) || !IS_ALIGNED(pa, PAGE_SIZE) || (pa & ~PTE_ADDRESS_MASK) != 0)
        return -EINVAL;
    int err = -ENOENT;
    uint64_t lock_flags = spin_lock_irqsave(&space->lock);
    uint64_t *pte = user_pte(space, va);
    if (pte != NULL && (*pte & PTE_ADDRESS_MASK) == expected) {
        uint64_t old = __atomic_exchange_n(pte, pa | flags_to_pte(va, flags), __ATOMIC_SEQ_CST);
        if (dirty_out != NULL)
            *dirty_out = (old & PTE_DIRTY) != 0;
        /* Every CPU must forget the old frame before the caller frees or
         * reuses it. */
        tlb_invalidate_page(va, false, &space->active_cpus, TLB_CAUSE_USER_REPLACE, false);
        err = 0;
    }
    spin_unlock_irqrestore(&space->lock, lock_flags);
    return err;
}

/* The permission bits of an entry, as vmm_protect_range sets them. */
#define PTE_PERMISSIONS (PTE_WRITABLE | PTE_USER | PTE_NX)

int64_t vmm_protect_range(struct address_space *space, uintptr_t va, size_t pages,
                          unsigned flags, unsigned shared_flags)
{
    const unsigned allowed = VMM_WRITE | VMM_EXEC | VMM_USER;
    if ((flags & ~allowed) || (shared_flags & ~allowed) || space == &kernel_space ||
        ((flags & VMM_WRITE) && (flags & VMM_EXEC)) ||
        ((shared_flags & VMM_WRITE) && (shared_flags & VMM_EXEC)))
        return -EINVAL;
    int err = check_range(space, va, pages);
    if (err < 0)
        return err;
    if (pages > 0 && va + pages * PAGE_SIZE > USER_SPACE_END)
        return -EINVAL;
    /* The permission bits for each kind of page, worked out once. Only
     * USER, WRITE and NX change; the frame, the cache type, SHARED and the
     * accessed and dirty bits stay. Without VMM_USER a lower-half page
     * belongs to nobody in ring 3: that is how "no access" (MEMORY_NONE)
     * keeps a page's contents while every program access faults. */
    uint64_t own_bits = flags_to_pte(va, flags | VMM_USER) & PTE_PERMISSIONS;
    uint64_t shared_bits = flags_to_pte(va, shared_flags | VMM_USER) & PTE_PERMISSIONS;
    if (!(flags & VMM_USER))
        own_bits &= ~PTE_USER;
    if (!(shared_flags & VMM_USER))
        shared_bits &= ~PTE_USER;

    uintptr_t end = va + pages * PAGE_SIZE;
    int64_t changed = 0;
    for (uintptr_t batch = va; batch < end; batch += UNMAP_BATCH * PAGE_SIZE) {
        size_t count = (end - batch) / PAGE_SIZE < UNMAP_BATCH ? (end - batch) / PAGE_SIZE
                                                               : UNMAP_BATCH;
        size_t found = 0;
        uint64_t lock_flags = spin_lock_irqsave(&space->lock);
        for (size_t i = 0; i < count; i++) {
            uint64_t *pte = user_pte(space, batch + i * PAGE_SIZE);
            if (pte == NULL)
                continue;
            uint64_t old = __atomic_load_n(pte, __ATOMIC_RELAXED);
            uint64_t bits;
            do {
                bits = (old & PTE_SHARED) ? shared_bits : own_bits;
            } while (!__atomic_compare_exchange_n(pte, &old, (old & ~PTE_PERMISSIONS) | bits,
                                                  false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
            found++;
        }
        if (found > 0)
            tlb_invalidate_range(batch, count, false, &space->active_cpus, TLB_CAUSE_USER_PROTECT,
                                 false);
        spin_unlock_irqrestore(&space->lock, lock_flags);
        changed += (int64_t)found;
    }
    return changed;
}

int64_t vmm_harvest_dirty(struct address_space *space, uintptr_t va, size_t pages,
                          vmm_page_fn each, void *context)
{
    int err = check_range(space, va, pages);
    if (err < 0)
        return err;
    if (space == &kernel_space || (pages > 0 && va + pages * PAGE_SIZE > USER_SPACE_END))
        return -EINVAL;
    uintptr_t end = va + pages * PAGE_SIZE;
    int64_t harvested = 0;
    for (uintptr_t batch = va; batch < end; batch += UNMAP_BATCH * PAGE_SIZE) {
        size_t count = (end - batch) / PAGE_SIZE < UNMAP_BATCH ? (end - batch) / PAGE_SIZE
                                                               : UNMAP_BATCH;
        struct vmm_page_info infos[UNMAP_BATCH];
        size_t found = 0;
        uint64_t lock_flags = spin_lock_irqsave(&space->lock);
        for (size_t i = 0; i < count; i++) {
            uintptr_t page = batch + i * PAGE_SIZE;
            uint64_t *pte = user_pte(space, page);
            if (pte == NULL || !(*pte & PTE_DIRTY))
                continue;
            uint64_t old = __atomic_fetch_and(pte, ~PTE_DIRTY, __ATOMIC_SEQ_CST);
            fill_info(&infos[found++], page, old);
        }
        /* A CPU that still has the translation cached as "dirty" would
         * write without marking the entry again: make them all forget it,
         * so the next write after this sets the dirty bit anew. */
        if (found > 0)
            tlb_invalidate_range(batch, count, false, &space->active_cpus, TLB_CAUSE_USER_DIRTY,
                                 false);
        spin_unlock_irqrestore(&space->lock, lock_flags);
        for (size_t i = 0; i < found; i++)
            each(&infos[i], context);
        harvested += (int64_t)found;
    }
    return harvested;
}

bool vmm_query(struct address_space *space, uintptr_t va,
               phys_addr_t *pa_out, unsigned *flags_out)
{
    if (!space_valid(space) || !is_canonical(va))
        return false;

    struct address_space *owner = owner_of(space, va);
    uint64_t lock_flags = spin_lock_irqsave(&owner->lock);
    bool found = false;
    uint64_t entry = 0;
    uint64_t page_size = PAGE_SIZE;

    /* Walk all four levels; a huge entry ends the walk early:
     *   level 1 (PDPT) + PS = 1 GiB page, level 2 (PD) + PS = 2 MiB page. */
    static const uint64_t huge_size[4] = { 0, 1ull << 30, HUGE_PAGE_SIZE, 0 };
    uint64_t *table = phys_to_virt(owner->pml4);
    const unsigned indexes[4] = { pml4_index(va), pdpt_index(va), pd_index(va), pt_index(va) };
    for (int level = 0; level < 4; level++) {
        entry = table[indexes[level]];
        if (!(entry & PTE_PRESENT))
            break;
        if (level == 3) {
            found = true;
            page_size = PAGE_SIZE;
            break;
        }
        if ((level == 1 || level == 2) && (entry & PTE_HUGE)) {
            found = true;
            page_size = huge_size[level];
            break;
        }
        table = table_at(entry);
    }

    spin_unlock_irqrestore(&owner->lock, lock_flags);

    if (found) {
        /* In a huge entry, bit 12 is the PAT selector, not an address bit.
         * We never set it, and masking to the page size drops it anyway. */
        phys_addr_t base = (entry & PTE_ADDRESS_MASK) & ~(page_size - 1);
        if (pa_out)
            *pa_out = base + (va & (page_size - 1));
        if (flags_out)
            *flags_out = pte_to_flags(entry);
    }
    return found;
}

/* -------------------------------------------- process address spaces -- */

struct address_space *vmm_space_create(void)
{
    KASSERT(kernel_pml4_fixed);
    struct address_space *space = kzalloc(sizeof *space);
    if (space == NULL)
        return NULL;
    space->pml4 = table_alloc();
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
     * boot (kernel_pml4_fixed). The copy is read under the kernel lock,
     * the owner of those entries.
     */
    uint64_t lock_flags = spin_lock_irqsave(&kernel_space.lock);
    const uint64_t *kernel_pml4 = phys_to_virt(kernel_space.pml4);
    uint64_t *pml4 = phys_to_virt(space->pml4);
    for (int i = PAGE_TABLE_ENTRIES / 2; i < PAGE_TABLE_ENTRIES; i++)
        pml4[i] = kernel_pml4[i];
    spin_unlock_irqrestore(&kernel_space.lock, lock_flags);
    return space;
}

/* Free a level-1 table's pages (unless shared). */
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
    if (space == NULL)
        return;                     /* like kfree(NULL): nothing to do */
    KASSERT(space != &kernel_space);
    KASSERT(space->pml4 != PHYS_NULL);
    /* Still loaded in CR3? Kernel threads run on whatever address space
     * was active before them (the scheduler's "lazy" switching, see
     * switch_hardware), so a space no thread uses any more can still be
     * loaded - here, or on other CPUs. Switch every one of them to the
     * kernel's before freeing its tables: no CPU may ever walk page
     * tables that are being freed. */
    uint64_t flags = irq_save();
    if (active_here() == space)
        vmm_activate(NULL);
    irq_restore(flags);
    uint64_t others = __atomic_load_n(&space->active_cpus, __ATOMIC_ACQUIRE);
    if (others != 0)
        smp_leave_space(others, space);
    if (__atomic_load_n(&space->active_cpus, __ATOMIC_ACQUIRE) != 0)
        panic("vmm: address space %p is still loaded on CPUs %lx while being destroyed",
              (void *)space, space->active_cpus);

    /* Walk the lower half (entries 0-255) and free everything. User
     * mappings never use huge pages, so every entry below is a table. The
     * upper half is the kernel's, shared: never touched here. No lock is
     * taken: by contract (vmm.h) nobody else can reach this space now. */
    uint64_t *pml4 = phys_to_virt(space->pml4);
    for (int i = 0; i < PAGE_TABLE_ENTRIES / 2; i++) {
        if (!(pml4[i] & PTE_PRESENT))
            continue;
        uint64_t *pdpt = table_at(pml4[i]);
        for (int j = 0; j < PAGE_TABLE_ENTRIES; j++) {
            if (!(pdpt[j] & PTE_PRESENT))
                continue;
            KASSERT(!(pdpt[j] & PTE_HUGE));
            uint64_t *pd = table_at(pdpt[j]);
            for (int k = 0; k < PAGE_TABLE_ENTRIES; k++) {
                if (!(pd[k] & PTE_PRESENT))
                    continue;
                KASSERT(!(pd[k] & PTE_HUGE));
                free_page_table(table_at(pd[k]));
                table_free(pd[k] & PTE_ADDRESS_MASK);
            }
            table_free(pdpt[j] & PTE_ADDRESS_MASK);
        }
        table_free(pml4[i] & PTE_ADDRESS_MASK);
    }
    table_free(space->pml4);
    space->pml4 = PHYS_NULL;
    kfree(space);
}

void vmm_activate(struct address_space *space)
{
    if (space == NULL)
        space = &kernel_space;
    KASSERT(space->pml4 != PHYS_NULL);
    uint64_t flags = irq_save();
    struct cpu *c = this_cpu();
    struct address_space *old = active_here();
    if (space != old) {
        uint64_t me = 1ull << c->index;
        /* Join the new space's set BEFORE loading it (from now on a
         * shootdown for it must reach us), leave the old one's AFTER (its
         * translations are gone with the CR3 load). Loading CR3 empties
         * the TLB of every non-global entry - exactly the user-half
         * translations of the previous process. */
        __atomic_or_fetch(&space->active_cpus, me, __ATOMIC_SEQ_CST);
        write_cr3(space->pml4);
        c->active_space = space;
        __atomic_and_fetch(&old->active_cpus, ~me, __ATOMIC_SEQ_CST);
    }
    irq_restore(flags);
}

struct address_space *vmm_active_space(void)
{
    return active_here();
}

void vmm_leave_space(const void *space)
{
    uint64_t flags = irq_save();
    if (active_here() == space)
        vmm_activate(NULL);
    irq_restore(flags);
}

phys_addr_t vmm_kernel_cr3(void)
{
    return kernel_space.pml4;
}

bool vmm_nx_supported(void)
{
    return nx_supported;
}

/* ------------------------------------------------- building the tables -- */

/* Map one 2 MiB page at the PD level (vmm_init only: single-threaded, the
 * tables aren't live yet). All or nothing, like vmm_map_page. */
static int map_huge_page(uintptr_t va, phys_addr_t pa, unsigned flags)
{
    uint64_t *pde;
    int err = walk(&kernel_space, va, 2, true, false, &pde);
    if (err < 0)
        return err;
    if (*pde & PTE_PRESENT)
        return -EEXIST;     /* a table of small pages: nothing was created */
    *pde = pa | flags_to_pte(va, flags) | PTE_HUGE;
    return 0;
}

/*
 * A direct-map page at `va` already exists (memory-map entries can share
 * a page or a 2 MiB block): check it really is the mapping we wanted.
 * The direct map is linear, so a different physical address means corrupt
 * tables: panic. Different rights or cache type mean two map entries of
 * different kinds overlap; the first one stays (a huge page can't be
 * split here), and that is counted so the caller can report it.
 */
static void check_existing_direct(uintptr_t va, phys_addr_t pa, unsigned flags,
                                  uint64_t *conflicts, phys_addr_t *first_conflict)
{
    phys_addr_t have_pa;
    unsigned have_flags;
    if (!vmm_query(&kernel_space, va, &have_pa, &have_flags))
        panic("vmm: direct map at %p reported present but is not", (void *)va);
    if (have_pa != pa)
        panic("vmm: direct map at %p points to 0x%lx, expected 0x%lx", (void *)va, have_pa, pa);
    unsigned wanted = flags & ~VMM_EXEC;
    if ((have_flags & ~VMM_EXEC) != wanted) {
        if (*conflicts == 0)
            *first_conflict = pa;
        (*conflicts)++;
    }
}

/*
 * Map physical [start, end) into the direct map. Uses 2 MiB pages wherever
 * a whole aligned 2 MiB block fits, 4 KiB pages at the edges. Pages that
 * are already mapped are checked (check_existing_direct) and kept.
 * The range must lie below PMM_PHYS_LIMIT (all the direct map can cover);
 * a range that doesn't is a firmware/bootloader error: reported, skipped.
 */
static void map_direct_range(phys_addr_t start, phys_addr_t end, unsigned flags)
{
    if (end <= start)
        return;                                     /* empty (or wrapped) */
    if (end > PMM_PHYS_LIMIT) {
        klog_warn("vmm: memory at 0x%lx-0x%lx is beyond what can be mapped; ignored",
                  start, end);
        return;
    }
    /* Both are below 2^52, so rounding can't overflow. */
    phys_addr_t pa = ALIGN_DOWN(start, PAGE_SIZE);
    end = ALIGN_UP(end, PAGE_SIZE);
    uint64_t conflicts = 0;
    phys_addr_t first_conflict = 0;

    while (pa < end) {
        uintptr_t va = pa + hhdm_offset;
        int err;
        uint64_t step;

        if (IS_ALIGNED(pa, HUGE_PAGE_SIZE) && end - pa >= HUGE_PAGE_SIZE &&
            IS_ALIGNED(va, HUGE_PAGE_SIZE)) {
            err = map_huge_page(va, pa, flags);
            step = HUGE_PAGE_SIZE;
            if (err == -EEXIST) {
                /* Part of this block is already mapped (small pages, or
                 * it is one huge page): go page by page instead. */
                err = 0;
                for (uint64_t off = 0; off < HUGE_PAGE_SIZE && err == 0; off += PAGE_SIZE) {
                    err = vmm_map_page(&kernel_space, va + off, pa + off, flags);
                    if (err == -EEXIST) {
                        check_existing_direct(va + off, pa + off, flags, &conflicts,
                                              &first_conflict);
                        err = 0;
                    }
                }
            }
        } else {
            err = vmm_map_page(&kernel_space, va, pa, flags);
            step = PAGE_SIZE;
            if (err == -EEXIST) {
                check_existing_direct(va, pa, flags, &conflicts, &first_conflict);
                err = 0;
            }
        }
        if (err < 0)
            panic("vmm: could not build the direct map at 0x%lx: %s", pa, error_name(err));
        pa += step;
    }
    if (conflicts > 0)
        klog_warn("vmm: %lu page(s) from 0x%lx were already mapped with other rights or "
                  "caching (overlapping memory map entries); the first mapping was kept",
                  conflicts, first_conflict);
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
 * Which KVA pages are in use: three bitmaps, one bit per page.
 *   kva_used:   page is taken (by a block or its guard page)
 *   kva_start:  page is the GUARD page at the start of a block
 *   kva_device: (at the guard page) the block maps DEVICE memory - from
 *               vmm_map_physical, whose pages are not ours to free
 *   kva_dying:  (at the guard page) the block is being freed: claimed by
 *               vmm_free, its pages not yet unmapped and given back
 * A block is exactly: its guard page, then the run of used pages that are
 * not themselves a guard. So the bitmaps alone tell where every block
 * starts, how long it is and what kind it is; no other bookkeeping can go
 * out of step with them.
 *
 * WHY "DYING" IS A BIT OF ITS OWN
 * Freeing takes three steps: claim the block (so that a second free of it
 * fails), unmap its pages (which waits for the other CPUs' TLBs), give the
 * pages back. A dying block must keep its guard marked as a block START
 * all along: otherwise its guard page would look like the continuation of
 * the block BEFORE it, and a free of that neighbour - on another CPU, in
 * that very moment - would be refused as "the wrong size".
 */
static uint64_t *kva_used;
static uint64_t *kva_start;
static uint64_t *kva_device;
static uint64_t *kva_dying;
static uint64_t  kva_used_pages;
static uint64_t  kva_allocations;
static uint64_t  kva_device_mappings;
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
    phys_addr_t device = pmm_alloc_pages(bitmap_pages);
    phys_addr_t dying = pmm_alloc_pages(bitmap_pages);
    if (used == PHYS_NULL || start == PHYS_NULL || device == PHYS_NULL || dying == PHYS_NULL)
        panic("vmm: no memory for the kernel virtual area bitmaps");
    kva_used = phys_to_virt(used);
    kva_start = phys_to_virt(start);
    kva_device = phys_to_virt(device);
    kva_dying = phys_to_virt(dying);
    memset(kva_used, 0, bitmap_bytes);
    memset(kva_start, 0, bitmap_bytes);
    memset(kva_device, 0, bitmap_bytes);
    memset(kva_dying, 0, bitmap_bytes);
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

/* Reserve a block of `pages` pages behind a guard page and record its kind.
 * Returns the address of its first page, or 0. */
static uintptr_t kva_block_reserve(size_t pages, bool device)
{
    uint64_t lock_flags = spin_lock_irqsave(&kva_lock);
    int64_t guard = kva_reserve(pages + 1);
    if (guard >= 0) {
        bit_set(kva_start, (uint64_t)guard);
        if (device) {
            bit_set(kva_device, (uint64_t)guard);
            kva_device_mappings++;
        }
        kva_allocations++;
    }
    spin_unlock_irqrestore(&kva_lock, lock_flags);
    return guard < 0 ? 0 : KVA_BASE + ((uint64_t)guard + 1) * PAGE_SIZE;
}

/* Undo kva_block_reserve (the block's pages must be unmapped already). */
static void kva_block_release(uintptr_t va, size_t pages)
{
    uint64_t guard = (va - KVA_BASE) / PAGE_SIZE - 1;
    uint64_t lock_flags = spin_lock_irqsave(&kva_lock);
    KASSERT(bit_get(kva_start, guard));
    if (bit_get(kva_device, guard)) {
        bit_clear(kva_device, guard);
        kva_device_mappings--;
    }
    bit_clear(kva_start, guard);
    kva_allocations--;
    kva_release(guard, pages + 1);
    spin_unlock_irqrestore(&kva_lock, lock_flags);
}

/*
 * Is [va, va + pages pages) EXACTLY one whole live block of this kind?
 * Changes nothing. Caller holds kva_lock.
 */
static enum vmm_free_status kva_check_block(uintptr_t va, size_t pages, bool device)
{
    if (pages == 0 || !IS_ALIGNED(va, PAGE_SIZE) || va < KVA_BASE + PAGE_SIZE ||
        !in_kva(va) || pages > (KVA_BASE + KVA_SIZE - va) / PAGE_SIZE)
        return VMM_FREE_OUTSIDE;

    uint64_t guard = (va - KVA_BASE) / PAGE_SIZE - 1;
    /* The page before must be a block's guard page... */
    if (!bit_get(kva_start, guard) || bit_get(kva_dying, guard))
        return VMM_FREE_NOT_A_BLOCK;     /* none, or already being freed */
    /* ...of the kind the caller thinks it is... */
    if (bit_get(kva_device, guard) != device)
        return VMM_FREE_WRONG_KIND;
    /* ...all its pages in use and none the start of another block... */
    for (uint64_t i = guard + 1; i <= guard + pages; i++)
        if (!bit_get(kva_used, i) || bit_get(kva_start, i))
            return VMM_FREE_WRONG_SIZE;
    /* ...and nothing of it left over: the next page is free, the next
     * block's guard, or the end of the area. */
    uint64_t after = guard + pages + 1;
    if (after < KVA_PAGES && bit_get(kva_used, after) && !bit_get(kva_start, after))
        return VMM_FREE_WRONG_SIZE;
    return VMM_FREE_OK;
}

/*
 * Check a block and, if it is valid, take it out of circulation in the same
 * locked step (clear its guard bit), so that a second free of it - even a
 * concurrent one - fails the check. Panics if it isn't valid.
 */
static void kva_claim_block(uintptr_t va, size_t pages, bool device, const char *who)
{
    uint64_t lock_flags = spin_lock_irqsave(&kva_lock);
    enum vmm_free_status status = kva_check_block(va, pages, device);
    if (status == VMM_FREE_OK) {
        /* Mark it as dying: no longer a live block, but still a block
         * (see "WHY DYING"), its pages still "used" until they are
         * unmapped (nobody may reserve them meanwhile). */
        uint64_t guard = (va - KVA_BASE) / PAGE_SIZE - 1;
        bit_set(kva_dying, guard);
        if (device) {
            bit_clear(kva_device, guard);
            kva_device_mappings--;
        }
        kva_allocations--;
    }
    spin_unlock_irqrestore(&kva_lock, lock_flags);
    if (status != VMM_FREE_OK)
        panic("%s: %p (%zu pages): %s", who, (void *)va, pages, vmm_free_status_name(status));
}

/* After kva_claim_block and unmapping: give the virtual pages back. */
static void kva_finish_release(uintptr_t va, size_t pages)
{
    uint64_t guard = (va - KVA_BASE) / PAGE_SIZE - 1;
    uint64_t lock_flags = spin_lock_irqsave(&kva_lock);
    KASSERT(bit_get(kva_start, guard) && bit_get(kva_dying, guard));
    bit_clear(kva_dying, guard);
    bit_clear(kva_start, guard);
    kva_release(guard, pages + 1);
    spin_unlock_irqrestore(&kva_lock, lock_flags);
}

/*
 * Unmap the first `pages` pages of a KVA block; with `free_frames`, give
 * the physical pages back to the page allocator (vmm_alloc's RAM), else
 * leave them (device memory isn't ours). Every page MUST be mapped: a
 * missing one means the tables and the bitmaps disagree - corruption.
 */
static void free_frame(phys_addr_t pa, void *context)
{
    (void)context;
    pmm_free_page(pa);              /* after the unmap's TLB invalidation */
}

static void unmap_block_pages(uintptr_t va, size_t pages, bool free_frames)
{
    if (pages == 0)
        return;
    int64_t unmapped = unmap_range_core(&kernel_space, va, pages,
                                        free_frames ? free_frame : NULL, NULL, NULL,
                                        free_frames ? TLB_CAUSE_KERNEL_FREE
                                                    : TLB_CAUSE_KERNEL_DEVICE);
    if (unmapped != (int64_t)pages)
        panic("vmm: kernel block %p (%zu pages): only %ld could be unmapped",
              (void *)va, pages, unmapped);
}

void *vmm_alloc(size_t pages, unsigned flags)
{
    /* Kernel RAM only: no user pages, no "not ours" pages, legal flags. */
    if (pages == 0 || pages >= KVA_PAGES || !valid_flags(flags) ||
        (flags & (VMM_USER | VMM_SHARED)))
        return NULL;

    /* 1. Reserve virtual space: the guard page + the pages. */
    uintptr_t va = kva_block_reserve(pages, false);
    if (va == 0)
        return NULL;

    /* 2. Back each page with a fresh, zeroed physical page. If anything
     *    fails halfway, undo everything: never leave half an allocation. */
    for (size_t i = 0; i < pages; i++) {
        phys_addr_t pa = pmm_alloc_page_zeroed();
        int err = pa == PHYS_NULL ? -ENOMEM
                                  : vmm_map_page(&kernel_space, va + i * PAGE_SIZE, pa, flags);
        if (err < 0) {
            if (pa != PHYS_NULL)
                pmm_free_page(pa);
            unmap_block_pages(va, i, true);
            kva_block_release(va, pages);
            return NULL;
        }
    }
    return (void *)va;
}

void vmm_free(void *address, size_t pages)
{
    uintptr_t va = (uintptr_t)address;
    /* Validate EVERYTHING before changing anything (panics if wrong). */
    kva_claim_block(va, pages, false, "vmm_free");
    /* Who frees kernel memory that often? (tlb.c, PLAN.md K254) */
    tlb_note_kernel_caller(TLB_CAUSE_KERNEL_FREE, (uint64_t)__builtin_frame_address(0));
    unmap_block_pages(va, pages, true);
    kva_finish_release(va, pages);
}

/*
 * The page range [*first, *first + *pages pages) that a physical mapping
 * of `size` bytes at `pa` covers. False if the range is empty, wraps, or
 * goes beyond what page tables can address.
 */
static bool physical_range(uint64_t pa, size_t size, uint64_t *first, size_t *pages)
{
    if (size == 0 || pa >= PMM_PHYS_LIMIT || size > PMM_PHYS_LIMIT - pa)
        return false;
    /* Below 2^52: rounding up can't overflow. */
    *first = ALIGN_DOWN(pa, PAGE_SIZE);
    *pages = (ALIGN_UP(pa + size, PAGE_SIZE) - *first) / PAGE_SIZE;
    return true;
}

/*
 * Device memory ("memory-mapped I/O"): a device's registers appear at a
 * PHYSICAL address, like RAM, but they are not RAM. To use them we map
 * that physical range at a fresh kernel address - normally uncached, so
 * every read and write really reaches the device, in order.
 * The physical pages are not ours: unmapping never frees them.
 *
 * One more rule: a physical page must not be mapped with two DIFFERENT
 * cache types at once (Intel calls the result undefined: stale or lost
 * data). RAM already in the direct map (ACPI tables, for instance) can
 * therefore only be mapped again with the direct map's own type.
 */
void *vmm_map_physical(phys_addr_t pa, size_t size, unsigned flags)
{
    uint64_t first;
    size_t pages;
    if (!valid_flags(flags) || (flags & (VMM_USER | VMM_EXEC | VMM_SHARED)) ||
        !physical_range(pa, size, &first, &pages) || pages >= KVA_PAGES)
        return NULL;

    for (size_t i = 0; i < pages; i++) {
        unsigned direct_flags;
        uintptr_t direct = first + i * PAGE_SIZE + hhdm_offset;
        if (vmm_query(&kernel_space, direct, NULL, &direct_flags) &&
            cache_type(direct_flags) != cache_type(flags))
            return NULL;
    }

    uintptr_t va = kva_block_reserve(pages, true);
    if (va == 0)
        return NULL;
    for (size_t i = 0; i < pages; i++) {
        int err = vmm_map_page(&kernel_space, va + i * PAGE_SIZE, first + i * PAGE_SIZE,
                               flags | VMM_SHARED);
        if (err < 0) {
            unmap_block_pages(va, i, false);
            kva_block_release(va, pages);
            return NULL;
        }
    }
    return (void *)(va + (pa - first));
}

/* The page range vmm_unmap_physical(address, size) would release. */
static bool unmap_physical_range(void *address, size_t size, uintptr_t *start, size_t *pages)
{
    uintptr_t a = (uintptr_t)address;
    if (size == 0 || !in_kva(a) || size > KVA_BASE + KVA_SIZE - a)
        return false;
    *start = ALIGN_DOWN(a, PAGE_SIZE);
    *pages = (ALIGN_UP(a + size, PAGE_SIZE) - *start) / PAGE_SIZE;
    return true;
}

void vmm_unmap_physical(void *address, size_t size)
{
    uintptr_t start;
    size_t pages;
    if (!unmap_physical_range(address, size, &start, &pages))
        panic("vmm_unmap_physical: %p (%zu bytes): %s", address, size,
              vmm_free_status_name(VMM_FREE_OUTSIDE));
    kva_claim_block(start, pages, true, "vmm_unmap_physical");
    tlb_note_kernel_caller(TLB_CAUSE_KERNEL_DEVICE, (uint64_t)__builtin_frame_address(0));
    unmap_block_pages(start, pages, false);
    kva_finish_release(start, pages);
}

enum vmm_free_status vmm_check_free(void *address, size_t pages)
{
    uint64_t lock_flags = spin_lock_irqsave(&kva_lock);
    enum vmm_free_status status = kva_check_block((uintptr_t)address, pages, false);
    spin_unlock_irqrestore(&kva_lock, lock_flags);
    return status;
}

enum vmm_free_status vmm_check_unmap_physical(void *address, size_t size)
{
    uintptr_t start;
    size_t pages;
    if (!unmap_physical_range(address, size, &start, &pages))
        return VMM_FREE_OUTSIDE;
    uint64_t lock_flags = spin_lock_irqsave(&kva_lock);
    enum vmm_free_status status = kva_check_block(start, pages, true);
    spin_unlock_irqrestore(&kva_lock, lock_flags);
    return status;
}

const char *vmm_free_status_name(enum vmm_free_status status)
{
    switch (status) {
    case VMM_FREE_OK:          return "a valid block";
    case VMM_FREE_OUTSIDE:     return "not a block address (outside the area, unaligned or empty)";
    case VMM_FREE_NOT_A_BLOCK: return "not the start of a live block (double free?)";
    case VMM_FREE_WRONG_SIZE:  return "the size is not the block's size";
    case VMM_FREE_WRONG_KIND:  return "RAM freed as device memory, or the other way round";
    }
    return "invalid";
}

bool vmm_is_guard_page(uintptr_t va)
{
    /* BEST EFFORT, NO LOCK: this is called from crash reports, which must
     * never wait for a lock the crashed code may hold. Each bit is read
     * with one aligned 64-bit load, so the answer is a real (possibly
     * just outdated) state, never garbage. Good enough to explain a crash;
     * not for decisions. */
    if (kva_start == NULL || !in_kva(va))
        return false;
    return bit_get(kva_start, (va - KVA_BASE) / PAGE_SIZE);
}

void vmm_kva_table_census(uint64_t *tables, uint64_t *empty_tables)
{
    *tables = 0;
    *empty_tables = 0;
    if (!vmm_ready)
        return;
    uint64_t lock_flags = spin_lock_irqsave(&kernel_space.lock);
    /* The KVA is 1 GiB, aligned to 1 GiB: exactly one directory page,
     * reached through one top-level and one PDPT entry. */
    uint64_t *pde0;
    if (walk(&kernel_space, KVA_BASE, 2, false, false, &pde0) == 0) {
        for (int i = 0; i < PAGE_TABLE_ENTRIES; i++) {
            uint64_t entry = pde0[i];
            if (!(entry & PTE_PRESENT) || (entry & PTE_HUGE))
                continue;
            (*tables)++;
            if (table_is_empty(table_at(entry)))
                (*empty_tables)++;
        }
    }
    spin_unlock_irqrestore(&kernel_space.lock, lock_flags);
}

bool vmm_is_ready(void)
{
    return vmm_ready;
}

bool vmm_in_kernel_area(uintptr_t va)
{
    return in_kva(va);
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
    stats->kva_device_mappings = kva_device_mappings;
    stats->table_pages = __atomic_load_n(&table_pages, __ATOMIC_RELAXED);
    stats->nx_supported = nx_supported;
    stats->pat_supported = pat_supported;
    stats->global_pages = pge_supported;
    if (locked)
        spin_unlock_irqrestore(&kva_lock, lock_flags);
}

/* ---------------------------------------------------------------- init -- */

/* Ask CPUID which paging features exist. */
static void detect_features(void)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid(0, &eax, &ebx, &ecx, &edx);
    if (eax >= 1) {
        cpuid(1, &eax, &ebx, &ecx, &edx);
        pat_supported = (edx & CPUID_1_EDX_PAT) != 0;
        pge_supported = (edx & CPUID_1_EDX_PGE) != 0;
    }
    cpuid(0x80000000, &eax, &ebx, &ecx, &edx);
    if (eax >= 0x80000001) {
        cpuid(0x80000001, &eax, &ebx, &ecx, &edx);
        nx_supported = (edx & CPUID_EXT_EDX_NX) != 0;
    }
}

/*
 * Load our PAT. Changing cache types while caches hold lines of the old
 * type could leave memory inconsistent, so this follows Intel's procedure
 * for changing memory types (SDM Vol. 3, "MTRR considerations", which the
 * PAT section refers to):
 *   1. interrupts off;
 *   2. "no-fill" cache mode: CR0.CD = 1, CR0.NW = 0 (nothing new cached);
 *   3. write back and empty the caches (wbinvd), empty the TLB;
 *   4. write the PAT;
 *   5. wbinvd and empty the TLB again (nothing of the old type survives);
 *   6. caches back on (CR0 as before), interrupts as before.
 * Slow (two full cache flushes), but done once.
 */
static void load_pat(void)
{
    uint64_t irq = irq_save();
    uint64_t cr0 = read_cr0();
    write_cr0((cr0 | CR0_CD) & ~CR0_NW);
    wbinvd();
    tlb_invalidate_everything();
    wrmsr(MSR_PAT, PAT_VALUE);
    wbinvd();
    tlb_invalidate_everything();
    write_cr0(cr0);
    irq_restore(irq);
}

void vmm_init(void)
{
    const struct boot_info *boot = boot_info();
    KASSERT(kernel_space.pml4 == PHYS_NULL);

    /* 1. CPU features. NX: using the NX bit on a CPU without it would make
     *    every such entry "invalid" (a reserved-bit fault). */
    detect_features();
    if (nx_supported)
        wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_NXE);

    /* 2. An empty top-level table. */
    kernel_space.pml4 = table_alloc();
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
        if (r->length > UINT64_MAX - r->base) {
            klog_warn("vmm: memory map entry at 0x%lx has an impossible length; ignored",
                      r->base);
            continue;
        }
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
        if (m->size > 0 && m->size <= UINT64_MAX - m->physical)
            map_direct_range(m->physical, m->physical + m->size, 0);
    }
    /* The screen, with write-combining. boot_info() checked the mode, but
     * the size is computed here from two firmware numbers: check it again
     * so an overflow can never become a tiny (or wrapped) mapping. */
    if (boot->framebuffer_present) {
        uint64_t size;
        if (__builtin_mul_overflow(boot->framebuffer_pitch, boot->framebuffer_height, &size) ||
            size > PMM_PHYS_LIMIT || boot->framebuffer_physical > PMM_PHYS_LIMIT - size)
            panic("vmm: the screen's memory (%lu x %lu bytes at 0x%lx) is impossible",
                  boot->framebuffer_pitch, boot->framebuffer_height,
                  boot->framebuffer_physical);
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
    if (vmm_unmap_page(&kernel_space, KVA_BASE, NULL) < 0)
        panic("vmm: could not set up the kernel virtual area");
    pmm_free_page(probe_page);
    kernel_pml4_fixed = true;

    /* 6. Caching modes (see "CACHING" at the top). Without a PAT the
     *    fixed defaults apply - our encodings were chosen to stay safe. */
    if (pat_supported)
        load_pat();

    /* 7. Make read-only pages read-only for the kernel too, and allow
     *    global pages (if the CPU has them). */
    write_cr0(read_cr0() | CR0_WP);
    if (pge_supported)
        write_cr4(read_cr4() | CR4_PGE);

    /* 8. Switch! From this instruction on, the CPU uses our tables. */
    write_cr3(kernel_space.pml4);
    this_cpu()->active_space = &kernel_space;
    __atomic_or_fetch(&kernel_space.active_cpus, 1ull << this_cpu_index(), __ATOMIC_SEQ_CST);

    /* Writing CR3 doesn't flush "global" TLB entries, and Limine's tables
     * may have had some: flush everything. */
    tlb_invalidate_everything();

    kva_init();

    /* From now on the kernel half is frozen except the KVA. */
    vmm_ready = true;
}

void vmm_init_cpu(void)
{
    /* ap_entry.asm already set EFER.NXE (if used) and loaded our tables. */
    if (pat_supported)
        load_pat();
    write_cr0(read_cr0() | CR0_WP);
    if (pge_supported)
        write_cr4(read_cr4() | CR4_PGE);
    /* The bootloader's global entries may still be cached. */
    tlb_invalidate_everything();
    this_cpu()->active_space = &kernel_space;
    __atomic_or_fetch(&kernel_space.active_cpus, 1ull << this_cpu_index(), __ATOMIC_SEQ_CST);
}
