/*
 * kondensar_test.c - the Kondensar library (user/lib/kondensar) checked on
 * the build machine, with tests/host/kondensar_platform.c under it:
 *
 *   kondensar_test ARCHIVES WORK [big]
 *
 * ARCHIVES is what tests/make-kondensar-archives.py made (the host's own
 * zip, tar and gzip archives, and the hand-made hostile ones); WORK an
 * empty folder for the extractions and the archives made here, which
 * tests/host/kondensar-check.sh then gives to unzip -t, tar and gzip -t.
 * With "big", also a file of 4 GiB + 1 MiB through zip (ZIP64) and tar.
 */
#define _GNU_SOURCE
#include "kz_internal.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *archives;
static const char *work;
static int failures, checks;

#define CHECK(cond, ...) do {                                                  \
    checks++;                                                                  \
    if (!(cond)) {                                                             \
        failures++;                                                            \
        printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                \
        printf(__VA_ARGS__);                                                   \
        printf("\n");                                                          \
    }                                                                          \
} while (0)

#define CHECK_STATUS(got, want, r) \
    CHECK((got) == (want), "status %s, wanted %s (%s)", kz_status_name(got), \
          kz_status_name(want), (r).message)

/* ---------------------------------------------------------------- helps -- */

/* "a/b", in one of 64 buffers used in turn: for passing on, not keeping
 * (fresh() gives folders that stay). */
static char *path_of(const char *a, const char *b)
{
    static char buffers[64][4096];
    static int next;
    char *out = buffers[next++ % 64];
    snprintf(out, 4096, "%s/%s", a, b);
    return out;
}

static char *archive(const char *name)
{
    return path_of(archives, name);
}

/* A new empty folder under WORK. */
static char *fresh(const char *name)
{
    static char kept[256][512];
    static int used;
    if (used == 256) {
        printf("too many folders\n");
        exit(2);
    }
    char *p = kept[used++];
    snprintf(p, 512, "%s/%s", work, name);
    if (mkdir(p, 0755) < 0) {
        printf("can't make %s: %s (WORK must start empty)\n", p, strerror(errno));
        exit(2);
    }
    return p;
}

static bool exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

static unsigned char *slurp(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *data = malloc((size_t)n + 1);
    if (fread(data, 1, (size_t)n, f) != (size_t)n) {
        free(data);
        fclose(f);
        return NULL;
    }
    fclose(f);
    data[n] = 0;
    *size = (size_t)n;
    return data;
}

static bool same_file(const char *a, const char *b)
{
    size_t na, nb;
    unsigned char *da = slurp(a, &na), *db = slurp(b, &nb);
    bool same = da && db && na == nb && memcmp(da, db, na) == 0;
    free(da);
    free(db);
    return same;
}

static bool file_says(const char *path, const char *text)
{
    size_t n;
    unsigned char *d = slurp(path, &n);
    bool same = d && n == strlen(text) && memcmp(d, text, n) == 0;
    free(d);
    return same;
}

/* How many things are in a folder (all depths); -1 if it can't be read. */
static long count_tree(const char *dir)
{
    DIR *d = opendir(dir);
    if (d == NULL)
        return -1;
    long n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        n++;
        char sub[4096];
        snprintf(sub, sizeof sub, "%s/%s", dir, e->d_name);
        struct stat st;
        if (lstat(sub, &st) == 0 && S_ISDIR(st.st_mode))
            n += count_tree(sub);
    }
    closedir(d);
    return n;
}

/* Something named like a temporary file anywhere under dir? */
static bool has_leftovers(const char *dir)
{
    DIR *d = opendir(dir);
    if (d == NULL)
        return false;
    bool found = false;
    struct dirent *e;
    while (!found && (e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (strstr(e->d_name, ".kzpart") || strstr(e->d_name, ".kz-part"))
            found = true;
        char sub[4096];
        snprintf(sub, sizeof sub, "%s/%s", dir, e->d_name);
        struct stat st;
        if (!found && lstat(sub, &st) == 0 && S_ISDIR(st.st_mode))
            found = has_leftovers(sub);
    }
    closedir(d);
    return found;
}

/* Every file and folder of `src` is in `out`, the same. With `exact`, and
 * nothing else; files only (no empty folders) when !folders. Files in `out`
 * must also be whole: each one that is there equals its source. */
static bool tree_matches(const char *src_in, const char *out_in, bool folders, bool exact)
{
    char src[1024], out[1024];
    snprintf(src, sizeof src, "%s", src_in);
    snprintf(out, sizeof out, "%s", out_in);
    FILE *list = fopen(archive("names.txt"), "r");
    char line[1024];
    long expected = 0;
    bool ok = true;
    while (list && fgets(line, sizeof line, list)) {
        line[strcspn(line, "\n")] = '\0';
        size_t n = strlen(line);
        struct stat st;
        if (line[n - 1] == '/') {
            line[n - 1] = '\0';
            if (!folders)
                continue;
            expected++;
            if (stat(path_of(out, line), &st) < 0 || !S_ISDIR(st.st_mode)) {
                printf("    missing folder %s in %s\n", line, out);
                ok = false;
            }
        } else {
            expected++;
            if (!same_file(path_of(src, line), path_of(out, line))) {
                printf("    %s differs or is missing in %s\n", line, out);
                ok = false;
            }
        }
    }
    if (list)
        fclose(list);
    if (exact && count_tree(out) != expected) {
        printf("    %s holds %ld things, not %ld\n", out, count_tree(out), expected);
        ok = false;
    }
    return ok;
}

static struct kz_extract_options extract_options(void)
{
    struct kz_extract_options o;
    kz_extract_options_default(&o);
    o.existing = KZ_EXISTING_SKIP;
    return o;
}

/* Open `name` from ARCHIVES and extract all of it into a fresh `dir`. */
static int extract_into(const char *name, const char *dir, struct kz_extract_options o,
                        struct kz_result *r)
{
    kz_archive *a;
    int status = kz_open(archive(name), NULL, &a, r);
    if (status != KZ_OK)
        return status;
    status = kz_extract(a, dir, NULL, 0, &o, r);
    kz_close(a);
    return status;
}

static int test_archive(const char *path, const struct kz_limits *limits, struct kz_result *r)
{
    kz_archive *a;
    struct kz_open_options oo;
    kz_open_options_default(&oo);
    if (limits)
        oo.limits = *limits;
    int status = kz_open(path, &oo, &a, r);
    if (status != KZ_OK)
        return status;
    status = kz_test(a, NULL, 0, limits, NULL, r);
    kz_close(a);
    return status;
}

/* ---------------------------------------------------------------- tests -- */

static void host_made_archives_read_and_extract(void)
{
    static const struct { const char *name; enum kz_format format; bool folders; } list[] = {
        { "good.zip",    KZ_FORMAT_ZIP,    true },
        { "stored.zip",  KZ_FORMAT_ZIP,    true },
        { "zip64.zip",   KZ_FORMAT_ZIP,    true },
        { "stream.zip",  KZ_FORMAT_ZIP,    false },   /* files only */
        { "good.tar",    KZ_FORMAT_TAR,    true },
        { "good.tar.gz", KZ_FORMAT_TAR_GZ, true },
        { "good.tgz",    KZ_FORMAT_TAR_GZ, true },
    };
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) {
        struct kz_result r;
        kz_archive *a;
        int status = kz_open(archive(list[i].name), NULL, &a, &r);
        CHECK_STATUS(status, KZ_OK, r);
        if (status != KZ_OK)
            continue;
        CHECK(kz_archive_format(a) == list[i].format, "%s: format %s", list[i].name,
              kz_format_name(kz_archive_format(a)));
        CHECK(kz_find(a, "docs/deep/er/still/notes.txt") >= 0, "%s: notes.txt listed",
              list[i].name);
        status = kz_test(a, NULL, 0, NULL, NULL, &r);
        CHECK_STATUS(status, KZ_OK, r);
        char dir[64];
        snprintf(dir, sizeof dir, "read-%zu", i);
        struct kz_extract_options o = extract_options();
        status = kz_extract(a, fresh(dir), NULL, 0, &o, &r);
        CHECK_STATUS(status, KZ_OK, r);
        CHECK(tree_matches(archive("src"), path_of(work, dir), list[i].folders, list[i].folders),
              "%s extracted as made", list[i].name);
        /* One entry alone, and a folder (everything in it). */
        long at = list[i].folders ? kz_find(a, "docs") : kz_find(a, "docs/readme.md");
        CHECK(at >= 0, "%s: docs listed", list[i].name);
        if (at >= 0) {
            size_t index = (size_t)at;
            snprintf(dir, sizeof dir, "read-%zu-docs", i);
            status = kz_extract(a, fresh(dir), &index, 1, &o, &r);
            CHECK_STATUS(status, KZ_OK, r);
            CHECK(same_file(archive("src/docs/readme.md"),
                            path_of(path_of(work, dir), "docs/readme.md")),
                  "%s: the docs folder alone", list[i].name);
            CHECK(!exists(path_of(path_of(work, dir), "hello.txt")), "only docs");
        }
        kz_close(a);
    }

    struct kz_result r;
    struct kz_extract_options o = extract_options();
    CHECK_STATUS(extract_into("hello.txt.gz", fresh("gz"), o, &r), KZ_OK, r);
    CHECK(file_says(path_of(work, "gz/hello.txt"), "Hello, Kovalen!\n"), "gzip's own name");
    CHECK_STATUS(extract_into("multi.gz", fresh("multigz"), o, &r), KZ_OK, r);
    CHECK(file_says(path_of(work, "multigz/multi"), "first member\nsecond member\n"),
          "two members, one file");

    const char *long_name = "a-folder-with-a-rather-long-name/a-folder-with-a-rather-long-name/"
                            "a-folder-with-a-rather-long-name/the-file-at-the-end-of-a-long-path.txt";
    CHECK_STATUS(extract_into("pax.tar", fresh("pax"), o, &r), KZ_OK, r);
    CHECK(file_says(path_of(path_of(work, "pax"), long_name), "long path\n"), "pax long name");
    CHECK_STATUS(extract_into("gnu.tar", fresh("gnu"), o, &r), KZ_OK, r);
    CHECK(file_says(path_of(path_of(work, "gnu"), long_name), "long path\n"), "GNU long name");
}

static void links_and_devices_are_skipped(void)
{
    struct kz_result r;
    struct kz_extract_options o = extract_options();
    CHECK_STATUS(extract_into("special.tar", fresh("special"), o, &r), KZ_SKIPPED, r);
    CHECK(file_says(path_of(work, "special/real.txt"), "real\n"), "the file is there");
    CHECK(!exists(path_of(work, "special/link")), "no symlink made");
    CHECK(!exists(path_of(work, "special/hard.txt")), "no hard link made");
    CHECK(!exists(path_of(work, "special/fifo")), "no FIFO made");
    CHECK(r.skipped == 3, "3 skipped, not %lu", (unsigned long)r.skipped);
    CHECK_STATUS(extract_into("symlink.zip", fresh("symzip"), o, &r), KZ_SKIPPED, r);
    CHECK(!exists(path_of(work, "symzip/link")), "no symlink from a zip");
}

/* A sink into a fixed buffer (the tar writer's own tests). */
struct mem_sink {
    struct kz_sink base;
    unsigned char  data[16384];
    size_t         used;
};

static int mem_write(struct kz_sink *s, const void *data, size_t size, struct kz_result *r)
{
    struct mem_sink *m = (struct mem_sink *)s;
    if (size > sizeof m->data - m->used)
        return kz_fail(r, KZ_ERR_IO, 0, "the test's buffer is full");
    memcpy(m->data + m->used, data, size);
    m->used += size;
    return KZ_OK;
}

/* audit 14 M5: kz_add writes a tar's links again as links, keeps every
 * entry's permission bits, and reports what it can't write again (the
 * FIFO) instead of dropping it without a word. */
static void add_keeps_links_and_modes(void)
{
    struct kz_result r;
    size_t size;
    unsigned char *old = slurp(archive("addmodes.tar"), &size);
    CHECK(old != NULL, "addmodes.tar read");
    if (old == NULL)
        return;
    char *dir = fresh("addmodes");
    char *made = path_of(dir, "add.tar");
    FILE *f = fopen(made, "wb");
    CHECK(f != NULL && fwrite(old, 1, size, f) == size, "copy written");
    if (f != NULL)
        fclose(f);
    free(old);
    char *extra = path_of(dir, "new.sh");
    f = fopen(extra, "w");
    fputs("#!/bin/sh\n", f);
    fclose(f);
    chmod(extra, 0750);
    struct kz_create_options co;
    kz_create_options_default(&co);
    const char *more[] = { extra };
    CHECK_STATUS(kz_add(made, more, 1, &co, &r), KZ_SKIPPED, r);
    CHECK(r.skipped == 1, "the FIFO reported: %lu skipped", (unsigned long)r.skipped);
    kz_archive *a;
    CHECK_STATUS(kz_open(made, NULL, &a, &r), KZ_OK, r);
    if (r.status != KZ_OK)
        return;
    long at = kz_find(a, "link");
    CHECK(at >= 0 && kz_entry_at(a, (size_t)at)->type == KZ_ENTRY_SYMLINK &&
          strcmp(kz_entry_at(a, (size_t)at)->link_target, "real.txt") == 0, "the symlink kept");
    at = kz_find(a, "hard.txt");
    CHECK(at >= 0 && kz_entry_at(a, (size_t)at)->type == KZ_ENTRY_HARDLINK &&
          strcmp(kz_entry_at(a, (size_t)at)->link_target, "real.txt") == 0, "the hard link kept");
    at = kz_find(a, "run.sh");
    CHECK(at >= 0 && kz_entry_at(a, (size_t)at)->mode == 0755, "run.sh keeps 0755: %o",
          at >= 0 ? kz_entry_at(a, (size_t)at)->mode : 0);
    at = kz_find(a, "new.sh");
    CHECK(at >= 0 && kz_entry_at(a, (size_t)at)->mode == 0750, "new.sh keeps 0750: %o",
          at >= 0 ? kz_entry_at(a, (size_t)at)->mode : 0);
    CHECK(kz_find(a, "fifo") < 0 && kz_find(a, "real.txt") >= 0, "the FIFO left out, said");
    kz_close(a);
    /* A link's target longer than a ustar header holds goes in pax, and
     * reads back whole. */
    char long_target[300];
    memset(long_target, 't', sizeof long_target - 1);
    long_target[sizeof long_target - 1] = '\0';
    struct mem_sink sink = { { mem_write }, { 0 }, 0 };
    struct kz_tar_out h = { "far-link", '2', 0, 0, 0, long_target };
    CHECK_STATUS(kz_tar_write_entry(&sink.base, &h, &r), KZ_OK, r);
    CHECK_STATUS(kz_tar_write_end(&sink.base, sink.used, &r), KZ_OK, r);
    CHECK_STATUS(kz_open_memory(sink.data, sink.used, "far.tar", NULL, &a, &r), KZ_OK, r);
    if (r.status == KZ_OK) {
        CHECK(kz_entry_count(a) == 1 && kz_entry_at(a, 0)->type == KZ_ENTRY_SYMLINK &&
              strcmp(kz_entry_at(a, 0)->link_target, long_target) == 0 &&
              kz_entry_at(a, 0)->mode == 0777, "a long link target kept whole");
        kz_close(a);
    }
}

/* audit 14 M4: the names an open archive's list keeps are capped (a
 * small tar.gz of long names would otherwise take gigabytes). */
static void the_names_in_the_list_are_capped(void)
{
    static const char *const list[] = { "longnames.tar", "longnames.tar.gz" };
    for (size_t i = 0; i < 2; i++) {
        struct kz_result r;
        kz_archive *a;
        struct kz_open_options oo;
        kz_open_options_default(&oo);
        CHECK(oo.limits.max_name_bytes == KZ_DEFAULT_MAX_NAME_BYTES, "a default cap");
        CHECK_STATUS(kz_open(archive(list[i]), &oo, &a, &r), KZ_OK, r);
        if (r.status == KZ_OK) {
            CHECK(kz_entry_count(a) == 40, "%s: 40 entries", list[i]);
            kz_close(a);
        }
        oo.limits.max_name_bytes = 1u << 20;
        CHECK_STATUS(kz_open(archive(list[i]), &oo, &a, &r), KZ_ERR_LIMIT, r);
        if (r.status == KZ_OK)
            kz_close(a);
        CHECK(strstr(r.message, "names") != NULL, "%s: the message says why: %s", list[i],
              r.message);
    }
}

/* audit 14 L6: the files kz_create gathered are opened without following
 * a link, so one swapped in after the listing can't bring in its target. */
static void gathered_files_are_not_read_through_links(void)
{
    char *dir = fresh("nofollow");
    char *target = path_of(dir, "secret.txt");
    FILE *f = fopen(target, "w");
    fputs("secret\n", f);
    fclose(f);
    char *link = path_of(dir, "swapped");
    CHECK(symlink("secret.txt", link) == 0, "a link made");
    int handle;
    uint64_t size;
    CHECK(kzp_open_read_nofollow(link, &handle, &size) == -ELOOP, "a link is refused");
    CHECK(kzp_open_read_nofollow(dir, &handle, &size) < 0, "a folder is refused");
    CHECK(kzp_open_read_nofollow(target, &handle, &size) == 0 && size == 7, "a file opens");
    kzp_close(handle);
}

static void unsafe_names_are_refused(void)
{
    static const char *const list[] = {
        "slip.zip", "abs.zip", "drive.zip", "backslash.zip", "slip.tar", "abs.tar",
    };
    bool tmp_evil_before = exists("/tmp/evil.txt");
    bool evil_before = exists("/evil.txt");
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) {
        char dir[64];
        snprintf(dir, sizeof dir, "unsafe-%zu", i);
        fresh(dir);
        snprintf(dir, sizeof dir, "unsafe-%zu/inner", i);
        char *target = fresh(dir);
        struct kz_result r;
        struct kz_extract_options o = extract_options();
        int status = extract_into(list[i], target, o, &r);
        CHECK_STATUS(status, KZ_ERR_UNSAFE_PATH, r);
        CHECK(count_tree(target) == 0, "%s: nothing extracted", list[i]);
        snprintf(dir, sizeof dir, "unsafe-%zu", i);
        CHECK(count_tree(path_of(work, dir)) == 1, "%s: nothing beside the target", list[i]);
        CHECK(!exists(path_of(work, "evil.txt")), "%s: nothing above", list[i]);
        /* --skip-bad: the rest is extracted. */
        o.skip_problems = true;
        status = extract_into(list[i], target, o, &r);
        CHECK_STATUS(status, KZ_SKIPPED, r);
        CHECK(file_says(path_of(target, "ok.txt"), "harmless\n"), "%s: ok.txt", list[i]);
        CHECK(count_tree(target) == 1, "%s: only ok.txt", list[i]);
        CHECK(count_tree(path_of(work, dir)) == 2, "%s: nothing beside the target", list[i]);
    }
    CHECK(exists("/tmp/evil.txt") == tmp_evil_before, "/tmp/evil.txt untouched");
    CHECK(exists("/evil.txt") == evil_before, "/evil.txt untouched");

    /* The name checker on its own. */
    static const char *const bad[] = {
        "../x", "/x", "C:x", "c:/x", "a/../../x", "a\\..\\..\\x", "\\x", "..", "a/..", "",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char why[96];
        CHECK(kz_check_name(bad[i], why, sizeof why) == KZ_ERR_UNSAFE_PATH, "\"%s\" refused",
              bad[i]);
        CHECK(why[0] != '\0', "\"%s\": a reason", bad[i]);
    }
    static const char *const fine[] = { "a", "a/b", "./a", "a..b", "..a", "a/.../b" };
    for (size_t i = 0; i < sizeof fine / sizeof fine[0]; i++) {
        char why[96];
        CHECK(kz_check_name(fine[i], why, sizeof why) == KZ_OK, "\"%s\" allowed (%s)",
              fine[i], why);
    }
}

static void links_in_the_target_are_never_followed(void)
{
    char *elsewhere = fresh("elsewhere");
    char *target = fresh("linked");
    CHECK(symlink(elsewhere, path_of(target, "docs")) == 0, "symlink");
    struct kz_result r;
    struct kz_extract_options o = extract_options();
    CHECK_STATUS(extract_into("good.zip", target, o, &r), KZ_ERR_LINK, r);
    CHECK(count_tree(elsewhere) == 0, "nothing written through the link");
    CHECK(count_tree(target) == 1, "nothing extracted at all");
    /* A link where a file goes: kept (skip), or replaced by the file
     * (overwrite) - never written through. */
    char *target2 = fresh("linked2");
    CHECK(symlink(path_of(elsewhere, "victim.txt"), path_of(target2, "hello.txt")) == 0, "link");
    o.existing = KZ_EXISTING_SKIP;
    int status = extract_into("good.zip", target2, o, &r);
    CHECK(status == KZ_OK || status == KZ_SKIPPED, "skip: %s", r.message);
    struct stat st;
    CHECK(lstat(path_of(target2, "hello.txt"), &st) == 0 && S_ISLNK(st.st_mode), "link kept");
    CHECK(!exists(path_of(elsewhere, "victim.txt")), "no file made through the link");
    o.existing = KZ_EXISTING_OVERWRITE;
    CHECK_STATUS(extract_into("good.zip", target2, o, &r), KZ_OK, r);
    CHECK(!exists(path_of(elsewhere, "victim.txt")), "still none");
    CHECK(lstat(path_of(target2, "hello.txt"), &st) == 0 && S_ISREG(st.st_mode),
          "the link replaced by the file");
    CHECK(count_tree(elsewhere) == 0, "nothing written through any link");
}

static void encrypted_entries_are_refused(void)
{
    struct kz_result r;
    char *target = fresh("encrypted");
    struct kz_extract_options o = extract_options();
    int status = extract_into("encrypted.zip", target, o, &r);
    CHECK_STATUS(status, KZ_ERR_ENCRYPTED, r);
    CHECK(strstr(r.message, "encrypt") != NULL, "says why: %s", r.message);
    CHECK(count_tree(target) == 0, "nothing extracted");
    status = test_archive(archive("encrypted.zip"), NULL, &r);
    CHECK(status == KZ_ERR_ENCRYPTED, "test: %s (%s)", kz_status_name(status), r.message);
}

static void bombs_are_stopped(void)
{
    struct kz_result r;
    char *target = fresh("bomb");
    struct kz_extract_options o = extract_options();
    CHECK_STATUS(extract_into("bomb.zip", target, o, &r), KZ_ERR_LIMIT, r);
    CHECK(count_tree(target) == 0, "nothing extracted");
    CHECK_STATUS(test_archive(archive("bomb.zip"), NULL, &r), KZ_ERR_LIMIT, r);
    o.limits.max_ratio = 0;                     /* --max-ratio 0: allowed */
    o.dry_run = true;
    CHECK_STATUS(extract_into("bomb.zip", target, o, &r), KZ_OK, r);
    CHECK(count_tree(target) == 0, "a dry run writes nothing");

    /* An entry that says 1000 bytes and inflates to 2 MiB. */
    target = fresh("liar");
    o = extract_options();
    o.limits.max_ratio = 0;
    int status = extract_into("liar.zip", target, o, &r);
    CHECK(status == KZ_ERR_CORRUPT || status == KZ_ERR_LIMIT, "liar: %s (%s)",
          kz_status_name(status), r.message);
    CHECK(count_tree(target) == 0, "no partial file left: %ld", count_tree(target));

    /* The entry count and the total. */
    target = fresh("many");
    o = extract_options();
    o.limits.max_entries = 1000;
    CHECK_STATUS(extract_into("many.zip", target, o, &r), KZ_ERR_LIMIT, r);
    CHECK(count_tree(target) == 0, "nothing extracted");
    o.limits.max_entries = KZ_DEFAULT_MAX_ENTRIES;
    CHECK_STATUS(extract_into("many.zip", target, o, &r), KZ_OK, r);
    CHECK(r.files == 2000, "2000 files, not %lu", (unsigned long)r.files);
    target = fresh("total");
    o = extract_options();
    o.limits.max_total_bytes = 1 << 20;
    CHECK_STATUS(extract_into("good.zip", target, o, &r), KZ_ERR_LIMIT, r);
    CHECK(count_tree(target) == 0, "nothing extracted");
    o.limits.max_total_bytes = 0;
    CHECK_STATUS(extract_into("good.zip", target, o, &r), KZ_OK, r);

    /* An archive inside an archive is just a file. */
    target = fresh("nested");
    char *inner = path_of(work, "nested-src");
    mkdir(inner, 0755);
    char *copy = path_of(inner, "bomb.zip");
    size_t n;
    unsigned char *data = slurp(archive("bomb.zip"), &n);
    FILE *f = fopen(copy, "wb");
    fwrite(data, 1, n, f);
    fclose(f);
    free(data);
    struct kz_create_options co;
    kz_create_options_default(&co);
    const char *sources[] = { copy };
    char *outer = path_of(work, "nested.zip");
    CHECK_STATUS(kz_create(outer, sources, 1, &co, &r), KZ_OK, r);
    kz_archive *a;
    CHECK_STATUS(kz_open(outer, NULL, &a, &r), KZ_OK, r);
    o = extract_options();
    CHECK_STATUS(kz_extract(a, target, NULL, 0, &o, &r), KZ_OK, r);
    kz_close(a);
    CHECK(same_file(archive("bomb.zip"), path_of(target, "bomb.zip")), "inner archive as is");
    CHECK(count_tree(target) == 1, "and not opened");
}

static void disk_limits_are_checked_first(void)
{
    struct kz_result r;
    kz_archive *a;
    CHECK_STATUS(kz_open(archive("big4g.zip"), NULL, &a, &r), KZ_OK, r);
    long at = kz_find(a, "huge.bin");
    CHECK(at >= 0 && kz_entry_at(a, (size_t)at)->size == (4097ull << 20), "huge.bin's size");
    kz_close(a);

    char *target = fresh("fat32");
    setenv("KZ_HOST_PRETEND_FAT", "1", 1);
    struct kz_extract_options o = extract_options();
    o.limits.max_ratio = 0;
    CHECK_STATUS(extract_into("big4g.zip", target, o, &r), KZ_ERR_TOO_BIG_FOR_FS, r);
    CHECK(strstr(r.message, "huge.bin") != NULL, "names the file: %s", r.message);
    CHECK(count_tree(target) == 0, "nothing extracted");

    /* Names FAT can't hold: renamed, or refused. */
    target = fresh("fatnames");
    o = extract_options();
    CHECK_STATUS(extract_into("fatnames.zip", target, o, &r), KZ_OK, r);
    CHECK(r.renamed == 3, "3 renamed, not %lu", (unsigned long)r.renamed);
    CHECK(file_says(path_of(target, "what_.txt"), "what\n"), "what?.txt -> what_.txt");
    CHECK(file_says(path_of(target, "CON_.txt"), "con\n"), "CON.txt -> CON_.txt");
    CHECK(file_says(path_of(target, "trail"), "trail\n"), "trail. -> trail");
    target = fresh("fatnames-strict");
    o.names = KZ_NAME_REFUSE;
    CHECK_STATUS(extract_into("fatnames.zip", target, o, &r), KZ_ERR_BAD_NAME, r);
    CHECK(count_tree(target) == 0, "nothing extracted");
    unsetenv("KZ_HOST_PRETEND_FAT");

    /* Not enough room. */
    target = fresh("nospace");
    setenv("KZ_HOST_FREE_BYTES", "50000000", 1);
    o = extract_options();
    o.limits.max_ratio = 0;
    CHECK_STATUS(extract_into("nospace.zip", target, o, &r), KZ_ERR_NO_SPACE, r);
    CHECK(count_tree(target) == 0, "nothing extracted");
    unsetenv("KZ_HOST_FREE_BYTES");
}

static void names_are_decoded(void)
{
    struct kz_result r;
    kz_archive *a;
    CHECK_STATUS(kz_open(archive("cp437.zip"), NULL, &a, &r), KZ_OK, r);
    CHECK(kz_find(a, "caf\xc3\xa9.txt") == 0, "CP437 0x82 is e-acute");
    kz_close(a);
    CHECK_STATUS(kz_open(archive("utf8.zip"), NULL, &a, &r), KZ_OK, r);
    CHECK(kz_find(a, "caf\xc3\xa9-\xe5\x90\x8d\xe5\x89\x8d.txt") == 0, "UTF-8 kept");
    CHECK(kz_entry_at(a, 0)->flags & KZ_ENTRY_UTF8, "the UTF-8 flag seen");
    kz_close(a);
}

static void existing_files(void)
{
    struct kz_result r;
    char *target = fresh("existing");
    struct kz_extract_options o = extract_options();
    CHECK_STATUS(extract_into("good.zip", target, o, &r), KZ_OK, r);
    FILE *f = fopen(path_of(target, "hello.txt"), "w");
    fputs("mine\n", f);
    fclose(f);
    o.existing = KZ_EXISTING_SKIP;
    int status = extract_into("good.zip", target, o, &r);
    CHECK(status == KZ_OK || status == KZ_SKIPPED, "skip: %s", r.message);
    CHECK(file_says(path_of(target, "hello.txt"), "mine\n"), "kept");
    o.existing = KZ_EXISTING_RENAME;
    status = extract_into("good.zip", target, o, &r);
    CHECK(status == KZ_OK, "rename: %s", r.message);
    CHECK(file_says(path_of(target, "hello.txt"), "mine\n"), "kept");
    CHECK(file_says(path_of(target, "hello (2).txt"), "Hello, Kovalen!\n"), "hello (2).txt");
    o.existing = KZ_EXISTING_OVERWRITE;
    CHECK_STATUS(extract_into("good.zip", target, o, &r), KZ_OK, r);
    CHECK(file_says(path_of(target, "hello.txt"), "Hello, Kovalen!\n"), "overwritten");
    struct stat st;
    CHECK(stat(path_of(target, "hello.txt"), &st) == 0 && (st.st_mode & 07777) == 0644,
          "mode 0644, not %o", st.st_mode & 07777);
    CHECK(stat(path_of(target, "docs"), &st) == 0 && (st.st_mode & 07777) == 0755,
          "folder mode 0755, not %o", st.st_mode & 07777);
    CHECK(!has_leftovers(target), "no temporary files");
}

struct cancel_after {
    uint64_t bytes;
    int calls;
};

static bool cancel_progress(const struct kz_progress *p, void *user)
{
    struct cancel_after *c = user;
    c->calls++;
    return p->done_bytes < c->bytes;
}

static void cancel_leaves_nothing_partial(void)
{
    struct kz_result r;
    char *target = fresh("cancel");
    struct cancel_after c = { 400 * 1024, 0 };
    struct kz_extract_options o = extract_options();
    o.callbacks.progress = cancel_progress;
    o.callbacks.user = &c;
    CHECK_STATUS(extract_into("stored.zip", target, o, &r), KZ_ERR_CANCELLED, r);
    CHECK(!has_leftovers(target), "no temporary files");
    /* Each file there is whole. */
    FILE *list = fopen(archive("names.txt"), "r");
    char line[1024];
    int present = 0;
    while (fgets(line, sizeof line, list)) {
        line[strcspn(line, "\n")] = '\0';
        if (line[strlen(line) - 1] == '/' || !exists(path_of(target, line)))
            continue;
        present++;
        CHECK(same_file(path_of(archive("src"), line), path_of(target, line)), "%s whole", line);
    }
    fclose(list);
    CHECK(present < 7, "cancelled before the end (%d files)", present);

    /* Creating, cancelled: no archive, no temporary file. */
    struct kz_create_options co;
    kz_create_options_default(&co);
    c.bytes = 300 * 1024;
    co.callbacks.progress = cancel_progress;
    co.callbacks.user = &c;
    const char *sources[] = { archive("src") };
    char *made = path_of(work, "cancelled.zip");
    CHECK_STATUS(kz_create(made, sources, 1, &co, &r), KZ_ERR_CANCELLED, r);
    CHECK(!exists(made), "no archive");
    CHECK(!has_leftovers(work), "no temporary archive");
}

static void create_and_round_trip(void)
{
    static const char *const names[] = { "made.zip", "made.tar", "made.tar.gz", "made.tgz" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        struct kz_result r;
        struct kz_create_options co;
        kz_create_options_default(&co);
        const char *sources[] = { archive("src/.") };     /* the contents */
        char *made = path_of(work, names[i]);
        CHECK_STATUS(kz_create(made, sources, 1, &co, &r), KZ_OK, r);
        CHECK(r.files == 7, "%s: 7 files, not %lu", names[i], (unsigned long)r.files);
        /* A second time: refused, unless replace. */
        CHECK_STATUS(kz_create(made, sources, 1, &co, &r), KZ_ERR_EXISTS, r);
        co.replace = true;
        CHECK_STATUS(kz_create(made, sources, 1, &co, &r), KZ_OK, r);
        kz_archive *a;
        CHECK_STATUS(kz_open(made, NULL, &a, &r), KZ_OK, r);
        char dir[64];
        snprintf(dir, sizeof dir, "round-%zu", i);
        struct kz_extract_options o = extract_options();
        CHECK_STATUS(kz_extract(a, fresh(dir), NULL, 0, &o, &r), KZ_OK, r);
        kz_close(a);
        CHECK(tree_matches(archive("src"), path_of(work, dir), true, true), "%s round trip",
              names[i]);
    }
    /* A folder goes in under its own name; level 0 stores. */
    struct kz_result r;
    struct kz_create_options co;
    kz_create_options_default(&co);
    co.level = 0;
    const char *sources[] = { archive("src/docs"), archive("src/hello.txt") };
    CHECK_STATUS(kz_create(path_of(work, "named.zip"), sources, 2, &co, &r), KZ_OK, r);
    kz_archive *a;
    CHECK_STATUS(kz_open(path_of(work, "named.zip"), NULL, &a, &r), KZ_OK, r);
    CHECK(kz_find(a, "docs/readme.md") >= 0 && kz_find(a, "hello.txt") >= 0, "relative names");
    long at = kz_find(a, "hello.txt");
    CHECK(at >= 0 && kz_entry_at(a, (size_t)at)->method == 0, "stored");
    kz_close(a);

    /* gzip: one file. */
    const char *one[] = { archive("src/docs/readme.md") };
    CHECK_STATUS(kz_create(path_of(work, "made.gz"), one, 1, &co, &r), KZ_OK, r);
    CHECK_STATUS(kz_create(path_of(work, "two.gz"), sources, 2, &co, &r), KZ_ERR_ARGUMENT, r);
    struct kz_extract_options o = extract_options();
    CHECK_STATUS(kz_open(path_of(work, "made.gz"), NULL, &a, &r), KZ_OK, r);
    CHECK_STATUS(kz_extract(a, fresh("gzround"), NULL, 0, &o, &r), KZ_OK, r);
    kz_close(a);
    CHECK(same_file(archive("src/docs/readme.md"), path_of(work, "gzround/readme.md")),
          "gzip round trip");

    /* add: a new file, and one replaced. */
    char *extra_dir = fresh("extra");
    FILE *f = fopen(path_of(extra_dir, "hello.txt"), "w");
    fputs("replaced\n", f);
    fclose(f);
    f = fopen(path_of(extra_dir, "new.txt"), "w");
    fputs("new\n", f);
    fclose(f);
    static const char *const adds[] = { "add.zip", "add.tar", "add.tar.gz" };
    for (size_t i = 0; i < 3; i++) {
        const char *more[] = { path_of(extra_dir, ".") };
        const char *all[] = { archive("src/.") };
        char *made = path_of(work, adds[i]);
        CHECK_STATUS(kz_create(made, all, 1, &co, &r), KZ_OK, r);
        CHECK_STATUS(kz_add(made, more, 1, &co, &r), KZ_OK, r);
        CHECK_STATUS(kz_open(made, NULL, &a, &r), KZ_OK, r);
        char dir[64];
        snprintf(dir, sizeof dir, "added-%zu", i);
        char *target = fresh(dir);
        CHECK_STATUS(kz_extract(a, target, NULL, 0, &o, &r), KZ_OK, r);
        kz_close(a);
        CHECK(file_says(path_of(target, "hello.txt"), "replaced\n"), "%s: replaced", adds[i]);
        CHECK(file_says(path_of(target, "new.txt"), "new\n"), "%s: added", adds[i]);
        CHECK(same_file(archive("src/data/random.bin"), path_of(target, "data/random.bin")),
              "%s: the rest kept", adds[i]);
    }
}

static void zip64_when_needed(bool big)
{
    /* More than 65535 entries. */
    char *dir = fresh("many-files");
    for (int i = 0; i < 70000; i++) {
        char name[32];
        snprintf(name, sizeof name, "%02d", i / 1000);
        char *sub = path_of(dir, name);
        if (i % 1000 == 0)
            mkdir(sub, 0755);
        snprintf(name, sizeof name, "%05d", i);
        FILE *f = fopen(path_of(sub, name), "w");
        fprintf(f, "%d\n", i);
        fclose(f);
    }
    struct kz_result r;
    struct kz_create_options co;
    kz_create_options_default(&co);
    const char *sources[] = { path_of(dir, ".") };
    char *made = path_of(work, "many64.zip");
    CHECK_STATUS(kz_create(made, sources, 1, &co, &r), KZ_OK, r);
    kz_archive *a;
    CHECK_STATUS(kz_open(made, NULL, &a, &r), KZ_OK, r);
    CHECK(kz_entry_count(a) == 70070, "70070 entries, not %zu", kz_entry_count(a));
    kz_close(a);

    if (!big)
        return;
    /* A file of 4 GiB + 1 MiB (zeros, sparse here). */
    dir = fresh("big");
    char *huge = path_of(dir, "huge.bin");
    int fd = open(huge, O_CREAT | O_WRONLY, 0644);
    CHECK(fd >= 0 && ftruncate(fd, (4097ll << 20)) == 0, "sparse file");
    close(fd);
    co.level = 1;
    const char *one[] = { huge };
    static const char *const names[] = { "big.zip", "big.tar" };
    for (int i = 0; i < 2; i++) {
        made = path_of(work, names[i]);
        CHECK_STATUS(kz_create(made, one, 1, &co, &r), KZ_OK, r);
        CHECK_STATUS(kz_open(made, NULL, &a, &r), KZ_OK, r);
        CHECK(kz_entry_at(a, 0)->size == (4097ull << 20), "%s: the size", names[i]);
        struct kz_limits none = { 0 };
        CHECK_STATUS(kz_test(a, NULL, 0, &none, NULL, &r), KZ_OK, r);
        kz_close(a);
    }
    unlink(huge);
}

/* ------------------------------------------------- hardening (Dec 2026) -- */

struct notes {
    int leftovers;
    char last[512];
};

static void count_notes(enum kz_severity severity, const char *name, int status,
                        const char *message, void *user)
{
    struct notes *n = user;
    (void)severity;
    (void)status;
    if (strstr(message, "interrupted write") != NULL)
        n->leftovers++;
    snprintf(n->last, sizeof n->last, "%s: %s", name, message);
}

static void write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    CHECK(f != NULL, "can't write %s", path);
    if (f != NULL) {
        fputs(text, f);
        fclose(f);
    }
}

/* A temporary file left by an interrupted write is never deleted or used:
 * the new archive gets a name of its own, the leftovers are reported, and
 * an archive made of a folder never takes in its own temporary files. */
static void temporary_files_are_never_deleted(void)
{
    struct kz_result r;
    struct kz_create_options co;
    kz_create_options_default(&co);
    struct notes n = { 0, "" };
    co.callbacks.report = count_notes;
    co.callbacks.user = &n;
    char *dir = fresh("leftovers");
    write_text(path_of(dir, "keep.zip.kz-part"), "user data must survive\n");
    write_text(path_of(dir, "keep.zip.kz-part-1-0"), "another writer's\n");
    write_text(path_of(dir, "keep.zip.kz-old-1-0"), "an old archive\n");
    const char *sources[] = { archive("src/.") };
    CHECK_STATUS(kz_create(path_of(dir, "keep.zip"), sources, 1, &co, &r), KZ_OK, r);
    CHECK(file_says(path_of(dir, "keep.zip.kz-part"), "user data must survive\n"),
          "an old .kz-part is kept");
    CHECK(file_says(path_of(dir, "keep.zip.kz-part-1-0"), "another writer's\n"),
          "another .kz-part-* is kept");
    CHECK(file_says(path_of(dir, "keep.zip.kz-old-1-0"), "an old archive\n"), "a .kz-old-* is kept");
    CHECK(n.leftovers == 3, "3 leftovers reported, not %d (%s)", n.leftovers, n.last);
    /* kz_add too: the leftovers stay, the archive is rewritten. */
    const char *more[] = { archive("src/hello.txt") };
    n.leftovers = 0;
    CHECK_STATUS(kz_add(path_of(dir, "keep.zip"), more, 1, &co, &r), KZ_OK, r);
    CHECK(n.leftovers == 3, "kz_add reports them too (%d)", n.leftovers);
    CHECK(file_says(path_of(dir, "keep.zip.kz-part"), "user data must survive\n"),
          "kz_add keeps the old .kz-part");

    /* The folder itself into self.zip: its own leftovers stay out. */
    write_text(path_of(dir, "self.zip.kz-part-7-0"), "own leftover\n");
    const char *self[] = { path_of(dir, ".") };
    CHECK_STATUS(kz_create(path_of(dir, "self.zip"), self, 1, &co, &r), KZ_OK, r);
    kz_archive *a;
    CHECK_STATUS(kz_open(path_of(dir, "self.zip"), NULL, &a, &r), KZ_OK, r);
    if (a != NULL) {
        CHECK(kz_find(a, "self.zip.kz-part-7-0") < 0, "its own leftover is not taken in");
        CHECK(kz_find(a, "self.zip") < 0, "nor itself");
        CHECK(kz_find(a, "keep.zip") >= 0 && kz_find(a, "keep.zip.kz-part") >= 0,
              "other files are");
        kz_close(a);
    }
}

/* kz_name_fit: the rules are never skipped. */
static void names_fit_or_fail(void)
{
    struct kzp_fs windows;
    memset(&windows, 0, sizeof windows);
    windows.windows_names = true;
    char out[KZ_COMPONENT_MAX + 1];
    bool changed;
    const char *why;
    CHECK(kz_name_fit("plain.txt", &windows, out, sizeof out, &changed, &why) == KZ_OK &&
          !changed && strcmp(out, "plain.txt") == 0 && why == NULL, "unchanged: %s", out);
    CHECK(kz_name_fit("CON.txt", &windows, out, sizeof out, &changed, &why) == KZ_OK &&
          changed && strcmp(out, "CON_.txt") == 0, "CON.txt -> %s", out);
    CHECK(kz_name_fit("a. ", &windows, out, sizeof out, &changed, &why) == KZ_OK &&
          changed && strcmp(out, "a") == 0, "trailing dot and space -> %s", out);
    CHECK(kz_name_fit("...", &windows, out, sizeof out, &changed, &why) == KZ_OK &&
          changed && strcmp(out, "_") == 0, "only dots -> %s", out);
    CHECK(kz_name_fit("a\x01" "b", NULL, out, sizeof out, &changed, &why) == KZ_OK &&
          changed && strcmp(out, "a_b") == 0, "control character -> %s", out);
    char longname[400];
    memset(longname, 'x', 390);
    memcpy(longname + 390, ".txt", 5);
    CHECK(kz_name_fit(longname, NULL, out, sizeof out, &changed, &why) == KZ_OK && changed &&
          strlen(out) <= KZ_COMPONENT_MAX && strcmp(out + strlen(out) - 4, ".txt") == 0,
          "a long name is shortened, extension kept (%zu)", strlen(out));
    /* Too small a buffer: an error and "", never a cut name. */
    char small[4];
    CHECK(kz_name_fit("CON.txt", &windows, small, sizeof small, &changed, &why) ==
          KZ_ERR_NAME_TOO_LONG && small[0] == '\0' && !changed, "small buffer refused");
    CHECK(kz_name_fit("abcd", NULL, small, sizeof small, &changed, &why) == KZ_ERR_NAME_TOO_LONG,
          "exactly one too long");
    CHECK(kz_name_fit("abc", NULL, small, sizeof small, &changed, &why) == KZ_OK &&
          strcmp(small, "abc") == 0, "exactly fits");
}

static void sizes_format_without_overflow(void)
{
    char text[64];
    kz_format_size(999, text, sizeof text);
    CHECK(strcmp(text, "999 bytes") == 0, "%s", text);
    kz_format_size(1234567, text, sizeof text);
    CHECK(strcmp(text, "1.2 MB") == 0, "%s", text);
    kz_format_size(UINT64_MAX, text, sizeof text);
    CHECK(strcmp(text, "18446744.0 TB") == 0, "UINT64_MAX: %s", text);
    kz_format_size(UINT64_MAX / 10 + 1, text, sizeof text);   /* overflowed before */
    CHECK(strcmp(text, "1844674.4 TB") == 0, "past the old overflow: %s", text);
}

/* Many files: the duplicate check and kz_add's lookups are sorted, so
 * thousands of names are quick; and both still give the right answers. */
static void many_names(void)
{
    enum { MANY = 4000 };
    char *first = fresh("many-a");
    char *second = fresh("many-b");
    char name[64], text[64];
    for (int i = 0; i < MANY; i++) {
        snprintf(name, sizeof name, "file-%05d.txt", i);
        snprintf(text, sizeof text, "first %d\n", i);
        write_text(path_of(first, name), text);
        if (i % 2 == 0) {
            snprintf(text, sizeof text, "second %d\n", i);
            write_text(path_of(second, name), text);
        }
    }
    struct kz_result r;
    struct kz_create_options co;
    kz_create_options_default(&co);
    co.level = 0;
    const char *all[] = { path_of(first, ".") };
    char *made = path_of(work, "many.zip");
    CHECK_STATUS(kz_create(made, all, 1, &co, &r), KZ_OK, r);
    CHECK(r.files == MANY, "%lu files", (unsigned long)r.files);
    /* Half of them replaced by kz_add; the count stays. */
    const char *half[] = { path_of(second, ".") };
    CHECK_STATUS(kz_add(made, half, 1, &co, &r), KZ_OK, r);
    kz_archive *a;
    CHECK_STATUS(kz_open(made, NULL, &a, &r), KZ_OK, r);
    if (a != NULL) {
        CHECK(kz_entry_count(a) == MANY, "%lu entries after add, not %d", (unsigned long)kz_entry_count(a),
              MANY);
        kz_close(a);
    }
    char *target = fresh("many-out");
    struct kz_extract_options o = extract_options();
    CHECK_STATUS(kz_open(made, NULL, &a, &r), KZ_OK, r);
    if (a != NULL) {
        CHECK_STATUS(kz_extract(a, target, NULL, 0, &o, &r), KZ_OK, r);
        kz_close(a);
    }
    CHECK(file_says(path_of(target, "file-00000.txt"), "second 0\n"), "even: replaced");
    CHECK(file_says(path_of(target, "file-00001.txt"), "first 1\n"), "odd: kept");
    CHECK(file_says(path_of(target, "file-03998.txt"), "second 3998\n"), "the last even");

    /* Two sources of one name: refused, naming both. */
    const char *twice[] = { path_of(first, "file-00002.txt"), path_of(second, "file-00002.txt") };
    CHECK_STATUS(kz_create(path_of(work, "twice.zip"), twice, 2, &co, &r), KZ_ERR_EXISTS, r);
    CHECK(strstr(r.message, "many-a/file-00002.txt") != NULL &&
          strstr(r.message, "many-b/file-00002.txt") != NULL &&
          strstr(r.message, "many-a") < strstr(r.message, "many-b"),
          "both named, in order: %s", r.message);
    CHECK(!exists(path_of(work, "twice.zip")), "nothing made");
}

/* The sync before an archive takes its name (and at the end of an
 * extraction) failing - a disk that lost writes: create and add are
 * errors that leave the old archive exactly as it was and no temporary
 * file; extraction is an error that says the files may not all be on the
 * disk. Then the same with a real syncfs (KZ_HOST_SYNC=1): all done. */
static void a_failed_sync_is_an_error(void)
{
    struct kz_result r;
    struct kz_create_options co;
    kz_create_options_default(&co);
    const char *sources[] = { archive("src/.") };
    const char *dir = fresh("sync");
    char made[1024], copy[1024];
    snprintf(made, sizeof made, "%s/synced.zip", dir);
    snprintf(copy, sizeof copy, "%s/synced-before.zip", dir);
    CHECK_STATUS(kz_create(made, sources, 1, &co, &r), KZ_OK, r);
    co.replace = true;
    CHECK_STATUS(kz_create(copy, sources, 1, &co, &r), KZ_OK, r);

    setenv("KZ_HOST_SYNC_FAIL", "1", 1);
    const char *other[] = { archive("src/hello.txt") };
    CHECK_STATUS(kz_create(made, other, 1, &co, &r), KZ_ERR_IO, r);
    CHECK(strstr(r.message, "didn't reach the disk") != NULL &&
          strstr(r.message, "old one is kept") != NULL, "create says so: %s", r.message);
    CHECK(same_file(made, copy), "create: the old archive untouched");
    CHECK_STATUS(kz_add(made, other, 1, &co, &r), KZ_ERR_IO, r);
    CHECK(same_file(made, copy), "add: the old archive untouched");
    CHECK(!has_leftovers(dir), "no temporary archive");
    kz_archive *a;
    CHECK_STATUS(kz_open(made, NULL, &a, &r), KZ_OK, r);
    struct kz_extract_options o = extract_options();
    const char *target = fresh("sync-failed");
    CHECK_STATUS(kz_extract(a, target, NULL, 0, &o, &r), KZ_ERR_IO, r);
    CHECK(strstr(r.message, "may not all be on the disk") != NULL, "extract says so: %s",
          r.message);
    CHECK(!has_leftovers(target), "no temporary files");
    kz_close(a);
    unsetenv("KZ_HOST_SYNC_FAIL");

    setenv("KZ_HOST_SYNC", "1", 1);
    CHECK_STATUS(kz_add(made, other, 1, &co, &r), KZ_OK, r);
    CHECK_STATUS(kz_open(made, NULL, &a, &r), KZ_OK, r);
    CHECK_STATUS(kz_extract(a, fresh("synced"), NULL, 0, &o, &r), KZ_OK, r);
    kz_close(a);
    CHECK(tree_matches(archive("src"), path_of(work, "synced"), true, true), "synced round trip");
    unsetenv("KZ_HOST_SYNC");
}

static int remove_one(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
    (void)st; (void)flag; (void)ftw;
    return remove(path);
}

/* K1250: what group and others may read along the way to `dir` (x on
 * every folder from "/" to it, itself too), as kz_create works it out. */
static unsigned way_bits(const char *dir)
{
    char real[4096];
    if (realpath(dir, real) == NULL)
        return 0;
    unsigned bits = 0044;
    size_t n = strlen(real);
    for (size_t i = 1; i <= n; i++) {
        if (i < n && real[i] != '/')
            continue;
        char prefix[4096];
        memcpy(prefix, real, i);
        prefix[i] = '\0';
        struct stat st;
        if (lstat(prefix, &st) < 0)
            return 0;
        bits &= (st.st_mode & 0011u) << 2;
    }
    struct stat root;
    if (lstat("/", &root) < 0)
        return 0;
    return bits & ((root.st_mode & 0011u) << 2);
}

static unsigned mode_of(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 ? st.st_mode & 07777 : 07777;
}

/* K1250: new archives are private first, widened only to what every
 * source allows (audit 14 r2-lib L5: they were 0644 whatever went in). */
static void new_archives_are_only_as_shared_as_their_sources(void)
{
    struct kz_result r;
    struct kz_create_options co;
    kz_create_options_default(&co);
    char *dir = fresh("modes");
    unsigned way = way_bits(dir);
    char *open_a = strdup(path_of(dir, "open-a.txt"));
    char *open_b = strdup(path_of(dir, "open-b.txt"));
    char *group = strdup(path_of(dir, "group.txt"));
    char *secret = strdup(path_of(dir, "secret.txt"));
    char *closed = strdup(path_of(dir, "closed"));
    char *inside = strdup(path_of(closed, "inside.txt"));
    write_text(open_a, "a\n");
    write_text(open_b, "b\n");
    write_text(group, "g\n");
    write_text(secret, "s\n");
    chmod(open_a, 0644);
    chmod(open_b, 0664);
    chmod(group, 0640);
    chmod(secret, 0600);
    CHECK(mkdir(closed, 0755) == 0, "closed made");
    write_text(inside, "i\n");
    chmod(inside, 0644);
    chmod(closed, 0700);                /* an open file in a private folder */

    /* Readable by all: as readable as the way to it allows. */
    const char *opened[] = { open_a, open_b };
    char *made = path_of(dir, "open.zip");
    CHECK_STATUS(kz_create(made, opened, 2, &co, &r), KZ_OK, r);
    CHECK(mode_of(made) == (0600u | way), "open sources: %o, not %o", mode_of(made),
          0600u | way);
    /* One for the group only: the archive too. */
    const char *grouped[] = { open_a, group };
    made = path_of(dir, "group.tar");
    CHECK_STATUS(kz_create(made, grouped, 2, &co, &r), KZ_OK, r);
    CHECK(mode_of(made) == (0600u | (way & 0040u)), "a group file: %o", mode_of(made));
    /* One private file: private. */
    const char *mixed[] = { open_a, secret };
    made = path_of(dir, "secret.tar.gz");
    CHECK_STATUS(kz_create(made, mixed, 2, &co, &r), KZ_OK, r);
    CHECK(mode_of(made) == 0600u, "a private file: %o", mode_of(made));
    /* A private folder (its files open): private - also given as the file
     * inside it (the way to it is closed). */
    const char *folder[] = { closed };
    made = path_of(dir, "closed.zip");
    CHECK_STATUS(kz_create(made, folder, 1, &co, &r), KZ_OK, r);
    CHECK(mode_of(made) == 0600u, "a private folder: %o", mode_of(made));
    const char *within[] = { inside };
    made = path_of(dir, "within.gz");
    CHECK_STATUS(kz_create(made, within, 1, &co, &r), KZ_OK, r);
    CHECK(mode_of(made) == 0600u, "a file in a private folder: %o", mode_of(made));
    /* Replacing a private archive with open sources: never wider than the
     * one replaced; adding to it neither. */
    made = path_of(dir, "secret.tar.gz");
    co.replace = true;
    CHECK_STATUS(kz_create(made, opened, 2, &co, &r), KZ_OK, r);
    CHECK(mode_of(made) == 0600u, "replaced: %o", mode_of(made));
    co.replace = false;
    made = path_of(dir, "kept.tar");
    const char *one[] = { open_a };
    CHECK_STATUS(kz_create(made, one, 1, &co, &r), KZ_OK, r);
    chmod(made, 0600);
    const char *another[] = { open_b };
    CHECK_STATUS(kz_add(made, another, 1, &co, &r), KZ_OK, r);
    CHECK(mode_of(made) == 0600u, "added to: %o", mode_of(made));
    chmod(closed, 0755);                /* (WORK is cleared at the next run) */
    free(open_a);
    free(open_b);
    free(group);
    free(secret);
    free(closed);
    free(inside);
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        printf("usage: kondensar_test ARCHIVES WORK [big]\n");
        return 2;
    }
    archives = argv[1];
    work = argv[2];
    bool big = argc > 3 && strcmp(argv[3], "big") == 0;
    /* WORK starts empty (what a previous run left is cleared). */
    nftw(work, remove_one, 16, FTW_DEPTH | FTW_PHYS);
    if (mkdir(work, 0755) < 0) {
        printf("can't make %s: %s\n", work, strerror(errno));
        return 2;
    }

    host_made_archives_read_and_extract();
    links_and_devices_are_skipped();
    add_keeps_links_and_modes();
    the_names_in_the_list_are_capped();
    gathered_files_are_not_read_through_links();
    unsafe_names_are_refused();
    links_in_the_target_are_never_followed();
    encrypted_entries_are_refused();
    bombs_are_stopped();
    disk_limits_are_checked_first();
    names_are_decoded();
    existing_files();
    cancel_leaves_nothing_partial();
    create_and_round_trip();
    zip64_when_needed(big);
    temporary_files_are_never_deleted();
    names_fit_or_fail();
    sizes_format_without_overflow();
    many_names();
    a_failed_sync_is_an_error();
    new_archives_are_only_as_shared_as_their_sources();

    printf("kondensar host test: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
