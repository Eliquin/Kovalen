/*
 * transfertest - the transfer engine on Kovalen's real file systems
 * (user/transfer; docs/TRANSFERS.md section 8). The host test proves
 * the engine's rules on an in-memory disk; this proves its disk side
 * (engine_kovalen.c) on the kernel: the confined calls (K3), Replace
 * with EXPECT (K2), the verify read-back from the disk (K4), times to
 * the nanosecond, permissions, links, the reader thread, the journal
 * file and a resume from it.
 *
 *   transfertest [VOLUME]   jobs inside /tmp (RAM), and when VOLUME is
 *                           given (the test disk, FAT32) between the two:
 *                           a copy with verify, a move across volumes,
 *                           FAT's rules.
 *   transfertest fileops-private-folder   a folder copied by fileops
 *                           is private from its create (K1459; run by a
 *                           kernel test with the fault switch).
 *   transfertest sums-left-out   `transfer sums` against a stand-in
 *                           transfer service that sends a checksum with
 *                           an empty path (K1540; `sums-standin NAME` is
 *                           the stand-in itself).
 *   transfertest bench      the engine's speed in /tmp, next to a plain
 *                           copy loop doing the same work (the same
 *                           buffer size, a sync per file): one big file
 *                           with and without verify, many small files,
 *                           a move by rename, a delete. Lines "transfer
 *                           bench LABEL VALUE UNIT"; the kernel bench
 *                           fs.transfer reports them (docs/BENCHMARKS.md).
 *
 * Exit code = number of failures (0 = all passed). The kernel test
 * transfer_engine_works_on_ram_and_fat runs it.
 */
#include "kovalen.h"
#include "fileops/fileops.h"
#include "transfer/engine.h"
#include "transfer/engine_kovalen.h"
#include "transfer/journal.h"
#include "transfer/client.h"
#include "command.h"

static int failures;

#define CHECK(c) do {                                                         \
    if (!(c)) {                                                               \
        failures++;                                                           \
        printf("transfertest: line %d: FAILED: %s\n", __LINE__, #c);          \
    }                                                                         \
} while (0)

static char root[FILE_PATH_MAX];        /* this run's folder in /tmp        */

static void put(const char *path, const char *text)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    if (h < 0)
        return;
    CHECK(file_write(h, text, strlen(text)) == (long)strlen(text));
    handle_close(h);
}

/* Is `path` a file holding exactly `text`? */
static bool holds(const char *path, const char *text)
{
    char buf[256];
    int h = file_open(path, FILE_READ | FILE_NOFOLLOW);
    if (h < 0)
        return false;
    long n = file_read(h, buf, sizeof buf - 1);
    handle_close(h);
    if (n < 0)
        return false;
    buf[n] = '\0';
    return strcmp(buf, text) == 0;
}

static bool there(const char *path)
{
    struct file_info info;
    return file_lstat(path, &info) == 0;
}

static void set_time(const char *path, int64_t s, uint32_t ns)
{
    struct file_times t = { .modified = s, .modified_ns = ns, .accessed_ns = FILE_TIME_OMIT };
    CHECK(syscall4(SYS_FILE_TIMES, FILE_TIMES_SET, path, &t, 0) == 0);
}

static struct file_times times_of(const char *path)
{
    struct file_times t = { 0 };
    syscall4(SYS_FILE_TIMES, FILE_TIMES_GET, path, &t, FILE_TIMES_NOFOLLOW);
    return t;
}

/* Remove a tree this test made (deepest first). */
static void wipe(const char *path)
{
    struct file_info info;
    if (file_lstat(path, &info) < 0)
        return;
    if (info.type != FILE_TYPE_DIR) {
        file_delete(path);
        return;
    }
    int d = file_open(path, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW);
    if (d >= 0) {
        struct file_entry e;
        char child[FILE_PATH_MAX];
        while (dir_read(d, &e) > 0) {
            if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0)
                continue;
            snprintf(child, sizeof child, "%s/%s", path, e.name);
            wipe(child);
        }
        handle_close(d);
    }
    dir_delete(path);
}

static void p(char *out, const char *a, const char *b)
{
    snprintf(out, FILE_PATH_MAX, "%s/%s", a, b);
}

/* A source tree: tree/a.txt, tree/sub/b.txt, tree/link -> a.txt. */
static void make_tree(const char *at)
{
    char x[FILE_PATH_MAX];
    CHECK(dir_create(at) == 0);
    p(x, at, "a.txt");
    put(x, "alpha");
    set_time(x, 1700000000, 123456789);
    file_chmod(x, 0640);
    p(x, at, "sub");
    CHECK(dir_create(x) == 0);
    p(x, at, "sub/b.txt");
    put(x, "bravo-bravo");
    p(x, at, "link");
    file_symlink("a.txt", x);
}

struct job {
    struct tj_job j;
    struct te_kovalen k;
    struct te_engine e;
};

static int job_start(struct job *b, enum tj_op op, enum tj_conflict rule, uint32_t flags,
                     const char *source, const char *dest, const char *trash)
{
    char journal[FILE_PATH_MAX];
    p(journal, root, "job.ktj");
    file_delete(journal);
    memset(b, 0, sizeof *b);
    int err = te_kovalen_init(&b->k, journal, trash);
    if (err == 0)
        err = tj_init(&b->j, op, rule, flags, 1, dest, true);
    if (err == 0)
        err = tj_add_source(&b->j, source);
    if (err == 0)
        err = te_open(&b->e, &b->j, &b->k.fs);
    return err;
}

static void job_end(struct job *b)
{
    te_close(&b->e);
    te_kovalen_free(&b->k);
    tj_free(&b->j);
}

/* A copy inside one volume, verified: data, times to the nanosecond,
 * permissions, links, no .kpart left. */
static void test_copy(const char *src_vol, const char *dst_vol, bool unix_names)
{
    char src[FILE_PATH_MAX], dst[FILE_PATH_MAX], x[FILE_PATH_MAX];
    p(src, src_vol, "tt-src");
    p(dst, dst_vol, "tt-dst");
    wipe(src);
    wipe(dst);
    make_tree(src);
    CHECK(dir_create(dst) == 0);
    struct job b;
    CHECK(job_start(&b, TJ_COPY, TJ_ASK, TJ_VERIFY, src, dst, NULL) == 0);
    enum te_result r = te_run(&b.e);
    if (unix_names) {
        CHECK(r == TE_FINISHED);
    } else {
        /* FAT keeps no links: the link waits for the person, the rest is done. */
        CHECK(r == TE_WAITING_FOR_YOU && b.j.aside == 1);
    }
    p(x, dst, "tt-src/a.txt");
    CHECK(holds(x, "alpha"));
    struct file_times t = times_of(x);
    if (unix_names) {
        CHECK(t.modified == 1700000000 && t.modified_ns == 123456789);
        struct file_info info;
        CHECK(file_lstat(x, &info) == 0 && (info.mode & 0777) == 0640);
        p(x, dst, "tt-src/link");
        char target[64];
        CHECK(file_readlink(x, target, sizeof target) == 5 && strcmp(target, "a.txt") == 0);
    } else {
        CHECK(t.modified == 1700000000);                /* 2-second steps */
    }
    p(x, dst, "tt-src/sub/b.txt");
    CHECK(holds(x, "bravo-bravo"));
    p(x, src, "a.txt");
    CHECK(holds(x, "alpha"));                           /* a copy keeps its source */
    CHECK(b.e.progress.bytes_done == 5 + 11);
    job_end(&b);
    wipe(src);
    wipe(dst);
}

/* A move: one rename on one volume; copied, verified and deleted across. */
static void test_move(const char *src_vol, const char *dst_vol)
{
    char src[FILE_PATH_MAX], dst[FILE_PATH_MAX], x[FILE_PATH_MAX];
    p(src, src_vol, "tt-msrc");
    p(dst, dst_vol, "tt-mdst");
    wipe(src);
    wipe(dst);
    CHECK(dir_create(src) == 0);
    p(x, src, "f.txt");
    put(x, "moved text");
    p(x, src, "inner");
    CHECK(dir_create(x) == 0);
    p(x, src, "inner/g.txt");
    put(x, "g");
    CHECK(dir_create(dst) == 0);
    struct job b;
    CHECK(job_start(&b, TJ_MOVE, TJ_ASK, 0, src, dst, NULL) == 0);
    CHECK(te_run(&b.e) == TE_FINISHED);
    CHECK(!there(src));
    p(x, dst, "tt-msrc/f.txt");
    CHECK(holds(x, "moved text"));
    p(x, dst, "tt-msrc/inner/g.txt");
    CHECK(holds(x, "g"));
    CHECK(b.e.kept_sources == 0);
    job_end(&b);
    wipe(dst);
}

/* A conflict waits; Replace then puts the old file in the Trash (or,
 * without one, replaces it in one step with EXPECT). */
static void test_conflict(bool with_trash)
{
    char src[FILE_PATH_MAX], dst[FILE_PATH_MAX], x[FILE_PATH_MAX], trash[FILE_PATH_MAX];
    p(src, root, "c-src");
    p(dst, root, "c-dst");
    p(trash, root, "Trash");
    wipe(src);
    wipe(dst);
    wipe(trash);
    CHECK(dir_create(src) == 0);
    CHECK(dir_create(dst) == 0);
    p(x, src, "same.txt");
    put(x, "new");
    p(x, dst, "same.txt");
    put(x, "old");
    if (with_trash)
        CHECK(trash_prepare(trash) == 0);
    p(x, src, "same.txt");
    struct job b;
    CHECK(job_start(&b, TJ_COPY, TJ_ASK, 0, x, dst, with_trash ? trash : NULL) == 0);
    CHECK(te_run(&b.e) == TE_WAITING_FOR_YOU && b.j.aside == 1);
    CHECK(b.j.items[0].reason == TJ_REASON_CONFLICT && b.j.items[0].seen_size == 3);
    p(x, dst, "same.txt");
    CHECK(holds(x, "old"));
    CHECK(tj_set_decision(&b.j, 0, TJ_DECIDE_REPLACE) == 0);
    CHECK(te_run(&b.e) == TE_FINISHED);
    CHECK(holds(x, "new"));
    if (with_trash) {
        /* TR5: the old file is in the Trash under its real name, noted as
         * coming from there, and the job keeps that name (its `old`). */
        char files[FILE_PATH_MAX], old[FILE_PATH_MAX], origin[FILE_PATH_MAX];
        CHECK(tj_old_name(&b.j, 0) != NULL && strcmp(tj_old_name(&b.j, 0), "same.txt") == 0);
        CHECK(trash_files_folder(trash, files) == 0);
        p(old, files, "same.txt");
        CHECK(holds(old, "old"));
        CHECK(trash_origin(trash, "same.txt", origin) == 0 && strcmp(origin, x) == 0);
        CHECK(tj_sum(&b.j, 0) != NULL);
    } else {
        CHECK(tj_old_name(&b.j, 0) == NULL);
    }
    job_end(&b);

    /* A file changed after the person saw it: asked again, never lost. */
    put(x, "old again");
    p(x, src, "same.txt");
    CHECK(job_start(&b, TJ_COPY, TJ_ASK, 0, x, dst, with_trash ? trash : NULL) == 0);
    CHECK(te_run(&b.e) == TE_WAITING_FOR_YOU);
    p(x, dst, "same.txt");
    put(x, "changed meanwhile");
    CHECK(tj_set_decision(&b.j, 0, TJ_DECIDE_REPLACE) == 0);
    CHECK(te_run(&b.e) == TE_WAITING_FOR_YOU);
    CHECK(holds(x, "changed meanwhile"));
    job_end(&b);
    wipe(src);
    wipe(dst);
    wipe(trash);
}

/* A job of several sources into `dest` (`as`: each one's name there, or
 * NULL), with the Trash at `trash`. */
static int job_start_many(struct job *b, enum tj_op op, enum tj_conflict rule, uint32_t flags,
                          const char *const *sources, const char *const *as, const char *dest,
                          const char *trash)
{
    char journal[FILE_PATH_MAX];
    p(journal, root, "job.ktj");
    file_delete(journal);
    memset(b, 0, sizeof *b);
    int err = te_kovalen_init(&b->k, journal, trash);
    if (err == 0)
        err = tj_init(&b->j, op, rule, flags, 1, dest, true);
    for (int i = 0; err == 0 && sources[i] != NULL; i++)
        err = tj_add_source(&b->j, sources[i]);
    for (int i = 0; err == 0 && as != NULL && sources[i] != NULL; i++)
        if (as[i] != NULL)
            err = tj_set_source_name(&b->j, (uint32_t)i, as[i]);
    if (err == 0)
        err = te_open(&b->e, &b->j, &b->k.fs);
    return err;
}

/* TR4: Move to Trash (from `vol` into a Trash in RAM: a rename on one
 * volume, a verified copy then the original deleted from another), each
 * with its note as trash.c writes it; Restore under the old name; Empty
 * Trash with the notes, an orphan note swept (docs/TRANSFERS.md 14). */
static void test_trash(const char *vol)
{
    char src[FILE_PATH_MAX], trash[FILE_PATH_MAX], files[FILE_PATH_MAX], x[FILE_PATH_MAX];
    char tree[FILE_PATH_MAX], note[FILE_PATH_MAX], origin[FILE_PATH_MAX];
    p(src, vol, "t-src");
    p(trash, root, "Trash");
    wipe(src);
    wipe(trash);
    CHECK(dir_create(src) == 0);
    CHECK(trash_prepare(trash) == 0);
    CHECK(trash_files_folder(trash, files) == 0);
    p(tree, src, "tree");
    CHECK(dir_create(tree) == 0);
    p(x, tree, "a.txt");
    put(x, "alpha");
    p(x, tree, "sub");
    CHECK(dir_create(x) == 0);
    p(x, tree, "sub/b.txt");
    put(x, "bravo-bravo");
    p(note, src, "note.txt");
    put(note, "n");
    p(x, files, "note.txt");
    put(x, "an older note.txt");                /* the Trash has the name */
    CHECK(trash_note(trash, "note.txt", "/elsewhere/note.txt") == 0);

    struct job b;
    const char *const in[] = { tree, note, NULL };
    CHECK(job_start_many(&b, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, in, NULL, files, trash) == 0);
    CHECK(te_run(&b.e) == TE_FINISHED);
    job_end(&b);
    CHECK(!there(tree) && !there(note));
    p(x, files, "tree/sub/b.txt");
    CHECK(holds(x, "bravo-bravo"));
    p(x, files, "note (2).txt");
    CHECK(holds(x, "n"));
    CHECK(trash_origin(trash, "tree", origin) == 0 && strcmp(origin, tree) == 0);
    CHECK(trash_origin(trash, "note (2).txt", origin) == 0 && strcmp(origin, note) == 0);
    CHECK(trash_origin(trash, "note.txt", origin) == 0 &&
          strcmp(origin, "/elsewhere/note.txt") == 0);  /* the other's note untouched */

    /* Restore both to where they came from, note.txt under its old name. */
    char from_tree[FILE_PATH_MAX], from_note[FILE_PATH_MAX];
    p(from_tree, files, "tree");
    p(from_note, files, "note (2).txt");
    const char *const out[] = { from_tree, from_note, NULL };
    const char *const names[] = { NULL, "note.txt", NULL };
    CHECK(job_start_many(&b, TJ_MOVE, TJ_KEEP_BOTH, TJ_RESTORE, out, names, src, trash) == 0);
    CHECK(te_run(&b.e) == TE_FINISHED);
    job_end(&b);
    CHECK(holds(note, "n"));
    p(x, tree, "sub/b.txt");
    CHECK(holds(x, "bravo-bravo"));
    CHECK(!there(from_tree) && !there(from_note));
    CHECK(trash_origin(trash, "tree", origin) < 0 && trash_origin(trash, "note (2).txt", origin) < 0);

    /* Empty Trash: what is left goes, with its note, and an orphan note. */
    CHECK(trash_note(trash, "ghost", "/nowhere/ghost") == 0);
    p(x, files, "note.txt");
    const char *const all[] = { x, NULL };
    CHECK(job_start_many(&b, TJ_DELETE, TJ_ASK, TJ_TRASH, all, NULL, "/", trash) == 0);
    CHECK(te_run(&b.e) == TE_FINISHED);
    job_end(&b);
    CHECK(trash_count(trash) == 0);
    CHECK(trash_origin(trash, "note.txt", origin) < 0 && trash_origin(trash, "ghost", origin) < 0);
    wipe(src);
    wipe(trash);
}

/* A big file through the reader thread, verified from the disk. */
static void test_big(const char *vol)
{
    char src[FILE_PATH_MAX], dst[FILE_PATH_MAX], x[FILE_PATH_MAX];
    p(src, root, "big.bin");
    p(dst, vol, "tt-big");
    wipe(dst);
    CHECK(dir_create(dst) == 0);
    size_t size = 3 * TE_PIPE_CHUNK + 4321;
    uint8_t *data = malloc(size);
    CHECK(data != NULL);
    if (data == NULL)
        return;
    for (size_t i = 0; i < size; i++)
        data[i] = (uint8_t)(i * 13 + (i >> 9));
    int h = file_open(src, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0 && file_write(h, data, size) == (long)size);
    handle_close(h);
    struct job b;
    CHECK(job_start(&b, TJ_COPY, TJ_ASK, TJ_VERIFY, src, dst, NULL) == 0);
    CHECK(te_run(&b.e) == TE_FINISHED);
    job_end(&b);
    p(x, dst, "big.bin");
    h = file_open(x, FILE_READ);
    CHECK(h >= 0);
    bool same = h >= 0;
    uint8_t buf[4096];
    size_t at = 0;
    while (same) {
        long n = file_read(h, buf, sizeof buf);
        if (n <= 0)
            break;
        same = at + (size_t)n <= size && memcmp(buf, data + at, (size_t)n) == 0;
        at += (size_t)n;
    }
    CHECK(same && at == size);
    handle_close(h);
    free(data);
    file_delete(src);
    wipe(dst);
}

/* A job paused, then read back from its journal file as after a reboot,
 * and finished by a new engine. */
static void test_resume(void)
{
    char src[FILE_PATH_MAX], dst[FILE_PATH_MAX], x[FILE_PATH_MAX], journal[FILE_PATH_MAX];
    p(src, root, "r-src");
    p(dst, root, "r-dst");
    wipe(src);
    wipe(dst);
    make_tree(src);
    CHECK(dir_create(dst) == 0);
    struct job b;
    CHECK(job_start(&b, TJ_COPY, TJ_ASK, 0, src, dst, NULL) == 0);
    te_request_pause(&b.e);
    CHECK(te_run(&b.e) == TE_PAUSED);
    job_end(&b);

    p(journal, root, "job.ktj");
    int h = file_open(journal, FILE_READ);
    CHECK(h >= 0);
    static char text[65536];
    long n = h >= 0 ? file_read(h, text, sizeof text) : -1;
    handle_close(h);
    CHECK(n > 0);
    struct tj_job j;
    bool truncated;
    uint32_t bad;
    CHECK(tj_replay(&j, text, n > 0 ? (size_t)n : 0, &truncated, &bad) == 0);
    j.recording = true;
    struct te_kovalen k;
    struct te_engine e;
    CHECK(te_kovalen_init(&k, journal, NULL) == 0);
    CHECK(te_open(&e, &j, &k.fs) == 0);
    CHECK(te_run(&e) == TE_FINISHED);
    p(x, dst, "r-src/sub/b.txt");
    CHECK(holds(x, "bravo-bravo"));
    te_close(&e);
    te_kovalen_free(&k);
    tj_free(&j);
    wipe(src);
    wipe(dst);
}

/* K812: a volume's identity carries its own serial number (the one
 * VOLUME_LIST shows), so two sticks of one make, label and size differ. */
static void test_volume_serial(const char *place)
{
    struct fs_info info;
    CHECK(fs_info(place, &info) == 0);
    char device[sizeof info.device + 1];
    snprintf(device, sizeof device, "%.*s", (int)sizeof info.device, info.device);
    if (device[0] == '\0')
        return;                         /* a volume in memory has none */
    static struct volume_device list[64];
    long n = volume_list(list, 64);
    uint32_t serial = 0;
    bool found = false;
    for (long i = 0; i < n && i < 64; i++)
        if (strncmp(list[i].name, device, sizeof list[i].name) == 0) {
            serial = list[i].serial;
            found = true;
        }
    CHECK(found && serial != 0);
    struct te_kovalen k;
    char journal[FILE_PATH_MAX];
    p(journal, root, "vol.ktj");
    CHECK(te_kovalen_init(&k, journal, NULL) == 0);
    int base = -1;
    struct te_volume v;
    CHECK(k.fs.open_base(k.fs.ctx, place, &base) == 0);
    CHECK(base >= 0 && k.fs.volume(k.fs.ctx, base, &v) == 0);
    char tail[16];
    snprintf(tail, sizeof tail, ":%08x", (unsigned)serial);
    size_t a = strlen(v.id), b = strlen(tail);
    CHECK(a > b && strcmp(v.id + a - b, tail) == 0);
    /* Audit 16, r3 M5: with a serial, no device name in the id (a stick
     * may come back as another usbN), and an id recorded with the name
     * still matches. */
    CHECK(strncmp(v.id, "*:", 2) == 0);
    char old_id[TJ_VOLUME_MAX + 16];
    snprintf(old_id, sizeof old_id, "%s%s", device, v.id + 1);
    CHECK(te_volume_match(old_id, v.id));
    if (base >= 0)
        handle_close(base);
    te_kovalen_free(&k);
}

/* A delete job. */
static void test_delete(void)
{
    char src[FILE_PATH_MAX];
    p(src, root, "d-tree");
    wipe(src);
    make_tree(src);
    struct job b;
    char journal[FILE_PATH_MAX];
    p(journal, root, "job.ktj");
    file_delete(journal);
    memset(&b, 0, sizeof b);
    CHECK(te_kovalen_init(&b.k, journal, NULL) == 0);
    CHECK(tj_init(&b.j, TJ_DELETE, TJ_ASK, 0, 2, "/", true) == 0);
    CHECK(tj_add_source(&b.j, src) == 0);
    CHECK(te_open(&b.e, &b.j, &b.k.fs) == 0);
    CHECK(te_run(&b.e) == TE_FINISHED);
    CHECK(!there(src));
    job_end(&b);
}

/* Bases are folders opened without following a link: a link given as a
 * source's folder or the destination is refused, never followed. */
static void test_refusals(void)
{
    char src[FILE_PATH_MAX], dst[FILE_PATH_MAX], ln[FILE_PATH_MAX];
    p(src, root, "f-src");
    p(dst, root, "f-dst");
    p(ln, root, "f-link");
    wipe(src);
    wipe(dst);
    file_delete(ln);
    make_tree(src);
    CHECK(dir_create(dst) == 0);
    CHECK(file_symlink(dst, ln) == 0);
    struct job b;
    CHECK(job_start(&b, TJ_COPY, TJ_ASK, 0, src, ln, NULL) < 0);
    job_end(&b);
    /* Into itself. */
    char inner[FILE_PATH_MAX];
    p(inner, src, "sub");
    CHECK(job_start(&b, TJ_COPY, TJ_ASK, 0, src, inner, NULL) == -EINVAL);
    job_end(&b);
    file_delete(ln);
    wipe(src);
    wipe(dst);
}

/* ------------------------------------------------------------ bench -- */

#define BENCH_BIG    (32u << 20)        /* one file, bytes                  */
#define BENCH_FILES  500                /* small files ...                  */
#define BENCH_SMALL  4096               /* ... of this size                 */

static void fill(const char *path, size_t size, uint8_t seed)
{
    static uint8_t chunk[1 << 16];
    for (size_t i = 0; i < sizeof chunk; i++)
        chunk[i] = (uint8_t)(i * 31 + seed);
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    for (size_t at = 0; h >= 0 && at < size;) {
        size_t n = size - at < sizeof chunk ? size - at : sizeof chunk;
        if (file_write(h, chunk, n) != (long)n) {
            CHECK(!"write");
            break;
        }
        at += n;
    }
    if (h >= 0)
        handle_close(h);
}

/* What a plain program does: read and write in the engine's chunk size,
 * sync, close. The yardstick for the engine's own cost. */
static void plain_copy(const char *from, const char *to)
{
    static uint8_t buf[TE_PIPE_CHUNK];
    int in = file_open(from, FILE_READ);
    int out = file_open(to, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(in >= 0 && out >= 0);
    for (;;) {
        long n = in >= 0 && out >= 0 ? file_read(in, buf, sizeof buf) : -1;
        if (n <= 0 || file_write(out, buf, (size_t)n) != n)
            break;
    }
    if (out >= 0) {
        CHECK(file_sync(out) == 0);
        handle_close(out);
    }
    if (in >= 0)
        handle_close(in);
}

static uint64_t engine_ms(enum tj_op op, uint32_t flags, const char *source, const char *dest)
{
    struct job b;
    uint64_t t0 = uptime_ns();
    CHECK(job_start(&b, op, TJ_ASK, flags, source, dest, NULL) == 0);
    CHECK(te_run(&b.e) == TE_FINISHED);
    job_end(&b);
    return (uptime_ns() - t0) / 1000000;
}

static void report(const char *label, uint64_t value, const char *unit)
{
    printf("transfer bench %s %llu %s\n", label, (unsigned long long)value, unit);
}

/* MiB/s from bytes and ms (at least 1 ms). */
static uint64_t mib_s(uint64_t bytes, uint64_t ms)
{
    return bytes * 1000 / (ms > 0 ? ms : 1) >> 20;
}

static int bench(void)
{
    char src[FILE_PATH_MAX], dst[FILE_PATH_MAX], x[FILE_PATH_MAX], y[FILE_PATH_MAX];
    /* One big file. */
    p(src, root, "big.bin");
    p(dst, root, "out");
    fill(src, BENCH_BIG, 7);
    CHECK(dir_create(dst) == 0);
    p(x, dst, "plain.bin");
    uint64_t t0 = uptime_ns();
    plain_copy(src, x);
    uint64_t plain = (uptime_ns() - t0) / 1000000;
    file_delete(x);
    uint64_t engine = engine_ms(TJ_COPY, 0, src, dst);
    wipe(dst);
    CHECK(dir_create(dst) == 0);
    uint64_t verified = engine_ms(TJ_COPY, TJ_VERIFY, src, dst);
    wipe(dst);
    file_delete(src);
    report("big_plain_copy", mib_s(BENCH_BIG, plain), "MiB/s");
    report("big_engine_copy", mib_s(BENCH_BIG, engine), "MiB/s");
    report("big_engine_copy_verified", mib_s(BENCH_BIG, verified), "MiB/s");

    /* Many small files. */
    p(src, root, "many");
    CHECK(dir_create(src) == 0);
    for (int i = 0; i < BENCH_FILES; i++) {
        char name[32];
        snprintf(name, sizeof name, "f%04d.dat", i);
        p(x, src, name);
        fill(x, BENCH_SMALL, (uint8_t)i);
    }
    p(dst, root, "plain");
    CHECK(dir_create(dst) == 0);
    t0 = uptime_ns();
    for (int i = 0; i < BENCH_FILES; i++) {
        char name[32];
        snprintf(name, sizeof name, "f%04d.dat", i);
        p(x, src, name);
        p(y, dst, name);
        plain_copy(x, y);
    }
    plain = (uptime_ns() - t0) / 1000000;
    wipe(dst);
    p(dst, root, "out");
    CHECK(dir_create(dst) == 0);
    engine = engine_ms(TJ_COPY, 0, src, dst);
    report("small_plain_copy", BENCH_FILES * 1000 / (plain > 0 ? plain : 1), "files/s");
    report("small_engine_copy", BENCH_FILES * 1000 / (engine > 0 ? engine : 1), "files/s");

    /* A move on one volume (one rename) and a delete of 500 files. */
    p(y, root, "moved");
    CHECK(dir_create(y) == 0);
    report("move_rename_500_files", engine_ms(TJ_MOVE, 0, src, y), "ms");
    p(x, dst, "many");
    report("delete_500_files", engine_ms(TJ_DELETE, 0, x, root), "ms");
    wipe(y);
    wipe(dst);
    return failures;
}

/* `transfertest service NAME same|other`: a client of the transferk that
 * published NAME (transferk --test-port). "same": a copy through it, a
 * refused job (into itself), the list, forget. "other": run as another
 * account, it must be refused with NOT_YOURS (TR2: transferk serves only
 * its own account). */
static uint8_t seen_state;
static uint64_t seen_job;
static void saw(void *arg, const struct tx_progress *pr)
{
    (void)arg;
    if (pr->job == seen_job)
        seen_state = pr->state;
}

static int service(const char *name, bool same)
{
    struct tc_client c;
    int err = -EAGAIN;
    for (int i = 0; i < 100 && err < 0; i++) {   /* transferk may still be starting */
        err = tc_connect_name(&c, name);
        if (err == -ENOENT)
            sleep_ms(50);
        else
            break;
    }
    if (!same) {
        /* The kernel's who says we aren't its account: the hello is
         * answered with the refusal, and nothing else is served. */
        CHECK(err == -EPERM);
        return failures;
    }
    CHECK(err == 0);
    if (err < 0)
        return failures;
    char src[FILE_PATH_MAX], dst[FILE_PATH_MAX], x[FILE_PATH_MAX];
    p(src, root, "src");
    p(dst, root, "dst");
    CHECK(dir_create(src) == 0 && dir_create(dst) == 0);
    p(x, src, "one.txt");
    put(x, "one");
    p(x, src, "two.txt");
    put(x, "two");
    c.on_progress = saw;
    struct tx_reply r;
    CHECK(tc_watch(&c, true, &r) == 0);
    const char *sources[] = { src };
    /* Into itself: refused, with the rule that decided. */
    CHECK(tc_job_new(&c, TJ_COPY, TJ_ASK, 0, src, sources, 1, NULL, &r) == -EINVAL &&
          r.rule == TX_RULE_INTO_ITSELF);
    uint64_t job = 0;
    err = tc_job_new(&c, TJ_COPY, TJ_ASK, TJ_VERIFY, dst, sources, 1, &job, &r);
    if (err != 0)
        printf("transfertest: the job was refused: %d, rule %u, \"%s\"\n", err, r.rule, r.text);
    CHECK(err == 0);
    seen_job = job;
    for (int i = 0; i < 400 && seen_state != TX_FINISHED; i++)
        (void)tc_wait(&c, 50);
    CHECK(seen_state == TX_FINISHED);
    char want[FILE_PATH_MAX];
    p(want, dst, "src/two.txt");
    CHECK(holds(want, "two"));
    struct tx_job_record *jobs = NULL;
    uint32_t count = 0;
    CHECK(tc_list(&c, &jobs, &count, &r) == 0 && count >= 1);
    bool listed = false;
    for (uint32_t i = 0; i < count; i++)
        if (jobs[i].job == job)
            listed = jobs[i].state == TX_FINISHED && jobs[i].items_done == jobs[i].items_total;
    CHECK(listed);
    free(jobs);
    CHECK(tc_control(&c, TX_FORGET, job, &r) == 0);
    CHECK(tc_control(&c, TX_FORGET, job, &r) == -ENOENT && r.rule == TX_RULE_NO_JOB);
    tc_close(&c);
    return failures;
}

/* ------------------------------------------------- audit 16 (agent C) -- */

static uint32_t mode_of(const char *path)
{
    struct file_info info;
    return file_lstat(path, &info) == 0 ? (info.mode & 07777) : 0xFFFFFFFFu;
}

/* r3 M1: the engine's hidden copy is private (0600) while it is written,
 * whatever the source's mode, and gets the source's mode at the end. A
 * write hook looks at the .kpart's mode in the middle of the copy. */
static const struct te_fs *real_fs;
static char kpart_path[FILE_PATH_MAX];
static uint32_t kpart_mode_seen;

static long watching_write(void *ctx, int handle, uint64_t offset, const void *data,
                           size_t size)
{
    long n = real_fs->write(ctx, handle, offset, data, size);
    if (kpart_mode_seen == 0xFFFFFFFFu)
        kpart_mode_seen = mode_of(kpart_path);
    return n;
}

static void test_engine_copy_is_private_while_written(void)
{
    char src[FILE_PATH_MAX], dst[FILE_PATH_MAX], x[FILE_PATH_MAX], temp[48];
    p(src, root, "pv-src.txt");
    p(dst, root, "pv-dst");
    wipe(src);
    wipe(dst);
    put(src, "a public file, 0644");
    CHECK(file_chmod(src, 0644) == 0);
    CHECK(dir_create(dst) == 0);
    struct job b;
    CHECK(job_start(&b, TJ_COPY, TJ_ASK, 0, src, dst, NULL) == 0);
    /* The same disk side, with the write watched. */
    static struct te_fs watched;
    watched = b.k.fs;
    real_fs = &b.k.fs;
    watched.write = watching_write;
    te_close(&b.e);
    CHECK(te_open(&b.e, &b.j, &watched) == 0);
    te_temp_name(b.j.id, 0, temp, sizeof temp);
    p(kpart_path, dst, temp);
    kpart_mode_seen = 0xFFFFFFFFu;
    CHECK(te_run(&b.e) == TE_FINISHED);
    CHECK(kpart_mode_seen == 0600);
    p(x, dst, "pv-src.txt");
    CHECK(holds(x, "a public file, 0644") && mode_of(x) == 0644);
    job_end(&b);
    /* A folder: 0750 at the source, 0750 at the end (r3 L3). */
    char tree[FILE_PATH_MAX];
    p(tree, root, "pv-tree");
    wipe(tree);
    wipe(dst);
    CHECK(dir_create(tree) == 0 && file_chmod(tree, 0750) == 0);
    p(x, tree, "in.txt");
    put(x, "in");
    CHECK(dir_create(dst) == 0);
    CHECK(job_start(&b, TJ_COPY, TJ_ASK, 0, tree, dst, NULL) == 0);
    CHECK(te_run(&b.e) == TE_FINISHED);
    p(x, dst, "pv-tree");
    CHECK(mode_of(x) == 0750);
    job_end(&b);
    wipe(src);
    wipe(tree);
    wipe(dst);
}

/* r3 M1/M2/L3, r4 M2: fileops (Files, the desktop, cp -r, mv, the Trash)
 * and cp/mv's file copy keep permissions across volumes (/tmp and
 * /dev/shm are two), and the copy is private while its data goes in. */
static char watch_from[FILE_PATH_MAX], watch_to[FILE_PATH_MAX];
static uint32_t watch_mode;

static bool watching_progress(void *context, const struct op_report *r, const char *verb,
                              const char *current)
{
    (void)context;
    (void)r;
    (void)verb;
    if (strcmp(current, watch_from) == 0 && watch_mode == 0xFFFFFFFFu)
        watch_mode = mode_of(watch_to);
    return true;
}

static void test_fileops_keep_modes(void)
{
    char here[FILE_PATH_MAX], shm[FILE_PATH_MAX], a[FILE_PATH_MAX], b[FILE_PATH_MAX];
    p(here, root, "fm");
    snprintf(shm, sizeof shm, "/dev/shm/transfertest-%d", (int)getpid());
    wipe(here);
    wipe(shm);
    CHECK(dir_create(here) == 0 && dir_create(shm) == 0);
    p(a, here, "secret");
    put(a, "private");
    CHECK(file_chmod(a, 0600) == 0);
    p(a, here, "pub");
    put(a, "public");
    CHECK(file_chmod(a, 0644) == 0);
    p(a, here, "priv");
    CHECK(dir_create(a) == 0);
    p(a, here, "priv/inner");
    put(a, "inner");
    CHECK(file_chmod(a, 0600) == 0);
    p(a, here, "priv");
    CHECK(file_chmod(a, 0700) == 0);
    p(a, here, "ro");
    CHECK(dir_create(a) == 0);
    p(a, here, "ro/r.txt");
    put(a, "r");
    p(a, here, "ro");
    CHECK(file_chmod(a, 0500) == 0);

    struct op_report r;
    struct op_context ctx = { .progress = watching_progress };
    /* A 0644 file: private (0600) while copied, 0644 after. */
    p(watch_from, here, "pub");
    p(watch_to, shm, "pub");
    watch_mode = 0xFFFFFFFFu;
    report_init(&r);
    CHECK(copy_tree(watch_from, watch_to, &r, &ctx) == 0 && r.failures == 0);
    CHECK(watch_mode == 0600);
    CHECK(mode_of(watch_to) == 0644 && holds(watch_to, "public"));
    /* A 0600 file stays 0600. */
    p(a, here, "secret");
    p(b, shm, "secret");
    report_init(&r);
    CHECK(copy_tree(a, b, &r, NULL) == 0 && mode_of(b) == 0600);
    /* A 0700 folder: 0700, its 0600 file 0600; private while it fills. */
    p(watch_from, here, "priv/inner");
    p(watch_to, shm, "priv");
    watch_mode = 0xFFFFFFFFu;
    p(a, here, "priv");
    report_init(&r);
    CHECK(copy_tree(a, watch_to, &r, &ctx) == 0 && r.failures == 0);
    CHECK(watch_mode == 0700 && mode_of(watch_to) == 0700);
    p(b, shm, "priv/inner");
    CHECK(mode_of(b) == 0600 && holds(b, "inner"));
    /* A 0500 folder is filled, then gets 0500. */
    p(a, here, "ro");
    p(b, shm, "ro");
    report_init(&r);
    CHECK(copy_tree(a, b, &r, NULL) == 0 && r.failures == 0 && mode_of(b) == 0500);
    p(b, shm, "ro/r.txt");
    CHECK(holds(b, "r"));
    /* A move across volumes keeps them too (mv of a folder, the Trash). */
    p(a, here, "priv");
    p(b, shm, "moved");
    report_init(&r);
    CHECK(move_tree(a, b, &r, NULL) == 0 && !there(a) && mode_of(b) == 0700);
    p(b, shm, "moved/inner");
    CHECK(mode_of(b) == 0600);
    /* cp and mv's file copy (command_copy_file): a new file gets the
     * source's mode; one that was there keeps its own. */
    uint64_t copied;
    bool reading;
    p(a, here, "secret");
    p(b, shm, "secret2");
    CHECK(command_copy_file(a, b, &copied, &reading) == 0 && mode_of(b) == 0600);
    p(a, here, "pub");
    p(b, shm, "pub2");
    CHECK(command_copy_file(a, b, &copied, &reading) == 0 && mode_of(b) == 0644);
    p(b, shm, "kept");
    put(b, "was here");
    CHECK(file_chmod(b, 0640) == 0);
    p(a, here, "secret");
    CHECK(command_copy_file(a, b, &copied, &reading) == 0 && mode_of(b) == 0640 &&
          holds(b, "private"));
    p(a, here, "ro");
    file_chmod(a, 0700);
    p(a, shm, "ro");
    file_chmod(a, 0700);
    wipe(here);
    wipe(shm);
}

/* r3 L11: a move across volumes that can't copy everything (a link onto
 * FAT) keeps the original whole and leaves no part-copy behind - in the
 * Trash that part-copy had become an item to restore, incomplete. */
static void test_incomplete_move_leaves_no_part_copy(const char *fat)
{
    char src[FILE_PATH_MAX], dst[FILE_PATH_MAX], x[FILE_PATH_MAX];
    p(src, root, "inc");
    p(dst, fat, "tt-inc");
    wipe(src);
    wipe(dst);
    CHECK(dir_create(src) == 0);
    p(x, src, "data.txt");
    put(x, "data");
    p(x, src, "zz-link");
    CHECK(file_symlink("data.txt", x) == 0);
    struct op_report r;
    report_init(&r);
    CHECK(move_tree(src, dst, &r, NULL) < 0 && r.failures > 0);
    CHECK(!there(dst));                         /* no part-copy */
    p(x, src, "data.txt");
    CHECK(holds(x, "data"));                    /* the original whole */
    p(x, src, "zz-link");
    CHECK(there(x));
    /* Something someone else put at the name is never removed. */
    CHECK(dir_create(dst) == 0);
    report_init(&r);
    CHECK(move_tree(src, dst, &r, NULL) < 0);
    CHECK(there(dst));
    wipe(dst);
    wipe(src);
}

/* A copy from FAT (whose files all say 0755, from where they are) gets
 * the ordinary 0644, not 0755: by fileops and by cp's file copy. */
static void test_from_fat_gets_ordinary_modes(const char *fat)
{
    char src[FILE_PATH_MAX], x[FILE_PATH_MAX], y[FILE_PATH_MAX];
    p(src, fat, "tt-fm");
    wipe(src);
    CHECK(dir_create(src) == 0);
    p(x, src, "f.txt");
    put(x, "from fat");
    p(y, root, "from-fat.txt");
    wipe(y);
    struct op_report r;
    report_init(&r);
    CHECK(copy_tree(x, y, &r, NULL) == 0 && mode_of(y) == 0644 && holds(y, "from fat"));
    wipe(y);
    uint64_t copied;
    bool reading;
    CHECK(command_copy_file(x, y, &copied, &reading) == 0 && mode_of(y) == 0644);
    wipe(y);
    p(y, root, "from-fat-dir");
    wipe(y);
    report_init(&r);
    CHECK(copy_tree(src, y, &r, NULL) == 0 && mode_of(y) == 0755);
    wipe(y);
    wipe(src);
}

/* r3 L10: one volume read at two moments is one volume, whatever its
 * free space did; two volumes on two devices are two. */
static void test_volume_same_rule(void)
{
    struct fs_info a = { .type = "ext4", .label = "data", .total_bytes = 1000,
                         .free_bytes = 500, .block_size = 4096, .device = "sata0p2" };
    struct fs_info b = a;
    b.free_bytes = 400;
    CHECK(volume_same(&a, &b));
    b = a;
    snprintf(b.device, sizeof b.device, "sata0p3");
    CHECK(!volume_same(&a, &b));
}

/* r3 L14: a long name can be duplicated: its base is shortened to fit
 * (never inside a UTF-8 character), the extension kept. */
static void test_long_names_get_a_copy_name(void)
{
    char dir[FILE_PATH_MAX], name[FILE_NAME_MAX], x[FILE_PATH_MAX], out[FILE_PATH_MAX];
    p(dir, root, "long");
    wipe(dir);
    CHECK(dir_create(dir) == 0);
    /* As long as the path allows (FILE_PATH_MAX counts the whole path):
     * "é" (2 bytes) repeated, then ".txt". */
    size_t room = FILE_PATH_MAX - 1 - (strlen(dir) + 1);
    size_t n = 0;
    while (n + 2 + 4 <= room) {
        name[n++] = (char)0xC3;
        name[n++] = (char)0xA9;
    }
    memcpy(name + n, ".txt", 5);
    n += 4;
    CHECK(n > 200);
    CHECK(path_join(dir, name, x) == 0);
    put(x, "long");
    CHECK(there(x) && strcmp(path_name(x), name) == 0);
    CHECK(free_destination(dir, name, false, true, out) == 0);
    const char *got = path_name(out);
    size_t len = strlen(got);
    CHECK(len <= FILE_NAME_MAX - 1 && strlen(out) <= FILE_PATH_MAX - 1);
    CHECK(len > 11 && strcmp(got + len - 11, " - Copy.txt") == 0);
    /* The cut is between characters: the byte before " - Copy" starts no
     * sequence half-way (an even count of the 2-byte "é"). */
    CHECK(((len - 11) % 2) == 0);
    put(out, "copy");
    CHECK(free_destination(dir, name, false, true, out) == 0);
    got = path_name(out);
    len = strlen(got);
    CHECK(len > 15 && strcmp(got + len - 15, " - Copy (2).txt") == 0);
    wipe(dir);
}

/*
 * K1459: folders made private in one step. SYS_DIR_CREATE and
 * FILE_BENEATH_MKDIR with FILE_PRIVATE make a 0700 folder (where the
 * volume keeps modes; on FAT and exFAT a folder as always, no error);
 * any other flag is refused.
 */
static void test_private_folders(const char *where)
{
    struct fs_info info;
    bool modes = fs_info(where, &info) != 0 ||
                 (strncmp(info.type, "fat", 3) != 0 && strncmp(info.type, "exfat", 5) != 0);
    char d[FILE_PATH_MAX], e[FILE_PATH_MAX];
    p(d, where, "private-folders");
    wipe(d);
    CHECK(dir_create_private(d) == 0);
    CHECK(!modes || mode_of(d) == 0700);
    int base = file_open(d, FILE_READ | FILE_DIRECTORY);
    CHECK(base >= 0);
    if (base >= 0) {
        CHECK(dir_create_beneath_private(base, "in") == 0);
        p(e, d, "in");
        CHECK(!modes || mode_of(e) == 0700);
        CHECK(dir_create_beneath(base, "plain") == 0);
        p(e, d, "plain");
        CHECK(!modes || (mode_of(e) & 0077) != 0);          /* the default: wider */
        CHECK(KV_BENEATH(FILE_BENEATH_MKDIR, base, "bad", FILE_CREATE, 0) == -EINVAL);
        handle_close(base);
    }
    p(e, d, "bad2");
    CHECK(syscall2(SYS_DIR_CREATE, e, FILE_PRIVATE | FILE_WRITE) == -EINVAL);
    struct file_info st;
    CHECK(file_lstat(e, &st) == -ENOENT);
    p(e, d, "bad");
    CHECK(file_lstat(e, &st) == -ENOENT);
    wipe(d);
}

/* K1453: FILE_BENEATH_UNLINK with FILE_UNLINK_LINK removes only a link of
 * the expected target length; a file of that size, another length, or a
 * malformed call is refused and nothing changes. */
static void test_unlink_only_a_link(const char *where)
{
    char d[FILE_PATH_MAX], e[FILE_PATH_MAX];
    p(d, where, "unlink-link");
    wipe(d);
    CHECK(dir_create(d) == 0);
    p(e, d, "l");
    CHECK(file_symlink("elsewhere", e) == 0);               /* 9 bytes */
    p(e, d, "f");
    put(e, "ninebytes");
    int base = file_open(d, FILE_READ | FILE_DIRECTORY);
    CHECK(base >= 0);
    if (base >= 0) {
        struct file_replace_expect nine = { 9, 0, 0, 0 }, eight = { 8, 0, 0, 0 };
        CHECK(file_delete_beneath_link(base, "f", &nine) == -ESTALE);
        CHECK(file_delete_beneath_link(base, "l", &eight) == -ESTALE);
        CHECK(KV_BENEATH(FILE_BENEATH_UNLINK, base, "l", FILE_UNLINK_LINK, 0) == -EINVAL);
        CHECK(KV_BENEATH(FILE_BENEATH_UNLINK, base, "l", 2, (uintptr_t)&nine) == -EINVAL);
        CHECK(file_delete_beneath_known(base, "l", &nine) == -ELOOP);
        struct file_info st;
        CHECK(file_lstat(e, &st) == 0);
        p(e, d, "l");
        CHECK(file_lstat(e, &st) == 0 && st.type == FILE_TYPE_LINK);
        CHECK(file_delete_beneath_link(base, "l", &nine) == 0);
        CHECK(file_lstat(e, &st) == -ENOENT);
        handle_close(base);
    }
    wipe(d);
}

/* K1459: fileops' copy of a folder makes it private in the create itself,
 * never by a chmod after it. The kernel test runs this with the fault
 * switch failing this program's first FILE_BENEATH_CHMOD: a copy that
 * narrowed the folder after creating it failed there, before anything
 * went in; now that first chmod is the folder's own mode at the end, so
 * the file is in and the folder stays 0700 (never wider). */
static int fileops_private_folder(void)
{
    char src[FILE_PATH_MAX], dst[FILE_PATH_MAX], f[FILE_PATH_MAX];
    p(src, root, "pf-src");
    p(dst, root, "pf-dst");
    CHECK(dir_create(src) == 0);
    p(f, src, "inner");
    put(f, "inner");
    CHECK(file_chmod(src, 0750) == 0);
    struct op_report r;
    report_init(&r);
    (void)copy_tree(src, dst, &r, NULL);
    p(f, dst, "inner");
    CHECK(holds(f, "inner"));
    CHECK(mode_of(dst) == 0700);
    return failures;
}

/*
 * K1540: `transfer sums` with a checksum it can't list (K1440's L14).
 * transferk never sends a record with an empty path, so a stand-in
 * transfer service answers here instead: published under a test name,
 * it greets (TX_HELLO) and answers TX_SUMS with two records - "good.txt"
 * and one with an empty path - then ends at the client's TX_GOODBYE, or
 * after 30 s. Only for this test: it checks nothing else of a request.
 */
static void standin_reply(int client, const struct tx_header *h, int32_t status,
                          uint32_t count, int shm)
{
    struct tx_reply r;
    memset(&r, 0, sizeof r);
    r.header.type = TX_EV_REPLY;
    r.header.version = TX_VERSION;
    r.header.request = h->request;
    r.header.conn = h->conn;
    r.status = status;
    r.count = count;
    r.job = 7;
    (void)port_send(client, &r, sizeof r, shm >= 0 ? shm : NO_HANDLE, shm >= 0 ? RIGHT_READ : 0);
}

static int sums_standin(const char *name)
{
    int port = port_create();
    if (port < 0 || port_publish(port, name) < 0) {
        printf("transfertest sums-standin: can't publish %s\n", name);
        return 1;
    }
    int client = -1;
    uint64_t until = uptime_ms() + 30000;
    for (;;) {
        uint64_t now = uptime_ms();
        if (now >= until)
            break;
        uint8_t buf[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long n = port_receive(port, buf, sizeof buf, &info, until - now);
        if (n == -EINTR)
            continue;
        if (n < 0)
            break;
        struct tx_header h;
        if ((size_t)n < sizeof h) {
            if (info.handle >= 0)
                handle_close(info.handle);
            continue;
        }
        memcpy(&h, buf, sizeof h);
        if (h.type == TX_HELLO && info.handle >= 0) {
            if (client >= 0)
                handle_close(client);
            client = info.handle;
            standin_reply(client, &h, 0, TX_VERSION, -1);
            continue;
        }
        if (info.handle >= 0)
            handle_close(info.handle);
        if (h.type == TX_GOODBYE)
            break;
        if (client < 0)
            continue;
        if (h.type != TX_SUMS) {
            standin_reply(client, &h, -EINVAL, 0, -1);
            continue;
        }
        struct tx_sum_record recs[2];
        memset(recs, 0, sizeof recs);
        recs[0].item = 0;
        memset(recs[0].sum, 0x11, sizeof recs[0].sum);
        memcpy(recs[0].path, "good.txt", sizeof "good.txt");
        recs[1].item = 1;
        memset(recs[1].sum, 0x22, sizeof recs[1].sum);      /* path "": no b2sum line */
        int shm = shm_create(sizeof recs);
        int err = shm;
        void *map = shm >= 0 ? shm_map(shm, MAP_READ | MAP_WRITE, &err) : NULL;
        if (map == NULL) {
            if (shm >= 0)
                handle_close(shm);
            standin_reply(client, &h, err < 0 ? err : -ENOMEM, 0, -1);
            continue;
        }
        memcpy(map, recs, sizeof recs);
        memory_unmap(map);
        standin_reply(client, &h, 0, 2, shm);
        handle_close(shm);
    }
    if (client >= 0)
        handle_close(client);
    handle_close(port);
    return 0;
}

/* The command against the stand-in: the listable line printed, the one
 * left out said, exit 1 - as text and as JSON. */
static void test_sums_left_out(void)
{
    char name[48], service[64], out[4096];
    snprintf(name, sizeof name, "transfertest-sums-%d", (int)getpid());
    snprintf(service, sizeof service, "--service=%s", name);
    const char *argv[] = { "/bin/transfertest", "sums-standin", name };
    const char *modes[] = { NULL, "--json" };
    for (int m = 0; m < 2; m++) {
        int64_t pid = spawn("/bin/transfertest", argv, 3);
        CHECK(pid > 0);
        if (pid <= 0)
            return;
        int look = -1;
        for (uint64_t until = uptime_ms() + 5000; look < 0 && uptime_ms() < until;) {
            look = port_lookup(name);
            if (look < 0)
                sleep_ms(10);
        }
        CHECK(look >= 0);
        if (look >= 0)
            handle_close(look);
        int code;
        if (modes[m] == NULL) {
            const char *cmd[] = { "transfer", service, "sums", "7" };
            code = command_run_capture(cmd, 4, out, sizeof out);
            CHECK(strstr(out, "  good.txt") != NULL);
        } else {
            const char *cmd[] = { "transfer", service, "--json", "sums", "7" };
            code = command_run_capture(cmd, 5, out, sizeof out);
            CHECK(strstr(out, "\"path\":\"good.txt\"") != NULL);
        }
        CHECK(code == 1);
        CHECK(strstr(out, "1 checksum of job 7 left out") != NULL);
        if (code != 1)
            printf("transfertest: sums said:\n%s\n", out);
        (void)kill(pid);
        int ended;
        (void)wait_child(pid, &ended);
    }
}

int main(int argc, char **argv)
{
    snprintf(root, sizeof root, "/tmp/transfertest-%d", (int)getpid());
    wipe(root);
    CHECK(dir_create(root) == 0);
    if (argc == 4 && strcmp(argv[1], "service") == 0) {
        int failed = service(argv[2], strcmp(argv[3], "same") == 0);
        wipe(root);
        printf("transfertest service %s: %s\n", argv[3], failed ? "FAILED" : "passed");
        return failed;
    }
    if (argc == 3 && strcmp(argv[1], "sums-standin") == 0) {
        wipe(root);
        return sums_standin(argv[2]);
    }
    if (argc == 2 && strcmp(argv[1], "fileops-private-folder") == 0) {
        int failed = fileops_private_folder();
        wipe(root);
        printf("transfertest fileops-private-folder: %s\n", failed ? "FAILED" : "passed");
        return failed;
    }
    if (argc == 2 && strcmp(argv[1], "sums-left-out") == 0) {
        test_sums_left_out();
        wipe(root);
        printf("transfertest sums-left-out: %s\n", failures ? "FAILED" : "passed");
        return failures;
    }
    if (argc == 2 && strcmp(argv[1], "bench") == 0) {
        int failed = bench();
        wipe(root);
        if (failed != 0)
            printf("transfertest: %d FAILED\n", failed);
        return failed;
    }
    test_copy(root, root, true);
    test_move(root, root);
    test_conflict(true);
    test_conflict(false);
    test_trash(root);
    test_big(root);
    test_resume();
    test_delete();
    test_refusals();
    test_engine_copy_is_private_while_written();
    test_fileops_keep_modes();
    test_private_folders(root);
    test_unlink_only_a_link(root);
    test_volume_same_rule();
    test_long_names_get_a_copy_name();
    for (int i = 1; i < argc; i++) {
        bool fat = true;
        struct fs_info info;
        if (fs_info(argv[i], &info) == 0)
            fat = strncmp(info.type, "fat", 3) == 0 || strncmp(info.type, "exfat", 5) == 0;
        test_copy(root, argv[i], !fat);
        test_move(root, argv[i]);
        test_move(argv[i], root);
        test_trash(argv[i]);
        test_big(argv[i]);
        test_volume_serial(argv[i]);
        test_private_folders(argv[i]);
        if (fat) {
            test_incomplete_move_leaves_no_part_copy(argv[i]);
            test_from_fat_gets_ordinary_modes(argv[i]);
        }
    }
    wipe(root);
    if (failures == 0)
        printf("transfertest: all tests passed\n");
    else
        printf("transfertest: %d FAILED\n", failures);
    return failures;
}
