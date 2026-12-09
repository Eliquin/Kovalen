/*
 * fuzz_searchidx.c - Search's saved index, ~/.search/index (tools/fuzz/
 * net; the format is user/programs/search/store.c).
 *
 * The file is the person's own, in their private home, but it can be
 * damaged (a crash, a full disk, a bad sector, an edit by hand) and
 * Search reads it at every start, then trusts it: every name offset,
 * parent and number in it is used to build paths and sort without
 * another check. So store_decode must refuse anything that would make
 * that use go wrong, and never crash itself.
 *
 * Input: the bytes of an index file. Checked:
 *   - store_decode never reads outside the input or crashes, whatever
 *     the input (AddressSanitizer);
 *   - what it accepts is canonical: written again (store_encode) it is
 *     exactly the same bytes;
 *   - what it accepts is safe to use: every entry's path is built, and
 *     a few searches and every sort are run over it.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "search.h"

const char *fuzz_target_name = "searchidx";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "searchidx: broken promise: %s\n", #c); \
                                  abort(); } } while (0)

static const char *const queries[] = {
    "", "a", "*.txt", "ext:c;h", "path:b", "!x", "a|b c", "folder:", "file: x/y",
};

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    /* Search reads the file into one malloc'ed block (8-byte aligned). */
    void *buffer = malloc(size ? size : 1);
    if (buffer == NULL)
        abort();
    memcpy(buffer, data, size);
    struct index ix;
    index_init(&ix);
    struct store_meta meta;
    int r = store_decode(buffer, size, &ix, &meta);
    if (r != STORE_OK) {
        CHECK(r < 0 && ix.count == 0 && ix.entries == NULL);
        CHECK(store_error_text(r) != NULL);
        free(buffer);
        return 0;
    }
    CHECK(ix.block == buffer);

    /* Canonical: the same bytes again. */
    void *again = NULL;
    size_t again_size = 0;
    CHECK(store_encode(&ix, &meta, &again, &again_size) == STORE_OK);
    CHECK(again_size == size && memcmp(again, data, size) == 0);
    free(again);

    /* Safe to use. */
    char path[SEARCH_PATH_MAX];
    for (uint32_t i = 0; i < ix.count; i++) {
        if (index_path(&ix, i, path, sizeof path))
            CHECK(path[0] != '\0');
        index_folder(&ix, i, path, sizeof path);
    }
    for (size_t k = 0; k < sizeof queries / sizeof queries[0]; k++) {
        struct query q;
        query_parse(&q, queries[k]);
        uint32_t *found = NULL;
        size_t n = 0;
        enum column column = (enum column)(k % COL_COUNT);
        if (search_run(&ix, &q, column, k & 1, &found, &n)) {
            CHECK(n <= ix.count);
            for (size_t j = 0; j < n; j++)
                CHECK(found[j] < ix.count);
        }
        free(found);
    }
    struct search_state st;
    search_state_init(&st);
    search_state_run(&st, &ix, "a", COL_NAME, false);
    search_state_run(&st, &ix, "ab", COL_NAME, true);
    search_state_run(&st, &ix, "ab", COL_PATH, false);
    search_state_free(&st);
    index_free(&ix);                /* frees the buffer too */
    return 0;
}
