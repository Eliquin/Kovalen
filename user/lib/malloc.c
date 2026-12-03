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
 *                 address - a damaged or fake header is noticed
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
 *   returned to the kernel - except one, kept as a spare: a program that
 *   allocates and frees around an arena boundary would otherwise map and
 *   unmap a whole arena on every call.
 *
 * THREADS
 *   A LearnOS process has exactly one thread, so no locking is needed.
 */
#include "learnos.h"

#define ARENA_SIZE       (1024 * 1024)
#define LARGE_THRESHOLD  (256 * 1024)
#define ALIGNMENT        16

#define FLAG_IN_USE      1ull
#define FLAG_LARGE       2ull
#define FLAG_END         4ull
#define FLAG_MASK        15ull

#define ARENA_MAGIC      0x41524e4541524e41ull   /* "ARNEARNA" */
#define LARGE_MAGIC      0x4c524745424c4f4bull
#define CHECK_SECRET     0x9e3779b97f4a7c15ull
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
/* One completely free arena is kept instead of being returned, so a
 * program that hovers at an arena boundary (malloc, free, malloc, ...)
 * doesn't map and unmap 1 MiB - a system call plus 256 zeroed pages - on
 * every call. At most one such spare exists at any time. */
static struct arena *spare_arena;

/* ------------------------------------------------------------- headers -- */

static inline size_t block_size(const struct block *b) { return b->size_flags & ~FLAG_MASK; }
static inline bool   in_use(const struct block *b)     { return b->size_flags & FLAG_IN_USE; }
static inline bool   is_end(const struct block *b)     { return b->size_flags & FLAG_END; }
static inline void  *payload(struct block *b)          { return (uint8_t *)b + HEADER_SIZE; }
static inline struct free_links *links(struct block *b) { return payload(b); }

static uint64_t checksum(const struct block *b)
{
    return ((uintptr_t)b ^ b->prev_size ^ (b->size_flags * 31) ^ (b->requested * 17))
           * CHECK_SECRET;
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
    memory_unmap(a);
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
        struct block *rest = (struct block *)((uint8_t *)b + size);
        set_header(rest, size, total - size, 0, 0);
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

void *malloc(size_t n)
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

/* Is `b` a block inside one of our arenas or large mappings? */
static bool owned_by_us(const struct block *b)
{
    uintptr_t address = (uintptr_t)b;
    for (struct arena *a = arenas; a; a = a->next)
        if (address >= (uintptr_t)(a + 1) && address < (uintptr_t)a + a->size)
            return true;
    for (struct arena *m = large_blocks; m; m = m->next)
        if (address == (uintptr_t)(m + 1))
            return true;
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

void free(void *pointer)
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
        memory_unmap(m);
        return;
    }

    /* Merge with free neighbours. */
    size_t size = block_size(b);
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
    }
    bin_insert(b);
}

/* ------------------------------------------------------------ realloc -- */

void *realloc(void *pointer, size_t n)
{
    if (pointer == NULL)
        return malloc(n);
    if (n == 0) {
        free(pointer);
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
    void *moved = malloc(n);
    if (moved == NULL)
        return NULL;                           /* the old block stays valid */
    memcpy(moved, pointer, b->requested < n ? b->requested : n);
    free(pointer);
    return moved;
}

/* -------------------------------------------------------- diagnostics -- */

void malloc_get_stats(struct malloc_stats *out)
{
    out->arenas = arena_count;
    out->large_blocks = large_count;
    out->bytes_in_use = bytes_in_use;
    out->blocks_in_use = blocks_in_use;
}

size_t malloc_check(void)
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
    return blocks;
}
