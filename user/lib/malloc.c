/*
 * malloc.c - the memory allocator for user programs.
 *
 * The kernel hands out memory only in whole pages (SYS_MEMORY_MAP), and a
 * system call is slow. Programs want many small blocks, quickly. So, like
 * every C library, we take big pieces from the kernel and cut them up.
 *
 * LAYOUT
 *   An ARENA is a 1 MiB piece of memory from the kernel:
 *
 *   [arena header][block][block][block]...[end marker]
 *
 *   Every block starts with a 32-byte header:
 *     prev_size   size of the block just before it (0: first in the arena)
 *     size_flags  size of this block, header included (a multiple of 16),
 *                 with flags in the low 4 bits (IN_USE, LARGE, END)
 *     requested   how many bytes the program asked for
 *     check       a checksum of the three fields above and the block's
 *                 address, keyed with a secret of this process (eight of
 *                 the kernel's 16 random start bytes, AT_RANDOM: crt0
 *                 puts them in kovalen_malloc_key) - a damaged header
 *                 is noticed, and a fake one can't be made blind,
 *                 without knowing the secret (audit 14, M1). How strong:
 *                 see checksum() - it is hardening against overflows
 *                 that write blind, not against a program whose heap
 *                 memory an attacker can also read
 *   The program's bytes follow the header (16-byte aligned, as C requires),
 *   then an 8-byte "canary" with a known value. If the program writes past
 *   the end of its block, it overwrites the canary, and free() notices.
 *
 *   Big requests (more than 256 KiB) get a mapping of their own, which is
 *   returned to the kernel as soon as they are freed.
 *
 * FINDING A FREE BLOCK QUICKLY
 *   Free blocks are kept in 64 "bins" by size: bin i holds blocks of
 *   2^i .. 2^(i+1)-1 bytes. A bitmap says which bins are non-empty. To
 *   allocate n bytes we look in n's own bin (where a block may or may not
 *   be big enough), then take the first block of the next non-empty bin up
 *   (where every block is big enough). Usually a few steps.
 *
 * NO FRAGMENTS LEFT BEHIND
 *   When a block is freed, it is merged with free neighbours on both sides
 *   ("coalescing"), using prev_size and size to find them in O(1). So
 *   there are never two free blocks next to each other, and memory freed
 *   in any order becomes one big block again. A completely free arena is
 *   returned to the kernel - except one, kept as a spare (whose RAM is
 *   given back all the same, give_back_free_pages, by the automatic
 *   release below): a program that
 *   allocates and frees around an arena boundary would otherwise map and
 *   unmap a whole arena on every call.
 *
 * CHECKING free(pointer) QUICKLY
 *   free() must refuse a pointer malloc never returned before it reads the
 *   "header" in front of it (a wild pointer could be anywhere). Walking
 *   every arena and large block to find the owner costs O(heap). Instead,
 *   an ownership index maps each 1 MiB "granule" of the address space
 *   (address >> 20) to the mappings that touch it: an arena registers the
 *   (at most two) granules it overlaps, a large block the one granule its
 *   block header is in. A lookup hashes the pointer's granule and checks
 *   the few candidates found there - O(1) however big the heap gets.
 *
 * CHECKING THE FREE LISTS
 *   A free block's bin links live in its first 16 payload bytes, where a
 *   use-after-free write lands. Before a block is taken out of its bin,
 *   both neighbours must point back at it (the "safe unlinking" check):
 *   a damaged link ends the program with "heap corrupted" instead of
 *   letting the unlink write where the damage says (audit 14, M1).
 *
 * GIVING RAM BACK (audit 14, M2; K1231)
 *   An arena goes back to the kernel only when all of it is free. A big
 *   free block between live ones (256 KiB or more) gives its inner pages
 *   back by itself, as a whole free spare arena does - once 256 KiB were
 *   freed since the last time (auto_release: the hysteresis keeps a
 *   free/malloc loop from advising and faulting at every call). malloc_release()
 *   gives the RAM of every free block's whole pages back (the pages
 *   strictly inside it, MEMORY_ADVICE_DONT_NEED; they come back zeroed
 *   when a block is cut from there again) - what a program does when the
 *   kernel says RAM is short (SIGMEMORY). A signal handler must not call
 *   malloc or free (the lock below may be held by the very code it
 *   interrupted), so a handler calls malloc_release_soon(): it only sets
 *   a flag, and the next malloc, free or realloc does the work. A block
 *   whose pages were given back is marked (FLAG_RELEASED) so a second
 *   release doesn't ask again; cutting or merging it clears the mark.
 *
 * THREADS
 *   One lock around the whole allocator (see "threads" at the end); not
 *   async-signal-safe. heap_corrupted ends the program holding it.
 */
#include "kovalen.h"

#define ARENA_SIZE       (1024 * 1024)
#define LARGE_THRESHOLD  (256 * 1024)
#define ALIGNMENT        16

#define FLAG_IN_USE      1ull
#define FLAG_LARGE       2ull
#define FLAG_END         4ull
#define FLAG_RELEASED    8ull     /* free block: its inner pages were given back */
#define FLAG_MASK        15ull

#define ARENA_MAGIC      0x41524e4541524e41ull   /* "ARNEARNA" */
#define LARGE_MAGIC      0x4c524745424c4f4bull
#define CHECK_SECRET     0x9e3779b97f4a7c15ull     /* only without AT_RANDOM */
#define CANARY           0xfeedfacecafebeefull

struct block {
    uint64_t prev_size;
    uint64_t size_flags;
    uint64_t requested;
    uint64_t check;
};

/* In a FREE block, the space after the header holds the bin links. */
struct free_links {
    struct block *next;
    struct block *prev;
};

#define HEADER_SIZE      sizeof(struct block)                        /* 32 */
#define CANARY_SIZE      sizeof(uint64_t)
#define MIN_BLOCK        (HEADER_SIZE + sizeof(struct free_links))   /* 48 */

/* The start of an arena, and the start of a large block's mapping. */
struct arena {
    uint64_t      magic;
    uint64_t      size;
    struct arena *next;
    struct arena *prev;
};

_Static_assert(sizeof(struct block) % ALIGNMENT == 0, "block header alignment");
_Static_assert(sizeof(struct arena) % ALIGNMENT == 0, "arena header alignment");

static struct block *bins[64];
static uint64_t      bin_map;           /* bit i set: bins[i] is not empty */
static struct arena *arenas;            /* list of 1 MiB arenas            */
static struct arena *large_blocks;      /* list of big blocks' mappings    */
static size_t        arena_count, large_count, bytes_in_use, blocks_in_use;
static size_t        freed_since_release;   /* K1231: bytes, since the last release */
/* One completely free arena is kept instead of being returned, so a
 * program that hovers at an arena boundary (malloc, free, malloc, ...)
 * doesn't map and unmap 1 MiB - a system call plus 256 zeroed pages - on
 * every call. At most one such spare exists at any time. */
static struct arena *spare_arena;

/* ----------------------------------------------------- ownership index -- */

#define GRANULE_SHIFT    20
#define INDEX_MIN_SLOTS  512              /* 8 KiB: two pages             */
#define INDEX_TOMBSTONE  ((struct arena *)1)

struct index_slot {
    uintptr_t     granule;
    struct arena *mapping;  /* NULL: never used; INDEX_TOMBSTONE: deleted */
};

/* Open addressing with linear probing. One granule may hold several
 * entries (an arena ending in it, another starting in it, a large block
 * there too), so a lookup probes every entry with the key until it meets
 * a never-used slot. The table lives in its own mapping, not in the heap
 * it describes. */
static struct index_slot *index_slots;
static size_t             index_capacity;      /* a power of two, or 0      */
static size_t             index_live;          /* live entries              */
static size_t             index_used;          /* live + tombstones         */

static inline size_t index_hash(uintptr_t granule)
{
    return (size_t)((granule * 0x9e3779b97f4a7c15ull) >> 17);
}

static void index_place(struct index_slot *slots, size_t capacity, uintptr_t granule,
                        struct arena *mapping)
{
    size_t i = index_hash(granule) & (capacity - 1);
    while (slots[i].mapping != NULL && slots[i].mapping != INDEX_TOMBSTONE)
        i = (i + 1) & (capacity - 1);
    slots[i].granule = granule;
    slots[i].mapping = mapping;
}

/* Make room for `extra` more entries: keep the table at most half full,
 * tombstones included, rebuilding (and growing if live entries need it)
 * when it would get fuller. False if the kernel has no memory for it -
 * then nothing changed. */
static bool index_reserve(size_t extra)
{
    if (index_capacity != 0 && (index_used + extra) * 2 <= index_capacity)
        return true;
    size_t capacity = index_capacity ? index_capacity : INDEX_MIN_SLOTS;
    while ((index_live + extra) * 2 > capacity)
        capacity *= 2;
    struct index_slot *slots = memory_map(capacity * sizeof *slots, NULL);
    if (slots == NULL)
        return false;                          /* fresh mappings are zeroed */
    for (size_t i = 0; i < index_capacity; i++) {
        struct arena *m = index_slots[i].mapping;
        if (m != NULL && m != INDEX_TOMBSTONE)
            index_place(slots, capacity, index_slots[i].granule, m);
    }
    if (index_slots != NULL)
        memory_unmap(index_slots);
    index_slots = slots;
    index_capacity = capacity;
    index_used = index_live;
    return true;
}

/* The granules a mapping registers: [*first, *last]. */
static void index_span(struct arena *m, uintptr_t *first, uintptr_t *last)
{
    if (m->magic == LARGE_MAGIC) {
        *first = *last = (uintptr_t)(m + 1) >> GRANULE_SHIFT;
    } else {
        *first = (uintptr_t)m >> GRANULE_SHIFT;
        *last = ((uintptr_t)m + m->size - 1) >> GRANULE_SHIFT;
    }
}

/* Register a new mapping (its magic and size already set). */
static bool index_add(struct arena *m)
{
    uintptr_t first, last;
    index_span(m, &first, &last);
    if (!index_reserve(last - first + 1))
        return false;
    for (uintptr_t g = first; g <= last; g++) {
        index_place(index_slots, index_capacity, g, m);
        index_live++;
        index_used++;
    }
    return true;
}

/* Forget a mapping that is about to be returned to the kernel. */
static void index_remove(struct arena *m)
{
    uintptr_t first, last;
    index_span(m, &first, &last);
    for (uintptr_t g = first; g <= last; g++) {
        size_t i = index_hash(g) & (index_capacity - 1);
        while (index_slots[i].mapping != NULL) {
            if (index_slots[i].granule == g && index_slots[i].mapping == m) {
                index_slots[i].mapping = INDEX_TOMBSTONE;
                index_live--;
                break;
            }
            i = (i + 1) & (index_capacity - 1);
        }
    }
}

/* ------------------------------------------------------------- headers -- */

static inline size_t block_size(const struct block *b) { return b->size_flags & ~FLAG_MASK; }
static inline bool   in_use(const struct block *b)     { return b->size_flags & FLAG_IN_USE; }
static inline bool   is_end(const struct block *b)     { return b->size_flags & FLAG_END; }
static inline void  *payload(struct block *b)          { return (uint8_t *)b + HEADER_SIZE; }
static inline struct free_links *links(struct block *b) { return payload(b); }

/* The checksum's key: odd (so the multiply loses nothing), fixed on the
 * first use - crt0 has filled kovalen_malloc_key before any C code runs,
 * so that is before the first block exists. */
static uint64_t check_key;
extern uint64_t kovalen_malloc_key;       /* start_random.c, filled by crt0 */

static uint64_t key(void)
{
    if (__builtin_expect(check_key == 0, 0)) {
        uint64_t k = kovalen_malloc_key;
        check_key = (k != 0 ? k : CHECK_SECRET) | 1;
    }
    return check_key;
}

/*
 * HOW STRONG (fresh review of audit 14, F5). One multiply and one xor:
 * cheap enough for every header change and check (malloc and free each do
 * several). It catches any accidental damage, and an overflow that writes
 * a header blind passes with a chance of 2^-64. It is NOT a keyed hash an
 * attacker can't invert: given one header whose address and fields are
 * known and its check (a heap read: an info leak), guessing the 35 bits of
 * k >> 29 fixes the rest of k (x is odd-invertible), and a second header
 * confirms the guess - about 2^35 tries offline, seconds to minutes. So it
 * stops blind header forgeries, not an attacker who can read the heap too.
 * A real keyed hash would close that: SipHash-1-3 over the four words took
 * 11.8 ns a call against this one's 0.8 ns (a host microbenchmark, -O2;
 * not measured in Kovalen's malloc benchmark), and malloc and free each
 * check or set several headers. PLAN.md K1271 holds that choice.
 */
static uint64_t checksum(const struct block *b)
{
    uint64_t k = key();
    return (((uintptr_t)b ^ b->prev_size ^ (b->size_flags * 31) ^ (b->requested * 17)) * k)
           ^ (k >> 29);
}

/* Every header change goes through here, so the checksum stays right. */
static void set_header(struct block *b, uint64_t prev_size, uint64_t size,
                       uint64_t flags, uint64_t requested)
{
    b->prev_size = prev_size;
    b->size_flags = size | flags;
    b->requested = requested;
    b->check = checksum(b);
}

static void set_prev_size(struct block *b, uint64_t prev_size)
{
    b->prev_size = prev_size;
    b->check = checksum(b);
}

static __attribute__((noreturn)) void heap_corrupted(const char *what, const void *where)
{
    char message[96];
    snprintf(message, sizeof message, "malloc: %s (block %p)", what, where);
    abort_with(message);
}

static void verify_header(const struct block *b)
{
    if (b->check != checksum(b))
        heap_corrupted("damaged block header - memory was overwritten", b);
}

static inline struct block *next_block(struct block *b)
{
    return (struct block *)((uint8_t *)b + block_size(b));
}

static inline struct block *prev_block(struct block *b)
{
    return (struct block *)((uint8_t *)b - b->prev_size);
}

/* The canary sits right after the program's bytes (maybe unaligned). */
static void write_canary(struct block *b)
{
    uint64_t value = CANARY ^ (uintptr_t)b;
    __builtin_memcpy((uint8_t *)payload(b) + b->requested, &value, CANARY_SIZE);
}

static bool canary_intact(struct block *b)
{
    uint64_t value;
    __builtin_memcpy(&value, (uint8_t *)payload(b) + b->requested, CANARY_SIZE);
    return value == (CANARY ^ (uintptr_t)b);
}

/* ---------------------------------------------------------------- bins -- */

static inline unsigned bin_of(size_t size)
{
    return 63u - (unsigned)__builtin_clzll(size);       /* floor(log2(size)) */
}

static void bin_insert(struct block *b)
{
    unsigned i = bin_of(block_size(b));
    struct free_links *l = links(b);
    l->prev = NULL;
    l->next = bins[i];
    if (bins[i])
        links(bins[i])->prev = b;
    bins[i] = b;
    bin_map |= 1ull << i;
}

static void bin_remove(struct block *b)
{
    unsigned i = bin_of(block_size(b));
    struct free_links *l = links(b);
    /* Safe unlinking: the neighbours (or the bin's head) must point back
     * at b, and be free blocks with good headers, before anything is
     * written through b's links. */
    if (l->prev != NULL) {
        verify_header(l->prev);
        if (in_use(l->prev) || links(l->prev)->next != b)
            heap_corrupted("free list damaged - memory was written after free()", b);
    } else if (bins[i] != b) {
        heap_corrupted("free list damaged - memory was written after free()", b);
    }
    if (l->next != NULL) {
        verify_header(l->next);
        if (in_use(l->next) || links(l->next)->prev != b)
            heap_corrupted("free list damaged - memory was written after free()", b);
    }
    if (l->prev)
        links(l->prev)->next = l->next;
    else
        bins[i] = l->next;
    if (l->next)
        links(l->next)->prev = l->prev;
    if (bins[i] == NULL)
        bin_map &= ~(1ull << i);
}

/* A free block of at least `size` bytes, removed from its bin; or NULL. */
static struct block *bin_take(size_t size)
{
    unsigned i = bin_of(size);
    /* Its own bin: blocks there may be too small; check each. */
    for (struct block *b = bins[i]; b != NULL; b = links(b)->next) {
        verify_header(b);
        if (block_size(b) >= size) {
            bin_remove(b);
            return b;
        }
    }
    /* Any bigger bin: every block there is big enough. */
    uint64_t bigger = i < 63 ? bin_map & ~((2ull << i) - 1) : 0;
    if (bigger == 0)
        return NULL;
    struct block *b = bins[__builtin_ctzll(bigger)];
    verify_header(b);
    bin_remove(b);
    return b;
}

/* -------------------------------------------------------------- arenas -- */

static bool arena_add(void)
{
    struct arena *a = memory_map(ARENA_SIZE, NULL);
    if (a == NULL)
        return false;
    a->magic = ARENA_MAGIC;
    a->size = ARENA_SIZE;
    if (!index_add(a)) {
        memory_unmap(a);
        return false;
    }
    a->prev = NULL;
    a->next = arenas;
    if (arenas)
        arenas->prev = a;
    arenas = a;
    arena_count++;

    /* One big free block, then the end marker (permanently "in use", so
     * nothing ever merges past the end of the arena). */
    struct block *first = (struct block *)(a + 1);
    size_t first_size = ARENA_SIZE - sizeof(struct arena) - HEADER_SIZE;
    set_header(first, 0, first_size, 0, 0);
    struct block *end = next_block(first);
    set_header(end, first_size, 0, FLAG_IN_USE | FLAG_END, 0);
    bin_insert(first);
    return true;
}

static void arena_release(struct arena *a)
{
    if (a->prev)
        a->prev->next = a->next;
    else
        arenas = a->next;
    if (a->next)
        a->next->prev = a->prev;
    arena_count--;
    index_remove(a);
    memory_unmap(a);
}

/*
 * The spare arena is kept mapped, but its RAM need not be: the pages
 * strictly inside its one free block (after the block's header and bin
 * links, before the end marker) are given back to the kernel with
 * MEMORY_ADVICE_DONT_NEED. Nothing reads them until a block is cut from
 * there again - then they come back, zeroed, on first touch (abi/memory.h).
 * A failure only means the RAM stays: harmless.
 */
static size_t give_back_free_pages(struct block *free_block, struct block *end_marker)
{
    uintptr_t from = ((uintptr_t)free_block + MIN_BLOCK + 4095) & ~(uintptr_t)4095;
    uintptr_t to = (uintptr_t)end_marker & ~(uintptr_t)4095;
    if (to > from && memory_advise((void *)from, to - from, MEMORY_ADVICE_DONT_NEED) == 0)
        return to - from;
    return 0;
}

/* Lock held: give back the inner pages of every free block not given
 * back since it was last cut or merged. Returns the bytes. */
static size_t heap_release(void)
{
    size_t bytes = 0;
    freed_since_release = 0;            /* (everything free is given back) */
    for (unsigned i = 0; i < 64; i++) {
        for (struct block *b = bins[i]; b != NULL; b = links(b)->next) {
            verify_header(b);
            if (b->size_flags & FLAG_RELEASED)
                continue;
            bytes += give_back_free_pages(b, next_block(b));
            /* Marked even when nothing was whole pages: no use asking again. */
            set_header(b, b->prev_size, block_size(b), FLAG_RELEASED, 0);
        }
    }
    return bytes;
}

/* ------------------------------------------------------------- malloc -- */

/* Block size needed for `n` bytes, or 0 if absurdly large. */
static size_t needed_size(size_t n)
{
    if (n > ((size_t)1 << 40))
        return 0;
    size_t size = (HEADER_SIZE + n + CANARY_SIZE + ALIGNMENT - 1) & ~(size_t)(ALIGNMENT - 1);
    return size < MIN_BLOCK ? MIN_BLOCK : size;
}

static void *large_alloc(size_t n, size_t size)
{
    struct arena *mapping = memory_map(sizeof(struct arena) + size, NULL);
    if (mapping == NULL)
        return NULL;
    mapping->magic = LARGE_MAGIC;
    mapping->size = sizeof(struct arena) + size;
    if (!index_add(mapping)) {
        memory_unmap(mapping);
        return NULL;
    }
    mapping->prev = NULL;
    mapping->next = large_blocks;
    if (large_blocks)
        large_blocks->prev = mapping;
    large_blocks = mapping;
    large_count++;

    struct block *b = (struct block *)(mapping + 1);
    set_header(b, 0, size, FLAG_IN_USE | FLAG_LARGE, n);
    write_canary(b);
    bytes_in_use += n;
    blocks_in_use++;
    return payload(b);
}

/* Is free block `b` the whole of its arena? Then that arena is empty. */
static inline bool spans_arena(struct block *b)
{
    return b->prev_size == 0 && is_end(next_block(b));
}

/* Use the first `size` bytes of free block `b` for `n` requested bytes;
 * the rest (if big enough) becomes a new free block. */
static void *carve(struct block *b, size_t size, size_t n)
{
    size_t total = block_size(b);
    if (spare_arena != NULL && spans_arena(b) && (struct arena *)b - 1 == spare_arena)
        spare_arena = NULL;                 /* the spare is in use again */
    if (total - size >= MIN_BLOCK) {
        /* The rest's inner pages are given back still if b's were. */
        struct block *rest = (struct block *)((uint8_t *)b + size);
        set_header(rest, size, total - size, b->size_flags & FLAG_RELEASED, 0);
        set_prev_size(next_block(rest), total - size);
        bin_insert(rest);
        total = size;
    }
    set_header(b, b->prev_size, total, FLAG_IN_USE, n);
    write_canary(b);
    bytes_in_use += n;
    blocks_in_use++;
    return payload(b);
}

static void *heap_malloc(size_t n)
{
    size_t size = needed_size(n);
    if (size == 0)
        return NULL;
    if (size > LARGE_THRESHOLD)
        return large_alloc(n, size);

    struct block *b = bin_take(size);
    if (b == NULL) {
        if (!arena_add())
            return NULL;
        b = bin_take(size);
    }
    return carve(b, size, n);
}

void *calloc(size_t count, size_t size)
{
    if (size != 0 && count > SIZE_MAX / size)
        return NULL;                        /* count * size would overflow */
    void *p = malloc(count * size);
    if (p)
        memset(p, 0, count * size);
    return p;
}

/* -------------------------------------------------------------- free -- */

/*
 * The automatic release (K1231). free() gives RAM back by itself, with a
 * hysteresis: only once AUTO_RELEASE_EVERY bytes were freed since the
 * last time, so a program that frees and allocates in a loop advises and
 * faults at most once per that much freeing - not at every free (before
 * K1231 a wholly free spare arena gave its pages back at every free: a
 * malloc+free loop of 64 bytes took 30 us, a system call and a page
 * fault each time). Then the free block just made gives back its inner
 * pages if it is AUTO_RELEASE_MIN or more, or is a whole spare arena.
 * What stays is bounded: free blocks smaller than that, and at most
 * AUTO_RELEASE_EVERY freed since; malloc_release (SIGMEMORY) takes it all.
 */
#define AUTO_RELEASE_MIN    (256 * 1024)
#define AUTO_RELEASE_EVERY  (256 * 1024)

/* Lock held: free block `b` (its end at `after`, in its bin) gives its
 * inner pages back if the above says so. */
static void auto_release(struct block *b, struct block *after, bool whole_arena)
{
    if (freed_since_release < AUTO_RELEASE_EVERY ||
        (!whole_arena && block_size(b) < AUTO_RELEASE_MIN) || (b->size_flags & FLAG_RELEASED))
        return;
    freed_since_release = 0;
    give_back_free_pages(b, after);
    set_header(b, b->prev_size, block_size(b), FLAG_RELEASED, 0);
}

/* Is `b` a block inside one of our arenas or large mappings? */
static bool owned_by_us(const struct block *b)
{
    if (index_capacity == 0)
        return false;                   /* nothing allocated yet */
    uintptr_t address = (uintptr_t)b;
    uintptr_t granule = address >> GRANULE_SHIFT;
    size_t i = index_hash(granule) & (index_capacity - 1);
    for (; index_slots[i].mapping != NULL; i = (i + 1) & (index_capacity - 1)) {
        struct arena *m = index_slots[i].mapping;
        if (m == INDEX_TOMBSTONE || index_slots[i].granule != granule)
            continue;
        /* m is live and ours, so reading its header is safe. */
        if (m->magic == LARGE_MAGIC ? address == (uintptr_t)(m + 1)
                                    : address >= (uintptr_t)(m + 1) &&
                                      address < (uintptr_t)m + m->size)
            return true;
    }
    return false;
}

/* The block behind a pointer from malloc, checked thoroughly. */
static struct block *checked_block(void *pointer)
{
    if ((uintptr_t)pointer % ALIGNMENT != 0)
        heap_corrupted("free/realloc of a pointer malloc never returned", pointer);
    struct block *b = (struct block *)((uint8_t *)pointer - HEADER_SIZE);
    if (!owned_by_us(b))
        heap_corrupted("free/realloc of a pointer malloc never returned", pointer);
    verify_header(b);
    if (!in_use(b) || is_end(b))
        heap_corrupted("block freed twice", pointer);
    if (!canary_intact(b))
        heap_corrupted("program wrote past the end of the block", pointer);
    return b;
}

static void heap_free(void *pointer)
{
    if (pointer == NULL)
        return;
    struct block *b = checked_block(pointer);
    bytes_in_use -= b->requested;
    blocks_in_use--;

    if (b->size_flags & FLAG_LARGE) {
        struct arena *m = (struct arena *)b - 1;
        if (m->magic != LARGE_MAGIC)
            heap_corrupted("damaged large block", pointer);
        if (m->prev)
            m->prev->next = m->next;
        else
            large_blocks = m->next;
        if (m->next)
            m->next->prev = m->prev;
        large_count--;
        index_remove(m);
        memory_unmap(m);
        return;
    }

    /* Merge with free neighbours. */
    size_t size = block_size(b);
    freed_since_release += size;
    struct block *next = next_block(b);
    verify_header(next);
    if (!in_use(next)) {
        bin_remove(next);
        size += block_size(next);
    }
    if (b->prev_size != 0) {
        struct block *prev = prev_block(b);
        verify_header(prev);
        if (!in_use(prev)) {
            bin_remove(prev);
            size += block_size(prev);
            /* b's own header is swallowed by prev: mark it free, so a
             * second free(pointer) is caught as a double free instead of
             * merging the same bytes in twice. */
            set_header(b, b->prev_size, block_size(b), 0, 0);
            b = prev;
        }
    }
    set_header(b, b->prev_size, size, 0, 0);
    struct block *after = next_block(b);
    set_prev_size(after, size);

    /* The whole arena free? Keep it as the spare if there is none yet (or
     * it is the only arena); otherwise give it back to the kernel. */
    if (b->prev_size == 0 && is_end(after)) {
        struct arena *a = (struct arena *)b - 1;
        if (arena_count > 1 && spare_arena != NULL && spare_arena != a) {
            arena_release(a);
            return;
        }
        spare_arena = a;
        bin_insert(b);
        auto_release(b, after, true);
        return;
    }
    bin_insert(b);
    auto_release(b, after, false);
}

/* ------------------------------------------------------------ realloc -- */

static void *heap_realloc(void *pointer, size_t n)
{
    if (pointer == NULL)
        return heap_malloc(n);
    if (n == 0) {
        heap_free(pointer);
        return NULL;
    }
    struct block *b = checked_block(pointer);
    size_t size = needed_size(n);
    if (size == 0)
        return NULL;

    if (!(b->size_flags & FLAG_LARGE)) {
        /* Fits already (shrinking, or growing into the padding)? */
        if (size <= block_size(b)) {
            size_t total = block_size(b);
            bytes_in_use += n - b->requested;
            if (total - size >= MIN_BLOCK) {
                /* Shrinking: give the tail back as a free block (merged
                 * with a free block after it), not kept until free(). */
                struct block *rest = (struct block *)((uint8_t *)b + size);
                size_t rest_size = total - size;
                struct block *next = next_block(b);
                verify_header(next);
                if (!in_use(next)) {
                    bin_remove(next);
                    rest_size += block_size(next);
                }
                set_header(rest, size, rest_size, 0, 0);
                set_prev_size(next_block(rest), rest_size);
                bin_insert(rest);
                total = size;
            }
            set_header(b, b->prev_size, total, FLAG_IN_USE, n);
            write_canary(b);
            return pointer;
        }
        /* Can we grow into a free block right after it? */
        struct block *next = next_block(b);
        verify_header(next);
        if (!in_use(next) && size <= LARGE_THRESHOLD &&
            block_size(b) + block_size(next) >= size) {
            bin_remove(next);
            size_t combined = block_size(b) + block_size(next);
            bytes_in_use -= b->requested;
            blocks_in_use--;
            set_header(b, b->prev_size, combined, 0, 0);
            set_prev_size(next_block(b), combined);
            return carve(b, size, n);          /* contents stay in place */
        }
    }

    /* Move it. */
    void *moved = heap_malloc(n);
    if (moved == NULL)
        return NULL;                           /* the old block stays valid */
    memcpy(moved, pointer, b->requested < n ? b->requested : n);
    heap_free(pointer);
    return moved;
}

/* -------------------------------------------------------- diagnostics -- */

static void heap_get_stats(struct malloc_stats *out)
{
    out->arenas = arena_count;
    out->large_blocks = large_count;
    out->bytes_in_use = bytes_in_use;
    out->blocks_in_use = blocks_in_use;
}

static size_t heap_check(void)
{
    size_t blocks = 0, free_blocks = 0, used = 0;
    for (struct arena *a = arenas; a; a = a->next) {
        if (a->magic != ARENA_MAGIC)
            heap_corrupted("damaged arena header", a);
        struct block *b = (struct block *)(a + 1);
        uint64_t prev_size = 0;
        bool prev_free = false;
        for (;;) {
            if ((uintptr_t)b < (uintptr_t)(a + 1) ||
                (uintptr_t)b + HEADER_SIZE > (uintptr_t)a + a->size)
                heap_corrupted("block outside its arena", b);
            verify_header(b);
            if (b->prev_size != prev_size)
                heap_corrupted("block chain broken", b);
            if (is_end(b))
                break;
            if (block_size(b) < MIN_BLOCK)
                heap_corrupted("impossible block size", b);
            if (in_use(b)) {
                if (!canary_intact(b))
                    heap_corrupted("program wrote past the end of the block", payload(b));
                used++;
                prev_free = false;
            } else {
                if (prev_free)
                    heap_corrupted("two free blocks side by side", b);
                free_blocks++;
                prev_free = true;
            }
            blocks++;
            prev_size = block_size(b);
            b = next_block(b);
        }
    }
    for (struct arena *m = large_blocks; m; m = m->next) {
        if (m->magic != LARGE_MAGIC)
            heap_corrupted("damaged large block", m);
        struct block *b = (struct block *)(m + 1);
        verify_header(b);
        if (!canary_intact(b))
            heap_corrupted("program wrote past the end of the block", payload(b));
        used++;
        blocks++;
    }

    /* Every free block must be in exactly the right bin. */
    size_t in_bins = 0;
    for (unsigned i = 0; i < 64; i++) {
        if (((bin_map >> i) & 1) != (bins[i] != NULL))
            heap_corrupted("bin bitmap wrong", bins[i]);
        for (struct block *b = bins[i]; b; b = links(b)->next) {
            verify_header(b);
            if (in_use(b) || bin_of(block_size(b)) != i)
                heap_corrupted("wrong block in a free bin", b);
            if (++in_bins > free_blocks)
                heap_corrupted("free bins contain a loop", b);
        }
    }
    if (in_bins != free_blocks || used != blocks_in_use)
        heap_corrupted("block counts don't add up", NULL);

    /* The ownership index must know every mapping, and nothing else. */
    size_t expected = 0;
    for (struct arena *a = arenas; a; a = a->next) {
        if (!owned_by_us((struct block *)(a + 1)))
            heap_corrupted("arena missing from the ownership index", a);
        uintptr_t first, last;
        index_span(a, &first, &last);
        expected += last - first + 1;
    }
    for (struct arena *m = large_blocks; m; m = m->next) {
        if (!owned_by_us((struct block *)(m + 1)))
            heap_corrupted("large block missing from the ownership index", m);
        expected++;
    }
    if (expected != index_live)
        heap_corrupted("ownership index count wrong", NULL);
    return blocks;
}

/* ------------------------------------------------------------- threads -- */
/*
 * One lock around the whole allocator: a program's threads may all call
 * malloc and free. Uncontended - the common case, and always in a program
 * with one thread - it costs one atomic instruction each way (thread.c:
 * no system call). heap_corrupted ends the program while holding it,
 * which is fine: exit ends every thread.
 */
static mutex_t heap_lock = MUTEX_INIT;

/* Set by malloc_release_soon (a signal handler may call it: one atomic
 * store, no lock); the next call below does the release. */
static volatile uint32_t release_asked;

static inline void heap_enter(void)
{
    mutex_lock(&heap_lock);
    if (__builtin_expect(release_asked != 0, 0) &&
        __atomic_exchange_n(&release_asked, 0, __ATOMIC_ACQ_REL) != 0)
        heap_release();
}

void *malloc(size_t n)
{
    heap_enter();
    void *p = heap_malloc(n);
    mutex_unlock(&heap_lock);
    return p;
}

void free(void *pointer)
{
    if (pointer == NULL)
        return;
    heap_enter();
    heap_free(pointer);
    mutex_unlock(&heap_lock);
}

void *realloc(void *pointer, size_t n)
{
    heap_enter();
    void *p = heap_realloc(pointer, n);
    mutex_unlock(&heap_lock);
    return p;
}

size_t malloc_release(void)
{
    mutex_lock(&heap_lock);
    __atomic_store_n(&release_asked, 0, __ATOMIC_RELAXED);
    size_t bytes = heap_release();
    mutex_unlock(&heap_lock);
    return bytes;
}

void malloc_release_soon(void)
{
    __atomic_store_n(&release_asked, 1, __ATOMIC_RELEASE);
}

void malloc_get_stats(struct malloc_stats *out)
{
    mutex_lock(&heap_lock);
    heap_get_stats(out);
    mutex_unlock(&heap_lock);
}

size_t malloc_check(void)
{
    mutex_lock(&heap_lock);
    size_t blocks = heap_check();
    mutex_unlock(&heap_lock);
    return blocks;
}
