/*
 * vmm.h - the Virtual Memory Manager: page tables and kernel virtual memory.
 *
 * See vmm.c for the full explanation of the memory layout.
 */
#ifndef MM_VMM_H
#define MM_VMM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "mm/memory.h"
#include "sync/spinlock.h"

/* Permission/type flags for a mapping. Combine with |. Without VMM_WRITE a
 * page is read-only; without VMM_EXEC it can't contain running code. */
#define VMM_WRITE         (1u << 0)
#define VMM_EXEC          (1u << 1)
#define VMM_USER          (1u << 2)  /* accessible from user mode (Stage 4) */
#define VMM_WRITE_COMBINE (1u << 3)  /* for the framebuffer: fast writes   */
#define VMM_UNCACHED      (1u << 4)  /* for device registers (Stage 5)     */
#define VMM_SHARED        (1u << 5)  /* the physical page is owned by a
                                        shared memory object: destroying
                                        the address space must NOT free it */
#define VMM_ALL_FLAGS (VMM_WRITE | VMM_EXEC | VMM_USER | VMM_WRITE_COMBINE | \
                       VMM_UNCACHED | VMM_SHARED)
/*
 * Every function here REFUSES (-EINVAL / NULL) flags outside VMM_ALL_FLAGS,
 * VMM_WRITE together with VMM_EXEC (W^X: never writable and executable),
 * and VMM_UNCACHED together with VMM_WRITE_COMBINE.
 */

/*
 * An address space = one set of page tables. Every process has its own;
 * the upper (kernel) half is the same in all of them.
 */
/*
 * Who pays for a program's page tables (audit MM-3). Before, they came
 * straight from the page allocator, promised by nobody: a program with
 * thousands of one-page mappings far apart made tens of MiB of tables
 * outside every limit (its own, its resource group's, the machine's
 * promises, the kernel's reserve). Now each table of a user half is
 * charged to the account set on its space when made, and given back when
 * freed. Both may run with the space's lock held and interrupts off (a
 * failed walk gives back the tables it made before unlocking): neither
 * may sleep, allocate or take a lock, and they may run on two CPUs at once
 * (atomic counts). charge returns 0, -ENOMEM (the machine can't promise
 * or hold it: the fault's out-of-memory handling may end another program)
 * or -EDQUOT (the account's own limit: only the program that touched it
 * is ended, as for a refused promise on touch); the mapping fails with it.
 */
struct vmm_table_account {
    int  (*charge)(struct vmm_table_account *account);
    void (*uncharge)(struct vmm_table_account *account, size_t tables);
};

struct address_space {
    phys_addr_t     pml4;       /* physical address of the top-level table */
    /* Charged for each table of the lower half but the top one (NULL: no
     * one; the kernel's space and spaces made for tests). */
    struct vmm_table_account *account;
    struct spinlock lock;       /* protects the LOWER half's tables        */
    /* The CPUs that have it loaded in CR3 (bit = CPU index): the ones that
     * may cache its translations, so a TLB shootdown for its lower half
     * goes to them (arch/x86_64/tlb.h). Changed only by vmm_activate. */
    volatile uint64_t active_cpus;
};
/*
 * LOCKING: the upper (kernel) half's tables are shared by all address
 * spaces and are protected by the KERNEL space's lock, whichever space a
 * call names. The functions below choose the lock by the address; callers
 * never need to think about it.
 *
 * FROZEN KERNEL HALF: after vmm_init(), mapping or unmapping a kernel-half
 * address outside the kernel virtual area (vmm_alloc's area) is refused
 * with -EPERM - the kernel image and the direct map can't be changed.
 */

/* Set who pays for the space's lower-half tables from now on. Set once,
 * right after vmm_space_create, before anything is mapped in it. */
void vmm_space_set_account(struct address_space *space, struct vmm_table_account *account);

/* Build the kernel's page tables and switch to them. Needs pmm_init(). */
void vmm_init(void);
/* Has vmm_init() finished (our tables active, vmm_alloc usable)? */
bool vmm_is_ready(void);

struct address_space *vmm_kernel_space(void);

/*
 * Map one 4 KiB page: virtual address `va` -> physical page `pa`.
 * Returns 0, -EINVAL (bad space, unaligned/non-canonical address, illegal
 * flags, user page in the kernel half or the other way round), -EPERM
 * (frozen kernel address), -EEXIST (already mapped, or inside a huge
 * page), -ENOMEM (no memory for a new page table) or -EDQUOT (the
 * space's account refused a new table: its own limit). On failure nothing
 * has changed: page tables created on the way are freed again.
 */
int vmm_map_page(struct address_space *space, uintptr_t va, phys_addr_t pa,
                 unsigned flags);

/*
 * Remove the mapping of one page. The physical page is NOT freed (the
 * caller owns it); its address is stored in *pa_out if pa_out isn't NULL.
 * Returns 0, -EINVAL (bad space or address, or part of a huge page),
 * -EPERM (frozen kernel address) or -ENOENT (nothing mapped there).
 */
int vmm_unmap_page(struct address_space *space, uintptr_t va, phys_addr_t *pa_out);

/*
 * Look up how `va` is mapped. Returns false if it isn't (or `space` is
 * NULL). Otherwise fills in the physical address (of that exact byte) and
 * the VMM_ flags. Works for 4 KiB, 2 MiB and 1 GiB pages. Takes a lock:
 * not for crash reports.
 */
bool vmm_query(struct address_space *space, uintptr_t va,
               phys_addr_t *pa_out, unsigned *flags_out);

/*
 * Allocate `pages` pages of kernel memory, mapped at a fresh virtual
 * address, filled with zeros. An unmapped GUARD PAGE is kept in front of
 * every allocation, so running off the end of one (or off the bottom of a
 * stack) causes an immediate page fault instead of silent corruption.
 * The physical pages don't need to be next to each other.
 * Returns NULL if pages is 0 or memory runs out.
 */
void *vmm_alloc(size_t pages, unsigned flags);

/* Free memory from vmm_alloc. `pages` must be the same number. Anything
 * else (wrong size, double free, a vmm_map_physical address) panics.
 * From the moment it returns, touching the block faults on this CPU; on
 * the others, once the batched TLB flush has run (vmm.c, "DEFERRED
 * FREES": until then they may still read the old contents through a
 * translation they cached). Its address and its pages are reused only
 * after that flush. */
void vmm_free(void *address, size_t pages);

/* Run the batched flush of freed blocks now (vmm.c, "DEFERRED FREES"):
 * afterwards no CPU can reach any block freed before the call. Returns
 * the number of pages given back. For tests, and for code that must be
 * sure (it costs one shootdown when anything was waiting). */
size_t vmm_kva_purge(void);

/*
 * Map `size` bytes of PHYSICAL address space starting at `pa` (device
 * registers, ACPI tables) at a new kernel address, with `flags` (normally
 * VMM_UNCACHED, plus VMM_WRITE). Returns the address matching `pa`
 * (keeping its offset within the page), or NULL: illegal flags (also
 * VMM_EXEC, VMM_USER, VMM_SHARED), an empty or impossible range, no
 * address space left, or RAM that the direct map already caches another
 * way (one physical page must never have two cache types).
 * vmm_unmap_physical() undoes it with EXACTLY the returned address and
 * the same size; anything else (another size, a double unmap, a
 * vmm_alloc block) panics. The physical memory is never freed: not ours.
 */
void *vmm_map_physical(phys_addr_t pa, size_t size, unsigned flags);
void  vmm_unmap_physical(void *address, size_t size);

/* Why vmm_free / vmm_unmap_physical would refuse (and panic). The check
 * functions let tests exercise the validation without the panic; they
 * change nothing. */
enum vmm_free_status {
    VMM_FREE_OK = 0,
    VMM_FREE_OUTSIDE,           /* not in the area, unaligned, or empty     */
    VMM_FREE_NOT_A_BLOCK,       /* no block starts here (double free?)      */
    VMM_FREE_WRONG_SIZE,        /* the block is bigger or smaller           */
    VMM_FREE_WRONG_KIND,        /* RAM block vs device mapping mixed up     */
};
enum vmm_free_status vmm_check_free(void *address, size_t pages);
enum vmm_free_status vmm_check_unmap_physical(void *address, size_t size);
const char *vmm_free_status_name(enum vmm_free_status status);

/* Is `va` one of the guard pages (used to explain crashes)? Best effort:
 * reads without a lock (a crash may hold it), so the answer may be just
 * outdated. Never use it for decisions. */
bool vmm_is_guard_page(uintptr_t va);
/* Is `va` in the kernel allocation area (vmm_alloc: heap blocks, thread
 * stacks, the back buffer)? Also for crash reports. */
bool vmm_in_kernel_area(uintptr_t va);

/*
 * Process address spaces.
 *
 *   vmm_space_create()   new page tables: empty lower half, kernel upper
 *                        half shared with everyone. NULL if out of memory.
 *   vmm_space_destroy()  free every page mapped in the lower half (except
 *                        VMM_SHARED ones), all the tables, and `space`
 *                        itself. NULL is allowed (does nothing). The
 *                        caller guarantees nobody can reach the space any
 *                        more: it is not active (checked: panic), no thread
 *                        runs in it, and no other code holds a pointer to
 *                        it - destroy takes no lock. The kernel half is
 *                        shared and never touched.
 *   vmm_activate()       load it into the CPU (CR3). NULL = kernel space.
 */
struct address_space *vmm_space_create(void);
void vmm_space_destroy(struct address_space *space);

/* Is every byte of the page at `page` RAM in the firmware's memory map
 * (usable, bootloader, ACPI)? The direct map maps an entry's edge page
 * only then (K828). Exposed for the tests. */
struct boot_memory_region;
bool vmm_page_wholly_ram(const struct boot_memory_region *map, size_t count,
                         phys_addr_t page);
void vmm_activate(struct address_space *space);
/* The space loaded on THIS CPU (call with interrupts off or preemption
 * disabled to be sure the answer is about the CPU you are still on). */
struct address_space *vmm_active_space(void);

/*
 * Unmap pages [va, va + pages * 4 KiB) of `space` - all at once, with one
 * TLB invalidation (and so at most one cross-CPU shootdown) per batch
 * instead of one per page. Pages that aren't mapped are skipped. For each
 * page that was, `release(pa, context)` is called (if not NULL) AFTER the
 * invalidation, when the frame may be reused. Returns how many pages were
 * unmapped, or -EINVAL / -EPERM like vmm_unmap_page.
 */
int64_t vmm_unmap_range(struct address_space *space, uintptr_t va, size_t pages,
                        void (*release)(phys_addr_t pa, void *context), void *context);

/*
 * PROGRAM MEMORY ON DEMAND (proc/process_memory.c, mm/page_cache.c)
 * The calls below change the pages of one PROCESS address space (lower
 * half only) that are already mapped, for the page-fault handler and the
 * page cache: report what each page was, replace a page for copy-on-write,
 * change permissions, collect the dirty bits the CPU set. Each changes an
 * entry atomically (the CPU may be setting its dirty bit at that moment
 * on another processor) and invalidates the TLB of every CPU that may
 * cache it before returning or reporting, so a reported frame is no
 * longer reachable through this space and may be freed.
 */
struct vmm_page_info {
    uintptr_t   va;
    phys_addr_t pa;
    unsigned    flags;          /* VMM_ flags the entry had                 */
    bool        dirty;          /* the CPU had marked it written            */
};
typedef void (*vmm_page_fn)(const struct vmm_page_info *page, void *context);

/* vmm_unmap_range, telling `each` everything about every page unmapped
 * (after the invalidation, outside the lock). */
int64_t vmm_unmap_range_each(struct address_space *space, uintptr_t va, size_t pages,
                             vmm_page_fn each, void *context);
/* Unmap user page `va` only if it maps frame `expected`: 0 (and whether
 * it was dirty), -ENOENT (not mapped, or another frame), -EINVAL. */
/*
 * BATCHED UNMAPS (K830): vmm_unmap_if_batched clears the entry like
 * vmm_unmap_if but leaves the TLB alone, noting in `batch` which CPUs had
 * the space loaded; vmm_unmap_batch_flush then makes every one of them
 * forget everything, once, for the whole batch. Until that returned the
 * caller must neither free nor reuse the frames, nor let the pages be
 * mapped again (a CPU could read the old frame through a stale entry
 * while the new one is written). Meant for CLEAN pages: an entry the CPU
 * had not marked dirty can't be written through a stale translation (a
 * write must set the dirty bit, which walks the tables and faults).
 * Page tables an unmap leaves empty are unlinked at once and freed by the
 * flush, after every CPU forgot its cached walks through them (K843: they
 * used to stay in place, charged to the program, until a later unmap of
 * the range or its end); their charge goes back at once (the space is
 * alive then). An unmap that finds the list full flushes first - an early
 * flush is always allowed. Start a batch zeroed ({ 0 }). */
#define VMM_BATCH_TABLES 24
struct vmm_unmap_batch {
    uint64_t    cpus;           /* had one of the spaces loaded            */
    size_t      pages;          /* entries cleared since the last flush    */
    size_t      table_count;    /* emptied tables waiting for the flush    */
    phys_addr_t tables[VMM_BATCH_TABLES];
};
int  vmm_unmap_if_batched(struct address_space *space, uintptr_t va, phys_addr_t expected,
                          bool *dirty_out, struct vmm_unmap_batch *batch);
void vmm_unmap_batch_flush(struct vmm_unmap_batch *batch);
/*
 * K845: was the user page at `va` (if it still maps `expected`) used since
 * this was last asked? Reads and clears the entry's accessed bit: 1 used,
 * 0 not, -ENOENT not mapped there (or another page), -EINVAL a bad
 * request. A cleared bit joins `batch` (flushed by vmm_unmap_batch_flush):
 * until then a CPU holding the translation uses the page without marking
 * it again, so the next question would wrongly answer "not used" - the
 * flush makes every CPU look the entry up afresh. (Linux on x86 skips
 * that flush and accepts the wrong guesses; reclaim here flushes in
 * batches anyway, so it costs one more page in a flush it makes.)
 */
int vmm_test_clear_accessed(struct address_space *space, uintptr_t va, phys_addr_t expected,
                            struct vmm_unmap_batch *batch);
int vmm_unmap_if(struct address_space *space, uintptr_t va, phys_addr_t expected,
                 bool *dirty_out);
/* Make user page `va`, which must map `expected`, map `pa` with `flags`
 * instead (copy-on-write): 0, -ENOENT (it no longer maps `expected`),
 * -EINVAL. */
int vmm_replace_page(struct address_space *space, uintptr_t va, phys_addr_t expected,
                     phys_addr_t pa, unsigned flags, bool *dirty_out);
/*
 * PARKED PAGES (K851, docs/COMPRESSED_MEMORY.md). A private program page
 * may be compressed: its entry is "parked" (not present, PTE_PARKED,
 * arch/x86_64/paging.h). While it is being compressed the entry is
 * "pending" and still holds the frame; once stored it holds the pool
 * handle (mm/compressed.h) and the frame is free. Every change is made
 * under the space's lock with an atomic exchange, so a fault, the
 * compressor and an unmap always agree who owns the frame or the handle.
 * Unmapping a range (vmm_unmap_range...) and destroying the space free
 * what parked entries hold.
 */
struct vmm_parked_page {
    uintptr_t   va;
    phys_addr_t frame;
};
/* Walk user pages [va, va + pages): a private, present, program-visible
 * page used since the last walk (accessed bit) has the bit cleared; one
 * not used is parked pending (if `park`, and it wasn't marked as not
 * compressing) and listed in `out`, until `max` are. Both join `batch`:
 * flush it before reading a parked frame (a CPU might still write it
 * through a stale translation) - the pages can't be touched meanwhile, a
 * fault on a pending entry takes the frame back. *next: where to go on.
 * Returns how many were parked, or -EINVAL. */
int64_t vmm_park_scan(struct address_space *space, uintptr_t va, size_t pages, bool park,
                      struct vmm_unmap_batch *batch, struct vmm_parked_page *out, size_t max,
                      uintptr_t *next);
/* Pending `frame` at `va` becomes compressed `handle`: 0, or -ENOENT (the
 * entry changed: a fault took the frame back, or the range went). */
int vmm_park_finish(struct address_space *space, uintptr_t va, phys_addr_t frame, uint64_t handle);
/* Pending `frame` at `va` is mapped again with `flags` (VMM_USER at
 * least), marked as not compressing if `no_compress`: 0, or -ENOENT. */
int vmm_park_restore(struct address_space *space, uintptr_t va, phys_addr_t frame,
                     unsigned flags, bool no_compress);
enum vmm_park_state {
    VMM_NOT_PARKED,
    VMM_PARKED_PENDING,         /* *value: the frame                       */
    VMM_PARKED_COMPRESSED,      /* *value: the handle                      */
};
enum vmm_park_state vmm_park_state(struct address_space *space, uintptr_t va, uint64_t *value);
/* Compressed `handle` at `va`: `fill(handle, page)` fills frame `fresh`
 * (through the direct map) under the space's lock and, if it returns 0,
 * the page is mapped there with `flags` - the caller then frees the
 * handle. Returns 0, fill's error (the entry stays parked), or -ENOENT
 * (it changed: `fresh` is still the caller's). */
int vmm_unpark_compressed(struct address_space *space, uintptr_t va, uint64_t handle,
                          phys_addr_t fresh, unsigned flags,
                          int (*fill)(uint64_t handle, void *page));
/* vmm_unmap_range, and how many compressed pages it freed (their handles
 * go back to the pool; a pending page is reported as a mapped one). */
int64_t vmm_unmap_range_counted(struct address_space *space, uintptr_t va, size_t pages,
                                void (*release)(phys_addr_t pa, void *context), void *context,
                                size_t *compressed_freed);

/* Set the permissions (VMM_WRITE, VMM_EXEC, VMM_USER only) of every
 * mapped user page in the range: `shared_flags` for VMM_SHARED pages
 * (frames owned by shared memory or the page cache), `flags` for the
 * others. Without VMM_USER a page stays mapped (its contents kept) but no
 * program access is allowed. Returns how many pages changed, or -EINVAL. */
int64_t vmm_protect_range(struct address_space *space, uintptr_t va, size_t pages,
                          unsigned flags, unsigned shared_flags);
/* Clear the dirty bit of every mapped user page in the range that has it,
 * and report those pages to `each` (after the invalidation). Returns how
 * many, or -EINVAL. */
int64_t vmm_harvest_dirty(struct address_space *space, uintptr_t va, size_t pages,
                          vmm_page_fn each, void *context);

/* ----------------------------------------------------------- several CPUs -- */

/* For starting the other CPUs (smp.c): the kernel's top-level table, and
 * whether NX is in use (EFER.NXE must be on before loading it). */
phys_addr_t vmm_kernel_cr3(void);
bool        vmm_nx_supported(void);

/* A starting CPU, on the kernel's page tables: the same paging features
 * as the boot CPU (PAT, write protection, global pages), clean TLB. */
void vmm_init_cpu(void);

/* If THIS CPU has `space` loaded, switch to the kernel's (smp.c, for a
 * space about to be destroyed). */
void vmm_leave_space(const void *space);

/*
 * The level-1 page tables of the kernel allocation area (KVA) that exist
 * right now, and how many of them map nothing at all. Empty ones are freed
 * as soon as they empty (vmm.c, unlink_empty_tables), so `empty_tables`
 * is always 0 unless that is broken. How many tables exist depends on
 * WHERE the live blocks happen to lie (one per 2 MiB stretch in use), not
 * on how much is allocated: leak tests count these pages as in use, not
 * as lost (mm/leakcheck.h).
 *
 * `pages` (may be NULL): the page allocator's statistics, read in the SAME
 * hold of the kernel area's lock (K450). A table whose last block is freed
 * stops being a table here and is counted as free by the page allocator
 * at once (vmm.c, WHAT EACH KVA TABLE HOLDS) - both under that lock. Read
 * apart, a vmm_free between the two readings left that page out of both:
 * mm_stress once saw "tables 7/6, free pages equal" for a page nobody lost.
 */
struct pmm_stats;
void vmm_kva_table_census(uint64_t *tables, uint64_t *empty_tables, struct pmm_stats *pages);

/* Pages holding programs' page tables (their top-level tables and all of
 * their lower half), now (K222): the leak checks count them as in use. */
uint64_t vmm_user_table_pages(void);

/* The highest user address + 1: the lower half of the address space. */
#define USER_SPACE_END 0x0000800000000000ull

struct vmm_stats {
    uint64_t kva_total_pages;       /* size of the kernel allocation area  */
    uint64_t kva_used_pages;        /* in use, including guard pages       */
    uint64_t kva_allocations;       /* blocks, device mappings included    */
    uint64_t kva_device_mappings;   /* of those: vmm_map_physical blocks   */
    uint64_t kva_deferred_blocks;   /* freed, waiting for the batched TLB
                                       flush (not in kva_allocations, still
                                       in kva_used_pages)                  */
    uint64_t kva_deferred_pages;    /* their pages                         */
    uint64_t kva_deferred_frees;    /* blocks ever freed that way          */
    uint64_t kva_purges;            /* batched flushes done                */
    uint64_t table_pages;           /* pages holding page tables, all spaces */
    bool     nx_supported;          /* does the CPU support "no execute"?  */
    bool     pat_supported;         /* own cache types (write-combining)?  */
    bool     global_pages;          /* kernel TLB entries kept on switch?  */
};
void vmm_get_stats(struct vmm_stats *stats);

#endif
