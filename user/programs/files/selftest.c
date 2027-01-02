/*
 * selftest.c - `files --selftest`: checks the explorer's core for real.
 *
 * The kernel's test suite runs this (src/proc/files_test.c) and expects
 * exit code 0. It needs no screen: it exercises the parts that never
 * draw - paths, listing and sorting, copying, moving and deleting trees,
 * the refusals, the worker that does them for the window (jobs.c), and
 * which drives may be ejected - on real filesystems:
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
#include "transfer/client.h"
#include "golden.h"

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
/* The test's own transferk (TR4): jobs go there, with its Trash. */
static int64_t tk_pid;
static char tk_name[48];               /* files-selftest-PID              */
static char tk_trash[FILE_PATH_MAX];   /* root/trash                      */

static void stop_transferk(void)
{
    file_jobs_use_service(NULL);
    if (tk_pid <= 0)
        return;
    (void)kill(tk_pid);
    int code;
    (void)wait_child(tk_pid, &code);
    tk_pid = 0;
}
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

    /* Kondensar's menu items: archives by name, any case. */
    static const char *const archives[] = { "a.zip", "B.ZIP", "c.tar", "d.tar.gz", "e.TGZ",
                                            "f.gz" };
    static const char *const not_archives[] = { "zip", ".zip", "a.zipx", "a.tar.bz2", "a.7z",
                                                "a.txt", "gz", "a.tar.xz" };
    for (size_t i = 0; i < sizeof archives / sizeof archives[0]; i++)
        CHECK(name_is_archive(archives[i]), "%s is an archive", archives[i]);
    for (size_t i = 0; i < sizeof not_archives / sizeof not_archives[0]; i++)
        CHECK(!name_is_archive(not_archives[i]), "%s is not an archive", not_archives[i]);
    const char *one[1] = { "photos.zip" }, *two[2] = { "photos.zip", "notes.txt" };
    const bool file[2] = { false, false }, folder[1] = { true };
    /* One archive: Extract here, Extract to... and Compress... */
    CHECK(archive_actions(one, file, 1, false) == (ARCHIVE_EXTRACT | ARCHIVE_COMPRESS),
          "one archive: extract and compress");
    /* A folder called "x.zip" is no archive; two items: compress only. */
    CHECK(archive_actions(one, folder, 1, false) == ARCHIVE_COMPRESS, "a folder named .zip");
    CHECK(archive_actions(two, file, 2, false) == ARCHIVE_COMPRESS, "two items: compress");
    const char *text[1] = { "notes.txt" };
    CHECK(archive_actions(text, file, 1, false) == ARCHIVE_COMPRESS, "a text file: compress");
    const char *dir[1] = { "Trip" };
    CHECK(archive_actions(dir, folder, 1, false) == ARCHIVE_COMPRESS, "a folder: compress");
    /* An app package: Install (and Compress); not "NAME.KAPP" or a folder. */
    const char *kapp[1] = { "hello-window.kapp" }, *upper[1] = { "HELLO.KAPP" };
    CHECK(archive_actions(kapp, file, 1, false) == (ARCHIVE_INSTALL | ARCHIVE_COMPRESS),
          "an app package: install");
    CHECK(archive_actions(kapp, folder, 1, false) == ARCHIVE_COMPRESS, "a folder named .kapp");
    CHECK(archive_actions(upper, file, 1, false) == ARCHIVE_COMPRESS, "NAME.KAPP: no install");
    CHECK(!name_is_app_package(".kapp") && name_is_app_package("a.kapp"), "a.kapp, not .kapp");
    /* In the Trash, or nothing selected: none of them. */
    CHECK(archive_actions(one, file, 1, true) == 0, "nothing in the Trash");
    CHECK(archive_actions(one, file, 0, false) == 0, "nothing for no selection");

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
    char program_for_kind[FILE_PATH_MAX];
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
    CHECK(kind_for("/tmp", "a.JPG", FILE_TYPE_FILE) == KIND_IMAGE &&
          kind_for("/tmp", "b.jpeg", FILE_TYPE_FILE) == KIND_IMAGE &&
          kind_for("/tmp", "c.png", FILE_TYPE_FILE) == KIND_IMAGE &&
          kind_for("/tmp", "d.gif", FILE_TYPE_FILE) == KIND_IMAGE &&
          kind_for("/tmp", "e.jpe", FILE_TYPE_FILE) == KIND_FILE, "kinds of pictures");
    type_text_for(KIND_IMAGE, "photo.JPG", text, sizeof text);
    CHECK(strcmp(text, "JPEG image") == 0, "type text of photo.JPG: %s", text);
    CHECK(kind_for("/tmp", "x", FILE_TYPE_DIR) == KIND_FOLDER, "kind of a folder");
    type_text_for(KIND_FILE, "archive.zip", text, sizeof text);
    CHECK(strcmp(text, "ZIP file") == 0, "type text of archive.zip: %s", text);
    type_text_for(KIND_TEXT, "notes.txt", text, sizeof text);
    CHECK(strcmp(text, "Text document") == 0, "type text of notes.txt: %s", text);
    /* Songs open in Music. */
    CHECK(kind_for("/tmp", "song.Mp3", FILE_TYPE_FILE) == KIND_AUDIO, "kind of song.Mp3");
    CHECK(kind_for("/tmp", "a.flac", FILE_TYPE_FILE) == KIND_AUDIO, "kind of a.flac");
    CHECK(kind_for("/tmp", "a.m4a", FILE_TYPE_FILE) == KIND_FILE, "kind of a.m4a");
    type_text_for(KIND_AUDIO, "a.flac", text, sizeof text);
    CHECK(strcmp(text, "FLAC audio") == 0, "type text of a.flac: %s", text);
    /* Films in the Video Player. */
    CHECK(kind_for("/tmp", "Film.MKV", FILE_TYPE_FILE) == KIND_VIDEO, "kind of Film.MKV");
    CHECK(kind_for("/tmp", "e01.mp4", FILE_TYPE_FILE) == KIND_VIDEO, "kind of e01.mp4");
    type_text_for(KIND_VIDEO, "a.webm", text, sizeof text);
    CHECK(strcmp(text, "WEBM video") == 0, "type text of a.webm: %s", text);
    open_program_for("/tmp/Film.mkv", KIND_VIDEO, program_for_kind);
    CHECK(strcmp(program_for_kind, "video") == 0, "a film opens in: %s", program_for_kind);
    /* ".ts" by its bytes (K346): an MPEG transport stream (188-byte
     * packets, or the Blu-ray kind's 192) is a film; a TypeScript source
     * is text, even one with 'G' where the sync bytes would be. */
    static uint8_t ts[3 * 192];
    memset(ts, 0xFF, sizeof ts);
    for (int k = 0; k < 3; k++) {
        ts[k * 188] = 0x47;
        ts[k * 188 + 1] = 0x40;
        ts[k * 188 + 2] = 0x00;             /* the PAT's PID 0 */
    }
    CHECK(mpeg_ts_bytes(ts, 3 * 188), "188-byte packets are a transport stream");
    CHECK(!mpeg_ts_bytes(ts, 2 * 188), "two packets are too few to tell");
    static char script[3 * 192];
    memset(script, ' ', sizeof script);
    memcpy(script, "Greeting = 'hi';\n", 17);
    script[188] = script[376] = 'G';
    CHECK(!mpeg_ts_bytes((const uint8_t *)script, sizeof script), "text with 'G' at the stride");
    static uint8_t m2ts[3 * 192];
    memset(m2ts, 0x11, sizeof m2ts);
    for (int k = 0; k < 3; k++) {
        m2ts[k * 192] = 0x00;               /* the 4-byte arrival time */
        m2ts[k * 192 + 4] = 0x47;
    }
    CHECK(mpeg_ts_bytes(m2ts, sizeof m2ts), "192-byte packets (Blu-ray) too");
    m2ts[192 + 4] = 0x48;
    CHECK(!mpeg_ts_bytes(m2ts, sizeof m2ts), "a broken stride is not one");
    CHECK(write_file(at("clip.TS"), ts, 3 * 188) == 0 &&
          write_file(at("app.ts"), script, sizeof script) == 0 &&
          write_file(at("empty.ts"), "", 0) == 0, "wrote the .ts files");
    CHECK(kind_for(root, "clip.TS", FILE_TYPE_FILE) == KIND_VIDEO, "a transport stream .ts");
    CHECK(kind_for(root, "app.ts", FILE_TYPE_FILE) == KIND_TEXT, "a TypeScript .ts");
    CHECK(kind_for(root, "empty.ts", FILE_TYPE_FILE) == KIND_TEXT, "an empty .ts");
    CHECK(kind_for(root, "missing.ts", FILE_TYPE_FILE) == KIND_TEXT, "a .ts not there");
    CHECK(kind_for(root, "film.m2ts", FILE_TYPE_FILE) == KIND_VIDEO, ".m2ts by its name");
    CHECK(file_delete(at("clip.TS")) == 0 && file_delete(at("app.ts")) == 0 &&
          file_delete(at("empty.ts")) == 0, "removed the .ts files");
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

    /* Watching a folder's time (K315): read at 11 with FAT's time 10, a
     * change at 11.5 still says 10 - unsure until the seconds are over. */
    CHECK(!folder_time_unsure(10, 11, 11), "unsure, but still the same second");
    CHECK(folder_time_unsure(10, 11, 12) && folder_time_unsure(11, 11, 12) &&
          folder_time_unsure(9, 11, 13), "unsure within FAT's two seconds");
    CHECK(!folder_time_unsure(8, 11, 13), "older than the two seconds: sure");
    CHECK(!folder_time_unsure(0, 11, 13), "no time (a FAT root): nothing to go by");
    CHECK(!folder_time_unsure(20, 11, 13), "a time ahead of the clock isn't read again and again");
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

static bool keep_sevens(const struct listing *l, const struct item *it, const void *context)
{
    (void)context;
    return strchr(item_name(l, it), '7') != NULL;
}

/* How many entries of 0..n-1 have a '7' in "f<i>.txt". */
static size_t count_sevens(int n)
{
    size_t k = 0;
    for (int i = 0; i < n; i++) {
        char name[32];
        snprintf(name, sizeof name, "%d", i);
        if (strchr(name, '7') != NULL)
            k++;
    }
    return k;
}

/*
 * A big folder, the way the window treats it: read (on a thread too, as
 * main.c does), sorted, filtered as the search field does, sorted again.
 * Prints how long each took: the numbers say what typing in the search
 * field or clicking a column costs now (in memory) against what it cost
 * before (reading the folder again each time).
 */
static void test_big_folder(const char *folder, int many)
{
    uint64_t t0 = uptime_ms();
    struct listing full;
    int err = listing_load(&full, folder);
    uint64_t t_read = uptime_ms() - t0;
    CHECK(err == 0 && full.count == (size_t)many, "list %d: %d %u", many, err,
          (unsigned)full.count);
    if (err < 0)
        return;
    t0 = uptime_ms();
    listing_sort(&full, SORT_NAME, false);
    uint64_t t_sort = uptime_ms() - t0;
    bool ordered = true;
    for (size_t i = 0; i < full.count; i++) {
        char expected[32];
        snprintf(expected, sizeof expected, "f%u.txt", (unsigned)i);
        if (strcmp(item_name(&full, &full.items[i]), expected) != 0)
            ordered = false;
    }
    CHECK(ordered, "natural order of %d files", many);

    /* The search: a view of the items with a '7', borrowing the names. */
    full.items[7].selected = true;
    t0 = uptime_ms();
    struct listing view;
    err = listing_filter(&view, &full, keep_sevens, NULL);
    uint64_t t_filter = uptime_ms() - t0;
    size_t sevens = count_sevens(many);
    CHECK(err == 0 && view.count == sevens && view.borrowed_names && view.names == full.names,
          "filter: %d %u of %u", err, (unsigned)view.count, (unsigned)sevens);
    bool origins = err == 0 && view.count > 0 && view.items[0].selected &&
                   strcmp(item_name(&view, &view.items[0]), "f7.txt") == 0;
    for (size_t i = 0; err == 0 && i < view.count; i++)
        if (view.items[i].origin >= full.count ||
            strcmp(item_name(&view, &view.items[i]),
                   item_name(&full, &full.items[view.items[i].origin])) != 0)
            origins = false;
    CHECK(origins, "the view's items point back to the full listing, selected as there");
    CHECK(view.files == sevens && view.folders == 0, "the view's counts: %u files",
          (unsigned)view.files);
    char path[FILE_PATH_MAX] = "";
    CHECK(view.count > 0 && item_path(&view, &view.items[0], path) == 0 &&
          strcmp(path_name(path), "f7.txt") == 0, "a view's item path: %s", path);
    listing_free(&view);            /* frees its items only: full's names stay */
    CHECK(full.names != NULL && strcmp(item_name(&full, &full.items[0]), "f0.txt") == 0,
          "freeing a view leaves the full listing intact");
    struct listing all;
    CHECK(listing_filter(&all, &full, NULL, NULL) == 0 && all.count == full.count,
          "no filter: every item");
    listing_free(&all);

    /* A column clicked: sorted again in memory. */
    t0 = uptime_ms();
    listing_sort(&full, SORT_NAME, true);
    uint64_t t_resort = uptime_ms() - t0;
    snprintf(path, sizeof path, "f%d.txt", many - 1);
    CHECK(strcmp(item_name(&full, &full.items[0]), path) == 0, "reversed: %s first",
          item_name(&full, &full.items[0]));
    listing_free(&full);

    /* As the window reads a folder (the work of its kui task, run here). */
    t0 = uptime_ms();
    static struct folder_read read;
    memset(&read, 0, sizeof read);
    strlcpy(read.path, folder, sizeof read.path);
    err = (int)folder_read_work(&read, NULL);
    CHECK(err == 0 && read.listing.count == (size_t)many, "the task's listing: %s %u",
          error_name(err), (unsigned)read.listing.count);
    CHECK(read.progress + 1 >= (uint32_t)many, "progress: %u", read.progress);
    CHECK(strcmp(read.shown, folder) == 0, "shown: %s", read.shown);
    listing_free(&read.listing);
    uint64_t t_thread = uptime_ms() - t0;
    /* Cancelled (Esc, or overtaken by a newer read): it stops, nothing kept. */
    memset(&read, 0, sizeof read);
    strlcpy(read.path, folder, sizeof read.path);
    folder_read_cancel(&read);
    err = (int)folder_read_work(&read, NULL);
    CHECK(err == -ECANCELED && read.listing.count == 0 && read.listing.items == NULL,
          "a cancelled read: %s, %u kept", error_name(err), (unsigned)read.listing.count);
    listing_free(&read.listing);
    /* A folder that isn't there: the error comes back; a reload climbs. */
    memset(&read, 0, sizeof read);
    snprintf(read.path, sizeof read.path, "%s/no-such-folder", folder);
    err = (int)folder_read_work(&read, NULL);
    CHECK(err == -ENOENT && read.listing.count == 0, "a missing folder: %s",
          error_name(err));
    listing_free(&read.listing);
    memset(&read, 0, sizeof read);
    snprintf(read.path, sizeof read.path, "%s/no-such-folder/deeper", folder);
    read.climb = true;
    err = (int)folder_read_work(&read, NULL);
    CHECK(err == 0 && read.first_error == -ENOENT && strcmp(read.shown, folder) == 0,
          "a reload of a folder that is gone climbs: %s, %s, %s", error_name(err),
          error_name(read.first_error), read.shown);
    listing_free(&read.listing);
    printf("files selftest: %d entries: read %lu ms, sorted %lu ms, filtered %lu ms, "
           "sorted again %lu ms, read on a thread %lu ms\n", many, (unsigned long)t_read,
           (unsigned long)t_sort, (unsigned long)t_filter, (unsigned long)t_resort,
           (unsigned long)t_thread);
}

/* A folder with many entries: listing, sorting and deleting stay correct.
 * (2000: chosen when reading or filling a folder in /tmp cost O(n^2) in
 * the kernel. 5000 measured then, under QEMU without KVM: read 400-510
 * ms, sorted 17-20 ms, filtered 1 ms, sorted again 13-19 ms. Since K143
 * ramfs reads a folder in O(n) and finds a name by a hash: 2000 read in
 * 30 ms.) */
static void test_many(void)
{
    enum { MANY = 2000 };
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
    test_big_folder(at("many"), MANY);
    struct op_report r;
    report_init(&r);
    err = delete_tree(at("many"), &r, NULL);
    CHECK(err == 0 && r.files == MANY && r.folders == 1, "delete many: %d %u", err, r.files);
}

/* ------------------------------------------------- drives, by name -- */

static struct fs_info fake_fs(const char *type, const char *label, const char *device,
                              uint64_t total, uint64_t free)
{
    struct fs_info fs;
    memset(&fs, 0, sizeof fs);
    strlcpy(fs.type, type, sizeof fs.type);
    strlcpy(fs.label, label, sizeof fs.label);
    strlcpy(fs.device, device, sizeof fs.device);
    fs.total_bytes = total;
    fs.free_bytes = free;
    fs.block_size = 4096;
    return fs;
}

/* The sidebar's friendly names, from made-up answers of fs_info: one
 * per kind of drive, a label in front, bind folders shown once. */
static void test_volumes(void)
{
    struct volume list[MAX_VOLUMES];
    int n = 0;
    struct fs_info ram = fake_fs("ramfs", "", "", 64u << 20, 32u << 20);
    struct fs_info ram2 = fake_fs("ramfs", "", "", 64u << 20, 31u << 20);
    struct fs_info sata = fake_fs("fat32", "NO NAME    ", "sata0p1", 1ull << 30, 1ull << 29);
    struct fs_info sata2 = fake_fs("fat32", "", "sata1", 1ull << 30, 1ull << 28);
    struct fs_info usb = fake_fs("fat32", "DATA", "usb0", 8ull << 30, 1ull << 30);
    struct fs_info nvme = fake_fs("fat32", "", "nvme0p1", 32ull << 30, 16ull << 30);
    struct fs_info boot = fake_fs("bootfs", "", "", 4u << 20, 0);
    boot.read_only = 1;
    /* /dev (devfs: no disk, no size) sorts before /disk0 (audit 18 F5):
     * no drive, and the real disk keeps the plain name. */
    struct fs_info devfs = fake_fs("devfs", "", "", 0, 0);
    struct fs_info other = fake_fs("procfs", "", "", 0, 0);
    CHECK(volume_is_pseudo(&devfs) && volume_is_pseudo(&other) && !volume_is_pseudo(&ram) &&
          !volume_is_pseudo(&boot) && !volume_is_pseudo(&sata),
          "devfs and other diskless file systems aren't drives; memory, boot files, disks are");
    n = volumes_add(list, n, MAX_VOLUMES, "/", &ram);
    n = volumes_add(list, n, MAX_VOLUMES, "/dev", &devfs);
    n = volumes_add(list, n, MAX_VOLUMES, "/proc", &other);
    n = volumes_add(list, n, MAX_VOLUMES, "/tmp", &ram2);       /* the same RAM           */
    n = volumes_add(list, n, MAX_VOLUMES, "/home", &sata);      /* a bind folder...       */
    n = volumes_add(list, n, MAX_VOLUMES, "/disk0", &sata);     /* ...of this disk        */
    n = volumes_add(list, n, MAX_VOLUMES, "/config", &sata);
    n = volumes_add(list, n, MAX_VOLUMES, "/usb0", &usb);
    n = volumes_add(list, n, MAX_VOLUMES, "/nvme0", &nvme);
    n = volumes_add(list, n, MAX_VOLUMES, "/disk1", &sata2);
    n = volumes_add(list, n, MAX_VOLUMES, "/bin", &boot);
    volumes_finish(list, n);
    CHECK(n == 6, "volumes found once each: %d", n);
    static const struct {
        const char      *path, *name;
        enum volume_kind kind;
    } want[] = {
        { "/",      "System (memory)",    VOLUME_MEMORY },
        { "/disk0", "Local disk",         VOLUME_DISK },
        { "/disk1", "Local disk (disk1)", VOLUME_DISK },
        { "/nvme0", "NVMe drive",         VOLUME_NVME },
        { "/usb0",  "DATA (USB drive)",   VOLUME_USB },
        { "/bin",   "Programs",           VOLUME_SYSTEM },
    };
    for (int i = 0; i < n && i < 6; i++)
        CHECK(strcmp(list[i].path, want[i].path) == 0 &&
              strcmp(list[i].name, want[i].name) == 0 && list[i].kind == want[i].kind,
              "volume %d: %s \"%s\" (want %s \"%s\")", i, list[i].path, list[i].name,
              want[i].path, want[i].name);
    CHECK(strcmp(volume_kind_text(VOLUME_USB), "USB drive") == 0, "kind text");

    CHECK(usage_permille(1000, 250) == 750, "usage 75%%: %u", usage_permille(1000, 250));
    CHECK(usage_permille(0, 0) == 0 && usage_permille(10, 20) == 0, "usage edge cases");
    CHECK(usage_permille(UINT64_MAX, 0) == 1000, "usage of a huge full disk");
    char text[64];
    volume_usage_text(&usb, text, sizeof text);
    CHECK(strstr(text, " free of ") != NULL, "usage text: %s", text);
    volume_usage_text(&boot, text, sizeof text);
    CHECK(strstr(text, "read-only") != NULL, "read-only usage text: %s", text);

    /* The real ones: at least the root's, named. */
    n = volumes_scan(list, MAX_VOLUMES);
    CHECK(n >= 1 && list[0].name[0] != '\0', "scan: %d volumes", n);
    CHECK(volume_holding(list, n, "/tmp") >= 0, "a volume holds /tmp");
    bool dev_listed = false;
    for (int i = 0; i < n; i++)
        dev_listed |= strcmp(list[i].path, "/dev") == 0;
    CHECK(!dev_listed, "the real scan doesn't list /dev as a drive");
}

/* ------------------------------------- drives: eject, unmount, mount -- */

static struct volume_device fake_device(const char *name, const char *model, const char *path,
                                        uint32_t flags)
{
    struct volume_device d;
    memset(&d, 0, sizeof d);
    strlcpy(d.name, name, sizeof d.name);
    strlcpy(d.model, model, sizeof d.model);
    strlcpy(d.kind, "FAT32", sizeof d.kind);
    strlcpy(d.path, path, sizeof d.path);
    d.flags = flags;
    d.bytes = 8ull << 30;
    return d;
}

/* Where the offline drive `device` is in `list` (0 if it isn't: the
 * check then fails on the name). */
static int offline_index(const struct volume *list, int n, const char *device)
{
    for (int i = 0; i < n; i++)
        if (list[i].offline && strcmp(list[i].device, device) == 0)
            return i;
    return 0;
}

/* What the menus offer (Eject, Unmount or nothing) for each kind of
 * volume and person, and the drives volume_list() adds that are not
 * mounted: named from the model, each once, none twice. */
static void test_drives(void)
{
    struct volume list[MAX_VOLUMES];
    int n = 0;
    struct fs_info ram = fake_fs("ramfs", "", "", 64u << 20, 32u << 20);
    struct fs_info sata = fake_fs("fat32", "", "sata0p1", 1ull << 30, 1ull << 29);
    struct fs_info usb = fake_fs("fat32", "DATA", "usb0p1", 8ull << 30, 1ull << 30);
    struct fs_info boot = fake_fs("bootfs", "", "", 4u << 20, 0);
    struct fs_info ramdisk = fake_fs("fat32", "", "ram0", 4u << 20, 1u << 20);
    n = volumes_add(list, n, MAX_VOLUMES, "/", &ram);
    n = volumes_add(list, n, MAX_VOLUMES, "/home", &sata);      /* only a bind folder... */
    n = volumes_add(list, n, MAX_VOLUMES, "/usb0", &usb);
    n = volumes_add(list, n, MAX_VOLUMES, "/bin", &boot);
    n = volumes_add(list, n, MAX_VOLUMES, "/disk3", &ramdisk);
    volumes_finish(list, n);
    CHECK(n == 5, "drives: %d volumes", n);
    for (int i = 0; i < n; i++) {
        const struct volume *v = &list[i];
        enum drive_action as_user = drive_action_for(v, false);
        enum drive_action as_root = drive_action_for(v, true);
        if (strcmp(v->path, "/usb0") == 0)
            CHECK(as_user == DRIVE_EJECT && as_root == DRIVE_EJECT, "a USB drive is ejected: "
                  "%d %d", as_user, as_root);
        else
            CHECK(as_user == DRIVE_KEEP && as_root == DRIVE_KEEP, "%s stays: %d %d", v->path,
                  as_user, as_root);
    }
    /* The system disk at its own mount point: root may unmount it, nobody
     * else; a USB drive seen only through a deeper folder can't be. */
    n = volumes_add(list, n, MAX_VOLUMES, "/disk0", &sata);
    volumes_finish(list, n);
    int disk = -1;
    for (int i = 0; i < n; i++)
        if (strcmp(list[i].path, "/disk0") == 0)
            disk = i;
    CHECK(disk >= 0 && drive_action_for(&list[disk], true) == DRIVE_UNMOUNT &&
          drive_action_for(&list[disk], false) == DRIVE_KEEP, "the system disk: root unmounts");
    struct volume deep = list[0];
    strlcpy(deep.path, "/usb0/photos", sizeof deep.path);
    deep.fs = usb;
    deep.kind = VOLUME_USB;
    CHECK(drive_action_for(&deep, true) == DRIVE_KEEP, "not a mount point: kept");

    /* The drive a partition is on - what "eject the whole drive" groups
     * by (the Legion lost 8 KiB when one partition of three stayed
     * mounted, December 2026). */
    static const char *const drives[][2] = {
        { "usb1p2", "usb1" }, { "usb1", "usb1" }, { "usb12p10", "usb12" },
        { "nvme0p3", "nvme0" }, { "sata0p1", "sata0" }, { "ram0", "ram0" },
        { "usbp1", "usbp1" }, { "", "" },
    };
    for (size_t k = 0; k < sizeof drives / sizeof drives[0]; k++) {
        char d[16];
        volume_drive_of(drives[k][0], d, sizeof d);
        CHECK(strcmp(d, drives[k][1]) == 0, "the drive of '%s': '%s', not '%s'", drives[k][0],
              d, drives[k][1]);
    }

    /* What volume_list says: usb0p1 mounted (already listed), usb1p1
     * ejected, sata1 never mounted, a second stick of the same model. */
    struct volume_device devices[] = {
        fake_device("usb0p1", "SanDisk Cruzer  ", "/usb0", VOLUME_MOUNTED | VOLUME_REMOVABLE),
        fake_device("usb1p1", "  SanDisk Cruzer", "", VOLUME_REMOVABLE | VOLUME_EJECTED),
        fake_device("sata1", "", "", 0),
        fake_device("usb2p1", "SanDisk Cruzer", "", VOLUME_REMOVABLE),
        fake_device("nvme0n1p2", "Samsung SSD", "", 0),
        fake_device("usb1p1", "SanDisk Cruzer", "", VOLUME_REMOVABLE),   /* twice: once */
    };
    int before = n;
    n = volumes_add_offline(list, n, MAX_VOLUMES, devices, 6);
    CHECK(n == before + 4, "offline drives added: %d (was %d)", n, before);
    static const struct {
        const char      *device, *name;
        enum volume_kind kind;
        bool             ejected;
    } want[] = {
        { "usb1p1",    "SanDisk Cruzer (USB drive)",          VOLUME_USB,  true },
        { "sata1",     "sata1 (Local disk)",                  VOLUME_DISK, false },
        { "usb2p1",    "SanDisk Cruzer (USB drive) (usb2p1)", VOLUME_USB,  false },
        { "nvme0n1p2", "Samsung SSD (NVMe drive)",            VOLUME_NVME, false },
    };
    for (int k = 0; k < 4 && before + k < n; k++) {
        const struct volume *v = &list[before + k];
        CHECK(v->offline && strcmp(v->device, want[k].device) == 0 &&
              strcmp(v->name, want[k].name) == 0 && v->kind == want[k].kind &&
              v->ejected == want[k].ejected && v->path[0] == '\0' &&
              strcmp(v->fs_kind, "FAT32") == 0 && v->bytes == (8ull << 30),
              "offline %d: %s \"%s\" (want %s \"%s\")", k, v->device, v->name,
              want[k].device, want[k].name);
        CHECK(drive_action_for(v, true) == DRIVE_KEEP, "offline: nothing to eject");
    }
    /* Ejected while we watched: the label's name stays ("STICK (USB
     * drive)"); a drive without a label keeps the model's. */
    struct volume earlier[2];
    struct fs_info stick = fake_fs("fat32", "STICK      ", "usb1p1", 8ull << 30, 1ull << 30);
    struct fs_info plain = fake_fs("fat32", "", "sata1", 1ull << 30, 1ull << 29);
    int b = volumes_add(earlier, 0, 2, "/disk4", &stick);
    b = volumes_add(earlier, b, 2, "/disk5", &plain);
    volumes_finish(earlier, b);
    volumes_keep_names(list, n, earlier, b);
    CHECK(strcmp(list[offline_index(list, n, "usb1p1")].name, "STICK (USB drive)") == 0,
          "kept the label's name: %s", list[offline_index(list, n, "usb1p1")].name);
    CHECK(strcmp(list[offline_index(list, n, "sata1")].name, "sata1 (Local disk)") == 0,
          "no label, the model's name: %s", list[offline_index(list, n, "sata1")].name);
    struct volume again[MAX_VOLUMES];
    memcpy(again, list, sizeof again);
    strlcpy(again[offline_index(again, n, "usb1p1")].name, "SanDisk Cruzer (USB drive)",
            sizeof again[0].name);
    volumes_keep_names(again, n, list, n);      /* the next scan: still kept */
    CHECK(strcmp(again[offline_index(again, n, "usb1p1")].name, "STICK (USB drive)") == 0,
          "kept on the next scan too");
    CHECK(volume_holding(list, n, "/tmp") < 0 || !list[volume_holding(list, n, "/tmp")].offline,
          "an offline drive holds no folder");
    /* A full list stays full. */
    CHECK(volumes_add_offline(list, MAX_VOLUMES, MAX_VOLUMES, devices, 6) == MAX_VOLUMES,
          "no room: nothing added");

    char text[DIALOG_TEXT_MAX];
    eject_problem_text(-EBUSY, "DATA (USB drive)", false, text, sizeof text);
    CHECK(strcmp(text, "DATA (USB drive) is in use. Close the files and programs using it, "
                 "then try again.") == 0, "busy: %s", text);
    eject_problem_text(-EPERM, "Local disk", true, text, sizeof text);
    CHECK(strcmp(text, "Only root can unmount this drive.") == 0, "not root: %s", text);
    eject_problem_text(-EIO, "DATA (USB drive)", false, text, sizeof text);
    CHECK(strstr(text, "couldn't be ejected") != NULL && strstr(text, error_name(-EIO)) != NULL,
          "other error: %s", text);
    mount_problem_text(-EPERM, "sata1 (Local disk)", text, sizeof text);
    CHECK(strcmp(text, "Only root can mount this drive.") == 0, "mount, not root: %s", text);
    mount_problem_text(-ENODEV, "X", text, sizeof text);
    CHECK(strstr(text, "plugged in") != NULL, "mount, gone: %s", text);

    /* The real list: whatever it says, each device shows up once. */
    n = volumes_scan(list, MAX_VOLUMES);
    bool once = true;
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++) {
            const char *a = list[i].offline ? list[i].device : list[i].fs.device;
            const char *b = list[j].offline ? list[j].device : list[j].fs.device;
            if (a[0] != '\0' && strcmp(a, b) == 0)
                once = false;
        }
    CHECK(once, "scan: each drive listed once");
}

/* -------------------------------------- search, Recent and Starred -- */

static bool not_b(const struct listing *l, const struct item *it, const void *context)
{
    (void)context;
    return strcmp(item_name(l, it), "b.txt") != 0;
}

static void test_virtual(void)
{
    CHECK(name_contains("Report.TXT", "port.t") && name_contains("x", ""), "contains");
    CHECK(!name_contains("abc", "abcd") && !name_contains("abc", "x"), "doesn't contain");

    char a[FILE_PATH_MAX], b[FILE_PATH_MAX], gone[FILE_PATH_MAX];
    strlcpy(a, at("vt/a.txt"), sizeof a);
    strlcpy(b, at("vt/b.txt"), sizeof b);
    strlcpy(gone, at("vt/gone.txt"), sizeof gone);
    CHECK(dir_create(at("vt")) == 0 && write_file(a, "a", 1) == 0 && write_file(b, "bb", 2) == 0,
          "create the files of the Recent test");
    const char *paths[] = { b, "relative", "/", gone, a };
    struct listing l;
    int err = listing_load_paths(&l, "recent:", paths, 5);
    CHECK(err == 0 && l.count == 2 && l.virtual_view, "virtual listing: %d %u", err,
          (unsigned)l.count);
    if (err == 0 && l.count == 2) {
        char full[FILE_PATH_MAX] = "";
        CHECK(strcmp(item_name(&l, &l.items[0]), "b.txt") == 0 &&
              item_path(&l, &l.items[0], full) == 0 && strcmp(full, b) == 0,
              "first item: %s", full);
        CHECK(l.items[0].size == 2, "its size: %lu", (unsigned long)l.items[0].size);
        listing_keep(&l, not_b, NULL);
        CHECK(l.count == 1 && item_path(&l, &l.items[0], full) == 0 && strcmp(full, a) == 0,
              "filtered: %u %s", (unsigned)l.count, full);
    }
    if (err == 0)
        listing_free(&l);
    struct op_report r;
    report_init(&r);
    delete_tree(at("vt"), &r, NULL);
}

/* -------------------------------------------------------- the Trash -- */

static void test_trash(void)
{
    char trash[FILE_PATH_MAX], files[FILE_PATH_MAX], name[FILE_NAME_MAX] = "";
    char origin[FILE_PATH_MAX] = "", restored[FILE_PATH_MAX] = "";
    strlcpy(trash, at(".Trash"), sizeof trash);
    CHECK(trash_files_folder(trash, files) == 0, "the Trash's files folder");
    CHECK(trash_count(trash) == 0 && !trash_has_items(trash), "no Trash yet: nothing in it");
    struct op_report r;
    report_init(&r);

    /* A file: in, noted, back. */
    CHECK(dir_create(at("tr")) == 0 && write_file(at("tr/note.txt"), "hello", 5) == 0,
          "create the Trash test file");
    char note[FILE_PATH_MAX];
    strlcpy(note, at("tr/note.txt"), sizeof note);
    int err = trash_put(trash, note, name, sizeof name, &r, NULL);
    CHECK(err == 0 && strcmp(name, "note.txt") == 0 && !exists(note),
          "to the Trash: %d %s '%s'", err, name, r.lines[0]);
    CHECK(trash_count(trash) == 1 && trash_has_items(trash), "one item in the Trash");
    CHECK(trash_origin(trash, "note.txt", origin) == 0 && strcmp(origin, note) == 0,
          "origin: %s", origin);

    /* The same name again: both kept, under different names. */
    CHECK(write_file(note, "again", 5) == 0, "create the second file");
    err = trash_put(trash, note, name, sizeof name, &r, NULL);
    CHECK(err == 0 && strcmp(name, "note.txt") != 0 && trash_count(trash) == 2,
          "the same name twice: %d %s", err, name);
    char second[FILE_NAME_MAX];
    strlcpy(second, name, sizeof second);

    /* Restore while the name is taken: a free name next to it. */
    CHECK(write_file(note, "new", 3) == 0, "create the third file");
    err = trash_restore(trash, "note.txt", restored, &r, NULL);
    CHECK(err == 0 && strcmp(restored, note) != 0 && exists(restored) &&
          path_is_within(restored, at("tr")), "restore beside: %d %s", err, restored);
    char moved_back[FILE_PATH_MAX];
    strlcpy(moved_back, restored, sizeof moved_back);
    CHECK(same_contents(moved_back, note) == false, "the restored file is the first one");
    CHECK(trash_count(trash) == 1, "restored: one left");

    /* A folder whose parent is gone meanwhile: the parent comes back. */
    CHECK(dir_create(at("tr/sub")) == 0 && dir_create(at("tr/sub/inner")) == 0 &&
          write_file(at("tr/sub/inner/x.bin"), "xyz", 3) == 0, "create the folder test");
    char inner[FILE_PATH_MAX];
    strlcpy(inner, at("tr/sub/inner"), sizeof inner);
    err = trash_put(trash, inner, name, sizeof name, &r, NULL);
    CHECK(err == 0 && !exists(inner), "folder to the Trash: %d", err);
    report_init(&r);
    delete_tree(at("tr/sub"), &r, NULL);
    err = trash_restore(trash, name, restored, &r, NULL);
    CHECK(err == 0 && strcmp(restored, inner) == 0 && exists(at("tr/sub/inner/x.bin")),
          "restore into a folder made again: %d %s '%s'", err, restored, r.lines[0]);

    /* The Trash itself can't go to the Trash. */
    report_init(&r);
    CHECK(trash_put(trash, trash, NULL, 0, &r, NULL) < 0 && exists(trash),
          "the Trash refuses itself");

    /* Erase one, then empty the rest. */
    report_init(&r);
    err = trash_erase(trash, second, &r, NULL);
    CHECK(err == 0 && trash_count(trash) == 0, "erase: %d, %lu left", err,
          (unsigned long)trash_count(trash));
    CHECK(trash_origin(trash, second, origin) < 0, "an erased item's note is gone");
    char sub[FILE_PATH_MAX];
    strlcpy(sub, at("tr/sub"), sizeof sub);
    CHECK(trash_put(trash, moved_back, NULL, 0, &r, NULL) == 0 &&
          trash_put(trash, sub, NULL, 0, &r, NULL) == 0 && trash_count(trash) == 2,
          "two more in the Trash");
    report_init(&r);
    err = trash_empty(trash, &r, NULL);
    CHECK(err == 0 && trash_count(trash) == 0, "empty: %d '%s'", err, r.lines[0]);
    struct listing l;
    char infos[FILE_PATH_MAX];
    snprintf(infos, sizeof infos, "%s/info", trash);
    if (listing_load(&l, infos) == 0) {
        CHECK(l.count == 0, "no notes left after emptying: %u", (unsigned)l.count);
        listing_free(&l);
    } else {
        CHECK(false, "the Trash's info folder can be listed");
    }
    report_init(&r);
    delete_tree(at("tr"), &r, NULL);
    delete_tree(trash, &r, NULL);
}

/* ----------------------------------------------- drops on the Trash -- */

/*
 * A drop on the sidebar's Trash place (trash_drop_decide, as Files asks
 * it): always a move to the Trash - the function takes no keys, so Ctrl
 * and Shift can't change it - done with trash_put as Delete does. Refused
 * in Delete's words: volumes, the Trash itself, a folder holding it, what
 * is in it already, a read-only volume, a source that is gone, a source
 * that allows no move; one refused item refuses the whole drop.
 */
static void test_trash_drops(void)
{
    const uint32_t both = DROP_COPY | DROP_MOVE;
    char trash[FILE_PATH_MAX], files[FILE_PATH_MAX], why[REPORT_LINE_MAX];
    char a[FILE_PATH_MAX], b[FILE_PATH_MAX], gone[FILE_PATH_MAX], top[FILE_PATH_MAX];
    strlcpy(trash, at(".Trash-drop"), sizeof trash);
    strlcpy(a, at("td/a.txt"), sizeof a);
    strlcpy(b, at("td/b"), sizeof b);
    strlcpy(gone, at("td/gone.txt"), sizeof gone);
    strlcpy(top, root, sizeof top);
    CHECK(dir_create(at("td")) == 0 && write_file(a, "a", 1) == 0 && dir_create(b) == 0,
          "made the Trash drop's files");
    const char *two[] = { a, b };

    /* Taken: a move, whatever the source allows besides. */
    CHECK(trash_drop_decide(two, 2, trash, both, why, sizeof why) == DROP_MOVE, "%s", why);
    CHECK(trash_drop_decide(two, 2, trash, DROP_MOVE, NULL, 0) == DROP_MOVE, "move only");
    CHECK(trash_drop_problem(two, 2, trash, both, why, sizeof why) == NULL, "%s", why);

    /* Refused, each with its reason. */
    CHECK(trash_drop_decide(two, 2, trash, DROP_COPY, why, sizeof why) == 0 &&
          strstr(why, "can't be moved from where they are") != NULL,
          "the source allows no move: %s", why);
    CHECK(trash_drop_decide(two, 0, trash, both, why, sizeof why) == 0 && why[0] != '\0',
          "nothing dropped");
    CHECK(trash_drop_decide(two, 2, "", both, why, sizeof why) == 0 &&
          strstr(why, "no Trash") != NULL, "no home, no Trash: %s", why);
    const char *volume[] = { "/tmp" };
    CHECK(trash_drop_decide(volume, 1, trash, both, why, sizeof why) == 0 &&
          strstr(why, "volumes") != NULL, "a volume: %s", why);
    const char *slash[] = { "/" };
    CHECK(trash_drop_decide(slash, 1, trash, both, why, sizeof why) == 0 &&
          strstr(why, "volumes") != NULL, "the root: %s", why);
    const char *itself[] = { trash };
    CHECK(trash_drop_decide(itself, 1, trash, both, why, sizeof why) == 0 &&
          strstr(why, "is the Trash itself") != NULL, "the Trash itself: %s", why);
    const char *holder[] = { top };
    CHECK(trash_drop_decide(holder, 1, trash, both, why, sizeof why) == 0 &&
          strstr(why, "holds it") != NULL, "a folder holding the Trash: %s", why);
    const char *missing[] = { gone };
    CHECK(trash_drop_decide(missing, 1, trash, both, why, sizeof why) == 0 &&
          strstr(why, "Couldn't find") != NULL, "a missing source: %s", why);
    struct fs_info fs;
    if (fs_info("/bin", &fs) == 0 && fs.read_only && exists("/bin/files")) {
        const char *read_only[] = { "/bin/files" };
        CHECK(trash_drop_decide(read_only, 1, trash, both, why, sizeof why) == 0 &&
              strstr(why, "read-only") != NULL, "a read-only volume: %s", why);
        const char *mixed[] = { a, "/bin/files" };
        CHECK(trash_drop_decide(mixed, 2, trash, both, why, sizeof why) == 0,
              "one refused item refuses the whole drop");
    }

    /* Done as Delete does it: trash_put, each noted where it came from. */
    struct op_report r;
    report_init(&r);
    CHECK(trash_put(trash, a, NULL, 0, &r, NULL) == 0 &&
          trash_put(trash, b, NULL, 0, &r, NULL) == 0, "moved to the Trash: '%s'", r.lines[0]);
    CHECK(!exists(a) && !exists(b) && trash_count(trash) == 2, "both are in the Trash");
    char origin[FILE_PATH_MAX] = "";
    CHECK(trash_origin(trash, "a.txt", origin) == 0 && strcmp(origin, a) == 0,
          "it knows where it came from: %s", origin);

    /* What is in the Trash already can't be dropped on it again, and
     * Delete's trash_put says so in the same words. */
    char in_trash[FILE_PATH_MAX];
    CHECK(trash_files_folder(trash, files) == 0 && path_join(files, "a.txt", in_trash) == 0,
          "the trashed file's path");
    const char *again[] = { in_trash };
    CHECK(trash_drop_decide(again, 1, trash, both, why, sizeof why) == 0 &&
          strstr(why, "in the Trash already") != NULL, "already in the Trash: %s", why);
    report_init(&r);
    CHECK(trash_put(trash, in_trash, NULL, 0, &r, NULL) < 0 &&
          report_mentions(&r, "in the Trash already") && exists(in_trash),
          "trash_put refuses it the same way: '%s'", r.lines[0]);

    report_init(&r);
    delete_tree(trash, &r, NULL);
    delete_tree(at("td"), &r, NULL);
}

/* ------------------------------------------------------------ the log -- */

static size_t count_lines(const char *path, const char *containing, char *first,
                          size_t first_size)
{
    static char text[16 * 1024];
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return 0;
    long n = file_read(h, text, sizeof text - 1);
    handle_close(h);
    if (n <= 0)
        return 0;
    text[n] = '\0';
    size_t lines = 0;
    for (char *line = text; *line != '\0';) {
        char *end = strchr(line, '\n');
        if (end != NULL)
            *end = '\0';
        if (containing == NULL || strstr(line, containing) != NULL) {
            if (lines == 0 && first != NULL)
                strlcpy(first, line, first_size);
            lines++;
        }
        if (end == NULL)
            break;
        line = end + 1;
    }
    return lines;
}

static unsigned hooked;
static void count_hook(const char *line)
{
    (void)line;
    hooked++;
}

static void test_log(void)
{
    char log[FILE_PATH_MAX], old[FILE_PATH_MAX], first[300] = "";
    strlcpy(log, at("files.log"), sizeof log);
    snprintf(old, sizeof old, "%s.old", log);
    files_log_use(log, true);
    unsigned before = files_log_count();
    files_log("can't list %s: %s", "/disk/x", error_name(-EIO));
    CHECK(count_lines(log, "can't list /disk/x: I/O error", first, sizeof first) == 1 &&
          strstr(first, "files[") != NULL, "a logged line, with the process: '%s'", first);
    CHECK(files_log_count() == before + 1, "problems are counted");
    files_log("a name with\na newline");
    CHECK(count_lines(log, "a name with?a newline", NULL, 0) == 1,
          "control characters can't break a line apart");
    /* A burst is limited (40 lines in 5 s); the rest is counted. */
    for (int i = 0; i < 100; i++)
        files_log("burst %d", i);
    size_t burst = count_lines(log, "burst ", NULL, 0);
    CHECK(burst > 0 && burst < 50, "a burst of 100 lines is limited: %u written",
          (unsigned)burst);
    /* Too big: it becomes .old and a new one starts. */
    files_log_use(log, true);
    static char filler[70 * 1024];
    memset(filler, 'x', sizeof filler);
    CHECK(write_file(log, filler, sizeof filler) == 0, "a big log");
    files_log("after the rotation");
    struct file_info info;
    CHECK(exists(old) && file_stat(log, &info) == 0 && info.size < 1024 &&
          count_lines(log, "after the rotation", NULL, 0) == 1,
          "a full log is kept as .old and a new one started");
    /* An operation's failures reach the hook, every one of them. */
    report_hook = count_hook;
    hooked = 0;
    struct op_report r;
    report_init(&r);
    for (int i = 0; i < 7; i++)
        report_failure(&r, "read", "/x", -EIO);
    report_hook = NULL;
    CHECK(hooked == 7 && r.failures == 7, "every failure reaches the hook: %u", hooked);
    files_log_use(log, true);
    files_log_report("copy (paste)", &r);
    CHECK(count_lines(log, "copy (paste): 7 problems", NULL, 0) == 1, "an operation's summary");
    file_delete(old);
    file_delete(log);

    /* The crash guard: a Files that crashes writes its line, and the
     * kernel still reports the crash (the exit code says "crashed"). */
    const char *argv[3] = { "files", "--selftest-crash", log };
    int64_t pid = spawn("files", argv, 3);
    CHECK(pid > 0, "start a Files that crashes: %s", error_name((int)pid));
    if (pid > 0) {
        int code = 0;
        wait_child(pid, &code);
        CHECK(EXIT_IS_CRASH(code), "it crashed as the kernel sees it: %d", code);
        first[0] = '\0';
        CHECK(count_lines(log, "CRASHED with a bad memory access", first, sizeof first) == 1 &&
              strstr(first, "/selftest/crash-folder") != NULL &&
              strstr(first, "crashing on purpose") != NULL,
              "the crash's line names the folder and what it did: '%s'", first);
        file_delete(log);
    }

    /* The crash note (audit 18 F8): a crash leaves the folder to start
     * in; a Files started there after a crash that crashes there again
     * marks it "again", and the next start doesn't open it (no crash at
     * every start). A crash elsewhere after such a start is a first one. */
    char note[FILE_PATH_MAX];
    strlcpy(note, at("crash.note"), sizeof note);
    static const char *const reopened_in[3] = { NULL, "/selftest/crash-folder",
                                                "/selftest/another-folder" };
    static const bool want_again[3] = { false, true, false };
    for (int k = 0; k < 3; k++) {
        const char *cargv[5] = { "files", "--selftest-crash", log, note, reopened_in[k] };
        int64_t cpid = spawn("files", cargv, reopened_in[k] != NULL ? 5 : 4);
        int code = 0;
        if (cpid > 0)
            wait_child(cpid, &code);
        files_recover_use(note);
        char folder[FILE_PATH_MAX] = "";
        bool again = !want_again[k];
        bool noted = files_crash_note(folder, sizeof folder, &again);
        files_recover_use(NULL);
        CHECK(cpid > 0 && EXIT_IS_CRASH(code) && noted &&
              strcmp(folder, "/selftest/crash-folder") == 0 && again == want_again[k] &&
              !exists(note), "crash %d: the note says %s%s (want again=%d)", k, folder,
              again ? ", again" : "", want_again[k]);
        file_delete(log);
    }
    files_log_use(NULL, false);
}

/* For test_log: crash, with the guard on, logging to `log`. */
int files_selftest_crash(const char *log, const char *note, const char *reopened)
{
    files_log_use(log, true);
    files_recover_use(note);            /* NULL: no note (the self-test's log) */
    if (reopened != NULL)
        files_crash_reopened(reopened); /* as if started there after a crash */
    files_crash_guard();
    files_showing("/selftest/crash-folder");
    files_activity("crashing on purpose");
    static volatile uintptr_t nowhere = 8;      /* a NULL pointer, as bugs make them */
    return *(volatile int *)nowhere;
}

/* ------------------------------------------------------------ links -- */

static bool link_there(const char *path)
{
    struct file_info info;
    return file_lstat(path, &info) == 0 && info.type == FILE_TYPE_LINK;
}

/*
 * Symbolic links in a tree are never followed: "up" points at the folder
 * above (followed, a copy would never end), "out" at a folder outside the
 * tree (followed, a delete would empty it). With `fat` (a FAT volume's
 * folder), copying there skips the links and says so, and a move keeps
 * the original; without, copying makes the same links.
 */
static void test_links(const char *fat)
{
    CHECK(dir_create(at("links")) == 0 && dir_create(at("links/inner")) == 0 &&
          dir_create(at("keep")) == 0, "link tree folders");
    CHECK(write_file(at("links/inner/f.txt"), "f", 1) == 0 &&
          write_file(at("keep/k.txt"), "k", 1) == 0, "link tree files");
    CHECK(file_symlink("..", at("links/inner/up")) == 0, "symlink up");
    CHECK(file_symlink(at("keep"), at("links/out")) == 0, "symlink out");
    struct tree_count c;
    CHECK(tree_count(at("links"), &c, NULL) == 0 && c.folders == 2 && c.files == 3,
          "counting doesn't follow links: %u folders, %u files", (unsigned)c.folders,
          (unsigned)c.files);
    struct op_report r;
    report_init(&r);
    char target[FILE_PATH_MAX];
    if (fat == NULL) {
        int err = copy_tree(at("links"), at("links-copy"), &r, NULL);
        CHECK(err == 0 && r.failures == 0, "copy a tree with links: %s", r.lines[0]);
        CHECK(link_there(at("links-copy/inner/up")) &&
              file_readlink(at("links-copy/inner/up"), target, sizeof target) == 2 &&
              strcmp(target, "..") == 0, "the link is copied as a link");
        CHECK(same_contents(at("links/inner/f.txt"), at("links-copy/inner/f.txt")),
              "the file next to it is copied");
        report_init(&r);
        CHECK(delete_tree(at("links-copy"), &r, NULL) == 0, "delete the copy: %s", r.lines[0]);
    } else {
        char dest[FILE_PATH_MAX], path[FILE_PATH_MAX];
        snprintf(dest, sizeof dest, "%s/links", fat);
        int err = copy_tree(at("links"), dest, &r, NULL);
        CHECK(err < 0 && report_mentions(&r, "can't hold links"),
              "copying onto FAT skips the links and says so: %d %s", err, r.lines[0]);
        snprintf(path, sizeof path, "%s/links/inner/f.txt", fat);
        CHECK(exists(path), "the files are copied all the same");
        snprintf(path, sizeof path, "%s/links/inner/up", fat);
        CHECK(!link_there(path) && !exists(path), "no link on FAT");
        report_init(&r);
        delete_tree(dest, &r, NULL);
        report_init(&r);
        err = move_tree(at("links"), dest, &r, NULL);
        CHECK(err < 0 && link_there(at("links/inner/up")) && exists(at("links/inner/f.txt")),
              "a move onto FAT keeps the original when its links can't go: %d", err);
        report_init(&r);
        delete_tree(dest, &r, NULL);
    }
    /* Deleting removes the links, never what they point to. */
    report_init(&r);
    CHECK(delete_tree(at("links"), &r, NULL) == 0 && !exists(at("links")),
          "delete a tree with links: %s", r.lines[0]);
    CHECK(exists(at("keep/k.txt")), "what a link pointed to is still there");
    report_init(&r);
    delete_tree(at("keep"), &r, NULL);
}

/* `files --selftest-links FOLDER`: test_links onto a FAT volume's folder
 * (the kernel's link tests mount one). */
int files_selftest_links(const char *fat)
{
    snprintf(root, sizeof root, "/tmp/files-selftest-%ld", (long)getpid());
    CHECK(dir_create(root) == 0, "create %s", root);
    test_links(fat);
    struct op_report r;
    report_init(&r);
    delete_tree(root, &r, NULL);
    CHECK(!exists(root), "clean-up: %s", r.lines[0]);
    printf("files selftest (links): %d of %d checks failed\n", failures, checks);
    return failures > 100 ? 100 : failures;
}

static void test_fit(void)
{
    static char long_path[FILE_PATH_MAX];
    memset(long_path, 'a', 200);
    long_path[0] = '/';
    long_path[200] = '\0';
    const char *items[4] = { "/a", long_path, "/b", "/c" };
    const char *kept[4];
    size_t n = list_fit(items, 4, 100, kept);
    CHECK(n == 3 && kept[0] == items[0] && kept[1] == items[2] && kept[2] == items[3],
          "a path too long for the line is left out, not the ones after it: %u",
          (unsigned)n);
    CHECK(list_fit(items, 4, 1000, kept) == 4, "everything fits");
    CHECK(list_fit(items, 4, 3, kept) == 0, "nothing fits");
}

/* -------------------------------------------------------------- drops -- */

/*
 * Drag and drop's rules (drop.c), as Files and the desktop ask them: the
 * action from the keys and the volumes (Windows' rules), and the drops
 * that are refused - a folder into itself or one of its own folders,
 * moving into the folder things already are in, a read-only destination,
 * a source that is gone. Also the names New folder / New text file get
 * (free_destination, as Files and the desktop make them).
 */
static void test_drops(void)
{
    const uint32_t both = DROP_COPY | DROP_MOVE;
    /* drop_choose: the whole table. */
    CHECK(drop_choose(true, false, false, both) == DROP_MOVE, "same volume: move");
    CHECK(drop_choose(false, false, false, both) == DROP_COPY, "another volume: copy");
    CHECK(drop_choose(true, true, false, both) == DROP_COPY, "Ctrl: copy");
    CHECK(drop_choose(false, false, true, both) == DROP_MOVE, "Shift: move");
    CHECK(drop_choose(false, true, true, both) == DROP_COPY, "Ctrl and Shift: Ctrl wins");
    CHECK(drop_choose(true, false, false, DROP_COPY) == DROP_COPY, "no move allowed: copy");
    CHECK(drop_choose(false, false, false, DROP_MOVE) == DROP_MOVE, "no copy allowed: move");
    CHECK(drop_choose(true, false, true, DROP_COPY) == 0, "Shift, no move allowed: nothing");
    CHECK(drop_choose(true, true, false, DROP_MOVE) == 0, "Ctrl, no copy allowed: nothing");
    CHECK(drop_choose(true, false, false, 0) == 0, "nothing allowed");

    /* A tree to drop things around in. */
    CHECK(dir_create(at("drop")) == 0, "made %s", at("drop"));
    CHECK(dir_create(at("drop/folder")) == 0, "made the folder");
    CHECK(dir_create(at("drop/folder/inner")) == 0, "made the inner folder");
    CHECK(dir_create(at("drop/other")) == 0, "made another folder");
    CHECK(write_file(at("drop/note.txt"), "hi", 2) == 0, "made a file");
    char folder[FILE_PATH_MAX], inner[FILE_PATH_MAX], other[FILE_PATH_MAX];
    char note[FILE_PATH_MAX], here[FILE_PATH_MAX];
    strlcpy(folder, at("drop/folder"), sizeof folder);
    strlcpy(inner, at("drop/folder/inner"), sizeof inner);
    strlcpy(other, at("drop/other"), sizeof other);
    strlcpy(note, at("drop/note.txt"), sizeof note);
    strlcpy(here, at("drop"), sizeof here);
    char why[REPORT_LINE_MAX];

    const char *self[] = { folder };
    CHECK(drop_problem(self, 1, folder, DROP_COPY, why, sizeof why) != NULL,
          "a folder into itself");
    CHECK(drop_problem(self, 1, inner, DROP_MOVE, why, sizeof why) != NULL,
          "a folder into its own folder");
    CHECK(drop_decide(self, 1, inner, true, false, both, why, sizeof why) == 0 && why[0] != '\0',
          "refused, with a reason");
    const char *two[] = { note, folder };
    CHECK(drop_problem(two, 2, other, DROP_MOVE, why, sizeof why) == NULL, "%s", why);
    CHECK(drop_decide(two, 2, other, false, false, both, NULL, 0) == DROP_MOVE,
          "the same volume: moved");
    CHECK(drop_problem(two, 2, inner, DROP_MOVE, why, sizeof why) != NULL,
          "one of them into itself refuses the whole drop");
    /* Into the folder they are in: a move does nothing (refused); a copy
     * makes "- Copy"s, as a paste there would. */
    CHECK(drop_problem(two, 2, here, DROP_MOVE, why, sizeof why) != NULL, "moved where it is");
    CHECK(drop_decide(two, 2, here, false, false, both, NULL, 0) == 0, "nothing to do");
    CHECK(drop_decide(two, 2, here, true, false, both, NULL, 0) == DROP_COPY,
          "a copy there is fine");
    /* Read-only places take nothing; a source that is gone, nothing. */
    CHECK(drop_problem(two, 2, "/res", DROP_COPY, why, sizeof why) != NULL, "into /res");
    const char *gone[] = { at("drop/not-there") };
    CHECK(drop_problem(gone, 1, other, DROP_COPY, why, sizeof why) != NULL, "a missing source");
    CHECK(drop_problem(two, 0, other, DROP_COPY, why, sizeof why) != NULL, "nothing dropped");
    CHECK(drop_problem(two, 2, other, 0, why, sizeof why) != NULL, "no action");
    /* Volumes: the RAM ones (/, /tmp) count as one - their space is the
     * same RAM - so a drop between them moves; a disk is another volume
     * (copied unless Shift says move). The test machine's /disk, when it
     * is one. */
    CHECK(same_volume_paths(note, other), "one volume");
    CHECK(same_volume_paths(note, "/"), "RAM volumes are one");
    struct fs_info disk;
    if (fs_info("/disk", &disk) == 0 && strcmp(disk.type, "ramfs") != 0 && !disk.read_only) {
        CHECK(!same_volume_paths(note, "/disk"), "/tmp and /disk are two volumes");
        CHECK(drop_decide(two, 2, "/disk", false, false, both, NULL, 0) == DROP_COPY,
              "another volume: copied");
        CHECK(drop_decide(two, 2, "/disk", false, true, both, NULL, 0) == DROP_MOVE,
              "Shift: moved");
    }

    /* New folder, New folder (2)...; New text file (2).txt. */
    char out[FILE_PATH_MAX];
    CHECK(free_destination(other, "New folder", true, false, out) == 0 &&
          strcmp(path_name(out), "New folder") == 0, "%s", out);
    CHECK(dir_create(out) == 0, "made %s", out);
    CHECK(free_destination(other, "New folder", true, false, out) == 0 &&
          strcmp(path_name(out), "New folder (2)") == 0, "%s", out);
    CHECK(write_file(at("drop/other/New text file.txt"), "", 0) == 0, "made a text file");
    CHECK(free_destination(other, "New text file.txt", false, false, out) == 0 &&
          strcmp(path_name(out), "New text file (2).txt") == 0, "%s", out);

    /* The program a file opens with, as both open them. */
    char program[FILE_PATH_MAX];
    open_program_for(note, KIND_TEXT, program);
    CHECK(strcmp(path_name(program), "notepad") == 0, "a text file: %s", program);
    CHECK(strcmp(kind_icon_name(KIND_FOLDER), "folder") == 0, "a folder's picture");

    struct op_report r;
    report_init(&r);
    delete_tree(here, &r, NULL);
    CHECK(!exists(here), "removed %s", here);
}

/* ------------------------------------------------------- jobs (K164) -- */

/* One path, malloc'ed: a job takes its paths. */
static char (*one_path(const char *path))[FILE_PATH_MAX]
{
    char (*paths)[FILE_PATH_MAX] = malloc(FILE_PATH_MAX);
    if (paths != NULL)
        strlcpy(paths[0], path, FILE_PATH_MAX);
    return paths;
}

/* Run `j`'s work here, as its kui task's worker would. */
static bool run_job(struct file_job *j)
{
    if (j == NULL)
        return false;
    int64_t r = file_job_run(j);
    return r == 0 || r == -ECANCELED;
}

static struct file_job *transfer_job(const char *from, const char *dest, bool move)
{
    struct file_job *j = file_job_new(FILE_JOB_TRANSFER, one_path(from), 1);
    if (j != NULL) {
        strlcpy(j->dest, dest, sizeof j->dest);
        j->move = move;
        j->check_room = !move;
    }
    return j;
}

/*
 * The worker that copies, moves and deletes for the window (jobs.c):
 * the work and its results are those of the same calls on this thread,
 * the progress is there for the window to read, and a job cancelled
 * before it began does nothing at all.
 */
static void test_jobs(void)
{
    static uint8_t big[150000];
    for (size_t i = 0; i < sizeof big; i++)
        big[i] = (uint8_t)(i * 13 + 5);
    bool made = dir_create(at("jobs")) == 0 && dir_create(at("jobs/in")) == 0 &&
                dir_create(at("jobs/out")) == 0 &&
                write_file(at("jobs/in/a.txt"), "hello", 5) == 0 &&
                write_file(at("jobs/in/big.bin"), big, sizeof big) == 0;
    CHECK(made, "make the jobs' tree");
    if (!made)
        return;

    CHECK(tk_pid > 0, "a transferk for the jobs");
    if (tk_pid <= 0)
        return;
    /* A copy: counted first (the total for the progress), then copied by
     * transferk; its items are the folder and its two files. */
    struct file_job *j = transfer_job(at("jobs/in"), at("jobs/out"), false);
    CHECK(run_job(j), "the copy job ran");
    if (j != NULL) {
        struct file_job_progress p;
        file_job_progress(j, &p);
        CHECK(j->report.failures == 0 && j->report.files == 3 && j->report.items == 1 &&
              j->report.bytes == 5 + sizeof big && j->done[0] && !j->no_room &&
              j->refused == 0 && j->waiting == 0 && !j->paused && j->tx_job != 0,
              "copy: %u failures (%s), %u items, %lu bytes, %u waiting",
              j->report.failures, j->report.lines[0], j->report.files,
              (unsigned long)j->report.bytes, j->waiting);
        CHECK(strcmp(j->landed[0], "in") == 0, "landed as %s", j->landed[0]);
        CHECK(j->made_count == 1 && strcmp(j->made[0], "in") == 0, "made: %s",
              j->made_count > 0 ? j->made[0] : "nothing");
        /* The total is set once counting is done; the rest is a snapshot
         * (fileops calls at most every PROGRESS_INTERVAL_MS), never ahead. */
        CHECK(p.total == 5 + sizeof big && p.bytes <= p.total && p.files <= 3 &&
              p.verb[0] != '\0', "progress: total %lu, %lu bytes, %u files", (unsigned long)p.total,
              (unsigned long)p.bytes, p.files);
    }
    file_job_free(j);
    CHECK(same_contents(at("jobs/in/big.bin"), at("jobs/out/in/big.bin")),
          "the job copied the big file exactly");

    /* Again, the person's setting "ask" (the default): never overwritten -
     * the files whose names are taken wait for the person in Transfers,
     * and Undo records nothing. */
    CHECK(write_file(at("jobs/out/in/a.txt"), "HELLO", 5) == 0, "change the copy");
    j = transfer_job(at("jobs/in"), at("jobs/out"), false);
    CHECK(run_job(j) && j->waiting == 2 && j->report.failures == 0 && !exists(at("jobs/out/in (2)")),
          "a second copy: %u wait, %u failures (%s)", j != NULL ? j->waiting : 0,
          j != NULL ? j->report.failures : 0, j != NULL ? j->report.lines[0] : "");
    /* The person cancels it in Transfers (it would hold the folders). */
    struct tc_client c = { .service = -1, .port = -1 };
    struct tx_reply reply = { .status = 0 };
    CHECK(j != NULL && tc_connect_name(&c, tk_name) == 0, "connect to cancel");
    if (j != NULL && c.service >= 0) {
        CHECK(tc_control(&c, TX_CANCEL, j->tx_job, &reply) == 0, "cancel the waiting job: %s",
              reply.text);
        tc_close(&c);
    }
    file_job_free(j);
    char back[8] = "";
    int h = file_open(at("jobs/out/in/a.txt"), FILE_READ);
    if (h >= 0) {
        (void)file_read(h, back, 5);
        handle_close(h);
    }
    CHECK(strcmp(back, "HELLO") == 0, "the file there was left alone: %s", back);

    /* The setting "rename": a new name at once. */
    j = transfer_job(at("jobs/in"), at("jobs/out"), false);
    if (j != NULL)
        j->rename_clashes = true;
    CHECK(run_job(j) && j->report.renamed == 1 && j->made_count == 1 && j->waiting == 0 &&
          strcmp(j->made[0], "in (2)") == 0, "with \"rename\" a second copy gets a new name: %s",
          j != NULL && j->made_count > 0 ? j->made[0] : "nothing");
    file_job_free(j);

    /* The setting "verify copies" (TR6): the copy asks transferk to read
     * it back; transferk's record of the job says so. */
    j = transfer_job(at("jobs/in"), at("jobs/out"), false);
    if (j != NULL) {
        j->rename_clashes = true;
        j->verify_copies = true;
    }
    CHECK(run_job(j) && j->made_count == 1 && j->tx_job != 0 && strcmp(j->made[0], "in (3)") == 0,
          "a verified copy ran: %s", j != NULL && j->made_count > 0 ? j->made[0] : "nothing");
    bool verified = false;
    struct tx_job_record *records = NULL;
    uint32_t record_count = 0;
    if (j != NULL && tc_connect_name(&c, tk_name) == 0) {
        if (tc_list(&c, &records, &record_count, &reply) == 0)
            for (uint32_t r = 0; r < record_count; r++)
                if (records[r].job == j->tx_job)
                    verified = (records[r].flags & TJ_VERIFY) != 0;
        free(records);
        tc_close(&c);
    }
    CHECK(verified, "transferk was asked to verify the copy");
    file_job_free(j);

    /* Into its own folder: "in - Copy", whatever the setting. */
    j = transfer_job(at("jobs/out/in"), at("jobs/out"), false);
    CHECK(run_job(j) && j->made_count == 1 && j->waiting == 0 &&
          strcmp(j->made[0], "in - Copy") == 0 && exists(at("jobs/out/in - Copy/big.bin")),
          "a copy into its own folder: %s", j != NULL && j->made_count > 0 ? j->made[0] : "");
    file_job_free(j);

    /* Cancelled before it began (Esc right away): nothing at all is done. */
    j = transfer_job(at("jobs/in"), at("jobs/out"), false);
    if (j != NULL) {
        file_job_cancel(j);
        CHECK(file_job_cancelling(j), "the cancel is seen");
        CHECK(file_job_run(j) == -ECANCELED && j->report.cancelled && j->made_count == 0 &&
              !exists(at("jobs/out/in (4)")), "a cancelled job did nothing");
    }
    CHECK(j != NULL, "made the job to cancel");
    file_job_free(j);

    /* A folder into itself: refused, as a paste is. */
    j = transfer_job(at("jobs/in"), at("jobs/in"), false);
    CHECK(run_job(j) && j->refused == 1 && j->refusals[0][0] != '\0' && !j->done[0],
          "into itself: refused");
    file_job_free(j);

    /* A move (one volume: a rename). */
    CHECK(dir_create(at("jobs/moved")) == 0, "make jobs/moved");
    j = transfer_job(at("jobs/out/in (2)"), at("jobs/moved"), true);
    CHECK(run_job(j) && j->done[0] && j->report.failures == 0 && !exists(at("jobs/out/in (2)")) &&
          exists(at("jobs/moved/in (2)/big.bin")), "the move job");
    file_job_free(j);

    /* Delete for good. */
    j = file_job_new(FILE_JOB_DELETE, one_path(at("jobs/moved/in (2)")), 1);
    CHECK(run_job(j) && j->done[0] && j->report.failures == 0 &&
          !exists(at("jobs/moved/in (2)")), "the delete job");
    file_job_free(j);

    /* To the Trash, back, to the Trash again, and the Trash emptied
     * (transferk's Trash: --trash). */
    char trash[FILE_PATH_MAX], files[FILE_PATH_MAX], trashed[FILE_PATH_MAX];
    strlcpy(trash, tk_trash, sizeof trash);
    trash_files_folder(trash, files);
    j = file_job_new(FILE_JOB_TRASH, one_path(at("jobs/out/in")), 1);
    if (j != NULL)
        strlcpy(j->trash, trash, sizeof j->trash);
    CHECK(run_job(j) && j->done[0] && !exists(at("jobs/out/in")) && trash_count(trash) == 1 &&
          strcmp(j->landed[0], "in") == 0, "the Trash job: %s (%s)",
          j != NULL ? j->landed[0] : "", j != NULL ? j->report.lines[0] : "");
    file_job_free(j);
    path_join(files, "in", trashed);
    j = file_job_new(FILE_JOB_RESTORE, one_path(trashed), 1);
    if (j != NULL)
        strlcpy(j->trash, trash, sizeof j->trash);
    CHECK(run_job(j) && j->done[0] && strcmp(j->restored_to, at("jobs/out/in")) == 0 &&
          exists(at("jobs/out/in/a.txt")) && trash_count(trash) == 0, "the restore job: %s",
          j != NULL ? j->restored_to : "");
    file_job_free(j);
    j = file_job_new(FILE_JOB_TRASH, one_path(at("jobs/out/in")), 1);
    if (j != NULL)
        strlcpy(j->trash, trash, sizeof j->trash);
    CHECK(run_job(j) && trash_count(trash) == 1, "to the Trash again");
    file_job_free(j);
    /* Restore into a folder that has gone since: made again. */
    char gone[FILE_PATH_MAX];
    strlcpy(gone, at("jobs/gone"), sizeof gone);
    CHECK(dir_create(gone) == 0 && write_file(at("jobs/gone/g.txt"), "g", 1) == 0,
          "jobs/gone/g.txt");
    j = file_job_new(FILE_JOB_TRASH, one_path(at("jobs/gone/g.txt")), 1);
    CHECK(run_job(j) && j->done[0], "g.txt to the Trash");
    file_job_free(j);
    CHECK(dir_delete(gone) == 0, "its folder goes");
    path_join(files, "g.txt", trashed);
    j = file_job_new(FILE_JOB_RESTORE, one_path(trashed), 1);
    if (j != NULL)
        strlcpy(j->trash, trash, sizeof j->trash);
    CHECK(run_job(j) && j->done[0] && strcmp(j->restored_to, at("jobs/gone/g.txt")) == 0 &&
          exists(at("jobs/gone/g.txt")), "restored where it was: %s",
          j != NULL ? j->restored_to : "");
    file_job_free(j);
    /* A delete in the Trash: for good, with its note. */
    j = file_job_new(FILE_JOB_TRASH, one_path(at("jobs/gone/g.txt")), 1);
    CHECK(run_job(j) && j->done[0] && trash_count(trash) == 2, "g.txt to the Trash again");
    file_job_free(j);
    j = file_job_new(FILE_JOB_DELETE, one_path(trashed), 1);
    if (j != NULL) {
        strlcpy(j->trash, trash, sizeof j->trash);
        strlcpy(j->trash_files, files, sizeof j->trash_files);
    }
    char origin[FILE_PATH_MAX];
    CHECK(run_job(j) && j->done[0] && trash_count(trash) == 1 &&
          trash_origin(trash, "g.txt", origin) < 0, "deleted from the Trash with its note");
    file_job_free(j);
    /* Without transferk nothing is done, and the job says so. */
    file_jobs_use_service("files-selftest-nobody");
    j = transfer_job(at("jobs/in"), at("jobs/moved"), false);
    CHECK(run_job(j) && j->no_service < 0 && j->report.failures == 1 && !j->done[0] &&
          !exists(at("jobs/moved/in")), "no transferk: refused, nothing done");
    file_job_free(j);
    file_jobs_use_service(tk_name);
    j = file_job_new(FILE_JOB_EMPTY_TRASH, NULL, 0);
    if (j != NULL)
        strlcpy(j->trash, trash, sizeof j->trash);
    CHECK(run_job(j) && j->report.failures == 0 && trash_count(trash) == 0,
          "the empty-Trash job");
    file_job_free(j);

    struct op_report r;
    report_init(&r);
    delete_tree(at("jobs"), &r, NULL);
    CHECK(!exists(at("jobs")), "removed the jobs' tree");
}

/* K930: a job's status line names the item transferk works on ("Copying
 * item-0412.txt"), as the desktop's copy box does (docs/TRANSFERS.md 14c),
 * never only the job's title ("many"). The job runs on a thread of its own
 * (as the window's kui task would); this thread reads its progress every
 * 2 ms. Many small files: transferk names an item at most four times a
 * second, so the copy must last a while. */
static int job_thread(void *data)
{
    return (int)file_job_run(data);
}

static bool item_name_like(const char *name, int many)
{
    if (strlen(name) != 13 || strncmp(name, "item-", 5) != 0 || strcmp(name + 9, ".txt") != 0)
        return false;
    int number = 0;
    for (int k = 5; k < 9; k++) {
        if (name[k] < '0' || name[k] > '9')
            return false;
        number = number * 10 + (name[k] - '0');
    }
    return number < many;
}

static void test_job_current_name(void)
{
    enum { MANY = 800 };
    CHECK(tk_pid > 0, "a transferk for the named job");
    if (tk_pid <= 0)
        return;
    char many[FILE_PATH_MAX];
    strlcpy(many, at("named/many"), sizeof many);
    bool made = dir_create(at("named")) == 0 && dir_create(many) == 0 &&
                dir_create(at("named/out")) == 0;
    for (int i = 0; i < MANY && made; i++) {
        char item[FILE_PATH_MAX];
        snprintf(item, sizeof item, "%s/item-%04d.txt", many, i);
        made = write_file(item, "12345678", 8) == 0;
    }
    CHECK(made, "make %d small files to copy", MANY);
    struct file_job *j = made ? transfer_job(many, at("named/out"), false) : NULL;
    thread_t t;
    int err = j != NULL ? thread_create(&t, job_thread, j) : -ENOMEM;
    CHECK(err == 0, "run the job on a thread: %s", error_name(err));
    if (err == 0) {
        unsigned named = 0, title = 0, wrong = 0;
        char bad[FILE_NAME_MAX] = "";
        uint64_t began = uptime_ms();
        int code = -ETIMEDOUT;
        bool joined = false;
        while (!joined) {
            int w = thread_join_timeout(t, &code, 2);
            if (w != -ETIMEDOUT && w != -EINTR) {
                joined = true;
                break;
            }
            if (uptime_ms() - began >= 120000) {      /* stuck: stop it, then wait */
                file_job_cancel(j);
                thread_join(t, &code);
                code = -ETIMEDOUT;
                break;
            }
            struct file_job_progress p;
            file_job_progress(j, &p);
            if (p.current[0] == '\0' || strcmp(p.verb, "Copying") != 0)
                continue;
            if (item_name_like(p.current, MANY))
                named++;
            else if (strcmp(p.current, "many") == 0)
                title++;
            else {
                wrong++;
                strlcpy(bad, p.current, sizeof bad);
            }
        }
        printf("files selftest: %d files copied in %lu ms; an item named %u times, the "
               "title %u times\n", MANY, (unsigned long)(uptime_ms() - began), named, title);
        CHECK(code == 0 && j->done[0], "the named job copied: %s", error_name(code));
        CHECK(named > 0 && wrong == 0, "the status names the item worked on (K930): %u "
              "named, %u the title, %u other (%s)", named, title, wrong, bad);
    }
    file_job_free(j);
    struct op_report r;
    report_init(&r);
    delete_tree(at("named"), &r, NULL);
    CHECK(!exists(at("named")), "removed the named job's tree");
}

/* --------------------------------------------------- the window (TK7) -- */

static uint64_t window_time = 1000;

static void step(kui_app *a)
{
    window_time += 20;
    files_scene_step(a, window_time);
}

/* Step the app until `done` holds (the tasks run on workers), at most 5 s. */
#define STEP_UNTIL(a, done)                                                  \
    do {                                                                     \
        uint64_t until_ = uptime_ms() + 5000;                                \
        step(a);                                                             \
        while (!(done) && uptime_ms() < until_) {                            \
            sleep_ms(2);                                                     \
            step(a);                                                         \
        }                                                                    \
    } while (0)

static void key_event(kui_app *a, uint32_t key, uint32_t mods)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = key,
                           .modifiers = mods };
    kui_app_event(a, &e);
    step(a);
}

static void text_event(kui_app *a, const char *text)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = text,
                           .text_len = (uint32_t)strlen(text) };
    kui_app_event(a, &e);
    step(a);
}

/* A left click in the middle of element `id` (pixels). */
static bool click(kui_app *a, kui_id id, uint32_t mods)
{
    struct gfx_rect r;
    if (!kui_rect_of(kui_app_ui(a), id, &r))
        return false;
    int32_t x = r.x + r.w / 2, y = r.y + r.h / 2;
    window_time += 400;                 /* never a double-click with the one before */
    struct kui_event down = { .size = sizeof down, .kind = KUI_EV_POINTER_DOWN, .x = x, .y = y,
                              .button = 1, .modifiers = mods, .time_ms = window_time };
    struct kui_event up = down;
    up.kind = KUI_EV_POINTER_UP;
    kui_app_event(a, &down);
    kui_app_event(a, &up);
    step(a);
    return true;
}

static const char *focused_name(void)
{
    return app.focus >= 0 && app.focus < (long)app.list.count
               ? item_name(&app.list, &app.list.items[app.focus]) : "";
}

static long index_of(const char *name)
{
    for (size_t i = 0; i < app.list.count; i++)
        if (strcmp(item_name(&app.list, &app.list.items[i]), name) == 0)
            return (long)i;
    return -1;
}

/* The made-up home: the keys, clicks and agents' actions of the window
 * (nothing on a disk is touched: a scene). */
static void test_window_scene(void)
{
    kui_app *a = NULL;
    int r = files_scene_open(&a);
    CHECK(r == 0 && a != NULL, "open the window headless: %s", error_name(r));
    if (r < 0)
        return;
    kui_ui *ui = kui_app_ui(a);
    step(a);
    CHECK(app.list.count == 12, "alice's home shows 12 entries (.Trash left out): %u",
          (unsigned)app.list.count);

    /* A click selects; Ctrl+click adds; Shift+click a range. */
    long notes = index_of("notes.txt"), plan = index_of("plan.md");
    CHECK(click(a, view_item_id(notes), 0) && app.selected == 1 &&
          strcmp(focused_name(), "notes.txt") == 0, "a click selects notes.txt: %u, %s",
          (unsigned)app.selected, focused_name());
    CHECK(click(a, view_item_id(plan), KUI_MOD_CTRL) && app.selected == 2,
          "Ctrl+click adds plan.md: %u", (unsigned)app.selected);
    CHECK(click(a, view_item_id(0), KUI_MOD_SHIFT) && app.selected == (size_t)plan + 1,
          "Shift+click: from plan.md up to the first: %u", (unsigned)app.selected);

    /* The keys: Down moves the selection, Ctrl+A selects all, Esc none. */
    kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    step(a);
    click(a, view_item_id(notes), 0);
    key_event(a, KUI_KEY_DOWN, 0);
    CHECK(app.selected == 1 && app.focus == notes + 1, "Down: the next one (%ld, %u)",
          app.focus, (unsigned)app.selected);
    key_event(a, 'a', KUI_MOD_CTRL);
    CHECK(app.selected == app.list.count, "Ctrl+A: all %u", (unsigned)app.selected);
    key_event(a, KUI_KEY_ESCAPE, 0);
    CHECK(app.selected == 0, "Esc: none selected (%u)", (unsigned)app.selected);

    /* Type to find: "su" goes to sunset.bmp. */
    text_event(a, "s");
    text_event(a, "u");
    CHECK(strcmp(focused_name(), "sunset.bmp") == 0, "typed \"su\": %s", focused_name());

    /* Enter opens it, with Photos (headless: written down, not started). */
    app.scene_log[0] = '\0';
    key_event(a, KUI_KEY_ENTER, 0);
    CHECK(strcmp(app.scene_log, "imgview sunset.bmp;") == 0, "Enter opened: %s",
          app.scene_log);

    /* K539 final review: run as administrator (a root task), Files starts
     * only the root dialog's allow-list - opening a picture with Photos is
     * refused, said why, nothing started; the helpers are off; a Files
     * window of its own (files FOLDER, --properties) still opens. As root,
     * a drop from another window is refused; its own drags are not. */
    app.root_task = true;
    app.scene_log[0] = '\0';
    key_event(a, KUI_KEY_ENTER, 0);
    CHECK(app.scene_log[0] == '\0' && dialog_open() &&
          strstr(dialog_text(), ROOT_TASK_NOT_HERE) != NULL,
          "as a root task Enter refuses Photos: %s; %s", app.scene_log,
          dialog_open() ? dialog_text() : "(no dialog)");
    if (dialog_open()) {
        step(a);                        /* its box drawn, then OK */
        kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        STEP_UNTIL(a, !dialog_open());
    }
    CHECK(!dialog_open(), "the refusal's box closes");
    CHECK(!command_enabled(CMD_OPEN_PAINT) && !command_enabled(CMD_OPEN_NOTEPAD) &&
          !command_enabled(CMD_TERMINAL) && !command_enabled(CMD_COMPRESS),
          "Open with, Open terminal here and Compress are off");
    const char *self_argv[] = { "files", "/tmp" };
    const char *kosh_argv[] = { "kosh" };
    const char *test_argv[] = { "files", "--selftest" };
    CHECK(root_task_may_start("files", self_argv, 2) &&
          root_task_may_start("/bin/files", self_argv, 2) &&
          !root_task_may_start("kosh", kosh_argv, 1) &&
          !root_task_may_start("files", test_argv, 2) &&
          !root_task_may_start("/InstalledApps/x/x", kosh_argv, 1),
          "the root dialog's rules decide what a root task starts");
    app.scene_log[0] = '\0';
    show_properties(at("notes.txt"));
    CHECK(strncmp(app.scene_log, "files --properties", 18) == 0,
          "Properties (Files itself) still opens: %s", app.scene_log);
    app.root_task = false;
    app.as_root = true;
    {
        const char *dropped[1] = { at("notes.txt") };
        struct wm_drag_info d = { .id = 991, .x = 10, .y = 10,
                                  .actions = DROP_COPY | DROP_MOVE, .action = DROP_COPY,
                                  .count = 1, .paths = dropped };
        struct kui_msg m = { .what = KUI_WHAT_DROP, .last = KUI_DROP_ENTER, .value = 991,
                             .raw = &d, .raw_size = sizeof d };
        drop_message(&m);
        CHECK(strstr(app.status, "takes no files dropped from another window") != NULL &&
              app.drop.kind == TARGET_NONE, "as root a drop from elsewhere is refused: %s",
              app.status);
        m.last = KUI_DROP_DROP;
        drop_message(&m);
        CHECK(dialog_open() && strstr(dialog_text(), "dropped from another window") != NULL,
              "and the drop itself says why");
        CHECK(!job_running(), "nothing copied");
        dialog_close();
        step(a);
        CHECK(!dialog_open(), "the drop's box closes");
    }
    /* ...and pastes only root's own clip: never another account's list,
     * a clip it may not read, or one that changed while it was read. */
    {
        struct clipboard_info mine = { .sequence = 9, .owner_uid = 0 };
        struct clipboard_info person = { .sequence = 9, .owner_uid = 1000 };
        CHECK(!paste_refused_as_root(0, &mine, 9) && !paste_refused_as_root(0, &mine, 0),
              "root's own clip pastes");
        CHECK(paste_refused_as_root(0, &person, 9) && paste_refused_as_root(0, &person, 0),
              "another account's clip is refused");
        CHECK(paste_refused_as_root(-EPERM, &mine, 0), "a clip it may not read is refused");
        CHECK(paste_refused_as_root(0, &mine, 8), "a clip that changed meanwhile is refused");
        app.as_root = false;
        CHECK(!paste_refused_as_root(0, &person, 9), "not as root: the kernel's rule alone");
    }
    app.as_root = false;
    app.status[0] = '\0';

    /* A heading sorts; clicked again it turns the order round. */
    CHECK(click(a, view_head_id(COL_SIZE), 0) && app.sort == SORT_SIZE && !app.descending,
          "the Size heading sorts by size");
    click(a, view_head_id(COL_SIZE), 0);
    CHECK(app.sort == SORT_SIZE && app.descending, "clicked again: largest first");
    /* ... and an agent may sort too (it changes nothing on the disk). */
    r = kui_act(ui, view_head_id(COL_NAME), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    step(a);
    CHECK(r == 0 && app.sort == SORT_NAME, "an agent sorts by name: %s", error_name(r));

    /* What only the person may do is refused to an agent, saying why. */
    click(a, view_item_id(index_of("notes.txt")), 0);
    r = kui_act(ui, view_command_id(CMD_DELETE), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    step(a);
    CHECK(r == -EACCES && !dialog_open() && app.list.count == 12,
          "an agent's Delete is refused (%s: %s)", error_name(r), kui_refusal(ui));
    r = kui_act(ui, view_command_id(CMD_TRASH), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    CHECK(r == -EACCES, "an agent's Move to Trash is refused: %s", error_name(r));
    r = kui_act(ui, view_command_id(CMD_TERMINAL), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    CHECK(r == -EACCES || r == -EPERM, "an agent's Open terminal is refused: %s",
          error_name(r));
    r = kui_act(ui, view_command_id(CMD_EMPTY_TRASH), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    CHECK(r == -EACCES, "an agent's Empty Trash is refused: %s", error_name(r));
    /* A program in the selection: opening it runs it, the person's to do. */
    CHECK(command_person_only(CMD_INSTALL_APP) && !command_person_only(CMD_COPY),
          "Install is the person's, Copy anyone's");
    /* The same press by the person is not refused (it asks first). */
    r = kui_act(ui, view_command_id(CMD_STAR), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    step(a);
    CHECK(r == 0 && is_starred("/home/alice/notes.txt") == false,
          "an agent may star (here: unstar) notes.txt: %s", error_name(r));
    kui_act(ui, view_command_id(CMD_STAR), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    step(a);
    CHECK(is_starred("/home/alice/notes.txt"), "the person stars it again");

    /* The right-click menu: its Move to Trash is the person's too. */
    r = kui_act(ui, view_item_id(index_of("notes.txt")), KUI_ACT_MENU, KUI_SOURCE_PERSON, 0);
    step(a);
    CHECK(r == 0 && menu_is_open(), "the item's menu opens: %s", error_name(r));
    int trash_tool = menu_tool_find(CMD_TRASH);
    CHECK(trash_tool >= 0, "the menu's tool row has Move to Trash");
    if (trash_tool >= 0) {
        r = kui_act(ui, menu_tool_id(trash_tool), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
        CHECK(r == -EACCES, "an agent can't press it: %s", error_name(r));
        CHECK(menu_is_open(), "and the menu stays open after the refusal");
    }
    CHECK(menu_find(CMD_COPY_PATH) >= 0 && menu_find(CMD_PROPERTIES) >= 0 &&
          menu_find(CMD_CREATE_SHORTCUT) >= 0, "Copy path, Properties, Create shortcut");
    key_event(a, KUI_KEY_ESCAPE, 0);
    CHECK(!menu_is_open(), "Esc closes the menu");

    /* Ctrl+L: the path as text, in a box with the keys. */
    key_event(a, 'l', KUI_MOD_CTRL);
    step(a);
    CHECK(app.address_editing && kui_focused(ui) == view_address_id(),
          "Ctrl+L: the path box has the keys");
    key_event(a, KUI_KEY_ESCAPE, 0);
    CHECK(!app.address_editing, "Esc: the crumbs again");

    /* The search: typed (here by an agent: it only filters), in memory. */
    r = kui_act_text(ui, view_search_id(), "plan", 4, KUI_SOURCE_AGENT, 7);
    step(a);
    CHECK(r == 0 && app.list.count == 1 && strcmp(item_name(&app.list, &app.list.items[0]),
                                                    "plan.md") == 0,
          "searching \"plan\" leaves plan.md: %s, %u", error_name(r),
          (unsigned)app.list.count);
    kui_act_text(ui, view_search_id(), "", 0, KUI_SOURCE_PERSON, 0);
    step(a);
    CHECK(app.list.count == 12, "an empty search shows everything again");

    /* The icon view (Ctrl+2) and back (Ctrl+1). */
    kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    key_event(a, '2', KUI_MOD_CTRL);
    CHECK(app.icons, "Ctrl+2: icons");
    key_event(a, '1', KUI_MOD_CTRL);
    CHECK(!app.icons, "Ctrl+1: the list");

    /* A place in the sidebar: the Computer page, its cards. */
    int drives = -1;
    for (int i = 0; i < app.place_count; i++)
        if (app.places[i].kind == PLACE_DRIVES)
            drives = i;
    CHECK(drives >= 0 && click(a, view_place_id(drives), 0) && app.mode == MODE_COMPUTER,
          "the Drives heading opens the Computer page");
    /* Recent, then Back (the mouse's side button, as a key): the
     * Computer page again. (Pages only: alice's home isn't on the disk.) */
    int recent = -1;
    for (int i = 0; i < app.place_count; i++)
        if (app.places[i].kind == PLACE_RECENT)
            recent = i;
    CHECK(recent >= 0 && click(a, view_place_id(recent), 0) && app.mode == MODE_RECENT,
          "Recent opens");
    key_event(a, KUI_KEY_BACK, 0);
    STEP_UNTIL(a, !load_pending());
    CHECK(app.mode == MODE_COMPUTER, "Back: the Computer page again (%d)", (int)app.mode);
    key_event(a, KUI_KEY_FORWARD, 0);
    STEP_UNTIL(a, !load_pending());
    CHECK(app.mode == MODE_RECENT, "Forward: Recent again (%d)", (int)app.mode);
    files_scene_close(a);
}

/* On a real folder: an agent makes a folder; the person renames and
 * deletes for good, past the question an agent can't answer. */
/* command.c's runner (command.h can't be included next to files.h: the
 * two share the tag name "command"). */
int command_run_capture(const char *const *argv, size_t argc, char *output, size_t size);

/* K551: the other views of `files --json` - the Trash with each item's
 * origin, Starred and Recent (from a settings folder of the test's own),
 * a search of a tree - and the refusals of wrong calls. Keys are only
 * added: the plain folder view says "view":"folder" and keeps the rest. */
static void test_json_views(void)
{
    static char out[16384];
    struct op_report r;
    report_init(&r);
    char trash[FILE_PATH_MAX];
    strlcpy(trash, at("json-trash"), sizeof trash);
    bool made = dir_create(at("jv")) == 0 && dir_create(at("jv/deep")) == 0 &&
                dir_create(at("jv/deep/er")) == 0 &&
                write_file(at("jv/Report one.txt"), "12345", 5) == 0 &&
                write_file(at("jv/deep/er/old report.md"), "x", 1) == 0 &&
                write_file(at("jv/deep/other.txt"), "y", 1) == 0 &&
                write_file(at("jv/gone.txt"), "bye", 3) == 0;
    CHECK(made, "make the JSON views' folders");
    if (!made)
        return;

    /* The Trash: each item with the path it came from. */
    char gone[FILE_PATH_MAX];
    strlcpy(gone, at("jv/gone.txt"), sizeof gone);
    CHECK(trash_put(trash, gone, NULL, 0, &r, NULL) == 0, "trash a file for the JSON");
    const char *tr[] = { "files", "--json", "--trash", trash };
    int code = command_run_capture(tr, 4, out, sizeof out);
    char want[FILE_PATH_MAX + 32];
    snprintf(want, sizeof want, "\"origin\":\"%s\"", gone);
    CHECK(code == 0 && strstr(out, "\"view\":\"trash\"") != NULL &&
          strstr(out, "{\"name\":\"gone.txt\",\"kind\":\"text\"") != NULL &&
          strstr(out, want) != NULL && strstr(out, "\"files\":1,") != NULL,
          "the Trash with its origin: %d %s", code, out);
    /* A damaged note: origin null, the item still listed. */
    char info[FILE_PATH_MAX];
    snprintf(info, sizeof info, "%s/info/gone.txt.trashinfo", trash);
    CHECK(write_file(info, "[Trash Info]\nPath=nowhere\n", 26) == 0, "damage the note");
    code = command_run_capture(tr, 4, out, sizeof out);
    CHECK(code == 0 && strstr(out, "\"origin\":null") != NULL,
          "a damaged note: origin null: %d %s", code, out);
    /* A Trash folder that isn't there (given by name): an error, said. */
    const char *no_trash[] = { "files", "--json", "--trash", at("no-such-trash") };
    code = command_run_capture(no_trash, 4, out, sizeof out);
    CHECK(code == 1 && strstr(out, "\"ok\":false") != NULL, "a missing Trash: %d %s", code,
          out);

    /* Starred and Recent from a settings folder of our own; Notepad's
     * recent files come after Files' own, and a path that is gone is
     * left out. */
    char conf[FILE_PATH_MAX];
    strlcpy(conf, at("json-settings"), sizeof conf);
    CHECK(dir_create(conf) == 0, "the JSON settings folder");
    char report[FILE_PATH_MAX], deep[FILE_PATH_MAX], other[FILE_PATH_MAX];
    strlcpy(report, at("jv/Report one.txt"), sizeof report);
    strlcpy(deep, at("jv/deep"), sizeof deep);
    strlcpy(other, at("jv/deep/other.txt"), sizeof other);
    struct settings *fs = settings_open_in(conf, "files");
    struct settings *np = settings_open_in(conf, "notepad");
    const char *starred_list[] = { deep, at("jv/never-was.txt") };
    const char *recent_list[] = { report };
    const char *notepad_list[] = { other, report };
    CHECK(fs != NULL && np != NULL &&
          settings_set_list(fs, "starred", "items", starred_list, 2) == 0 &&
          settings_set_list(fs, "recent", "files", recent_list, 1) == 0 &&
          settings_set_list(np, "recent", "files", notepad_list, 2) == 0 &&
          settings_save(fs) == 0 && settings_save(np) == 0, "write the test's lists");
    settings_close(fs);
    settings_close(np);
    const char *st[] = { "files", "--json", "--starred", "--settings", conf };
    code = command_run_capture(st, 5, out, sizeof out);
    snprintf(want, sizeof want, "\"path\":\"%s\"", deep);
    CHECK(code == 0 && strstr(out, "\"view\":\"starred\",\"folder\":null") != NULL &&
          strstr(out, "{\"name\":\"deep\",\"kind\":\"folder\"") != NULL &&
          strstr(out, want) != NULL && strstr(out, "never-was") == NULL &&
          strstr(out, "\"folders\":1,\"files\":0,") != NULL,
          "Starred, a gone path left out: %d %s", code, out);
    const char *rc[] = { "files", "--json", "--recent", "--settings", conf };
    code = command_run_capture(rc, 5, out, sizeof out);
    const char *first = strstr(out, "\"name\":\"Report one.txt\"");
    const char *second = strstr(out, "\"name\":\"other.txt\"");
    CHECK(code == 0 && strstr(out, "\"view\":\"recent\"") != NULL && first != NULL &&
          second != NULL && first < second && strstr(out, "\"files\":2,") != NULL &&
          strstr(first + 1, "\"name\":\"Report one.txt\"") == NULL,
          "Recent: ours, then Notepad's, each once: %d %s", code, out);

    /* A search of the tree: any case, into subfolders, with full paths
     * and the walk's counts. */
    const char *se[] = { "files", "--json", "--search", "REPORT", at("jv") };
    code = command_run_capture(se, 5, out, sizeof out);
    snprintf(want, sizeof want, "\"path\":\"%s\"", at("jv/deep/er/old report.md"));
    CHECK(code == 0 && strstr(out, "\"view\":\"search\"") != NULL &&
          strstr(out, "\"query\":\"REPORT\"") != NULL &&
          strstr(out, "\"name\":\"Report one.txt\"") != NULL && strstr(out, want) != NULL &&
          strstr(out, "other.txt") == NULL && strstr(out, "\"files\":2,") != NULL &&
          strstr(out, "\"searched\":3,\"unreadable\":0,\"truncated\":false") != NULL,
          "search: two matches in three folders: %d %s", code, out);
    const char *se_none[] = { "files", "--json", "--search", "zzz-nothing", at("jv") };
    code = command_run_capture(se_none, 5, out, sizeof out);
    CHECK(code == 0 && strstr(out, "\"items\":[]") != NULL, "search: no match: %d %s", code,
          out);
    const char *se_missing[] = { "files", "--json", "--search", "x", at("jv/not-there") };
    code = command_run_capture(se_missing, 5, out, sizeof out);
    CHECK(code == 1 && strstr(out, "\"errno\":2") != NULL, "search of nothing: %d %s", code,
          out);

    /* The plain view keeps its keys and adds "view". */
    const char *plain[] = { "files", "--json", at("jv") };
    code = command_run_capture(plain, 3, out, sizeof out);
    CHECK(code == 0 && strstr(out, "\"view\":\"folder\",\"folder\":") != NULL &&
          strstr(out, "\"volume\":{") != NULL && strstr(out, "\"path\"") == NULL,
          "the folder view: %d %s", code, out);

    /* Wrong calls: refused, the JSON says so. */
    static const char *const wrong[][6] = {
        { "files", "--json", "--trash", "--recent" },
        { "files", "--json", "--search" },
        { "files", "--json", "--settings", "/config" },
        { "files", "--json", "--recent", "/tmp" },
        { "files", "--json", "--bogus" },
    };
    static const size_t wrong_argc[] = { 4, 3, 4, 4, 3 };
    for (size_t i = 0; i < sizeof wrong_argc / sizeof wrong_argc[0]; i++) {
        code = command_run_capture(wrong[i], wrong_argc[i], out, sizeof out);
        CHECK(code == 2 && strstr(out, "\"ok\":false") != NULL, "wrong call %lu refused: %d %s",
              (unsigned long)i, code, out);
    }
}

/* `files --json`: what an agent reads instead of the window. Run as a
 * program (as an agent would), its output captured: the folder's items
 * with hostile names escaped, a missing folder said, wrong calls refused. */
static void test_json(void)
{
    bool made = dir_create(at("json")) == 0 && dir_create(at("json/sub")) == 0 &&
                write_file(at("json/plain.txt"), "hello", 5) == 0;
    CHECK(made, "make the JSON folder");
    if (!made)
        return;
    /* A name with a quote, a backslash and a tab (ramfs takes them; the
     * window refuses to make such names, a disk can still hold them). */
    bool odd = write_file(at("json/q\"\\\t.txt"), "x", 1) == 0;
    static char out[16384];
    const char *argv[] = { "files", "--json", at("json") };
    int code = command_run_capture(argv, 3, out, sizeof out);
    CHECK(code == 0, "files --json exits 0: %d (%s)", code, out);
    CHECK(strstr(out, "\"command\":\"files\"") != NULL && strstr(out, "\"ok\":true") != NULL,
          "it is the command contract's JSON: %s", out);
    CHECK(strstr(out, "{\"name\":\"plain.txt\",\"kind\":\"text\"") != NULL &&
          strstr(out, "\"size\":5") != NULL, "a file with its kind and size: %s", out);
    CHECK(strstr(out, "{\"name\":\"sub\",\"kind\":\"folder\"") != NULL,
          "a folder: %s", out);
    CHECK(strstr(out, "\"folders\":1,\"files\":") != NULL && strstr(out, "\"truncated\":false"),
          "the counts: %s", out);
    if (odd)
        CHECK(strstr(out, "\"name\":\"q\\\"\\\\\\t.txt\"") != NULL,
              "a hostile name comes escaped: %s", out);
    /* Bytes that aren't UTF-8 in a name (a disk can hold any): each one
     * \ufffd, so the JSON stays valid. */
    if (write_file(at("json/bad\xff\xc0\x80.txt"), "x", 1) == 0) {
        code = command_run_capture(argv, 3, out, sizeof out);
        CHECK(code == 0 && strstr(out, "\"name\":\"bad\\ufffd\\ufffd\\ufffd.txt\"") != NULL,
              "a name with invalid UTF-8 comes as \\ufffd: %s", out);
    }
    const char *missing[] = { "files", "--json", at("json/not-there") };
    code = command_run_capture(missing, 3, out, sizeof out);
    CHECK(code == 1 && strstr(out, "\"ok\":false") != NULL && strstr(out, "\"errno\":2"),
          "a missing folder is said: %d %s", code, out);
    const char *two[] = { "files", "--json", "/", "/tmp" };
    code = command_run_capture(two, 4, out, sizeof out);
    CHECK(code == 2, "two folders are a wrong call: %d %s", code, out);
    const char *help[] = { "files", "--help" };
    code = command_run_capture(help, 2, out, sizeof out);
    CHECK(code == 0 && strstr(out, "files --json [FOLDER]") != NULL, "--help: %d %s", code, out);
    CHECK(strstr(out, "--trash") != NULL && strstr(out, "--search") != NULL,
          "--help names the other views: %s", out);
    test_json_views();
}

static void test_window_files(void)
{
    bool made = dir_create(at("win")) == 0 && write_file(at("win/a.txt"), "a", 1) == 0 &&
                write_file(at("win/b.txt"), "bb", 2) == 0;
    CHECK(made, "make the window's folder");
    if (!made)
        return;
    /* A Trash of its own (transferk's, --trash): whoever runs the test may
     * have no home, and a person's Trash is left alone. */
    bool trash = (dir_create(tk_trash) == 0 || exists(tk_trash)) &&
                 trash_prepare(tk_trash) == 0;
    CHECK(trash, "make the window's Trash");
    files_use_trash(tk_trash);
    kui_app *a = NULL;
    int r = files_headless_open(at("win"), &a);
    CHECK(r == 0, "open the window on %s: %s", at("win"), error_name(r));
    if (r < 0) {
        files_use_trash(NULL);
        return;
    }
    kui_ui *ui = kui_app_ui(a);
    STEP_UNTIL(a, !load_pending() && app.list.count == 2);
    CHECK(strcmp(app.list.path, at("win")) == 0 && app.list.count == 2,
          "the folder was read by a task: %s, %u", app.list.path, (unsigned)app.list.count);

    /* An agent: New folder, its name typed, OK. */
    r = kui_act(ui, view_command_id(CMD_NEW_FOLDER), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    step(a);
    CHECK(r == 0 && dialog_open(), "an agent's New folder asks the name: %s", error_name(r));
    r = kui_act_text(ui, dialog_field_id(), "made-by-agent", 13, KUI_SOURCE_AGENT, 7);
    step(a);
    r = r < 0 ? r : kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    STEP_UNTIL(a, !load_pending() && app.list.count == 3);
    CHECK(r == 0 && exists(at("win/made-by-agent")) && app.selected == 1 &&
          strcmp(focused_name(), "made-by-agent") == 0,
          "the agent's folder is there, selected: %s, %s", error_name(r), focused_name());

    /* F2: the person renames b.txt to c.txt. */
    click(a, view_item_id(index_of("b.txt")), 0);
    kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    key_event(a, KUI_KEY_F2, 0);
    CHECK(dialog_open(), "F2 asks the new name");
    kui_act_text(ui, dialog_field_id(), "c.txt", 5, KUI_SOURCE_PERSON, 0);
    step(a);
    kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    STEP_UNTIL(a, !load_pending() && index_of("c.txt") >= 0);
    CHECK(exists(at("win/c.txt")) && !exists(at("win/b.txt")) &&
          strcmp(focused_name(), "c.txt") == 0, "renamed to c.txt: %s", focused_name());

    /* Shift+Delete: counted (a task), then asked. The agent can't say yes. */
    click(a, view_item_id(index_of("a.txt")), 0);
    kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    key_event(a, KUI_KEY_DELETE, KUI_MOD_SHIFT);
    STEP_UNTIL(a, dialog_open());
    CHECK(dialog_open() && strstr(dialog_text(), "a.txt") != NULL,
          "Shift+Delete asks: %s", dialog_open() ? dialog_text() : "(no box)");
    r = kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    step(a);
    CHECK(r == -EACCES && dialog_open() && exists(at("win/a.txt")),
          "an agent can't answer Delete: %s (%s)", error_name(r), kui_refusal(ui));
    /* Nor reach the window behind the question: a Paste queued there would
     * run once the box closes, wherever the window is by then. */
    r = kui_act(ui, view_command_id(CMD_PASTE), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    CHECK(r == -EACCES && strstr(kui_refusal(ui), "behind an open dialog") != NULL,
          "an agent's Paste behind the question is refused: %s (%s)", error_name(r),
          kui_refusal(ui));
    r = kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    STEP_UNTIL(a, !job_running() && !load_pending() && index_of("a.txt") < 0);
    CHECK(r == 0 && !exists(at("win/a.txt")) && app.list.count == 2,
          "the person's Delete removed a.txt: %s, %u left", error_name(r),
          (unsigned)app.list.count);

    /* An agent's Delete key does nothing: it is the person's command. */
    click(a, view_item_id(index_of("c.txt")), 0);
    r = kui_act(ui, view_command_id(CMD_DELETE), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    step(a);
    CHECK(r == -EACCES && !dialog_open() && exists(at("win/c.txt")),
          "an agent's Delete for good is refused: %s", error_name(r));

    /* While Delete's count runs (its answer not yet handled), other Trash
     * work waits: Move to Trash, Empty Trash, Undo and a drop on the
     * Trash are refused, said, and the count's question still names what
     * it counted (they used to free the paths the count was reading). */
    click(a, view_item_id(index_of("c.txt")), 0);
    kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    {
        struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN,
                               .key = KUI_KEY_DELETE, .modifiers = KUI_MOD_SHIFT };
        kui_app_event(a, &e);           /* no step: the count's message waits */
    }
    CHECK(count_pending(), "Shift+Delete started the count");
    command_run(CMD_TRASH);
    CHECK(exists(at("win/c.txt")) && !job_running() && strstr(app.status, "counting") != NULL,
          "Move to Trash waits for the count: %s", app.status);
    command_run(CMD_EMPTY_TRASH);
    CHECK(!dialog_open(), "Empty Trash waits for the count");
    command_run(CMD_UNDO);
    CHECK(undo_label() != NULL && strcmp(undo_label(), "Undo rename") == 0 &&
          exists(at("win/c.txt")), "Undo waits for the count");
    long trash_place = -1;
    for (int k = 0; k < app.place_count; k++)
        if (app.places[k].kind == PLACE_TRASH)
            trash_place = k;
    struct gfx_rect tr;
    if (trash_place >= 0 && kui_rect_of(ui, view_place_id((int)trash_place), &tr)) {
        char c_path[FILE_PATH_MAX];
        strlcpy(c_path, at("win/c.txt"), sizeof c_path);
        const char *dropped[1] = { c_path };
        struct wm_drag_info d = { .id = 77, .x = tr.x + tr.w / 2, .y = tr.y + tr.h / 2,
                                  .actions = DROP_COPY | DROP_MOVE, .action = DROP_MOVE,
                                  .count = 1, .paths = dropped };
        struct kui_msg m = { .what = KUI_WHAT_DROP, .last = KUI_DROP_DROP, .value = 77,
                             .raw = &d, .raw_size = sizeof d };
        drop_message(&m);
        CHECK(exists(c_path) && !dialog_open() && !job_running(),
              "a drop on the Trash waits for the count");
    } else {
        CHECK(false, "the Trash place is shown (%ld)", trash_place);
    }
    STEP_UNTIL(a, dialog_open());
    CHECK(dialog_open() && strstr(dialog_text(), "c.txt") != NULL,
          "the count's question still names c.txt: %s", dialog_open() ? dialog_text() : "");
    kui_act(ui, dialog_button_id(1), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    STEP_UNTIL(a, !dialog_open());
    CHECK(!dialog_open() && exists(at("win/c.txt")), "Cancel keeps c.txt");

    /* Undo (Ctrl+Z), newest first. The rename: an agent may undo it. */
    CHECK(undo_label() != NULL && strcmp(undo_label(), "Undo rename") == 0,
          "the menu offers: %s", undo_label() != NULL ? undo_label() : "(nothing)");
    r = kui_act(ui, view_command_id(CMD_UNDO), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    STEP_UNTIL(a, !load_pending() && index_of("b.txt") >= 0);
    CHECK(r == 0 && exists(at("win/b.txt")) && !exists(at("win/c.txt")),
          "an agent's Undo renamed c.txt back to b.txt: %s", error_name(r));
    /* Redo (Ctrl+Y) would do it again (K550). */
    CHECK(redo_label() != NULL && strcmp(redo_label(), "Redo rename") == 0 &&
          command_enabled(CMD_REDO) && !command_person_only(CMD_REDO),
          "then Redo offers: %s", redo_label() != NULL ? redo_label() : "(nothing)");
    /* Next, the agent's new folder: undoing it moves it to the Trash - the
     * person's, as Move to Trash is. */
    CHECK(undo_label() != NULL && strcmp(undo_label(), "Undo new item") == 0,
          "then: %s", undo_label() != NULL ? undo_label() : "(nothing)");
    r = kui_act(ui, view_command_id(CMD_UNDO), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    step(a);
    CHECK(r == -EACCES && exists(at("win/made-by-agent")),
          "an agent can't undo by moving to the Trash: %s (%s)", error_name(r),
          kui_refusal(ui));
    CHECK(strcmp(app.trash, tk_trash) == 0, "the window uses the test's Trash: %s",
          app.trash);
    {
        click(a, view_item_id(index_of("b.txt")), 0);
        kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
        key_event(a, 'z', KUI_MOD_CTRL);
        STEP_UNTIL(a, !job_running() && !load_pending() && index_of("made-by-agent") < 0);
        CHECK(!exists(at("win/made-by-agent")) && undo_label() == NULL,
              "the person's Ctrl+Z moved the new folder to the Trash; nothing more to undo");
        CHECK(redo_label() != NULL && strcmp(redo_label(), "Redo new item") == 0,
              "Redo would restore the new folder: %s",
              redo_label() != NULL ? redo_label() : "(nothing)");
        /* Delete (to the Trash), then the agent's Undo restores it. */
        click(a, view_item_id(index_of("b.txt")), 0);
        kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
        key_event(a, KUI_KEY_DELETE, 0);
        STEP_UNTIL(a, !job_running() && !load_pending() && index_of("b.txt") < 0);
        CHECK(!exists(at("win/b.txt")) && undo_label() != NULL &&
              strcmp(undo_label(), "Undo move to Trash") == 0, "Delete moved b.txt to the Trash");
        CHECK(redo_label() == NULL && !command_enabled(CMD_REDO),
              "a new change empties Redo: %s", redo_label() != NULL ? redo_label() : "");
        r = kui_act(ui, view_command_id(CMD_UNDO), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
        STEP_UNTIL(a, !job_running() && !load_pending() && index_of("b.txt") >= 0);
        CHECK(r == 0 && exists(at("win/b.txt")), "an agent's Undo restored b.txt: %s",
              error_name(r));
        /* Redo moves it to the Trash again: the person's, as Delete is. */
        CHECK(redo_label() != NULL && strcmp(redo_label(), "Redo move to Trash") == 0 &&
              command_person_only(CMD_REDO), "Redo offers: %s",
              redo_label() != NULL ? redo_label() : "(nothing)");
        r = kui_act(ui, view_command_id(CMD_REDO), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
        step(a);
        CHECK(r == -EACCES && exists(at("win/b.txt")),
              "an agent can't redo a move to the Trash: %s", error_name(r));
        click(a, view_item_id(index_of("b.txt")), 0);
        kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
        key_event(a, 'y', KUI_MOD_CTRL);
        STEP_UNTIL(a, !job_running() && !load_pending() && index_of("b.txt") < 0);
        CHECK(!exists(at("win/b.txt")) && undo_label() != NULL &&
              strcmp(undo_label(), "Undo move to Trash") == 0 && redo_label() == NULL,
              "the person's Ctrl+Y moved b.txt to the Trash again: %s / %s",
              undo_label() != NULL ? undo_label() : "-", redo_label() != NULL ? redo_label()
                                                                              : "-");
        r = kui_act(ui, view_command_id(CMD_UNDO), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
        STEP_UNTIL(a, !job_running() && !load_pending() && index_of("b.txt") >= 0);
        CHECK(r == 0 && exists(at("win/b.txt")), "and Undo restored it once more: %s",
              error_name(r));
    }

    /* A move into sub (as a drop does), then an agent's Undo: back where
     * it was, under its old name. A copy's Undo is the person's. */
    char sub[FILE_PATH_MAX], b_path[FILE_PATH_MAX];
    strlcpy(sub, at("win/sub"), sizeof sub);
    strlcpy(b_path, at("win/b.txt"), sizeof b_path);
    CHECK(dir_create(sub) == 0, "make win/sub");
    const char *moved[1] = { b_path };
    files_transfer_paths(moved, 1, sub, true);
    STEP_UNTIL(a, !job_running() && !exists(b_path));
    CHECK(exists(at("win/sub/b.txt")) && !exists(b_path) && undo_label() != NULL &&
          strcmp(undo_label(), "Undo move") == 0, "b.txt moved into sub: %s",
          undo_label() != NULL ? undo_label() : "(no undo)");
    r = kui_act(ui, view_command_id(CMD_UNDO), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    STEP_UNTIL(a, !job_running() && exists(b_path));
    CHECK(r == 0 && exists(b_path) && !exists(at("win/sub/b.txt")),
          "an agent's Undo moved it back: %s", error_name(r));
    files_transfer_paths(moved, 1, sub, false);
    STEP_UNTIL(a, !job_running() && exists(at("win/sub/b.txt")));
    CHECK(undo_label() != NULL && strcmp(undo_label(), "Undo copy") == 0 &&
          kui_act(ui, view_command_id(CMD_UNDO), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) ==
              -EACCES && exists(at("win/sub/b.txt")),
          "an agent can't undo a copy (it moves the copy to the Trash)");
    /* The copy is replaced by another file of the same name: the
     * person's Ctrl+Z must not move THAT to the Trash. */
    struct op_report gone;
    report_init(&gone);
    CHECK(delete_tree(at("win/sub/b.txt"), &gone, NULL) == 0 &&
          write_file(at("win/sub/b.txt"), "someone else's", 14) == 0,
          "replace the copy with another file");
    kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    key_event(a, 'z', KUI_MOD_CTRL);
    STEP_UNTIL(a, dialog_open());
    CHECK(dialog_open() && strstr(dialog_text(), "can't be undone") != NULL &&
          exists(at("win/sub/b.txt")) && !job_running(),
          "Undo refuses a file that isn't the copy: %s", dialog_open() ? dialog_text() : "");
    kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    STEP_UNTIL(a, !dialog_open() && !load_pending());
    CHECK(undo_label() == NULL || strcmp(undo_label(), "Undo copy") != 0,
          "the stale record is dropped");

    /* A move whose items came from two folders (as from Recent or
     * Starred) is offered for Undo too: each goes back into its own
     * folder; Redo moves them again (K550). */
    {
        char m1[FILE_PATH_MAX], m2[FILE_PATH_MAX], other[FILE_PATH_MAX];
        strlcpy(m1, at("win/m1.txt"), sizeof m1);
        strlcpy(other, at("win/other"), sizeof other);
        strlcpy(m2, at("win/other/m2.txt"), sizeof m2);
        CHECK(dir_create(other) == 0 && write_file(m1, "one", 3) == 0 &&
              write_file(m2, "two", 3) == 0, "make m1.txt and other/m2.txt");
        const char *two[2] = { m1, m2 };
        files_transfer_paths(two, 2, sub, true);
        STEP_UNTIL(a, !job_running() && !exists(m1) && !exists(m2));
        CHECK(exists(at("win/sub/m1.txt")) && exists(at("win/sub/m2.txt")) &&
              undo_label() != NULL && strcmp(undo_label(), "Undo move") == 0,
              "a move from two folders can be undone: %s",
              undo_label() != NULL ? undo_label() : "(no undo)");
        r = kui_act(ui, view_command_id(CMD_UNDO), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
        STEP_UNTIL(a, !job_running() && exists(m1) && exists(m2));
        CHECK(r == 0 && exists(m1) && exists(m2) && !exists(at("win/sub/m1.txt")) &&
              !exists(at("win/sub/m2.txt")), "Undo put each back into its own folder: %s",
              error_name(r));
        CHECK(redo_label() != NULL && strcmp(redo_label(), "Redo move") == 0 &&
              !command_person_only(CMD_REDO), "then Redo offers: %s",
              redo_label() != NULL ? redo_label() : "(nothing)");
        r = kui_act(ui, view_command_id(CMD_REDO), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
        STEP_UNTIL(a, !job_running() && !exists(m1) && !exists(m2));
        CHECK(r == 0 && exists(at("win/sub/m1.txt")) && exists(at("win/sub/m2.txt")) &&
              redo_label() == NULL && undo_label() != NULL &&
              strcmp(undo_label(), "Undo move") == 0,
              "an agent's Redo moved both again: %s", error_name(r));
        /* And undone again: each still finds its own folder. */
        r = kui_act(ui, view_command_id(CMD_UNDO), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
        STEP_UNTIL(a, !job_running() && exists(m1) && exists(m2));
        CHECK(r == 0 && exists(m1) && exists(m2), "the redone move undone again: %s",
              error_name(r));
    }

    /* K803: Copy m1.txt, select the folder "other", Paste into it (an
     * agent may: the folder is the person's own). Only offered for one
     * folder; the view stays where it is. */
    key_event(a, KUI_KEY_F5, 0);
    STEP_UNTIL(a, !load_pending() && index_of("other") >= 0 && index_of("m1.txt") >= 0);
    click(a, view_item_id(index_of("m1.txt")), 0);
    CHECK(!command_enabled(CMD_PASTE_INTO), "no Paste into for a file");
    command_run(CMD_COPY);
    click(a, view_item_id(index_of("other")), 0);
    CHECK(command_enabled(CMD_PASTE_INTO), "Paste into for the one selected folder");
    r = kui_act(ui, view_command_id(CMD_PASTE_INTO), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    STEP_UNTIL(a, !job_running() && !load_pending() && exists(at("win/other/m1.txt")));
    CHECK(r == 0 && exists(at("win/other/m1.txt")) && exists(at("win/m1.txt")) &&
          strcmp(app.list.path, at("win")) == 0, "pasted into the folder, the view stays: %s",
          error_name(r));
    CHECK(file_delete(at("win/other/m1.txt")) == 0, "the copy removed again");

    /* An agent can't run a program by opening it: not one in /bin, and
     * not an ELF file under a name without a type ("notes": it would run
     * as itself). The person can. (Enter and double-click are the list's
     * ACTIVATE.) */
    static const char elf[16] = "\x7f" "ELF" "\x02\x01\x01";
    CHECK(write_file(at("win/notes"), elf, sizeof elf) == 0, "write a disguised program");
    /* K1458: dressed up as notes.txt it is a text file: opened in Notepad
     * (which says it isn't text), never run - by an agent too. */
    CHECK(write_file(at("win/notes.txt"), elf, sizeof elf) == 0, "write a program as notes.txt");
    key_event(a, KUI_KEY_F5, 0);
    STEP_UNTIL(a, !load_pending() && index_of("notes") >= 0 && index_of("notes.txt") >= 0);
    app.scene_log[0] = '\0';
    r = kui_act_choose(ui, view_list_id(), KUI_WHAT_ACTIVATE, index_of("notes.txt"), 0,
                       KUI_SOURCE_AGENT, 7);
    step(a);
    CHECK(r == 0 && strstr(app.scene_log, "notepad notes.txt;") != NULL &&
          strstr(app.status, "Refused") == NULL,
          "notes.txt holding a program opens as text, never runs: %s, [%s] %s",
          error_name(r), app.scene_log, app.status);
    CHECK(file_delete(at("win/notes.txt")) == 0, "notes.txt removed");
    key_event(a, KUI_KEY_F5, 0);
    STEP_UNTIL(a, !load_pending() && index_of("notes.txt") < 0);
    long disguised = index_of("notes");
    app.scene_log[0] = '\0';
    r = kui_act_choose(ui, view_list_id(), KUI_WHAT_ACTIVATE, disguised, 0, KUI_SOURCE_AGENT,
                       7);
    step(a);
    CHECK(r == 0 && app.scene_log[0] == '\0' &&
          strstr(app.status, "Refused: running the program notes") != NULL,
          "an agent's Enter on a disguised program is refused: %s, [%s] %s", error_name(r),
          app.scene_log, app.status);
    CHECK(command_person_only(CMD_OPEN), "Open is the person's with notes focused");
    r = kui_act_choose(ui, view_list_id(), KUI_WHAT_ACTIVATE, disguised, 0, KUI_SOURCE_PERSON,
                       0);
    step(a);
    CHECK(r == 0 && strstr(app.scene_log, "notes") != NULL,
          "the person's Enter runs it: %s", app.scene_log);
    navigate("/bin", true);
    STEP_UNTIL(a, !load_pending() && strcmp(app.list.path, "/bin") == 0 &&
                  index_of("hello") >= 0);
    app.scene_log[0] = '\0';
    r = kui_act_choose(ui, view_list_id(), KUI_WHAT_ACTIVATE, index_of("hello"), 0,
                       KUI_SOURCE_AGENT, 7);
    step(a);
    CHECK(r == 0 && app.scene_log[0] == '\0' &&
          strstr(app.status, "Refused: running the program hello") != NULL,
          "an agent's Enter on /bin/hello is refused: %s, [%s] %s", error_name(r),
          app.scene_log, app.status);
    navigate(at("win"), true);
    STEP_UNTIL(a, !load_pending() && strcmp(app.list.path, at("win")) == 0);

    /* Open with several selected opens each (K552): files with what suits
     * them, a folder in a new window; the window shown stays put. */
    {
        char mix[FILE_PATH_MAX];
        strlcpy(mix, at("win/mix"), sizeof mix);
        CHECK(dir_create(mix) == 0 && write_file(at("win/mix/o1.txt"), "1", 1) == 0 &&
              write_file(at("win/mix/o2.txt"), "2", 1) == 0 &&
              dir_create(at("win/mix/of")) == 0, "make mix/o1.txt, o2.txt and of/");
        navigate(mix, true);
        STEP_UNTIL(a, !load_pending() && strcmp(app.list.path, mix) == 0 &&
                      app.list.count == 3);
        key_event(a, 'a', KUI_MOD_CTRL);    /* Ctrl+A: the commands drawn with it */
        app.scene_log[0] = '\0';
        CHECK(!command_person_only(CMD_OPEN), "Open of two notes and a folder is an "
              "agent's too");
        r = kui_act(ui, view_command_id(CMD_OPEN), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
        step(a);
        CHECK(r == 0 && strstr(app.scene_log, "o1.txt;") != NULL &&
              strstr(app.scene_log, "o2.txt;") != NULL &&
              strstr(app.scene_log, "files of;") != NULL && strcmp(app.list.path, mix) == 0 &&
              strstr(app.status, "Opened 3 items") != NULL,
              "an agent's Open opened all three: %s (%s) selected %lu box %s: [%s] %s",
              error_name(r), kui_refusal(ui), (unsigned long)app.selected,
              dialog_open() ? dialog_title() : "-", app.scene_log, app.status);

        /* One of them a program (an ELF file named prog, a name without
         * a type): an agent's Open is refused as a whole; the person's
         * runs it with the rest. */
        CHECK(write_file(at("win/mix/prog"), elf, sizeof elf) == 0, "write prog");
        key_event(a, KUI_KEY_F5, 0);
        STEP_UNTIL(a, !load_pending() && index_of("prog") >= 0);
        command_run(CMD_SELECT_ALL);
        app.scene_log[0] = '\0';
        CHECK(command_person_only(CMD_OPEN), "Open is the person's with a program among them");
        app.agent = true;               /* past kui's mark: the gate itself */
        open_selected();
        app.agent = false;
        step(a);
        CHECK(app.scene_log[0] == '\0' && strstr(app.status, "Refused: running programs")
              != NULL, "an agent's Open with a program among them opens nothing: [%s] %s",
              app.scene_log, app.status);
        command_run(CMD_OPEN);
        step(a);
        CHECK(strstr(app.scene_log, "prog;") != NULL &&
              strstr(app.scene_log, "o1.txt;") != NULL, "the person's Open runs it too: [%s]",
              app.scene_log);

        /* More than 15: a question first, the person's to answer. */
        char many[FILE_PATH_MAX];
        strlcpy(many, at("win/many"), sizeof many);
        CHECK(dir_create(many) == 0, "make win/many");
        for (int k = 0; k < 17; k++) {
            char name[32];
            /* n03 without a type: a program swapped in there would run
             * as itself (K1458: a .txt never would). */
            snprintf(name, sizeof name, k == 3 ? "win/many/n%02d" : "win/many/n%02d.txt", k);
            write_file(at(name), "n", 1);
        }
        navigate(many, true);
        STEP_UNTIL(a, !load_pending() && strcmp(app.list.path, many) == 0 &&
                      app.list.count == 17);
        key_event(a, 'a', KUI_MOD_CTRL);
        app.scene_log[0] = '\0';
        r = kui_act(ui, view_command_id(CMD_OPEN), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
        step(a);
        CHECK(r == 0 && dialog_open() && strcmp(dialog_title(), "Open 17 items?") == 0 &&
              app.scene_log[0] == '\0', "opening 17 asks first: %s (%s) %s; %s",
              error_name(r), kui_refusal(ui), dialog_open() ? dialog_title() : "(no box)",
              app.status);
        r = kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
        step(a);
        CHECK(r == -EACCES && dialog_open() && app.scene_log[0] == '\0',
              "an agent can't say yes: %s", error_name(r));
        kui_act(ui, dialog_button_id(1), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        STEP_UNTIL(a, !dialog_open());
        CHECK(!dialog_open() && app.scene_log[0] == '\0', "Cancel opens nothing: [%s]",
              app.scene_log);
        /* An agent's 17, one file swapped for a program while the question
         * is up: the person's yes opens the 16 others, never the program
         * (checked again as it opens, as the asker). */
        app.scene_log[0] = '\0';
        r = kui_act(ui, view_command_id(CMD_OPEN), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
        step(a);
        CHECK(r == 0 && dialog_open() && strcmp(dialog_title(), "Open 17 items?") == 0,
              "the agent's 17 asks: %s", error_name(r));
        CHECK(write_file(at("win/many/n03"), elf, sizeof elf) == 0, "swap n03 for a program");
        r = kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        STEP_UNTIL(a, !dialog_open());
        size_t swapped_opened = 0;
        for (const char *c = app.scene_log; (c = strstr(c, ".txt;")) != NULL; c++)
            swapped_opened++;
        CHECK(r == 0 && strstr(app.scene_log, "n03;") == NULL && swapped_opened == 16 &&
              strstr(app.status, "Opened 16 of 17") != NULL,
              "an agent's list never runs the swapped-in program: %lu [%s] %s",
              (unsigned long)swapped_opened, app.scene_log, app.status);
        CHECK(write_file(at("win/many/n03"), "n", 1) == 0, "n03 a note again");
        app.scene_log[0] = '\0';
        kui_act(ui, view_command_id(CMD_OPEN), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        step(a);
        CHECK(dialog_open() && strcmp(dialog_title(), "Open 17 items?") == 0,
              "the person's Open asks too");
        r = kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        CHECK(r == 0, "the person's yes is taken: %s (%s)", error_name(r), kui_refusal(ui));
        STEP_UNTIL(a, !dialog_open());
        size_t opened = 0;              /* one ';' per file started (n03 has no .txt) */
        for (const char *c = app.scene_log; (c = strchr(c, ';')) != NULL; c++)
            opened++;
        CHECK(opened == 17 && strstr(app.status, "Opened 17 items") != NULL,
              "the person's yes opened all 17: %lu, %s", (unsigned long)opened, app.status);

        /* More than Files keeps track of (64): refused, nothing started. */
        for (int k = 17; k < 66; k++) {
            char name[32];
            snprintf(name, sizeof name, "win/many/n%02d.txt", k);
            write_file(at(name), "n", 1);
        }
        key_event(a, KUI_KEY_F5, 0);
        STEP_UNTIL(a, !load_pending() && app.list.count == 66);
        key_event(a, 'a', KUI_MOD_CTRL);
        app.scene_log[0] = '\0';
        kui_act(ui, view_command_id(CMD_OPEN), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        step(a);
        CHECK(dialog_open() && strcmp(dialog_title(), "Too many to open") == 0 &&
              strstr(dialog_text(), "at most 64") != NULL && app.scene_log[0] == '\0',
              "opening 66 is refused: %s", dialog_open() ? dialog_text() : "(no box)");
        kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        STEP_UNTIL(a, !dialog_open());
    }
    navigate(at("win"), true);
    STEP_UNTIL(a, !load_pending() && strcmp(app.list.path, at("win")) == 0);

    /* A folder changed outside (another program): seen, read again. */
    CHECK(write_file(at("win/outside.txt"), "o", 1) == 0, "write a file from outside");
    STEP_UNTIL(a, index_of("outside.txt") >= 0);
    CHECK(index_of("outside.txt") >= 0, "a file made outside shows up (the folder's watch)");
    files_scene_close(a);
    files_use_trash(NULL);

    struct op_report rep;
    report_init(&rep);
    delete_tree(at("win"), &rep, NULL);
    CHECK(!exists(at("win")), "removed the window's folder");
}

/* ---------------------------------------------- audit 18's findings -- */

static bool holds(const char *path, const char *text);

/* A folder's (or file's) modification time, set to `when` (Unix seconds). */
static int set_modified(const char *path, int64_t when)
{
    struct file_times t;
    memset(&t, 0, sizeof t);
    t.accessed_ns = FILE_TIME_OMIT;
    t.modified = when;
    return (int)syscall5(SYS_FILE_TIMES, FILE_TIMES_SET, (uint64_t)path, (uint64_t)&t, 0, 0);
}

static int64_t unix_now(void)
{
    int64_t now = 0;
    unix_time(&now);
    return now;
}

/* New file: another program makes the name just before Files creates it. */
static void make_theirs(const char *path)
{
    write_file(path, "theirs", 6);
}

/* A selection's random bytes: all 0x00, then all 0x01, ... */
static unsigned random_calls;
static int counting_random(void *out, size_t size)
{
    memset(out, (int)(random_calls++ & 0xff), size);
    return 0;
}

/* The parts without a window: the hidden rule (F14) and Compress's list
 * (F10). */
static void test_audit18_units(void)
{
    /* F14: one rule says "hidden", for the window and for --json. */
    static char names[] = "a.txt\0.dot\0SYS.DAT";
    struct item items[3];
    memset(items, 0, sizeof items);
    items[0].name = 0;
    items[1].name = 6;
    items[2].name = 11;
    items[2].attributes = FILE_ATTR_HIDDEN;
    struct listing l;
    memset(&l, 0, sizeof l);
    l.names = names;
    l.items = items;
    l.count = 3;
    CHECK(!item_is_hidden(&l, &items[0]) && item_is_hidden(&l, &items[1]) &&
          item_is_hidden(&l, &items[2]),
          "hidden: by a leading dot and by the file system's attribute");

    /* F10: the list is made EXCLUSIVE under a random name: a name made
     * first is never written through (another is taken), the list is the
     * person's alone, and a path with a line break is refused. */
    static char paths[2][FILE_PATH_MAX];
    strlcpy(paths[0], "/x/a", FILE_PATH_MAX);
    strlcpy(paths[1], "/x/b", FILE_PATH_MAX);
    char planted[FILE_PATH_MAX], list[FILE_PATH_MAX];
    snprintf(planted, sizeof planted, "%s/kondensar-list-0000000000000000.txt", root);
    CHECK(write_file(planted, "planted", 7) == 0, "plant the first name");
    files_test_random = counting_random;
    random_calls = 0;
    size_t bad = 99;
    int err = compress_list_write(root, paths, 2, &bad, list, sizeof list);
    struct file_info info;
    CHECK(err == 0 && strcmp(list, planted) != 0 && holds(planted, "planted") &&
          holds(list, "/x/a\n/x/b\n") && file_stat(list, &info) == 0 &&
          (info.mode & 077) == 0,
          "the list takes another name, private: %s %s (mode %o)", error_name(err), list,
          (unsigned)info.mode);
    file_delete(list);
    strlcpy(paths[1], "/x/line\nbreak", FILE_PATH_MAX);
    random_calls = 5;
    err = compress_list_write(root, paths, 2, &bad, list, sizeof list);
    char fifth[FILE_PATH_MAX];
    snprintf(fifth, sizeof fifth, "%s/kondensar-list-0505050505050505.txt", root);
    CHECK(err == -EINVAL && bad == 1 && list[0] == '\0' && !exists(fifth),
          "a path with a line break is refused, nothing written: %s %lu", error_name(err),
          (unsigned long)bad);
    files_test_random = NULL;
    file_delete(planted);
}

/*
 * The window on a big folder of files whose names give no type (their
 * bytes decide whether Open runs them, K1458): Ctrl+A doesn't read them
 * on the UI thread (F1), a drag's target is found among the items in
 * sight only (F2), coming back to the window doesn't read the folder
 * again when it didn't change (F3), a change made while a read ran is
 * seen (F4); and in the same window: New file never takes over a file
 * made meanwhile (F11), nothing in the Trash runs (F13). Timings are
 * printed (before/after numbers for the audit).
 */
static void test_window_audit18(void)
{
    enum { BIG = 4000 };
    char big[FILE_PATH_MAX];
    strlcpy(big, at("big18"), sizeof big);
    bool made = dir_create(big) == 0;
    for (int i = 0; i < BIG && made; i++) {
        char name[FILE_PATH_MAX];
        snprintf(name, sizeof name, "%s/n%05d", big, i);
        made = write_file(name, "plain", 5) == 0;
    }
    /* Its time well in the past: no "changed within the second" doubt. */
    made = made && set_modified(big, unix_now() - 100) == 0;
    CHECK(made, "make %d files without a type, the folder's time set back", BIG);
    if (!made)
        return;
    /* The test's Trash (transferk's, --trash), for F13: given before the
     * window opens, as the person's would be. */
    bool trash = (dir_create(tk_trash) == 0 || exists(tk_trash)) &&
                 trash_prepare(tk_trash) == 0;
    files_use_trash(tk_trash);
    kui_app *a = NULL;
    int r = files_headless_open(big, &a);
    CHECK(r == 0, "open the window on %s: %s", big, error_name(r));
    if (r < 0) {
        files_use_trash(NULL);
        return;
    }
    kui_ui *ui = kui_app_ui(a);
    STEP_UNTIL(a, !load_pending() && app.list.count == BIG);
    CHECK(app.list.count == BIG, "the big folder is shown: %u", (unsigned)app.list.count);

    /* F1: Ctrl+A and its frame; every one of them "may run": their bytes
     * are read by a task, Open is the person's until it says none runs. */
    kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    uint64_t t0 = uptime_ms();
    key_event(a, 'a', KUI_MOD_CTRL);
    bool pending = command_person_only(CMD_OPEN);
    uint64_t t_select = uptime_ms() - t0;
    t0 = uptime_ms();
    for (int k = 0; k < 20; k++)
        step(a);
    uint64_t t_frames = uptime_ms() - t0;
    CHECK(app.selected == BIG && pending,
          "Ctrl+A over %d: nothing read on the UI thread, Open the person's meanwhile: %lu "
          "selected", BIG, (unsigned long)app.selected);
    t0 = uptime_ms();
    STEP_UNTIL(a, !command_person_only(CMD_OPEN));
    uint64_t t_task = uptime_ms() - t0;
    CHECK(!command_person_only(CMD_OPEN), "none is a program: Open is an agent's too");
    /* A different selection asks again; one of them a program keeps it
     * the person's. */
    static const char elf[16] = "\x7f" "ELF" "\x02\x01\x01";
    char prog[FILE_PATH_MAX];
    snprintf(prog, sizeof prog, "%s/n%05d", big, BIG / 2);
    CHECK(write_file(prog, elf, sizeof elf) == 0, "one of them a program");
    set_selected(0, false);
    CHECK(command_person_only(CMD_OPEN), "a changed selection: the person's until read");
    uint64_t until = uptime_ms() + 3000;
    while (uptime_ms() < until) {
        sleep_ms(5);
        step(a);
    }
    CHECK(command_person_only(CMD_OPEN), "with a program among them it stays the person's");
    CHECK(write_file(prog, "plain", 5) == 0, "the program a plain file again");
    printf("files selftest: Ctrl+A over %d files without a type: %lu ms to select and draw, "
           "20 frames %lu ms, the bytes read off the UI thread in %lu ms\n", BIG,
           (unsigned long)t_select, (unsigned long)t_frames, (unsigned long)t_task);

    /* F2: a drop's target among the items in sight only. */
    struct gfx_rect item0, list_rect;
    bool rects = kui_rect_of(ui, view_item_id(0), &item0) &&
                 kui_rect_of(ui, view_list_id(), &list_rect);
    struct target hit = view_target_at(ui, item0.x + item0.w / 2, item0.y + item0.h / 2);
    CHECK(rects && hit.kind == TARGET_ITEM && hit.index == 0, "the drop target is item 0: %d %ld",
          hit.kind, hit.index);
    t0 = uptime_ms();
    struct target miss = { TARGET_NONE, 0 };
    for (int k = 0; k < 2000; k++)
        miss = view_target_at(ui, list_rect.x + 1, item0.y + item0.h / 2);  /* the padding */
    uint64_t t_drag = uptime_ms() - t0;
    printf("files selftest: 2000 drag-over lookups over %d items: %lu ms\n", BIG,
           (unsigned long)t_drag);
    CHECK(miss.kind == TARGET_FOLDER && t_drag < 1500,
          "2000 drag-over lookups take %lu ms (the items in sight only)",
          (unsigned long)t_drag);

    /* F3: back to the window after a second: not read again while the
     * folder's time says it didn't change; read again once it did. */
    clear_selection();
    sleep_ms(1100);
    struct kui_msg shown = { .size = sizeof shown, .msg = MSG_SHOWN, .value = 1,
                             .source = KUI_SOURCE_PERSON };
    files_update(a, NULL, &shown, NULL);
    CHECK(!load_pending(), "coming back to an unchanged folder doesn't read it again");
    step(a);
    char later[FILE_PATH_MAX];
    snprintf(later, sizeof later, "%s/later.txt", big);
    CHECK(write_file(later, "l", 1) == 0, "a file made elsewhere");
    files_update(a, NULL, &shown, NULL);
    CHECK(load_pending(), "coming back after a change reads it again");
    STEP_UNTIL(a, !load_pending() && index_of("later.txt") >= 0);
    CHECK(index_of("later.txt") >= 0, "the new file is shown");

    /* F4: a file made while a (long) read runs: the read's own time of the
     * folder - taken before its first entry - is what the watch keeps.
     * The read done by hand; the change "during" it set 50 s back, well
     * past the watch's two-second doubt. */
    CHECK(set_modified(big, unix_now() - 100) == 0, "the folder's time back again");
    static struct folder_read rd;
    memset(&rd, 0, sizeof rd);
    strlcpy(rd.path, big, sizeof rd.path);
    int err = (int)folder_read_work(&rd, NULL);
    char during[FILE_PATH_MAX];
    snprintf(during, sizeof during, "%s/during.txt", big);
    CHECK(err == 0 && rd.time_valid && write_file(during, "d", 1) == 0 &&
          set_modified(big, unix_now() - 50) == 0, "read, then a file made 'during' it: %s",
          error_name(err));
    files_test_install_read(&rd);
    CHECK(folder_changed_outside(), "the change made during the read is seen");
    STEP_UNTIL(a, !load_pending() && index_of("during.txt") >= 0);
    CHECK(index_of("during.txt") >= 0, "and shown after the watch's look");

    /* F11: New file when another program makes the name in that moment:
     * theirs, untouched, not recorded as ours (Undo would trash it). */
    char undo_before[80];
    strlcpy(undo_before, undo_label() != NULL ? undo_label() : "-", sizeof undo_before);
    char race[FILE_PATH_MAX];
    snprintf(race, sizeof race, "%s/race.txt", big);
    command_run(CMD_NEW_FILE);
    step(a);
    CHECK(dialog_open(), "New file asks the name");
    /* (The name's part before ".txt" is selected: typing replaces it.) */
    kui_act_text(ui, dialog_field_id(), "race", 4, KUI_SOURCE_PERSON, 0);
    step(a);
    files_test_before_create = make_theirs;
    kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    step(a);
    files_test_before_create = NULL;
    CHECK(dialog_open() && holds(race, "theirs") &&
          strcmp(undo_label() != NULL ? undo_label() : "-", undo_before) == 0,
          "a file made meanwhile is theirs: the box says so, no undo: %s, %s, race.txt %s",
          dialog_open() ? "open" : "closed", undo_label() != NULL ? undo_label() : "-",
          holds(race, "theirs") ? "theirs" : exists(race) ? "changed" : "missing");
    if (dialog_open())
        kui_act(ui, dialog_button_id(1), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    STEP_UNTIL(a, !dialog_open());

    /* F13: a program in the Trash is never run, the person's Enter
     * neither: "restore it first". */
    char runme[FILE_PATH_MAX], files_dir[FILE_PATH_MAX], trashed[FILE_NAME_MAX] = "";
    snprintf(runme, sizeof runme, "%s/runme", big);
    struct op_report rep;
    report_init(&rep);
    trash = trash && write_file(runme, elf, sizeof elf) == 0 &&
            trash_put(tk_trash, runme, trashed, sizeof trashed, &rep, NULL) == 0 &&
            trash_files_folder(tk_trash, files_dir) == 0;
    CHECK(trash, "a program put in the Trash: %s", trashed);
    if (trash) {
        navigate(files_dir, true);
        STEP_UNTIL(a, !load_pending() && strcmp(app.list.path, files_dir) == 0 &&
                      index_of(trashed) >= 0);
        app.scene_log[0] = '\0';
        r = kui_act_choose(ui, view_list_id(), KUI_WHAT_ACTIVATE, index_of(trashed), 0,
                           KUI_SOURCE_PERSON, 0);
        step(a);
        CHECK(r == 0 && app.in_trash && app.scene_log[0] == '\0' && dialog_open() &&
              strcmp(dialog_title(), "In the Trash") == 0,
              "the person's Enter on a program in the Trash runs nothing: %s [%s] %s",
              error_name(r), app.scene_log, dialog_open() ? dialog_title() : "(no box)");
        if (dialog_open())
            kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        STEP_UNTIL(a, !dialog_open());
        char gone[FILE_PATH_MAX], note18[FILE_PATH_MAX];
        snprintf(gone, sizeof gone, "%s/%s", files_dir, trashed);
        snprintf(note18, sizeof note18, "%s/info/%s.trashinfo", tk_trash, trashed);
        file_delete(gone);
        file_delete(note18);
    }
    files_scene_close(a);
    files_use_trash(NULL);
    report_init(&rep);
    delete_tree(big, &rep, NULL);
    CHECK(!exists(big), "removed the big folder");
}

/* Shortcuts (fileops/shortcut.c): made, named, listed with their
 * target's kind, opened as their target, broken ones said so, hostile
 * ones refused; then in the window: Create shortcut, Enter on one, its
 * rename (the extension kept), and a broken one's "Delete shortcut". */
static void test_shortcuts(void)
{
    bool made = dir_create(at("sc")) == 0 && dir_create(at("sc/Projects")) == 0 &&
                write_file(at("sc/notes.txt"), "n", 1) == 0 && dir_create(at("sc/links")) == 0;
    CHECK(made, "make the shortcut test's folders");
    if (!made)
        return;
    char path[FILE_PATH_MAX], target[FILE_PATH_MAX];
    enum item_kind kind;
    int r = shortcut_create(at("sc/links"), at("sc/Projects"), path, sizeof path);
    CHECK(r == 0 && strcmp(path_name(path), "Projects.kshortcut") == 0,
          "a shortcut named as its target: %s %s", error_name(r), path);
    r = shortcut_create(at("sc/links"), at("sc/Projects"), path, sizeof path);
    CHECK(r == 0 && strcmp(path_name(path), "Projects (2).kshortcut") == 0,
          "a second one: Projects (2): %s %s", error_name(r), path);
    r = shortcut_create(at("sc/links"), at("sc/notes.txt"), path, sizeof path);
    CHECK(r == 0 && strcmp(path_name(path), "notes.txt.kshortcut") == 0,
          "a file's keeps its extension inside: %s", path);
    r = shortcut_resolve(at("sc/links/Projects.kshortcut"), target, &kind);
    CHECK(r == 0 && kind == KIND_FOLDER && strcmp(target, at("sc/Projects")) == 0,
          "it leads to the folder: %s %d %s", error_name(r), (int)kind, target);
    r = shortcut_resolve(at("sc/links/notes.txt.kshortcut"), target, &kind);
    CHECK(r == 0 && kind == KIND_TEXT, "and the other to a text file: %d", (int)kind);
    CHECK(shortcut_create(at("sc/links"), "relative/path", NULL, 0) == -EINVAL &&
          shortcut_create(at("sc/links"), "/tmp/../etc", NULL, 0) == -EINVAL,
          "no relative or .. target is written");

    /* A shortcut of a shortcut opens as a file: never followed. */
    r = shortcut_create(at("sc"), at("sc/links/Projects.kshortcut"), path, sizeof path);
    r = r < 0 ? r : shortcut_resolve(path, target, &kind);
    CHECK(r == 0 && kind == KIND_FILE, "a shortcut to a shortcut is a file: %s %d",
          error_name(r), (int)kind);
    file_delete(path);

    /* Hostile ones, as from a USB stick. */
    static const char dotdot[] = "Kovalen shortcut 1\ntarget=/tmp/../etc\n";
    CHECK(write_file(at("sc/links/evil.kshortcut"), dotdot, sizeof dotdot - 1) == 0 &&
          shortcut_resolve(at("sc/links/evil.kshortcut"), target, &kind) == -EINVAL,
          "a .. target is refused");
    static char big[SHORTCUT_MAX_BYTES + 100];
    memset(big, '\n', sizeof big);
    memcpy(big, "Kovalen shortcut 1\ntarget=/tmp\n", 31);
    CHECK(write_file(at("sc/links/big.kshortcut"), big, sizeof big) == 0 &&
          shortcut_resolve(at("sc/links/big.kshortcut"), target, &kind) == -EFBIG,
          "a file far too big for a shortcut is refused");
    file_delete(at("sc/links/big.kshortcut"));

    /* The listing: kind, the target's kind for the picture, "Shortcut". */
    struct listing l;
    memset(&l, 0, sizeof l);
    r = listing_load(&l, at("sc/links"));
    CHECK(r == 0 && l.count == 4, "the links folder read: %s %u", error_name(r),
          (unsigned)l.count);
    for (size_t i = 0; r == 0 && i < l.count; i++) {
        const struct item *it = &l.items[i];
        const char *name = item_name(&l, it);
        char type[64];
        item_type_text(&l, it, type, sizeof type);
        CHECK(it->kind == KIND_SHORTCUT && strcmp(type, "Shortcut") == 0,
              "%s listed as a shortcut: %d %s", name, (int)it->kind, type);
        enum item_kind want = strncmp(name, "Projects", 8) == 0 ? KIND_FOLDER
                            : strcmp(name, "notes.txt.kshortcut") == 0 ? KIND_TEXT : KIND_COUNT;
        CHECK(item_shortcut_kind(it) == want &&
              item_icon_kind(it) == (want == KIND_COUNT ? KIND_FILE : want),
              "%s shows its target's picture: %d", name, (int)item_shortcut_kind(it));
        CHECK((it->attributes & ~(0xFFu << ITEM_SHORTCUT_SHIFT)) < (1u << 8),
              "%s: the kernel's attributes kept apart", name);
    }
    listing_free(&l);

    /* The target goes: the shortcut is broken, and says where it led. */
    CHECK(file_delete(at("sc/notes.txt")) == 0, "delete the file");
    r = shortcut_resolve(at("sc/links/notes.txt.kshortcut"), target, &kind);
    CHECK(r == -ENOENT && strcmp(target, at("sc/notes.txt")) == 0,
          "a missing target: %s %s", error_name(r), target);

    /* ---- the window ---- */
    bool trash = (dir_create(at("sc-trash")) == 0 || exists(at("sc-trash"))) &&
                 trash_prepare(at("sc-trash")) == 0;
    CHECK(trash, "make the shortcut test's Trash");
    files_use_trash(at("sc-trash"));
    kui_app *a = NULL;
    r = files_headless_open(at("sc"), &a);
    CHECK(r == 0, "open the window on %s: %s", at("sc"), error_name(r));
    if (r < 0) {
        files_use_trash(NULL);
        return;
    }
    kui_ui *ui = kui_app_ui(a);
    STEP_UNTIL(a, !load_pending() && app.list.count == 2);

    /* An agent: Create shortcut on Projects - made here, selected. */
    click(a, view_item_id(index_of("Projects")), 0);
    r = kui_act(ui, view_command_id(CMD_CREATE_SHORTCUT), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    STEP_UNTIL(a, !load_pending() && index_of("Projects.kshortcut") >= 0);
    CHECK(r == 0 && exists(at("sc/Projects.kshortcut")) &&
          strcmp(focused_name(), "Projects.kshortcut") == 0,
          "Create shortcut made it, selected: %s %s", error_name(r), focused_name());
    long i = index_of("Projects.kshortcut");
    CHECK(i >= 0 && item_icon_kind(&app.list.items[i]) == KIND_FOLDER,
          "it shows a folder's picture");

    /* Rename: the box shows "Projects", the extension stays on. */
    kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    key_event(a, KUI_KEY_F2, 0);
    CHECK(dialog_open(), "F2 asks the new name");
    kui_act_text(ui, dialog_field_id(), "Work", 4, KUI_SOURCE_PERSON, 0);
    step(a);
    kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    STEP_UNTIL(a, !load_pending() && index_of("Work.kshortcut") >= 0);
    CHECK(exists(at("sc/Work.kshortcut")) && !exists(at("sc/Projects.kshortcut")),
          "renamed to Work, still a shortcut: %s", focused_name());

    /* Enter on it: the folder it leads to is shown. */
    click(a, view_item_id(index_of("Work.kshortcut")), 0);
    kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    key_event(a, KUI_KEY_ENTER, 0);
    STEP_UNTIL(a, !load_pending() && strcmp(app.list.path, at("sc/Projects")) == 0);
    CHECK(strcmp(app.list.path, at("sc/Projects")) == 0, "Enter showed its target: %s",
          app.list.path);

    /* A broken one: said so, and "Delete shortcut" puts it in the Trash. */
    navigate(at("sc/links"), true);
    STEP_UNTIL(a, !load_pending() && strcmp(app.list.path, at("sc/links")) == 0);
    click(a, view_item_id(index_of("notes.txt.kshortcut")), 0);
    kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    app.scene_log[0] = '\0';
    key_event(a, KUI_KEY_ENTER, 0);
    step(a);
    CHECK(dialog_open() && strcmp(dialog_title(), "Shortcut target missing") == 0 &&
          strstr(dialog_text(), "notes.txt") != NULL && app.scene_log[0] == '\0',
          "a broken shortcut says so, opening nothing: %s",
          dialog_open() ? dialog_text() : "(no box)");
    kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    STEP_UNTIL(a, !job_running() && !load_pending() && index_of("notes.txt.kshortcut") < 0);
    CHECK(!exists(at("sc/links/notes.txt.kshortcut")),
          "Delete shortcut moved it to the Trash");
    /* A hostile one: refused with the reason, nothing opened. */
    click(a, view_item_id(index_of("evil.kshortcut")), 0);
    kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    key_event(a, KUI_KEY_ENTER, 0);
    step(a);
    CHECK(dialog_open() && strcmp(dialog_title(), "Can't open shortcut") == 0 &&
          app.scene_log[0] == '\0', "a bad shortcut is refused: %s",
          dialog_open() ? dialog_title() : "(no box)");
    kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    STEP_UNTIL(a, !dialog_open());
    files_scene_close(a);
    files_use_trash(NULL);

    struct op_report rep;
    report_init(&rep);
    delete_tree(at("sc"), &rep, NULL);
    delete_tree(at("sc-trash"), &rep, NULL);
    CHECK(!exists(at("sc")) && !exists(at("sc-trash")), "removed the shortcut test's folders");
}

/* The Properties window, headless on a real file: the person changes
 * a permission and applies; an agent can read but not change them. */
static void test_properties_window(void)
{
    CHECK(write_file(at("perm.txt"), "x", 1) == 0 && file_chmod(at("perm.txt"), 0644) == 0,
          "make perm.txt (644)");
    kui_app *a = NULL;
    int r = properties_open_headless(at("perm.txt"), &a);
    CHECK(r == 0, "open its Properties headless: %s", error_name(r));
    if (r < 0)
        return;
    kui_ui *ui = kui_app_ui(a);
    struct kui_event none = { .size = sizeof none };
    kui_app_event(a, &none);
    kui_app_frame(a, 460, 600);
    /* Group: Write - bit 4 (0020). */
    r = kui_act(ui, properties_perm_id(4), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    kui_app_event(a, &none);
    kui_app_frame(a, 460, 600);
    CHECK(r == -EACCES && properties_mode() == 0644, "an agent can't tick a box: %s, %o",
          error_name(r), properties_mode());
    r = kui_act(ui, properties_perm_id(4), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    kui_app_event(a, &none);
    kui_app_frame(a, 460, 600);
    CHECK(r == 0 && properties_mode() == 0664, "the person ticks Group write: %o",
          properties_mode());
    r = kui_act(ui, properties_button_id("apply"), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7);
    CHECK(r == -EACCES, "an agent can't press Apply: %s", error_name(r));
    r = kui_act(ui, properties_button_id("apply"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    kui_app_event(a, &none);
    kui_app_frame(a, 460, 600);
    struct file_info info;
    CHECK(r == 0 && file_stat(at("perm.txt"), &info) == 0 && (info.mode & 0777) == 0664 &&
          strcmp(properties_message(), "Saved.") == 0,
          "Apply wrote 664: %s, %o, %s", error_name(r), info.mode & 0777, properties_message());
    kui_app_destroy(a);
    file_delete(at("perm.txt"));

    /* A folder is counted by a task. */
    r = properties_open_headless(root, &a);
    CHECK(r == 0, "open the test folder's Properties: %s", error_name(r));
    if (r < 0)
        return;
    uint64_t until = uptime_ms() + 5000;
    uint64_t now = 1000;
    while (properties_counting() && uptime_ms() < until) {
        sleep_ms(2);
        kui_app_tick(a, now += 20);
        kui_app_event(a, &none);
        kui_app_frame(a, 460, 600);
    }
    uint32_t files = 0, folders = 0;
    properties_counts(&files, &folders);
    CHECK(!properties_counting() && files > 0 && folders > 0,
          "the folder was counted: %u files, %u folders", files, folders);
    kui_app_destroy(a);
}

/* The window drawn headless (scene.c), its pixels hashed: the pictures
 * Files keeps when it moves to kui (TK7). A changed hash is printed with
 * the new number; the picture is looked at (--golden-out) before the
 * number here changes. */
static void test_pictures(void)
{
    static const struct { const char *name; uint64_t expected; } scenes[FILES_SCENE_COUNT] = {
        [FILES_SCENE_LIST]       = { "list", 0xf0092f0e2a8ab2baull },
        [FILES_SCENE_ICONS]      = { "icons", 0xe11dda355967a8b6ull },
        [FILES_SCENE_MENU]       = { "menu", 0x74b9d88041a4f97eull },
        [FILES_SCENE_COMPUTER]   = { "computer", 0x2996e4d523f3ba32ull },
        [FILES_SCENE_PROPERTIES] = { "properties", 0x5ef180534a839166ull },
    };
    for (int i = 0; i < FILES_SCENE_COUNT; i++) {
        struct gfx_surface s;
        int r = files_scene(i, &s);
        CHECK(r == 0, "scene %s: %s", scenes[i].name, error_name(r));
        if (r < 0)
            continue;
        CHECK(golden_check("files", scenes[i].name, &s, scenes[i].expected) == 0,
              "the picture %s", scenes[i].name);
        gfx_surface_free(&s);
    }
}

/* -------------------------------------------- case-only renames (ext4) -- */

/* Does `path` hold exactly `text`? */
static bool holds(const char *path, const char *text)
{
    char buffer[64];
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    long n = file_read(h, buffer, sizeof buffer - 1);
    handle_close(h);
    if (n < 0)
        return false;
    buffer[n] = '\0';
    return strcmp(buffer, text) == 0;
}

/* `files --selftest-case FOLDER`, FOLDER on a volume that tells case apart
 * (the kernel test's ext4): renaming a.txt to "A.txt" while another A.txt
 * exists must be refused (a case-only rename used to skip the check, and
 * ext4's rename replaces the target), and so must undoing X.txt back to
 * x.txt when a new x.txt has appeared. Both files are kept, unchanged. */
int files_selftest_case(const char *folder)
{
    char lower[FILE_PATH_MAX], upper[FILE_PATH_MAX], x[FILE_PATH_MAX], big_x[FILE_PATH_MAX];
    snprintf(lower, sizeof lower, "%s/a.txt", folder);
    snprintf(upper, sizeof upper, "%s/A.txt", folder);
    snprintf(x, sizeof x, "%s/x.txt", folder);
    snprintf(big_x, sizeof big_x, "%s/X.txt", folder);
    CHECK(write_file(lower, "lower", 5) == 0 && write_file(upper, "UPPER", 5) == 0 &&
          write_file(x, "first x", 7) == 0, "make a.txt, A.txt and x.txt in %s", folder);
    CHECK(holds(lower, "lower") && holds(upper, "UPPER"),
          "the volume tells a.txt and A.txt apart");
    kui_app *a = NULL;
    int r = files_headless_open(folder, &a);
    CHECK(r == 0, "open the window on %s: %s", folder, error_name(r));
    if (r == 0) {
        kui_ui *ui = kui_app_ui(a);
        STEP_UNTIL(a, !load_pending() && index_of("x.txt") >= 0);
        /* F2 on a.txt, "A.txt": refused, said in the box. */
        click(a, view_item_id(index_of("a.txt")), 0);
        kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
        key_event(a, KUI_KEY_F2, 0);
        kui_act_text(ui, dialog_field_id(), "A.txt", 5, KUI_SOURCE_PERSON, 0);
        step(a);
        kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        step(a);
        CHECK(dialog_open() && holds(lower, "lower") && holds(upper, "UPPER"),
              "renaming a.txt to A.txt over another A.txt is refused; both kept");
        if (dialog_open())
            kui_act(ui, dialog_button_id(1), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        step(a);
        /* x.txt -> X.txt (free): done. Then a new x.txt; Undo refused. */
        click(a, view_item_id(index_of("x.txt")), 0);
        kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
        key_event(a, KUI_KEY_F2, 0);
        kui_act_text(ui, dialog_field_id(), "X.txt", 5, KUI_SOURCE_PERSON, 0);
        step(a);
        kui_act(ui, dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        STEP_UNTIL(a, !load_pending() && index_of("X.txt") >= 0);
        CHECK(!dialog_open() && holds(big_x, "first x"), "x.txt renamed to X.txt");
        CHECK(write_file(x, "second x", 8) == 0, "a new x.txt appears");
        kui_act(ui, view_list_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
        key_event(a, 'z', KUI_MOD_CTRL);
        CHECK(dialog_open() && holds(big_x, "first x") && holds(x, "second x"),
              "undoing X.txt over the new x.txt is refused; both kept");
        files_scene_close(a);
    }
    file_delete(lower);
    file_delete(upper);
    file_delete(x);
    file_delete(big_x);
    printf("files selftest (case): %d of %d checks failed\n", failures, checks);
    return failures > 100 ? 100 : failures;
}

/*
 * The test's own transferk (TR4): published under a name of the test's,
 * its journals and its Trash in the test's tree, so jobs never touch the
 * person's. Files' jobs go to it (file_jobs_use_service).
 */
static void start_transferk(void)
{
    snprintf(tk_name, sizeof tk_name, "files-selftest-%ld", (long)getpid());
    strlcpy(tk_trash, at("trash"), sizeof tk_trash);
    char config[FILE_PATH_MAX];
    strlcpy(config, at("transferk"), sizeof config);
    const char *argv[] = { "/bin/transferk", "--test-port", tk_name, "--config", config,
                           "--trash", tk_trash };
    tk_pid = spawn("/bin/transferk", argv, 7);
    CHECK(tk_pid > 0, "start a transferk: %s", tk_pid > 0 ? "ok" : error_name((int)tk_pid));
    if (tk_pid <= 0)
        return;
    /* Until it has published its name (a few ms; at most 5 s). */
    uint64_t until = uptime_ms() + 5000;
    for (;;) {
        struct tc_client c;
        int err = tc_connect_name(&c, tk_name);
        if (err == 0) {
            tc_close(&c);
            break;
        }
        if (uptime_ms() >= until) {
            CHECK(false, "transferk answers: %s", error_name(err));
            stop_transferk();
            return;
        }
        sleep_ms(10);
    }
    file_jobs_use_service(tk_name);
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
        start_transferk();
        test_listing();
        test_operations();
        test_many();
        test_virtual();
        test_trash();
        test_trash_drops();
        test_log();
        test_links(NULL);
        test_drops();
        test_jobs();
        test_job_current_name();
        test_json();
        test_window_files();
        test_shortcuts();
        test_properties_window();
        test_audit18_units();
        test_window_audit18();
    }
    test_window_scene();
    test_fit();
    test_volumes();
    test_drives();
    test_pictures();

    /* Clean up, whatever happened (transferk first: it holds a lock in
     * the tree). */
    stop_transferk();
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
