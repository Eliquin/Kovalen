/*
 * kheap.c - the kernel heap.
 *
 * TWO KINDS OF ALLOCATION
 *
 * 1. SMALL (up to 1024 bytes): a "slab allocator".
 *    Most kernel objects are small and come in a few sizes. So we round
 *    every request up to a "size class" - 16, 32, 64, 128, 256, 512 or
 *    1024 bytes - and give each class its own pages ("slabs"). A slab is
 *    one 4 KiB page from the page allocator, cut into equal slots (layout
 *    in kheap_internal.h). Free slots are chained into a list (each free
 *    slot holds a pointer to the next), so allocating and freeing take a
 *    few instructions: no searching, no fragmentation inside a class.
 *    To find a slot's header when freeing, round the pointer DOWN to its
 *    page boundary - the header is always at the start of the page.
 *
 * 2. LARGE (over 1024 bytes): whole pages from vmm_alloc(), which puts an
 *    unmapped guard page in front of each block. The heap's REGISTRY (a
 *    hash table, below) records every live large block: its address, its
 *    page count and the size asked for.
 *
 * WHAT IS TRUSTED - AND WHAT ISN'T
 * A buffer overrun or a use-after-free can write anything into memory the
 * heap hands out, and into the bytes just before it. So the heap never
 * acts on a value from such memory without first proving it sane:
 *
 *  - A slab header is used only after slab_problem() accepted it: magic,
 *    class index in range, slot size and capacity matching the class,
 *    a SEAL (hash over the fixed fields and the header's own address),
 *    free count matching the allocation bitmap, free-list head pointing
 *    to a free slot of this slab. Nothing is divided by slot_size or
 *    indexed by class_index before that.
 *  - The page under a slab pointer must be an ALLOCATED page of the page
 *    allocator: a pointer into anything else isn't a slab, whatever it
 *    contains.
 *  - Every free-list link is checked before it is followed: inside the
 *    same slab, at a slot boundary, at a slot marked free. (The poison
 *    can't cover the 8 bytes holding the link; this check does.)
 *  - Large blocks: the registry is authoritative. The header in the block
 *    is compared with it; a mismatch means damage -> panic.
 *  - Any inconsistency -> panic, naming the address and what was wrong:
 *    a heap that keeps going after corruption spreads it.
 *
 * MORE SAFETY CHECKS (cheap enough to always keep on)
 *  - Allocation bitmap per slab: double frees and pointers into the middle
 *    of a slot are caught.
 *  - Poisoning: freed slots are filled with 0x6B; when a slot is handed
 *    out again the poison must be intact, else someone wrote to memory
 *    after freeing it ("use after free").
 *  - Running off the end of a large block hits the next guard page.
 *  - kheap_check_consistency() walks EVERYTHING: every slab, every free
 *    list, every poison byte, every large block against the registry.
 *
 * LOCKING AND CONTEXT
 *  - One lock (heap_lock) covers EVERYTHING the heap does with its data,
 *    including finding and validating the slab or record of a pointer:
 *    so a slab can never be released while another kfree/ksize/kmalloc
 *    is still looking at it (also true with several CPUs).
 *  - It is taken with interrupts off (spin_lock_irqsave), so on one CPU no
 *    interrupt can run in the middle of a heap operation: kmalloc and
 *    kfree MAY be used from interrupt handlers.
 *  - Lock order: heap_lock -> the VMM's locks -> the PMM's lock. The VMM
 *    and PMM never call the heap while holding theirs.
 *  - With several CPUs this single lock stays correct, just not fast;
 *    per-CPU caches would be the next step if profiling ever asks for it.
 *
 * BOOT ORDER
 * The heap needs the page allocator (slabs) AND the VMM's kernel area
 * (large blocks, the registry): kheap_init() refuses to run before
 * vmm_init() has finished, and kmalloc() refuses to run before
 * kheap_init(). Both are boot-order bugs, reported as such.
 */
#include <stdint.h>
#include <stdbool.h>
#include "mm/kheap.h"
#include "mm/kheap_internal.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "arch/x86_64/probe.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "sync/spinlock.h"

/* ---------------------------------------------------------- size classes -- */

#define CLASS_COUNT     KHEAP_CLASS_COUNT
#define SMALLEST_CLASS  16
#define LARGEST_CLASS   1024
static const uint32_t class_sizes[] = { 16, 32, 64, 128, 256, 512, 1024 };
STATIC_ASSERT(sizeof class_sizes / sizeof class_sizes[0] == CLASS_COUNT,
              "class_sizes[] and KHEAP_CLASS_COUNT disagree");
STATIC_ASSERT(sizeof(struct slab) <= SLAB_HEADER_SIZE, "slab header too big");
STATIC_ASSERT((PAGE_SIZE - SLAB_HEADER_SIZE) / SMALLEST_CLASS <= 256,
              "the allocated[] bitmap is too small");
STATIC_ASSERT(sizeof(struct large_header) <= LARGE_HEADER_SIZE, "large header too big");
STATIC_ASSERT(LARGE_HEADER_SIZE % 16 == 0, "large blocks must stay 16-byte aligned");
STATIC_ASSERT(LARGEST_CLASS <= UINT16_MAX, "requested[] holds sizes in 16 bits");

/* The largest request served at all: half the kernel area. Anything near
 * that is a bug (or an attack) - refused before any arithmetic on it. */
#define LARGE_MAX ((size_t)512 << 20)

/* Where the slots of a class start and how many fit (from kheap_init). */
struct class_layout {
    uint32_t capacity;
    uint32_t first_slot;
};
static struct class_layout layouts[CLASS_COUNT];

struct size_class {
    struct slab *partial;       /* slabs that have at least one free slot */
    struct slab *empty_cache;   /* one completely free slab kept for reuse */
};

static struct size_class classes[CLASS_COUNT];
static struct slab *all_slabs;  /* every slab, any state */
static struct spinlock heap_lock = SPINLOCK_INIT("kheap");
static bool initialized;

/* Statistics (protected by heap_lock). See kheap.h for their meanings. */
static uint64_t live_allocations, live_bytes, live_requested, slab_pages, large_pages;
static uint64_t peak_bytes;
static uint64_t failed_allocations;
static uint64_t class_live[CLASS_COUNT];
static uint64_t large_live;
static uint64_t registry_pages;

/*
 * LARGE BLOCKS KEPT FOR REUSE (PLAN.md K254)
 * Freeing a large block unmaps it (vmm_free), and unmapping kernel memory
 * means a TLB shootdown: every other processor is told. Some large blocks
 * come and go many times a second - ACPI's interpreter allocates one for
 * each method it runs (the battery, the thermal zones: the System Monitor
 * asks every second), the hardware-information call one per answer - so
 * an idle machine kept interrupting its sleeping processors for nothing.
 * A few freed blocks of up to KEPT_MAX_PAGES pages (the largest answer of
 * that call, the PCI list, is 9) therefore stay mapped here, at most
 * KEPT_TOTAL_PAGES in all, and a request of exactly that many pages takes
 * one back. When no slot or room is left, the slot after the last one
 * replaced goes (round robin), so the sizes in use now win over old ones.
 *
 * What is kept is checked like a free slab slot: the block is filled with
 * poison when it is freed, and the poison must be intact when it is
 * handed out again or the heap is checked (else: use-after-free, panic).
 * Handed out, it is zeroed, as vmm_alloc's fresh pages are. Its guard
 * page stays in front of it. What is lost: a use-after-free READ of a
 * kept block finds poison instead of faulting. kheap_trim() (leak tests,
 * kheap.h) gives every kept block back.
 */
#define KEPT_SLOTS       12
#define KEPT_MAX_PAGES   16             /* blocks up to 64 KiB           */
#define KEPT_TOTAL_PAGES 64             /* 256 KiB at most               */
static struct {
    uintptr_t base;                     /* 0: a free slot                */
    uint64_t  pages;                    /* 0 (with a base): being filled */
} kept[KEPT_SLOTS];
static uint64_t kept_pages;             /* heap_lock                     */
static int kept_next_victim;            /* heap_lock                     */

/* After live_bytes went up (heap_lock held). */
static inline void note_peak(void)
{
    if (live_bytes > peak_bytes)
        peak_bytes = live_bytes;
}

static void count_failure(void)
{
    uint64_t flags = spin_lock_irqsave(&heap_lock);
    failed_allocations++;
    spin_unlock_irqrestore(&heap_lock, flags);
}

/* A cheap 64-bit mixer (from splitmix64): seals and hashing. */
static inline uint64_t mix64(uint64_t x)
{
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    x ^= x >> 31;
    return x;
}

/* Set bits in a 64-bit word, without the compiler's popcount helper
 * (the kernel has no libgcc). */
static inline unsigned count_ones(uint64_t x)
{
    x = x - ((x >> 1) & 0x5555555555555555ull);
    x = (x & 0x3333333333333333ull) + ((x >> 2) & 0x3333333333333333ull);
    x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0Full;
    return (unsigned)((x * 0x0101010101010101ull) >> 56);
}

static int class_for_size(size_t size)
{
    for (int i = 0; i < CLASS_COUNT; i++) {
        if (size <= class_sizes[i])
            return i;
    }
    return -1;
}

/* Is `p` an address in the direct map (where slab pages live)? */
static inline bool in_direct_map(uintptr_t p)
{
    return p >= hhdm_offset && p - hhdm_offset < PMM_PHYS_LIMIT;
}

/* ------------------------------------------------------- slab headers -- */

static uint64_t slab_seal(const struct slab *s)
{
    uint64_t h = mix64((uintptr_t)s ^ SLAB_MAGIC);
    h = mix64(h ^ ((uint64_t)s->class_index << 32 | s->slot_size));
    h = mix64(h ^ ((uint64_t)s->capacity << 32 | s->first_slot));
    return h;
}

static inline uint8_t *slot_address(const struct slab *s, uint32_t index)
{
    return (uint8_t *)s + s->first_slot + (uint64_t)index * s->slot_size;
}

static inline bool slot_allocated(const struct slab *s, uint32_t index)
{
    return (s->allocated[index / 64] >> (index % 64)) & 1;
}

/*
 * Which slot of (an already validated) slab `s` starts exactly at `p`?
 * False if `p` is outside the slots or not at a slot boundary.
 */
static bool slot_index(const struct slab *s, uintptr_t p, uint32_t *index)
{
    uintptr_t first = (uintptr_t)s + s->first_slot;
    if (p < first)
        return false;
    uint64_t offset = p - first;
    if (offset % s->slot_size != 0 || offset / s->slot_size >= s->capacity)
        return false;
    *index = (uint32_t)(offset / s->slot_size);
    return true;
}

/*
 * Is this slab header intact? NULL if so, otherwise what is wrong. Checks
 * run in an order where each only uses fields the previous ones proved:
 * nothing is divided by slot_size or indexed by class_index unchecked.
 * Called with heap_lock held, on a page known to be mapped.
 */
static const char *slab_problem(const struct slab *s)
{
    if (s->magic != SLAB_MAGIC)
        return "the slab's magic number is gone";
    if (s->class_index >= CLASS_COUNT)
        return "the slab's size class is out of range";
    const struct class_layout *l = &layouts[s->class_index];
    if (s->slot_size != class_sizes[s->class_index] || s->capacity != l->capacity ||
        s->first_slot != l->first_slot)
        return "the slab's slot size or capacity doesn't match its class";
    if (s->seal != slab_seal(s))
        return "the slab header's seal doesn't match (header overwritten)";
    if (s->free_count > s->capacity)
        return "the slab claims more free slots than it has";

    /* No bits past the last slot; the set bits plus the free count must
     * add up to the capacity. */
    unsigned used = 0;
    for (uint32_t w = 0; w < 4; w++) {
        uint32_t base = w * 64;
        uint64_t real = base >= s->capacity        ? 0
                      : s->capacity - base >= 64   ? ~0ull
                      : (1ull << (s->capacity - base)) - 1;
        if (s->allocated[w] & ~real)
            return "the slab's allocation bitmap marks slots that don't exist";
        used += count_ones(s->allocated[w]);
    }
    if (used + s->free_count != s->capacity)
        return "the slab's free count disagrees with its allocation bitmap";

    if ((s->free_list == NULL) != (s->free_count == 0))
        return "the slab's free list disagrees with its free count";
    if (s->free_list != NULL) {
        uint32_t index;
        if (!slot_index(s, (uintptr_t)s->free_list, &index) || slot_allocated(s, index))
            return "the slab's free list starts at an invalid or allocated slot";
    }
    return NULL;
}

/* ------------------------------------------------------------ slab lists -- */

static void partial_remove(struct size_class *c, struct slab *s)
{
    if (s->prev)
        s->prev->next = s->next;
    else
        c->partial = s->next;
    if (s->next)
        s->next->prev = s->prev;
    s->next = s->prev = NULL;
}

static void partial_push(struct size_class *c, struct slab *s)
{
    s->prev = NULL;
    s->next = c->partial;
    if (c->partial)
        c->partial->prev = s;
    c->partial = s;
}

static void all_remove(struct slab *s)
{
    if (s->all_prev)
        s->all_prev->all_next = s->all_next;
    else
        all_slabs = s->all_next;
    if (s->all_next)
        s->all_next->all_prev = s->all_prev;
    s->all_next = s->all_prev = NULL;
}

static void all_push(struct slab *s)
{
    s->all_prev = NULL;
    s->all_next = all_slabs;
    if (all_slabs)
        all_slabs->all_prev = s;
    all_slabs = s;
}

/* ------------------------------------------------------------ poisoning -- */

/* Poison a free slot, except its first 8 bytes (the free-list link; that
 * one is checked by next_free_slot instead). */
static void poison_slot(uint8_t *slot, uint32_t size)
{
    memset(slot + sizeof(void *), POISON_BYTE, size - sizeof(void *));
}

/* First damaged byte of a free slot's poison, or -1 if intact. */
static int poison_damage(const struct slab *s, const uint8_t *slot)
{
    for (uint32_t i = sizeof(void *); i < s->slot_size; i++) {
        if (slot[i] != POISON_BYTE)
            return (int)i;
    }
    return -1;
}

/* Is a kept large block (LARGE BLOCKS KEPT FOR REUSE) as it was left:
 * its header marked kept, everything after it poison? If not, *bad gets
 * the offset of the first damaged byte. */
static bool kept_intact(uintptr_t base, uint64_t pages, size_t *bad)
{
    const struct large_header *h = (const struct large_header *)base;
    if (h->magic != LARGE_KEPT_MAGIC || h->pages != pages) {
        *bad = 0;
        return false;
    }
    /* A word at a time (up to 64 KiB); the header size keeps it aligned. */
    const uint64_t poison = 0x0101010101010101ull * POISON_BYTE;
    const uint64_t *w = (const uint64_t *)base;
    for (size_t i = LARGE_HEADER_SIZE / 8; i < pages * PAGE_SIZE / 8; i++) {
        if (w[i] != poison) {
            const uint8_t *b = (const uint8_t *)&w[i];
            size_t k = 0;
            while (k < 7 && b[k] == POISON_BYTE)
                k++;
            *bad = i * 8 + k;
            return false;
        }
    }
    return true;
}

/* Take a kept block of exactly `pages` pages, checked and zeroed; NULL
 * if there is none. */
static uint8_t *kept_take(uint64_t pages)
{
    uintptr_t base = 0;
    uint64_t flags = spin_lock_irqsave(&heap_lock);
    for (int i = 0; i < KEPT_SLOTS && base == 0; i++) {
        if (kept[i].base != 0 && kept[i].pages == pages) {
            base = kept[i].base;
            kept[i].base = 0;
            kept[i].pages = 0;
            kept_pages -= pages;
        }
    }
    spin_unlock_irqrestore(&heap_lock, flags);
    if (base == 0)
        return NULL;
    size_t bad;
    if (!kept_intact(base, pages, &bad))
        panic("kheap: large block %p was modified after being freed "
              "(use-after-free; byte %zu of %lu pages)", (void *)base, bad, pages);
    memset((void *)base, 0, pages * PAGE_SIZE);
    return (uint8_t *)base;
}

/* A large block was freed (out of the registry already): keep it for
 * reuse if it is small enough (making room by giving back an older one
 * if need be), else unmap it. */
static void release_large(uintptr_t base, uint64_t pages)
{
    int slot = -1;
    uintptr_t victim = 0;
    uint64_t victim_pages = 0;
    if (pages <= KEPT_MAX_PAGES) {
        uint64_t flags = spin_lock_irqsave(&heap_lock);
        if (kept_pages + pages <= KEPT_TOTAL_PAGES)
            for (int i = 0; i < KEPT_SLOTS && slot < 0; i++)
                if (kept[i].base == 0)
                    slot = i;
        /* No free slot or no room: replace a ready one that makes room. */
        for (int k = 0; k < KEPT_SLOTS && slot < 0; k++) {
            int i = (kept_next_victim + k) % KEPT_SLOTS;
            if (kept[i].base != 0 && kept[i].pages != 0 &&
                kept_pages - kept[i].pages + pages <= KEPT_TOTAL_PAGES) {
                victim = kept[i].base;
                victim_pages = kept[i].pages;
                kept_pages -= victim_pages;
                kept_next_victim = (i + 1) % KEPT_SLOTS;
                slot = i;
            }
        }
        if (slot >= 0) {
            kept[slot].base = base;     /* taken; pages 0: not ready yet */
            kept[slot].pages = 0;
        }
        spin_unlock_irqrestore(&heap_lock, flags);
    }
    if (victim != 0) {
        size_t bad;
        if (!kept_intact(victim, victim_pages, &bad))
            panic("kheap: large block %p was modified after being freed "
                  "(use-after-free; byte %zu of %lu pages)", (void *)victim, bad, victim_pages);
        vmm_free((void *)victim, victim_pages);
    }
    if (slot < 0) {
        vmm_free((void *)base, pages);
        return;
    }
    /* Poisoned outside the lock (up to 64 KiB); nobody takes the slot
     * meanwhile: its page count (0) matches no request. */
    struct large_header *h = (struct large_header *)base;
    h->magic = LARGE_KEPT_MAGIC;
    h->pages = pages;
    h->requested = 0;
    h->seal = 0;
    memset((uint8_t *)base + LARGE_HEADER_SIZE, POISON_BYTE,
           pages * PAGE_SIZE - LARGE_HEADER_SIZE);
    uint64_t flags = spin_lock_irqsave(&heap_lock);
    kept[slot].pages = pages;
    kept_pages += pages;
    spin_unlock_irqrestore(&heap_lock, flags);
}

/*
 * The free-list link stored in free slot `slot`: must be NULL or a free
 * slot of the same slab. Panics otherwise (a use-after-free wrote it).
 */
static void *next_free_slot(const struct slab *s, const uint8_t *slot)
{
    void *next = *(void *const *)slot;
    uint32_t index;
    if (next != NULL && (!slot_index(s, (uintptr_t)next, &index) || slot_allocated(s, index)))
        panic("kheap: the free-list link in freed block %p was overwritten (%p) - "
              "memory was written after being freed", (const void *)slot, next);
    return next;
}

/* ---------------------------------------------------------- making slabs -- */

/* Make a new slab for a class: one page from the PMM, slots chained up.
 * Caller holds heap_lock. */
static struct slab *slab_create(int class_index)
{
    phys_addr_t page = pmm_alloc_page();
    if (page == PHYS_NULL)
        return NULL;

    struct slab *s = phys_to_virt(page);
    memset(s, 0, layouts[class_index].first_slot);
    s->magic = SLAB_MAGIC;
    s->class_index = (uint32_t)class_index;
    s->slot_size = class_sizes[class_index];
    s->capacity = layouts[class_index].capacity;
    s->first_slot = layouts[class_index].first_slot;
    s->seal = slab_seal(s);
    s->free_count = s->capacity;

    /* Chain the slots: slot 0 -> slot 1 -> ... -> NULL, all poisoned. */
    for (uint32_t i = 0; i < s->capacity; i++) {
        uint8_t *slot = slot_address(s, i);
        *(void **)slot = (i + 1 < s->capacity) ? slot_address(s, i + 1) : NULL;
        poison_slot(slot, s->slot_size);
    }
    s->free_list = slot_address(s, 0);
    all_push(s);
    slab_pages++;
    return s;
}

/* Give a completely free slab's page back. Caller holds heap_lock. */
static void slab_destroy(struct slab *s)
{
    all_remove(s);
    s->magic = 0;
    s->seal = 0;
    slab_pages--;
    pmm_free_page(virt_to_phys(s));
}

/* --------------------------------------------- the large-block registry -- */
/*
 * An open-addressing hash table of every live large block, keyed by the
 * block's address (page aligned, so never 0 or 1: those mark empty and
 * deleted entries). Its memory comes from vmm_alloc directly - never from
 * the heap it describes - and the table never fills beyond half, so a
 * lookup ends after a few probes. All under heap_lock.
 */
struct large_record {
    uintptr_t base;             /* block address; 0 empty, 1 deleted       */
    uint64_t  pages;
    uint64_t  requested;
};
#define RECORD_EMPTY    0
#define RECORD_DELETED  1
#define REGISTRY_MIN    256                     /* entries (6 KiB)         */

static struct large_record *registry;
static uint64_t registry_capacity;              /* entries, a power of two */
static uint64_t registry_live, registry_deleted;

static inline uint64_t registry_slot(uintptr_t base)
{
    return mix64(base >> 12) & (registry_capacity - 1);
}

/* The record of the block at `base`, or NULL. */
static struct large_record *registry_find(uintptr_t base)
{
    if (registry_capacity == 0)
        return NULL;
    for (uint64_t i = registry_slot(base), n = 0; n < registry_capacity;
         i = (i + 1) & (registry_capacity - 1), n++) {
        if (registry[i].base == base)
            return &registry[i];
        if (registry[i].base == RECORD_EMPTY)
            return NULL;
    }
    return NULL;
}

static void registry_put(struct large_record *table, uint64_t capacity,
                         const struct large_record *r)
{
    for (uint64_t i = mix64(r->base >> 12) & (capacity - 1);; i = (i + 1) & (capacity - 1)) {
        if (table[i].base <= RECORD_DELETED) {
            table[i] = *r;
            return;
        }
    }
}

/*
 * Make sure one more record fits while staying at most half full; grows
 * (or just cleans out deleted entries) by building a new table. False if
 * there is no memory for it. Caller holds heap_lock.
 */
static bool registry_make_room(void)
{
    if ((registry_live + registry_deleted + 1) * 2 <= registry_capacity)
        return true;

    uint64_t capacity = REGISTRY_MIN;
    while (capacity < (registry_live + 1) * 4)
        capacity *= 2;
    size_t pages = ALIGN_UP(capacity * sizeof(struct large_record), PAGE_SIZE) / PAGE_SIZE;
    struct large_record *table = vmm_alloc(pages, VMM_WRITE);   /* zeroed */
    if (table == NULL)
        return false;

    for (uint64_t i = 0; i < registry_capacity; i++)
        if (registry[i].base > RECORD_DELETED)
            registry_put(table, capacity, &registry[i]);
    if (registry != NULL)
        vmm_free(registry, registry_pages);
    registry = table;
    registry_capacity = capacity;
    registry_pages = pages;
    registry_deleted = 0;
    return true;
}

static uint64_t large_seal(uintptr_t base, uint64_t pages, uint64_t requested)
{
    return mix64(mix64(base ^ LARGE_MAGIC) ^ pages) ^ mix64(requested);
}

/* -------------------------------------------------------- finding blocks -- */

/* What we know about a live block, once found and validated. */
struct block {
    bool                 large;
    struct slab         *slab;          /* small: its slab and slot        */
    uint32_t             index;
    struct large_record *record;        /* large: its registry entry       */
    size_t               usable;
    size_t               requested;
};

/*
 * Find and validate the block that starts at `ptr`. Caller holds
 * heap_lock (so nothing found can be released meanwhile). On
 * KHEAP_CORRUPT, *why says what was damaged.
 */
static enum kheap_status find_block(const void *ptr, struct block *b, const char **why)
{
    uintptr_t p = (uintptr_t)ptr;
    *why = NULL;

    /* LARGE blocks live in the VMM's kernel area, slabs in the direct map:
     * the address alone says which kind it can be. */
    if (vmm_in_kernel_area(p)) {
        if (p % PAGE_SIZE != LARGE_HEADER_SIZE)
            return KHEAP_NOT_START;
        uintptr_t base = p - LARGE_HEADER_SIZE;
        struct large_record *r = registry_find(base);
        if (r == NULL)
            return KHEAP_FREED;         /* freed already, or never a block */
        const struct large_header *h = (const struct large_header *)base;
        if (h->magic != LARGE_MAGIC || h->pages != r->pages || h->requested != r->requested ||
            h->seal != large_seal(base, r->pages, r->requested)) {
            *why = "the header in front of the block was overwritten (buffer underflow?)";
            return KHEAP_CORRUPT;
        }
        b->large = true;
        b->record = r;
        b->usable = r->pages * PAGE_SIZE - LARGE_HEADER_SIZE;
        b->requested = r->requested;
        return KHEAP_OK;
    }

    if (!in_direct_map(p))
        return KHEAP_NOT_HEAP;
    /* The page must be one the page allocator handed out. */
    uintptr_t page = ALIGN_DOWN(p, PAGE_SIZE);
    if (pmm_check_free(virt_to_phys((const void *)page), 1) != PMM_FREE_OK)
        return KHEAP_NOT_HEAP;
    uint64_t magic;
    if (probe_read_u64((const void *)page, &magic) < 0 || magic != SLAB_MAGIC)
        return KHEAP_NOT_HEAP;

    struct slab *s = (struct slab *)page;
    *why = slab_problem(s);
    if (*why != NULL)
        return KHEAP_CORRUPT;
    uint32_t index;
    if (!slot_index(s, p, &index))
        return KHEAP_NOT_START;
    if (!slot_allocated(s, index))
        return KHEAP_FREED;
    b->large = false;
    b->slab = s;
    b->index = index;
    b->usable = s->slot_size;
    b->requested = slab_requested(s)[index];
    return KHEAP_OK;
}

/* find_block for a caller that must have a live block: panics otherwise. */
static void find_live_block(const char *who, const void *ptr, struct block *b,
                            uint64_t lock_flags)
{
    const char *why;
    enum kheap_status status = find_block(ptr, b, &why);
    if (status == KHEAP_OK)
        return;
    spin_unlock_irqrestore(&heap_lock, lock_flags);
    if (status == KHEAP_CORRUPT)
        panic("%s(%p): heap memory is damaged: %s", who, ptr, why);
    panic("%s(%p): %s", who, ptr, kheap_status_name(status));
}

/* ---------------------------------------------------------------- API -- */

void kheap_init(void)
{
    KASSERT(!initialized);
    if (!vmm_is_ready())
        panic("kheap_init: called before vmm_init() finished (boot order bug)");

    /* Each class: as many slots as fit after the header and the
     * requested[] array, slots 16-byte aligned. */
    for (int i = 0; i < CLASS_COUNT; i++) {
        KASSERT(class_sizes[i] % 16 == 0 && (i == 0 || class_sizes[i] > class_sizes[i - 1]));
        uint32_t capacity = (PAGE_SIZE - SLAB_HEADER_SIZE) / class_sizes[i];
        uint32_t first;
        for (;; capacity--) {
            first = (uint32_t)ALIGN_UP(SLAB_HEADER_SIZE + capacity * sizeof(uint16_t), 16);
            if (first + (uint64_t)capacity * class_sizes[i] <= PAGE_SIZE)
                break;
        }
        KASSERT(capacity > 0 && capacity <= 256);
        layouts[i].capacity = capacity;
        layouts[i].first_slot = first;
    }
    memset(classes, 0, sizeof classes);
    initialized = true;
}

static void *alloc_large(size_t size)
{
    /* size <= LARGE_MAX: no overflow below. */
    size_t pages = ALIGN_UP(size + LARGE_HEADER_SIZE, PAGE_SIZE) / PAGE_SIZE;
    uint8_t *block = kept_take(pages);  /* one kept for reuse, else new */
    if (block == NULL)
        block = vmm_alloc(pages, VMM_WRITE);
    if (block == NULL) {
        count_failure();
        return NULL;
    }

    struct large_header *h = (struct large_header *)block;
    h->magic = LARGE_MAGIC;
    h->pages = pages;
    h->requested = size;
    h->seal = large_seal((uintptr_t)block, pages, size);

    uint64_t flags = spin_lock_irqsave(&heap_lock);
    if (!registry_make_room()) {
        failed_allocations++;
        spin_unlock_irqrestore(&heap_lock, flags);
        vmm_free(block, pages);
        return NULL;
    }
    struct large_record r = { .base = (uintptr_t)block, .pages = pages, .requested = size };
    registry_put(registry, registry_capacity, &r);
    registry_live++;
    live_allocations++;
    live_bytes += pages * PAGE_SIZE - LARGE_HEADER_SIZE;
    live_requested += size;
    large_pages += pages;
    large_live++;
    note_peak();
    spin_unlock_irqrestore(&heap_lock, flags);
    return block + LARGE_HEADER_SIZE;
}

void *kmalloc(size_t size)
{
    if (!initialized)
        panic("kmalloc(%zu): called before kheap_init() (boot order bug)", size);
    if (size == 0)
        return NULL;                /* not a failure: nothing was asked for */
    if (size > LARGE_MAX) {
        count_failure();
        return NULL;
    }

    int ci = class_for_size(size);
    if (ci < 0)
        return alloc_large(size);

    struct size_class *c = &classes[ci];
    uint64_t flags = spin_lock_irqsave(&heap_lock);

    struct slab *s = c->partial;
    if (s == NULL) {
        /* Reuse the cached empty slab, or make a new one. */
        s = c->empty_cache;
        c->empty_cache = NULL;
        if (s == NULL)
            s = slab_create(ci);
        if (s == NULL) {
            failed_allocations++;
            spin_unlock_irqrestore(&heap_lock, flags);
            return NULL;
        }
        partial_push(c, s);
    }

    /* The slab and the slot we're about to hand out must be intact. */
    const char *why = slab_problem(s);
    if (why != NULL || s->free_count == 0 || s->class_index != (uint32_t)ci) {
        spin_unlock_irqrestore(&heap_lock, flags);
        panic("kmalloc: slab %p of the %u-byte class is damaged: %s", (void *)s,
              class_sizes[ci], why != NULL ? why : "it is full or in the wrong list");
    }
    uint8_t *slot = s->free_list;
    int damaged = poison_damage(s, slot);
    if (damaged >= 0) {
        spin_unlock_irqrestore(&heap_lock, flags);
        panic("kheap: memory at %p was modified after being freed "
              "(use-after-free; byte %d of a %u-byte block)", (void *)slot, damaged,
              s->slot_size);
    }
    s->free_list = next_free_slot(s, slot);
    s->free_count--;

    uint32_t index;
    KASSERT(slot_index(s, (uintptr_t)slot, &index));
    s->allocated[index / 64] |= 1ull << (index % 64);
    slab_requested(s)[index] = (uint16_t)size;

    if (s->free_count == 0)
        partial_remove(c, s);       /* full: no longer in the "partial" list */

    live_allocations++;
    live_bytes += s->slot_size;
    live_requested += size;
    class_live[ci]++;
    note_peak();
    spin_unlock_irqrestore(&heap_lock, flags);
    return slot;
}

void *kzalloc(size_t size)
{
    void *p = kmalloc(size);
    if (p)
        memset(p, 0, size);
    return p;
}

void *kcalloc(size_t count, size_t size)
{
    /* count * size could overflow and wrap around to a SMALL number, giving
     * the caller far less memory than they think: a classic security bug. */
    if (size != 0 && count > SIZE_MAX / size) {
        count_failure();
        return NULL;
    }
    return kzalloc(count * size);
}

void kfree(void *ptr)
{
    if (ptr == NULL)
        return;
    if (!initialized)
        panic("kfree(%p): called before kheap_init() (boot order bug)", ptr);

    uint64_t flags = spin_lock_irqsave(&heap_lock);
    struct block b;
    find_live_block("kfree", ptr, &b, flags);

    if (b.large) {
        /* The registry is authoritative: the size comes from there. */
        uintptr_t base = b.record->base;
        uint64_t pages = b.record->pages;
        b.record->base = RECORD_DELETED;
        registry_live--;
        registry_deleted++;
        live_allocations--;
        live_bytes -= b.usable;
        live_requested -= b.requested;
        large_pages -= pages;
        large_live--;
        ((struct large_header *)base)->magic = 0;
        spin_unlock_irqrestore(&heap_lock, flags);
        release_large(base, pages);     /* kept for reuse, or unmapped */
        return;
    }

    struct slab *s = b.slab;
    struct size_class *c = &classes[s->class_index];
    uint8_t *slot = ptr;
    poison_slot(slot, s->slot_size);
    *(void **)slot = s->free_list;
    s->free_list = slot;
    s->allocated[b.index / 64] &= ~(1ull << (b.index % 64));
    s->free_count++;
    live_allocations--;
    live_bytes -= s->slot_size;
    live_requested -= b.requested;
    class_live[s->class_index]--;

    if (s->free_count == 1)
        partial_push(c, s);         /* was full: has a free slot again */

    if (s->free_count == s->capacity) {
        /* Completely empty. Keep ONE empty slab per class for quick reuse;
         * give any other back to the physical memory manager. */
        partial_remove(c, s);
        if (c->empty_cache == NULL)
            c->empty_cache = s;
        else
            slab_destroy(s);
    }
    spin_unlock_irqrestore(&heap_lock, flags);
}

size_t ksize(const void *ptr)
{
    if (ptr == NULL)
        return 0;
    uint64_t flags = spin_lock_irqsave(&heap_lock);
    struct block b;
    find_live_block("ksize", ptr, &b, flags);
    spin_unlock_irqrestore(&heap_lock, flags);
    return b.usable;
}

void *krealloc(void *ptr, size_t new_size)
{
    if (ptr == NULL)
        return kmalloc(new_size);
    if (new_size == 0) {
        kfree(ptr);
        return NULL;
    }

    uint64_t flags = spin_lock_irqsave(&heap_lock);
    struct block b;
    find_live_block("krealloc", ptr, &b, flags);
    if (new_size <= b.usable) {
        /* Fits where it is: only the requested size changes. */
        live_requested = live_requested - b.requested + new_size;
        if (b.large) {
            b.record->requested = new_size;
            struct large_header *h = (struct large_header *)b.record->base;
            h->requested = new_size;
            h->seal = large_seal(b.record->base, b.record->pages, new_size);
        } else {
            slab_requested(b.slab)[b.index] = (uint16_t)new_size;
        }
        spin_unlock_irqrestore(&heap_lock, flags);
        return ptr;
    }
    spin_unlock_irqrestore(&heap_lock, flags);

    void *new_ptr = kmalloc(new_size);
    if (new_ptr == NULL)
        return NULL;                /* the old block is still valid */
    /* Copy what the caller had: their requested size, not the slack. */
    memcpy(new_ptr, ptr, b.requested);
    kfree(ptr);
    return new_ptr;
}

enum kheap_status kheap_check(const void *ptr)
{
    if (ptr == NULL || !initialized)
        return KHEAP_NOT_HEAP;
    uint64_t flags = spin_lock_irqsave(&heap_lock);
    struct block b;
    const char *why;
    enum kheap_status status = find_block(ptr, &b, &why);
    spin_unlock_irqrestore(&heap_lock, flags);
    return status;
}

const char *kheap_status_name(enum kheap_status status)
{
    switch (status) {
    case KHEAP_OK:        return "a live kmalloc block";
    case KHEAP_NOT_HEAP:  return "not allocated by kmalloc";
    case KHEAP_NOT_START: return "points into the middle of a kmalloc block";
    case KHEAP_FREED:     return "already freed (double free or use after free)";
    case KHEAP_CORRUPT:   return "heap memory is damaged";
    }
    return "invalid";
}

/* ------------------------------------------------- consistency check -- */

/* Report a problem into problem[size] and fail. */
#define FAIL(...) do {                                                   \
        if (problem != NULL && size > 0)                                    \
            ksnprintf(problem, size, __VA_ARGS__);                          \
        ok = false;                                                         \
        goto out;                                                           \
    } while (0)

bool kheap_check_consistency(char *problem, size_t size)
{
    if (problem != NULL && size > 0)
        problem[0] = '\0';
    if (!initialized)
        return true;

    bool ok = true;
    uint64_t flags = spin_lock_irqsave(&heap_lock);
    uint64_t slabs = 0, live[CLASS_COUNT] = { 0 }, requested = 0;

    /* Every slab: header, bitmap, free list, poison. */
    for (struct slab *s = all_slabs; s != NULL; s = s->all_next) {
        uint64_t magic;
        if (!in_direct_map((uintptr_t)s) || !IS_ALIGNED((uintptr_t)s, PAGE_SIZE) ||
            probe_read_u64(s, &magic) < 0)
            FAIL("slab list leads to %p, not a slab page", (void *)s);
        if (++slabs > slab_pages)
            FAIL("slab list is longer than the %lu slabs counted (a loop?)", slab_pages);
        const char *why = slab_problem(s);
        if (why != NULL)
            FAIL("slab %p: %s", (void *)s, why);

        uint64_t seen[4] = { 0 };
        uint32_t free_slots = 0;
        for (uint8_t *slot = s->free_list; slot != NULL; free_slots++) {
            uint32_t index;
            if (free_slots >= s->free_count)
                FAIL("slab %p: free list longer than its %u free slots", (void *)s,
                     s->free_count);
            if (!slot_index(s, (uintptr_t)slot, &index) || slot_allocated(s, index))
                FAIL("slab %p: free list link %p is not a free slot", (void *)s, (void *)slot);
            if ((seen[index / 64] >> (index % 64)) & 1)
                FAIL("slab %p: free list visits slot %u twice", (void *)s, index);
            seen[index / 64] |= 1ull << (index % 64);
            int damaged = poison_damage(s, slot);
            if (damaged >= 0)
                FAIL("freed block %p was modified after being freed (byte %d)",
                     (void *)slot, damaged);
            slot = *(uint8_t **)slot;
        }
        if (free_slots != s->free_count)
            FAIL("slab %p: free list has %u slots, free count says %u", (void *)s,
                 free_slots, s->free_count);

        live[s->class_index] += s->capacity - s->free_count;
        for (uint32_t i = 0; i < s->capacity; i++) {
            if (slot_allocated(s, i)) {
                uint16_t r = slab_requested(s)[i];
                if (r == 0 || r > s->slot_size)
                    FAIL("slab %p slot %u: recorded size %u is impossible", (void *)s, i, r);
                requested += r;
            }
        }
    }
    if (slabs != slab_pages)
        FAIL("%lu slabs found, %lu counted", slabs, slab_pages);
    for (int i = 0; i < CLASS_COUNT; i++)
        if (live[i] != class_live[i])
            FAIL("%u-byte class: %lu blocks in use, %lu counted", class_sizes[i], live[i],
                 class_live[i]);

    /* Every large block: its header against the registry. */
    uint64_t blocks = 0, pages = 0;
    for (uint64_t i = 0; i < registry_capacity; i++) {
        const struct large_record *r = &registry[i];
        if (r->base <= RECORD_DELETED)
            continue;
        const struct large_header *h = (const struct large_header *)r->base;
        if (h->magic != LARGE_MAGIC || h->pages != r->pages || h->requested != r->requested ||
            h->seal != large_seal(r->base, r->pages, r->requested))
            FAIL("large block %p: header overwritten (buffer underflow?)",
                 (void *)(r->base + LARGE_HEADER_SIZE));
        blocks++;
        pages += r->pages;
        requested += r->requested;
    }
    if (blocks != large_live || blocks != registry_live || pages != large_pages)
        FAIL("%lu large blocks (%lu pages) registered, %lu (%lu pages) counted", blocks,
             pages, large_live, large_pages);
    if (requested != live_requested)
        FAIL("%lu bytes requested by live blocks, %lu counted", requested, live_requested);

    /* Every large block kept for reuse: still poison, still counted. */
    uint64_t kept_found = 0;
    for (int i = 0; i < KEPT_SLOTS; i++) {
        size_t bad;
        if (kept[i].base == 0 || kept[i].pages == 0)
            continue;               /* free, or being poisoned right now */
        if (!kept_intact(kept[i].base, kept[i].pages, &bad))
            FAIL("kept large block %p was modified after being freed (byte %zu)",
                 (void *)kept[i].base, bad);
        kept_found += kept[i].pages;
    }
    if (kept_found != kept_pages)
        FAIL("%lu pages of large blocks kept for reuse, %lu counted", kept_found, kept_pages);

out:
    spin_unlock_irqrestore(&heap_lock, flags);
    return ok;
}
#undef FAIL

/*
 * Give back the one empty slab each class keeps for quick reuse (see
 * kfree), and the large blocks kept for reuse (LARGE BLOCKS KEPT FOR
 * REUSE). Nothing is lost: the next allocation just takes fresh pages.
 * Used where the exact number of free pages matters - a memory-leak test
 * compares it before and after some work, and whether a class happens to
 * hold a cached empty slab at that moment depends on the order of the
 * last few frees, not on whether anything leaked.
 */
size_t kheap_trim(void)
{
    size_t released = 0;
    uintptr_t bases[KEPT_SLOTS];
    uint64_t counts[KEPT_SLOTS];
    int n = 0;
    uint64_t flags = spin_lock_irqsave(&heap_lock);
    for (int i = 0; i < KEPT_SLOTS; i++) {
        if (kept[i].base == 0 || kept[i].pages == 0)
            continue;               /* free, or being poisoned right now */
        bases[n] = kept[i].base;
        counts[n++] = kept[i].pages;
        kept_pages -= kept[i].pages;
        kept[i].base = 0;
        kept[i].pages = 0;
    }
    spin_unlock_irqrestore(&heap_lock, flags);
    for (int i = 0; i < n; i++) {
        size_t bad;
        if (!kept_intact(bases[i], counts[i], &bad))
            panic("kheap_trim: kept large block %p was modified after being freed "
                  "(byte %zu)", (void *)bases[i], bad);
        vmm_free((void *)bases[i], counts[i]);
        released += counts[i];
    }

    flags = spin_lock_irqsave(&heap_lock);
    for (int i = 0; i < CLASS_COUNT; i++) {
        struct slab *s = classes[i].empty_cache;
        if (s == NULL)
            continue;
        classes[i].empty_cache = NULL;
        const char *why = slab_problem(s);
        if (why != NULL || s->free_count != s->capacity) {
            spin_unlock_irqrestore(&heap_lock, flags);
            panic("kheap_trim: cached empty slab %p is damaged: %s", (void *)s,
                  why != NULL ? why : "it is not empty");
        }
        slab_destroy(s);
        released++;
    }
    spin_unlock_irqrestore(&heap_lock, flags);
    return released;
}

void kheap_get_stats(struct kheap_stats *stats)
{
    /* During a panic, read without the lock: the crash may have happened
     * while it was held, and a slightly stale number beats a hang. */
    bool locked = !panic_in_progress();
    uint64_t flags = locked ? spin_lock_irqsave(&heap_lock) : 0;
    stats->live_allocations = live_allocations;
    stats->live_bytes = live_bytes;
    stats->live_requested = live_requested;
    stats->slab_pages = slab_pages;
    stats->large_pages = large_pages;
    stats->registry_pages = registry_pages;
    stats->peak_bytes = peak_bytes;
    stats->failed_allocations = failed_allocations;
    stats->large_live = large_live;
    stats->large_kept_pages = kept_pages;
    for (int i = 0; i < CLASS_COUNT; i++) {
        stats->class_size[i] = class_sizes[i];
        stats->class_live[i] = class_live[i];
    }
    if (locked)
        spin_unlock_irqrestore(&heap_lock, flags);
}
