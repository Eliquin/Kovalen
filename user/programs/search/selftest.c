/*
 * selftest.c - `search --selftest`: the search rules and the index, on a
 * small tree made in /tmp (src/proc/search_app_test.c runs it).
 */
#include "search.h"

static int checks, failed;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failed++;                 \
        printf("  FAILED line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } \
    } while (0)

static bool m(const char *query, const char *name, const char *path, bool is_dir)
{
    struct query q;
    query_parse(&q, query);
    return query_match(&q, name, path, is_dir);
}

static void test_rules(void)
{
    CHECK(m("", "anything", NULL, false), "empty matches all");
    CHECK(m("NOTE", "my notes.txt", NULL, false), "case never matters");
    CHECK(m("not txt", "notes.txt", NULL, false), "every word must match");
    CHECK(!m("not pdf", "notes.txt", NULL, false), "one word missing");
    CHECK(m("pdf|txt", "notes.txt", NULL, false), "either word");
    CHECK(!m("!txt", "notes.txt", NULL, false), "not");
    CHECK(m("!pdf", "notes.txt", NULL, false), "not, other");
    CHECK(m("*.txt", "notes.txt", NULL, false), "wildcard");
    CHECK(!m("*.txt", "notes.txt.bak", NULL, false), "wildcard is the whole name");
    CHECK(m("n?tes*", "Notes.txt", NULL, false), "question mark");
    CHECK(m("ext:txt", "notes.TXT", NULL, false), "ext");
    CHECK(m("ext:mp3;.flac", "song.flac", NULL, false), "ext list");
    CHECK(!m("ext:txt", "txt", NULL, true), "ext: folders never");
    CHECK(m("file:", "a", NULL, false) && !m("file:", "a", NULL, true), "file:");
    CHECK(m("folder:", "a", NULL, true) && !m("folder:", "a", NULL, false), "folder:");
    CHECK(m("path:music", "a.mp3", "/home/x/Music/a.mp3", false), "path:");
    CHECK(!m("music", "a.mp3", "/home/x/Music/a.mp3", false), "plain words: name only");
    CHECK(m("x/mus", "a.mp3", "/home/x/Music/a.mp3", false), "a / means the path");
    CHECK(m("\"my notes\"", "my notes.txt", NULL, false), "a quoted phrase");
    CHECK(!m("\"my notes\"", "notes my.txt", NULL, false), "phrase order");
    CHECK(name_compare("abc", "ABD") < 0 && name_compare("B", "a") > 0, "name order");
    size_t s, l;
    struct query q;
    query_parse(&q, "!zzz tes");
    CHECK(query_highlight(&q, "Notes.txt", &s, &l) && s == 2 && l == 3, "highlight %zu %zu",
          s, l);
    CHECK(wild_match("*", "") && wild_match("a*b*c", "aXXbYc") && !wild_match("a*b", "ac"),
          "wild_match");
}

static void put(const char *path, const char *text)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h >= 0) {
        file_write(h, text, strlen(text));
        handle_close(h);
    }
}

static void test_index(void)
{
    dir_create("/tmp/searchtest");
    dir_create("/tmp/searchtest/docs");
    dir_create("/tmp/searchtest/docs/old");
    put("/tmp/searchtest/readme.txt", "hello");
    put("/tmp/searchtest/docs/plan.txt", "a plan");
    put("/tmp/searchtest/docs/old/plan-2025.txt", "older");
    put("/tmp/searchtest/docs/photo.png", "x");

    struct index ix;
    index_init(&ix);
    index_start(&ix, "/tmp/searchtest");
    int steps = 0;
    while (index_step(&ix, 5) && steps < 10000)
        steps++;
    CHECK(!ix.walking, "the walk ends");
    CHECK(ix.files == 4 && ix.folders == 2, "4 files, 2 folders: %zu %zu", ix.files,
          ix.folders);

    struct query q;
    uint32_t *r;
    size_t n;
    query_parse(&q, "plan");
    CHECK(search_run(&ix, &q, COL_NAME, false, &r, &n) && n == 2, "two plans: %zu", n);
    if (n == 2) {
        CHECK(strcmp(index_name(&ix, r[0]), "plan-2025.txt") == 0, "name order");
        char path[SEARCH_PATH_MAX];
        CHECK(index_path(&ix, r[1], path, sizeof path) &&
              strcmp(path, "/tmp/searchtest/docs/plan.txt") == 0, "path: %s", path);
        CHECK(index_folder(&ix, r[0], path, sizeof path) &&
              strcmp(path, "/tmp/searchtest/docs/old") == 0, "folder: %s", path);
    }
    free(r);
    query_parse(&q, "");
    CHECK(search_run(&ix, &q, COL_SIZE, true, &r, &n) && n == 6, "everything: %zu", n);
    if (n == 6)
        CHECK(strcmp(index_name(&ix, r[0]), "plan.txt") == 0, "biggest first: %s",
              index_name(&ix, r[0]));
    free(r);
    query_parse(&q, "path:old ext:txt");
    CHECK(search_run(&ix, &q, COL_NAME, false, &r, &n) && n == 1, "path and ext: %zu", n);
    free(r);
    index_free(&ix);

    file_delete("/tmp/searchtest/docs/old/plan-2025.txt");
    file_delete("/tmp/searchtest/docs/plan.txt");
    file_delete("/tmp/searchtest/docs/photo.png");
    file_delete("/tmp/searchtest/readme.txt");
    dir_delete("/tmp/searchtest/docs/old");
    dir_delete("/tmp/searchtest/docs");
    dir_delete("/tmp/searchtest");
}

int search_selftest(void)
{
    printf("search self-test\n");
    test_rules();
    test_index();
    printf("  %d checks, %d failed\n", checks, failed);
    return failed == 0 ? 0 : 1;
}
