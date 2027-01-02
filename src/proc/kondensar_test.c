/*
 * kondensar_test.c - /bin/kondensar (user/programs/kondensar, on the
 * library in user/lib/kondensar) run as the shell would run it, on the
 * archives tests/run-tests.sh put on the host-made FAT32 disk (Kovalen/kz,
 * which boot leaves where it is; tests/make-kondensar-archives.py made
 * them with the host's zip, tar and gzip, and byte by byte for the
 * hostile ones):
 *
 *   - the host's archives list, test and extract to the source again;
 *   - create -> extract -> compare, for zip, tar, tar.gz and gzip;
 *   - every safety rule refuses: zip slip, absolute names, links, bombs,
 *     a file too big for FAT32, too little space - and writes nothing;
 *   - a cancel (the test option, and a real Ctrl+C) leaves nothing half
 *     written;
 *   - files extracted by an account belong to it, mode 0644.
 *
 * The archives made here stay in "Kondensar Out" on the disk, where
 * run-tests.sh has the host's unzip -t, tar -tzf and gzip -t judge them
 * after the run. Without that disk (or its archives) there is nothing to
 * test.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/signal.h"
#include "fs/vfs.h"
#include "fs/tree.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "test/ktest.h"

#define OUT_DIR "/disk/Kondensar Out"
#define EXIT_OK        0
#define EXIT_SKIPPED   1
#define EXIT_USAGE     2
/* The library's statuses (user/include/kondensar.h): the exit codes. */
#define KZ_ERR_ENCRYPTED       24
#define KZ_ERR_UNSAFE_PATH     30
#define KZ_ERR_LINK            31
#define KZ_ERR_LIMIT           40
#define KZ_ERR_NO_SPACE        41
#define KZ_ERR_TOO_BIG_FOR_FS  42
#define KZ_ERR_CANCELLED       50

static char kz[FILE_PATH_MAX];          /* where the archives are */
static char work[FILE_PATH_MAX];        /* this run's own folder  */
static char *output;                    /* the last run's console output */

/* The archives' folder, if the disk has them. */
static bool find_archives(void)
{
    static const char *const places[] = { "/disk/Kovalen/kz", "/disk/kz" };
    struct file_info info;
    for (size_t i = 0; i < 2; i++) {
        char probe[FILE_PATH_MAX];
        ksnprintf(probe, sizeof probe, "%s/names.txt", places[i]);
        if (vfs_stat(probe, &info) == 0) {
            strlcpy(kz, places[i], sizeof kz);
            return true;
        }
    }
    return false;
}

static const char *at(const char *base, const char *name)
{
    static char buffers[16][FILE_PATH_MAX];
    static unsigned next;
    char *out = buffers[next++ % 16];
    ksnprintf(out, FILE_PATH_MAX, "%s/%s", base, name);
    return out;
}

/* Run kondensar as `who`, its output kept in `output` (and shown when a
 * check fails). The exit code, or a negative error. */
/* Start kondensar as `who` with its output going to a file and its input
 * an empty file: a program the test starts is not the console's
 * foreground one, and reading the keyboard (kondensar looks for Esc)
 * would wait until it were. */
static int start(struct cred who, const char *const *argv, size_t argc, struct process **out)
{
    struct vfs_file *log, *in;
    int err = vfs_open("/tmp/kondensar-test.out", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log);
    if (err < 0)
        return err;
    err = vfs_open("/tmp/kondensar-test.in", FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE,
                   &in);
    if (err < 0) {
        vfs_close(log);
        return err;
    }
    struct spawn_std std = {
        .object = { &in->object, &log->object, &log->object },
        .rights = { RIGHT_READ, RIGHT_WRITE, RIGHT_WRITE },
    };
    err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &who, &std, out);
    vfs_close(log);
    vfs_close(in);
    return err;
}

static int run(struct cred who, const char *const *argv, size_t argc)
{
    kfree(output);
    output = NULL;
    struct process *p;
    int err = start(who, argv, argc, &p);
    if (err < 0)
        return err;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(300000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, timer_deadline_ms(10000));
        code = -ETIMEDOUT;
    }
    process_release(p);
    void *data;
    size_t size;
    if (vfs_read_whole("/tmp/kondensar-test.out", 1 << 20, &data, &size) == 0) {
        output = kmalloc(size + 1);
        if (output != NULL) {
            memcpy(output, data, size);
            output[size] = '\0';
        }
        kfree(data);
    }
    return code;
}

#define KZ(who, ...) ({                                                      \
    const char *kz_argv_[] = { "kondensar", __VA_ARGS__ };                   \
    run(who, kz_argv_, sizeof kz_argv_ / sizeof kz_argv_[0]);                \
})

/* A check on kondensar's exit code that shows what it said. */
#define KCHECK_RUN(code, want) do {                                          \
    int got_ = (code);                                                       \
    if (got_ != (want))                                                      \
        kprintf("kondensar said:\n%s\n", output ? output : "(nothing)");    \
    KCHECK_EQ(got_, want);                                                   \
} while (0)

static bool said(const char *part)
{
    return output != NULL && strstr(output, part) != NULL;
}

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_lstat(path, &info) == 0;
}

static bool same_file(const char *a, const char *b)
{
    void *da = NULL, *db = NULL;
    size_t na = 0, nb = 0;
    bool same = vfs_read_whole(a, 8 << 20, &da, &na) == 0 &&
                vfs_read_whole(b, 8 << 20, &db, &nb) == 0 && na == nb &&
                memcmp(da, db, na) == 0;
    kfree(da);
    kfree(db);
    return same;
}

/* Things in a folder, all depths (-1: can't be read); `leftovers` counts
 * the temporary files among them. */
static long count_tree(const char *dir, long *leftovers)
{
    struct vfs_file *f;
    if (vfs_open(dir, FILE_READ | FILE_DIRECTORY, &f) < 0)
        return -1;
    struct file_entry *e = kmalloc(sizeof *e);
    char *sub = kmalloc(FILE_PATH_MAX);
    long n = 0;
    while (e != NULL && sub != NULL && vfs_readdir(f, e) == 1) {
        if (strcmp(e->name, ".") == 0 || strcmp(e->name, "..") == 0)
            continue;
        n++;
        if (leftovers && (strstr(e->name, ".kzpart") || strstr(e->name, ".kz-part")))
            (*leftovers)++;
        if (e->type == FILE_TYPE_DIR) {
            ksnprintf(sub, FILE_PATH_MAX, "%s/%s", dir, e->name);
            long inside = count_tree(sub, leftovers);
            n += inside > 0 ? inside : 0;
        }
    }
    kfree(sub);
    kfree(e);
    vfs_close(f);
    return n;
}

/* Each name of names.txt (the source tree) is in `out`, the same; with
 * `whole`, nothing is missing and there is nothing else. Without, only
 * that what is there is whole. */
static bool matches_source(const char *out, bool whole)
{
    void *data;
    size_t size;
    if (vfs_read_whole(at(kz, "names.txt"), 64 * 1024, &data, &size) < 0)
        return false;
    char *text = kmalloc(size + 1);
    memcpy(text, data, size);
    text[size] = '\0';
    kfree(data);
    bool ok = true;
    long expected = 0;
    char *src = kmalloc(FILE_PATH_MAX), *got = kmalloc(FILE_PATH_MAX);
    for (char *line = text, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next)
            *next++ = '\0';
        size_t n = strlen(line);
        if (n == 0)
            continue;
        expected++;
        bool folder = line[n - 1] == '/';
        if (folder)
            line[n - 1] = '\0';
        ksnprintf(src, FILE_PATH_MAX, "%s/src/%s", kz, line);
        ksnprintf(got, FILE_PATH_MAX, "%s/%s", out, line);
        struct file_info info;
        if (vfs_lstat(got, &info) < 0) {
            if (whole) {
                kprintf("    %s: missing\n", got);
                ok = false;
            }
        } else if (folder ? info.type != FILE_TYPE_DIR : !same_file(src, got)) {
            kprintf("    %s: not as in the source\n", got);
            ok = false;
        }
    }
    kfree(src);
    kfree(got);
    kfree(text);
    long left = 0;
    long count = count_tree(out, &left);
    if (left != 0 || (whole && count != expected)) {
        kprintf("    %s: %ld things (%ld temporary), not %ld\n", out, count, left, expected);
        ok = false;
    }
    return ok;
}

/* A new empty folder in this run's own one. */
static const char *fresh(const char *name)
{
    const char *path = at(work, name);
    vfs_mkdir(path);
    return path;
}

/* false: no archives on this disk (nothing to test), or a failure
 * already reported to ctx. */
static bool setup(struct ktest_context *ctx)
{
    struct fs_info info;
    if (vfs_mounted_at("/disk") == NULL || vfs_statfs("/disk", &info) < 0 ||
        strcmp(info.label, "HOSTFAT") != 0 || !find_archives())
        return false;
    /* the last test's folder goes first: left there, the extracted trees
     * filled the shared test disk (18 MiB by TK6) */
    if (work[0] != '\0') {
        int err = tree_delete(work, NULL);
        if (err < 0 && err != -ENOENT) {
            ktest_fail(ctx, __FILE__, __LINE__, "the last test's %s stays (%d)", work, err);
            return false;
        }
    }
    static unsigned runs;
    ksnprintf(work, sizeof work, "/disk/kzt%u", runs++);
    vfs_mkdir(work);
    return true;
}

/*
 * What the tests put in /tmp (it is RAM, for every later test: the runner
 * fails a test that leaves file data there, src/test/ktest.c; K654):
 * kondensar's output and input files and the folders the ramfs cases
 * extract into. Deleted after every test, passed or failed.
 */
static void leave_tmp_clean(struct ktest_context *ctx)
{
    static const char *const ours[] = {
        "/tmp/kondensar-test.out", "/tmp/kondensar-test.in", "/tmp/kzlink", "/tmp/kzowner",
    };
    for (size_t i = 0; i < sizeof ours / sizeof ours[0]; i++) {
        int err = tree_delete(ours[i], NULL);
        if (err < 0 && err != -ENOENT)
            ktest_fail(ctx, __FILE__, __LINE__, "%s stays in /tmp (%d)", ours[i], err);
    }
}

/* A Kondensar test: nothing to do without the archives (setup), and
 * /tmp left clean after its body - a failed check returns from the body,
 * not from the test. */
#define KZ_TEST(name)                                                        \
    static void name##_body(struct ktest_context *ktest_ctx);                \
    KTEST(name)                                                              \
    {                                                                        \
        if (!setup(ktest_ctx))                                               \
            return;                                                          \
        name##_body(ktest_ctx);                                              \
        leave_tmp_clean(ktest_ctx);                                          \
    }                                                                        \
    static void name##_body(__attribute__((unused)) struct ktest_context *ktest_ctx)

/* ------------------------------------------------------------- the tests -- */

/* Does kondensar's output hold a terminal control: a byte below 0x20
 * other than '\n', DEL, a C1 control in UTF-8 (C2 80..9F) or a bare
 * 0x80..0x9F? */
static bool output_has_controls(void)
{
    if (output == NULL)
        return false;
    for (const unsigned char *p = (const unsigned char *)output; *p != '\0'; p++) {
        if ((*p < 0x20 && *p != '\n') || *p == 0x7F)
            return true;
        if (*p == 0xC2 && p[1] >= 0x80 && p[1] <= 0x9F)
            return true;
        if (*p >= 0x80 && *p <= 0x9F && (p == (const unsigned char *)output || p[-1] < 0xC0))
            return true;
    }
    return false;
}

static size_t output_lines(void)
{
    size_t n = 0;
    for (const char *p = output; p != NULL && *p != '\0'; p++)
        n += *p == '\n';
    return n;
}

/*
 * Names from an archive reach the terminal as text (audit 18 M5, K1874):
 * ESC sequences (erase a line, move up), a C1 CSI and a newline in entry
 * names are printed escaped by every command that shows them - list,
 * list -q, test, a dry-run extract's progress - so a name can't hide
 * other entries or forge a line.
 */
KZ_TEST(kondensar_prints_archive_names_without_terminal_controls)
{
    static const char *const lists[][3] = {
        { "list", NULL, NULL }, { "list", "-q", NULL }, { "test", NULL, NULL },
    };
    for (size_t i = 0; i < sizeof lists / sizeof lists[0]; i++) {
        if (lists[i][1] != NULL)
            KCHECK_RUN(KZ(CRED_ROOT, lists[i][0], lists[i][1], at(kz, "ctlnames.zip")), EXIT_OK);
        else
            KCHECK_RUN(KZ(CRED_ROOT, lists[i][0], at(kz, "ctlnames.zip")), EXIT_OK);
        if (output_has_controls())
            kprintf("kondensar %s printed a control:\n%s\n", lists[i][0], output);
        KCHECK(!output_has_controls());
    }
    /* list -q: one line per entry, the newline in a name written \x0a. */
    KCHECK_RUN(KZ(CRED_ROOT, "list", "-q", at(kz, "ctlnames.zip")), EXIT_OK);
    KCHECK_EQ(output_lines(), 3);
    KCHECK(said("hide\\x1b[2K\\x1b[1Aevil.txt"));
    KCHECK(said("c1-\\u009b2J.txt"));
    KCHECK(said("two\\x0alines.txt"));
    /* A dry run: names FAT or ext4 can't hold may be renamed (a note,
     * exit 0) or skipped (exit 1); either way only escaped words. */
    int code = KZ(CRED_ROOT, "extract", at(kz, "ctlnames.zip"), "-C", OUT_DIR "/ctl",
                  "--dry-run");
    if (code != EXIT_OK && code != EXIT_SKIPPED)
        kprintf("kondensar extract --dry-run: exit %d:\n%s\n", code, output ? output : "");
    KCHECK(code == EXIT_OK || code == EXIT_SKIPPED);
    KCHECK(!output_has_controls());
}

KZ_TEST(kondensar_reads_and_extracts_the_hosts_archives)
{
    KCHECK_RUN(KZ(CRED_ROOT), EXIT_OK);                   /* help */
    KCHECK(said("kondensar list"));
    KCHECK_RUN(KZ(CRED_ROOT, "frobnicate"), EXIT_USAGE);

    KCHECK_RUN(KZ(CRED_ROOT, "list", at(kz, "good.zip")), EXIT_OK);
    KCHECK(said("docs/deep/er/still/notes.txt"));
    KCHECK(said("data/random.bin"));
    KCHECK(said(", 7 files,"));
    KCHECK_RUN(KZ(CRED_ROOT, "list", at(kz, "good.tar.gz")), EXIT_OK);
    KCHECK(said("tar.gz"));
    KCHECK(said("./docs/readme.md"));

    static const char *const names[] = {
        "good.zip", "stored.zip", "zip64.zip", "good.tar", "good.tar.gz", "good.tgz",
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        KCHECK_RUN(KZ(CRED_ROOT, "test", "-q", at(kz, names[i])), EXIT_OK);
        KCHECK(said("is fine"));
        char dir[32];
        ksnprintf(dir, sizeof dir, "read%zu", i);
        const char *target = fresh(dir);
        KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, names[i]), "-C", target, "--skip"), EXIT_OK);
        KCHECK(said("extract  100%"));
        if (!matches_source(target, true))
            KCHECK(!"extracted as the source");
    }
    /* Data descriptors (no empty folder in that one). */
    const char *target = fresh("stream");
    KCHECK_RUN(KZ(CRED_ROOT, "extract", "-q", at(kz, "stream.zip"), "-C", target), EXIT_OK);
    KCHECK(matches_source(target, false));
    KCHECK(exists(at(target, "data/zeros.bin")));
    /* One entry, and gzip. */
    target = fresh("one");
    KCHECK_RUN(KZ(CRED_ROOT, "extract", "-q", at(kz, "good.zip"), "docs/readme.md", "-C", target),
               EXIT_OK);
    KCHECK_EQ(count_tree(target, NULL), 2);
    KCHECK_RUN(KZ(CRED_ROOT, "extract", "-q", at(kz, "hello.txt.gz"), "-C", target), EXIT_OK);
    KCHECK(same_file(at(target, "hello.txt"), at(kz, "src/hello.txt")));
    /* Links and FIFOs in a tar: skipped, never made (exit 1: skipped). */
    target = fresh("special");
    KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, "special.tar"), "-C", target), EXIT_SKIPPED);
    KCHECK(said("skipped"));
    KCHECK(exists(at(target, "real.txt")));
    KCHECK(!exists(at(target, "link")));
    KCHECK(!exists(at(target, "hard.txt")));
    KCHECK(!exists(at(target, "fifo")));
    KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, "symlink.zip"), "-C", fresh("symzip")),
               EXIT_SKIPPED);
    KCHECK(!exists(at(work, "symzip/link")));
    /* Long names, and CP437 and UTF-8 ones. */
    target = fresh("long");
    KCHECK_RUN(KZ(CRED_ROOT, "extract", "-q", at(kz, "pax.tar"), "-C", target), EXIT_OK);
    KCHECK_RUN(KZ(CRED_ROOT, "extract", "-q", at(kz, "gnu.tar"), "-C", target, "--overwrite"),
               EXIT_OK);
    KCHECK(exists(at(target, "a-folder-with-a-rather-long-name/a-folder-with-a-rather-long-name/"
                             "a-folder-with-a-rather-long-name")));
    target = fresh("names");
    KCHECK_RUN(KZ(CRED_ROOT, "extract", "-q", at(kz, "cp437.zip"), "-C", target), EXIT_OK);
    KCHECK(exists(at(target, "caf\xc3\xa9.txt")));
    KCHECK_RUN(KZ(CRED_ROOT, "extract", "-q", at(kz, "utf8.zip"), "-C", target), EXIT_OK);
    KCHECK(exists(at(target, "caf\xc3\xa9-\xe5\x90\x8d\xe5\x89\x8d.txt")));
    /* FAT's rules: renamed with a note, or refused. */
    target = fresh("fatnames");
    KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, "fatnames.zip"), "-C", target), EXIT_OK);
    KCHECK(said("3 renamed"));
    KCHECK(exists(at(target, "what_.txt")));
    KCHECK(exists(at(target, "CON_.txt")));
    target = fresh("fatstrict");
    KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, "fatnames.zip"), "-C", target, "--strict-names"),
               32);
    KCHECK_EQ(count_tree(target, NULL), 0);
}

KZ_TEST(kondensar_creates_what_it_and_the_host_can_read_back)
{
    vfs_mkdir(OUT_DIR);
    static const char *const made[] = { "made.zip", "made.tar", "made.tar.gz" };
    const char *source = at(kz, "src/.");
    for (size_t i = 0; i < 3; i++) {
        char archive[FILE_PATH_MAX];
        ksnprintf(archive, sizeof archive, "%s/%s", OUT_DIR, made[i]);
        KCHECK_RUN(KZ(CRED_ROOT, "create", archive, source, "--replace"), EXIT_OK);
        KCHECK(said("create   100%"));
        KCHECK(said("verify"));
        KCHECK(said("(tested)"));
        /* Again without --replace: refused, the old one kept. */
        KCHECK_RUN(KZ(CRED_ROOT, "create", archive, source), 34);
        char dir[32];
        ksnprintf(dir, sizeof dir, "round%zu", i);
        const char *target = fresh(dir);
        KCHECK_RUN(KZ(CRED_ROOT, "extract", "-q", archive, "-C", target), EXIT_OK);
        if (!matches_source(target, true))
            KCHECK(!"round trip");
        long left = 0;
        count_tree(OUT_DIR, &left);
        KCHECK_EQ(left, 0);
    }
    KCHECK_RUN(KZ(CRED_ROOT, "create", OUT_DIR "/made.gz", at(kz, "src/docs/readme.md"),
                  "--replace", "-9"), EXIT_OK);
    const char *target = fresh("gzround");
    KCHECK_RUN(KZ(CRED_ROOT, "extract", "-q", OUT_DIR "/made.gz", "-C", target), EXIT_OK);
    KCHECK(same_file(at(target, "readme.md"), at(kz, "src/docs/readme.md")));
    /* add: into a copy (the host checks made.zip as made). */
    const char *copy = at(work, "add.zip");
    KCHECK_RUN(KZ(CRED_ROOT, "create", "-q", copy, at(kz, "src/hello.txt")), EXIT_OK);
    KCHECK_RUN(KZ(CRED_ROOT, "add", "-q", copy, at(kz, "src/docs")), EXIT_OK);
    KCHECK_RUN(KZ(CRED_ROOT, "list", copy), EXIT_OK);
    KCHECK(said("hello.txt"));
    KCHECK(said("docs/deep/er/still/notes.txt"));
    KCHECK_EQ(vfs_sync_all(), 0);
}

KZ_TEST(kondensar_refuses_every_unsafe_archive)
{
    /* Zip slip, absolute names, drive letters, backslashes: nothing is
     * written, inside the target or out of it. */
    static const char *const unsafe[] = {
        "slip.zip", "abs.zip", "drive.zip", "backslash.zip", "slip.tar", "abs.tar",
    };
    for (size_t i = 0; i < sizeof unsafe / sizeof unsafe[0]; i++) {
        char dir[32];
        ksnprintf(dir, sizeof dir, "unsafe%zu", i);
        fresh(dir);
        char inner[FILE_PATH_MAX];
        ksnprintf(inner, sizeof inner, "%s/%s/in", work, dir);
        vfs_mkdir(inner);
        KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, unsafe[i]), "-C", inner), KZ_ERR_UNSAFE_PATH);
        KCHECK(said("nothing was extracted"));
        KCHECK_EQ(count_tree(at(work, dir), NULL), 1);
        /* --skip-bad: the harmless entry only. */
        KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, unsafe[i]), "-C", inner, "--skip-bad"),
                   EXIT_SKIPPED);
        KCHECK(exists(at(inner, "ok.txt")));
        KCHECK_EQ(count_tree(at(work, dir), NULL), 2);
    }
    KCHECK(!exists(at(work, "evil.txt")));
    KCHECK(!exists("/disk/evil.txt"));
    KCHECK(!exists("/tmp/evil.txt"));
    KCHECK(!exists("/evil.txt"));

    /* Encrypted. */
    const char *target = fresh("encrypted");
    KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, "encrypted.zip"), "-C", target), KZ_ERR_ENCRYPTED);
    KCHECK(said("encrypt"));
    KCHECK_EQ(count_tree(target, NULL), 0);

    /* Bombs: the ratio, a lying size, the count, the total. */
    target = fresh("bomb");
    KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, "bomb.zip"), "-C", target), KZ_ERR_LIMIT);
    KCHECK_RUN(KZ(CRED_ROOT, "test", at(kz, "bomb.zip")), KZ_ERR_LIMIT);
    KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, "liar.zip"), "-C", target, "--max-ratio", "0"),
               21);                                       /* corrupt */
    KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, "many.zip"), "-C", target, "--max-entries", "1000"),
               KZ_ERR_LIMIT);
    KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, "good.zip"), "-C", target, "--max-size", "1M"),
               KZ_ERR_LIMIT);
    long left = 0;
    KCHECK_EQ(count_tree(target, &left), 0);

    /* FAT32: 4 GiB + 1 MiB can't be; named before anything is written. */
    target = fresh("fat32");
    KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, "big4g.zip"), "-C", target, "--no-limits"),
               KZ_ERR_TOO_BIG_FOR_FS);
    KCHECK(said("huge.bin"));
    KCHECK_EQ(count_tree(target, NULL), 0);

    /* 1024 MiB on a 768 MiB disk. */
    target = fresh("nospace");
    KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, "nospace.zip"), "-C", target, "--max-ratio", "0"),
               KZ_ERR_NO_SPACE);
    KCHECK(said("not enough space"));
    KCHECK_EQ(count_tree(target, NULL), 0);

    /* A link in the target where a folder of the archive goes: on a file
     * system that has links (ramfs). Nothing goes through it. */
    vfs_mkdir("/tmp/kzlink");
    vfs_mkdir("/tmp/kzlink/elsewhere");
    vfs_mkdir("/tmp/kzlink/target");
    if (vfs_symlink("/tmp/kzlink/elsewhere", "/tmp/kzlink/target/docs") == 0) {
        KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, "good.zip"), "-C", "/tmp/kzlink/target"),
                   KZ_ERR_LINK);
        KCHECK(said("link"));
        KCHECK_EQ(count_tree("/tmp/kzlink/elsewhere", NULL), 0);
        KCHECK_EQ(count_tree("/tmp/kzlink/target", NULL), 1);
    }
}

KZ_TEST(kondensar_cancel_leaves_nothing_partial)
{
    /* Cancelled 300 KiB in (as Esc would; the option makes it repeatable). */
    const char *target = fresh("cancel");
    KCHECK_RUN(KZ(CRED_ROOT, "extract", at(kz, "stored.zip"), "-C", target,
                  "--test-cancel-after", "300K"), KZ_ERR_CANCELLED);
    KCHECK(said("cancelled"));
    KCHECK(matches_source(target, false));      /* what's there is whole; no temporary */
    long left = 0;
    KCHECK(count_tree(target, &left) < 13);
    KCHECK_EQ(left, 0);
    /* Creating, cancelled: no archive, no temporary file. */
    KCHECK_RUN(KZ(CRED_ROOT, "create", at(work, "cancelled.zip"), at(kz, "src/."), "-0",
                  "--test-cancel-after", "300K"), KZ_ERR_CANCELLED);
    KCHECK(!exists(at(work, "cancelled.zip")));
    long cancel_left = 0;                       /* "cancelled.zip.kz-part-PID-N" */
    count_tree(work, &cancel_left);
    KCHECK_EQ(cancel_left, 0);

    /* A real Ctrl+C (SIGINT, as the console sends it) while 4 GiB is read. */
    const char *argv[] = { "kondensar", "test", at(kz, "big4g.zip"), "--no-limits", "-q" };
    struct process *p;
    KCHECK_EQ(start(CRED_ROOT, argv, 5, &p), 0);
    uint64_t deadline = timer_deadline_ms(60000);
    while (timer_ticks() < deadline &&
           __atomic_load_n(&p->signals.actions[SIGINT].handler, __ATOMIC_ACQUIRE) <= SIGNAL_IGNORE)
        thread_sleep_ms(10);
    thread_sleep_ms(500);
    signal_send_tree(p, SIGINT);
    int code = -1;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(60000)), 0);
    process_release(p);
    KCHECK_EQ(code, KZ_ERR_CANCELLED);
}

KZ_TEST(kondensar_files_belong_to_whoever_extracts)
{
    /* As an ordinary account, on a file system with owners (ramfs). */
    vfs_mkdir("/tmp/kzowner");
    vfs_chmod("/tmp/kzowner", 0777);
    void *data;
    size_t size;
    KCHECK_EQ(vfs_read_whole(at(kz, "special.tar"), 1 << 20, &data, &size), 0);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/tmp/kzowner/special.tar", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f),
              0);
    KCHECK_EQ(vfs_write(f, data, size), (long)size);
    vfs_close(f);
    kfree(data);
    vfs_chmod("/tmp/kzowner/special.tar", 0644);
    vfs_mkdir("/tmp/kzowner/out");
    vfs_chmod("/tmp/kzowner/out", 0777);
    KCHECK_RUN(KZ(CRED_USER, "extract", "/tmp/kzowner/special.tar", "-C", "/tmp/kzowner/out"),
               EXIT_SKIPPED);
    struct file_info info;
    KCHECK_EQ(vfs_stat("/tmp/kzowner/out/real.txt", &info), 0);
    KCHECK_EQ(info.uid, UID_USER);
    KCHECK_EQ(info.mode & 07777, 0644);
    KCHECK(!exists("/tmp/kzowner/out/link"));
}
