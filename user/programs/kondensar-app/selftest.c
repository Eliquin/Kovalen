/*
 * selftest.c - `kondensar-app --selftest`: the window's logic without the
 * window. The kernel's tests run it (src/proc/kondensar_app_test.c) and
 * expect exit code 0.
 *
 *   - the command line (Files starts us with --extract-here, --extract-to,
 *     --compress and --compress-list), paths and names;
 *   - the tree built from entries: made-up folders, "./", sorting, sizes
 *     added up, which entries a selection stands for;
 *   - the dry run's summary: what would be written, skipped, refused,
 *     what is already there;
 *   - the jobs, for real on the worker thread in /tmp/kondensar-app-
 *     selftest-PID: create, open, dry run (writes nothing), extract, the
 *     "exists" question answered "rename all", cancel, test, a selection.
 * Every check prints what failed; what was made is always removed.
 */
#include "kzapp.h"
#include "golden.h"
#include "gfx/system.h"            /* gfx_surface_alloc */

static int checks, failures;

#define CHECK(condition, ...)                                                \
    do {                                                                     \
        checks++;                                                            \
        if (!(condition)) {                                                  \
            failures++;                                                      \
            printf("kondensar-app selftest: FAILED line %d: %s\n    ",      \
                   __LINE__, #condition);                                    \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
        }                                                                    \
    } while (0)

static char root[FILE_PATH_MAX];

static const char *at(const char *relative)
{
    static char buffers[8][FILE_PATH_MAX];
    static int next;
    char *out = buffers[next++ % 8];
    snprintf(out, FILE_PATH_MAX, "%s/%s", root, relative);
    return out;
}

static bool write_file(const char *path, const void *data, size_t size)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return false;
    long n = size > 0 ? file_write(h, data, size) : 0;
    return handle_close(h) == 0 && n == (long)size;
}

/* The first `size` bytes of a file, '\0'-ended; -1 if unreadable. */
static long read_file(const char *path, char *out, size_t size)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return -1;
    long n = file_read(h, out, size - 1);
    handle_close(h);
    out[n > 0 ? n : 0] = '\0';
    return n;
}

static bool exists(const char *path)
{
    return path_exists(path, NULL);
}

/* Delete a file or a whole tree (deepest first). */
static void remove_tree(const char *path)
{
    struct file_info info;
    if (file_lstat(path, &info) < 0)
        return;
    if (info.type == FILE_TYPE_DIR) {
        int h = file_open(path, FILE_READ | FILE_DIRECTORY);
        if (h >= 0) {
            struct file_entry e;
            /* Read a name, delete it, open again: deleting while reading
             * a folder may skip entries on some file systems. */
            while (dir_read(h, &e) == 1) {
                if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0)
                    continue;
                char child[FILE_PATH_MAX];
                if ((size_t)snprintf(child, sizeof child, "%s/%s", path, e.name) >= sizeof child)
                    continue;
                handle_close(h);
                remove_tree(child);
                h = file_open(path, FILE_READ | FILE_DIRECTORY);
                if (h < 0)
                    break;
            }
            if (h >= 0)
                handle_close(h);
        }
        dir_delete(path);
    } else {
        file_delete(path);
    }
}

/* Does folder `path` hold an entry whose name starts with `prefix`? */
static bool has_entry_starting(const char *path, const char *prefix)
{
    int h = file_open(path, FILE_READ | FILE_DIRECTORY);
    if (h < 0)
        return false;
    struct file_entry e;
    bool found = false;
    while (!found && dir_read(h, &e) == 1)
        found = strncmp(e.name, prefix, strlen(prefix)) == 0;
    handle_close(h);
    return found;
}

static size_t entries_in(const char *path)
{
    int h = file_open(path, FILE_READ | FILE_DIRECTORY);
    if (h < 0)
        return 0;
    struct file_entry e;
    size_t n = 0;
    while (dir_read(h, &e) == 1)
        n += strcmp(e.name, ".") != 0 && strcmp(e.name, "..") != 0;
    handle_close(h);
    return n;
}

/* ------------------------------------------------------ the command line -- */

static int parse(struct start_args *a, char *why, size_t n, const char *const *argv,
                 int argc)
{
    return args_parse(argc, argv, "/home/ana", a, why, n);
}
#define PARSE(a, ...) ({                                                     \
    const char *argv_[] = { "kondensar-app", __VA_ARGS__ };                  \
    parse((a), why, sizeof why, argv_, (int)(sizeof argv_ / sizeof argv_[0])); \
})

static void test_args(void)
{
    struct start_args a;
    char why[160] = "";
    const char *alone[] = { "kondensar-app" };
    CHECK(args_parse(1, alone, "/", &a, why, sizeof why) == 0 && a.mode == START_EMPTY,
          "no arguments: an empty window");
    CHECK(PARSE(&a, "photos.zip") == 0 && a.mode == START_OPEN &&
          strcmp(a.archive, "/home/ana/photos.zip") == 0, "open: %s", a.archive);
    CHECK(PARSE(&a, "--extract-here", "../bob/./c.tar.gz") == 0 &&
          a.mode == START_EXTRACT_HERE && strcmp(a.archive, "/home/bob/c.tar.gz") == 0,
          "extract here: %s", a.archive);
    CHECK(PARSE(&a, "--extract-to", "/a//b/c.zip/") == 0 && a.mode == START_EXTRACT_TO &&
          strcmp(a.archive, "/a/b/c.zip") == 0, "extract to: %s", a.archive);
    CHECK(PARSE(&a, "--compress", "Trip", "/tmp/notes.txt") == 0 &&
          a.mode == START_COMPRESS && a.source_count == 2 &&
          strcmp(a.sources[0], "/home/ana/Trip") == 0 &&
          strcmp(a.sources[1], "/tmp/notes.txt") == 0, "compress: %lu sources",
          (unsigned long)a.source_count);
    args_free(&a);
    CHECK(PARSE(&a, "--compress-list", "list.txt") == 0 && a.mode == START_COMPRESS &&
          strcmp(a.list_file, "/home/ana/list.txt") == 0 && a.source_count == 0,
          "compress list: %s", a.list_file);
    CHECK(PARSE(&a, "--selftest") == 0 && a.mode == START_SELFTEST, "selftest");
    /* Wrong command lines: exit code 2 and a reason. */
    why[0] = '\0';
    CHECK(PARSE(&a, "--compress") == EXIT_USAGE && why[0] != '\0', "compress needs paths");
    CHECK(PARSE(&a, "--extract-here") == EXIT_USAGE, "extract here needs an archive");
    CHECK(PARSE(&a, "--extract-to", "a.zip", "b.zip") == EXIT_USAGE, "one archive");
    CHECK(PARSE(&a, "--no-such-option") == EXIT_USAGE, "unknown option");
    CHECK(PARSE(&a, "a.zip", "b.zip") == EXIT_USAGE, "two archives");
    CHECK(PARSE(&a, "--selftest", "more") == EXIT_USAGE, "selftest takes nothing else");
    CHECK(PARSE(&a, "--selftest", "--golden-out", "pics") == 0 && a.mode == START_SELFTEST &&
          strcmp(a.golden_out, "/home/ana/pics") == 0, "selftest with pictures: %s", a.golden_out);
    CHECK(PARSE(&a, "--selftest", "--golden-out") == EXIT_USAGE, "pictures need a folder");
    CHECK(PARSE(&a, "--extract-here", "") == EXIT_USAGE, "an empty path");
}

static void test_list_file(void)
{
    const char text[] = "Trip\r\n\n/tmp/a b.txt\nsub/../c\n";
    struct start_args a;
    memset(&a, 0, sizeof a);
    CHECK(write_file(at("list.txt"), text, sizeof text - 1), "write the list");
    CHECK(args_read_list(&a, at("list.txt"), "/home/ana") == 0 && a.source_count == 3 &&
          strcmp(a.sources[0], "/home/ana/Trip") == 0 &&
          strcmp(a.sources[1], "/tmp/a b.txt") == 0 && strcmp(a.sources[2], "/home/ana/c") == 0,
          "the list's paths: %lu", (unsigned long)a.source_count);
    args_free(&a);
    CHECK(args_read_list(&a, at("no-such-list.txt"), "/") < 0, "a missing list");
}

/* ------------------------------------------------------------- names -- */

static const char *const taken[] = { "/d/photos", "/d/photos (2)", "/e/x" };

static bool fake_exists(const char *path, void *context)
{
    (void)context;
    for (size_t i = 0; i < sizeof taken / sizeof taken[0]; i++)
        if (strcmp(taken[i], path) == 0)
            return true;
    return false;
}

static void test_names(void)
{
    char out[FILE_PATH_MAX];
    static const struct { const char *in, *stem; } stems[] = {
        { "photos.zip", "photos" }, { "a.TAR.GZ", "a" }, { "a.tgz", "a" }, { "b.tar", "b" },
        { "notes.txt.gz", "notes.txt" }, { "x", "x" }, { ".zip", ".zip" },
    };
    for (size_t i = 0; i < sizeof stems / sizeof stems[0]; i++) {
        archive_stem(stems[i].in, out, sizeof out);
        CHECK(strcmp(out, stems[i].stem) == 0, "stem of %s: %s", stems[i].in, out);
    }
    path_with_format("/a/Trip.zip", KZ_FORMAT_TAR_GZ, out, sizeof out);
    CHECK(strcmp(out, "/a/Trip.tar.gz") == 0, "zip -> tar.gz: %s", out);
    path_with_format("/a/Trip.tar.gz", KZ_FORMAT_ZIP, out, sizeof out);
    CHECK(strcmp(out, "/a/Trip.zip") == 0, "tar.gz -> zip: %s", out);
    path_with_format("/a/Trip", KZ_FORMAT_TAR, out, sizeof out);
    CHECK(strcmp(out, "/a/Trip.tar") == 0, "none -> tar: %s", out);
    path_with_format("/a/notes.txt", KZ_FORMAT_GZIP, out, sizeof out);
    CHECK(strcmp(out, "/a/notes.txt.gz") == 0, "a text file -> gz: %s", out);

    const char *one[] = { "/home/ana/Trip" }, *two[] = { "/home/ana/a.txt", "/x/b" };
    suggest_archive(one, 1, KZ_FORMAT_ZIP, out, sizeof out);
    CHECK(strcmp(out, "/home/ana/Trip.zip") == 0, "one source: %s", out);
    suggest_archive(two, 2, KZ_FORMAT_TAR_GZ, out, sizeof out);
    CHECK(strcmp(out, "/home/ana/Archive.tar.gz") == 0, "two sources: %s", out);
    const char *top[] = { "/x" };
    suggest_archive(top, 1, KZ_FORMAT_ZIP, out, sizeof out);
    CHECK(strcmp(out, "/x.zip") == 0, "at the top: %s", out);

    CHECK(free_path("/d/photos", fake_exists, NULL, out, sizeof out) &&
          strcmp(out, "/d/photos (3)") == 0, "free path: %s", out);
    bool make = true;
    extract_here_target("/d/photos.zip", 1, fake_exists, NULL, out, sizeof out, &make);
    CHECK(strcmp(out, "/d") == 0 && !make, "one thing inside: beside the archive (%s)", out);
    extract_here_target("/d/photos.zip", 5, fake_exists, NULL, out, sizeof out, &make);
    CHECK(strcmp(out, "/d/photos (3)") == 0 && make, "several: a new folder (%s)", out);
    extract_here_target("/e/y.tar.gz", 2, fake_exists, NULL, out, sizeof out, &make);
    CHECK(strcmp(out, "/e/y") == 0 && make, "tar.gz's stem: %s", out);

    CHECK(path_absolute("/a/b", "../../../c/./d//", out, sizeof out) &&
          strcmp(out, "/c/d") == 0, "path_absolute: %s", out);
    CHECK(path_absolute("/", "/", out, sizeof out) && strcmp(out, "/") == 0, "root");
    CHECK(!path_absolute("/", "", out, sizeof out), "empty");
    path_folder("/a/b.zip", out, sizeof out);
    CHECK(strcmp(out, "/a") == 0 && strcmp(path_last("/a/b.zip"), "b.zip") == 0, "folder");
    path_folder("/b.zip", out, sizeof out);
    CHECK(strcmp(out, "/") == 0, "folder at the top: %s", out);

    format_size(0, out, sizeof out);
    CHECK(strcmp(out, "0 B") == 0, "0: %s", out);
    format_size(1536, out, sizeof out);
    CHECK(strcmp(out, "1.5 KB") == 0, "1536: %s", out);
    format_size(12ull << 20, out, sizeof out);
    CHECK(strcmp(out, "12.0 MB") == 0, "12 MB: %s", out);
    CHECK(strcmp(status_title(KZ_ERR_CORRUPT), "Damaged archive") == 0 &&
          status_title(12345)[0] != '\0', "titles");
}

/* ------------------------------------------------------------- the tree -- */

static struct kz_entry made[8];
static const struct kz_entry *made_list[8];

static size_t make_entries(void)
{
    static const struct { const char *name; enum kz_entry_type type; uint64_t size, packed;
                          uint32_t flags; } e[] = {
        { "b.txt", KZ_ENTRY_FILE, 10, 5, 0 },
        { "a", KZ_ENTRY_FOLDER, 0, 0, 0 },
        { "a/z.txt", KZ_ENTRY_FILE, 100, 50, 0 },
        { "a/sub/deep.txt", KZ_ENTRY_FILE, 1000, 400, 0 },
        { "./c/x.bin", KZ_ENTRY_FILE, 7, 7, 0 },
        { "A.txt", KZ_ENTRY_FILE, 1, 1, 0 },
        { "a/link", KZ_ENTRY_SYMLINK, 0, 0, 0 },
        { "../evil", KZ_ENTRY_FILE, 3, 3, KZ_ENTRY_UNSAFE },
    };
    for (size_t i = 0; i < 8; i++) {
        memset(&made[i], 0, sizeof made[i]);
        made[i].name = e[i].name;
        made[i].type = e[i].type;
        made[i].size = e[i].size;
        made[i].compressed = e[i].packed;
        made[i].flags = e[i].flags;
        made_list[i] = &made[i];
    }
    return 8;
}

/* The row names, joined by ','. */
static const char *rows_text(const struct tree *t)
{
    static char text[512];
    size_t at_ = 0;
    text[0] = '\0';
    for (size_t r = 0; r < t->row_count && at_ + 64 < sizeof text; r++) {
        const struct tree_node *nd = &t->nodes[t->rows[r]];
        at_ += (size_t)snprintf(text + at_, sizeof text - at_, "%s%.*s", r ? "," : "",
                                (int)nd->name_length, nd->name);
    }
    return text;
}

static int32_t find_node(const struct tree *t, const char *name)
{
    for (size_t k = 1; k < t->count; k++)
        if (t->nodes[k].name_length == strlen(name) &&
            memcmp(t->nodes[k].name, name, t->nodes[k].name_length) == 0)
            return (int32_t)k;
    return -1;
}

static void test_tree(void)
{
    size_t n = make_entries();
    struct tree t;
    CHECK(tree_build(&t, made_list, n) == 0, "build");
    /* Folders first (a, c, ..), then files ignoring case (A.txt, b.txt). */
    CHECK(tree_top_count(&t) == 5, "top: %lu", (unsigned long)tree_top_count(&t));
    CHECK(strcmp(rows_text(&t), "..,a,c,A.txt,b.txt") == 0, "rows: %s", rows_text(&t));
    int32_t a = find_node(&t, "a"), sub = find_node(&t, "sub"), c = find_node(&t, "c");
    int32_t evil = find_node(&t, "..");
    CHECK(a > 0 && sub > 0 && c > 0 && evil > 0, "the folders are there");
    if (a <= 0 || sub <= 0 || c <= 0 || evil <= 0) {
        tree_free(&t);
        return;
    }
    CHECK(t.nodes[a].entry == 1 && t.nodes[sub].entry == -1 && t.nodes[c].entry == -1,
          "listed and made-up folders");
    CHECK(t.nodes[a].size == 1100 && t.nodes[a].packed == 450 && t.nodes[a].files == 2,
          "a's sizes: %lu %lu %lu", (unsigned long)t.nodes[a].size,
          (unsigned long)t.nodes[a].packed, (unsigned long)t.nodes[a].files);
    CHECK(t.files == 6 && t.size == 1121 && t.folders == 4, "totals: %lu files, %lu bytes, %lu "
          "folders", (unsigned long)t.files, (unsigned long)t.size, (unsigned long)t.folders);
    CHECK(t.nodes[evil].flags & KZ_ENTRY_UNSAFE, "an unsafe name marks its folder");
    CHECK(t.nodes[sub].depth == 1 && t.nodes[a].depth == 0, "depths");
    t.nodes[a].expanded = true;
    CHECK(tree_flatten(&t) == 0 && strcmp(rows_text(&t), "..,a,sub,link,z.txt,c,A.txt,b.txt") == 0,
          "expanded: %s", rows_text(&t));
    t.nodes[sub].expanded = true;
    CHECK(tree_flatten(&t) == 0 &&
          strcmp(rows_text(&t), "..,a,sub,deep.txt,link,z.txt,c,A.txt,b.txt") == 0,
          "deeper: %s", rows_text(&t));

    size_t *list = NULL, count = 99;
    CHECK(tree_selected_entries(&t, n, &list, &count) == 0 && list == NULL && count == 0,
          "nothing selected: all");
    t.nodes[a].selected = true;
    CHECK(tree_selected_entries(&t, n, &list, &count) == 0 && count == 4 && list[0] == 1 &&
          list[1] == 2 && list[2] == 3 && list[3] == 6, "a: %lu entries", (unsigned long)count);
    free(list);
    t.nodes[a].selected = false;
    t.nodes[c].selected = true;
    CHECK(tree_selected_entries(&t, n, &list, &count) == 0 && count == 1 && list[0] == 4,
          "a made-up folder brings what is in it");
    free(list);
    t.nodes[find_node(&t, "b.txt")].selected = true;
    CHECK(tree_selected_entries(&t, n, &list, &count) == 0 && count == 2 && list[0] == 0 &&
          list[1] == 4, "two: in archive order");
    free(list);
    CHECK(tree_selected_count(&t) == 2, "selected count");
    tree_free(&t);

    /* Many entries in one folder: built by the index, not by scanning. */
    enum { MANY = 20000 };
    struct kz_entry *many = calloc(MANY, sizeof *many);
    const struct kz_entry **pointers = calloc(MANY, sizeof *pointers);
    char *names = malloc(MANY * 16);
    if (many != NULL && pointers != NULL && names != NULL) {
        for (size_t i = 0; i < MANY; i++) {
            snprintf(names + i * 16, 16, "f/%05lu.txt", (unsigned long)(MANY - 1 - i));
            many[i].name = names + i * 16;
            many[i].type = KZ_ENTRY_FILE;
            many[i].size = 1;
            pointers[i] = &many[i];
        }
        uint64_t t0 = uptime_ms();
        CHECK(tree_build(&t, pointers, MANY) == 0 && t.count == MANY + 2 && t.files == MANY,
              "many: %lu nodes", (unsigned long)t.count);
        CHECK(t.row_count == MANY + 1, "the one folder starts open: %lu rows",
              (unsigned long)t.row_count);
        if (t.row_count > 1) {
            const struct tree_node *first = &t.nodes[t.rows[1]];
            CHECK(first->name_length == 9 && memcmp(first->name, "00000.txt", 9) == 0,
                  "sorted");
        }
        printf("kondensar-app selftest: a tree of %d entries in %lu ms\n", MANY,
               (unsigned long)(uptime_ms() - t0));
        tree_free(&t);
    }
    free(many);
    free(pointers);
    free(names);
}

/* ------------------------------------------------------------ the summary -- */

static bool target_exists(const char *path, void *context)
{
    (void)context;
    return strcmp(path, "/t/b.txt") == 0;
}

static void test_summary(void)
{
    size_t n = make_entries();
    struct summary s;
    summary_init(&s);
    summary_report(&s, KZ_PROBLEM, "../evil", KZ_ERR_UNSAFE_PATH, "refused: has \"..\"");
    summary_report(&s, KZ_WARNING, "a/link", KZ_ERR_LINK, "a link: skipped");
    summary_report(&s, KZ_NOTE, "A.txt", KZ_ERR_BAD_NAME, "renamed");
    summary_count(&s, made_list, n, NULL, 0, "/t", target_exists, NULL);
    /* b, z, deep, x, A: five files; "a" one folder; the link and the
     * unsafe one left out. */
    CHECK(s.files == 5 && s.folders == 1 && s.bytes == 1118, "would write %lu files, %lu "
          "folders, %lu bytes", (unsigned long)s.files, (unsigned long)s.folders,
          (unsigned long)s.bytes);
    CHECK(s.refused == 1 && s.skipped == 1 && s.renamed == 1 && s.existing == 1,
          "counts: %lu %lu %lu %lu", (unsigned long)s.refused, (unsigned long)s.skipped,
          (unsigned long)s.renamed, (unsigned long)s.existing);
    CHECK(s.line_count == 4 && s.lines[0].kind == SUM_REFUSED && s.lines[3].kind == SUM_EXISTS &&
          strstr(s.lines[3].text, "b.txt") != NULL, "lines: %lu", (unsigned long)s.line_count);
    char text[600];
    summary_text(&s, "/t", text, sizeof text);
    CHECK(strstr(text, "5 files (1.0 KB) and 1 folder will be written to /t.") != NULL &&
          strstr(text, "1 file is already there") != NULL &&
          strstr(text, "1 entry is refused") != NULL && strstr(text, "1 entry is skipped") != NULL,
          "text: %s", text);
    CHECK(summary_has_work(&s), "work to do");
    summary_free(&s);

    /* Only the selection counts. */
    summary_init(&s);
    size_t pick[] = { 0, 5 };
    summary_count(&s, made_list, n, pick, 2, "/t", NULL, NULL);
    CHECK(s.files == 2 && s.bytes == 11 && s.existing == 0, "selection: %lu",
          (unsigned long)s.files);
    summary_free(&s);
    summary_init(&s);
    summary_text(&s, "/t", text, sizeof text);
    CHECK(!summary_has_work(&s) && strstr(text, "Nothing") != NULL, "nothing: %s", text);
    /* Very many lines: kept to a limit, the rest counted. */
    for (int i = 0; i < SUMMARY_LINES_MAX + 10; i++)
        summary_report(&s, KZ_WARNING, "x", KZ_ERR_LINK, "skipped");
    CHECK(s.line_count == SUMMARY_LINES_MAX && s.lines_left_out == 10 &&
          s.skipped == SUMMARY_LINES_MAX + 10, "line limit");
    summary_free(&s);
}

/* -------------------------------------------------------------- the jobs -- */

/* Run a job to its end, answering "exists" with `answer`; how many times
 * it asked in *asks. Returns the job's status. */
static int run_job(struct job *j, enum kz_answer answer, int *asks)
{
    int asked = 0;
    if (job_start(j) != 0)
        return -1;
    uint64_t start = uptime_ms();
    for (;;) {
        job_wait(j, 200);
        struct job_view v;
        job_snapshot(j, &v);
        if (v.done)
            break;
        if (v.asking) {
            asked++;
            job_answer(j, answer);
        }
        if (uptime_ms() - start > 120000) {
            printf("kondensar-app selftest: a job takes too long, cancelling\n");
            job_cancel(j);
            start = uptime_ms();
        }
    }
    job_finish(j);
    if (asks != NULL)
        *asks = asked;
    return j->status;
}

static struct job *extract_job(kz_archive *a, const char *target, enum job_kind kind)
{
    struct job *j = job_new(kind);
    if (j != NULL) {
        j->archive = a;
        strlcpy(j->target, target, sizeof j->target);
    }
    return j;
}

static void test_jobs(void)
{
    /* The files to pack. */
    static char big[100 * 1024];
    for (size_t i = 0; i < sizeof big; i++)
        big[i] = (char)('a' + (i * 7 + i / 300) % 26);
    bool made_ok = dir_create(at("src")) == 0 && dir_create(at("src/Trip")) == 0 &&
                   dir_create(at("src/Trip/sub")) == 0 &&
                   write_file(at("src/Trip/a.txt"), "hello", 5) &&
                   write_file(at("src/Trip/sub/b.txt"), big, sizeof big) &&
                   write_file(at("src/top.txt"), "top", 3) && dir_create(at("x")) == 0 &&
                   dir_create(at("y")) == 0;
    CHECK(made_ok, "make the files");
    if (!made_ok)
        return;

    /* Create. */
    struct job *j = job_new(JOB_CREATE);
    CHECK(j != NULL, "a job");
    if (j == NULL)
        return;
    strlcpy(j->path, at("out.zip"), sizeof j->path);
    j->sources = malloc(2 * sizeof *j->sources);
    strlcpy(j->sources[0], at("src/Trip"), FILE_PATH_MAX);
    strlcpy(j->sources[1], at("src/top.txt"), FILE_PATH_MAX);
    j->source_count = 2;
    j->format = KZ_FORMAT_ZIP;
    int st = run_job(j, KZ_ANSWER_SKIP, NULL);
    CHECK(st == KZ_OK && j->result.files == 3, "create: %d %s", st, j->result.message);
    job_free(j);

    /* A gzip file holds one file: a folder is refused, with a message. */
    j = job_new(JOB_CREATE);
    strlcpy(j->path, at("trip.gz"), sizeof j->path);
    j->sources = malloc(sizeof *j->sources);
    strlcpy(j->sources[0], at("src/Trip"), FILE_PATH_MAX);
    j->source_count = 1;
    j->format = KZ_FORMAT_GZIP;
    st = run_job(j, KZ_ANSWER_SKIP, NULL);
    CHECK(st != KZ_OK && j->result.message[0] != '\0' && !exists(at("trip.gz")),
          "gz of a folder: %d %s", st, j->result.message);
    job_free(j);

    /* Open. */
    j = job_new(JOB_OPEN);
    strlcpy(j->path, at("out.zip"), sizeof j->path);
    st = run_job(j, KZ_ANSWER_SKIP, NULL);
    kz_archive *a = j->opened;
    CHECK(st == KZ_OK && a != NULL, "open: %d %s", st, j->result.message);
    job_free(j);
    if (a == NULL)
        return;
    size_t n = kz_entry_count(a);
    const struct kz_entry **list = malloc(n * sizeof *list);
    for (size_t i = 0; list != NULL && i < n; i++)
        list[i] = kz_entry_at(a, i);
    struct tree t;
    CHECK(list != NULL && tree_build(&t, list, n) == 0 && tree_top_count(&t) == 2 &&
          t.files == 3, "the archive's tree: %lu at the top", (unsigned long)tree_top_count(&t));
    bool here_make = false;
    char here[FILE_PATH_MAX];
    extract_here_target(at("out.zip"), tree_top_count(&t), path_exists, NULL, here,
                        sizeof here, &here_make);
    CHECK(strcmp(here, at("out")) == 0 && here_make, "extract here: %s", here);

    /* The dry run writes nothing, and says what would be written. */
    j = extract_job(a, at("x"), JOB_DRY_RUN);
    st = run_job(j, KZ_ANSWER_SKIP, NULL);
    CHECK(st == KZ_OK && j->summary.files == 3 && j->summary.existing == 0 &&
          j->summary.bytes == 5 + 3 + sizeof big, "dry run: %d %s, %lu files", st,
          j->result.message, (unsigned long)j->summary.files);
    CHECK(entries_in(at("x")) == 0, "the dry run wrote nothing");
    job_free(j);

    /* Extract. */
    j = extract_job(a, at("x"), JOB_EXTRACT);
    st = run_job(j, KZ_ANSWER_SKIP, NULL);
    char text[16];
    CHECK(st == KZ_OK && j->result.files == 3 && read_file(at("x/Trip/a.txt"), text,
          sizeof text) == 5 && strcmp(text, "hello") == 0 && exists(at("x/Trip/sub/b.txt")),
          "extract: %d %s", st, j->result.message);
    job_free(j);

    /* Again: the dry run sees them there; the real run asks once and
     * "rename all" answers for the rest. */
    j = extract_job(a, at("x"), JOB_DRY_RUN);
    st = run_job(j, KZ_ANSWER_SKIP, NULL);
    CHECK(st == KZ_OK && j->summary.existing == 3, "dry run again: %lu there",
          (unsigned long)j->summary.existing);
    job_free(j);
    j = extract_job(a, at("x"), JOB_EXTRACT);
    int asks = 0;
    st = run_job(j, KZ_ANSWER_RENAME_ALL, &asks);
    CHECK(st == KZ_OK && asks == 1 && j->result.renamed == 3 && exists(at("x/Trip/a (2).txt")) &&
          exists(at("x/top (2).txt")), "rename all: %d, asked %d, %lu renamed", st, asks,
          (unsigned long)j->result.renamed);
    job_free(j);
    /* "Skip" for one, then Cancel: cancelled at the question. */
    j = extract_job(a, at("x"), JOB_EXTRACT);
    st = run_job(j, KZ_ANSWER_CANCEL, &asks);
    CHECK(st == KZ_ERR_CANCELLED && asks == 1, "cancel at the question: %d", st);
    job_free(j);

    /* Cancelled from the start: nothing half written. */
    j = extract_job(a, at("y"), JOB_EXTRACT);
    j->cancel = true;
    st = run_job(j, KZ_ANSWER_SKIP, NULL);
    CHECK(st == KZ_ERR_CANCELLED && !has_entry_starting(at("y"), ".kzpart") &&
          !exists(at("y/Trip/sub/b.txt")), "cancel: %d", st);
    job_free(j);

    /* Test a selection: Trip's two files. */
    int32_t trip = find_node(&t, "Trip"), top = find_node(&t, "top.txt");
    CHECK(trip > 0 && top > 0, "the tree's nodes");
    if (trip > 0 && top > 0) {
        t.nodes[trip].selected = true;
        j = extract_job(a, "", JOB_TEST);
        CHECK(tree_selected_entries(&t, n, &j->indices, &j->count) == 0 && j->count >= 2,
              "Trip's entries: %lu", (unsigned long)j->count);
        st = run_job(j, KZ_ANSWER_SKIP, NULL);
        CHECK(st == KZ_OK && j->result.files == 2, "test: %d %s, %lu files", st,
              j->result.message, (unsigned long)j->result.files);
        job_free(j);
        /* Extract only top.txt. */
        t.nodes[trip].selected = false;
        t.nodes[top].selected = true;
        j = extract_job(a, at("y"), JOB_EXTRACT);
        CHECK(tree_selected_entries(&t, n, &j->indices, &j->count) == 0 && j->count == 1,
              "top.txt's entry");
        st = run_job(j, KZ_ANSWER_SKIP, NULL);
        CHECK(st == KZ_OK && exists(at("y/top.txt")) && !exists(at("y/Trip")),
              "a selection: %d %s", st, j->result.message);
        job_free(j);
    }

    /* A damaged archive: opened or tested, the message says what. The
     * 100 KB file stored (level 0) is nearly all of the zip, so its
     * middle is that file's data: its CRC can't agree any more. */
    j = job_new(JOB_CREATE);
    strlcpy(j->path, at("stored.zip"), sizeof j->path);
    j->sources = malloc(sizeof *j->sources);
    strlcpy(j->sources[0], at("src/Trip/sub/b.txt"), FILE_PATH_MAX);
    j->source_count = 1;
    j->format = KZ_FORMAT_ZIP;
    j->level = 0;
    st = run_job(j, KZ_ANSWER_SKIP, NULL);
    CHECK(st == KZ_OK, "a stored zip: %d %s", st, j->result.message);
    job_free(j);
    static char broken[256 * 1024];
    long got = read_file(at("stored.zip"), broken, sizeof broken);
    CHECK(got > (long)sizeof big, "read the zip back: %ld", got);
    if (got > (long)sizeof big) {
        for (int k = 0; k < 4; k++)
            broken[got / 2 + k] ^= 0x55;
        write_file(at("broken.zip"), broken, (size_t)got);
        j = job_new(JOB_OPEN);
        strlcpy(j->path, at("broken.zip"), sizeof j->path);
        st = run_job(j, KZ_ANSWER_SKIP, NULL);
        kz_archive *b = j->opened;
        job_free(j);
        if (st == KZ_OK && b != NULL) {
            j = extract_job(b, "", JOB_TEST);
            st = run_job(j, KZ_ANSWER_SKIP, NULL);
            CHECK(st != KZ_OK && j->result.message[0] != '\0', "a damaged entry: %d %s", st,
                  j->result.message);
            job_free(j);
            kz_close(b);
        } else {
            CHECK(st != KZ_OK, "a damaged archive is refused");
        }
    }
    tree_free(&t);
    free(list);
    kz_close(a);
}

/* ------------------------------------------------------------------ all -- */

/* ---------------------------------------------------- golden pictures -- */

/* The window in three fixed states, drawn headless by main.c's own code
 * and hashed (golden.h): the pictures Kondensar must keep when it moves
 * to kui (TK7). A changed hash is printed with the new number; the
 * picture is looked at (--golden-out) before the number here changes. */
#define GOLDEN_KZ_EMPTY   0xf759119036dd41f8ull
#define GOLDEN_KZ_ARCHIVE 0x7cf052d8df8a27cfull
#define GOLDEN_KZ_SHEET   0x1576aeeaccde15abull

/* One ustar header (POSIX.1-1988): name, mode, size and mtime in octal,
 * the checksum over the header with its own field as spaces. */
static void tar_header(unsigned char h[512], const char *name, char type, size_t size)
{
    memset(h, 0, 512);
    strlcpy((char *)h, name, 100);
    snprintf((char *)h + 100, 8, "%07o", type == '5' ? 0755 : 0644);
    snprintf((char *)h + 108, 8, "%07o", 1000);
    snprintf((char *)h + 116, 8, "%07o", 1000);
    snprintf((char *)h + 124, 12, "%011lo", (unsigned long)size);
    snprintf((char *)h + 136, 12, "%011lo", 1765000000ul);     /* 6 December 2025 */
    h[156] = (unsigned char)type;
    memcpy(h + 257, "ustar", 6);
    memcpy(h + 263, "00", 2);
    memset(h + 148, ' ', 8);
    unsigned sum = 0;
    for (int i = 0; i < 512; i++)
        sum += h[i];
    snprintf((char *)h + 148, 8, "%06o", sum);
    h[155] = ' ';
}

/* A small tar made byte by byte, so its dates never change: a folder
 * with two files, and two files beside it. */
static bool write_scene_tar(const char *path)
{
    static const struct { const char *name; char type; size_t size; } entries[] = {
        { "docs/", '5', 0 }, { "docs/readme.txt", '0', 1300 }, { "docs/notes.md", '0', 72 },
        { "photo.bmp", '0', 24000 }, { "build.sh", '0', 210 },
    };
    size_t total = 1024;
    for (size_t i = 0; i < sizeof entries / sizeof entries[0]; i++)
        total += 512 + (entries[i].size + 511) / 512 * 512;
    unsigned char *tar = calloc(1, total);
    if (tar == NULL)
        return false;
    size_t at = 0;
    for (size_t i = 0; i < sizeof entries / sizeof entries[0]; i++) {
        tar_header(tar + at, entries[i].name, entries[i].type, entries[i].size);
        at += 512;
        for (size_t k = 0; k < entries[i].size; k++)
            tar[at + k] = (unsigned char)('a' + (k * 7 + i) % 26);
        at += (entries[i].size + 511) / 512 * 512;
    }
    bool ok = write_file(path, tar, total);
    free(tar);
    return ok;
}

static void test_pictures(void)
{
    const char *tar = at("scene.tar");
    CHECK(write_scene_tar(tar), "the scenes' archive");
    struct gfx_surface s;
    if (gfx_surface_alloc(&s, 820, 540) < 0) {
        CHECK(false, "no memory for the pictures");
        return;
    }
    static const struct { const char *name; uint64_t expected; } scenes[] = {
        { "empty", GOLDEN_KZ_EMPTY }, { "archive", GOLDEN_KZ_ARCHIVE }, { "sheet", GOLDEN_KZ_SHEET },
    };
    for (int i = 0; i < 3; i++) {
        CHECK(kzapp_scene(i, &s, tar) == 0, "scene %s", scenes[i].name);
        CHECK(golden_check("kondensar", scenes[i].name, &s, scenes[i].expected) == 0,
              "the picture %s", scenes[i].name);
    }
    gfx_surface_free(&s);
}

int kzapp_selftest(const char *golden_out)
{
    if (golden_out != NULL)
        golden_set_output(golden_out);
    snprintf(root, sizeof root, "/tmp/kondensar-app-selftest-%ld", (long)getpid());
    remove_tree(root);
    CHECK(dir_create(root) == 0, "make %s", root);
    test_args();
    test_names();
    test_tree();
    test_summary();
    if (exists(root)) {
        test_list_file();
        test_jobs();
        test_pictures();
    }
    remove_tree(root);
    CHECK(!exists(root), "clean-up");
    if (failures == 0) {
        printf("kondensar-app selftest: all %d checks passed\n", checks);
        return 0;
    }
    printf("kondensar-app selftest: %d of %d checks FAILED\n", failures, checks);
    return failures > 100 ? 100 : failures;
}
