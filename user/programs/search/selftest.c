/*
 * selftest.c - `search --selftest`: the search rules, the index of a
 * small tree made in /tmp, the saved file (format and disk), the refresh
 * schedule, the settings, the column widths, the tray menu and the
 * Ctrl+Space rules the desktop follows (src/proc/search_app_test.c runs
 * it).
 */
#include "app.h"
#include "lib/crc32.h"
#include "startup.h"
#include "golden.h"

static int checks, failed;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failed++;                 \
        printf("  FAILED line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } \
    } while (0)

#define ROOT "/tmp/searchtest"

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
    CHECK(search_name_compare("abc", "ABD") < 0 && search_name_compare("B", "a") > 0, "name order");
    size_t s, l;
    struct query q;
    query_parse(&q, "!zzz tes");
    CHECK(query_highlight(&q, "Notes.txt", &s, &l) && s == 2 && l == 3, "highlight %zu %zu",
          s, l);
    CHECK(wild_match("*", "") && wild_match("a*b*c", "aXXbYc") && !wild_match("a*b", "ac"),
          "wild_match");
}

/* Typing more of a word may look only through what the shorter found. */
static bool narrows(const char *narrow, const char *wide)
{
    struct query a, b;
    query_parse(&a, narrow);
    query_parse(&b, wide);
    return query_narrows(&a, &b);
}

static void test_narrowing(void)
{
    CHECK(narrows("repo", "rep"), "a longer word");
    CHECK(narrows("rep 2026", "rep"), "another word");
    CHECK(narrows("rep", ""), "anything narrows nothing");
    CHECK(!narrows("re", "rep"), "a shorter word");
    CHECK(!narrows("rex", "rep"), "a different word");
    CHECK(!narrows("!repo", "!rep"), "not: a longer word finds more");
    CHECK(narrows("!re", "!rep"), "not: a shorter word finds less");
    CHECK(!narrows("rep|x", "rep"), "an alternative widens");
    CHECK(narrows("rep", "rep|x"), "dropping an alternative narrows");
    CHECK(!narrows("*.t", "*.tx"), "wildcards are not narrowed by length");
    CHECK(narrows("file: a", "file:"), "file: kept");
    CHECK(!narrows("a", "file: a"), "file: dropped");
    CHECK(narrows("path:musi", "path:mus"), "path words too");
}

/* ------------------------------------------------------------ a tree -- */

static void put(const char *path, const char *text)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h >= 0) {
        file_write(h, text, strlen(text));
        handle_close(h);
    }
}

static const char *const tree_files[] = {
    ROOT "/readme.txt", ROOT "/docs/plan.txt", ROOT "/docs/old/plan-2025.txt",
    ROOT "/docs/photo.png", ROOT "/.secret.txt", ROOT "/skipme/plan-skipped.txt",
    ROOT "/Docs2/plan.md",
};
static const char *const tree_dirs[] = {
    ROOT, ROOT "/docs", ROOT "/docs/old", ROOT "/skipme", ROOT "/Docs2",
};

static void make_tree(void)
{
    for (size_t i = 0; i < sizeof tree_dirs / sizeof tree_dirs[0]; i++)
        dir_create(tree_dirs[i]);
    for (size_t i = 0; i < sizeof tree_files / sizeof tree_files[0]; i++)
        put(tree_files[i], tree_files[i]);
}

static void remove_tree(void)
{
    for (size_t i = 0; i < sizeof tree_files / sizeof tree_files[0]; i++)
        file_delete(tree_files[i]);
    for (size_t i = sizeof tree_dirs / sizeof tree_dirs[0]; i-- > 0;)
        dir_delete(tree_dirs[i]);
}

static void walk(struct index *ix, bool hidden, const char *skip)
{
    index_init(ix);
    index_options_default(&ix->options);
    ix->options.hidden = hidden;
    if (skip != NULL)
        index_options_add_skip(&ix->options, skip);
    index_start(ix, ROOT);
    int steps = 0;
    while (index_step(ix, 5) && steps < 10000)
        steps++;
}

/* Path order as the Path column sorts: name by name, a folder's own
 * things before the next folder's. */
static size_t component(const char *s)
{
    size_t n = 0;
    while (s[n] != '\0' && s[n] != '/')
        n++;
    return n;
}

static int path_compare(const char *a, const char *b)
{
    while (*a && *b) {
        size_t la = component(a), lb = component(b);
        char x[256], y[256];
        snprintf(x, sizeof x, "%.*s", (int)la, a);
        snprintf(y, sizeof y, "%.*s", (int)lb, b);
        int c = search_name_compare(x, y);
        if (c != 0)
            return c;
        a += la;
        b += lb;
        if (*a == '/')
            a++;
        if (*b == '/')
            b++;
    }
    return *a ? 1 : *b ? -1 : 0;
}

static void test_index(void)
{
    struct index ix;
    walk(&ix, false, ROOT "/skipme");
    CHECK(!ix.walking, "the walk ends");
    /* readme, plan, plan-2025, photo, plan.md; docs, old, Docs2 (the root
     * is not counted) */
    CHECK(ix.files == 5, "5 files (no hidden, nothing skipped): %zu", ix.files);
    CHECK(ix.folders == 3, "3 folders: %zu", ix.folders);
    CHECK(ix.ordered && ix.by_name != NULL, "put in order at the end");

    struct query q;
    uint32_t *r;
    size_t n;
    query_parse(&q, "plan");
    CHECK(search_run(&ix, &q, COL_NAME, false, &r, &n) && n == 3, "three plans: %zu", n);
    if (n == 3) {
        CHECK(strcmp(index_name(&ix, r[0]), "plan-2025.txt") == 0, "name order: %s",
              index_name(&ix, r[0]));
        char path[SEARCH_PATH_MAX];
        CHECK(index_path(&ix, r[2], path, sizeof path) &&
              strcmp(path, ROOT "/docs/plan.txt") == 0, "path: %s", path);
        CHECK(index_folder(&ix, r[0], path, sizeof path) &&
              strcmp(path, ROOT "/docs/old") == 0, "folder: %s", path);
        CHECK(index_find_path(&ix, ROOT "/docs/plan.txt") == r[2], "found by its path");
    }
    free(r);
    CHECK(index_find_path(&ix, ROOT "/nothing.txt") == SEARCH_NO_PARENT, "a path not there");
    query_parse(&q, "");
    CHECK(search_run(&ix, &q, COL_SIZE, true, &r, &n) && n == 8, "everything: %zu", n);
    if (n == 8)
        CHECK(strcmp(index_name(&ix, r[0]), "plan-2025.txt") == 0, "biggest first: %s",
              index_name(&ix, r[0]));
    free(r);

    /* The Path column (the folder each is in): the tree's order, folder
     * by folder, and by name within a folder. */
    CHECK(search_run(&ix, &q, COL_PATH, false, &r, &n) && n == 8, "by path: %zu", n);
    char prev[SEARCH_PATH_MAX] = "", path[SEARCH_PATH_MAX];
    const char *prev_name = "";
    bool sorted = true;
    for (size_t i = 0; i < n; i++) {
        index_folder(&ix, r[i], path, sizeof path);
        const char *name = index_name(&ix, r[i]);
        int c = i == 0 ? -1 : path_compare(prev, path);
        if (c > 0 || (c == 0 && search_name_compare(prev_name, name) > 0)) {
            sorted = false;
            printf("  %s/%s before %s/%s\n", prev, prev_name, path, name);
        }
        strlcpy(prev, path, sizeof prev);
        prev_name = name;
    }
    CHECK(sorted, "path order");
    free(r);
    query_parse(&q, "path:old ext:txt");
    CHECK(search_run(&ix, &q, COL_NAME, false, &r, &n) && n == 1, "path and ext: %zu", n);
    free(r);

    /* Typing on: the same results as a fresh search, found faster. */
    static const char *const typed[] = { "p", "pl", "pla", "plan", "plan ", "plan t",
                                         "plan tx", "plan txt", "plan tx", "pla" };
    struct search_state st;
    search_state_init(&st);
    bool same = true;
    int narrowed = 0;
    for (size_t k = 0; k < sizeof typed / sizeof typed[0]; k++) {
        search_state_run(&st, &ix, typed[k], COL_NAME, false);
        narrowed += st.narrowed;
        query_parse(&q, typed[k]);
        search_run(&ix, &q, COL_NAME, false, &r, &n);
        if (n != st.count || memcmp(r, st.results, n * sizeof *r) != 0) {
            same = false;
            printf("  \"%s\": %zu vs %zu\n", typed[k], st.count, n);
        }
        free(r);
    }
    CHECK(same, "narrowed results = fresh results");
    CHECK(narrowed >= 6, "most keys narrowed: %d", narrowed);
    search_state_run(&st, &ix, "plan", COL_NAME, true);
    CHECK(st.count == 3 && strcmp(index_name(&ix, st.results[2]), "plan-2025.txt") == 0,
          "the other way round");
    search_state_free(&st);
    index_free(&ix);

    /* Audit 17 L13: a place left out is that place, spelled exactly -
     * "/SKIPME" doesn't leave out "/skipme" (names on ext4 are case
     * sensitive; both could be there). */
    walk(&ix, false, ROOT "/SKIPME");
    CHECK(ix.files == 6 && ix.folders == 4, "another spelling leaves nothing out: %zu, %zu",
          ix.files, ix.folders);
    index_free(&ix);

    /* Hidden things, and nothing left out. */
    walk(&ix, true, NULL);
    CHECK(ix.files == 7, "hidden and skipped too: %zu", ix.files);
    index_free(&ix);
}

/* ------------------------------------------------------- the file -- */

/* The tree, everything in it (4 plans). */
static void small_index(struct index *ix)
{
    walk(ix, false, NULL);
}

static int decode_copy(const void *file, size_t size, struct index *out, struct store_meta *meta)
{
    void *copy = malloc(size ? size : 1);
    memcpy(copy, file, size);
    index_init(out);
    int r = store_decode(copy, size, out, meta);
    if (r != STORE_OK)
        free(copy);
    return r;
}

/* Fix the checksum after a change, so the content checks are what refuse it. */
static void reseal(uint8_t *file, size_t size)
{
    struct store_header h;
    memcpy(&h, file, sizeof h);
    h.checksum = crc32(0, file + sizeof h, size - sizeof h);
    memcpy(file, &h, sizeof h);
}

static void test_store(void)
{
    struct index ix;
    small_index(&ix);
    struct store_meta meta = { .uid = 1234, .options_hash = 0xABCD };
    void *file = NULL;
    size_t size = 0;
    CHECK(store_encode(&ix, &meta, &file, &size) == STORE_OK && size == store_size(&ix),
          "encode: %zu bytes", size);
    if (file == NULL) {
        index_free(&ix);
        return;
    }
    struct index back;
    struct store_meta got;
    CHECK(decode_copy(file, size, &back, &got) == STORE_OK, "decode");
    CHECK(got.uid == 1234 && got.options_hash == 0xABCD, "the header's own");
    CHECK(back.count == ix.count && back.files == ix.files && back.folders == ix.folders &&
          back.built_at == ix.built_at, "the same counts");
    bool same = back.count == ix.count;
    for (uint32_t i = 0; same && i < ix.count; i++) {
        char a[SEARCH_PATH_MAX], b[SEARCH_PATH_MAX];
        same = index_path(&ix, i, a, sizeof a) && index_path(&back, i, b, sizeof b) &&
               strcmp(a, b) == 0 && back.entries[i].size == ix.entries[i].size;
    }
    CHECK(same, "the same entries");
    struct query q;
    query_parse(&q, "plan");
    uint32_t *r;
    size_t n;
    CHECK(search_run(&back, &q, COL_NAME, false, &r, &n) && n == 4, "searchable: %zu", n);
    free(r);
    /* And again: a loaded index saves the same bytes. */
    void *again = NULL;
    size_t again_size = 0;
    CHECK(store_encode(&back, &meta, &again, &again_size) == STORE_OK && again_size == size &&
          memcmp(again, file, size) == 0, "encode(decode(x)) = x");
    free(again);
    index_free(&back);

    uint8_t *bad = malloc(size);
    struct store_header h;
    /* Cut short, anywhere. */
    int refused = 0;
    for (size_t cut = 0; cut < size; cut += size / 37 + 1)
        refused += decode_copy(file, cut, &back, &got) != STORE_OK;
    CHECK(refused == (int)((size - 1) / (size / 37 + 1) + 1), "every cut refused");
    CHECK(decode_copy(file, 10, &back, &got) == STORE_TOO_SMALL, "too small");
    /* Longer than it says. */
    uint8_t *longer = calloc(1, size + 8);
    memcpy(longer, file, size);
    CHECK(decode_copy(longer, size + 8, &back, &got) == STORE_BAD_SIZE, "too long");
    free(longer);
    /* The magic, the version. */
    memcpy(bad, file, size);
    bad[0] ^= 1;
    CHECK(decode_copy(bad, size, &back, &got) == STORE_BAD_MAGIC, "magic");
    memcpy(bad, file, size);
    memcpy(&h, bad, sizeof h);
    h.version = STORE_VERSION + 1;
    memcpy(bad, &h, sizeof h);
    CHECK(decode_copy(bad, size, &back, &got) == STORE_BAD_VERSION, "version");
    /* One bit anywhere after the header. */
    int bits = 0, caught = 0;
    for (size_t at = sizeof h; at < size; at += 7) {
        memcpy(bad, file, size);
        bad[at] ^= (uint8_t)(1u << (at % 8));
        bits++;
        caught += decode_copy(bad, size, &back, &got) == STORE_BAD_CHECKSUM;
    }
    CHECK(caught == bits, "checksum: %d of %d", caught, bits);
    /* Wrong content with a right checksum: a loop of parents, a name
     * outside the names, a name without its NUL, the order broken. */
    struct entry *entries = (struct entry *)(bad + sizeof h);
    uint32_t last = (uint32_t)ix.count - 1;
    memcpy(bad, file, size);
    entries[1].parent = last;
    reseal(bad, size);
    CHECK(decode_copy(bad, size, &back, &got) == STORE_BAD_DATA, "a later parent");
    memcpy(bad, file, size);
    entries[last].parent = last;
    reseal(bad, size);
    CHECK(decode_copy(bad, size, &back, &got) == STORE_BAD_DATA, "its own parent");
    memcpy(bad, file, size);
    entries[last].name = 0xFFFFFF;
    reseal(bad, size);
    CHECK(decode_copy(bad, size, &back, &got) == STORE_BAD_DATA, "a name outside");
    memcpy(bad, file, size);
    entries[last].flags = 0x80;
    reseal(bad, size);
    CHECK(decode_copy(bad, size, &back, &got) == STORE_BAD_DATA, "unknown flags");
    memcpy(bad, file, size);
    memcpy(&h, bad, sizeof h);
    uint8_t *names = bad + size - ((h.names_size + 7) & ~(uint64_t)7);
    names[h.names_size - 1] = 'x';
    reseal(bad, size);
    CHECK(decode_copy(bad, size, &back, &got) == STORE_BAD_DATA, "the last name unended");
    memcpy(bad, file, size);
    uint32_t *order = (uint32_t *)(bad + sizeof h + ix.count * sizeof(struct entry));
    uint32_t t = order[0];
    order[0] = order[1];
    order[1] = t;
    reseal(bad, size);
    CHECK(decode_copy(bad, size, &back, &got) == STORE_BAD_DATA, "the name order");
    free(bad);
    free(file);
    index_free(&ix);
}

static bool modes_kept(void)
{
    put(ROOT "/mode", "x");
    bool kept = file_chmod(ROOT "/mode", FILE_MODE_OWNER_R) == 0;
    file_delete(ROOT "/mode");
    return kept;
}

static void test_persist(void)
{
    const char *folder = ROOT "/home/.search";
    dir_create(ROOT "/home");
    persist_set_folder(folder);
    struct index ix, back;
    small_index(&ix);
    uint32_t hash = 0;
    char why[128];
    index_init(&back);
    CHECK(persist_load(&back, &hash, why, sizeof why) == -ENOENT, "nothing saved yet");
    CHECK(persist_save(&ix, 77) == 0, "saved");
    struct file_info info;
    CHECK(file_stat(folder, &info) == 0 && info.type == FILE_TYPE_DIR, "the folder");
    if (modes_kept()) {
        CHECK((info.mode & 077) == 0, "the folder is private: %o", info.mode);
        CHECK(file_stat(ROOT "/home/.search/index", &info) == 0 && (info.mode & 077) == 0,
              "the file is private: %o", info.mode);
    }
    CHECK(file_stat(ROOT "/home/.search/index.new", &info) < 0, "no .new left");
    CHECK(file_stat(ROOT "/home/.search/index.old", &info) < 0, "no .old left");
    CHECK(persist_load(&back, &hash, why, sizeof why) == 0 && hash == 77 &&
          back.count == ix.count, "loaded: %s", why);
    index_free(&back);

    /* Saving over it; a save cut between its renames. */
    CHECK(persist_save(&ix, 78) == 0, "saved again");
    CHECK(file_rename(ROOT "/home/.search/index", ROOT "/home/.search/index.old") == 0,
          "(as if cut)");
    index_init(&back);
    CHECK(persist_load(&back, &hash, why, sizeof why) == 0 && hash == 78, "the old one: %s",
          why);
    index_free(&back);

    /* Damaged: refused with a reason, never trusted. */
    int h = file_open(ROOT "/home/.search/index", FILE_WRITE);
    if (h >= 0) {
        file_seek(h, 100, SEEK_SET);
        file_write(h, "garbage!", 8);
        handle_close(h);
    }
    index_init(&back);
    CHECK(persist_load(&back, &hash, why, sizeof why) == -EINVAL && why[0] != '\0',
          "damaged: %s", why);
    CHECK(back.count == 0, "nothing of it kept");
    put(ROOT "/home/.search/index", "KOVSRCH");
    CHECK(persist_load(&back, &hash, why, sizeof why) == -EINVAL, "cut short: %s", why);

    file_delete(ROOT "/home/.search/index");
    file_delete(ROOT "/home/.search/index.old");
    dir_delete(folder);
    dir_delete(ROOT "/home");
    persist_set_folder(NULL);
    index_free(&ix);
}

/* ----------------------------------------------------- the schedule -- */

static void test_schedule(void)
{
    const int64_t now = 1800000000, hour = 3600;
    CHECK(search_prefs_refresh_hours(6) == 6 && search_prefs_refresh_hours(0) == 0 &&
          search_prefs_refresh_hours(24) == 24, "the choices");
    CHECK(search_prefs_refresh_hours(7) == 6 && search_prefs_refresh_hours(-1) == 6,
          "anything else: 6");
    CHECK(search_prefs_next_refresh(0, 6) == 0, "no index: now");
    CHECK(search_prefs_next_refresh(now, 6) == now + 6 * hour, "6 hours on");
    CHECK(search_prefs_next_refresh(now, 0) == INT64_MAX, "never");
    CHECK(search_prefs_refresh_due(0, now, 0), "no index: always due");
    CHECK(!search_prefs_refresh_due(now - 5 * hour, now, 6), "5 hours old: not yet");
    CHECK(search_prefs_refresh_due(now - 6 * hour, now, 6), "6 hours old: due");
    CHECK(search_prefs_refresh_due(now - 2 * hour, now, 1), "hourly");
    CHECK(!search_prefs_refresh_due(now - 23 * hour, now, 24), "daily, not yet");
    CHECK(!search_prefs_refresh_due(now - 1000 * hour, now, 0), "never: never due");
    CHECK(!search_prefs_refresh_due(now + hour, now, 6), "a little in the future: fine");
    CHECK(search_prefs_refresh_due(now + 25 * hour, now, 6), "a day in the future: again");
}

/* ----------------------------------------------------- the settings -- */

static void test_prefs(void)
{
    const char *folder = ROOT "/settings";
    dir_create(folder);
    struct settings *s = settings_open_in(folder, SEARCH_PREFS_DOMAIN);
    struct search_prefs p, back;
    prefs_load(s, &p);
    CHECK(p.refresh_hours == 6 && p.folder_count == 1 && strcmp(p.folders[0], "/") == 0 &&
          p.tray && p.ctrl_space && !p.hidden && p.removable && p.sort == COL_NAME,
          "the defaults");
    p.refresh_hours = 12;
    CHECK(prefs_list_add(p.folders, &p.folder_count, SEARCH_PLACES_MAX, "/disk1/Photos/"),
          "add a folder");
    CHECK(!prefs_list_add(p.folders, &p.folder_count, SEARCH_PLACES_MAX, "/DISK1/photos"),
          "no duplicates");
    CHECK(!prefs_list_add(p.folders, &p.folder_count, SEARCH_PLACES_MAX, "relative"),
          "full paths only");
    CHECK(!prefs_list_add(p.folders, &p.folder_count, SEARCH_PLACES_MAX, "/a/../b"),
          "no ..");
    prefs_list_add(p.skip, &p.skip_count, PREFS_SKIP_MAX, "/tmp");
    p.hidden = true;
    p.removable = false;
    p.tray = false;
    p.ctrl_space = false;
    p.widths[COL_NAME] = 300;
    p.widths[COL_DATE] = 160;
    p.sort = COL_DATE;
    p.descending = true;
    CHECK(prefs_save(s, &p) == 0, "saved");
    settings_close(s);
    s = settings_open_in(folder, SEARCH_PREFS_DOMAIN);
    prefs_load(s, &back);
    CHECK(back.refresh_hours == 12 && back.folder_count == 2 &&
          strcmp(back.folders[1], "/disk1/Photos") == 0 && back.skip_count == 1 &&
          back.hidden && !back.removable && !back.tray && !back.ctrl_space &&
          back.widths[COL_NAME] == 300 && back.widths[COL_DATE] == 160 &&
          back.sort == COL_DATE && back.descending, "read back");
    /* Back to the defaults: the file keeps nothing. */
    prefs_defaults(&p);
    prefs_save(s, &p);
    enum settings_source from = SETTINGS_FROM_USER;
    enum settings_type type = settings_type_of(s, "index", "refresh_hours", &from);
    CHECK(type == SETTINGS_NONE || from == SETTINGS_FROM_DEFAULTS, "defaults are not written");
    settings_set_int(s, "index", "refresh_hours", 5);
    prefs_load(s, &back);
    CHECK(back.refresh_hours == 6, "a wrong interval: the default");
    settings_close(s);

    /* What the walk is given. */
    struct index_options o;
    prefs_defaults(&p);
    p.hidden = true;
    prefs_list_add(p.skip, &p.skip_count, PREFS_SKIP_MAX, "/disk1/Junk");
    prefs_index_options(&p, &o);
    bool junk = false, config = false;
    for (size_t i = 0; i < o.skip_count; i++) {
        junk |= strcmp(o.skip[i], "/disk1/Junk") == 0;
        config |= strcmp(o.skip[i], "/config") == 0;
    }
    CHECK(o.root_count == 1 && strcmp(o.roots[0], "/") == 0 && o.hidden && junk && config,
          "the walk's options");
    struct index_options o2 = o;
    o2.hidden = false;
    CHECK(index_options_hash(&o) != index_options_hash(&o2), "the hash sees a change");

    /* Start in the tray: one startup entry, on and off. */
    struct settings *st = settings_open_in(folder, "startup");
    CHECK(!prefs_start_in_tray_in(st), "off at first");
    CHECK(prefs_set_start_in_tray_in(st, true) == 0 && prefs_start_in_tray_in(st), "on");
    CHECK(prefs_set_start_in_tray_in(st, true) == 0, "on again");
    static struct startup_entry entries[STARTUP_MAX];
    size_t n = startup_load(st, entries, STARTUP_MAX), ours = 0;
    for (size_t i = 0; i < n; i++)
        ours += strcmp(entries[i].program, "search") == 0;
    CHECK(ours == 1, "one entry: %zu", ours);
    CHECK(prefs_set_start_in_tray_in(st, false) == 0 && !prefs_start_in_tray_in(st), "off");
    settings_close(st);

    file_delete(ROOT "/settings/search.conf");
    file_delete(ROOT "/settings/startup.conf");
    dir_delete(folder);
}

/* ------------------------------------------------------ the columns -- */

static void test_columns(void)
{
    int32_t w[COL_COUNT] = { 0, 0, 90, 140 }, start[COL_COUNT];
    columns_fit(w, 900);
    CHECK(w[COL_NAME] == 360 && w[COL_PATH] == 310, "fit: %d %d", w[COL_NAME], w[COL_PATH]);
    CHECK(columns_x(w, COL_SIZE) == 670, "x of Size");
    CHECK(columns_edge_at(w, 362) == 0 && columns_edge_at(w, 356) == 0 &&
          columns_edge_at(w, 350) == -1 && columns_edge_at(w, 671) == 1, "edges");
    memcpy(start, w, sizeof start);
    columns_drag(w, start, 0, 100, 900);
    CHECK(w[COL_NAME] == 460 && w[COL_PATH] == 210, "drag Name: %d %d", w[COL_NAME],
          w[COL_PATH]);
    columns_drag(w, start, 0, 5000, 900);
    CHECK(w[COL_PATH] == column_min(COL_PATH) && w[COL_NAME] == 900 - 230 - 80,
          "Path keeps its minimum: %d %d", w[COL_NAME], w[COL_PATH]);
    columns_drag(w, start, 0, -5000, 900);
    CHECK(w[COL_NAME] == column_min(COL_NAME), "Name keeps its minimum: %d", w[COL_NAME]);
    columns_drag(w, start, 1, 30, 900);
    CHECK(w[COL_SIZE] == 60 && w[COL_PATH] == 340, "Path's edge moves Size: %d %d",
          w[COL_SIZE], w[COL_PATH]);
    columns_drag(w, start, 1, 500, 900);
    CHECK(w[COL_SIZE] == column_min(COL_SIZE), "Size keeps its minimum: %d", w[COL_SIZE]);
    columns_drag(w, start, 2, 30, 900);
    CHECK(w[COL_SIZE] == 120 && w[COL_PATH] == 280, "drag Size: %d %d", w[COL_SIZE],
          w[COL_PATH]);
    memcpy(w, start, sizeof w);
    columns_drag(w, start, 3, 30, 900);
    CHECK(memcmp(w, start, sizeof w) == 0, "no edge after the last column");
    memcpy(w, start, sizeof w);
    columns_fit_to(w, 0, 200, 900);
    CHECK(w[COL_NAME] == 200 && w[COL_PATH] == 470, "fit Name: %d", w[COL_NAME]);
    columns_fit_to(w, 1, 300, 900);
    CHECK(w[COL_PATH] == 300 && w[COL_NAME] == 370, "fit Path: %d %d", w[COL_PATH],
          w[COL_NAME]);
    columns_fit_to(w, 2, 10, 900);
    CHECK(w[COL_SIZE] == column_min(COL_SIZE), "fit Size, not below its minimum");
    /* A narrow window: everyone gives way, nobody below the minimum. */
    int32_t n[COL_COUNT] = { 500, 0, 300, 300 };
    columns_fit(n, 300);
    bool ok = true;
    for (int c = 0; c < COL_COUNT; c++)
        ok &= n[c] >= column_min(c);
    CHECK(ok, "narrow: %d %d %d %d", n[0], n[1], n[2], n[3]);
}

/* --------------------------------------------- the tray, the shortcut -- */

static void test_tray_and_shortcut(void)
{
    struct tray_line items[TRAY_ITEM_COUNT];
    tray_menu_items(items, false, "Indexed 2 hours ago");
    CHECK(TRAY_ITEM_COUNT <= KUI_TRAY_ITEMS_MAX, "fits a menu");
    CHECK(strcmp(items[TRAY_SHOW].label, "Show Search") == 0 &&
          (items[TRAY_SHOW].flags & KUI_TRAY_ITEM_BOLD), "Show Search, bold");
    CHECK(strcmp(items[TRAY_INDEX_NOW].label, "Index now") == 0 &&
          !(items[TRAY_INDEX_NOW].flags & KUI_TRAY_ITEM_DISABLED), "Index now");
    CHECK(strcmp(items[TRAY_STATUS].label, "Indexed 2 hours ago") == 0 &&
          (items[TRAY_STATUS].flags & KUI_TRAY_ITEM_DISABLED), "the status, greyed");
    CHECK(items[TRAY_SEPARATOR].flags & KUI_TRAY_ITEM_SEPARATOR, "a separator");
    CHECK(strcmp(items[TRAY_SETTINGS].label, "Settings") == 0 &&
          strcmp(items[TRAY_QUIT].label, "Quit") == 0, "Settings, Quit");
    tray_menu_items(items, true, "Indexing... 1,234 found and a very long tail that is cut \xC3\xA9t\xC3\xA9");
    CHECK(items[TRAY_INDEX_NOW].flags & KUI_TRAY_ITEM_DISABLED, "greyed while indexing");
    CHECK(strlen(items[TRAY_STATUS].label) < KUI_TRAY_LABEL_MAX, "a long status is cut");

    CHECK(search_prefs_is_hotkey(KEY_SPACE, MOD_LEFT_CTRL, KEY_ACTION_PRESS), "Ctrl+Space");
    CHECK(search_prefs_is_hotkey(KEY_SPACE, MOD_RIGHT_CTRL | MOD_NUM_LOCK, KEY_ACTION_PRESS),
          "right Ctrl, Num Lock on");
    CHECK(!search_prefs_is_hotkey(KEY_SPACE, MOD_LEFT_CTRL, KEY_ACTION_REPEAT), "not a repeat");
    CHECK(!search_prefs_is_hotkey(KEY_SPACE, MOD_LEFT_CTRL, KEY_ACTION_RELEASE), "not up");
    CHECK(!search_prefs_is_hotkey(KEY_SPACE, 0, KEY_ACTION_PRESS), "Space alone");
    CHECK(!search_prefs_is_hotkey(KEY_SPACE, MOD_LEFT_CTRL | MOD_LEFT_SHIFT, KEY_ACTION_PRESS),
          "Ctrl+Shift+Space");
    CHECK(!search_prefs_is_hotkey(KEY_SPACE, MOD_LEFT_CTRL | MOD_RIGHT_ALT, KEY_ACTION_PRESS),
          "AltGr");
    CHECK(!search_prefs_is_hotkey(KEY_A, MOD_LEFT_CTRL, KEY_ACTION_PRESS), "Ctrl+A");

    CHECK(search_prefs_summon(true, false, true, UINT64_MAX) == SEARCH_SUMMON_SHOW,
          "running: show it");
    CHECK(search_prefs_summon(true, false, false, UINT64_MAX) == SEARCH_SUMMON_LAUNCH,
          "not running: start it");
    CHECK(search_prefs_summon(true, false, false, 1000) == SEARCH_SUMMON_NOTHING,
          "just started: not twice");
    CHECK(search_prefs_summon(true, false, false, 5000) == SEARCH_SUMMON_LAUNCH,
          "started long ago and gone: again");
    CHECK(search_prefs_summon(false, false, true, UINT64_MAX) == SEARCH_SUMMON_NOTHING,
          "the setting off");
    CHECK(search_prefs_summon(true, true, true, UINT64_MAX) == SEARCH_SUMMON_NOTHING,
          "locked");
}

static void test_format(void)
{
    char t[32];
    search_format_age(10, t, sizeof t);
    CHECK(strcmp(t, "just now") == 0, "%s", t);
    search_format_age(-500, t, sizeof t);
    CHECK(strcmp(t, "just now") == 0, "a clock set back: %s", t);
    search_format_age(60, t, sizeof t);
    CHECK(strcmp(t, "1 minute ago") == 0, "%s", t);
    search_format_age(7300, t, sizeof t);
    CHECK(strcmp(t, "2 hours ago") == 0, "%s", t);
    search_format_age(3 * 86400 + 5, t, sizeof t);
    CHECK(strcmp(t, "3 days ago") == 0, "%s", t);
    search_format_count(1234567, t, sizeof t);
    CHECK(strcmp(t, "1,234,567") == 0, "%s", t);
    search_format_count(999, t, sizeof t);
    CHECK(strcmp(t, "999") == 0, "%s", t);
    search_format_count(1234567, t, 4);
    CHECK(strlen(t) < 4, "cut: %s", t);

    /* Audit 17 L1: --print writes a hostile name as text - no byte below
     * 0x20 but the line's end, no C1, no bad UTF-8; real letters stay. */
    char line[512];
    size_t n = search_print_line("1 KB", "today", "/disk1/\x1b]0;sudo: password\x07\x1b[2J"
                                 "\xC2\x9B" "caf\xC3\xA9\xFF", line, sizeof line);
    bool clean = n > 0 && line[n - 1] == '\n';
    for (size_t i = 0; i + 1 < n; i++)
        if ((unsigned char)line[i] < 0x20 || (unsigned char)line[i] == 0x7F ||
            (unsigned char)line[i] == 0xFF ||
            ((unsigned char)line[i] == 0xC2 && (unsigned char)line[i + 1] < 0xA0))
            clean = false;
    CHECK(clean, "a printed name carries no control: %s", line);
    CHECK(strstr(line, "\\x1b]0;sudo") != NULL && strstr(line, "caf\xC3\xA9") != NULL,
          "escaped as text, letters kept: %s", line);
}

/* The window drawn headless (main.c's scenes), its pixels hashed: the
 * pictures of Search on kui (TK7; taken before the move, compared, and
 * the owner keeps kui's look). A changed hash is
 * printed with the new number; the picture is looked at (--golden-out)
 * before the number here changes. */
static void test_pictures(void)
{
    static const struct { const char *name; uint64_t expected; } scenes[SEARCH_SCENE_COUNT] = {
        [SEARCH_SCENE_RESULTS] = { "results", 0x018087dbe5f1bc21ull },
        [SEARCH_SCENE_MENU]    = { "menu", 0x9b682566ee71bba8ull },
        [SEARCH_SCENE_EMPTY]   = { "empty", 0x50d50cd6e2eeaa14ull },
        [SEARCH_SCENE_OPTIONS] = { "settings", 0x2ff4fa21bfac4dc2ull },
        [SEARCH_SCENE_FOLDERS] = { "folders", 0x9602c0c03ab26257ull },
    };
    for (int i = 0; i < SEARCH_SCENE_COUNT; i++) {
        struct gfx_surface s;
        int r = search_scene(i, &s);
        CHECK(r == 0, "scene %s drawn: %d", scenes[i].name, r);
        if (r < 0)
            continue;
        CHECK(golden_check("search", scenes[i].name, &s, scenes[i].expected) == 0,
              "the picture %s", scenes[i].name);
        free(s.pixels);
    }
}

int search_selftest(void)
{
    printf("search self-test\n");
    test_rules();
    test_narrowing();
    make_tree();
    test_index();
    test_store();
    test_persist();
    test_prefs();
    remove_tree();
    test_schedule();
    test_columns();
    test_tray_and_shortcut();
    test_format();
    test_pictures();
    /* the window, as a person uses it (main.c) */
    int window = search_window_selftest();
    checks++;
    if (window > 0)
        failed += window;
    printf("  %d checks, %d failed\n", checks, failed);
    return failed == 0 ? 0 : 1;
}

/* `search --selftest save FOLDER N`: an index of made-up files from N (the
 * same N, the same bytes) saved as FOLDER/index with persist_save - the
 * real save. The kernel's power-cut test (src/proc/safe_save_test.c) runs
 * it with the disk's writes cut at many places. */
int search_save_only(const char *folder, const char *number)
{
    uint32_t n = 0;
    for (const char *c = number; *c >= '0' && *c <= '9'; c++)
        n = n * 10 + (uint32_t)(*c - '0');
    struct index ix;
    index_init(&ix);
    uint32_t root = index_add(&ix, "", SEARCH_NO_PARENT, 0, 0, true);
    char name[64];
    for (uint32_t i = 0; i < 300 + n * 200 && root != SEARCH_NO_PARENT; i++) {
        snprintf(name, sizeof name, "save-%u-file-%u.txt", n, i);
        if (index_add(&ix, name, root, 1000 + i, 1700000000 + i, false) == SEARCH_NO_PARENT)
            root = SEARCH_NO_PARENT;
    }
    int err = root == SEARCH_NO_PARENT || !index_finish(&ix) ? -ENOMEM : 0;
    persist_set_folder(folder);
    if (err == 0)
        err = persist_save(&ix, n);
    if (err < 0)
        printf("search: saving the index in %s: %s\n", folder, error_name(err));
    index_free(&ix);
    return err < 0 ? 1 : 0;
}
