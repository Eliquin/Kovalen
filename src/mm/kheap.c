/*
 * kheap.c - the kernel heap.
 *
 * TWO KINDS OF ALLOCATION
 *
 * 1. SMALL (up to 8192 bytes): a "slab allocator".
 *    Most kernel objects are small and come in a few sizes. So we round
 *    every request up to a "size class" - 16, 32, 64, 128, 256, 512,
 *    1024, 2048, 4096 or 8192 bytes - and give each class its own pages
 *    ("slabs"). A slab of the classes up to 1024 is one 4 KiB page from
 *    the page allocator, cut into equal slots (layout in
 *    kheap_internal.h); the three bigger "medium" classes use 32 KiB
 *    slabs (MEDIUM SLABS below). Free slots are chained into a list (each free
 *    slot holds a pointer to the next), so allocating and freeing take a
 *    few instructions: no searching, no fragmentation inside a class.
 *    To find a slot's header when freeing: a medium slot's is in the
 *    heap's own table, looked up by the slot's 32 KiB span; any other
 *    slot's is at the start of its page (round the pointer DOWN).
 *
 * 2. LARGE (over 8192 bytes): whole pages from vmm_alloc(), which puts an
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
 *  - Allocation bitmap per slab: pointers into the middle of a slot are
 *    caught. requested[] (the size asked for, per slot) is 0 for every
 *    slot not in use, and kfree swaps it to 0 in one atomic step: a
 *    double free finds 0 and is caught, also on two CPUs at once.
 *  - Poisoning: freed slots are filled with 0x6B; when a slot is handed
 *    out again the poison must be intact, else someone wrote to memory
 *    after freeing it ("use after free").
 *  - Running off the end of a large block hits the next guard page.
 *  - Running off the end of a SLAB block (K841): a slot is handed out
 *    poisoned whole, and only the size asked for is the caller's, so the
 *    bytes after it - up to the slot's end - must still be poison when
 *    the block is freed, krealloc'd, ksize'd, checked (kheap_check) or
 *    walked (kheap_check_consistency); damage there is an overflow,
 *    reported with its byte. Free of cost: kfree poisons only the part
 *    asked for instead of the whole slot. It misses an overflow that
 *    writes the poison byte itself, and a block asked for at exactly its
 *    class's size (4096 in a 4096 slot) has no tail: an overflow off it
 *    lands in the next slot - caught by that slot's poison if it is free,
 *    not if it is in use. Medium blocks (1025-8192 bytes) once had a
 *    guard page behind them (before K838); the boot option `kheap_guard`
 *    gives them one again, as large blocks - slower, for chasing an
 *    overflow (kheap_set_medium_guard).
 *  - kheap_check_consistency() walks EVERYTHING: every slab, every free
 *    list, every poison byte, every large block against the registry.
 *
 * ALLOCATION RECORD (kheap_track.h, PLAN.md K375)
 * For leak tests: while switched on, kmalloc and kfree tell kheap_track.c
 * about each block (with kmalloc's callers), so a test can name what was
 * left over. Off, it is one predictable branch in each.
 *
 * PER-CPU CACHES (PLAN.md K356)
 * With one lock for everything, four CPUs allocating 64-byte blocks got
 * fewer done than one (QEMU, 4 CPUs: 1.16 million a second from one
 * thread, 0.73 million from four). So each CPU keeps, per size class, a
 * small stash of free slots (Linux's SLUB keeps per-CPU slabs for the
 * same reason): kmalloc and kfree of a small block use only the CPU's
 * own stash, under its own lock, which no other CPU takes in the normal
 * case. Slots move between the stashes and the slabs in batches, under
 * heap_lock - one global lock round trip per batch, not per block.
 *  - A slot in a stash is still "allocated" in its slab's bitmap, with
 *    requested[] 0 - that 0 is what makes it FREE for kheap_check, ksize
 *    and a second kfree. It is poisoned WHOLE (the free-list link isn't
 *    needed in a stash), and the poison is checked when it is handed out,
 *    when it goes back to its slab, and by kheap_check_consistency.
 *  - kfree of a small block checks it without heap_lock: the slab's
 *    FIXED fields and seal (slab_fixed_problem), the slot boundary, the
 *    page belonging to the page allocator. The fields that change (free
 *    count, bitmap, free list) are checked under heap_lock whenever a
 *    batch moves, and by the consistency check. A slab can't go away
 *    while one of its slots is live or in a stash.
 *  - Statistics stay exact: live_allocations, live_bytes and class_live
 *    leave out the stashed slots; live_requested adds up per-CPU parts.
 *    peak_bytes counts stashed slots as used (an over-estimate by at most
 *    the stashes' bytes).
 *  - Running out: when a class's slabs have no free slot and no page can
 *    be had, every CPU's stash is given back before kmalloc fails.
 *  - kheap_trim (leak tests) empties every stash first.
 *  - Counters (G1b), to check the stash sizes with numbers: per CPU,
 *    under its stash lock, summed by kheap_get_stats - small allocations
 *    served from the stash (hits) or that found it empty (misses),
 *    batches taken from the slabs (refills) and given back (drains: a
 *    full stash on a kfree, or a class emptied by kheap_drain_cpu_caches).
 *
 * LOCKING AND CONTEXT
 *  - heap_lock covers the slabs, the lists, the registry and the global
 *    counters, including finding and validating the slab or record of a
 *    pointer under it (ksize, krealloc, kheap_check, large blocks): so a
 *    slab can never be released while one of those is looking at it.
 *  - Every lock is taken with interrupts off, so no interrupt can run in
 *    the middle of a heap operation on its CPU: kmalloc and kfree MAY be
 *    used from interrupt handlers.
 *  - Lock order: a CPU's stash lock -> heap_lock -> the VMM's locks -> the
 *    PMM's locks. The statistics and the consistency check take every
 *    CPU's stash lock, in CPU order, before heap_lock. The VMM and PMM
 *    never call the heap while holding theirs.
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
#include "mm/kheap_track.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "arch/x86_64/probe.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "sync/spinlock.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"

/* ---------------------------------------------------------- size classes -- */

#define CLASS_COUNT     KHEAP_CLASS_COUNT
#define SMALLEST_CLASS  16
#define LARGEST_CLASS   8192
static const uint32_t class_sizes[] = { 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192 };
#define SMALL_CLASSES   7               /* one-page slabs; the rest medium */

static inline bool class_is_medium(uint32_t class_index)
{
    return class_index >= SMALL_CLASSES && class_index < CLASS_COUNT;
}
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

/* Counters (protected by heap_lock). kheap_get_stats turns them into the
 * numbers kheap.h describes, taking the CPUs' stashes into account:
 * class_out counts slots taken out of the slabs - in use or in a stash. */
static uint64_t class_out[CLASS_COUNT];
static uint64_t out_bytes;          /* slot sizes of class_out + large blocks */
static uint64_t large_bytes, large_requested;
static uint64_t slab_pages, large_pages;
static uint64_t peak_bytes;
static uint64_t failed_allocations;
static uint64_t large_live;
static uint64_t registry_pages;
static uint64_t medium_table_pages;  /* the medium headers' table and leaves */

/*
 * One CPU's stashes (PER-CPU CACHES above): free slots of each class,
 * at most cache_limit(class) of them - 8 KiB of slots per class, at most
 * 32 - filled and emptied half that many at a time. `requested` is this
 * CPU's part of live_requested for small blocks: added to on every
 * kmalloc here, taken from on every kfree here (so it may be negative;
 * only the sum over the CPUs means anything). Own cache lines.
 */
#define CACHE_MAX_OBJECTS 32
#define CACHE_BYTES       8192
struct cpu_cache {
    struct spinlock lock;
    int64_t         requested;
    /* The counters (PER-CPU CACHES), all classes together, under `lock`. */
    uint64_t        hits, misses, refills, drains;
    uint32_t        count[CLASS_COUNT];
    void           *objects[CLASS_COUNT][CACHE_MAX_OBJECTS];
} __attribute__((aligned(64)));
static struct cpu_cache cpu_caches[MAX_CPUS];

static inline uint32_t cache_limit(int class_index);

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

/* After out_bytes went up (heap_lock held). */
static inline void note_peak(void)
{
    if (out_bytes > peak_bytes)
        peak_bytes = out_bytes;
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

static inline uint32_t cache_limit(int class_index)
{
    uint32_t n = CACHE_BYTES / class_sizes[class_index];
    /* At least 2: a refill takes half (one 8192-byte block). */
    return n < 2 ? 2 : n < CACHE_MAX_OBJECTS ? n : CACHE_MAX_OBJECTS;
}

/* This CPU's stash, locked. Interrupts go off BEFORE the CPU is asked:
 * from then on the thread can't move to another one. */
static inline struct cpu_cache *lock_my_cache(uint64_t *flags)
{
    *flags = irq_save();
    struct cpu_cache *c = &cpu_caches[this_cpu_index()];
    spin_lock(&c->lock);
    return c;
}

/* Is `p` an address in the direct map (where slab pages live)? */
static inline bool in_direct_map(uintptr_t p)
{
    return p >= hhdm_offset && p - hhdm_offset < PMM_PHYS_LIMIT;
}

/*
 * MEDIUM SLABS (K838)
 * Objects of 1-8 KiB used to be large blocks: whole mapped pages behind a
 * guard page - a 4096-byte buffer took two pages and a mapping, and every
 * one freed beyond the few kept meant a TLB shootdown. Now 2048, 4096 and
 * 8192 are slab classes too, in slabs of MEDIUM_SPAN (8 pages at a 32 KiB
 * boundary, pmm_alloc_pages_aligned), with exactly 16, 8 or 4 slots.
 *
 * Their headers live outside the slots: in a slab, every byte - page
 * starts included - is some block's, which its user may fill with
 * anything, a copy of a header among it. So the heap never reads a
 * header from inside a medium span. It keeps its own table, one LEAF per
 * 4 MiB of physical memory (made when the first medium slab there is),
 * with one header slot per 32 KiB span; a slot holds a live header only
 * while its magic is set, set last when the slab is made, cleared first
 * when it goes. A block's slab is then found from its address alone
 * (slab_of): a live entry for its span means medium, else it is a small
 * slab whose header starts its page, as before. The table is read
 * without the heap lock (kfree's own fast path): a leaf pointer, once
 * set, never changes.
 */
#define LEAF_SPANS 128                  /* 128 x 32 KiB = 4 MiB per leaf */
#define LEAF_BYTES (LEAF_SPANS * MEDIUM_ENTRY_SIZE)
#define LEAF_PAGES (LEAF_BYTES / PAGE_SIZE)
STATIC_ASSERT(LEAF_BYTES % PAGE_SIZE == 0, "a leaf is whole pages");
STATIC_ASSERT(MEDIUM_SPAN == MEDIUM_SPAN_PAGES * PAGE_SIZE, "span size");
static uint8_t **medium_leaves;         /* vmm_alloc'd at kheap_init */
static uint64_t medium_leaf_count;

/* The live medium header for the span holding direct-map address `p`,
 * or NULL. No lock needed. */
static struct slab *medium_slab_at(uintptr_t p)
{
    uint64_t span = virt_to_phys((const void *)p) / MEDIUM_SPAN;
    uint64_t leaf = span / LEAF_SPANS;
    if (leaf >= medium_leaf_count)
        return NULL;
    uint8_t *l = __atomic_load_n(&medium_leaves[leaf], __ATOMIC_ACQUIRE);
    if (l == NULL)
        return NULL;
    struct slab *s = (struct slab *)(l + (span % LEAF_SPANS) * MEDIUM_ENTRY_SIZE);
    return __atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == SLAB_MAGIC ? s : NULL;
}

/* The slab a direct-map address belongs to: its medium header, else the
 * start of its page (a small slab's header, still to be checked). */
static inline struct slab *slab_of(uintptr_t p)
{
    struct slab *m = medium_slab_at(p);
    return m != NULL ? m : (struct slab *)ALIGN_DOWN(p, PAGE_SIZE);
}

/* ------------------------------------------------------- slab headers -- */

static uint64_t slab_seal(const struct slab *s)
{
    uint64_t h = mix64((uintptr_t)s ^ SLAB_MAGIC);
    h = mix64(h ^ ((uint64_t)s->class_index << 32 | s->slot_size));
    h = mix64(h ^ ((uint64_t)s->capacity << 32 | s->first_slot));
    h = mix64(h ^ (uint64_t)(uintptr_t)s->slots);
    return h;
}

static inline uint8_t *slot_address(const struct slab *s, uint32_t index)
{
    return s->slots + (uint64_t)index * s->slot_size;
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
    uintptr_t first = (uintptr_t)s->slots;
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
static const char *slab_fixed_problem(const struct slab *s)
{
    if (s->magic != SLAB_MAGIC)
        return "the slab's magic number is gone";
    if (s->class_index >= CLASS_COUNT)
        return "the slab's size class is out of range";
    const struct class_layout *l = &layouts[s->class_index];
    if (s->slot_size != class_sizes[s->class_index] || s->capacity != l->capacity ||
        s->first_slot != l->first_slot)
        return "the slab's slot size or capacity doesn't match its class";
    /* Where its slots are: right after a small slab's header in its own
     * page; a medium slab's span, whose table entry must be this very
     * header (MEDIUM SLABS). */
    if (class_is_medium(s->class_index)) {
        uintptr_t slots = (uintptr_t)s->slots;
        if (!in_direct_map(slots) || !IS_ALIGNED(slots, MEDIUM_SPAN) ||
            medium_slab_at(slots) != s)
            return "the medium slab's slots are not its own span";
    } else if (!IS_ALIGNED((uintptr_t)s, PAGE_SIZE) || s->slots != (uint8_t *)s + s->first_slot) {
        return "the slab's slots are not in its own page";
    }
    if (s->seal != slab_seal(s))
        return "the slab header's seal doesn't match (header overwritten)";
    return NULL;
}

/*
 * The FIXED fields (above) can be checked without heap_lock: they never
 * change while the slab lives. The rest below changes under heap_lock
 * only, so the whole check needs it.
 */
static const char *slab_problem(const struct slab *s)
{
    const char *fixed = slab_fixed_problem(s);
    if (fixed != NULL)
        return fixed;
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

/* Poison a free slot from byte `from` on: 8 in a slab's free list (the
 * first 8 bytes hold the link; next_free_slot checks that one), 0 in a
 * CPU's stash (no link there). */
static void poison_slot(uint8_t *slot, uint32_t size, uint32_t from)
{
    memset(slot + from, POISON_BYTE, size - from);
}

/* First damaged byte of a free slot's poison from byte `from` on, or -1
 * if intact. A word at a time where it can (slots are 16-byte aligned). */
static int poison_damage(const struct slab *s, const uint8_t *slot, uint32_t from)
{
    const uint64_t poison = 0x0101010101010101ull * POISON_BYTE;
    uint32_t i = from;
    for (; i + 8 <= s->slot_size; i += 8) {
        if (*(const uint64_t *)(slot + i) != poison)
            break;
    }
    for (; i < s->slot_size; i++) {
        if (slot[i] != POISON_BYTE)
            return (int)i;
    }
    return -1;
}

/* A slot's recorded size (0: not in use), read or swapped in one step:
 * kfree on another CPU may swap it at the same moment (a double free). */
static inline uint16_t requested_load(struct slab *s, uint32_t index)
{
    return __atomic_load_n(&slab_requested(s)[index], __ATOMIC_ACQUIRE);
}

static inline uint16_t requested_swap(struct slab *s, uint32_t index, uint16_t value)
{
    return __atomic_exchange_n(&slab_requested(s)[index], value, __ATOMIC_ACQ_REL);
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
/* A medium slab's header slot, its leaf made first if need be (heap_lock
 * held); NULL with no page for the leaf. */
static struct slab *medium_entry(phys_addr_t span)
{
    uint64_t index = span / MEDIUM_SPAN;
    uint64_t leaf = index / LEAF_SPANS;
    KASSERT(leaf < medium_leaf_count);  /* the bitmap covers the span */
    uint8_t *l = medium_leaves[leaf];
    if (l == NULL) {
        phys_addr_t pages = pmm_alloc_pages(LEAF_PAGES);
        if (pages == PHYS_NULL)
            return NULL;
        l = phys_to_virt(pages);
        memset(l, 0, LEAF_BYTES);
        __atomic_store_n(&medium_leaves[leaf], l, __ATOMIC_RELEASE);
        medium_table_pages += LEAF_PAGES;
    }
    return (struct slab *)(l + (index % LEAF_SPANS) * MEDIUM_ENTRY_SIZE);
}

static struct slab *slab_create(int class_index)
{
    struct slab *s;
    uint8_t *slots;
    if (class_is_medium((uint32_t)class_index)) {
        phys_addr_t span = pmm_alloc_pages_aligned(MEDIUM_SPAN_PAGES);
        if (span == PHYS_NULL)
            return NULL;
        s = medium_entry(span);
        if (s == NULL) {
            pmm_free_pages(span, MEDIUM_SPAN_PAGES);
            return NULL;
        }
        memset(s, 0, MEDIUM_ENTRY_SIZE);
        slots = phys_to_virt(span);
    } else {
        phys_addr_t page = pmm_alloc_page();
        if (page == PHYS_NULL)
            return NULL;
        s = phys_to_virt(page);
        memset(s, 0, layouts[class_index].first_slot);
        slots = (uint8_t *)s + layouts[class_index].first_slot;
    }
    s->slots = slots;
    s->class_index = (uint32_t)class_index;
    s->slot_size = class_sizes[class_index];
    s->capacity = layouts[class_index].capacity;
    s->first_slot = layouts[class_index].first_slot;
    s->seal = slab_seal(s);
    s->free_count = s->capacity;
    /* Live from here (a medium one is found by its magic, MEDIUM SLABS):
     * set after everything else, though nobody has a block of it yet. */
    __atomic_store_n(&s->magic, SLAB_MAGIC, __ATOMIC_RELEASE);

    /* Chain the slots: slot 0 -> slot 1 -> ... -> NULL, all poisoned. */
    for (uint32_t i = 0; i < s->capacity; i++) {
        uint8_t *slot = slot_address(s, i);
        *(void **)slot = (i + 1 < s->capacity) ? slot_address(s, i + 1) : NULL;
        poison_slot(slot, s->slot_size, sizeof(void *));
    }
    s->free_list = slot_address(s, 0);
    all_push(s);
    slab_pages += class_is_medium(s->class_index) ? MEDIUM_SPAN_PAGES : 1;
    return s;
}

/* Give a completely free slab's pages back. Caller holds heap_lock. */
static void slab_destroy(struct slab *s)
{
    all_remove(s);
    bool medium = class_is_medium(s->class_index);
    phys_addr_t pages = virt_to_phys(medium ? (const void *)s->slots : (const void *)s);
    __atomic_store_n(&s->magic, 0, __ATOMIC_RELEASE);  /* gone before its pages */
    s->seal = 0;
    if (medium) {
        slab_pages -= MEDIUM_SPAN_PAGES;
        pmm_free_pages(pages, MEDIUM_SPAN_PAGES);
    } else {
        slab_pages--;
        pmm_free_page(pages);
    }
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
    struct slab *s = medium_slab_at(p);     /* (MEDIUM SLABS) */
    if (s == NULL) {
        uint64_t magic;
        if (probe_read_u64((const void *)page, &magic) < 0 || magic != SLAB_MAGIC)
            return KHEAP_NOT_HEAP;
        s = (struct slab *)page;
    }
    *why = slab_problem(s);
    if (*why != NULL)
        return KHEAP_CORRUPT;
    uint32_t index;
    if (!slot_index(s, p, &index))
        return KHEAP_NOT_START;
    /* Not allocated: in its slab's free list. Allocated with no recorded
     * size: in a CPU's stash. Both are free. */
    uint16_t requested = requested_load(s, index);
    if (!slot_allocated(s, index) || requested == 0)
        return KHEAP_FREED;
    if (requested > s->slot_size) {
        *why = "the slot's recorded size is larger than the slot";
        return KHEAP_CORRUPT;
    }
    if (poison_damage(s, (const uint8_t *)p, requested) >= 0) {
        *why = "the bytes after the size asked for were written (buffer overflow)";
        return KHEAP_CORRUPT;
    }
    b->large = false;
    b->slab = s;
    b->index = index;
    b->usable = s->slot_size;
    b->requested = requested;
    return KHEAP_OK;
}

/*
 * The checks kfree makes on a small block WITHOUT heap_lock (PER-CPU
 * CACHES): the page is one the page allocator handed out and holds a
 * slab whose FIXED fields are intact, and `p` is the start of one of its
 * slots. Whether the slot is in use is decided by the caller, with the
 * atomic swap of its recorded size.
 */
static enum kheap_status find_small_unlocked(const void *ptr, struct slab **slab,
                                             uint32_t *index, const char **why)
{
    uintptr_t p = (uintptr_t)ptr;
    *why = NULL;
    if (!in_direct_map(p))
        return KHEAP_NOT_HEAP;
    uintptr_t page = ALIGN_DOWN(p, PAGE_SIZE);
    if (pmm_check_free_page_unlocked(virt_to_phys((const void *)page)) != PMM_FREE_OK)
        return KHEAP_NOT_HEAP;
    struct slab *s = medium_slab_at(p);     /* (MEDIUM SLABS) */
    if (s == NULL) {
        uint64_t magic;
        if (probe_read_u64((const void *)page, &magic) < 0 || magic != SLAB_MAGIC)
            return KHEAP_NOT_HEAP;
        s = (struct slab *)page;
    }
    *why = slab_fixed_problem(s);
    if (*why != NULL)
        return KHEAP_CORRUPT;
    if (!slot_index(s, p, index))
        return KHEAP_NOT_START;
    *slab = s;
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
        if (class_is_medium((uint32_t)i)) {
            /* Slots only; the header is in the table (MEDIUM SLABS). */
            layouts[i].capacity = MEDIUM_SPAN / class_sizes[i];
            layouts[i].first_slot = 0;
            KASSERT(MEDIUM_SPAN % class_sizes[i] == 0 &&
                    layouts[i].capacity <= MEDIUM_MAX_SLOTS);
            continue;
        }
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
    /* The medium headers' table: a leaf pointer per 4 MiB of what the page
     * allocator manages (16 GiB: 32 KiB), leaves made as needed. */
    uint64_t spans = ALIGN_UP(pmm_page_limit(), MEDIUM_SPAN_PAGES) / MEDIUM_SPAN_PAGES;
    medium_leaf_count = ALIGN_UP(spans, LEAF_SPANS) / LEAF_SPANS;
    size_t table_pages = ALIGN_UP(medium_leaf_count * sizeof(uint8_t *), PAGE_SIZE) / PAGE_SIZE;
    medium_leaves = vmm_alloc(table_pages, VMM_WRITE);      /* zeroed */
    if (medium_leaves == NULL)
        panic("kheap_init: no memory for the medium slabs' table (%zu pages)", table_pages);
    medium_table_pages += table_pages;
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        cpu_caches[i].lock = (struct spinlock)SPINLOCK_INIT("kheap cpu cache");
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
    large_bytes += pages * PAGE_SIZE - LARGE_HEADER_SIZE;
    out_bytes += pages * PAGE_SIZE - LARGE_HEADER_SIZE;
    large_requested += size;
    large_pages += pages;
    large_live++;
    note_peak();
    spin_unlock_irqrestore(&heap_lock, flags);
    return block + LARGE_HEADER_SIZE;
}

/*
 * Fill CPU stash `c` of class `ci` (empty) with half its limit of free
 * slots from the slabs, making slabs as needed; fewer, or none, when no
 * page is left. The caller holds the stash's lock (interrupts off). The
 * slots become "allocated" in their slabs with no recorded size, and are
 * poisoned whole.
 */
/* Test switch: medium classes find no slot and no span (K838's fallback). */
static bool medium_refused_for_tests;

void kheap_refuse_medium_slabs_for_tests(bool refuse)
{
    __atomic_store_n(&medium_refused_for_tests, refuse, __ATOMIC_RELAXED);
}

/* `kheap_guard` (K841): medium sizes as large blocks, behind guard pages. */
static bool medium_guarded;

void kheap_set_medium_guard(bool on)
{
    __atomic_store_n(&medium_guarded, on, __ATOMIC_RELAXED);
}

bool kheap_medium_guard(void)
{
    return __atomic_load_n(&medium_guarded, __ATOMIC_RELAXED);
}

static void cache_refill(struct cpu_cache *c, int ci)
{
    if (class_is_medium(ci) && __atomic_load_n(&medium_refused_for_tests, __ATOMIC_RELAXED))
        return;
    struct size_class *cls = &classes[ci];
    uint32_t want = cache_limit(ci) / 2;
    uint32_t had = c->count[ci];
    spin_lock(&heap_lock);
    while (c->count[ci] < want) {
        struct slab *s = cls->partial;
        if (s == NULL) {
            /* Reuse the cached empty slab, or make a new one. */
            s = cls->empty_cache;
            cls->empty_cache = NULL;
            if (s == NULL)
                s = slab_create(ci);
            if (s == NULL)
                break;
            partial_push(cls, s);
        }
        /* The slab and the slots we're about to take must be intact. */
        const char *why = slab_problem(s);
        if (why != NULL || s->free_count == 0 || s->class_index != (uint32_t)ci) {
            spin_unlock(&heap_lock);
            panic("kmalloc: slab %p of the %u-byte class is damaged: %s", (void *)s,
                  class_sizes[ci], why != NULL ? why : "it is full or in the wrong list");
        }
        while (s->free_count > 0 && c->count[ci] < want) {
            uint8_t *slot = s->free_list;
            int damaged = poison_damage(s, slot, sizeof(void *));
            if (damaged >= 0) {
                spin_unlock(&heap_lock);
                panic("kheap: memory at %p was modified after being freed "
                      "(use-after-free; byte %d of a %u-byte block)", (void *)slot, damaged,
                      s->slot_size);
            }
            s->free_list = next_free_slot(s, slot);
            s->free_count--;
            uint32_t index;
            KASSERT(slot_index(s, (uintptr_t)slot, &index));
            if (requested_load(s, index) != 0) {
                spin_unlock(&heap_lock);
                panic("kheap: free block %p has a recorded size (heap damaged)", (void *)slot);
            }
            s->allocated[index / 64] |= 1ull << (index % 64);
            poison_slot(slot, s->slot_size, 0);     /* the link, too */
            c->objects[ci][c->count[ci]++] = slot;
            class_out[ci]++;
            out_bytes += s->slot_size;
        }
        if (s->free_count == 0)
            partial_remove(cls, s);     /* full: no longer in the "partial" list */
    }
    note_peak();
    spin_unlock(&heap_lock);
    if (c->count[ci] > had)
        c->refills++;
}

/*
 * Give the last `n` slots of stash `c`, class `ci`, back to their slabs.
 * The caller holds the stash's lock and heap_lock. Each slot is checked
 * as a kfree checked it before stashes existed: slab header, slot, and
 * its poison - which no one may have touched since it was freed.
 */
static void cache_drain_locked(struct cpu_cache *c, int ci, uint32_t n)
{
    KASSERT(n <= c->count[ci]);
    struct size_class *cls = &classes[ci];
    for (uint32_t k = 0; k < n; k++) {
        uint8_t *slot = c->objects[ci][--c->count[ci]];
        struct slab *s = slab_of((uintptr_t)slot);
        const char *why = slab_problem(s);
        uint32_t index;
        if (why == NULL && s->class_index != (uint32_t)ci)
            why = "it is in the wrong class";
        if (why == NULL && !slot_index(s, (uintptr_t)slot, &index))
            why = "a cached block is not at a slot boundary";
        if (why == NULL && (!slot_allocated(s, index) || requested_load(s, index) != 0))
            why = "a cached block is not marked as cached";
        if (why != NULL) {
            spin_unlock(&heap_lock);
            panic("kheap: slab %p of the %u-byte class is damaged: %s", (void *)s,
                  class_sizes[ci], why);
        }
        int damaged = poison_damage(s, slot, 0);
        if (damaged >= 0) {
            spin_unlock(&heap_lock);
            panic("kheap: memory at %p was modified after being freed "
                  "(use-after-free; byte %d of a %u-byte block)", (void *)slot, damaged,
                  s->slot_size);
        }
        *(void **)slot = s->free_list;
        s->free_list = slot;
        s->allocated[index / 64] &= ~(1ull << (index % 64));
        s->free_count++;
        class_out[ci]--;
        out_bytes -= s->slot_size;

        if (s->free_count == 1)
            partial_push(cls, s);       /* was full: has a free slot again */
        if (s->free_count == s->capacity) {
            /* Completely empty. Keep ONE empty slab per class for quick
             * reuse; give any other back to the page allocator. */
            partial_remove(cls, s);
            if (cls->empty_cache == NULL)
                cls->empty_cache = s;
            else
                slab_destroy(s);
        }
    }
}

size_t kheap_drain_cpu_caches(void)
{
    if (!initialized)
        return 0;
    size_t drained = 0;
    uint32_t cpus = cpu_count();
    for (uint32_t i = 0; i < cpus; i++) {
        struct cpu_cache *c = &cpu_caches[i];
        uint64_t flags = spin_lock_irqsave(&c->lock);
        spin_lock(&heap_lock);
        for (int ci = 0; ci < CLASS_COUNT; ci++) {
            drained += c->count[ci];
            c->drains += c->count[ci] > 0;
            cache_drain_locked(c, ci, c->count[ci]);
        }
        spin_unlock(&heap_lock);
        spin_unlock_irqrestore(&c->lock, flags);
    }
    return drained;
}

static void *kmalloc_untracked(size_t size)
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
    if (ci < 0 || (class_is_medium(ci) && __atomic_load_n(&medium_guarded, __ATOMIC_RELAXED)))
        return alloc_large(size);

    uint64_t flags;
    struct cpu_cache *c = lock_my_cache(&flags);
    if (c->count[ci] == 0) {
        c->misses++;
        cache_refill(c, ci);
    } else {
        c->hits++;
    }
    if (c->count[ci] == 0) {
        /* No free slot in the slabs and no page for a new one - but other
         * CPUs' stashes may hold free slots of this class. Give them all
         * back and try once more (on whatever CPU this is then). */
        spin_unlock_irqrestore(&c->lock, flags);
        kheap_drain_cpu_caches();
        c = lock_my_cache(&flags);
        if (c->count[ci] == 0)
            cache_refill(c, ci);
        if (c->count[ci] == 0) {
            spin_unlock_irqrestore(&c->lock, flags);
            /* A medium class needs 8 free pages in a row, 32 KiB aligned;
             * free memory in scattered pages may have none. The block
             * fits a large one too (page by page, as before K838): take
             * that rather than fail with plenty of memory free. */
            if (class_is_medium(ci))
                return alloc_large(size);
            count_failure();
            return NULL;
        }
    }

    uint8_t *slot = c->objects[ci][--c->count[ci]];
    struct slab *s = slab_of((uintptr_t)slot);
    /* The slot was checked when it entered the stash; its slab's header
     * and its poison could have been hit since. */
    const char *why = slab_fixed_problem(s);
    if (why != NULL || s->class_index != (uint32_t)ci) {
        spin_unlock_irqrestore(&c->lock, flags);
        panic("kmalloc: slab %p of the %u-byte class is damaged: %s", (void *)s,
              class_sizes[ci], why != NULL ? why : "it is in the wrong class");
    }
    int damaged = poison_damage(s, slot, 0);
    if (damaged >= 0) {
        spin_unlock_irqrestore(&c->lock, flags);
        panic("kheap: memory at %p was modified after being freed "
              "(use-after-free; byte %d of a %u-byte block)", (void *)slot, damaged,
              s->slot_size);
    }
    uint32_t index;
    KASSERT(slot_index(s, (uintptr_t)slot, &index));
    if (requested_swap(s, index, (uint16_t)size) != 0) {
        spin_unlock_irqrestore(&c->lock, flags);
        panic("kmalloc: block %p in this CPU's cache was in use (heap damaged)", (void *)slot);
    }
    c->requested += (int64_t)size;
    spin_unlock_irqrestore(&c->lock, flags);
    return slot;
}

void *kmalloc(size_t size)
{
    void *p = kmalloc_untracked(size);
    /* A leak test's allocation record (kheap_track.h): one branch when off. */
    if (__builtin_expect(__atomic_load_n(&kheap_tracking, __ATOMIC_RELAXED), 0))
        kheap_track_note_alloc(p, size, (uint64_t)__builtin_frame_address(0));
    return p;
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

/* kfree of a small block: into this CPU's stash (PER-CPU CACHES). */
static void free_small(void *ptr)
{
    uint64_t flags;
    struct cpu_cache *c = lock_my_cache(&flags);
    struct slab *s = NULL;
    uint32_t index = 0;
    const char *why;
    enum kheap_status status = find_small_unlocked(ptr, &s, &index, &why);
    uint16_t requested = 0;
    if (status == KHEAP_OK) {
        /* Its recorded size, swapped to 0 in one step: 0 already means it
         * was free (in a slab or in some CPU's stash) - a double free,
         * caught even when two CPUs free it at the same moment. */
        requested = requested_swap(s, index, 0);
        if (requested == 0) {
            status = KHEAP_FREED;
        } else if (requested > s->slot_size ||
                   !((__atomic_load_n(&s->allocated[index / 64], __ATOMIC_ACQUIRE) >>
                      (index % 64)) & 1)) {
            status = KHEAP_CORRUPT;
            why = "a block in use is not marked allocated, or its size is impossible";
        }
    }
    if (status != KHEAP_OK) {
        spin_unlock_irqrestore(&c->lock, flags);
        if (status == KHEAP_CORRUPT)
            panic("kfree(%p): heap memory is damaged: %s", ptr, why);
        panic("kfree(%p): %s", ptr, kheap_status_name(status));
    }

    /* The tail after the size asked for is still the poison it was handed
     * out with, or the block was overrun (K841). */
    int overrun = poison_damage(s, ptr, requested);
    if (overrun >= 0) {
        spin_unlock_irqrestore(&c->lock, flags);
        panic("kfree(%p): written past its end (buffer overflow): byte %d of a block of %u "
              "bytes asked for, in a %u-byte slot", ptr, overrun, requested, s->slot_size);
    }
    int ci = (int)s->class_index;
    poison_slot(ptr, requested, 0);         /* the tail is poison already */
    c->requested -= requested;
    if (c->count[ci] == cache_limit(ci)) {
        /* Full: half of it goes back to the slabs. */
        spin_lock(&heap_lock);
        cache_drain_locked(c, ci, cache_limit(ci) / 2);
        spin_unlock(&heap_lock);
        c->drains++;
    }
    c->objects[ci][c->count[ci]++] = ptr;
    spin_unlock_irqrestore(&c->lock, flags);
}

void kfree(void *ptr)
{
    if (ptr == NULL)
        return;
    if (!initialized)
        panic("kfree(%p): called before kheap_init() (boot order bug)", ptr);
    /* Dropped from the record first, before the address can be reused. */
    if (__builtin_expect(__atomic_load_n(&kheap_tracking, __ATOMIC_RELAXED), 0))
        kheap_track_note_free(ptr);

    /* Large blocks live in the VMM's kernel area, slabs in the direct map. */
    if (!vmm_in_kernel_area((uintptr_t)ptr)) {
        free_small(ptr);
        return;
    }

    uint64_t flags = spin_lock_irqsave(&heap_lock);
    struct block b;
    find_live_block("kfree", ptr, &b, flags);
    KASSERT(b.large);

    /* The registry is authoritative: the size comes from there. */
    uintptr_t base = b.record->base;
    uint64_t pages = b.record->pages;
    b.record->base = RECORD_DELETED;
    registry_live--;
    registry_deleted++;
    large_bytes -= b.usable;
    out_bytes -= b.usable;
    large_requested -= b.requested;
    large_pages -= pages;
    large_live--;
    ((struct large_header *)base)->magic = 0;
    spin_unlock_irqrestore(&heap_lock, flags);
    release_large(base, pages);     /* kept for reuse, or unmapped */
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

    /* This CPU's stash lock first (the lock order), for its part of
     * live_requested; then heap_lock to find the block. */
    uint64_t flags;
    struct cpu_cache *c = lock_my_cache(&flags);
    spin_lock(&heap_lock);
    struct block b;
    const char *why;
    enum kheap_status status = find_block(ptr, &b, &why);
    if (status != KHEAP_OK) {
        spin_unlock(&heap_lock);
        spin_unlock_irqrestore(&c->lock, flags);
        if (status == KHEAP_CORRUPT)
            panic("krealloc(%p): heap memory is damaged: %s", ptr, why);
        panic("krealloc(%p): %s", ptr, kheap_status_name(status));
    }
    if (new_size <= b.usable) {
        /* Fits where it is: only the requested size changes. */
        if (b.large) {
            large_requested = large_requested - b.requested + new_size;
            b.record->requested = new_size;
            struct large_header *h = (struct large_header *)b.record->base;
            h->requested = new_size;
            h->seal = large_seal(b.record->base, b.record->pages, new_size);
        } else {
            /* Shrunk: the bytes given up become the tail, poisoned
             * (K841). Grown: the tail was poison and stays so past
             * new_size. */
            if (new_size < b.requested)
                memset((uint8_t *)ptr + new_size, POISON_BYTE, b.requested - new_size);
            /* (Swapped, not stored: a racing kfree of this block - a bug
             * of the caller - must still find a size, or none.) */
            requested_swap(b.slab, b.index, (uint16_t)new_size);
            c->requested += (int64_t)new_size - (int64_t)b.requested;
        }
        spin_unlock(&heap_lock);
        spin_unlock_irqrestore(&c->lock, flags);
        return ptr;
    }
    spin_unlock(&heap_lock);
    spin_unlock_irqrestore(&c->lock, flags);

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

/*
 * Take every CPU's stash lock, in CPU order, then heap_lock: the stashes
 * and the slabs at one moment (statistics, consistency check). Returns
 * the interrupt state for unlock_everything; *cpus gets how many stashes
 * were locked (a CPU started later has empty ones).
 */
static uint64_t lock_everything(uint32_t *cpus)
{
    uint64_t flags = irq_save();
    *cpus = cpu_count();
    for (uint32_t i = 0; i < *cpus; i++)
        spin_lock(&cpu_caches[i].lock);
    spin_lock(&heap_lock);
    return flags;
}

static void unlock_everything(uint32_t cpus, uint64_t flags)
{
    raw_spin_unlock(&heap_lock);
    preempt_enable_no_resched();
    for (uint32_t i = cpus; i-- > 0;) {
        raw_spin_unlock(&cpu_caches[i].lock);
        preempt_enable_no_resched();
    }
    irq_restore(flags);
    preempt_check_resched();
}

/* A recorded size no real block has (sizes are at most 8192): the
 * consistency check marks the stashed slots it has seen with it. */
#define SEEN_MARK 0xFFFF
STATIC_ASSERT(LARGEST_CLASS < SEEN_MARK, "SEEN_MARK must not be a real size");

bool kheap_check_consistency(char *problem, size_t size)
{
    if (problem != NULL && size > 0)
        problem[0] = '\0';
    if (!initialized)
        return true;

    bool ok = true;
    uint32_t cpus;
    uint64_t flags = lock_everything(&cpus);
    uint64_t slabs = 0, slab_pages_found = 0;
    uint64_t out[CLASS_COUNT] = { 0 }, cached[CLASS_COUNT] = { 0 };
    uint64_t requested = 0;
    /* How far the stashes were marked "seen" (part 3), to undo it. */
    uint32_t marked_cpu = 0, marked_class = 0, marked_at = 0;
    bool marking = false;

    /* 1. Every slab: header, bitmap, free list, poison, recorded sizes. */
    for (struct slab *s = all_slabs; s != NULL; s = s->all_next) {
        uint64_t magic;
        /* (slab_problem proves where a header may be: its page's start, or
         * its span's entry in the medium table.) */
        if (!in_direct_map((uintptr_t)s) || !IS_ALIGNED((uintptr_t)s, 16) ||
            probe_read_u64(s, &magic) < 0)
            FAIL("slab list leads to %p, not a slab header", (void *)s);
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
            int damaged = poison_damage(s, slot, sizeof(void *));
            if (damaged >= 0)
                FAIL("freed block %p was modified after being freed (byte %d)",
                     (void *)slot, damaged);
            slot = *(uint8_t **)slot;
        }
        if (free_slots != s->free_count)
            FAIL("slab %p: free list has %u slots, free count says %u", (void *)s,
                 free_slots, s->free_count);

        slab_pages_found += class_is_medium(s->class_index) ? MEDIUM_SPAN_PAGES : 1;
        out[s->class_index] += s->capacity - s->free_count;
        for (uint32_t i = 0; i < s->capacity; i++) {
            uint16_t r = requested_load(s, i);
            if (!slot_allocated(s, i)) {
                if (r != 0)
                    FAIL("slab %p slot %u: free, but with a recorded size %u", (void *)s, i, r);
                continue;
            }
            if (r == 0) {
                /* In a CPU's stash: free, and poisoned whole. */
                cached[s->class_index]++;
                int damaged = poison_damage(s, slot_address(s, i), 0);
                if (damaged >= 0)
                    FAIL("freed block %p was modified after being freed (byte %d)",
                         (void *)slot_address(s, i), damaged);
                continue;
            }
            if (r > s->slot_size)
                FAIL("slab %p slot %u: recorded size %u is impossible", (void *)s, i, r);
            int overrun = poison_damage(s, slot_address(s, i), r);
            if (overrun >= 0)
                FAIL("block %p was written past its end (byte %d of %u asked for)",
                     (void *)slot_address(s, i), overrun, r);
            requested += r;
        }
    }
    if (slab_pages_found != slab_pages)
        FAIL("%lu slab pages found, %lu counted", slab_pages_found, slab_pages);
    for (int i = 0; i < CLASS_COUNT; i++)
        if (out[i] != class_out[i])
            FAIL("%u-byte class: %lu blocks taken from the slabs, %lu counted",
                 class_sizes[i], out[i], class_out[i]);

    /* 2. Every large block: its header against the registry. */
    uint64_t blocks = 0, pages = 0, large_asked = 0;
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
        large_asked += r->requested;
    }
    if (blocks != large_live || blocks != registry_live || pages != large_pages ||
        pages * PAGE_SIZE - blocks * LARGE_HEADER_SIZE != large_bytes)
        FAIL("%lu large blocks (%lu pages) registered, %lu (%lu pages) counted", blocks,
             pages, large_live, large_pages);
    if (large_asked != large_requested)
        FAIL("%lu bytes requested by large blocks, %lu counted", large_asked, large_requested);

    /* 3. The CPUs' stashes: every entry a stashed slot of its class (seen
     *    once: marked SEEN_MARK as it is visited, undone below), as many
     *    entries as stashed slots; the CPUs' parts of the requested bytes
     *    add up to what the live small blocks recorded. */
    int64_t small_asked = 0;
    uint64_t entries[CLASS_COUNT] = { 0 };
    marking = true;
    for (uint32_t cpu = 0; cpu < cpus; cpu++) {
        struct cpu_cache *c = &cpu_caches[cpu];
        small_asked += c->requested;
        for (int ci = 0; ci < CLASS_COUNT; ci++) {
            if (c->count[ci] > cache_limit(ci))
                FAIL("CPU %u's %u-byte cache claims %u blocks (at most %u)", cpu,
                     class_sizes[ci], c->count[ci], cache_limit(ci));
            for (uint32_t k = 0; k < c->count[ci]; k++) {
                uintptr_t p = (uintptr_t)c->objects[ci][k];
                uintptr_t page = ALIGN_DOWN(p, PAGE_SIZE);
                uint64_t magic;
                struct slab *s = in_direct_map(p) ? slab_of(p) : NULL;
                uint32_t index;
                if (s == NULL ||
                    pmm_check_free(virt_to_phys((const void *)page), 1) != PMM_FREE_OK ||
                    probe_read_u64(s, &magic) < 0 || magic != SLAB_MAGIC ||
                    slab_problem(s) != NULL || s->class_index != (uint32_t)ci ||
                    !slot_index(s, p, &index))
                    FAIL("CPU %u's %u-byte cache holds %p, not a slot of that class", cpu,
                         class_sizes[ci], (void *)p);
                uint16_t r = requested_load(s, index);
                if (!slot_allocated(s, index) || (r != 0 && r != SEEN_MARK))
                    FAIL("CPU %u's cache holds %p, which is not marked as cached", cpu,
                         (void *)p);
                if (r == SEEN_MARK)
                    FAIL("block %p is in the CPUs' caches twice", (void *)p);
                requested_swap(s, index, SEEN_MARK);
                marked_cpu = cpu;
                marked_class = (uint32_t)ci;
                marked_at = k + 1;
                entries[ci]++;
            }
        }
    }
    for (int i = 0; i < CLASS_COUNT; i++)
        if (entries[i] != cached[i])
            FAIL("%u-byte class: %lu blocks marked as cached, %lu in the CPUs' caches",
                 class_sizes[i], cached[i], entries[i]);
    if (small_asked < 0 || (uint64_t)small_asked != requested)
        FAIL("%lu bytes requested by live small blocks, %ld counted", requested, small_asked);

    /* 4. Every large block kept for reuse: still poison, still counted. */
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
    /* Undo the SEEN_MARKs of part 3: every stash entry up to the last one
     * marked (in the order part 3 went). */
    if (marking && marked_at > 0) {
        for (uint32_t cpu = 0; cpu <= marked_cpu; cpu++) {
            for (uint32_t ci = 0; ci < CLASS_COUNT; ci++) {
                if (cpu == marked_cpu && ci > marked_class)
                    break;
                uint32_t upto = cpu == marked_cpu && ci == marked_class
                                ? marked_at : cpu_caches[cpu].count[ci];
                for (uint32_t k = 0; k < upto && k < cache_limit((int)ci); k++) {
                    uintptr_t p = (uintptr_t)cpu_caches[cpu].objects[ci][k];
                    struct slab *s = slab_of(p);
                    uint32_t index;
                    /* Every one of these passed the checks above. */
                    if (slot_index(s, p, &index) && requested_load(s, index) == SEEN_MARK)
                        requested_swap(s, index, 0);
                }
            }
        }
    }
    unlock_everything(cpus, flags);
    return ok;
}
#undef FAIL

/*
 * Empty the CPUs' stashes (PER-CPU CACHES), then give back the one empty
 * slab each class keeps for quick reuse (see cache_drain_locked), and the
 * large blocks kept for reuse (LARGE BLOCKS KEPT FOR REUSE). Nothing is lost: the next allocation just takes fresh pages.
 * Used where the exact number of free pages matters - a memory-leak test
 * compares it before and after some work, and whether a class happens to
 * hold a cached empty slab at that moment depends on the order of the
 * last few frees, not on whether anything leaked.
 */
size_t kheap_trim(void)
{
    /* The CPUs' stashes first: their slots keep slabs alive. */
    kheap_drain_cpu_caches();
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
    /* During a panic, read without the locks: the crash may have happened
     * while one was held, and a slightly stale number beats a hang. */
    bool locked = !panic_in_progress() && initialized;
    uint32_t cpus = cpu_count();
    uint64_t flags = locked ? lock_everything(&cpus) : 0;
    /* Slots in the CPUs' stashes are free: out of the slabs, not in use. */
    int64_t small_requested = 0;
    uint64_t cached_total = 0;
    stats->live_allocations = large_live;
    stats->live_bytes = large_bytes;
    for (int i = 0; i < CLASS_COUNT; i++) {
        uint64_t cached = 0;
        for (uint32_t cpu = 0; cpu < cpus; cpu++)
            cached += cpu_caches[cpu].count[i];
        uint64_t live = class_out[i] >= cached ? class_out[i] - cached : 0;
        stats->class_size[i] = class_sizes[i];
        stats->class_live[i] = live;
        stats->live_allocations += live;
        stats->live_bytes += live * class_sizes[i];
        cached_total += cached;
    }
    stats->cpu_cache_hits = stats->cpu_cache_misses = 0;
    stats->cpu_cache_refills = stats->cpu_cache_drains = 0;
    for (uint32_t cpu = 0; cpu < cpus; cpu++) {
        const struct cpu_cache *c = &cpu_caches[cpu];
        small_requested += c->requested;
        stats->cpu_cache_hits += c->hits;
        stats->cpu_cache_misses += c->misses;
        stats->cpu_cache_refills += c->refills;
        stats->cpu_cache_drains += c->drains;
    }
    stats->live_requested = large_requested + (small_requested > 0 ? (uint64_t)small_requested : 0);
    stats->cpu_cached_objects = cached_total;
    stats->slab_pages = slab_pages;
    stats->large_pages = large_pages;
    stats->registry_pages = registry_pages + medium_table_pages;
    /* peak_bytes counts stashed slots as used (PER-CPU CACHES); never
     * below what is live now. */
    stats->peak_bytes = peak_bytes > stats->live_bytes ? peak_bytes : stats->live_bytes;
    stats->failed_allocations = failed_allocations;
    stats->large_live = large_live;
    stats->large_kept_pages = kept_pages;
    if (locked)
        unlock_everything(cpus, flags);
}
