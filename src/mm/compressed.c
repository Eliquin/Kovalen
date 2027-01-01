/*
 * compressed.c - the compressed-memory pool (K851; the contract and the
 * design are in compressed.h and docs/COMPRESSED_MEMORY.md).
 *
 * LZ4 (src/lib/lz4, vendored, built freestanding) does the compression:
 * fast enough that a page comes back in a few microseconds, with a
 * decoder that checks every length against its buffers
 * (LZ4_decompress_safe), so even damaged pool memory can't make it write
 * outside the page.
 *
 * TRUSTED BOOKKEEPING (outside review, K877)
 * What the pool knows about a pool page - its frame, class, which slots
 * are used, its place in the lists - is in a descriptor in the kernel's
 * own memory, never in the pool page: the pool page holds only stored
 * bytes. A handle names the descriptor, not the frame. So damage to a
 * pool page can only damage stored bytes - a load fails with -EIO, the
 * program that owned the page ends, and its address space's teardown
 * frees the handle normally - and a handle never makes the kernel read a
 * frame it doesn't know to be the pool's. (The header used to be in the
 * page: a damaged one was refused at the fault, then made the teardown's
 * free panic, and its list links reached the next allocation.)
 * Descriptors live in pages of their own, reached through a two-level
 * table that only grows; a freed descriptor is reused. Their pages stay
 * (at most one per DESC_PER_PAGE pool pages at the pool's high point).
 *
 * LOCKS
 * pool_lock (a spinlock, interrupts off) guards the class lists and the
 * descriptors. scratch_lock guards the compression state and the
 * output buffer: taken first, then pool_lock to place the result. Loading
 * takes neither: the handle's owner holds the only reference to its slot,
 * and the slot's bytes don't change while it is used.
 */
#include <stdint.h>
#include <stdbool.h>
#include "mm/compressed.h"
#include "mm/pmm.h"
#include "mm/memory.h"
#include "arch/x86_64/paging.h"
#include "boot/boot_info.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/list.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "sync/spinlock.h"
#include "lib/lz4/lz4.h"

#define SLOT_AREA       PAGE_SIZE        /* the whole pool page: slots only */
#define MIN_SLOTS       2
#define MAX_SLOTS       63               /* a 6-bit slot number, 0..62    */
#define LENGTH_BYTES    2                /* each slot starts with its size */
/* The most a stored page may take: half the slot area, less its length. */
#define MAX_STORED      (SLOT_AREA / MIN_SLOTS - LENGTH_BYTES)

/* One per pool page, in the kernel's memory (TRUSTED BOOKKEEPING). */
struct pool_desc {
    struct list_node node;      /* in partial[slots] while it has room  */
    uint64_t         used;      /* bit s: slot s holds a page           */
    phys_addr_t      frame;     /* the pool page; PHYS_NULL: desc free  */
    uint32_t         next_free; /* the free descriptors' list           */
    uint32_t         index;     /* its own index (what handles carry)   */
    uint16_t         size;      /* bytes per slot (length included)     */
    uint8_t          slots;     /* slots in this page                   */
    uint8_t          used_count;
    uint32_t         gen;       /* bumped each time it is freed; never
                                   past COMPRESSED_GEN_MAX (K1771)      */
};
#define DESC_PER_PAGE   (PAGE_SIZE / sizeof(struct pool_desc))
#define DIR_ENTRIES     (PAGE_SIZE / sizeof(struct pool_desc *))
#define TOP_ENTRIES     1024
/* Index 0 is never used: handle 0 and COMPRESSED_ZERO (1) are slots of it. */
#define DESC_MAX        ((uint64_t)TOP_ENTRIES * DIR_ENTRIES * DESC_PER_PAGE)
/* A handle: generation (19 bits) << 32 | index << 6 | slot. The
 * generation makes a stale handle (freed, its descriptor reused) or a
 * damaged one fail decode instead of naming another's slot (review of
 * K877): reuse is LIFO and slots go lowest-first, so without it the same
 * handle came back bit for bit. It was 8 bits, so the 256th reuse of a
 * descriptor made every stale handle of its first use valid again
 * (outside review MM-01, K1771); now it is as wide as a parked entry
 * allows and never wraps: a descriptor freed at COMPRESSED_GEN_MAX is
 * retired (desc_put_locked). */
#define HANDLE_GEN_SHIFT COMPRESSED_GEN_SHIFT
_Static_assert(DESC_MAX <= (1ull << (HANDLE_GEN_SHIFT - 6)), "an index fits below the generation");
_Static_assert(((uint64_t)COMPRESSED_GEN_MAX << HANDLE_GEN_SHIFT | ((1ull << HANDLE_GEN_SHIFT) - 1)) ==
               COMPRESSED_HANDLE_MAX, "every generation, index and slot fits a handle, exactly");

static struct spinlock pool_lock = SPINLOCK_INIT("compressed pool");
static struct list_node partial[MAX_SLOTS + 1];   /* by slots per page */
static bool lists_ready;
/* top[i] -> a page of DIR_ENTRIES pointers -> a page of descriptors.
 * Written once each (release), read without the lock by loads (acquire). */
static struct pool_desc **top[TOP_ENTRIES];
static uint32_t desc_next = 1;          /* never handed out yet from here */
static uint32_t desc_free;              /* 0: none freed to reuse */
/* Descriptors retired at the top generation (K1771): never reused. */
static uint64_t stat_retired;
/* Tests: the least generation a descriptor taken for a new page gets. */
static uint32_t gen_floor;
/* Pages the descriptors and the table take (kept at the pool's high
 * point): counted with the pool, in its cap and in the promise. */
static uint64_t stat_meta;
/* Tests: every store opens a pool page of its own class run (never one
 * with room left by others), so a test can damage a page that holds only
 * its own slots. */
static bool fresh_pages;

static struct spinlock scratch_lock = SPINLOCK_INIT("compressed scratch");
static LZ4_stream_t lz4_state;
static char scratch[MAX_STORED];

static uint64_t stat_pages, stat_zero, stat_pool, stat_bytes;
static uint64_t stat_stored, stat_loaded, stat_refused;
static uint64_t cap_override;
static int strict_state = -1;           /* -1: not read from the boot line yet */

static uint16_t class_size(unsigned slots)
{
    return (uint16_t)((SLOT_AREA / slots) & ~7u);
}

/* The class (slots per page) for `stored` bytes of data: the one with the
 * most slots whose slot still holds it. */
static unsigned class_for(size_t stored)
{
    for (unsigned n = MAX_SLOTS; n >= MIN_SLOTS; n--) {
        if (class_size(n) >= stored + LENGTH_BYTES)
            return n;
    }
    return 0;
}

static uint64_t cap_pages(void)
{
    uint64_t c = __atomic_load_n(&cap_override, __ATOMIC_RELAXED);
    return c != 0 ? c : pmm_total_pages() / 4;
}

static bool all_zero(const void *page)
{
    const uint64_t *w = page;
    for (size_t i = 0; i < PAGE_SIZE / sizeof *w; i++) {
        if (w[i] != 0)
            return false;
    }
    return true;
}

static uint8_t *slot_at(const struct pool_desc *d, unsigned slot)
{
    return (uint8_t *)phys_to_virt(d->frame) + (size_t)slot * d->size;
}

/* The descriptor with index i, or NULL if its pages were never made. */
static struct pool_desc *desc_at(uint64_t i)
{
    if (i == 0 || i >= DESC_MAX)
        return NULL;
    struct pool_desc **dir = __atomic_load_n(&top[i / (DIR_ENTRIES * DESC_PER_PAGE)],
                                             __ATOMIC_ACQUIRE);
    if (dir == NULL)
        return NULL;
    struct pool_desc *page = __atomic_load_n(&dir[(i / DESC_PER_PAGE) % DIR_ENTRIES],
                                             __ATOMIC_ACQUIRE);
    return page != NULL ? &page[i % DESC_PER_PAGE] : NULL;
}

/* The table pages that descriptor i lives in, made if they aren't yet:
 * false if RAM ran out. pool_lock held (or the boot, alone). */
static bool desc_pages_locked(uint64_t i)
{
    struct pool_desc ***slot_top = &top[i / (DIR_ENTRIES * DESC_PER_PAGE)];
    if (*slot_top == NULL) {
        phys_addr_t f = pmm_alloc_page_zeroed();
        if (f == PHYS_NULL)
            return false;
        __atomic_add_fetch(&stat_meta, 1, __ATOMIC_RELAXED);
        __atomic_store_n(slot_top, (struct pool_desc **)phys_to_virt(f), __ATOMIC_RELEASE);
    }
    struct pool_desc **slot_dir = &(*slot_top)[(i / DESC_PER_PAGE) % DIR_ENTRIES];
    if (*slot_dir == NULL) {
        phys_addr_t f = pmm_alloc_page_zeroed();
        if (f == PHYS_NULL)
            return false;
        __atomic_add_fetch(&stat_meta, 1, __ATOMIC_RELAXED);
        __atomic_store_n(slot_dir, (struct pool_desc *)phys_to_virt(f), __ATOMIC_RELEASE);
    }
    return true;
}

/* A descriptor for a new pool page: a freed one, or the next, making its
 * pages as needed. 0 if none can be had (no RAM, or the table is full).
 * pool_lock held. */
static uint32_t desc_new_locked(void)
{
    if (desc_free != 0) {
        uint32_t i = desc_free;
        desc_free = desc_at(i)->next_free;
        return i;
    }
    uint64_t i = desc_next;
    if (i >= DESC_MAX || !desc_pages_locked(i))
        return 0;
    desc_next = (uint32_t)i + 1;
    return (uint32_t)i;
}

/*
 * The pool's first table pages - the directory and the first page of
 * descriptors (DESC_PER_PAGE pool pages' worth) - are made at boot (K1175).
 * The pool is first used when RAM is short (mm/fault.c compresses before
 * anything is ended), the very moment those two pages are hardest to get;
 * and made at first use, they stayed as 8 KiB the first out-of-memory test
 * of a run seemed to leak. Not made (no RAM at boot): logged, and made at
 * first use as before.
 */
static bool boot_pages_made;

void compressed_init(void)
{
    uint64_t flags = spin_lock_irqsave(&pool_lock);
    if (!lists_ready) {
        for (unsigned i = 0; i <= MAX_SLOTS; i++)
            list_init(&partial[i]);
        lists_ready = true;
    }
    bool made = desc_pages_locked(1);
    spin_unlock_irqrestore(&pool_lock, flags);
    __atomic_store_n(&boot_pages_made, made, __ATOMIC_RELEASE);
    if (!made)
        klog_warn("Compressed memory: no RAM for the pool's first table pages at boot; "
                  "they are made at its first use");
}

bool compressed_boot_pages_made_for_tests(void)
{
    return __atomic_load_n(&boot_pages_made, __ATOMIC_ACQUIRE);
}

static void desc_put_locked(uint32_t i)
{
    struct pool_desc *d = desc_at(i);
    __atomic_store_n(&d->frame, PHYS_NULL, __ATOMIC_RELEASE);
    d->used = 0;
    d->used_count = 0;
    /* K1771: a generation never wraps - wrapped, the handles of its first
     * use would decode again. At the top, the descriptor is retired: its
     * frame stays PHYS_NULL (every handle of it is refused) and it never
     * goes on the free list, so its index is never handed out again. */
    KASSERT(d->gen <= COMPRESSED_GEN_MAX);
    if (d->gen == COMPRESSED_GEN_MAX) {
        __atomic_add_fetch(&stat_retired, 1, __ATOMIC_RELAXED);
        return;
    }
    __atomic_store_n(&d->gen, d->gen + 1, __ATOMIC_RELAXED);
    d->next_free = desc_free;
    desc_free = i;
}

/* Place `len` bytes of `data` in a slot of class `n`. pool_lock held.
 * 0 and *handle, or -ENOSPC / -ENOMEM. */
static int place_locked(unsigned n, const void *data, size_t len, uint64_t *handle)
{
    if (!lists_ready) {
        for (unsigned i = 0; i <= MAX_SLOTS; i++)
            list_init(&partial[i]);
        lists_ready = true;
    }
    struct pool_desc *d;
    if (!list_empty(&partial[n]) && !__atomic_load_n(&fresh_pages, __ATOMIC_RELAXED)) {
        d = list_entry(partial[n].next, struct pool_desc, node);
    } else {
        if (stat_pool + __atomic_load_n(&stat_meta, __ATOMIC_RELAXED) >= cap_pages())
            return -ENOSPC;
        uint32_t i = desc_new_locked();
        if (i == 0)
            return -ENOMEM;
        phys_addr_t frame = pmm_alloc_page();
        if (frame == PHYS_NULL) {
            desc_put_locked(i);
            return -ENOMEM;
        }
        d = desc_at(i);
        uint32_t floor = __atomic_load_n(&gen_floor, __ATOMIC_RELAXED);
        if (floor > d->gen)                 /* tests only: raised, never lowered */
            __atomic_store_n(&d->gen, floor, __ATOMIC_RELAXED);
        list_node_init(&d->node);
        d->index = i;
        d->used = 0;
        d->size = class_size(n);
        d->slots = (uint8_t)n;
        d->used_count = 0;
        /* Last, with release: a decode that sees the frame sees the class
         * that goes with it (review of K877). */
        __atomic_store_n(&d->frame, frame, __ATOMIC_RELEASE);
        /* (A test's fresh page goes first: its next stores fill it.) */
        if (__atomic_load_n(&fresh_pages, __ATOMIC_RELAXED))
            list_push_front(&partial[n], &d->node);
        else
            list_push_back(&partial[n], &d->node);
        __atomic_add_fetch(&stat_pool, 1, __ATOMIC_RELAXED);
    }
    KASSERT(d->used_count < d->slots);
    unsigned slot = (unsigned)__builtin_ctzll(~d->used);
    KASSERT(slot < d->slots);
    __atomic_store_n(&d->used, d->used | 1ull << slot, __ATOMIC_RELAXED);
    d->used_count++;
    if (d->used_count == d->slots)
        list_remove(&d->node);              /* full: no room to offer   */
    uint8_t *s = slot_at(d, slot);
    s[0] = (uint8_t)(len & 0xff);
    s[1] = (uint8_t)(len >> 8);
    memcpy(s + LENGTH_BYTES, data, len);
    *handle = (uint64_t)d->gen << HANDLE_GEN_SHIFT | ((uint64_t)d->index << 6) | slot;
    KASSERT(*handle <= COMPRESSED_HANDLE_MAX);
    return 0;
}

int compressed_store(const void *page, uint64_t *handle)
{
    if (all_zero(page)) {
        *handle = COMPRESSED_ZERO;
        __atomic_add_fetch(&stat_pages, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&stat_zero, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&stat_stored, 1, __ATOMIC_RELAXED);
        return 0;
    }
    uint64_t sflags = spin_lock_irqsave(&scratch_lock);
    /* The output buffer is only as big as a page may be stored in: LZ4
     * gives up (0) as soon as the result would not fit, so a page that
     * doesn't compress costs little. */
    int len = LZ4_compress_fast_extState(&lz4_state, page, scratch, PAGE_SIZE,
                                         MAX_STORED, 1);
    int err;
    if (len <= 0) {
        err = -E2BIG;
        __atomic_add_fetch(&stat_refused, 1, __ATOMIC_RELAXED);
    } else {
        unsigned n = class_for((size_t)len);
        KASSERT(n >= MIN_SLOTS);
        uint64_t pflags = spin_lock_irqsave(&pool_lock);
        err = place_locked(n, scratch, (size_t)len, handle);
        spin_unlock_irqrestore(&pool_lock, pflags);
        if (err == 0) {
            __atomic_add_fetch(&stat_pages, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&stat_bytes, (uint64_t)len, __ATOMIC_RELAXED);
            __atomic_add_fetch(&stat_stored, 1, __ATOMIC_RELAXED);
        }
    }
    spin_unlock_irqrestore(&scratch_lock, sflags);
    return err;
}

/* The descriptor and slot of a handle, from the trusted bookkeeping
 * alone (no pool page is read); NULL if no stored page has this handle:
 * never handed out, or freed already. */
static struct pool_desc *decode(uint64_t handle, unsigned *slot_out)
{
    if (handle == 0 || handle == COMPRESSED_ZERO || handle > COMPRESSED_HANDLE_MAX)
        return NULL;
    uint64_t i = (handle & ((1ull << HANDLE_GEN_SHIFT) - 1)) >> 6;
    unsigned slot = (unsigned)(handle & 63);
    struct pool_desc *d = desc_at(i);
    if (d == NULL || __atomic_load_n(&d->frame, __ATOMIC_ACQUIRE) == PHYS_NULL)
        return NULL;
    /* Its generation, slot and used bit; and the slot inside the page
     * whatever the descriptor says (it can't, but a bad handle read
     * without the lock must not reach past the frame). */
    if (__atomic_load_n(&d->gen, __ATOMIC_RELAXED) != (uint32_t)(handle >> HANDLE_GEN_SHIFT) ||
        slot >= d->slots ||
        (size_t)(slot + 1) * d->size > PAGE_SIZE ||
        !(__atomic_load_n(&d->used, __ATOMIC_RELAXED) & (1ull << slot)))
        return NULL;
    *slot_out = slot;
    return d;
}

int compressed_load(uint64_t handle, void *page)
{
    if (handle == COMPRESSED_ZERO) {
        memset(page, 0, PAGE_SIZE);
        __atomic_add_fetch(&stat_loaded, 1, __ATOMIC_RELAXED);
        return 0;
    }
    unsigned slot;
    struct pool_desc *d = decode(handle, &slot);
    if (d == NULL)
        return -EIO;
    /* The stored length is the pool page's: damaged memory, maybe. */
    const uint8_t *s = slot_at(d, slot);
    size_t len = (size_t)s[0] | ((size_t)s[1] << 8);
    if (len == 0 || len + LENGTH_BYTES > d->size)
        return -EIO;
    int out = LZ4_decompress_safe((const char *)s + LENGTH_BYTES, page, (int)len, PAGE_SIZE);
    if (out != PAGE_SIZE)
        return -EIO;
    __atomic_add_fetch(&stat_loaded, 1, __ATOMIC_RELAXED);
    return 0;
}

void compressed_free(uint64_t handle)
{
    if (handle == COMPRESSED_ZERO) {
        __atomic_sub_fetch(&stat_pages, 1, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&stat_zero, 1, __ATOMIC_RELAXED);
        return;
    }
    phys_addr_t give_back = PHYS_NULL;
    uint64_t flags = spin_lock_irqsave(&pool_lock);
    unsigned slot;
    struct pool_desc *d = decode(handle, &slot);
    /* Only the owner frees a handle, once: anything else is a kernel bug
     * that must not pass quietly. Damage to the pool's pages can't get
     * here (TRUSTED BOOKKEEPING): it fails the load, and the free that
     * follows in the program's teardown goes through. */
    if (d == NULL)
        panic("compressed_free: handle %lx is not a stored page", (unsigned long)handle);
    /* No compressed copy outlives its page (review K851-3): a program's
     * secrets don't stay behind in the pool. The whole slot, whatever its
     * stored length says (K854: a damaged length must not reach past it).
     * Its length, kept within the slot, only for the byte count. */
    const uint8_t *s = slot_at(d, slot);
    size_t len = (size_t)s[0] | ((size_t)s[1] << 8);
    bool damaged = len + LENGTH_BYTES > d->size;
    if (damaged)
        len = d->size - LENGTH_BYTES;
    memset(slot_at(d, slot), 0, d->size);
    bool was_full = d->used_count == d->slots;
    __atomic_store_n(&d->used, d->used & ~(1ull << slot), __ATOMIC_RELAXED);
    d->used_count--;
    if (d->used_count == 0) {
        if (!was_full)
            list_remove(&d->node);
        give_back = d->frame;
        desc_put_locked(d->index);
        __atomic_sub_fetch(&stat_pool, 1, __ATOMIC_RELAXED);
    } else if (was_full) {
        list_push_front(&partial[d->slots], &d->node);
    }
    spin_unlock_irqrestore(&pool_lock, flags);
    if (give_back != PHYS_NULL)
        pmm_free_page(give_back);
    __atomic_sub_fetch(&stat_pages, 1, __ATOMIC_RELAXED);
    /* A damaged length isn't what was counted in: the count is off from
     * here on, never below zero (it can't wrap to a huge number). */
    uint64_t have = __atomic_load_n(&stat_bytes, __ATOMIC_RELAXED);
    while (!__atomic_compare_exchange_n(&stat_bytes, &have, have > len ? have - len : 0, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    if (damaged)
        klog_warn("compressed: a stored page's length was damaged (freed; the byte count "
                  "is approximate from now on)");
}

uint64_t compressed_pool_pages(void)
{
    return __atomic_load_n(&stat_pool, __ATOMIC_RELAXED);
}

bool compressed_strict(void)
{
    int s = __atomic_load_n(&strict_state, __ATOMIC_RELAXED);
    if (s < 0) {
        s = boot_cmdline_has("memory.strict") ? 1 : 0;
        int expected = -1;
        __atomic_compare_exchange_n(&strict_state, &expected, s, false,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        s = __atomic_load_n(&strict_state, __ATOMIC_RELAXED);
    }
    return s == 1;
}

void compressed_set_strict(bool strict)
{
    __atomic_store_n(&strict_state, strict ? 1 : 0, __ATOMIC_RELAXED);
}

uint64_t compressed_counted_pages(void)
{
    /* A compressed page is promised but has no RAM (user_memory_backed
     * went down), so it already counts as a full page still to give. The
     * pool pages come back when the pages are brought back: counting them
     * keeps the promise exactly as it was (strict). Half the saving on
     * top lets more be promised (the default). */
    uint64_t pages = __atomic_load_n(&stat_pages, __ATOMIC_RELAXED);
    /* The descriptors' pages are the pool's RAM too (review of K877). */
    uint64_t pool = __atomic_load_n(&stat_pool, __ATOMIC_RELAXED) +
                    __atomic_load_n(&stat_meta, __ATOMIC_RELAXED);
    if (compressed_strict() || pages <= pool)
        return pool;
    return pool + (pages - pool) / 2;
}

void compressed_get_stats(struct compressed_stats *st)
{
    st->pages = __atomic_load_n(&stat_pages, __ATOMIC_RELAXED);
    st->zero_pages = __atomic_load_n(&stat_zero, __ATOMIC_RELAXED);
    st->pool_pages = __atomic_load_n(&stat_pool, __ATOMIC_RELAXED);
    st->meta_pages = __atomic_load_n(&stat_meta, __ATOMIC_RELAXED);
    st->bytes = __atomic_load_n(&stat_bytes, __ATOMIC_RELAXED);
    st->counted = compressed_counted_pages();
    st->stored_total = __atomic_load_n(&stat_stored, __ATOMIC_RELAXED);
    st->loaded_total = __atomic_load_n(&stat_loaded, __ATOMIC_RELAXED);
    st->refused_total = __atomic_load_n(&stat_refused, __ATOMIC_RELAXED);
    st->cap_pages = cap_pages();
    st->retired = __atomic_load_n(&stat_retired, __ATOMIC_RELAXED);
    st->strict = compressed_strict();
}

void compressed_set_cap_for_tests(uint64_t pages)
{
    __atomic_store_n(&cap_override, pages, __ATOMIC_RELAXED);
}

const uint8_t *compressed_slot_for_tests(uint64_t handle, size_t *bytes)
{
    uint64_t flags = spin_lock_irqsave(&pool_lock);
    unsigned slot;
    struct pool_desc *d = decode(handle, &slot);
    KASSERT(d != NULL);
    *bytes = d->size;
    const uint8_t *s = slot_at(d, slot);
    spin_unlock_irqrestore(&pool_lock, flags);
    return s;
}

uint64_t compressed_set_generation_for_tests(uint64_t handle, uint32_t gen)
{
    uint64_t flags = spin_lock_irqsave(&pool_lock);
    unsigned slot;
    struct pool_desc *d = decode(handle, &slot);
    KASSERT(d != NULL);
    KASSERT(gen >= d->gen && gen <= COMPRESSED_GEN_MAX);
    __atomic_store_n(&d->gen, gen, __ATOMIC_RELAXED);
    uint64_t now = (uint64_t)gen << HANDLE_GEN_SHIFT | ((uint64_t)d->index << 6) | slot;
    spin_unlock_irqrestore(&pool_lock, flags);
    return now;
}

void compressed_generation_floor_for_tests(uint32_t gen)
{
    KASSERT(gen <= COMPRESSED_GEN_MAX);
    __atomic_store_n(&gen_floor, gen, __ATOMIC_RELAXED);
}

void compressed_fresh_pages_for_tests(bool on)
{
    __atomic_store_n(&fresh_pages, on, __ATOMIC_RELAXED);
}

void compressed_scribble_pool_page_for_tests(uint64_t handle, uint8_t byte)
{
    uint64_t flags = spin_lock_irqsave(&pool_lock);
    unsigned slot;
    struct pool_desc *d = decode(handle, &slot);
    KASSERT(d != NULL);
    /* Every used slot of the pool page - its length and its data, where
     * the header used to be too - as a stray write or bad RAM might. (Its
     * free slots stay as they are: the slots a later store fills there
     * are all zero past their data, as a test checks.) The byte count
     * follows what each slot's free will take off (as
     * compressed_set_length_for_tests does), so the tests after stay
     * right. Only for a page whose slots are all the test's own
     * (compressed_fresh_pages_for_tests): the pool's pages are shared. */
    size_t will = (size_t)byte | ((size_t)byte << 8);
    if (will + LENGTH_BYTES > d->size)
        will = d->size - LENGTH_BYTES;
    for (unsigned s = 0; s < d->slots; s++) {
        if (!(d->used & (1ull << s)))
            continue;
        uint8_t *p = slot_at(d, s);
        size_t was = (size_t)p[0] | ((size_t)p[1] << 8);
        __atomic_add_fetch(&stat_bytes, (uint64_t)will - (uint64_t)was, __ATOMIC_RELAXED);
        memset(p, byte, d->size);
    }
    spin_unlock_irqrestore(&pool_lock, flags);
}

uint16_t compressed_set_length_for_tests(uint64_t handle, uint16_t len)
{
    uint64_t flags = spin_lock_irqsave(&pool_lock);
    unsigned slot;
    struct pool_desc *d = decode(handle, &slot);
    KASSERT(d != NULL);
    uint8_t *s = slot_at(d, slot);
    /* The byte count follows what compressed_free will take off for the
     * new length (clamped as it clamps), so a test's damage leaves the
     * pool's statistics right for the tests after it. */
    size_t was = (size_t)s[0] | ((size_t)s[1] << 8);
    size_t will = len + LENGTH_BYTES > d->size ? d->size - LENGTH_BYTES : len;
    __atomic_add_fetch(&stat_bytes, (uint64_t)will - (uint64_t)was, __ATOMIC_RELAXED);
    s[0] = (uint8_t)len;
    s[1] = (uint8_t)(len >> 8);
    spin_unlock_irqrestore(&pool_lock, flags);
    return (uint16_t)was;
}

void compressed_damage_for_tests(uint64_t handle)
{
    uint64_t flags = spin_lock_irqsave(&pool_lock);
    unsigned slot;
    struct pool_desc *d = decode(handle, &slot);
    KASSERT(d != NULL);
    uint8_t *s = slot_at(d, slot);
    size_t len = (size_t)s[0] | ((size_t)s[1] << 8);
    /* A literal-length token that runs far past the data: the decoder
     * must notice and refuse. */
    for (size_t i = 0; i < len && i < 16; i++)
        s[LENGTH_BYTES + i] = 0xff;
    spin_unlock_irqrestore(&pool_lock, flags);
}
