/*
 * fetch_island_test.c - `fetch`'s download island on the host (K1322;
 * user/musl/programs/fetch_island.c, user/wm/island_build.c):
 *
 *   - only the person's own fetch may show one: never an agent's, never
 *     with -q
 *   - nothing for the first second, then at most twice a second
 *   - the title, the body, the ring and the time left from the bytes
 *   - every island made - short, long, hostile and random names, sizes
 *     from 0 to huge, known and unknown totals - is built by the library's
 *     own wm_island_build and passes the desktop's wm_island_check
 *   - only Stop on our island stops the download
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fetch_island.h"

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    printf("fetch island host test: FAILED line %d: %s\n", __LINE__, #c); } } while (0)

/* Built and checked as the desktop would see it. */
static bool passes(const struct fetch_island *f)
{
    struct wm_island_set m;
    uint32_t rule = 99;
    int err = wm_island_build(FETCH_ISLAND_ID, &f->island, &m, &rule);
    if (err != 0)
        printf("fetch island host test: refused (%d, rule %u): [%s] [%s]\n", err, rule,
               f->title, f->body);
    return err == 0 && rule == WM_ISLAND_RULE_NONE;
}

static void test_who(void)
{
    CHECK(fetch_island_allowed(false, false));     /* the person's own */
    CHECK(!fetch_island_allowed(false, true));     /* an agent's: never */
    CHECK(!fetch_island_allowed(true, false));     /* -q */
    CHECK(!fetch_island_allowed(true, true));
}

static void test_when(void)
{
    CHECK(!fetch_island_due(1000, 0, 1000));
    CHECK(!fetch_island_due(1000, 0, 1999));       /* over in a moment: nothing */
    CHECK(fetch_island_due(1000, 0, 2000));
    CHECK(!fetch_island_due(1000, 2000, 2499));    /* at most twice a second */
    CHECK(fetch_island_due(1000, 2000, 2500));
    CHECK(!fetch_island_due(5000, 0, 4000));       /* a clock that went back */
}

static void test_words(void)
{
    char s[24];
    fetch_island_size(s, sizeof s, 0);
    CHECK(strcmp(s, "0 KB") == 0);
    fetch_island_size(s, sizeof s, 812 * 1024 + 7);
    CHECK(strcmp(s, "812 KB") == 0);
    fetch_island_size(s, sizeof s, 4 * 1048576 + 524288);
    CHECK(strcmp(s, "4.5 MB") == 0);
    fetch_island_size(s, sizeof s, (1ull << 30) + (1ull << 30) / 4);
    CHECK(strcmp(s, "1.2 GB") == 0);
    fetch_island_size(s, sizeof s, UINT64_MAX);
    CHECK(strstr(s, " GB") != NULL);

    struct fetch_island f;
    /* 2 MB of 10 MB in 2 s: 1 MB/s, 8 s left, 200 per mille. */
    fetch_island_make(&f, "/tmp/notes/big.iso", 2 << 20, 10 << 20, 2000);
    CHECK(strcmp(f.title, "Downloading big.iso") == 0);
    CHECK(strcmp(f.body, "2.0 MB of 10.0 MB \xc2\xb7 1.0 MB/s") == 0);
    CHECK(f.island.kind == WM_ISLAND_PROGRESS && f.island.flags == WM_ISLAND_ONGOING);
    CHECK(f.island.progress == 200);
    CHECK(f.island.seconds_left == 8);
    CHECK(strcmp(f.island.buttons[FETCH_ISLAND_STOP], "Stop") == 0);
    CHECK(f.island.buttons[1] == NULL);
    CHECK(strcmp(f.island.icon, "transfers") == 0);    /* Transfers' island */
    CHECK(passes(&f));
    /* No total: a turning ring, no time. */
    fetch_island_make(&f, "a.txt", 300 * 1024, 0, 1500);
    CHECK(f.island.progress == WM_ISLAND_BUSY && f.island.seconds_left == 0);
    CHECK(strcmp(f.body, "300 KB \xc2\xb7 200 KB/s") == 0);
    CHECK(passes(&f));
    /* All of it, more than said, nothing yet, no time yet. */
    fetch_island_make(&f, "a", 10, 10, 1000);
    CHECK(f.island.progress == WM_ISLAND_PER_MILLE && f.island.seconds_left == 0);
    fetch_island_make(&f, "a", 20, 10, 1000);
    CHECK(f.island.progress == WM_ISLAND_PER_MILLE && passes(&f));
    fetch_island_make(&f, "a", 0, 10, 1000);
    CHECK(f.island.progress == 0 && f.island.seconds_left == 0 && passes(&f));
    fetch_island_make(&f, "a", 5, 10, 0);
    CHECK(f.island.seconds_left == 0 && passes(&f));
    /* Huge: no overflow, a week at most. */
    fetch_island_make(&f, "a", 1u << 20, UINT64_MAX, 1000);
    CHECK(f.island.progress == 0 && f.island.seconds_left == WM_ISLAND_SECONDS_MAX);
    CHECK(passes(&f));
    fetch_island_make(&f, "a", UINT64_MAX - 1, UINT64_MAX, 1);
    CHECK(f.island.progress <= WM_ISLAND_PER_MILLE && passes(&f));
    /* No name. */
    fetch_island_make(&f, "", 1, 2, 3);
    CHECK(strcmp(f.title, "Downloading a file") == 0 && passes(&f));
    fetch_island_make(&f, NULL, 1, 2, 3);
    CHECK(strcmp(f.title, "Downloading a file") == 0);
    fetch_island_make(&f, "dir/", 1, 2, 3);          /* a trailing slash: kept whole */
    CHECK(strcmp(f.title, "Downloading dir/") == 0);
}

static void test_hostile_names(void)
{
    struct fetch_island f;
    /* Controls, DEL, a C1 control, broken and overlong UTF-8, a surrogate:
     * one '?' per byte (the length stays). */
    fetch_island_make(&f, "a\tb\x7f" "c\xc2\x85" "d\xff\xc0\xaf\xed\xa0\x80.bin", 1, 2, 1000);
    CHECK(strcmp(f.title, "Downloading a?b?c??d??????.bin") == 0);
    CHECK(passes(&f));
    /* Letters kept: ż, €, 😀. */
    fetch_island_make(&f, "\xc5\xbc\xe2\x82\xac\xf0\x9f\x98\x80", 1, 2, 1000);
    CHECK(strcmp(f.title, "Downloading \xc5\xbc\xe2\x82\xac\xf0\x9f\x98\x80") == 0);
    CHECK(passes(&f));
    /* Exactly fits: whole. One byte more: cut with "...". */
    char name[128];
    size_t fits = WM_ISLAND_TITLE_MAX - 1 - strlen("Downloading ");
    memset(name, 'x', fits);
    name[fits] = '\0';
    fetch_island_make(&f, name, 1, 2, 1000);
    CHECK(strlen(f.title) == WM_ISLAND_TITLE_MAX - 1 && strstr(f.title, "...") == NULL);
    CHECK(passes(&f));
    name[fits] = 'y';
    name[fits + 1] = '\0';
    fetch_island_make(&f, name, 1, 2, 1000);
    CHECK(strlen(f.title) <= WM_ISLAND_TITLE_MAX - 1);
    CHECK(strcmp(f.title + strlen(f.title) - 3, "...") == 0);
    CHECK(passes(&f));
    /* A long name of 3-byte letters: cut at a letter's start. */
    for (int i = 0; i < 40; i++)
        memcpy(name + 3 * i, "\xe2\x82\xac", 3);
    name[120] = '\0';
    fetch_island_make(&f, name, 1, 2, 1000);
    CHECK(passes(&f));
    /* Random bytes: every island passes. */
    srand(1322);
    for (int round = 0; round < 200000; round++) {
        size_t n = (size_t)(rand() % 100);
        for (size_t i = 0; i < n; i++)
            name[i] = (char)(1 + rand() % 255);
        name[n] = '\0';
        uint64_t total = (uint64_t)rand() * (uint64_t)rand() * (uint64_t)(rand() % 3);
        uint64_t got = total ? (uint64_t)rand() % (total + 1) : (uint64_t)rand();
        fetch_island_make(&f, name, got, total, (uint64_t)(rand() % 100000));
        bool ok = passes(&f);
        CHECK(ok);
        if (!ok)
            break;
    }
}

static void test_stop(void)
{
    struct wm_island_event e = { .id = FETCH_ISLAND_ID, .what = WM_ISLAND_EV_BUTTON,
                                 .button = FETCH_ISLAND_STOP };
    CHECK(fetch_island_stop_pressed(&e));
    e.button = 1;
    CHECK(!fetch_island_stop_pressed(&e));
    e.button = FETCH_ISLAND_STOP;
    e.id = 1;
    CHECK(!fetch_island_stop_pressed(&e));
    e.id = FETCH_ISLAND_ID;
    e.what = WM_ISLAND_EV_CLOSED;                    /* X hides or closes, never stops */
    CHECK(!fetch_island_stop_pressed(&e));
    e.what = WM_ISLAND_EV_HIDDEN;
    CHECK(!fetch_island_stop_pressed(&e));
}

int main(void)
{
    test_who();
    test_when();
    test_words();
    test_hostile_names();
    test_stop();
    printf("fetch island host test: %d of %d checks passed\n", checks - failures, checks);
    return failures != 0;
}
