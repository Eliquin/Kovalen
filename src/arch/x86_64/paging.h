/*
 * paging.h - the format of x86-64 page tables.
 *
 * HOW VIRTUAL ADDRESSES ARE TRANSLATED
 * A 64-bit virtual address uses only its low 48 bits. They are split into
 * four 9-bit indexes and a 12-bit offset:
 *
 *   bits 47-39  38-30   29-21  20-12  11-0
 *        PML4   PDPT    PD     PT     offset inside the 4 KiB page
 *
 * Each level is a table of 512 entries (512 * 8 bytes = exactly one page).
 * The CPU starts at the PML4 table (its physical address is in CR3), uses
 * the first index to pick an entry, which points to a PDPT table, and so on
 * down to the PT ("page table"), whose entry holds the physical page.
 *
 *     CR3 -> PML4[i4] -> PDPT[i3] -> PD[i2] -> PT[i1] -> physical page + offset
 *
 * A PD entry can also point DIRECTLY to a 2 MiB page (the "PS" bit), which
 * skips the last level: 512 times fewer entries, and fewer TLB misses. We
 * use these "huge pages" for the big direct map of all RAM.
 *
 * Bits 48-63 of a virtual address must all equal bit 47 ("canonical"
 * addresses). So the address space has two halves with a huge gap between:
 *   0x0000000000000000 - 0x00007fffffffffff   lower half: user programs
 *   0xffff800000000000 - 0xffffffffffffffff   upper half: the kernel
 */
#ifndef ARCH_X86_64_PAGING_H
#define ARCH_X86_64_PAGING_H

#include <stdint.h>

/* Bits in a page table entry. */
#define PTE_PRESENT   (1ull << 0)   /* the entry is valid                    */
#define PTE_WRITABLE  (1ull << 1)   /* writes allowed                        */
#define PTE_USER      (1ull << 2)   /* user programs (ring 3) may access     */
#define PTE_PWT       (1ull << 3)   /* cache type selector bit 0 (see PAT)   */
#define PTE_PCD       (1ull << 4)   /* cache type selector bit 1             */
#define PTE_ACCESSED  (1ull << 5)   /* set by the CPU when the page is used  */
#define PTE_DIRTY     (1ull << 6)   /* set by the CPU when it is written     */
#define PTE_HUGE      (1ull << 7)   /* in a PD entry: this is a 2 MiB page   */
#define PTE_GLOBAL    (1ull << 8)   /* keep in TLB across CR3 changes        */
#define PTE_SHARED    (1ull << 9)   /* (ours: bits 9-11 are free for the OS)
                                       the page belongs to a shared memory
                                       object, not to this address space   */
#define PTE_KVA_DEFERRED (1ull << 10) /* (ours, never with PTE_PRESENT) a freed
                                       kernel block's page waiting for the
                                       batched TLB flush: the rest of the
                                       entry still holds its frame (vmm.c,
                                       "DEFERRED FREES")                    */
#define PTE_PARKED    (1ull << 11)  /* (ours, lower half only, never with
                                       PTE_PRESENT) a compressed program
                                       page (K851, vmm.h "PARKED PAGES"):
                                       bits 12-62 hold its pool handle
                                       (PTE_PARK_HANDLE_MASK), or with
                                       PTE_PARK_PENDING its frame          */
#define PTE_PARK_PENDING (1ull << 10) /* (with PTE_PARKED) being compressed:
                                       the entry still holds the frame
                                       (bit 10 alone in the kernel half is
                                       PTE_KVA_DEFERRED: never mixed)      */
#define PTE_NO_COMPRESS (1ull << 52) /* (ours, a present user entry; bits
                                       52-58 are free for the OS) its page
                                       did not compress: not tried again
                                       until it is used                    */
#define PTE_NX        (1ull << 63)  /* "no execute": code can't run here     */

/* Bits 12-51 hold the physical address of the page or next table. */
#define PTE_ADDRESS_MASK 0x000ffffffffff000ull
/* A parked, compressed entry (PTE_PARKED without PTE_PARK_PENDING) holds
 * its pool handle in bits 12-62 (K1771: 51 bits, room for the handle's
 * generation). The entry is never present, and the CPU ignores bits 1-63
 * of a not-present entry (Intel SDM vol. 3, 4.5), so bits 52-62 are ours
 * here: PTE_NO_COMPRESS (bit 52) is only ever in a present entry, and bit
 * 63 (PTE_NX) stays clear. Every read of a compressed entry's handle uses
 * this mask, never PTE_ADDRESS_MASK. */
#define PTE_PARK_HANDLE_MASK 0x7ffffffffffff000ull

#define PAGE_TABLE_ENTRIES 512
#define HUGE_PAGE_SIZE     (2ull * 1024 * 1024)     /* 2 MiB */

/* The table index for each level of a virtual address. */
static inline unsigned pml4_index(uint64_t va) { return (va >> 39) & 0x1FF; }
static inline unsigned pdpt_index(uint64_t va) { return (va >> 30) & 0x1FF; }
static inline unsigned pd_index(uint64_t va)   { return (va >> 21) & 0x1FF; }
static inline unsigned pt_index(uint64_t va)   { return (va >> 12) & 0x1FF; }

/* Is this a valid ("canonical") x86-64 address? */
static inline int is_canonical(uint64_t va)
{
    uint64_t top = va >> 47;            /* bits 47..63 */
    return top == 0 || top == 0x1FFFF;
}

#endif
