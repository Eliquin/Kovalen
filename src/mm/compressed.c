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
 * LOCKS
 * pool_lock (a spinlock, interrupts off) guards the class lists and the
 * pool page headers. scratch_lock guards the compression state and the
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

#define POOL_MAGIC      0x6b707a6cu      /* "lzpk" */
#define HEADER_BYTES    32
#define SLOT_AREA       (PAGE_SIZE - HEADER_BYTES)
#define MIN_SLOTS       2
#define MAX_SLOTS       63               /* a 6-bit slot number, 0..62    */
#define LENGTH_BYTES    2                /* each slot starts with its size */
/* The most a stored page may take: half the slot area, less its length. */
#define MAX_STORED      (SLOT_AREA / MIN_SLOTS - LENGTH_BYTES)

/* At the start of every pool page. */
struct pool_page {
    struct list_node node;      /* in partial[slots] while it has room  */
    uint64_t         used;      /* bit s: slot s holds a page           */
    uint32_t         magic;
    uint16_t         size;      /* bytes per slot (length included)     */
    uint8_t          slots;     /* slots in this page                   */
    uint8_t          used_count;
};
_Static_assert(sizeof(struct pool_page) <= HEADER_BYTES, "pool page header too big");

static struct spinlock pool_lock = SPINLOCK_INIT("compressed pool");
static struct list_node partial[MAX_SLOTS + 1];   /* by slots per page */
static bool lists_ready;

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

static struct pool_page *header_of(phys_addr_t frame)
{
    return phys_to_virt(frame);
}

static uint8_t *slot_at(struct pool_page *pp, unsigned slot)
{
    return (uint8_t *)pp + HEADER_BYTES + (size_t)slot * pp->size;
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
    struct pool_page *pp;
    if (!list_empty(&partial[n])) {
        pp = list_entry(partial[n].next, struct pool_page, node);
    } else {
        if (stat_pool >= cap_pages())
            return -ENOSPC;
        phys_addr_t frame = pmm_alloc_page();
        if (frame == PHYS_NULL)
            return -ENOMEM;
        pp = header_of(frame);
        list_node_init(&pp->node);
        pp->used = 0;
        pp->magic = POOL_MAGIC;
        pp->size = class_size(n);
        pp->slots = (uint8_t)n;
        pp->used_count = 0;
        list_push_back(&partial[n], &pp->node);
        __atomic_add_fetch(&stat_pool, 1, __ATOMIC_RELAXED);
    }
    KASSERT(pp->used_count < pp->slots);
    unsigned slot = (unsigned)__builtin_ctzll(~pp->used);
    KASSERT(slot < pp->slots);
    pp->used |= 1ull << slot;
    pp->used_count++;
    if (pp->used_count == pp->slots)
        list_remove(&pp->node);             /* full: no room to offer   */
    uint8_t *s = slot_at(pp, slot);
    s[0] = (uint8_t)(len & 0xff);
    s[1] = (uint8_t)(len >> 8);
    memcpy(s + LENGTH_BYTES, data, len);
    phys_addr_t frame = virt_to_phys(pp);
    *handle = ((frame >> 12) << 6) | slot;
    /* Fits a parked entry's 40 address bits up to 64 TiB of RAM. */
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

/* The pool page and slot of a handle, checked against its header; NULL if
 * the header doesn't match (damaged memory or a bad handle). */
static struct pool_page *decode(uint64_t handle, unsigned *slot_out)
{
    if (handle == 0 || handle == COMPRESSED_ZERO || handle > COMPRESSED_HANDLE_MAX)
        return NULL;
    phys_addr_t frame = (phys_addr_t)(handle >> 6) << 12;
    unsigned slot = (unsigned)(handle & 63);
    struct pool_page *pp = header_of(frame);
    if (pp->magic != POOL_MAGIC || slot >= pp->slots || !(pp->used & (1ull << slot)))
        return NULL;
    /* Its geometry too (outside review, K854): slot_at and the slot's
     * length are trusted only for a header that is one of the classes. */
    if (pp->slots < MIN_SLOTS || pp->slots > MAX_SLOTS || pp->size != class_size(pp->slots) ||
        pp->used_count == 0 || pp->used_count > pp->slots)
        return NULL;
    *slot_out = slot;
    return pp;
}

int compressed_load(uint64_t handle, void *page)
{
    if (handle == COMPRESSED_ZERO) {
        memset(page, 0, PAGE_SIZE);
        __atomic_add_fetch(&stat_loaded, 1, __ATOMIC_RELAXED);
        return 0;
    }
    unsigned slot;
    struct pool_page *pp = decode(handle, &slot);
    if (pp == NULL)
        return -EIO;
    const uint8_t *s = slot_at(pp, slot);
    size_t len = (size_t)s[0] | ((size_t)s[1] << 8);
    if (len == 0 || len + LENGTH_BYTES > pp->size)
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
    struct pool_page *pp = decode(handle, &slot);
    /* Only the owner frees a handle, once: anything else is a kernel bug
     * (or memory damage) that must not pass quietly. */
    if (pp == NULL)
        panic("compressed_free: handle %lx is not a stored page", (unsigned long)handle);
    /* No compressed copy outlives its page (review K851-3): a program's
     * secrets don't stay behind in the pool. The whole slot, whatever its
     * stored length says (K854: a damaged length must not reach past it;
     * decode checked the header's geometry). Its length, kept within the
     * slot, only for the byte count. */
    const uint8_t *s = slot_at(pp, slot);
    size_t len = (size_t)s[0] | ((size_t)s[1] << 8);
    bool damaged = len + LENGTH_BYTES > pp->size;
    if (damaged)
        len = pp->size - LENGTH_BYTES;
    memset(slot_at(pp, slot), 0, pp->size);
    bool was_full = pp->used_count == pp->slots;
    pp->used &= ~(1ull << slot);
    pp->used_count--;
    if (pp->used_count == 0) {
        if (!was_full)
            list_remove(&pp->node);
        pp->magic = 0;
        give_back = virt_to_phys(pp);
        __atomic_sub_fetch(&stat_pool, 1, __ATOMIC_RELAXED);
    } else if (was_full) {
        list_push_front(&partial[pp->slots], &pp->node);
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
    uint64_t pool = __atomic_load_n(&stat_pool, __ATOMIC_RELAXED);
    if (compressed_strict() || pages <= pool)
        return pool;
    return pool + (pages - pool) / 2;
}

void compressed_get_stats(struct compressed_stats *st)
{
    st->pages = __atomic_load_n(&stat_pages, __ATOMIC_RELAXED);
    st->zero_pages = __atomic_load_n(&stat_zero, __ATOMIC_RELAXED);
    st->pool_pages = __atomic_load_n(&stat_pool, __ATOMIC_RELAXED);
    st->bytes = __atomic_load_n(&stat_bytes, __ATOMIC_RELAXED);
    st->counted = compressed_counted_pages();
    st->stored_total = __atomic_load_n(&stat_stored, __ATOMIC_RELAXED);
    st->loaded_total = __atomic_load_n(&stat_loaded, __ATOMIC_RELAXED);
    st->refused_total = __atomic_load_n(&stat_refused, __ATOMIC_RELAXED);
    st->cap_pages = cap_pages();
    st->strict = compressed_strict();
}

void compressed_set_cap_for_tests(uint64_t pages)
{
    __atomic_store_n(&cap_override, pages, __ATOMIC_RELAXED);
}

const uint8_t *compressed_slot_for_tests(uint64_t handle, size_t *bytes)
{
    unsigned slot;
    struct pool_page *pp = decode(handle, &slot);
    KASSERT(pp != NULL);
    *bytes = class_size(pp->slots);
    return slot_at(pp, slot);
}

uint16_t compressed_set_slot_size_for_tests(uint64_t handle, uint16_t size)
{
    phys_addr_t frame = (phys_addr_t)(handle >> 6) << 12;
    struct pool_page *pp = header_of(frame);
    KASSERT(pp->magic == POOL_MAGIC);
    uint16_t was = pp->size;
    pp->size = size;
    return was;
}

uint16_t compressed_set_length_for_tests(uint64_t handle, uint16_t len)
{
    unsigned slot;
    struct pool_page *pp = decode(handle, &slot);
    KASSERT(pp != NULL);
    uint8_t *s = slot_at(pp, slot);
    /* The byte count follows what compressed_free will take off for the
     * new length (clamped as it clamps), so a test's damage leaves the
     * pool's statistics right for the tests after it. */
    size_t was = (size_t)s[0] | ((size_t)s[1] << 8);
    size_t will = len + LENGTH_BYTES > pp->size ? pp->size - LENGTH_BYTES : len;
    __atomic_add_fetch(&stat_bytes, (uint64_t)will - (uint64_t)was, __ATOMIC_RELAXED);
    s[0] = (uint8_t)len;
    s[1] = (uint8_t)(len >> 8);
    return (uint16_t)was;
}

void compressed_damage_for_tests(uint64_t handle)
{
    unsigned slot;
    struct pool_page *pp = decode(handle, &slot);
    KASSERT(pp != NULL);
    uint8_t *s = slot_at(pp, slot);
    size_t len = (size_t)s[0] | ((size_t)s[1] << 8);
    /* A literal-length token that runs far past the data: the decoder
     * must notice and refuse. */
    for (size_t i = 0; i < len && i < 16; i++)
        s[LENGTH_BYTES + i] = 0xff;
}
