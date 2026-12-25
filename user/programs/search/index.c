/*
 * index.c - the entries in memory (search.h): adding, paths, and the two
 * orders a finished index keeps.
 *
 * THE NAME ORDER (by_name) is every entry but the roots, sorted by name
 * as the list shows them. A search walks it, so its results come out in
 * name order without sorting. It is made with a merge sort of 8-byte
 * keys - the first four letters of the name, folded to lower case, and
 * the entry's number - that compares whole names only when the first
 * four letters are the same: most comparisons never touch the names.
 * The names pool is then laid out again in that order, so a search reads
 * it from start to end instead of jumping about.
 *
 * THE PATH ORDER: sorting by the Path column means sorting by folder,
 * and building two paths for every comparison (what the first Search
 * did) made it take seconds. Instead, when the walk ends, every folder
 * gets its place in the order of the whole tree - its parent's place,
 * then its own among its brothers by name - stored in its entry's size
 * (a folder has none). Comparing two entries' folders is then comparing
 * two numbers. (That is the order of the folders one by one: "/a/b"
 * comes before "/a-c", as in a file manager's tree, not as the strings.)
 */
#include "search.h"

void index_init(struct index *ix)
{
    memset(ix, 0, sizeof *ix);
    ix->handle = -1;
}

void index_free(struct index *ix)
{
    if (ix->block != NULL) {
        free(ix->block);
    } else {
        free(ix->entries);
        free(ix->names);
        free(ix->by_name);
    }
    free(ix->pending);
    struct index_options keep = ix->options;
    void *lock = ix->lock;
    volatile uint32_t *cancel = ix->cancel;
    index_init(ix);
    ix->options = keep;
    ix->lock = lock;
    ix->cancel = cancel;
}

size_t index_memory(const struct index *ix)
{
    if (ix->block != NULL)
        return store_size(ix);
    return ix->capacity * sizeof(struct entry) + ix->names_capacity +
           (ix->by_name != NULL ? (ix->by_name_count + 1) * sizeof(uint32_t) : 0);
}

const char *index_name(const struct index *ix, uint32_t i)
{
    return ix->names + ix->entries[i].name;
}

/* A loaded index lives in one block: copy it out before it can grow. */
static bool unblock(struct index *ix)
{
    if (ix->block == NULL)
        return true;
    struct entry *e = malloc((ix->count + 1) * sizeof *e);
    char *n = malloc(ix->names_used + 1);
    uint32_t *b = malloc((ix->by_name_count + 1) * sizeof *b);
    if (e == NULL || n == NULL || b == NULL) {
        free(e);
        free(n);
        free(b);
        return false;
    }
    memcpy(e, ix->entries, ix->count * sizeof *e);
    memcpy(n, ix->names, ix->names_used);
    memcpy(b, ix->by_name, ix->by_name_count * sizeof *b);
    free(ix->block);
    ix->block = NULL;
    ix->entries = e;
    ix->capacity = ix->count + 1;
    ix->names = n;
    ix->names_capacity = ix->names_used + 1;
    ix->by_name = b;
    return true;
}

uint32_t index_add(struct index *ix, const char *name, uint32_t parent, uint64_t size,
                   int64_t modified, bool is_dir)
{
    if (!unblock(ix))
        return SEARCH_NO_PARENT;
    size_t length = strlen(name) + 1;
    if (ix->count >= 0x7FFFFFF0u)
        return SEARCH_NO_PARENT;                /* numbers are 32 bits */
    if (ix->count == ix->capacity) {
        /* Grow by half: doubling a 20 MB array wastes 10 MB on average. */
        size_t want = ix->capacity ? ix->capacity + ix->capacity / 2 : 4096;
        struct entry *e = realloc(ix->entries, want * sizeof *e);
        if (e == NULL)
            return SEARCH_NO_PARENT;
        ix->entries = e;
        ix->capacity = want;
    }
    if (ix->names_used + length > ix->names_capacity) {
        size_t want = ix->names_capacity ? ix->names_capacity + ix->names_capacity / 2 : 65536;
        while (want < ix->names_used + length)
            want += want / 2;
        if (want > 0xFFFFFFF0u)
            return SEARCH_NO_PARENT;            /* offsets are 32 bits */
        char *n = realloc(ix->names, want);
        if (n == NULL)
            return SEARCH_NO_PARENT;
        ix->names = n;
        ix->names_capacity = want;
    }
    struct entry *e = &ix->entries[ix->count];
    memset(e, 0, sizeof *e);
    e->name = (uint32_t)ix->names_used;
    e->parent = parent;
    e->size = is_dir ? 0 : size;
    e->modified = modified <= 0 ? 0 : modified > 0xFFFFFFFFll ? 0xFFFFFFFFu : (uint32_t)modified;
    e->flags = is_dir ? ENTRY_DIR : 0;
    memcpy(ix->names + ix->names_used, name, length);
    ix->names_used += length;
    if (parent != SEARCH_NO_PARENT) {
        if (is_dir)
            ix->folders++;
        else
            ix->files++;
    }
    ix->ordered = false;
    ix->version++;
    return (uint32_t)ix->count++;
}

bool index_path(const struct index *ix, uint32_t i, char *out, size_t size)
{
    /* Collect the chain of parents, then write it from the top. */
    uint32_t chain[SEARCH_MAX_DEPTH + 2];
    int n = 0;
    for (uint32_t at = i; at != SEARCH_NO_PARENT && n < (int)(sizeof chain / sizeof chain[0]);
         at = ix->entries[at].parent)
        chain[n++] = at;
    size_t used = 0;
    if (size == 0)
        return false;
    out[0] = '\0';
    for (int k = n - 1; k >= 0; k--) {
        const char *name = index_name(ix, chain[k]);
        if (name[0] == '\0')
            continue;                           /* the root's empty name */
        size_t len = strlen(name);
        if (used + 1 + len + 1 > size)
            return false;
        out[used++] = '/';
        memcpy(out + used, name, len);
        used += len;
        out[used] = '\0';
    }
    if (used == 0 && size >= 2) {
        out[0] = '/';
        out[1] = '\0';
    }
    return true;
}

bool index_folder(const struct index *ix, uint32_t i, char *out, size_t size)
{
    uint32_t parent = ix->entries[i].parent;
    if (parent == SEARCH_NO_PARENT) {
        strlcpy(out, "/", size);
        return true;
    }
    return index_path(ix, parent, out, size);
}

uint32_t index_find_path(const struct index *ix, const char *path)
{
    const char *slash = strrchr(path, '/');
    if (slash == NULL)
        return SEARCH_NO_PARENT;
    const char *name = slash + 1;
    char p[SEARCH_PATH_MAX];
    for (size_t i = 0; i < ix->count; i++) {
        if (ix->entries[i].parent == SEARCH_NO_PARENT || strcmp(index_name(ix, (uint32_t)i), name))
            continue;
        if (index_path(ix, (uint32_t)i, p, sizeof p) && strcmp(p, path) == 0)
            return (uint32_t)i;
    }
    return SEARCH_NO_PARENT;
}

/* ---------------------------------------------------------- finishing -- */

static inline uint32_t fold_byte(uint8_t c)
{
    return c >= 'A' && c <= 'Z' ? c + 32u : c;
}

/* The first four bytes of a name, folded, so that comparing the numbers
 * compares those letters (a shorter name has zeros: comes first, as
 * search_name_compare has it). */
static uint64_t name_key(const char *name, uint32_t i)
{
    uint32_t k = 0;
    int n = 0;
    for (; n < 4 && name[n]; n++)
        k = k << 8 | fold_byte((uint8_t)name[n]);
    for (; n < 4; n++)
        k <<= 8;
    return (uint64_t)k << 32 | i;
}

static inline int key_compare(const struct index *ix, uint64_t a, uint64_t b)
{
    uint32_t ka = (uint32_t)(a >> 32), kb = (uint32_t)(b >> 32);
    if (ka != kb)
        return ka < kb ? -1 : 1;
    int c = 0;
    /* Same first four letters - and no name ended inside them, or both
     * did at the same place (then they are equal). */
    if ((ka & 0xFF) != 0)
        c = search_name_compare(index_name(ix, (uint32_t)a) + 4, index_name(ix, (uint32_t)b) + 4);
    if (c == 0)
        c = (uint32_t)a < (uint32_t)b ? -1 : (uint32_t)a > (uint32_t)b;  /* stable */
    return c;
}

static bool sort_keys(const struct index *ix, uint64_t *keys, size_t n)
{
    if (n < 2)
        return true;
    uint64_t *tmp = malloc(n * sizeof *tmp);
    if (tmp == NULL)
        return false;
    /* Bottom-up merge sort, starting from runs of 8 sorted by insertion. */
    for (size_t lo = 0; lo < n; lo += 8) {
        size_t hi = lo + 8 < n ? lo + 8 : n;
        for (size_t i = lo + 1; i < hi; i++) {
            uint64_t v = keys[i];
            size_t j = i;
            while (j > lo && key_compare(ix, keys[j - 1], v) > 0) {
                keys[j] = keys[j - 1];
                j--;
            }
            keys[j] = v;
        }
    }
    uint64_t *from = keys, *to = tmp;
    for (size_t width = 8; width < n; width *= 2) {
        for (size_t lo = 0; lo < n; lo += 2 * width) {
            size_t mid = lo + width < n ? lo + width : n;
            size_t hi = lo + 2 * width < n ? lo + 2 * width : n;
            size_t i = lo, j = mid, o = lo;
            while (i < mid && j < hi)
                to[o++] = key_compare(ix, from[i], from[j]) <= 0 ? from[i++] : from[j++];
            while (i < mid)
                to[o++] = from[i++];
            while (j < hi)
                to[o++] = from[j++];
        }
        uint64_t *t = from;
        from = to;
        to = t;
    }
    if (from != keys)
        memcpy(keys, from, n * sizeof *keys);
    free(tmp);
    return true;
}

/* The folders' places in the tree's order (see the top), into size. */
static bool path_order(struct index *ix)
{
    size_t n = ix->count;
    uint32_t *child = malloc(n * sizeof *child);    /* first child (reversed list) */
    uint32_t *next = malloc(n * sizeof *next);      /* next brother */
    uint32_t *stack = malloc((n + 1) * sizeof *stack);
    if (child == NULL || next == NULL || stack == NULL) {
        free(child);
        free(next);
        free(stack);
        return false;
    }
    for (size_t i = 0; i < n; i++)
        child[i] = SEARCH_NO_PARENT;
    /* Brothers in name order: prepending in name order leaves each list
     * backwards, which is what the stack below wants. */
    for (size_t k = 0; k < ix->by_name_count; k++) {
        uint32_t i = ix->by_name[k];
        struct entry *e = &ix->entries[i];
        if (!entry_is_dir(e))
            continue;
        next[i] = child[e->parent];
        child[e->parent] = i;
    }
    /* The roots, in order of their paths (they are named by them). */
    size_t sp = 0;
    for (size_t i = n; i-- > 0;)
        if (ix->entries[i].parent == SEARCH_NO_PARENT)
            stack[sp++] = (uint32_t)i;
    for (size_t a = 1; a < sp; a++) {               /* few: insertion sort, backwards */
        uint32_t v = stack[a];
        size_t b = a;
        while (b > 0 && search_name_compare(index_name(ix, stack[b - 1]), index_name(ix, v)) < 0) {
            stack[b] = stack[b - 1];
            b--;
        }
        stack[b] = v;
    }
    uint64_t place = 1;
    while (sp > 0) {
        uint32_t d = stack[--sp];
        ix->entries[d].size = place++;
        for (uint32_t c = child[d]; c != SEARCH_NO_PARENT; c = next[c])
            if (sp < n + 1)
                stack[sp++] = c;
    }
    free(child);
    free(next);
    free(stack);
    return true;
}

bool index_finish(struct index *ix)
{
    if (!unblock(ix))
        return false;
    free(ix->by_name);
    ix->by_name = NULL;
    ix->by_name_count = 0;
    ix->ordered = false;
    size_t n = 0;
    for (size_t i = 0; i < ix->count; i++)
        n += ix->entries[i].parent != SEARCH_NO_PARENT;
    uint64_t *keys = malloc((n + 1) * sizeof *keys);
    if (keys == NULL)
        return false;
    size_t k = 0;
    for (size_t i = 0; i < ix->count; i++)
        if (ix->entries[i].parent != SEARCH_NO_PARENT)
            keys[k++] = name_key(index_name(ix, (uint32_t)i), (uint32_t)i);
    if (!sort_keys(ix, keys, n)) {
        free(keys);
        return false;
    }
    /* The numbers are the keys' low halves. */
    uint32_t *order = malloc((n + 1) * sizeof *order);
    if (order == NULL) {
        free(keys);
        return false;
    }
    for (size_t i = 0; i < n; i++)
        order[i] = (uint32_t)keys[i];
    free(keys);
    ix->by_name = order;
    ix->by_name_count = n;

    /* The names again, in that order (the roots' first). */
    char *names = malloc(ix->names_used + 1);
    if (names != NULL) {
        size_t used = 0;
        for (size_t i = 0; i < ix->count; i++) {
            struct entry *e = &ix->entries[i];
            if (e->parent != SEARCH_NO_PARENT)
                continue;
            size_t len = strlen(ix->names + e->name) + 1;
            memcpy(names + used, ix->names + e->name, len);
            e->name = (uint32_t)used;
            used += len;
        }
        for (size_t j = 0; j < n; j++) {
            struct entry *e = &ix->entries[ix->by_name[j]];
            size_t len = strlen(ix->names + e->name) + 1;
            memcpy(names + used, ix->names + e->name, len);
            e->name = (uint32_t)used;
            used += len;
        }
        free(ix->names);
        ix->names = names;
        ix->names_used = used;
        ix->names_capacity = ix->names_used + 1;
    }
    /* Give back what growing by half left over. */
    if (ix->capacity > ix->count + 1) {
        struct entry *e = realloc(ix->entries, (ix->count + 1) * sizeof *e);
        if (e != NULL) {
            ix->entries = e;
            ix->capacity = ix->count + 1;
        }
    }
    if (!path_order(ix))
        return false;
    ix->ordered = true;
    ix->version++;
    return true;
}
