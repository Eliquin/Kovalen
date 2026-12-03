/*
 * kheap.c - the kernel heap.
 *
 * TWO KINDS OF ALLOCATION
 *
 * 1. SMALL (up to 1024 bytes): a "slab allocator".
 *    Most kernel objects are small and come in a few sizes. So we round
 *    every request up to a "size class" - 16, 32, 64, 128, 256, 512 or
 *    1024 bytes - and give each class its own pages ("slabs"). A slab is
 *    one 4 KiB page, cut into equal slots:
 *
 *      +--------+------+------+------+------+-- ... --+------+
 *      | header | slot | slot | slot | slot |         | slot |   (one page)
 *      +--------+------+------+------+------+-- ... --+------+
 *
 *    Free slots are chained into a linked list (each free slot holds a
 *    pointer to the next free one), so allocating and freeing take just a
 *    few instructions. No searching, and no fragmentation inside a class.
 *    To find a slot's header when freeing, round the pointer DOWN to its
 *    page boundary - the header is always at the start of the page.
 *
 * 2. LARGE (over 1024 bytes): whole pages from vmm_alloc(), which puts an
 *    unmapped guard page in front of each block. A small header at the
 *    start of the first page remembers the size.
 *
 * SAFETY CHECKS (cheap enough to always keep on)
 *  - Every slab header and large-block header starts with a "magic"
 *    number. A pointer whose page doesn't carry it isn't ours -> panic.
 *  - Each slab has a bitmap saying which slots are allocated. Freeing a
 *    slot that isn't allocated (a double free), or a pointer into the
 *    middle of a slot, is caught -> panic.
 *  - "Poisoning": freed slots are filled with the byte 0x6B. When a slot
 *    is handed out again, we check the poison is intact. If not, someone
 *    wrote to memory after freeing it ("use after free") -> panic, with
 *    the address, instead of a mysterious crash much later.
 *  - Running off the end of a large block hits the next guard page.
 */
#include <stdint.h>
#include <stdbool.h>
#include "mm/kheap.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "arch/x86_64/probe.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "sync/spinlock.h"

#define SLAB_MAGIC   0x534C41424C4F434Bull   /* "SLABLOCK" in ASCII */
#define LARGE_MAGIC  0x4C41524745424C4Bull   /* "LARGEBLK"          */
#define POISON_BYTE  0x6B

#define CLASS_COUNT     KHEAP_CLASS_COUNT
#define SMALLEST_CLASS  16
#define LARGEST_CLASS   1024
static const uint32_t class_sizes[CLASS_COUNT] = { 16, 32, 64, 128, 256, 512, 1024 };

/* The header at the start of every slab page. */
struct slab {
    uint64_t     magic;
    struct slab *next;          /* in its class's list of slabs with free slots */
    struct slab *prev;
    void        *free_list;     /* first free slot                        */
    uint32_t     class_index;
    uint32_t     slot_size;
    uint32_t     capacity;      /* number of slots                        */
    uint32_t     free_count;
    uint64_t     allocated[4];  /* 1 bit per slot (at most 248 slots)     */
};

/* Slots start after the header, at a 16-byte aligned offset. */
#define SLAB_HEADER_SIZE 128
STATIC_ASSERT(sizeof(struct slab) <= SLAB_HEADER_SIZE, "slab header too big");
STATIC_ASSERT((PAGE_SIZE - SLAB_HEADER_SIZE) / SMALLEST_CLASS <= 256,
              "the allocated[] bitmap is too small");

/* The header in front of a large block. 64 bytes keeps the user pointer
 * well aligned (and leaves room for future checks). */
struct large_header {
    uint64_t magic;
    uint64_t pages;             /* as passed to vmm_alloc                 */
    uint64_t usable;            /* bytes available to the caller          */
};
#define LARGE_HEADER_SIZE 64

struct size_class {
    struct slab *partial;       /* slabs that have at least one free slot */
    struct slab *empty_cache;   /* one completely free slab kept for reuse */
};

static struct size_class classes[CLASS_COUNT];
static struct spinlock heap_lock = SPINLOCK_INIT("kheap");
static bool initialized;

/* Statistics (protected by heap_lock). */
static uint64_t live_allocations, live_bytes, slab_pages, large_pages;
static uint64_t peak_bytes;                     /* the most live_bytes ever  */
static uint64_t failed_allocations;             /* kmalloc returned NULL     */
static uint64_t class_live[CLASS_COUNT];        /* live objects per class    */
static uint64_t large_live;                     /* live large blocks         */

/* After live_bytes went up (heap_lock held). */
static inline void note_peak(void)
{
    if (live_bytes > peak_bytes)
        peak_bytes = live_bytes;
}

/* ------------------------------------------------------------- helpers -- */

static int class_for_size(size_t size)
{
    for (int i = 0; i < CLASS_COUNT; i++) {
        if (size <= class_sizes[i])
            return i;
    }
    return -1;
}

static void list_remove(struct size_class *c, struct slab *s)
{
    if (s->prev)
        s->prev->next = s->next;
    else
        c->partial = s->next;
    if (s->next)
        s->next->prev = s->prev;
    s->next = s->prev = NULL;
}

static void list_push(struct size_class *c, struct slab *s)
{
    s->prev = NULL;
    s->next = c->partial;
    if (c->partial)
        c->partial->prev = s;
    c->partial = s;
}

static inline uint8_t *slot_address(struct slab *s, uint32_t index)
{
    return (uint8_t *)s + SLAB_HEADER_SIZE + (uint64_t)index * s->slot_size;
}

static inline bool slot_allocated(const struct slab *s, uint32_t index)
{
    return (s->allocated[index / 64] >> (index % 64)) & 1;
}

/* Poison a free slot, except its first 8 bytes (the free-list pointer). */
static void poison_slot(uint8_t *slot, uint32_t size)
{
    memset(slot + sizeof(void *), POISON_BYTE, size - sizeof(void *));
}

/* Verify a free slot's poison is still intact. */
static void check_poison(struct slab *s, uint8_t *slot)
{
    for (uint32_t i = sizeof(void *); i < s->slot_size; i++) {
        if (slot[i] != POISON_BYTE)
            panic("kheap: memory at %p was modified after being freed "
                  "(use-after-free; byte %u of a %u-byte block)",
                  (void *)slot, i, s->slot_size);
    }
}

/* Make a new slab for a class: one page from the PMM, slots chained up. */
static struct slab *slab_create(int class_index)
{
    phys_addr_t page = pmm_alloc_page();
    if (page == PHYS_NULL)
        return NULL;

    struct slab *s = phys_to_virt(page);
    memset(s, 0, SLAB_HEADER_SIZE);
    s->magic = SLAB_MAGIC;
    s->class_index = (uint32_t)class_index;
    s->slot_size = class_sizes[class_index];
    s->capacity = (PAGE_SIZE - SLAB_HEADER_SIZE) / s->slot_size;
    s->free_count = s->capacity;

    /* Chain the slots: slot 0 -> slot 1 -> ... -> NULL, all poisoned. */
    for (uint32_t i = 0; i < s->capacity; i++) {
        uint8_t *slot = slot_address(s, i);
        *(void **)slot = (i + 1 < s->capacity) ? slot_address(s, i + 1) : NULL;
        poison_slot(slot, s->slot_size);
    }
    s->free_list = slot_address(s, 0);
    slab_pages++;
    return s;
}

/*
 * Given any pointer, find the slab it belongs to and its slot number.
 * Returns 0, -EINVAL (not a slab pointer / not the start of a slot).
 * `ptr` is NOT trusted: we read the header with a fault-safe probe.
 */
static int locate_slot(const void *ptr, struct slab **slab_out, uint32_t *index_out)
{
    uintptr_t page = ALIGN_DOWN((uintptr_t)ptr, PAGE_SIZE);
    uint64_t magic;
    if (probe_read_u64((const void *)page, &magic) < 0 || magic != SLAB_MAGIC)
        return -EINVAL;

    struct slab *s = (struct slab *)page;
    uintptr_t offset = (uintptr_t)ptr - page;
    if (offset < SLAB_HEADER_SIZE)
        return -EINVAL;
    offset -= SLAB_HEADER_SIZE;
    if (offset % s->slot_size != 0 || offset / s->slot_size >= s->capacity)
        return -EINVAL;             /* points into the middle of a slot */

    *slab_out = s;
    *index_out = (uint32_t)(offset / s->slot_size);
    return 0;
}

/* Same for large blocks: the header sits at the start of the block's page. */
static struct large_header *locate_large(const void *ptr)
{
    uintptr_t page = ALIGN_DOWN((uintptr_t)ptr, PAGE_SIZE);
    if ((uintptr_t)ptr != page + LARGE_HEADER_SIZE)
        return NULL;
    uint64_t magic;
    if (probe_read_u64((const void *)page, &magic) < 0 || magic != LARGE_MAGIC)
        return NULL;
    return (struct large_header *)page;
}

/* ---------------------------------------------------------------- API -- */

void kheap_init(void)
{
    KASSERT(!initialized);
    memset(classes, 0, sizeof classes);
    initialized = true;
}

static void *alloc_large(size_t size)
{
    if (size > UINT64_MAX - LARGE_HEADER_SIZE - PAGE_SIZE)
        return NULL;
    size_t pages = ALIGN_UP(size + LARGE_HEADER_SIZE, PAGE_SIZE) / PAGE_SIZE;
    uint8_t *block = vmm_alloc(pages, VMM_WRITE);
    if (block == NULL) {
        uint64_t flags = spin_lock_irqsave(&heap_lock);
        failed_allocations++;
        spin_unlock_irqrestore(&heap_lock, flags);
        return NULL;
    }

    struct large_header *h = (struct large_header *)block;
    h->magic = LARGE_MAGIC;
    h->pages = pages;
    h->usable = pages * PAGE_SIZE - LARGE_HEADER_SIZE;

    uint64_t flags = spin_lock_irqsave(&heap_lock);
    live_allocations++;
    live_bytes += h->usable;
    large_pages += pages;
    large_live++;
    note_peak();
    spin_unlock_irqrestore(&heap_lock, flags);
    return block + LARGE_HEADER_SIZE;
}

void *kmalloc(size_t size)
{
    KASSERT(initialized);
    if (size == 0)
        return NULL;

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
        list_push(c, s);
    }

    /* Take the first free slot. */
    uint8_t *slot = s->free_list;
    KASSERT(slot != NULL && s->free_count > 0);
    check_poison(s, slot);
    s->free_list = *(void **)slot;
    s->free_count--;

    uint32_t index = (uint32_t)((slot - slot_address(s, 0)) / s->slot_size);
    KASSERT(!slot_allocated(s, index));
    s->allocated[index / 64] |= 1ull << (index % 64);

    if (s->free_count == 0)
        list_remove(c, s);          /* full: no longer in the "partial" list */

    live_allocations++;
    live_bytes += s->slot_size;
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
    if (size != 0 && count > SIZE_MAX / size)
        return NULL;
    return kzalloc(count * size);
}

void kfree(void *ptr)
{
    if (ptr == NULL)
        return;
    KASSERT(initialized);

    /* A large block? */
    struct large_header *h = locate_large(ptr);
    if (h != NULL) {
        uint64_t pages = h->pages;
        uint64_t flags = spin_lock_irqsave(&heap_lock);
        live_allocations--;
        live_bytes -= h->usable;
        large_pages -= pages;
        large_live--;
        spin_unlock_irqrestore(&heap_lock, flags);
        h->magic = 0;               /* a second kfree won't recognise it */
        vmm_free(h, pages);
        return;
    }

    /* A slab slot? */
    struct slab *s;
    uint32_t index;
    if (locate_slot(ptr, &s, &index) < 0)
        panic("kfree: %p was not allocated by kmalloc", ptr);

    uint64_t flags = spin_lock_irqsave(&heap_lock);
    if (!slot_allocated(s, index)) {
        spin_unlock_irqrestore(&heap_lock, flags);
        panic("kfree: double free of %p", ptr);
    }

    struct size_class *c = &classes[s->class_index];
    uint8_t *slot = ptr;
    poison_slot(slot, s->slot_size);
    *(void **)slot = s->free_list;
    s->free_list = slot;
    s->allocated[index / 64] &= ~(1ull << (index % 64));
    s->free_count++;
    live_allocations--;
    live_bytes -= s->slot_size;
    class_live[s->class_index]--;

    if (s->free_count == 1)
        list_push(c, s);            /* was full: has a free slot again */

    if (s->free_count == s->capacity) {
        /* Completely empty. Keep ONE empty slab per class for quick reuse;
         * give any other back to the physical memory manager. */
        list_remove(c, s);
        if (c->empty_cache == NULL) {
            c->empty_cache = s;
        } else {
            s->magic = 0;
            slab_pages--;
            pmm_free_page((uintptr_t)s - hhdm_offset);
        }
    }
    spin_unlock_irqrestore(&heap_lock, flags);
}

size_t ksize(const void *ptr)
{
    if (ptr == NULL)
        return 0;
    struct large_header *h = locate_large(ptr);
    if (h != NULL)
        return h->usable;
    struct slab *s;
    uint32_t index;
    if (locate_slot(ptr, &s, &index) < 0)
        panic("ksize: %p was not allocated by kmalloc", ptr);
    return s->slot_size;
}

void *krealloc(void *ptr, size_t new_size)
{
    if (ptr == NULL)
        return kmalloc(new_size);
    if (new_size == 0) {
        kfree(ptr);
        return NULL;
    }

    size_t old_size = ksize(ptr);
    if (new_size <= old_size)
        return ptr;                 /* already big enough */

    void *new_ptr = kmalloc(new_size);
    if (new_ptr == NULL)
        return NULL;                /* the old block is still valid */
    memcpy(new_ptr, ptr, old_size);
    kfree(ptr);
    return new_ptr;
}

int kheap_validate(const void *ptr)
{
    if (ptr == NULL)
        return -EINVAL;
    if (locate_large(ptr) != NULL)
        return 0;
    struct slab *s;
    uint32_t index;
    if (locate_slot(ptr, &s, &index) < 0)
        return -EINVAL;

    uint64_t flags = spin_lock_irqsave(&heap_lock);
    bool allocated = slot_allocated(s, index);
    spin_unlock_irqrestore(&heap_lock, flags);
    return allocated ? 0 : -ENOENT;
}

void kheap_get_stats(struct kheap_stats *stats)
{
    /* During a panic, read without the lock: the crash may have happened
     * while it was held, and a slightly stale number beats a hang. */
    bool locked = !panic_in_progress();
    uint64_t flags = locked ? spin_lock_irqsave(&heap_lock) : 0;
    stats->live_allocations = live_allocations;
    stats->live_bytes = live_bytes;
    stats->slab_pages = slab_pages;
    stats->large_pages = large_pages;
    stats->peak_bytes = peak_bytes;
    stats->failed_allocations = failed_allocations;
    stats->large_live = large_live;
    for (int i = 0; i < CLASS_COUNT; i++) {
        stats->class_size[i] = class_sizes[i];
        stats->class_live[i] = class_live[i];
    }
    if (locked)
        spin_unlock_irqrestore(&heap_lock, flags);
}
