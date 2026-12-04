/*
 * selftest.c - `files --selftest`: checks the explorer's core for real.
 *
 * The kernel's test suite runs this (src/proc/files_test.c) and expects
 * exit code 0. It needs no screen: it exercises the parts that never
 * draw - paths, listing and sorting, copying, moving and deleting trees,
 * and the refusals - on real filesystems:
 *
 *   /tmp/files-selftest-PID/          everything happens in here
 *       src/  a.txt b.bmp file1.txt file2.txt File10.txt
 *             sub/deep/c.txt (200 KB: several copy chunks)
 *             empty/
 *
 * /tmp and / are two different RAM volumes, so moving between them
 * takes the "copy, then delete the original" road that a move to a
 * disk takes - and a move to /res (read-only) shows that a failed copy
 * keeps the original.
 *
 * Every check prints what failed; the run goes on to the end (one
 * failure shouldn't hide the next) and ALWAYS removes what it made, even
 * after failures. The exit code is the number of failed checks (capped).
 */
#include "files.h"

static int checks, failures;

#define CHECK(condition, ...)                                                \
    do {                                                                     \
        checks++;                                                            \
        if (!(condition)) {                                                  \
            failures++;                                                      \
            printf("files selftest: FAILED line %d: %s\n    ", __LINE__,     \
                   #condition);                                              \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
        }                                                                    \
    } while (0)

static char root[FILE_PATH_MAX];       /* /tmp/files-selftest-PID */
static char scratch_top[FILE_PATH_MAX]; /* /files-selftest-PID (another volume) */

/* root + "/" + relative, for brevity in the checks. */
static const char *at(const char *relative)
{
    static char buffers[4][FILE_PATH_MAX];
    static int next;
    char *out = buffers[next++ % 4];
    snprintf(out, FILE_PATH_MAX, "%s/%s", root, relative);
    return out;
}

static int write_file(const char *path, const void *data, size_t size)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return h;
    long n = size > 0 ? file_write(h, data, size) : 0;
    int err = handle_close(h);
    if (n < 0)
        return (int)n;
    if ((size_t)n != size)
        return -EIO;
    return err;
}

static bool exists(const char *path)
{
    struct file_info info;
    return file_stat(path, &info) == 0;
}

/* Are the two files byte for byte the same? */
static bool same_contents(const char *a, const char *b)
{
    static uint8_t x[4096], y[4096];
    int ha = file_open(a, FILE_READ), hb = file_open(b, FILE_READ);
    bool same = ha >= 0 && hb >= 0;
    while (same) {
        long na = file_read(ha, x, sizeof x), nb = file_read(hb, y, sizeof y);
        if (na != nb || na < 0 || memcmp(x, y, (size_t)(na > 0 ? na : 0)) != 0)
            same = false;
        if (na <= 0)
            break;
    }
    if (ha >= 0) handle_close(ha);
    if (hb >= 0) handle_close(hb);
    return same;
}

static bool report_mentions(const struct op_report *r, const char *text)
{
    for (int i = 0; i < REPORT_LINES; i++)
        if (strstr(r->lines[i], text) != NULL)
            return true;
    return false;
}

/* ------------------------------------------------------------ paths -- */

static void test_paths(void)
{
    char out[FILE_PATH_MAX];
    static const struct { const char *base, *in, *expected; } cases[] = {
        { NULL, "/", "/" },
        { NULL, "//tmp///a/", "/tmp/a" },
        { NULL, "/tmp/./a/../b", "/tmp/b" },
        { NULL, "/..", "/" },
        { NULL, "/a/b/../../..", "/" },
        { "/tmp", "x/y", "/tmp/x/y" },
        { "/tmp/a", "..", "/tmp" },
        { "/tmp", "../../disk", "/disk" },
        { "/", ".", "/" },
        { "/tmp", "/res", "/res" },
        { NULL, "/a..b/.c", "/a..b/.c" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int err = path_resolve(cases[i].base, cases[i].in, out);
        CHECK(err == 0 && strcmp(out, cases[i].expected) == 0,
              "resolve(%s, %s) = %d '%s', expected '%s'", cases[i].base ? cases[i].base : "-",
              cases[i].in, err, err == 0 ? out : "", cases[i].expected);
    }
    CHECK(path_resolve(NULL, "relative", out) == -EINVAL, "relative without a base");
    CHECK(path_resolve("/", "", out) == -EINVAL, "empty path");
    /* Too long must fail, never be cut. */
    char long_path[FILE_PATH_MAX + 20];
    memset(long_path, 'x', sizeof long_path - 1);
    long_path[0] = '/';
    long_path[sizeof long_path - 1] = '\0';
    CHECK(path_resolve(NULL, long_path, out) == -ENAMETOOLONG, "an overlong path");
    /* In place. */
    strlcpy(out, "/tmp/../res/", sizeof out);
    CHECK(path_resolve(NULL, out, out) == 0 && strcmp(out, "/res") == 0, "in place: %s", out);

    CHECK(path_join("/", "tmp", out) == 0 && strcmp(out, "/tmp") == 0, "join root: %s", out);
    CHECK(path_join("/tmp", "a.txt", out) == 0 && strcmp(out, "/tmp/a.txt") == 0, "join");
    CHECK(path_join("/tmp", "a/b", out) == -EINVAL, "join refuses a '/'");
    CHECK(path_join("/tmp", "", out) == -EINVAL, "join refuses an empty name");
    char name[FILE_NAME_MAX];
    memset(name, 'n', sizeof name - 1);
    name[sizeof name - 1] = '\0';
    CHECK(path_join("/tmp", name, out) == -ENAMETOOLONG, "join too long");

    path_parent("/tmp/a/b", out);
    CHECK(strcmp(out, "/tmp/a") == 0, "parent: %s", out);
    path_parent("/tmp", out);
    CHECK(strcmp(out, "/") == 0, "parent of a volume: %s", out);
    path_parent("/", out);
    CHECK(strcmp(out, "/") == 0, "parent of the root: %s", out);
    CHECK(strcmp(path_name("/tmp/a.txt"), "a.txt") == 0, "name");
    CHECK(strcmp(path_name("/"), "/") == 0, "name of the root");

    CHECK(path_is_within("/tmp/a", "/tmp"), "within");
    CHECK(path_is_within("/tmp", "/tmp"), "within itself");
    CHECK(!path_is_within("/tmpx", "/tmp"), "not within a longer name");
    CHECK(!path_is_within("/tmp", "/tmp/a"), "not within a child");
    CHECK(path_is_within("/anything", "/"), "everything is within /");
    CHECK(path_is_root("/") && !path_is_root("/tmp"), "is_root");
    CHECK(path_is_top_level("/tmp") && !path_is_top_level("/tmp/a") && !path_is_top_level("/"),
          "is_top_level");

    CHECK(strcmp(name_extension("photo.BMP"), "BMP") == 0, "extension");
    CHECK(strcmp(name_extension(".profile"), "") == 0, "a dot file has no extension");
    CHECK(strcmp(name_extension("archive.tar.gz"), "gz") == 0, "last extension");
    CHECK(strcmp(name_extension("noext"), "") == 0, "no extension");
    CHECK(strcmp(name_extension("trailing."), "") == 0, "trailing dot");

    CHECK(name_problem("report.txt") == NULL, "a good name");
    CHECK(name_problem("") != NULL, "empty name");
    CHECK(name_problem(".") != NULL && name_problem("..") != NULL, "dot names");
    CHECK(name_problem("a/b") != NULL, "slash");
    CHECK(name_problem("a\tb") != NULL, "control character");
    CHECK(name_problem("a?b") != NULL && name_problem("a:b") != NULL, "FAT characters");
    CHECK(name_problem("ends.") != NULL && name_problem("ends ") != NULL, "trailing dot/space");
    CHECK(name_problem(name) == NULL, "255 bytes is the longest name allowed");
    CHECK(name_problem(long_path + 1) != NULL, "a name too long");
    CHECK(name_problem("caf\xC3\xA9") == NULL, "UTF-8 is fine");

    CHECK(name_compare("file2", "file10") < 0, "natural order");
    CHECK(name_compare("File10", "file9") > 0, "natural order, case");
    CHECK(name_compare("a", "B") < 0, "case-insensitive");
    CHECK(name_compare("a", "A") != 0, "different names never compare equal");
    CHECK(name_compare("x007", "x7") != 0 && name_compare("x007", "x8") < 0, "leading zeros");
    CHECK(name_compare("abc", "abcd") < 0, "prefix first");
    CHECK(name_compare("n99999999999999999999", "n100000000000000000000") < 0, "huge numbers");
    CHECK(name_starts_with("Readme.txt", "rEA", 3) && !name_starts_with("ab", "abc", 3),
          "starts_with");
}

/* ----------------------------------------------------- the test tree -- */

#define BIG_SIZE 200000

static bool build_tree(void)
{
    int failures_before = failures;
    static uint8_t big[BIG_SIZE];
    for (size_t i = 0; i < BIG_SIZE; i++)
        big[i] = (uint8_t)(i * 7 + (i >> 9));
    int err = dir_create(root);
    CHECK(err == 0, "create %s: %s", root, error_name(err));
    if (err < 0)
        return false;
    const char *dirs[] = { "src", "src/sub", "src/sub/deep", "src/empty" };
    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        err = dir_create(at(dirs[i]));
        CHECK(err == 0, "create %s: %s", dirs[i], error_name(err));
    }
    struct { const char *name; const char *data; size_t size; } files[] = {
        { "src/a.txt", "hello", 5 },
        { "src/b.bmp", "BMxxxxxxxx", 10 },
        { "src/file1.txt", "1", 1 },
        { "src/file2.txt", "22", 2 },
        { "src/File10.txt", "", 0 },
        { "src/sub/deep/c.txt", (const char *)big, BIG_SIZE },
    };
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        err = write_file(at(files[i].name), files[i].data, files[i].size);
        CHECK(err == 0, "write %s: %s", files[i].name, error_name(err));
    }
    return failures == failures_before;
}

#define TREE_FILES   6
#define TREE_FOLDERS 4                  /* src, sub, deep, empty */
#define TREE_BYTES   (5 + 10 + 1 + 2 + 0 + BIG_SIZE)

static void test_listing(void)
{
    struct listing l;
    int err = listing_load(&l, at("src"));
    CHECK(err == 0, "list src: %s", error_name(err));
    if (err < 0)
        return;
    CHECK(l.count == 7 && l.folders == 2 && l.files == 5, "counts %u %u %u",
          (unsigned)l.count, (unsigned)l.folders, (unsigned)l.files);
    CHECK(l.bytes == 18, "bytes %lu", (unsigned long)l.bytes);

    listing_sort(&l, SORT_NAME, false);
    static const char *const by_name[] = { "empty", "sub", "a.txt", "b.bmp", "file1.txt",
                                           "file2.txt", "File10.txt" };
    for (size_t i = 0; i < 7 && i < l.count; i++)
        CHECK(strcmp(item_name(&l, &l.items[i]), by_name[i]) == 0, "by name [%u] = %s",
              (unsigned)i, item_name(&l, &l.items[i]));
    CHECK(l.items[3].kind == KIND_IMAGE && l.items[2].kind == KIND_TEXT &&
          l.items[0].kind == KIND_FOLDER, "kinds");

    /* Descending: folders still first, the rest reversed. */
    listing_sort(&l, SORT_NAME, true);
    CHECK(l.items[0].kind == KIND_FOLDER && l.items[1].kind == KIND_FOLDER &&
          strcmp(item_name(&l, &l.items[0]), "sub") == 0 &&
          strcmp(item_name(&l, &l.items[2]), "File10.txt") == 0, "by name, descending");

    listing_sort(&l, SORT_SIZE, true);
    CHECK(strcmp(item_name(&l, &l.items[2]), "b.bmp") == 0 &&
          strcmp(item_name(&l, &l.items[6]), "File10.txt") == 0, "by size, descending");
    listing_sort(&l, SORT_TYPE, false);
    CHECK(l.items[2].kind == KIND_IMAGE && l.items[3].kind == KIND_TEXT, "by type");

    char text[32];
    item_type_text(&l, &l.items[2], text, sizeof text);
    CHECK(strcmp(text, "BMP image") == 0, "type text %s", text);
    /* The same, without a listing (the Properties window's way). */
    CHECK(kind_for("/bin", "notepad", FILE_TYPE_FILE) == KIND_PROGRAM, "kind of /bin/notepad");
    CHECK(kind_for("/tmp", "a.BMP", FILE_TYPE_FILE) == KIND_IMAGE, "kind of a.BMP");
    CHECK(kind_for("/tmp", "x", FILE_TYPE_DIR) == KIND_FOLDER, "kind of a folder");
    type_text_for(KIND_FILE, "archive.zip", text, sizeof text);
    CHECK(strcmp(text, "ZIP file") == 0, "type text of archive.zip: %s", text);
    type_text_for(KIND_TEXT, "notes.txt", text, sizeof text);
    CHECK(strcmp(text, "Text document") == 0, "type text of notes.txt: %s", text);
    listing_free(&l);

    CHECK(listing_load(&l, at("nothing-here")) == -ENOENT, "a missing folder");
    CHECK(listing_load(&l, at("src/a.txt")) == -ENOTDIR, "a file isn't a folder");
    CHECK(l.items == NULL && l.count == 0, "a failed load leaves the listing empty");

    format_size(0, text, sizeof text);
    CHECK(strcmp(text, "0 bytes") == 0, "%s", text);
    format_size(1025, text, sizeof text);
    CHECK(strcmp(text, "2 KB") == 0, "%s", text);
    format_size(1468006, text, sizeof text);
    CHECK(strcmp(text, "1.4 MB") == 0, "%s", text);
    format_size(5ull << 40, text, sizeof text);
    CHECK(strcmp(text, "5.0 TB") == 0, "%s", text);
    format_date(0, text, sizeof text);
    CHECK(text[0] == '\0', "unknown date");
    format_date(1764770700, text, sizeof text);         /* 2025-12-03 14:05 UTC */
    CHECK(strcmp(text, "2025-12-03 14:05") == 0, "date %s", text);
}

/* Stop at the first call: for testing cancellation. */
static bool cancel_at_once(void *context, const struct op_report *r, const char *verb,
                           const char *current)
{
    (void)r; (void)verb; (void)current;
    int *calls = context;
    (*calls)++;
    return false;
}

static void test_operations(void)
{
    struct tree_count count;
    int err = tree_count(at("src"), &count, NULL);
    CHECK(err == 0 && count.files == TREE_FILES && count.folders == TREE_FOLDERS &&
          count.bytes == TREE_BYTES, "count: %d %u files %u folders %lu bytes", err,
          count.files, count.folders, (unsigned long)count.bytes);

    /* A copy into the same folder is called "- Copy". */
    char copy[FILE_PATH_MAX];
    err = free_destination(root, "src", true, true, copy);
    CHECK(err == 0 && strcmp(copy, at("src - Copy")) == 0, "copy name %s", copy);
    struct op_report r;
    report_init(&r);
    err = copy_tree(at("src"), copy, &r, NULL);
    CHECK(err == 0 && r.failures == 0 && r.files == TREE_FILES && r.folders == TREE_FOLDERS &&
          r.bytes == TREE_BYTES && r.items == 1, "copy: %d, %u failures (%s), %u files",
          err, r.failures, r.lines[0], r.files);
    CHECK(same_contents(at("src/sub/deep/c.txt"), at("src - Copy/sub/deep/c.txt")),
          "the big file was copied exactly");
    CHECK(same_contents(at("src/a.txt"), at("src - Copy/a.txt")), "a.txt copied");
    CHECK(exists(at("src - Copy/empty")), "the empty folder was copied");
    char again[FILE_PATH_MAX];
    CHECK(free_destination(root, "src", true, true, again) == 0 &&
          strcmp(again, at("src - Copy (2)")) == 0, "second copy name %s", again);
    CHECK(free_destination(root, "src", true, false, again) == 0 &&
          strcmp(again, at("src (2)")) == 0, "pasted elsewhere %s", again);
    CHECK(free_destination(at("src"), "a.txt", false, true, again) == 0 &&
          strcmp(again, at("src/a - Copy.txt")) == 0, "file copy name %s", again);
    CHECK(free_destination(at("src"), "new.txt", false, false, again) == 0 &&
          strcmp(again, at("src/new.txt")) == 0, "a free name stays %s", again);

    /* Refusals. */
    char why[REPORT_LINE_MAX];
    CHECK(paste_problem(at("src"), at("src/sub"), false, why, sizeof why) != NULL,
          "a folder into its own subfolder");
    CHECK(paste_problem(at("src"), at("src"), false, why, sizeof why) != NULL,
          "a folder into itself");
    CHECK(paste_problem(at("src/a.txt"), "/bin", false, why, sizeof why) != NULL,
          "into read-only /bin");
    CHECK(paste_problem(at("src/a.txt"), "/", false, why, sizeof why) != NULL, "into /");
    CHECK(paste_problem(at("missing.txt"), root, false, why, sizeof why) != NULL,
          "a missing source");
    CHECK(paste_problem(at("src/a.txt"), at("src"), true, why, sizeof why) != NULL,
          "moving into the same folder");
    CHECK(paste_problem("/tmp", root, true, why, sizeof why) != NULL, "moving a volume");
    CHECK(paste_problem("/res/file.bmp", root, true, why, sizeof why) != NULL,
          "moving out of read-only /res");
    CHECK(paste_problem("/res/file.bmp", root, false, why, sizeof why) == NULL,
          "but copying out of it is fine: %s", why);
    CHECK(paste_problem(at("src/a.txt"), copy, false, why, sizeof why) == NULL,
          "a good paste: %s", why);
    CHECK(paste_problem(at("src/a.txt"), at("src"), false, why, sizeof why) == NULL,
          "copying into the same folder is fine: %s", why);
    CHECK(folder_write_problem("/res") != NULL && folder_write_problem("/") != NULL &&
          folder_write_problem(root) == NULL, "write problems");

    /* copy_tree protects itself too, whatever the caller checked. */
    report_init(&r);
    err = copy_tree(at("src"), at("src/sub/inside"), &r, NULL);
    CHECK(err < 0 && r.failures == 1 && !exists(at("src/sub/inside")), "copy into itself");

    /* Errors are reported with the path and the reason. */
    report_init(&r);
    err = copy_tree(at("nope"), at("nope-copy"), &r, NULL);
    CHECK(err == -ENOENT && r.failures == 1 && report_mentions(&r, "nope") &&
          report_mentions(&r, error_name(-ENOENT)) && !exists(at("nope-copy")),
          "missing source: %d '%s'", err, r.lines[0]);
    report_init(&r);
    err = copy_tree(at("src/a.txt"), "/res/files-selftest.txt", &r, NULL);
    CHECK(err < 0 && r.failures == 1 && report_mentions(&r, "/res/files-selftest.txt"),
          "copy into read-only: %d '%s'", err, r.lines[0]);
    report_init(&r);
    err = copy_tree(at("src/a.txt"), at("src/b.bmp"), &r, NULL);
    CHECK(err == -EEXIST && r.failures == 1, "never overwrite: %d", err);
    struct file_info info;
    CHECK(file_stat(at("src/b.bmp"), &info) == 0 && info.size == 10, "b.bmp untouched");

    /* Cancelling stops at once and leaves no half-copied file. */
    int calls = 0;
    struct op_context cancel = { cancel_at_once, &calls, 0 };
    report_init(&r);
    err = copy_tree(at("src/sub/deep/c.txt"), at("cancelled.txt"), &r, &cancel);
    CHECK(err < 0 && r.cancelled && calls == 1 && !exists(at("cancelled.txt")),
          "cancel: %d, cancelled %d, calls %d", err, r.cancelled, calls);

    /* Move on the same volume: a rename. */
    report_init(&r);
    err = move_tree(copy, at("moved"), &r, NULL);
    CHECK(err == 0 && r.items == 1 && !exists(copy) && exists(at("moved/sub/deep/c.txt")),
          "move: %d '%s'", err, r.lines[0]);
    /* Rename a file. */
    err = file_rename(at("moved/a.txt"), at("moved/renamed.txt"));
    CHECK(err == 0 && exists(at("moved/renamed.txt")) && !exists(at("moved/a.txt")),
          "rename: %s", error_name(err));
    report_init(&r);
    CHECK(move_tree(at("moved"), at("moved/sub/x"), &r, NULL) < 0 && exists(at("moved")),
          "move into itself is refused");
    report_init(&r);
    CHECK(move_tree("/tmp", at("tmp-moved"), &r, NULL) == -EBUSY && exists("/tmp"),
          "moving a volume is refused");

    /* Move to another volume (/ is a different RAM volume from /tmp):
     * copied, then the original removed. Into a folder made for it at
     * the top - itself a "top-level place", which the explorer would
     * refuse to move or delete. */
    char elsewhere[FILE_PATH_MAX];
    snprintf(elsewhere, sizeof elsewhere, "/files-selftest-%ld/moved", (long)getpid());
    err = dir_create(scratch_top);
    CHECK(err == 0, "create %s: %s", scratch_top, error_name(err));
    report_init(&r);
    err = move_tree(at("moved"), elsewhere, &r, NULL);
    CHECK(err == 0 && r.failures == 0 && !exists(at("moved")) && r.files == TREE_FILES,
          "move across volumes: %d '%s'", err, r.lines[0]);
    char moved_big[FILE_PATH_MAX];
    snprintf(moved_big, sizeof moved_big, "%s/sub/deep/c.txt", elsewhere);
    CHECK(same_contents(at("src/sub/deep/c.txt"), moved_big), "moved content is intact");
    /* And back. */
    report_init(&r);
    err = move_tree(elsewhere, at("moved"), &r, NULL);
    CHECK(err == 0 && !exists(elsewhere) && exists(at("moved/renamed.txt")),
          "move back: %d '%s'", err, r.lines[0]);
    report_init(&r);
    CHECK(delete_tree(scratch_top, &r, NULL) == -EBUSY && exists(scratch_top),
          "a top-level folder can't be deleted by the explorer");
    err = dir_delete(scratch_top);
    CHECK(err == 0, "remove %s: %s", scratch_top, error_name(err));
    /* A move whose copy fails keeps the original. */
    report_init(&r);
    err = move_tree(at("moved"), "/res/files-selftest", &r, NULL);
    CHECK(err < 0 && r.failures >= 1 && exists(at("moved/sub/deep/c.txt")) &&
          report_mentions(&r, "was kept"), "failed move keeps the original: %d '%s' '%s'", err,
          r.lines[0], r.lines[1]);

    /* Deleting a volume or the root is refused before anything happens. */
    report_init(&r);
    CHECK(delete_tree("/tmp", &r, NULL) == -EBUSY && exists(root), "delete /tmp refused");
    report_init(&r);
    CHECK(delete_tree("/", &r, NULL) == -EBUSY && exists(root), "delete / refused");
    report_init(&r);
    CHECK(delete_tree("/bin/files", &r, NULL) < 0 && exists("/bin/files"),
          "delete in /bin fails cleanly");

    /* Recursive delete with exact counts. */
    report_init(&r);
    err = delete_tree(at("moved"), &r, NULL);
    CHECK(err == 0 && r.files == TREE_FILES && r.folders == TREE_FOLDERS && !exists(at("moved")),
          "delete: %d %u files %u folders '%s'", err, r.files, r.folders, r.lines[0]);
}

/* A folder with many entries: listing, sorting and deleting stay correct. */
static void test_many(void)
{
    enum { MANY = 400 };
    int err = dir_create(at("many"));
    CHECK(err == 0, "create many: %s", error_name(err));
    if (err < 0)
        return;
    for (int i = MANY - 1; i >= 0; i--) {
        char name[48];
        snprintf(name, sizeof name, "many/f%d.txt", i);
        err = write_file(at(name), "", 0);
        if (err < 0) {
            CHECK(err == 0, "create %s: %s", name, error_name(err));
            return;
        }
    }
    uint64_t start = uptime_ms();
    struct listing l;
    err = listing_load(&l, at("many"));
    CHECK(err == 0 && l.count == MANY, "list many: %d, %u", err, (unsigned)l.count);
    if (err == 0) {
        listing_sort(&l, SORT_NAME, false);
        bool ordered = true;
        for (size_t i = 0; i < l.count; i++) {
            char expected[32];
            snprintf(expected, sizeof expected, "f%u.txt", (unsigned)i);
            if (strcmp(item_name(&l, &l.items[i]), expected) != 0)
                ordered = false;
        }
        CHECK(ordered, "natural order of %d files", MANY);
        listing_free(&l);
    }
    printf("files selftest: listed and sorted %d entries in %lu ms\n", MANY,
           (unsigned long)(uptime_ms() - start));
    struct op_report r;
    report_init(&r);
    err = delete_tree(at("many"), &r, NULL);
    CHECK(err == 0 && r.files == MANY && r.folders == 1, "delete many: %d %u", err, r.files);
}

int files_selftest(void)
{
    snprintf(root, sizeof root, "/tmp/files-selftest-%ld", (long)getpid());
    snprintf(scratch_top, sizeof scratch_top, "/files-selftest-%ld", (long)getpid());
    test_paths();
    if (exists(root)) {
        /* Left over from an earlier run that was killed: start clean. */
        struct op_report r;
        report_init(&r);
        delete_tree(root, &r, NULL);
    }
    if (build_tree()) {
        test_listing();
        test_operations();
        test_many();
    }

    /* Clean up, whatever happened. */
    struct op_report r;
    report_init(&r);
    char elsewhere[FILE_PATH_MAX];
    snprintf(elsewhere, sizeof elsewhere, "%s/moved", scratch_top);
    if (exists(elsewhere))
        delete_tree(elsewhere, &r, NULL);
    if (exists(scratch_top))
        dir_delete(scratch_top);
    if (exists(root))
        delete_tree(root, &r, NULL);
    CHECK(!exists(root) && !exists(scratch_top), "clean-up: %s", r.lines[0]);

    if (failures == 0) {
        printf("files selftest: all %d checks passed\n", checks);
        return 0;
    }
    printf("files selftest: %d of %d checks FAILED\n", failures, checks);
    return failures > 100 ? 100 : failures;
}
