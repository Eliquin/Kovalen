/*
 * malloctest - tests memory in user mode: the kernel's SYS_MEMORY_MAP and
 * SYS_MEMORY_UNMAP, its per-process limit, and the malloc allocator.
 * Prints each failure; exit code = number of failures (0 = all passed).
 *
 * Helper modes for the kernel's tests (proc/proc_test.c), each of which
 * must END the program with the abort code 134 and a clear message:
 *   malloctest unlink   a freed block's list links overwritten (a
 *                    use-after-free write), then malloc (audit 14, M1)
 *   malloctest smash    a stack buffer overrun past its end (the canary,
 *                    R4-M2)
 */
#include "kovalen.h"

static int failures;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            printf("malloctest: FAILED line %d: %s\n", __LINE__, #condition);  \
            failures++;                                                        \
        }                                                                      \
    } while (0)

/* A simple deterministic random number generator (xorshift). */
static uint64_t rng_state = 0x123456789abcdefull;
static uint64_t random_next(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static void test_kernel_mappings(void)
{
    int err;
    /* Fresh memory is zeroed and writable. */
    uint8_t *page = memory_map(10000, &err);
    CHECK(page != NULL && err == 0);
    if (page) {
        bool zeroed = true;
        for (int i = 0; i < 10000; i++)
            zeroed &= page[i] == 0;
        CHECK(zeroed);
        memset(page, 0x5A, 10000);
        CHECK(page[9999] == 0x5A);
        CHECK(memory_unmap(page) == 0);
        CHECK(memory_unmap(page) == -EINVAL);   /* already gone */
    }

    /* Invalid requests. */
    CHECK(memory_map(0, &err) == NULL && err == -EINVAL);
    CHECK(memory_map((size_t)2 << 30, &err) == NULL && err == -EINVAL);
    CHECK(memory_unmap((void *)0x400000) == -EINVAL);    /* our own code */
    CHECK(memory_unmap((void *)0x1234) == -EINVAL);

    /* Two mappings never touch: there is a guard page between them. */
    uint8_t *a = memory_map(4096, NULL), *b = memory_map(4096, NULL);
    CHECK(a && b && (b > a + 4096 || a > b + 4096));
    memory_unmap(a);
    memory_unmap(b);

    /* The per-process limit (256 MiB): taking 16 MiB pieces must stop
     * with ENOMEM - either at the limit or when RAM runs short - and
     * giving them back must make memory available again. */
    void *pieces[32];
    int count = 0;
    for (; count < 32; count++) {
        pieces[count] = memory_map(16u << 20, &err);
        if (pieces[count] == NULL)
            break;
    }
    CHECK(count < 32 && err == -ENOMEM);
    CHECK(count >= 1);
    for (int i = 0; i < count; i++)
        CHECK(memory_unmap(pieces[i]) == 0);
    void *again = memory_map(16u << 20, &err);
    CHECK(again != NULL);
    if (again)
        memory_unmap(again);
    printf("malloctest: %d x 16 MiB mapped before ENOMEM\n", count);
}

static void test_malloc_basics(void)
{
    CHECK(malloc((size_t)1 << 50) == NULL);
    CHECK(calloc((size_t)1 << 40, (size_t)1 << 40) == NULL);   /* overflow */
    free(NULL);

    /* Alignment, and every block usable. */
    void *blocks[100];
    for (int i = 0; i < 100; i++) {
        blocks[i] = malloc((size_t)i * 7 + 1);
        CHECK(blocks[i] != NULL && ((uintptr_t)blocks[i] & 15) == 0);
        memset(blocks[i], i, (size_t)i * 7 + 1);
    }
    for (int i = 0; i < 100; i++) {
        uint8_t *p = blocks[i];
        CHECK(p[0] == (uint8_t)i && p[i * 7] == (uint8_t)i);
        free(p);
    }

    uint32_t *zeroed = calloc(1000, sizeof(uint32_t));
    CHECK(zeroed != NULL);
    bool all_zero = true;
    for (int i = 0; zeroed && i < 1000; i++)
        all_zero &= zeroed[i] == 0;
    CHECK(all_zero);
    free(zeroed);

    /* realloc keeps the contents, growing and shrinking. */
    char *text = malloc(8);
    strlcpy(text, "Kovalen", 8);
    for (size_t size = 16; size <= 1 << 20; size *= 2) {
        text = realloc(text, size);
        CHECK(text != NULL && strcmp(text, "Kovalen") == 0);
    }
    text = realloc(text, 8);
    CHECK(text != NULL && strcmp(text, "Kovalen") == 0);
    free(text);

    /* Large blocks get their own mapping and go back when freed. */
    struct malloc_stats before, during, after;
    malloc_get_stats(&before);
    void *big = malloc(5u << 20);
    malloc_get_stats(&during);
    CHECK(big != NULL && during.large_blocks == before.large_blocks + 1);
    if (big)
        memset(big, 1, 5u << 20);
    free(big);
    malloc_get_stats(&after);
    CHECK(after.large_blocks == before.large_blocks);
}

/* The secrets crt0 took from the kernel's AT_RANDOM bytes (audit 14). */
extern uintptr_t __stack_chk_guard;

/* Block header as malloc.c lays it out (its first 32 bytes). */
struct header_copy {
    uint64_t prev_size, size_flags, requested, check;
};

static void test_secrets(void)
{
    /* The canary: from the kernel, not the file's fallback; its lowest
     * byte zero. */
    CHECK(__stack_chk_guard != 0x5a17c0ffee00d500ull);
    CHECK((__stack_chk_guard & 0xff) == 0);
    CHECK(__stack_chk_guard >> 8 != 0);
    /* malloc's header checksum is keyed with this process's secret, not
     * the constant it once was (a fake header could then be made). */
    uint8_t *p = malloc(40);
    CHECK(p != NULL);
    if (p != NULL) {
        struct header_copy h;
        memcpy(&h, p - sizeof h, sizeof h);
        uint64_t address = (uintptr_t)(p - sizeof h);
        uint64_t old_style = (address ^ h.prev_size ^ (h.size_flags * 31) ^ (h.requested * 17))
                             * 0x9e3779b97f4a7c15ull;
        CHECK(h.check != old_style);
        /* Nor today's formula over the fallback key (only for a start
         * without AT_RANDOM): the key really is this process's own. */
        uint64_t fallback = 0x9e3779b97f4a7c15ull | 1;
        uint64_t fixed_key = ((address ^ h.prev_size ^ (h.size_flags * 31) ^ (h.requested * 17))
                              * fallback) ^ (fallback >> 29);
        CHECK(h.check != fixed_key);
        free(p);
    }
}

/* malloc_release (audit 14, M2): a big free block between live ones gives
 * its pages back - before, only a wholly free arena did. */
static void test_malloc_release(void)
{
    enum { PIECE = 200 * 1024, PIECES = 4 };
    struct process_details d;
    malloc_release();                               /* earlier tests' blocks */
    char *pieces[PIECES];
    for (int i = 0; i < PIECES; i++) {
        pieces[i] = malloc(PIECE);
        CHECK(pieces[i] != NULL);
        if (pieces[i] != NULL)
            memset(pieces[i], 0x77, PIECE);         /* resident */
    }
    /* The last stays: the others are free blocks the heap keeps (an
     * arena with a live block isn't given back). */
    for (int i = 0; i < PIECES - 1; i++)
        free(pieces[i]);
    CHECK(process_details(getpid(), &d) == 0);
    uint64_t before = d.private_bytes;
    size_t given = malloc_release();
    CHECK(given >= (size_t)PIECE - 2 * 4096);
    CHECK(process_details(getpid(), &d) == 0);
    CHECK(d.private_bytes + PIECE - 2 * 4096 <= before);
    /* Asked again: nothing more to give (the blocks are marked). */
    CHECK(malloc_release() == 0);
    /* The memory is still the heap's: it can be used again. */
    uint8_t *again = malloc(PIECE);
    CHECK(again != NULL);
    if (again != NULL) {
        memset(again, 1, PIECE);
        free(again);
    }
    /* From a signal handler's side: only a flag; the next call releases.
     * (The count since the last release starts again here, so freeing
     * `more` stays below the automatic release's 256 KiB.) */
    malloc_release();
    char *more = malloc(PIECE);
    CHECK(more != NULL);
    if (more != NULL)
        memset(more, 2, PIECE);
    free(more);
    CHECK(process_details(getpid(), &d) == 0);
    before = d.private_bytes;
    malloc_release_soon();
    CHECK(process_details(getpid(), &d) == 0);
    CHECK(d.private_bytes + 4096 >= before);        /* nothing yet */
    free(malloc(16));                               /* now */
    CHECK(process_details(getpid(), &d) == 0);
    CHECK(d.private_bytes + PIECE - 2 * 4096 <= before);
    free(pieces[PIECES - 1]);
    malloc_check();
}

/* K1231: the automatic release. Freeing 256 KiB or more into a free
 * block that big, between live blocks, gives its pages back without
 * malloc_release; a malloc+free loop doesn't (the hysteresis), and a
 * block smaller than 256 KiB isn't given back by itself. */
static void test_auto_release(void)
{
    enum { PIECE = 200 * 1024, PIECES = 4 };
    struct process_details d;
    malloc_release();                               /* the count starts at 0 */
    char *pieces[PIECES];
    for (int i = 0; i < PIECES; i++) {
        pieces[i] = malloc(PIECE);
        CHECK(pieces[i] != NULL);
        if (pieces[i] != NULL)
            memset(pieces[i], 0x55, PIECE);
    }
    /* One piece freed: 200 KiB, below both marks - it stays resident. */
    CHECK(process_details(getpid(), &d) == 0);
    uint64_t before = d.private_bytes;
    free(pieces[1]);
    CHECK(process_details(getpid(), &d) == 0);
    CHECK(d.private_bytes + 8192 >= before);
    /* A second beside it: a free block of 400 KiB, 400 KiB freed - its
     * pages go back by themselves. */
    free(pieces[2]);
    CHECK(process_details(getpid(), &d) == 0);
    CHECK(d.private_bytes + PIECE <= before);
    CHECK(malloc_release() < (size_t)PIECE);        /* nothing big left to give */
    /* A loop of small blocks gives nothing back at each call: the pages
     * of a block cut and freed 100 times stay (no fault, no advice). */
    CHECK(process_details(getpid(), &d) == 0);
    before = d.private_bytes;
    for (int i = 0; i < 100; i++) {
        char *p = malloc(1024);
        CHECK(p != NULL);
        if (p != NULL)
            p[0] = 1;
        free(p);
    }
    CHECK(process_details(getpid(), &d) == 0);
    CHECK(d.private_bytes + 4096 >= before);
    free(pieces[0]);
    free(pieces[3]);
    malloc_check();
}

/* malloctest unlink: a use-after-free write over a free block's links. */
static int unlink_damaged(void)
{
    char *a = malloc(100), *b = malloc(100), *c = malloc(100);
    if (a == NULL || b == NULL || c == NULL)
        return 2;
    free(b);                                        /* b: a free list's head */
    /* "next" now names a's header - a block in use, a write target. */
    void *fake[2] = { a - 32, NULL };
    memcpy(b, fake, sizeof fake);
    char *d = malloc(100);                          /* takes b: must stop */
    printf("malloctest unlink: malloc went on with damaged links (%p)\n", (void *)d);
    return 1;
}

/* malloctest smash: write past a stack buffer's end, as an overflow does. */
static volatile size_t smash_size = 64;
static __attribute__((noinline)) int smash_stack(void)
{
    char buffer[16];
    memset(buffer, 'x', smash_size);                /* 48 bytes too many */
    __asm__ volatile ("" : : "r"(buffer) : "memory"); /* the writes happen */
    return buffer[3];
}

/* Thousands of random allocations and frees, checking contents and the
 * heap's integrity along the way; at the end everything must be free. */
static void test_malloc_stress(void)
{
    enum { SLOTS = 512, ROUNDS = 20000 };
    static uint8_t *slot[SLOTS];
    static size_t slot_size[SLOTS];
    struct malloc_stats start;
    malloc_get_stats(&start);

    for (int round = 0; round < ROUNDS; round++) {
        int i = (int)(random_next() % SLOTS);
        if (slot[i]) {
            /* Contents intact? Every byte was set to a value from i. */
            CHECK(slot[i][0] == (uint8_t)i && slot[i][slot_size[i] - 1] == (uint8_t)i);
            if (random_next() & 1) {
                free(slot[i]);
                slot[i] = NULL;
                continue;
            }
            size_t new_size = 1 + random_next() % 3000;
            uint8_t *moved = realloc(slot[i], new_size);
            CHECK(moved != NULL);
            if (moved == NULL)
                continue;
            size_t keep = new_size < slot_size[i] ? new_size : slot_size[i];
            CHECK(moved[keep - 1] == (uint8_t)i);
            slot[i] = moved;
            slot_size[i] = new_size;
            memset(moved, i, new_size);
        } else {
            size_t size = (random_next() % 8 == 0) ? 1 + random_next() % 300000
                                                   : 1 + random_next() % 500;
            slot[i] = malloc(size);
            CHECK(slot[i] != NULL);
            if (slot[i] == NULL)
                continue;
            slot_size[i] = size;
            memset(slot[i], i, size);
        }
        if (round % 2000 == 0)
            malloc_check();
    }
    malloc_check();
    for (int i = 0; i < SLOTS; i++) {
        free(slot[i]);
        slot[i] = NULL;
    }
    malloc_check();
    struct malloc_stats end;
    malloc_get_stats(&end);
    CHECK(end.blocks_in_use == start.blocks_in_use);
    CHECK(end.bytes_in_use == start.bytes_in_use);
    CHECK(end.large_blocks == start.large_blocks);
    CHECK(end.arenas <= 1);          /* empty arenas were given back */
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "unlink") == 0)
        return unlink_damaged();
    if (argc == 2 && strcmp(argv[1], "smash") == 0) {
        int seen = smash_stack();
        printf("malloctest smash: the overrun was returned through (%d)\n", seen);
        return 1;
    }
    test_kernel_mappings();
    test_secrets();
    test_malloc_basics();
    test_malloc_release();
    test_auto_release();
    test_malloc_stress();
    printf("malloctest: %s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures;
}
