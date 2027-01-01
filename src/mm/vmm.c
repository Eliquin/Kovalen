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
 *           vmm_free does not interrupt the others for each block: freed
 *           blocks wait for one batched flush, and their addresses and
 *           frames are reused only after it ("DEFERRED FREES", K355).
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
#include "mm/compressed.h"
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
/* Of those, the ones of programs' address spaces: their top-level tables
 * and every table of their lower half (K222). The leak checks count them
 * as in use (vmm_user_table_pages): reclaim may free a live program's
 * table when it takes the last page of a 2 MiB range, which is no leak -
 * the program makes it again when it touches the range. */
static uint64_t user_table_pages;

/* A table page, or PHYS_NULL with *error set (if not NULL): -ENOMEM (no
 * RAM, or the machine can't promise it), -EDQUOT (the account's own
 * limit refused it: its process's or its group's). */
static phys_addr_t table_alloc(struct address_space *owner, bool user, int *error)
{
    struct vmm_table_account *account = user ? owner->account : NULL;
    if (account != NULL) {
        int err = account->charge(account);
        if (err < 0) {
            KASSERT(err == -ENOMEM || err == -EDQUOT);
            if (error != NULL)
                *error = err;
            return PHYS_NULL;
        }
    }
    if (error != NULL)
        *error = -ENOMEM;
    phys_addr_t pa = pmm_alloc_page_zeroed();
    if (pa != PHYS_NULL) {
        __atomic_add_fetch(&table_pages, 1, __ATOMIC_RELAXED);
        if (user)
            __atomic_add_fetch(&user_table_pages, 1, __ATOMIC_RELAXED);
    } else if (account != NULL) {
        account->uncharge(account, 1);
    }
    return pa;
}

static void table_free(struct address_space *owner, phys_addr_t pa, bool user)
{
    __atomic_sub_fetch(&table_pages, 1, __ATOMIC_RELAXED);
    if (user) {
        __atomic_sub_fetch(&user_table_pages, 1, __ATOMIC_RELAXED);
        if (owner->account != NULL)
            owner->account->uncharge(owner->account, 1);
    }
    pmm_free_page(pa);
}

/* table_free in two halves, for a batched unmap (K843): the space's
 * charge at the unmap (the space is alive then), the page itself - and
 * the counts that call it a table - after the batch's flush. */
static void table_uncharge(struct address_space *owner)
{
    if (owner->account != NULL)
        owner->account->uncharge(owner->account, 1);
}

static void user_table_release(phys_addr_t pa)
{
    __atomic_sub_fetch(&table_pages, 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&user_table_pages, 1, __ATOMIC_RELAXED);
    pmm_free_page(pa);
}

void vmm_space_set_account(struct address_space *space, struct vmm_table_account *account)
{
    KASSERT(space != NULL && space != &kernel_space && space->account == NULL);
    space->account = account;
}

uint64_t vmm_user_table_pages(void)
{
    return __atomic_load_n(&user_table_pages, __ATOMIC_RELAXED);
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
        table_free(owner, pages[i], !in_upper_half(va));
    created->count = 0;
}

/* The pool handle a compressed parked entry holds (K1771: bits 12-62,
 * PTE_PARK_HANDLE_MASK; never PTE_ADDRESS_MASK, which has only 40). */
static inline uint64_t parked_handle(uint64_t entry)
{
    return (entry & PTE_PARK_HANDLE_MASK) >> 12;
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

            int table_error;
            phys_addr_t new_table = table_alloc(owner, !in_upper_half(va), &table_error);
            if (new_table == PHYS_NULL) {
                remove_created_tables(&created, va, owner);
                return table_error;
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

/*
 * Range walks skip what isn't there (audit MM-7). `va` is a page in a
 * range being walked: if one of its upper tables is missing, no page
 * exists up to the end of what that missing entry would cover (512 GiB,
 * 1 GiB or 2 MiB), and the walk can jump there. Returns that address -
 * UINTPTR_MAX past the top of the address space - or `va` itself when
 * its level-1 table (or a huge page) is there and the page must be looked
 * at. Before, unmapping a 1 GiB reservation with one page in it looked
 * at 262144 entries under the lock with interrupts off.
 * Called with the owning lock held.
 */
static uintptr_t skip_absent(struct address_space *owner, uintptr_t va)
{
    static const unsigned shift[3] = { 39, 30, 21 };
    const unsigned indexes[3] = { pml4_index(va), pdpt_index(va), pd_index(va) };
    const uint64_t *table = phys_to_virt(owner->pml4);
    for (int level = 0; level < 3; level++) {
        uint64_t entry = table[indexes[level]];
        if (!(entry & PTE_PRESENT)) {
            uintptr_t next = (va | ((1ull << shift[level]) - 1)) + 1;
            return next > va ? next : UINTPTR_MAX;      /* wrapped: the top */
        }
        if (entry & PTE_HUGE)
            return va;
        table = table_at(entry);
    }
    return va;
}

/* Where a batched range walk goes on after the batch [batch, batch+count
 * pages): past a jump that went beyond the batch, else the next batch. */
static uintptr_t next_batch(uintptr_t batch, size_t count, uintptr_t jumped, uintptr_t end)
{
    uintptr_t next = batch + count * PAGE_SIZE;
    if (jumped > next)
        next = jumped < end ? jumped : end;
    return next;
}

/* Is a page table completely empty? */
static bool table_is_empty(const uint64_t *table)
{
    for (int i = 0; i < PAGE_TABLE_ENTRIES; i++) {
        /* A parked program page (K851) is not present but holds a frame
         * or a pool handle: its table must stay. (Only lower-half
         * tables have PTE_PARKED; kernel ones are checked stricter.) */
        if (table[i] & (PTE_PRESENT | PTE_PARKED))
            return false;
    }
    return true;
}

/* Is a KVA level-1 table empty? Stricter: a deferred entry (not present,
 * but holding the frame of a freed block until the batched flush, see
 * "DEFERRED FREES") keeps its table, or the frame would be lost. */
static bool kva_table_is_empty(const uint64_t *table)
{
    for (int i = 0; i < PAGE_TABLE_ENTRIES; i++) {
        if (table[i] != 0)
            return false;
    }
    return true;
}

/*
 * WHAT EACH KVA TABLE HOLDS, counted (under kernel_space.lock): its
 * present entries and its deferred ones ("DEFERRED FREES"). A table with
 * deferred entries but no present one is "freeable": the next purge frees
 * it, together with the frames. Like those frames, it is counted as free
 * in the page allocator's statistics from the moment it becomes freeable
 * (pmm_note_deferred) until it is freed - or until a new mapping lands in
 * it after all (pmm_undo_deferred). Without that, a thread stack alone in
 * its 2 MiB stretch would leave "one page less free" after its thread
 * ended until some later flush, and every exact leak count would see it.
 * Counters rather than a scan of the table: vmm_free must stay cheap.
 */
#define KVA_TABLES (KVA_SIZE / (PAGE_TABLE_ENTRIES * PAGE_SIZE))   /* 512 */
static uint16_t kva_present[KVA_TABLES];
static uint16_t kva_deferred[KVA_TABLES];

static inline size_t kva_table_index(uintptr_t va)
{
    return (va - KVA_BASE) / (PAGE_TABLE_ENTRIES * PAGE_SIZE);
}

static inline bool kva_table_freeable(size_t t)
{
    return kva_present[t] == 0 && kva_deferred[t] > 0;
}

/* A present entry was written in the KVA (vmm_map_page). */
static void kva_count_mapped(uintptr_t va)
{
    size_t t = kva_table_index(va);
    if (kva_table_freeable(t))
        pmm_undo_deferred(1);           /* in use again, not freed */
    KASSERT(kva_present[t] < PAGE_TABLE_ENTRIES);
    kva_present[t]++;
}

/* A present KVA entry was cleared (an immediate unmap). */
static void kva_count_unmapped(uintptr_t va)
{
    size_t t = kva_table_index(va);
    KASSERT(kva_present[t] > 0);
    kva_present[t]--;
    if (kva_table_freeable(t))
        pmm_note_deferred(1);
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
        if (!kva_table_is_empty(table_at(*pde)))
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
     * leaves new tables behind. A kernel entry that is not present but
     * not 0 either is a freed block's page waiting for the batched flush
     * ("DEFERRED FREES"): its address is not free yet, and the entry
     * still holds a frame - taken too. */
    if (err == 0 && ((*pte & PTE_PRESENT) || (in_upper_half(va) && *pte != 0) ||
                     (!in_upper_half(va) && (*pte & PTE_PARKED))))
        err = -EEXIST;          /* (a parked page is brought back, K851) */
    if (err == 0) {
        *pte = pa | flags_to_pte(va, flags);
        if (in_kva(va))
            kva_count_mapped(va);
    }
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
        if (in_kva(va))
            kva_count_unmapped(va);
        empty_count = unlink_empty_tables(owner, va, empty_tables);
        /* The CPU may still have the old translation (and the path to it)
         * cached: drop them, then the tables may be reused. */
        tlb_invalidate_page(va, in_upper_half(va), &owner->active_cpus,
                            in_upper_half(va) ? TLB_CAUSE_KERNEL_OTHER : TLB_CAUSE_USER_UNMAP,
                            empty_count > 0);
    }

    spin_unlock_irqrestore(&owner->lock, lock_flags);
    for (int i = 0; i < empty_count; i++)
        table_free(owner, empty_tables[i], !in_upper_half(va));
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
                                enum tlb_cause kernel_cause, size_t *compressed_freed)
{
    int err = check_range(space, va, pages);
    if (err < 0)
        return err;
    uintptr_t end = va + pages * PAGE_SIZE;
    struct address_space *owner = owner_of(space, va);
    int64_t unmapped = 0;
    for (uintptr_t batch = va, next; batch < end; batch = next) {
        size_t count = (end - batch) / PAGE_SIZE < UNMAP_BATCH ? (end - batch) / PAGE_SIZE
                                                               : UNMAP_BATCH;
        struct vmm_page_info infos[UNMAP_BATCH];
        phys_addr_t tables[UNMAP_BATCH * 3];
        uint64_t handles[UNMAP_BATCH];
        size_t found = 0, table_count = 0, handle_count = 0;
        uintptr_t jumped = 0;

        uint64_t lock_flags = spin_lock_irqsave(&owner->lock);
        for (size_t i = 0; i < count; i++) {
            uintptr_t page = batch + i * PAGE_SIZE;
            uintptr_t skip = skip_absent(owner, page);
            if (skip != page) {                 /* nothing mapped up to skip */
                jumped = skip;
                if (skip - batch >= count * PAGE_SIZE)
                    break;
                i = (skip - batch) / PAGE_SIZE - 1;
                continue;
            }
            uint64_t *pte;
            if (walk(owner, page, 3, false, false, &pte) != 0)
                continue;               /* not mapped (or part of a huge page) */
            if (!(*pte & PTE_PRESENT) && !in_upper_half(page) && (*pte & PTE_PARKED)) {
                /* K851: a parked page. Pending, it still holds its frame:
                 * reported like a mapped page. Compressed, its handle goes
                 * back to the pool after the lock. */
                uint64_t old = __atomic_exchange_n(pte, 0, __ATOMIC_SEQ_CST);
                if (old & PTE_PARK_PENDING)
                    fill_info(&infos[found++], page, old);
                else
                    handles[handle_count++] = parked_handle(old);
                table_count += (size_t)unlink_empty_tables(owner, page, &tables[table_count]);
                continue;
            }
            if (!(*pte & PTE_PRESENT))
                continue;
            /* Atomically: the CPU may be setting the dirty bit right now
             * on another processor (it does so with a locked operation). */
            uint64_t old = __atomic_exchange_n(pte, 0, __ATOMIC_SEQ_CST);
            fill_info(&infos[found++], page, old);
            if (in_kva(page))
                kva_count_unmapped(page);
            table_count += (size_t)unlink_empty_tables(owner, page, &tables[table_count]);
        }
        /* (Tables freed under only parked entries need it too: the CPU
         * may cache the upper levels of a walk.) */
        if (found > 0 || table_count > 0)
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
        for (size_t i = 0; i < handle_count; i++)
            compressed_free(handles[i]);
        if (compressed_freed != NULL)
            *compressed_freed += handle_count;
        for (size_t i = 0; i < table_count; i++)
            table_free(owner, tables[i], !in_upper_half(batch));
        unmapped += (int64_t)found;
        next = next_batch(batch, count, jumped, end);
    }
    return unmapped;
}

int64_t vmm_unmap_range(struct address_space *space, uintptr_t va, size_t pages,
                        void (*release)(phys_addr_t pa, void *context), void *context)
{
    return unmap_range_core(space, va, pages, release, NULL, context, TLB_CAUSE_KERNEL_OTHER,
                            NULL);
}

int64_t vmm_unmap_range_counted(struct address_space *space, uintptr_t va, size_t pages,
                                void (*release)(phys_addr_t pa, void *context), void *context,
                                size_t *compressed_freed)
{
    return unmap_range_core(space, va, pages, release, NULL, context, TLB_CAUSE_KERNEL_OTHER,
                            compressed_freed);
}

int64_t vmm_unmap_range_each(struct address_space *space, uintptr_t va, size_t pages,
                             vmm_page_fn each, void *context)
{
    return unmap_range_core(space, va, pages, NULL, each, context, TLB_CAUSE_KERNEL_OTHER,
                            NULL);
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

int vmm_test_clear_accessed(struct address_space *space, uintptr_t va, phys_addr_t expected,
                            struct vmm_unmap_batch *batch)
{
    if (!user_page_request_ok(space, va))
        return -EINVAL;
    int result = -ENOENT;
    uint64_t lock_flags = spin_lock_irqsave(&space->lock);
    uint64_t *pte = user_pte(space, va);
    if (pte != NULL && (*pte & PTE_PRESENT) && (*pte & PTE_ADDRESS_MASK) == expected) {
        /* Atomically: the CPU may be setting the bit (or the dirty bit,
         * which must survive) right now. */
        uint64_t old = __atomic_fetch_and(pte, ~PTE_ACCESSED, __ATOMIC_SEQ_CST);
        result = (old & PTE_ACCESSED) != 0;
        if (result) {
            /* As vmm_unmap_if_batched: the cleared bit is visible before
             * the set of CPUs is read. */
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            batch->cpus |= __atomic_load_n(&space->active_cpus, __ATOMIC_RELAXED);
            batch->pages++;
        }
    }
    spin_unlock_irqrestore(&space->lock, lock_flags);
    return result;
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
        table_free(space, empty_tables[i], true);  /* a user page's (user_page_request_ok) */
    return err;
}

int vmm_unmap_if_batched(struct address_space *space, uintptr_t va, phys_addr_t expected,
                         bool *dirty_out, struct vmm_unmap_batch *batch)
{
    if (!user_page_request_ok(space, va))
        return -EINVAL;
    /* Room for the (up to) three tables this unmap may empty. */
    if (batch->table_count > VMM_BATCH_TABLES - 3)
        vmm_unmap_batch_flush(batch);
    int err = -ENOENT;
    int empty_count = 0;
    uint64_t lock_flags = spin_lock_irqsave(&space->lock);
    uint64_t *pte = user_pte(space, va);
    if (pte != NULL && (*pte & PTE_ADDRESS_MASK) == expected) {
        uint64_t old = __atomic_exchange_n(pte, 0, __ATOMIC_SEQ_CST);
        if (dirty_out != NULL)
            *dirty_out = (old & PTE_DIRTY) != 0;
        /* Tables left empty come out of the tree now (nobody walks into
         * them again: a fault there makes new ones); a CPU may still hold
         * a cached walk through them, so their pages wait for the flush
         * (K843). */
        empty_count = unlink_empty_tables(space, va, &batch->tables[batch->table_count]);
        batch->table_count += (size_t)empty_count;
        /* As tlb_invalidate_range: the cleared entry is visible before the
         * set is read; a CPU that loads the space later sees it cleared. */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        batch->cpus |= __atomic_load_n(&space->active_cpus, __ATOMIC_RELAXED);
        batch->pages++;
        err = 0;
    }
    spin_unlock_irqrestore(&space->lock, lock_flags);
    for (int i = 0; i < empty_count; i++)
        table_uncharge(space);
    return err;
}

void vmm_unmap_batch_flush(struct vmm_unmap_batch *batch)
{
    if (batch->pages == 0)
        return;
    /* Interrupts off: this CPU stays this CPU between the test and the
     * flush (as the page-table lock does for tlb_invalidate_range). No
     * PCIDs: a CPU that left a space since forgot it when it loaded
     * another. More than TLB_FULL_FLUSH_PAGES makes the others forget
     * everything too, whatever the address. */
    uint64_t flags = irq_save();
    uint64_t me = 1ull << this_cpu_index();
    if (batch->cpus & me)
        tlb_flush_local_everything();
    /* Freed tables: a CPU asleep with the space still loaded may walk
     * them speculatively, so it is interrupted too, not left a note
     * (tlb.h, LAZY CPUS). */
    if (smp_active() && (batch->cpus & ~me) != 0)
        smp_tlb_shootdown(batch->cpus & ~me, 0, TLB_FULL_FLUSH_PAGES + 1,
                          TLB_CAUSE_USER_UNMAP, batch->table_count > 0);
    else
        tlb_count(TLB_CAUSE_USER_UNMAP, 0, 0, 0, 0);
    irq_restore(flags);
    /* Every CPU has forgotten them: the emptied tables go (K843). */
    for (size_t i = 0; i < batch->table_count; i++)
        user_table_release(batch->tables[i]);
    batch->table_count = 0;
    batch->cpus = 0;
    batch->pages = 0;
}

/* ------------------------------------------------ parked pages (K851) -- */

/* The level-1 entry of user page `va`, whatever it holds (NULL: no table
 * there). Caller holds space->lock. */
static uint64_t *user_leaf(struct address_space *space, uintptr_t va)
{
    uint64_t *pte;
    if (walk(space, va, 3, false, false, &pte) != 0)
        return NULL;
    return pte;
}

static uint64_t parked_pending(phys_addr_t frame)
{
    return (frame & PTE_ADDRESS_MASK) | PTE_PARKED | PTE_PARK_PENDING;
}

/* K1771: a handle is up to 51 bits (its generation is in the top ones),
 * more than the 40 of the address field: a compressed entry holds it in
 * bits 12-62 (PTE_PARK_HANDLE_MASK, arch/x86_64/paging.h). */
_Static_assert(COMPRESSED_HANDLE_MAX == PTE_PARK_HANDLE_MASK >> 12,
               "a compressed entry holds every handle, and only handles");

static uint64_t parked_compressed(uint64_t handle)
{
    return ((handle << 12) & PTE_PARK_HANDLE_MASK) | PTE_PARKED;
}

static void batch_note(struct address_space *space, struct vmm_unmap_batch *batch)
{
    /* As vmm_unmap_if_batched: the changed entry is visible before the set
     * of CPUs is read. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    batch->cpus |= __atomic_load_n(&space->active_cpus, __ATOMIC_RELAXED);
    batch->pages++;
}

int64_t vmm_park_scan(struct address_space *space, uintptr_t va, size_t pages, bool park,
                      struct vmm_unmap_batch *batch, struct vmm_parked_page *out, size_t max,
                      uintptr_t *next)
{
    if (!user_page_request_ok(space, va) || pages > (USER_SPACE_END - va) / PAGE_SIZE ||
        batch == NULL || next == NULL || (park && (out == NULL || max == 0)))
        return -EINVAL;
    uintptr_t end = va + pages * PAGE_SIZE;
    int64_t parked = 0;
    uintptr_t at = va;
    while (at < end && (!park || (size_t)parked < max)) {
        size_t count = (end - at) / PAGE_SIZE < UNMAP_BATCH ? (end - at) / PAGE_SIZE
                                                            : UNMAP_BATCH;
        uintptr_t jumped = 0, stopped = 0;
        uint64_t lock_flags = spin_lock_irqsave(&space->lock);
        for (size_t i = 0; i < count; i++) {
            uintptr_t page = at + i * PAGE_SIZE;
            uintptr_t skip = skip_absent(space, page);
            if (skip != page) {
                jumped = skip;
                if (skip - at >= count * PAGE_SIZE)
                    break;
                i = (skip - at) / PAGE_SIZE - 1;
                continue;
            }
            uint64_t *pte = user_pte(space, page);
            if (pte == NULL)
                continue;
            uint64_t old = __atomic_load_n(pte, __ATOMIC_RELAXED);
            /* Only the program's own pages it can reach: not shared
             * memory or the page cache's frames, not "no access" pages. */
            if ((old & PTE_SHARED) || !(old & PTE_USER))
                continue;
            if (old & PTE_ACCESSED) {
                /* Used since the last walk: not cold. Its contents may
                 * have changed, so a page that didn't compress may now. */
                __atomic_fetch_and(pte, ~(PTE_ACCESSED | PTE_NO_COMPRESS), __ATOMIC_SEQ_CST);
                batch_note(space, batch);
                continue;
            }
            if (!park || (old & PTE_NO_COMPRESS))
                continue;
            /* The CPU may set the accessed or dirty bit at this moment:
             * park only the entry we looked at. */
            phys_addr_t frame = old & PTE_ADDRESS_MASK;
            if (!__atomic_compare_exchange_n(pte, &old, parked_pending(frame), false,
                                             __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
                continue;               /* just used: leave it */
            batch_note(space, batch);
            out[parked].va = page;
            out[parked].frame = frame;
            parked++;
            if ((size_t)parked == max) {
                stopped = page + PAGE_SIZE;
                break;
            }
        }
        spin_unlock_irqrestore(&space->lock, lock_flags);
        at = stopped != 0 ? stopped : next_batch(at, count, jumped, end);
    }
    *next = at;
    return parked;
}

int vmm_park_finish(struct address_space *space, uintptr_t va, phys_addr_t frame, uint64_t handle)
{
    if (!user_page_request_ok(space, va) || handle == 0 || handle > COMPRESSED_HANDLE_MAX)
        return -EINVAL;
    int err = -ENOENT;
    uint64_t lock_flags = spin_lock_irqsave(&space->lock);
    uint64_t *pte = user_leaf(space, va);
    uint64_t expected = parked_pending(frame);
    if (pte != NULL && __atomic_compare_exchange_n(pte, &expected, parked_compressed(handle),
                                                   false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
        err = 0;
    spin_unlock_irqrestore(&space->lock, lock_flags);
    return err;
}

int vmm_park_restore(struct address_space *space, uintptr_t va, phys_addr_t frame,
                     unsigned flags, bool no_compress)
{
    if (!user_page_request_ok(space, va) || !(flags & VMM_USER) ||
        !valid_mapping_request(va, flags))
        return -EINVAL;
    int err = -ENOENT;
    uint64_t lock_flags = spin_lock_irqsave(&space->lock);
    uint64_t *pte = user_leaf(space, va);
    uint64_t expected = parked_pending(frame);
    uint64_t now = (frame & PTE_ADDRESS_MASK) | flags_to_pte(va, flags) |
                   (no_compress ? PTE_NO_COMPRESS : 0);
    /* Not present before: no CPU caches it, no invalidation. */
    if (pte != NULL && __atomic_compare_exchange_n(pte, &expected, now, false,
                                                   __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
        err = 0;
    spin_unlock_irqrestore(&space->lock, lock_flags);
    return err;
}

enum vmm_park_state vmm_park_state(struct address_space *space, uintptr_t va, uint64_t *value)
{
    if (!user_page_request_ok(space, va))
        return VMM_NOT_PARKED;
    enum vmm_park_state state = VMM_NOT_PARKED;
    uint64_t lock_flags = spin_lock_irqsave(&space->lock);
    uint64_t *pte = user_leaf(space, va);
    uint64_t entry = pte != NULL ? __atomic_load_n(pte, __ATOMIC_RELAXED) : 0;
    spin_unlock_irqrestore(&space->lock, lock_flags);
    if (!(entry & PTE_PRESENT) && (entry & PTE_PARKED)) {
        if (entry & PTE_PARK_PENDING) {
            state = VMM_PARKED_PENDING;
            *value = entry & PTE_ADDRESS_MASK;
        } else {
            state = VMM_PARKED_COMPRESSED;
            *value = parked_handle(entry);
        }
    }
    return state;
}

int vmm_unpark_compressed(struct address_space *space, uintptr_t va, uint64_t handle,
                          phys_addr_t fresh, unsigned flags,
                          int (*fill)(uint64_t handle, void *page))
{
    if (!user_page_request_ok(space, va) || !(flags & VMM_USER) ||
        !valid_mapping_request(va, flags) || fill == NULL ||
        !IS_ALIGNED(fresh, PAGE_SIZE) || (fresh & ~PTE_ADDRESS_MASK) != 0)
        return -EINVAL;
    int err = -ENOENT;
    uint64_t lock_flags = spin_lock_irqsave(&space->lock);
    uint64_t *pte = user_leaf(space, va);
    if (pte != NULL && __atomic_load_n(pte, __ATOMIC_RELAXED) == parked_compressed(handle)) {
        /* Under the lock: nobody else can take the handle meanwhile (an
         * unmap or a second fault waits here). LZ4 takes a few
         * microseconds for a page. */
        err = fill(handle, phys_to_virt(fresh));
        if (err == 0)
            __atomic_store_n(pte, fresh | flags_to_pte(va, flags), __ATOMIC_SEQ_CST);
    }
    spin_unlock_irqrestore(&space->lock, lock_flags);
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
    for (uintptr_t batch = va, next; batch < end; batch = next) {
        size_t count = (end - batch) / PAGE_SIZE < UNMAP_BATCH ? (end - batch) / PAGE_SIZE
                                                               : UNMAP_BATCH;
        size_t found = 0;
        uintptr_t jumped = 0;
        uint64_t lock_flags = spin_lock_irqsave(&space->lock);
        for (size_t i = 0; i < count; i++) {
            uintptr_t skip = skip_absent(space, batch + i * PAGE_SIZE);
            if (skip != batch + i * PAGE_SIZE) {
                jumped = skip;
                if (skip - batch >= count * PAGE_SIZE)
                    break;
                i = (skip - batch) / PAGE_SIZE - 1;
                continue;
            }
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
        next = next_batch(batch, count, jumped, end);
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
    for (uintptr_t batch = va, next; batch < end; batch = next) {
        size_t count = (end - batch) / PAGE_SIZE < UNMAP_BATCH ? (end - batch) / PAGE_SIZE
                                                               : UNMAP_BATCH;
        struct vmm_page_info infos[UNMAP_BATCH];
        size_t found = 0;
        uintptr_t jumped = 0;
        uint64_t lock_flags = spin_lock_irqsave(&space->lock);
        for (size_t i = 0; i < count; i++) {
            uintptr_t page = batch + i * PAGE_SIZE;
            uintptr_t skip = skip_absent(space, page);
            if (skip != page) {
                jumped = skip;
                if (skip - batch >= count * PAGE_SIZE)
                    break;
                i = (skip - batch) / PAGE_SIZE - 1;
                continue;
            }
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
        next = next_batch(batch, count, jumped, end);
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
    space->pml4 = table_alloc(space, true, NULL);      /* (no account yet: not charged) */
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
        else if (!(entry & PTE_PRESENT) && (entry & PTE_PARKED)) {
            /* K851: a parked page - its frame (pending) or its handle. */
            if (entry & PTE_PARK_PENDING)
                pmm_free_page(entry & PTE_ADDRESS_MASK);
            else
                compressed_free(parked_handle(entry));
        }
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
     * tables that are being freed. The caller may be moved to another
     * CPU between the steps (K829: that CPU may have the space loaded, and
     * smp_leave_space never interrupts its own CPU), so this repeats until
     * no CPU has it: a CPU that left it can't load it again (nobody runs
     * in it), so every round leaves fewer, and two always suffice - the
     * bound only catches a broken contract. */
    for (int round = 0; ; round++) {
        uint64_t flags = irq_save();
        if (active_here() == space)
            vmm_activate(NULL);
        uint64_t others = __atomic_load_n(&space->active_cpus, __ATOMIC_ACQUIRE) &
                          ~(1ull << this_cpu_index());
        irq_restore(flags);
        if (others != 0)
            smp_leave_space(others, space);
        if (__atomic_load_n(&space->active_cpus, __ATOMIC_ACQUIRE) == 0)
            break;
        if (round == 7)
            panic("vmm: address space %p is still loaded on CPUs %lx while being destroyed",
                  (void *)space, space->active_cpus);
    }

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
                table_free(space, pd[k] & PTE_ADDRESS_MASK, true);
            }
            table_free(space, pdpt[j] & PTE_ADDRESS_MASK, true);
        }
        table_free(space, pml4[i] & PTE_ADDRESS_MASK, true);
    }
    /* The top table was made before the account was set: never charged. */
    space->account = NULL;
    table_free(space, space->pml4, true);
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
/* The memory map's kinds the direct map covers as RAM (read-write). */
static bool direct_ram_type(enum boot_memory_type type)
{
    return type == BOOT_MEMORY_USABLE || type == BOOT_MEMORY_BOOTLOADER_RECLAIMABLE ||
           type == BOOT_MEMORY_ACPI_RECLAIMABLE || type == BOOT_MEMORY_ACPI_NVS;
}

bool vmm_page_wholly_ram(const struct boot_memory_region *map, size_t count, phys_addr_t page)
{
    if (!IS_ALIGNED(page, PAGE_SIZE) || page > UINT64_MAX - PAGE_SIZE)
        return false;
    phys_addr_t covered = page, end = page + PAGE_SIZE;
    /* Each round extends the covered part by one entry, or gives up: at
     * most `count` rounds. */
    for (size_t round = 0; round < count && covered < end; round++) {
        bool grew = false;
        for (size_t i = 0; i < count; i++) {
            const struct boot_memory_region *r = &map[i];
            if (!direct_ram_type(r->type) || r->length > UINT64_MAX - r->base)
                continue;
            if (r->base <= covered && covered < r->base + r->length) {
                covered = r->base + r->length < end ? r->base + r->length : end;
                grew = true;
                break;
            }
        }
        if (!grew)
            return false;
    }
    return covered >= end;
}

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
            /* ...and 64 free ones (audit MM-8: the free tail of the area
             * was walked bit by bit with interrupts off). */
            if (i % 64 == 0 && kva_used[i / 64] == 0 && i + 64 <= to) {
                if (count - run <= 64) {
                    uint64_t last = i + (count - run) - 1;
                    uint64_t first = last + 1 - count;
                    for (uint64_t j = first; j <= last; j++)
                        bit_set(kva_used, j);
                    kva_used_pages += count;
                    kva_hint = last + 1 < KVA_PAGES ? last + 1 : 0;
                    return (int64_t)first;
                }
                run += 64;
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

/* ---------------------------------------------------- deferred frees -- */
/*
 * DEFERRED FREES (PLAN.md K355)
 * Freeing a kernel block (vmm_free: thread stacks, large heap blocks)
 * used to unmap it at once and interrupt every other processor to drop
 * its translations - one shootdown per free. With several processors
 * freeing at once that cost dominated: measured on QEMU with 4 CPUs,
 * 280 000 frees a second from one thread, 17 000 from four together.
 * Linux has the same problem with vmalloc and frees such areas lazily,
 * flushing in batches ("lazy purge"); so do we, with one difference:
 * Linux gives the PHYSICAL pages back at once, trusting that no kernel
 * code touches freed memory; here they wait for the flush as well, so a
 * stale translation on another CPU can never reach a page that has a new
 * owner.
 *
 * Freeing a block (defer_block):
 *   1. its entries become "deferred": not present - any access faults
 *      from now on, on every CPU that has not cached the translation -
 *      but still holding the frame (PTE_KVA_DEFERRED, paging.h), so no
 *      list of frames is needed;
 *   2. the freeing CPU forgets the translations at once (invlpg, no
 *      interrupt): touching freed memory still faults there right away,
 *      as the tests and the crash reports expect;
 *   3. the block goes on the deferred list; its address range stays
 *      taken ("dying"), its frames allocated (counted as free in the
 *      stats, pmm.h "DEFERRED PAGES").
 * Steps 1 and 3 happen under one hold of kernel_space.lock, so EVERY
 * deferred entry is on the list whenever that lock is free - which is
 * what lets a purge treat each deferred entry it finds as its own, and
 * lets kva_table_is_empty keep their tables.
 *
 * The batched flush (purge_deferred), once the list holds
 * DEFER_PURGE_BLOCKS blocks or DEFER_PURGE_PAGES pages:
 *   1. take the whole list; clear each deferred entry (collecting the
 *      frames) and unlink the level-1 tables that became empty;
 *   2. ONE invalidation of the span of all the blocks, on every CPU
 *      (a whole-TLB flush when it is longer than TLB_FULL_FLUSH_PAGES;
 *      never deferred to sleeping CPUs if tables were unlinked, tlb.h);
 *   3. only then free the frames and the tables, and give the address
 *      ranges back.
 * So no address and no frame is reused while any CPU may still hold a
 * translation to it. Between the free and the flush another CPU may
 * still READ the old contents through a stale translation; it can never
 * see anyone else's data there, and nothing reaches the pages through
 * the address any more.
 *
 * Pressure: when the kernel area has no room, or vmm_alloc finds no free
 * page, it purges at once and tries again; and the page allocator itself
 * asks for a purge (pmm_set_deferred_flush) before it fails anyone, where
 * that is safe. Blocks larger than DEFER_BLOCK_MAX_PAGES (rare: big
 * buffers) are freed at once, as before: one shootdown is cheap next to
 * them, and the list never holds more than DEFER_MAX_PAGES frames.
 *
 * Statistics: the freeing CPU's own invalidation counts as "kernel free
 * (local)", never "to others"; each purge as one "kernel free (batch)"
 * change, with its interrupts (tlb_stats.h). vmm_stats has the list's
 * size and the number of purges.
 */
#define DEFER_MAX_BLOCKS        64      /* the list's room                   */
#define DEFER_MAX_PAGES         1024    /* frames held at most (4 MiB)       */
#define DEFER_BLOCK_MAX_PAGES   256     /* bigger blocks are freed at once   */
#define DEFER_PURGE_BLOCKS      DEFER_MAX_BLOCKS
/* A purge is due here, so that the next block of up to
 * DEFER_BLOCK_MAX_PAGES still fits in the room left. */
#define DEFER_PURGE_PAGES       (DEFER_MAX_PAGES - DEFER_BLOCK_MAX_PAGES)

struct deferred_block {
    uintptr_t va;               /* the first page (the guard is before it) */
    size_t    pages;
};

/* The list: under kva_lock, which is taken inside kernel_space.lock
 * whenever it is added to or taken (see above). */
static struct deferred_block deferred[DEFER_MAX_BLOCKS];
static size_t   deferred_count;
static size_t   deferred_pages;
static uint64_t deferred_frees;         /* blocks ever deferred (stats)    */

/* One purge at a time, using these (too big for a stack). Taken FIRST:
 * purge_lock -> kernel_space.lock -> kva_lock -> the page allocator's. */
static struct spinlock purge_lock = SPINLOCK_INIT("kva purge");
static struct deferred_block purging[DEFER_MAX_BLOCKS];
static phys_addr_t purge_frames[DEFER_MAX_PAGES + 2 * DEFER_MAX_BLOCKS]; /* + tables */
/* A block of up to DEFER_BLOCK_MAX_PAGES pages spans at most two
 * level-1 tables (2 MiB each). */
static phys_addr_t purge_tables[2 * DEFER_MAX_BLOCKS];
static uint64_t purges;                 /* finished; atomic                */

/*
 * Free block [va, va + pages) lazily (steps 1-3 above). The block must
 * have been claimed (kva_claim_block) and be fully mapped. Returns false,
 * changing nothing, if the list has no room for it (the caller purges
 * and tries again); else true, and *due says whether a purge is due.
 */
static bool defer_block(uintptr_t va, size_t pages, bool *due)
{
    KASSERT(pages > 0 && pages <= DEFER_BLOCK_MAX_PAGES);
    uint64_t kernel_flags = spin_lock_irqsave(&kernel_space.lock);

    uint64_t kva_flags = spin_lock_irqsave(&kva_lock);
    bool room = deferred_count < DEFER_MAX_BLOCKS && deferred_pages + pages <= DEFER_MAX_PAGES;
    if (room) {
        deferred[deferred_count++] = (struct deferred_block){ va, pages };
        deferred_pages += pages;
        deferred_frees++;
        *due = deferred_count >= DEFER_PURGE_BLOCKS || deferred_pages >= DEFER_PURGE_PAGES;
    }
    spin_unlock_irqrestore(&kva_lock, kva_flags);
    if (!room) {
        spin_unlock_irqrestore(&kernel_space.lock, kernel_flags);
        return false;
    }

    for (size_t i = 0; i < pages; i++) {
        uintptr_t page = va + i * PAGE_SIZE;
        uint64_t *pte;
        if (walk(&kernel_space, page, 3, false, false, &pte) != 0 || !(*pte & PTE_PRESENT))
            panic("vmm: kernel block %p (%zu pages): page %zu is not mapped",
                  (void *)va, pages, i);
        /* Atomically: another CPU may be setting the accessed or dirty
         * bit right now. The frame stays in the entry, not present. */
        uint64_t frame = *pte & PTE_ADDRESS_MASK;
        __atomic_exchange_n(pte, frame | PTE_KVA_DEFERRED, __ATOMIC_SEQ_CST);
        size_t t = kva_table_index(page);
        KASSERT(kva_present[t] > 0 && kva_deferred[t] < PAGE_TABLE_ENTRIES);
        kva_present[t]--;
        kva_deferred[t]++;
    }
    /* The block's tables (one or two) had its present entries before: a
     * table freeable now has just become so - it goes with the frames. */
    size_t first_table = kva_table_index(va);
    size_t last_table = kva_table_index(va + (pages - 1) * PAGE_SIZE);
    size_t tables = 0;
    for (size_t t = first_table; t <= last_table; t++)
        tables += kva_table_freeable(t) ? 1 : 0;
    pmm_note_deferred(pages + tables);

    /* This CPU forgets them now; the others at the purge. */
    if (pages > TLB_FULL_FLUSH_PAGES) {
        tlb_flush_local_everything();
    } else {
        for (size_t i = 0; i < pages; i++)
            invlpg(va + i * PAGE_SIZE);
    }
    tlb_count(TLB_CAUSE_KERNEL_FREE_LOCAL, 0, 0, 0, 0);

    spin_unlock_irqrestore(&kernel_space.lock, kernel_flags);
    return true;
}

/*
 * The batched flush (above). Without `force`, only if one is due (another
 * CPU may have purged meanwhile). Returns the number of frames given back
 * (0: nothing was deferred, or no purge was due).
 */
static size_t purge_deferred(bool force)
{
    uint64_t purge_flags = spin_lock_irqsave(&purge_lock);
    uint64_t kernel_flags = spin_lock_irqsave(&kernel_space.lock);

    uint64_t kva_flags = spin_lock_irqsave(&kva_lock);
    size_t blocks = deferred_count;
    bool due = deferred_count >= DEFER_PURGE_BLOCKS || deferred_pages >= DEFER_PURGE_PAGES;
    if (blocks == 0 || (!force && !due)) {
        spin_unlock_irqrestore(&kva_lock, kva_flags);
        spin_unlock_irqrestore(&kernel_space.lock, kernel_flags);
        spin_unlock_irqrestore(&purge_lock, purge_flags);
        return 0;
    }
    memcpy(purging, deferred, blocks * sizeof deferred[0]);
    deferred_count = 0;
    deferred_pages = 0;
    spin_unlock_irqrestore(&kva_lock, kva_flags);

    /* 1. Clear the entries; collect frames, then the emptied tables.
     *    Clearing an entry that is not present needs no invalidation of
     *    its own: what other CPUs may hold is the translation from BEFORE
     *    the free, which step 2 removes. */
    size_t frames = 0, tables = 0;
    uintptr_t low = UINTPTR_MAX, high = 0;
    for (size_t b = 0; b < blocks; b++) {
        uintptr_t va = purging[b].va;
        for (size_t i = 0; i < purging[b].pages; i++) {
            uint64_t *pte;
            uint64_t entry = walk(&kernel_space, va + i * PAGE_SIZE, 3, false, false, &pte) == 0
                             ? *pte : 0;
            /* Only a purge clears a deferred entry, and only under this
             * lock with the block on its list: anything else is
             * corruption of the tables or of the list. */
            if ((entry & (PTE_PRESENT | PTE_KVA_DEFERRED)) != PTE_KVA_DEFERRED)
                panic("vmm: deferred kernel block %p (%zu pages): page %zu is no longer "
                      "deferred (entry %lx)", (void *)va, purging[b].pages, i, entry);
            KASSERT(frames < DEFER_MAX_PAGES);
            purge_frames[frames++] = entry & PTE_ADDRESS_MASK;
            *pte = 0;
            size_t t = kva_table_index(va + i * PAGE_SIZE);
            KASSERT(kva_deferred[t] > 0);
            kva_deferred[t]--;
        }
        uintptr_t end = va + purging[b].pages * PAGE_SIZE;
        if (va < low)
            low = va;
        if (end > high)
            high = end;
    }
    for (size_t b = 0; b < blocks; b++) {
        uintptr_t first = purging[b].va;
        uintptr_t last = first + (purging[b].pages - 1) * PAGE_SIZE;
        /* A table already unlinked (shared with an earlier block) is not
         * found again: unlink_empty_tables returns 0 for it. */
        tables += (size_t)unlink_empty_tables(&kernel_space, first, &purge_tables[tables]);
        if (pd_index(last) != pd_index(first))
            tables += (size_t)unlink_empty_tables(&kernel_space, last, &purge_tables[tables]);
    }

    /* 2. One invalidation for all of them, on every CPU. */
    tlb_invalidate_range(low, (high - low) / PAGE_SIZE, true, &kernel_space.active_cpus,
                         TLB_CAUSE_KERNEL_FREE, tables > 0);
    spin_unlock_irqrestore(&kernel_space.lock, kernel_flags);

    /* 3. Nobody can reach them now: frames, tables, addresses back. Every
     *    table unlinked here was freeable - deferred entries only, all of
     *    them on this list - so it was noted as deferred (kva_count_*). */
    for (size_t i = 0; i < tables; i++)
        purge_frames[frames + i] = purge_tables[i];
    pmm_free_deferred(purge_frames, frames + tables);
    __atomic_sub_fetch(&table_pages, tables, __ATOMIC_RELAXED);
    for (size_t b = 0; b < blocks; b++)
        kva_finish_release(purging[b].va, purging[b].pages);
    __atomic_add_fetch(&purges, 1, __ATOMIC_RELEASE);

    spin_unlock_irqrestore(&purge_lock, purge_flags);
    return frames + tables;
}

size_t vmm_kva_purge(void)
{
    return purge_deferred(true);
}

/*
 * The page allocator is out of pages and some are deferred (pmm.h). Only
 * where no spinlock is held and interrupts are on: the allocation may
 * come from inside this file (a page table, under kernel_space.lock, or
 * during a purge), and a purge must not wait for a lock this CPU holds.
 */
static size_t purge_for_page_allocator(void)
{
    if (!vmm_ready || !interrupts_enabled() || this_cpu_preempt_count() != 0)
        return 0;
    return purge_deferred(true);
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
                                                    : TLB_CAUSE_KERNEL_DEVICE, NULL);
    if (unmapped != (int64_t)pages)
        panic("vmm: kernel block %p (%zu pages): only %ld could be unmapped",
              (void *)va, pages, unmapped);
}

void *vmm_alloc(size_t pages, unsigned flags)
{
    /* Kernel RAM only: no user pages, no "not ours" pages, legal flags. */
    /* Readable, or readable and writable, and nothing else (audit MM-11):
     * the frames are RAM the direct map also maps, writable and write-
     * back - executable here would be code with a writable alias (W^X
     * broken), uncached or write-combining two cache types for one page. */
    if (pages == 0 || pages >= KVA_PAGES || (flags & ~VMM_WRITE) != 0)
        return NULL;

    /* 1. Reserve virtual space: the guard page + the pages. No room:
     *    maybe freed blocks are only waiting for their flush. */
    uintptr_t va = kva_block_reserve(pages, false);
    if (va == 0 && purge_deferred(true) > 0)
        va = kva_block_reserve(pages, false);
    if (va == 0)
        return NULL;

    /* 2. Back each page with a fresh, zeroed physical page. If anything
     *    fails halfway, undo everything: never leave half an allocation. */
    for (size_t i = 0; i < pages; i++) {
        phys_addr_t pa = pmm_alloc_page_zeroed();
        /* Out of pages: the deferred frames first (the page allocator
         * asks for them itself only where it is sure it may; here we
         * know we hold no lock). */
        if (pa == PHYS_NULL && purge_deferred(true) > 0)
            pa = pmm_alloc_page_zeroed();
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
    if (pages > DEFER_BLOCK_MAX_PAGES) {
        /* Too big to hold back: at once, as before (DEFERRED FREES). */
        unmap_block_pages(va, pages, true);
        kva_finish_release(va, pages);
        return;
    }
    bool due = false;
    /* No room means a purge is due (DEFER_PURGE_PAGES leaves room for
     * any deferrable block), so each round makes room - unless another
     * CPU purged meanwhile, which makes room too. */
    while (!defer_block(va, pages, &due))
        purge_deferred(false);
    if (due)
        purge_deferred(false);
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
    /* Never the kernel image: it is kept out of the direct map so that its
     * code has no writable alias, and this must not make one (audit
     * MM-11). */
    const struct boot_info *boot = boot_info();
    phys_addr_t image_first = boot->kernel_physical_base;
    phys_addr_t image_end = image_first + ALIGN_UP((uint64_t)(__kernel_end - __kernel_start),
                                                   PAGE_SIZE);
    if (first < image_end && first + pages * PAGE_SIZE > image_first)
        return NULL;

    for (size_t i = 0; i < pages; i++) {
        unsigned direct_flags;
        uintptr_t direct = first + i * PAGE_SIZE + hhdm_offset;
        if (vmm_query(&kernel_space, direct, NULL, &direct_flags) &&
            cache_type(direct_flags) != cache_type(flags))
            return NULL;
    }

    uintptr_t va = kva_block_reserve(pages, true);
    if (va == 0 && purge_deferred(true) > 0)       /* room once flushed? */
        va = kva_block_reserve(pages, true);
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

void vmm_kva_table_census(uint64_t *tables, uint64_t *empty_tables, struct pmm_stats *pages)
{
    *tables = 0;
    *empty_tables = 0;
    if (!vmm_ready) {
        if (pages != NULL)
            pmm_get_stats(pages);
        return;
    }
    uint64_t lock_flags = spin_lock_irqsave(&kernel_space.lock);
    /* In the same hold (vmm.h): every change of a table between "in use"
     * and "freeable" (counted as free) happens under this lock, with its
     * pmm_note_deferred / pmm_undo_deferred. The lock order is the one
     * vmm_free already uses: kernel_space.lock, then the allocator's. */
    if (pages != NULL)
        pmm_get_stats(pages);
    /* The KVA is 1 GiB, aligned to 1 GiB: exactly one directory page,
     * reached through one top-level and one PDPT entry. */
    uint64_t *pde0;
    if (walk(&kernel_space, KVA_BASE, 2, false, false, &pde0) == 0) {
        for (int i = 0; i < PAGE_TABLE_ENTRIES; i++) {
            uint64_t entry = pde0[i];
            if (!(entry & PTE_PRESENT) || (entry & PTE_HUGE))
                continue;
            /* A freeable table (deferred entries only) is counted as free
             * by the page allocator already: not a table here. */
            if (kva_table_freeable((size_t)i))
                continue;
            (*tables)++;
            if (kva_table_is_empty(table_at(entry)))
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
    stats->kva_deferred_blocks = deferred_count;
    stats->kva_deferred_pages = deferred_pages;
    stats->kva_deferred_frees = deferred_frees;
    stats->kva_purges = __atomic_load_n(&purges, __ATOMIC_ACQUIRE);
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
    else    /* W^X can't be enforced: data pages are executable (audit MM-18) */
        klog_warn("CPU: no NX - data and stacks are executable, W^X is off");

    /* 2. An empty top-level table. */
    kernel_space.pml4 = table_alloc(&kernel_space, false, NULL);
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
        if (!direct_ram_type(r->type))
            continue;
        /* Whole pages only (K828): an entry that starts or ends inside a
         * page shares it with whatever the firmware put next to it - a
         * device's registers, or the kernel image (which must have no
         * writable alias) - and a write-back RAM mapping of that would be
         * wrong. An edge page is mapped only if all of it is RAM in the
         * map. UEFI maps are page-aligned; a BIOS (E820) map may not be. */
        phys_addr_t start = r->base, end = r->base + r->length;
        phys_addr_t from = ALIGN_UP(start, PAGE_SIZE), to = ALIGN_DOWN(end, PAGE_SIZE);
        if (from != start) {
            if (vmm_page_wholly_ram(boot->memory, boot->memory_count, from - PAGE_SIZE))
                from -= PAGE_SIZE;
            else
                klog_warn("vmm: RAM at 0x%lx starts inside a page shared with something "
                          "else; that page is not mapped", start);
        }
        if (to != end) {
            if (vmm_page_wholly_ram(boot->memory, boot->memory_count, to))
                to += PAGE_SIZE;
            else
                klog_warn("vmm: RAM ending at 0x%lx ends inside a page shared with "
                          "something else; that page is not mapped", end);
        }
        if (from < to)
            map_direct_range(from, to, VMM_WRITE);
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
    pmm_set_deferred_flush(purge_for_page_allocator);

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
