/*
 * memtest - tests memory in user mode: the kernel's SYS_MEMORY_MAP and
 * SYS_MEMORY_UNMAP, its per-process limit, and the malloc allocator.
 * Prints each failure; exit code = number of failures (0 = all passed).
 */
#include "kovalen.h"

static int failures;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            printf("memtest: FAILED line %d: %s\n", __LINE__, #condition);     \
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
    printf("memtest: %d x 16 MiB mapped before ENOMEM\n", count);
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
    (void)argc; (void)argv;
    test_kernel_mappings();
    test_malloc_basics();
    test_malloc_stress();
    printf("memtest: %s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures;
}
