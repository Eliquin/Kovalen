/*
 * bench.c - `search --bench [N]`: how fast the index and the searches
 * are, in numbers (src/proc/search_app_test.c runs it; PLAN.md keeps the
 * figures of each round of work).
 *
 *   1. the real tree: a walk of "/" to the end, its time and memory
 *   2. a made-up tree of N entries (100 000 by default; deterministic, so
 *      two runs are the same tree): building it, then the name order
 *   3. searches over it: one-off words, wildcards, ext:, path:, a word
 *      typed letter by letter (what typing costs: each letter a search
 *      of its own, and as the window does it - search_state, which looks
 *      only through what the shorter word found), and the sorts
 *   4. the saved file: making it (store_encode) and reading it back
 *      with every check (store_decode), and its size
 *
 * Every line starts with "bench:" so a log can be grepped. Exit code 0.
 */
#include "search.h"

static uint64_t now_us(void)
{
    return uptime_ns() / 1000;
}

static size_t heap_in_use(void)
{
    struct malloc_stats st;
    malloc_get_stats(&st);
    return st.bytes_in_use;
}

static uint32_t seed = 12345;
static uint32_t rnd(uint32_t below)
{
    seed = seed * 1103515245u + 12345u;
    return (seed >> 8) % below;
}

static const char *const words[] = {
    "report", "notes", "IMG", "photo", "music", "song", "invoice", "draft", "budget",
    "project", "backup", "readme", "index", "main", "test", "data", "log", "config",
    "Kovalen", "holiday", "letter", "scan", "track", "video", "summary", "plan",
};
static const char *const extensions[] = {
    ".txt", ".jpg", ".png", ".mp3", ".c", ".h", ".md", ".pdf", ".flac", "", ".conf", ".bmp",
};
#define COUNT_OF(a) (sizeof (a) / sizeof (a)[0])

/* N entries: about one folder in ten, each in a random earlier folder.
 * No deeper than a walk goes (SEARCH_MAX_DEPTH): past that a would-be
 * folder is a file. */
static void make_tree(struct index *ix, size_t n)
{
    index_init(ix);
    uint32_t *folders = malloc(n * sizeof *folders);
    uint8_t *depth = malloc(n);
    if (folders == NULL || depth == NULL) {
        free(folders);
        free(depth);
        return;
    }
    size_t folder_count = 0;
    depth[folder_count] = 0;
    folders[folder_count++] = index_add(ix, "", SEARCH_NO_PARENT, 0, 0, true);
    char name[96];
    for (size_t i = 1; i < n; i++) {
        bool dir = rnd(10) == 0;
        /* Recent folders are more likely: depth grows like a real disk. */
        size_t pick = folder_count > 8 && rnd(3) != 0 ? folder_count - 1 - rnd(8)
                                                       : rnd((uint32_t)folder_count);
        uint32_t parent = folders[pick];
        if (depth[pick] + 1 >= SEARCH_MAX_DEPTH)
            dir = false;
        const char *w = words[rnd(COUNT_OF(words))];
        if (dir)
            snprintf(name, sizeof name, "%s %u", w, rnd(1000));
        else
            snprintf(name, sizeof name, "%s-%u-%u%s", w, 2000 + rnd(30), rnd(100000),
                     extensions[rnd(COUNT_OF(extensions))]);
        uint32_t e = index_add(ix, name, parent, dir ? 0 : rnd(50000000),
                               1600000000 + (int64_t)rnd(200000000), dir);
        if (e == SEARCH_NO_PARENT)
            break;
        if (dir) {
            depth[folder_count] = (uint8_t)(depth[pick] + 1);
            folders[folder_count++] = e;
        }
    }
    free(folders);
    free(depth);
}

static void time_query(const struct index *ix, const char *text, enum column column,
                       bool descending)
{
    struct query q;
    uint64_t t0 = now_us();
    query_parse(&q, text);
    uint32_t *r = NULL;
    size_t n = 0;
    search_run(ix, &q, column, descending, &r, &n);
    uint64_t us = now_us() - t0;
    static const char *const names[] = { "name", "path", "size", "date" };
    printf("bench: query %-18s sort %-4s %8lu found %8lu us\n", text[0] ? text : "(all)",
           names[column], (unsigned long)n, (unsigned long)us);
    free(r);
}

/* Typing a word letter by letter, as the window does (a search per key). */
static void time_typing(const struct index *ix, const char *word)
{
    char text[64];
    uint64_t total = 0, worst = 0;
    size_t n = strlen(word);
    size_t found = 0;
    for (size_t i = 1; i <= n && i < sizeof text; i++) {
        memcpy(text, word, i);
        text[i] = '\0';
        uint64_t t0 = now_us();
        struct query q;
        query_parse(&q, text);
        uint32_t *r = NULL;
        search_run(ix, &q, COL_NAME, false, &r, &found);
        free(r);
        uint64_t us = now_us() - t0;
        total += us;
        if (us > worst)
            worst = us;
    }
    printf("bench: typing \"%s\": %lu searches, %lu us in all, slowest %lu us, %lu found\n",
           word, (unsigned long)n, (unsigned long)total, (unsigned long)worst,
           (unsigned long)found);
}

/* The same, the way the window searches as you type. */
static void time_typing_state(const struct index *ix, const char *word)
{
    char text[64];
    uint64_t total = 0, worst = 0;
    size_t n = strlen(word);
    struct search_state st;
    search_state_init(&st);
    for (size_t i = 1; i <= n && i < sizeof text; i++) {
        memcpy(text, word, i);
        text[i] = '\0';
        uint64_t t0 = now_us();
        search_state_run(&st, ix, text, COL_NAME, false);
        uint64_t us = now_us() - t0;
        total += us;
        if (us > worst)
            worst = us;
    }
    printf("bench: typing \"%s\" (window): %lu us in all, slowest %lu us, %lu found\n", word,
           (unsigned long)total, (unsigned long)worst, (unsigned long)st.count);
    search_state_free(&st);
}

/* The saved file: write it to memory, read it back with every check. */
static void time_store(const struct index *ix)
{
    struct store_meta meta = { .uid = 1000, .options_hash = 42 };
    void *file = NULL;
    size_t size = 0;
    uint64_t t0 = now_us();
    if (store_encode(ix, &meta, &file, &size) != STORE_OK) {
        printf("bench: store: out of memory\n");
        return;
    }
    uint64_t encoded = now_us() - t0;
    static struct index back;
    index_init(&back);
    struct store_meta got;
    t0 = now_us();
    int err = store_decode(file, size, &back, &got);
    uint64_t decoded = now_us() - t0;
    printf("bench: file: %lu KB (%lu bytes per entry), made in %lu ms, read and checked in "
           "%lu ms %s\n", (unsigned long)(size / 1024),
           (unsigned long)(ix->count ? size / ix->count : 0), (unsigned long)(encoded / 1000),
           (unsigned long)(decoded / 1000), err == STORE_OK ? "" : store_error_text(err));
    if (err == STORE_OK)
        index_free(&back);
    else
        free(file);
}

static size_t number(const char *s)
{
    size_t v = 0;
    while (*s >= '0' && *s <= '9')
        v = v * 10 + (size_t)(*s++ - '0');
    return v;
}

int search_bench(int argc, char **argv)
{
    size_t n = argc >= 3 ? number(argv[2]) : 100000;
    if (n < 100)
        n = 100;
    printf("bench: search benchmark, %lu made-up entries\n", (unsigned long)n);

    /* 1. The real tree. */
    static struct index real;
    size_t before = heap_in_use();
    uint64_t t0 = now_us();
    index_init(&real);
    index_options_default(&real.options);
    index_start(&real, "/");
    while (index_step(&real, 1000))
        ;
    uint64_t walk = now_us() - t0;
    printf("bench: walk of /: %lu entries in %lu ms, %lu KB of memory\n",
           (unsigned long)(real.files + real.folders), (unsigned long)(walk / 1000),
           (unsigned long)((heap_in_use() - before) / 1024));
    index_free(&real);

    /* 2. The made-up tree. */
    static struct index ix;
    before = heap_in_use();
    t0 = now_us();
    make_tree(&ix, n);
    uint64_t built = now_us() - t0;
    t0 = now_us();
    index_finish(&ix);
    uint64_t ordered = now_us() - t0;
    size_t bytes = heap_in_use() - before;
    printf("bench: made-up tree: %lu entries built in %lu ms, name order in %lu ms\n",
           (unsigned long)ix.count, (unsigned long)(built / 1000),
           (unsigned long)(ordered / 1000));
    printf("bench: memory: %lu KB in all, %lu bytes per entry\n", (unsigned long)(bytes / 1024),
           (unsigned long)(ix.count ? bytes / ix.count : 0));

    /* 3. Searches. */
    time_query(&ix, "", COL_NAME, false);
    time_query(&ix, "report", COL_NAME, false);
    time_query(&ix, "zzqx", COL_NAME, false);
    time_query(&ix, "img 2026", COL_NAME, false);
    time_query(&ix, "*.jpg", COL_NAME, false);
    time_query(&ix, "ext:txt;md", COL_NAME, false);
    time_query(&ix, "path:music", COL_NAME, false);
    time_query(&ix, "!test", COL_NAME, false);
    time_query(&ix, "report", COL_PATH, false);
    time_query(&ix, "", COL_PATH, false);
    time_query(&ix, "", COL_SIZE, true);
    time_query(&ix, "", COL_DATE, true);
    time_typing(&ix, "holiday-2026");
    time_typing(&ix, "kovalen");
    time_typing_state(&ix, "holiday-2026");
    time_typing_state(&ix, "kovalen");

    /* 4. The file. */
    time_store(&ix);
    index_free(&ix);
    printf("bench: done\n");
    return 0;
}
