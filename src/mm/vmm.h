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

/*
 * An address space = one set of page tables. Every process has its own;
 * the upper (kernel) half is the same in all of them.
 */
struct address_space {
    phys_addr_t     pml4;       /* physical address of the top-level table */
    struct spinlock lock;       /* protects the page tables                */
};

/* Build the kernel's page tables and switch to them. Needs pmm_init(). */
void vmm_init(void);

struct address_space *vmm_kernel_space(void);

/*
 * Map one 4 KiB page: virtual address `va` -> physical page `pa`.
 * Returns 0, -EINVAL (bad/unaligned address or flags), -EEXIST (already
 * mapped), or -ENOMEM (no memory for a new page table).
 */
int vmm_map_page(struct address_space *space, uintptr_t va, phys_addr_t pa,
                 unsigned flags);

/*
 * Remove the mapping of one page. The physical page is NOT freed (the
 * caller owns it); its address is stored in *pa_out if pa_out isn't NULL.
 * Returns 0, -EINVAL or -ENOENT (nothing mapped there).
 */
int vmm_unmap_page(struct address_space *space, uintptr_t va, phys_addr_t *pa_out);

/*
 * Look up how `va` is mapped. Returns false if it isn't. Otherwise fills in
 * the physical address (of that exact byte) and the VMM_ flags.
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

/* Free memory from vmm_alloc. `pages` must be the same number. */
void vmm_free(void *address, size_t pages);

/*
 * Map `size` bytes of PHYSICAL address space starting at `pa` (device
 * registers, ACPI tables) at a new kernel address, with `flags` (normally
 * VMM_UNCACHED, plus VMM_WRITE). Returns the address matching `pa`
 * (keeping its offset within the page), or NULL. vmm_unmap_physical()
 * undoes it with the same address and size; the physical memory is never
 * freed - it isn't ours.
 */
void *vmm_map_physical(phys_addr_t pa, size_t size, unsigned flags);
void  vmm_unmap_physical(void *address, size_t size);

/* Is `va` one of the guard pages (used to explain crashes)? */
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
 *                        VMM_SHARED ones) and all the tables. The space
 *                        must not be active.
 *   vmm_activate()       load it into the CPU (CR3). NULL = kernel space.
 */
struct address_space *vmm_space_create(void);
void vmm_space_destroy(struct address_space *space);
void vmm_activate(struct address_space *space);
struct address_space *vmm_active_space(void);

/* The highest user address + 1: the lower half of the address space. */
#define USER_SPACE_END 0x0000800000000000ull

struct vmm_stats {
    uint64_t kva_total_pages;       /* size of the kernel allocation area  */
    uint64_t kva_used_pages;        /* in use, including guard pages       */
    uint64_t kva_allocations;
    bool     nx_supported;          /* does the CPU support "no execute"?  */
};
void vmm_get_stats(struct vmm_stats *stats);

#endif
