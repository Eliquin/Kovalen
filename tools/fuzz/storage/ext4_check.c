/*
 * ext4_check.c - the ext4 driver's writing, checked on the host against
 * Linux's own checker (e2fsck).
 *
 * The driver (src/fs/ext4*.c) is compiled for the host exactly as it is,
 * with shim.c around it, as for fuzzing. Then:
 *
 *   1. OPERATIONS. A new volume (ext4_format) is mounted and changed in
 *      every way the driver can: files, folders, holes, files over 4 GiB,
 *      deep extent trees, renames, links, chmod/chown, running out of
 *      space and inodes, a file deleted while open. Everything is read
 *      back, then again after unmounting and mounting. The image is saved
 *      and `e2fsck -fn` must find it clean.
 *
 *   2. POWER CUTS. A workload runs on a copy of a volume whose "disk"
 *      stops writing after N sectors - for many N, from the first write to
 *      the last. Like a real disk's cache, writes made since the last sync
 *      reach the disk only in part (a random part) when the power goes.
 *      Then:
 *        - Kovalen mounts it (replaying its journal, cleaning up orphans),
 *          reads every file, unmounts: `e2fsck -fn` must find it clean;
 *        - and Linux's replay of the same crashed image (`e2fsck -E
 *          journal_only`) must leave it clean for `e2fsck -fn` too.
 *
 *   3. VOLUMES LINUX MADE (`--linux DISK`): the test disk of
 *      tests/make-ext4-disk.sh, each ext4 partition changed the way the
 *      kernel test does, with Kovalen's check after every step (so the
 *      step that breaks something is named) and e2fsck at the end.
 *
 * Usage: ext4_check OUT_DIR [CUTS], or ext4_check --linux DISK [OUT_DIR].
 * With E2FSCK set to e2fsck's path the images are checked (else only
 * Kovalen's own checks run). Exit 0: all good.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <sys/wait.h>
#include "shim.h"
#include "fs/vfs.h"
#include "fs/ext4.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "proc/cred.h"

static const char *out_dir;
static const char *e2fsck;
static int failures;

static void fail(const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    fprintf(stderr, "FAIL: ");
    vfprintf(stderr, format, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    failures++;
}

#define CHECK(cond, ...) do { if (!(cond)) fail(__VA_ARGS__); } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); \
    if (_a != _b) fail("%s:%d: %s = %lld, expected %lld", __FILE__, __LINE__, #a, _a, _b); \
} while (0)

/* ------------------------------------------------------------ helpers -- */

static int save(const char *name, const uint8_t *image, size_t size, char *path)
{
    snprintf(path, 512, "%s/%s", out_dir, name);
    FILE *f = fopen(path, "wb");
    if (f == NULL)
        return -1;
    /* Sparse: skip all-zero 64 KiB pieces. */
    static const uint8_t zeros[65536];
    for (size_t at = 0; at < size; at += 65536) {
        size_t n = size - at < 65536 ? size - at : 65536;
        if (memcmp(image + at, zeros, n) == 0 && at + n < size) {
            fseek(f, (long)n, SEEK_CUR);
            continue;
        }
        fseek(f, (long)at, SEEK_SET);
        fwrite(image + at, 1, n, f);
    }
    fclose(f);
    return 0;
}

/* Run e2fsck with `options` on the file; its exit code (0 = clean). */
static int run_e2fsck(const char *options, const char *path, bool quiet)
{
    char command[1200];
    snprintf(command, sizeof command, "%s %s '%s' %s", e2fsck, options, path,
             quiet ? ">/dev/null 2>&1" : "2>&1 | sed 's/^/    e2fsck: /' >&2");
    int status = system(command);
    if (!quiet) {
        /* Again for the exit code (the pipe hides it). */
        snprintf(command, sizeof command, "%s %s '%s' >/dev/null 2>&1", e2fsck, options, path);
        status = system(command);
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 99;
}

static void e2fsck_clean(const char *what, const char *path)
{
    if (e2fsck == NULL)
        return;
    int code = run_e2fsck("-fn", path, true);
    if (code != 0) {
        fail("%s: e2fsck -fn says %d", what, code);
        run_e2fsck("-fn", path, false);
    }
}

static struct filesystem *mount(struct fuzz_disk *d)
{
    struct filesystem *fs = NULL;
    int err = ext4_mount(&d->dev, &fs);
    if (err < 0) {
        fail("mount: %d", err);
        return NULL;
    }
    return fs;
}

static void unmount(struct filesystem *fs)
{
    fs->ops->unmount(fs);
    free(fs);
}

static int open_file(struct filesystem *fs, const char *path, unsigned flags, struct vfs_file *f)
{
    memset(f, 0, sizeof *f);
    f->fs = fs;
    f->flags = flags;
    return fs->ops->open(fs, path, flags, f);
}

static int write_file(struct filesystem *fs, const char *path, const void *data, size_t size)
{
    struct vfs_file f;
    int err = open_file(fs, path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = fs->ops->write(&f, 0, data, size);
    fs->ops->close(&f);
    return n < 0 ? (int)n : n == (long)size ? 0 : -EIO;
}

static long read_file(struct filesystem *fs, const char *path, uint64_t offset, void *out,
                      size_t size)
{
    struct vfs_file f;
    int err = open_file(fs, path, FILE_READ, &f);
    if (err < 0)
        return err;
    long n = fs->ops->read(&f, offset, out, size);
    fs->ops->close(&f);
    return n;
}

static struct file_info info_of(struct filesystem *fs, const char *path, int *err)
{
    struct file_info info;
    memset(&info, 0, sizeof info);
    *err = fs->ops->stat(fs, path, &info);
    return info;
}

/* A byte of test pattern `seed` at `offset`. */
static uint8_t pattern(uint32_t seed, uint64_t offset)
{
    uint64_t x = (offset + 1) * 0x9E3779B97F4A7C15ull ^ seed * 0xC2B2AE3D27D4EB4Full;
    return (uint8_t)(x >> 56);
}

static void fill(uint8_t *b, size_t size, uint32_t seed, uint64_t offset)
{
    for (size_t i = 0; i < size; i++)
        b[i] = pattern(seed, offset + i);
}

static bool matches(const uint8_t *b, size_t size, uint32_t seed, uint64_t offset)
{
    for (size_t i = 0; i < size; i++)
        if (b[i] != pattern(seed, offset + i))
            return false;
    return true;
}

static int count_entries(struct filesystem *fs, const char *path)
{
    struct vfs_file f;
    int err = open_file(fs, path, FILE_READ, &f);
    if (err < 0)
        return err;
    uint64_t cookie = 0;
    struct file_entry e;
    int n = 0, r;
    while ((r = fs->ops->readdir(&f, &cookie, &e)) == 1)
        n++;
    fs->ops->close(&f);
    return r < 0 ? r : n;
}

/* Read every file under `path` (errors are failures). */
static void read_tree(struct filesystem *fs, const char *path, int depth)
{
    struct vfs_file f;
    if (open_file(fs, path, FILE_READ, &f) < 0) {
        fail("open %s", path);
        return;
    }
    uint64_t cookie = 0;
    struct file_entry e;
    int r;
    static uint8_t buffer[1 << 16];
    while ((r = fs->ops->readdir(&f, &cookie, &e)) == 1) {
        char child[600];
        snprintf(child, sizeof child, "%s%s%s", path, *path ? "/" : "", e.name);
        if (e.type == FILE_TYPE_DIR && depth < 16) {
            read_tree(fs, child, depth + 1);
        } else if (e.type == FILE_TYPE_FILE) {
            struct vfs_file g;
            if (open_file(fs, child, FILE_READ, &g) < 0) {
                fail("open %s", child);
                continue;
            }
            /* Small files whole; big (sparse) ones only their start. */
            uint64_t size = e.size < (8u << 20) ? e.size : (1u << 20);
            for (uint64_t at = 0; at < size; at += sizeof buffer) {
                long n = fs->ops->read(&g, at, buffer, sizeof buffer);
                if (n < 0) {
                    fail("read %s at %llu: %ld", child, (unsigned long long)at, n);
                    break;
                }
            }
            fs->ops->close(&g);
        }
    }
    if (r < 0)
        fail("readdir %s: %d", path, r);
    fs->ops->close(&f);
}

/* The driver's own checker (ext4_fsck.c) must agree with e2fsck. */
static void own_check(struct filesystem *fs, const char *what)
{
    struct ext4_check_report r;
    int err = ext4_check(fs, &r);
    if (err < 0 || r.problems != 0)
        fail("%s: ext4_check says %d, %u problem(s)", what, err, r.problems);
}

static uint8_t *new_volume(size_t size, const char *label)
{
    uint8_t *image = calloc(1, size);
    struct fuzz_disk d;
    fuzz_disk_init(&d, "vol0", image, size, false);
    int err = ext4_format(&d.dev, label);
    if (err < 0) {
        fail("format %zu bytes: %d", size, err);
        free(image);
        return NULL;
    }
    return image;
}

/* --------------------------------------------------------- operations -- */

static uint8_t big[1 << 22];

static void operations(size_t size, const char *name, bool fill_up)
{
    printf("  operations on a new %zu MiB volume\n", size >> 20);
    uint8_t *image = new_volume(size, "Kovalen");
    if (image == NULL)
        return;
    char path[512];
    save("fresh.img", image, size, path);
    e2fsck_clean("a new volume", path);

    struct fuzz_disk d;
    fuzz_disk_init(&d, "vol0", image, size, false);
    struct filesystem *fs = mount(&d);
    if (fs == NULL)
        return;
    const struct fs_ops *ops = fs->ops;
    CHECK(!fs->read_only, "a new volume mounts read-only: %s", ext4_why_read_only(fs));
    int err;

    /* Files of every size. */
    static const size_t sizes[] = { 0, 1, 59, 60, 1023, 1024, 1025, 4096, 70000, 1 << 20 };
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        char p[64];
        snprintf(p, sizeof p, "file-%zu", sizes[i]);
        fill(big, sizes[i], (uint32_t)i, 0);
        CHECK_EQ(write_file(fs, p, big, sizes[i]), 0);
    }
    /* Folders, deep. */
    CHECK_EQ(ops->mkdir(fs, "a"), 0);
    CHECK_EQ(ops->mkdir(fs, "a/b"), 0);
    CHECK_EQ(ops->mkdir(fs, "a/b/c"), 0);
    CHECK_EQ(ops->mkdir(fs, "a"), -EEXIST);
    CHECK_EQ(write_file(fs, "a/b/c/deep.txt", "deep down\n", 10), 0);
    struct file_info info = info_of(fs, "a", &err);
    CHECK_EQ(info.links, 3);
    info = info_of(fs, "", &err);
    CHECK_EQ(info.links, 4);            /* ., .., lost+found, a */

    /* A folder of many entries (several blocks), then most deleted. */
    CHECK_EQ(ops->mkdir(fs, "many"), 0);
    for (int i = 0; i < 700; i++) {
        char p[64];
        snprintf(p, sizeof p, "many/entry with a longish name %04d.txt", i);
        CHECK_EQ(write_file(fs, p, p, strlen(p)), 0);
    }
    CHECK_EQ(count_entries(fs, "many"), 700);
    for (int i = 0; i < 700; i += 3) {
        char p[64];
        snprintf(p, sizeof p, "many/entry with a longish name %04d.txt", i);
        CHECK_EQ(ops->unlink(fs, p), 0);
    }
    CHECK_EQ(count_entries(fs, "many"), 700 - 234);

    /* Holes, and a file past 4 GiB (nearly all hole). */
    struct vfs_file f;
    CHECK_EQ(open_file(fs, "sparse.bin", FILE_WRITE | FILE_CREATE, &f), 0);
    CHECK_EQ(ops->write(&f, 100000, "middle", 6), 6);
    CHECK_EQ(ops->write(&f, (5ull << 30) + 3, "end", 3), 3);
    CHECK_EQ(ops->write(&f, (4ull << 30) - 2, "across", 6), 6);
    ops->close(&f);
    char small[16];
    CHECK_EQ(read_file(fs, "sparse.bin", (4ull << 30) - 2, small, 6), 6);
    CHECK(memcmp(small, "across", 6) == 0, "sparse.bin across 4 GiB");
    CHECK_EQ(read_file(fs, "sparse.bin", 50000, small, 8), 8);
    CHECK(memcmp(small, "\0\0\0\0\0\0\0\0", 8) == 0, "sparse.bin hole");
    info = info_of(fs, "sparse.bin", &err);
    CHECK_EQ(info.size, (5ull << 30) + 6);

    /* A deep extent tree: every other block written, so no two merge. */
    CHECK_EQ(open_file(fs, "fragmented.bin", FILE_WRITE | FILE_CREATE, &f), 0);
    for (int i = 0; i < 3000; i++) {
        fill(big, 100, 77, (uint64_t)i * 2 * 1024);
        CHECK_EQ(ops->write(&f, (uint64_t)i * 2 * 1024, big, 100), 100);
    }
    ops->close(&f);
    for (int i = 0; i < 3000; i += 97) {
        CHECK_EQ(read_file(fs, "fragmented.bin", (uint64_t)i * 2 * 1024, big, 100), 100);
        CHECK(matches(big, 100, 77, (uint64_t)i * 2 * 1024), "fragmented.bin piece %d", i);
    }
    /* Cut it in half, then a little more, then grow it again. */
    CHECK_EQ(open_file(fs, "fragmented.bin", FILE_WRITE, &f), 0);
    CHECK_EQ(ops->truncate(&f, 1500 * 2 * 1024 + 50), 0);
    CHECK_EQ(ops->truncate(&f, 333 * 2 * 1024 + 10), 0);
    CHECK_EQ(ops->truncate(&f, 2000 * 2 * 1024), 0);
    ops->close(&f);
    CHECK_EQ(read_file(fs, "fragmented.bin", 333 * 2 * 1024, big, 100), 100);
    CHECK(matches(big, 10, 77, 333 * 2 * 1024), "kept part");
    CHECK(big[10] == 0 && big[99] == 0, "the cut part reads as zeros");

    /* Rename: same folder, across folders, over a file, a folder. */
    CHECK_EQ(ops->rename(fs, "file-1", "file-one"), 0);
    CHECK_EQ(ops->rename(fs, "file-one", "a/b/file-one"), 0);
    CHECK_EQ(ops->rename(fs, "file-59", "a/b/file-one"), 0);
    info = info_of(fs, "a/b/file-one", &err);
    CHECK_EQ(info.size, 59);
    CHECK_EQ(ops->rename(fs, "a/b", "moved-b"), 0);
    info = info_of(fs, "a", &err);
    CHECK_EQ(info.links, 2);
    info = info_of(fs, "moved-b", &err);
    CHECK_EQ(info.links, 3);
    CHECK_EQ(ops->rename(fs, "moved-b", "moved-b/c/inside"), -EINVAL);
    CHECK_EQ(ops->mkdir(fs, "empty"), 0);
    CHECK_EQ(ops->rename(fs, "moved-b", "empty"), 0);     /* over an empty folder */
    CHECK_EQ(ops->stat(fs, "empty/c/deep.txt", &info), 0);
    CHECK_EQ(ops->rename(fs, "a", "empty"), -ENOTEMPTY);

    /* Links. */
    CHECK_EQ(ops->link(fs, "file-4096", "a/hard"), 0);
    info = info_of(fs, "file-4096", &err);
    CHECK_EQ(info.links, 2);
    CHECK_EQ(ops->symlink(fs, "fast-link", "file-4096"), 0);
    char target[300];
    memset(target, 'x', 200);
    target[200] = '\0';
    CHECK_EQ(ops->symlink(fs, "slow-link", target), 0);
    char got[512];
    CHECK_EQ(ops->readlink(fs, "slow-link", got, sizeof got), 200);
    CHECK_EQ(ops->readlink(fs, "fast-link", got, sizeof got), 9);
    CHECK_EQ(ops->unlink(fs, "file-4096"), 0);
    info = info_of(fs, "a/hard", &err);
    CHECK_EQ(info.links, 1);

    /* chmod, chown. */
    CHECK_EQ(ops->chmod(fs, "a/hard", 0600), 0);
    CHECK_EQ(ops->chown(fs, "a/hard", 70000, 80000), 0);
    info = info_of(fs, "a/hard", &err);
    CHECK_EQ(info.mode, 0600);
    CHECK_EQ(info.uid, 70000);
    CHECK_EQ(info.gid, 80000);

    /* rmdir. */
    CHECK_EQ(ops->rmdir(fs, "a"), -ENOTEMPTY);
    CHECK_EQ(ops->unlink(fs, "a/hard"), 0);
    CHECK_EQ(ops->rmdir(fs, "a"), 0);
    CHECK_EQ(ops->stat(fs, "a", &info), -ENOENT);

    /* Deleted while open: readable until closed, freed at close. */
    fill(big, 300000, 5, 0);
    CHECK_EQ(write_file(fs, "open-deleted", big, 300000), 0);
    struct fs_info before, after;
    ops->statfs(fs, &before);
    CHECK_EQ(open_file(fs, "open-deleted", FILE_READ, &f), 0);
    CHECK_EQ(ops->unlink(fs, "open-deleted"), 0);
    CHECK_EQ(ops->read(&f, 1000, big, 100), 100);
    CHECK(matches(big, 100, 5, 1000), "a deleted file still reads while open");
    ops->close(&f);
    ops->sync(fs);
    ops->statfs(fs, &after);
    CHECK(after.free_bytes >= before.free_bytes + 290000, "the blocks came back at close");

    if (!fill_up)
        goto done;
    /* Space runs out: a clean -ENOSPC (or short write), and it all comes
     * back when the file goes. */
    ops->statfs(fs, &before);
    CHECK_EQ(open_file(fs, "filler", FILE_WRITE | FILE_CREATE, &f), 0);
    uint64_t at = 0;
    long n;
    memset(big, 0x5A, sizeof big);
    while ((n = ops->write(&f, at, big, sizeof big)) > 0)
        at += (uint64_t)n;
    CHECK_EQ(n, -ENOSPC);
    ops->close(&f);
    CHECK_EQ(write_file(fs, "one-more", "x", 1), -ENOSPC);
    /* No sync: the space it frees must be usable at once (it comes back
     * when the transaction commits, which the next allocation forces). */
    CHECK_EQ(ops->unlink(fs, "filler"), 0);
    ops->statfs(fs, &after);
    CHECK_EQ(after.free_bytes, before.free_bytes);
    /* Inodes run out. */
    CHECK_EQ(ops->mkdir(fs, "inodes"), 0);
    int made = 0;
    for (;;) {
        char p[64];
        snprintf(p, sizeof p, "inodes/%d", made);
        err = write_file(fs, p, NULL, 0);
        if (err < 0)
            break;
        made++;
    }
    CHECK_EQ(err, -ENOSPC);
    CHECK(made > 100, "made only %d inodes", made);
    for (int i = 0; i < made; i++) {
        char p[64];
        snprintf(p, sizeof p, "inodes/%d", i);
        CHECK_EQ(ops->unlink(fs, p), 0);
    }
    CHECK_EQ(ops->rmdir(fs, "inodes"), 0);

done:
    read_tree(fs, "", 0);
    own_check(fs, name);
    unmount(fs);

    /* Again, mounted afresh. */
    fs = mount(&d);
    if (fs == NULL)
        return;
    read_tree(fs, "", 0);
    own_check(fs, name);
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        char p[64];
        snprintf(p, sizeof p, "file-%zu", sizes[i]);
        if (sizes[i] == 1 || sizes[i] == 59 || sizes[i] == 4096)
            continue;
        long r = read_file(fs, p, 0, big, sizeof big);
        CHECK_EQ(r, (long)sizes[i]);
        CHECK(matches(big, sizes[i], (uint32_t)i, 0), "%s after mounting again", p);
    }
    CHECK_EQ(count_entries(fs, "many"), 700 - 234);
    unmount(fs);
    save(name, image, size, path);
    e2fsck_clean("after the operations", path);
    free(image);
}

/* ----------------------------------------------------- power cuts -- */

/* The "disk": what it holds for good is `durable`; the driver reads its
 * own writes at once (the live image, as from a disk's cache), but they
 * wait in a list until a sync. The power goes after `budget` sectors:
 * then a random part of the waiting writes lands, and nothing more. */
struct pending {
    uint64_t lba;
    size_t count;
    uint8_t *data;
};
static struct pending *waiting;
static size_t waiting_count, waiting_capacity;
static uint64_t budget, written;
static bool power_off;
static uint32_t chance;

static uint32_t next_random(void)
{
    chance = chance * 1103515245u + 12345u;
    return chance >> 16;
}

static uint8_t *durable;

static void land(bool all)
{
    for (size_t i = 0; i < waiting_count; i++) {
        if (all || next_random() % 2 == 0)
            memcpy(durable + waiting[i].lba * 512, waiting[i].data, waiting[i].count * 512);
        free(waiting[i].data);
    }
    waiting_count = 0;
}

static int cut_write(struct fuzz_disk *d, uint64_t lba, size_t count, const void *buffer)
{
    memcpy(d->data + lba * 512, buffer, count * 512);     /* the live image */
    if (power_off)
        return 0;                       /* lost, but the driver can't tell */
    if (written + count > budget) {
        land(false);
        power_off = true;
        return 0;
    }
    written += count;
    if (waiting_count == waiting_capacity) {
        waiting_capacity = waiting_capacity ? waiting_capacity * 2 : 256;
        waiting = realloc(waiting, waiting_capacity * sizeof *waiting);
    }
    waiting[waiting_count].lba = lba;
    waiting[waiting_count].count = count;
    waiting[waiting_count].data = malloc(count * 512);
    memcpy(waiting[waiting_count].data, buffer, count * 512);
    waiting_count++;
    return 0;
}

static int cut_sync(struct block_device *dev)
{
    (void)dev;
    if (!power_off)
        land(true);
    return 0;
}

/* What happens on the volume: every kind of change, synced now and then
 * (as the flusher would), a file left open after being deleted. */
static void workload(struct filesystem *fs)
{
    const struct fs_ops *ops = fs->ops;
    struct vfs_file f, open_deleted;
    ops->mkdir(fs, "docs");
    ops->mkdir(fs, "docs/old");
    for (int i = 0; i < 40; i++) {
        char p[64];
        snprintf(p, sizeof p, "docs/note-%02d.txt", i);
        fill(big, 1000 + 300 * i, i, 0);
        write_file(fs, p, big, 1000 + 300 * i);
        if (i % 10 == 9)
            ops->sync(fs);
    }
    fill(big, 200000, 99, 0);
    write_file(fs, "keep.bin", big, 200000);
    ops->sync(fs);
    open_file(fs, "docs/note-05.txt", FILE_READ, &open_deleted);
    ops->unlink(fs, "docs/note-05.txt");
    for (int i = 0; i < 40; i += 2) {
        char a[64], b[64];
        snprintf(a, sizeof a, "docs/note-%02d.txt", i);
        snprintf(b, sizeof b, "docs/old/note-%02d.txt", i);
        ops->rename(fs, a, b);
    }
    ops->sync(fs);
    if (open_file(fs, "keep.bin", FILE_WRITE, &f) == 0) {
        ops->truncate(&f, 50000);
        fill(big, 30000, 7, 40000);
        ops->write(&f, 40000, big, 30000);
        ops->write(&f, 3000000, "far", 3);
        ops->close(&f);
    }
    ops->link(fs, "keep.bin", "docs/keep-link");
    ops->symlink(fs, "docs/link", "../keep.bin");
    ops->rmdir(fs, "docs/old");         /* not empty: refused */
    for (int i = 1; i < 40; i += 4) {
        char p[64];
        snprintf(p, sizeof p, "docs/note-%02d.txt", i);
        ops->unlink(fs, p);
    }
    ops->chmod(fs, "keep.bin", 0600);
    ops->sync(fs);
    ops->rename(fs, "docs/old", "old-docs");
    for (int i = 0; i < 300; i++) {
        char p[64];
        snprintf(p, sizeof p, "old-docs/x%03d", i);
        write_file(fs, p, p, strlen(p));
    }
    ops->sync(fs);
    /* A file with an extent tree in blocks of its own, and a folder of
     * several blocks: deleted, their blocks are REVOKED in the journal -
     * and then reused for data, which a replay must not overwrite. */
    if (open_file(fs, "frag.bin", FILE_WRITE | FILE_CREATE, &f) == 0) {
        for (int i = 0; i < 300; i++)
            ops->write(&f, (uint64_t)i * 2048, "piece", 5);
        ops->close(&f);
    }
    ops->sync(fs);
    ops->unlink(fs, "frag.bin");
    for (int i = 0; i < 300; i++) {
        char p[64];
        snprintf(p, sizeof p, "old-docs/x%03d", i);
        ops->unlink(fs, p);
    }
    for (int i = 0; i < 40; i += 2) {
        char p[64];
        snprintf(p, sizeof p, "old-docs/note-%02d.txt", i);
        ops->unlink(fs, p);
    }
    ops->rmdir(fs, "old-docs");
    ops->sync(fs);
    fill(big, 400000, 123, 0);
    write_file(fs, "reuse.bin", big, 400000);
    ops->sync(fs);
    /* Many small transactions: more than the journal holds, so it wraps
     * round and is checkpointed on the way. */
    ops->mkdir(fs, "wrap");
    for (int i = 0; i < 1500; i++) {
        char p[64];
        snprintf(p, sizeof p, "wrap/%04d", i);
        write_file(fs, p, p, 9);
        if (i % 20 == 19)
            ops->sync(fs);
    }
    ops->sync(fs);
    /* The open, deleted file is still open when the power goes (unless
     * it went at the very end, after the unmount - then it was closed). */
    (void)open_deleted;
}

static void power_cuts(int cuts)
{
    const size_t size = 16u << 20;
    uint8_t *base = new_volume(size, "Cuts");
    if (base == NULL)
        return;
    /* Count the workload's writes. */
    uint8_t *image = malloc(size);
    durable = malloc(size);
    struct fuzz_disk d;
    memcpy(image, base, size);
    memcpy(durable, base, size);
    fuzz_disk_init(&d, "cut0", image, size, false);
    fuzz_write_hook = cut_write;
    fuzz_sync_hook = cut_sync;
    budget = UINT64_MAX;
    written = 0;
    power_off = false;
    struct filesystem *fs = mount(&d);
    if (fs == NULL)
        return;
    workload(fs);
    unmount(fs);
    cut_sync(&d.dev);
    uint64_t total = written;
    printf("  power cuts: %d places in %llu sectors of writes\n", cuts,
           (unsigned long long)total);
    fuzz_block_users = 0;           /* the open file of the workload */

    int linux_failures = 0, ours = 0, replays = 0, orphans = 0;
    for (int c = 0; c <= cuts; c++) {
        uint64_t cut = total * (uint64_t)c / (uint64_t)cuts;
        memcpy(image, base, size);
        memcpy(durable, base, size);
        fuzz_disk_init(&d, "cut0", image, size, false);
        waiting_count = 0;
        budget = cut;
        written = 0;
        power_off = false;
        chance = (uint32_t)c * 2654435761u + 1;
        fuzz_write_hook = cut_write;
        fuzz_sync_hook = cut_sync;
        fs = mount(&d);
        if (fs == NULL)
            continue;
        workload(fs);
        unmount(fs);
        if (!power_off)
            land(true);
        fuzz_write_hook = NULL;
        fuzz_sync_hook = NULL;
        fuzz_block_users = 0;
        memcpy(image, durable, size);   /* the power comes back */

        char crashed[512], path[512];
        save("crashed.img", image, size, crashed);
        /* Did it stop with changes in the journal ("needs recovery")? */
        uint32_t incompat;
        memcpy(&incompat, image + 1024 + 0x60, 4);
        if (incompat & 0x4)
            replays++;
        uint32_t orphan;
        memcpy(&orphan, image + 1024 + 0xE8, 4);
        if (orphan != 0)
            orphans++;

        /* Linux's replay. */
        if (e2fsck != NULL) {
            int code = run_e2fsck("-fy -E journal_only", crashed, true);
            if (code > 1) {
                fail("cut %d (sector %llu): e2fsck can't replay the journal (%d)", c,
                     (unsigned long long)cut, code);
                linux_failures++;
            } else if (run_e2fsck("-fn", crashed, true) != 0) {
                fail("cut %d (sector %llu): not clean after Linux's replay", c,
                     (unsigned long long)cut);
                run_e2fsck("-fn", crashed, false);
                linux_failures++;
            }
        }

        /* Ours. */
        fs = mount(&d);
        if (fs == NULL) {
            ours++;
            continue;
        }
        if (fs->read_only) {
            fail("cut %d: read-only after the crash: %s", c, ext4_why_read_only(fs));
            ours++;
        }
        int before = failures;
        read_tree(fs, "", 0);
        own_check(fs, "after a power cut");
        /* What was synced before the cut is there. */
        struct file_info info;
        if (cut > total / 2 && fs->ops->stat(fs, "docs", &info) != 0)
            fail("cut %d: docs is gone", c);
        unmount(fs);
        fuzz_block_users = 0;
        save("replayed.img", image, size, path);
        char what[64];
        snprintf(what, sizeof what, "cut %d (sector %llu), replayed by Kovalen", c,
                 (unsigned long long)cut);
        e2fsck_clean(what, path);
        if (failures != before)
            ours++;
    }
    printf("  power cuts: %d stopped mounted (journal to replay), %d with orphans\n", replays,
           orphans);
    printf("  power cuts: %d bad after Kovalen's replay, %d after Linux's\n", ours,
           linux_failures);
    free(image);
    free(base);
}

/* ------------------------------------------------- volumes Linux made -- */

/* Write to one partition of the test disk run-tests.sh builds with Linux's
 * mkfs.ext4 (build/test-ext4-disk.img): the same changes the kernel test
 * ext4_reads_and_writes_volumes_linux_made makes, with Kovalen's own check
 * after every step, so a step that breaks something is named. */
static void linux_volume(const char *disk_path, uint64_t start, uint64_t size, const char *name)
{
    printf("  writing %s, made by Linux\n", name);
    FILE *in = fopen(disk_path, "rb");
    uint8_t *image = malloc(size);
    if (in == NULL || image == NULL || fseek(in, (long)start, SEEK_SET) != 0 ||
        fread(image, 1, size, in) != size) {
        fail("%s: can't read it from %s", name, disk_path);
        if (in != NULL)
            fclose(in);
        free(image);
        return;
    }
    fclose(in);
    struct fuzz_disk d;
    fuzz_disk_init(&d, "vol0", image, size, false);
    struct filesystem *fs = mount(&d);
    if (fs == NULL) {
        free(image);
        return;
    }
    const struct fs_ops *ops = fs->ops;
    if (fs->read_only) {
        printf("    read-only (%s): nothing to write\n", ext4_why_read_only(fs));
        unmount(fs);
        free(image);
        return;
    }
    char what[128];
#define STEP(label) do { snprintf(what, sizeof what, "%s: %s", name, label); own_check(fs, what); } while (0)
    STEP("as mounted");
    CHECK_EQ(ops->mkdir(fs, "Kovalen wrote this"), 0);
    CHECK_EQ(write_file(fs, "Kovalen wrote this/note.txt", "note\n", 5), 0);
    STEP("mkdir and a file");
    struct vfs_file f;
    CHECK_EQ(open_file(fs, "hello.txt", FILE_WRITE, &f), 0);
    CHECK_EQ(ops->write(&f, 18, "and more\n", 9), 9);
    ops->close(&f);
    CHECK_EQ(ops->unlink(fs, "hello-again.txt"), 0);
    STEP("hello.txt grown, its second name removed");
    CHECK_EQ(write_file(fs, "big-folder/entry-new.txt", "new\n", 4), 0);
    STEP("a name into the htree folder");
    CHECK_EQ(ops->unlink(fs, "big-folder/entry-0000.txt"), 0);
    STEP("a name out of the htree folder");
    CHECK_EQ(open_file(fs, "many-extents.bin", FILE_WRITE, &f), 0);
    CHECK_EQ(ops->truncate(&f, 150 * 8192), 0);
    ops->close(&f);
    STEP("many-extents.bin cut");
    CHECK_EQ(open_file(fs, "huge-sparse.bin", FILE_WRITE, &f), 0);
    CHECK_EQ(ops->write(&f, 9ull << 29, "kovalen", 7), 7);
    ops->close(&f);
    STEP("huge-sparse.bin written");
    CHECK_EQ(open_file(fs, "prealloc.bin", FILE_WRITE, &f), 0);
    CHECK_EQ(ops->write(&f, 20 * 4096, "MIDDLE", 6), 6);
    ops->close(&f);
    STEP("prealloc.bin written");
    CHECK_EQ(ops->rename(fs, "docs/a", "Kovalen wrote this/a"), 0);
    STEP("docs/a moved");
    CHECK_EQ(ops->symlink(fs, "Kovalen wrote this/link", "../hello.txt"), 0);
    STEP("a symlink");
    CHECK_EQ(ops->unlink(fs, "sticky/inside.txt"), 0);
    CHECK_EQ(ops->rmdir(fs, "sticky"), 0);
    STEP("sticky removed");
    CHECK_EQ(ops->chmod(fs, "secret.txt", 0600), 0);
    STEP("chmod");
#undef STEP
    unmount(fs);
    fs = mount(&d);
    if (fs != NULL) {
        snprintf(what, sizeof what, "%s: mounted again", name);
        own_check(fs, what);
        unmount(fs);
    }
    char path[512];
    snprintf(what, sizeof what, "linux-%s.img", name);
    save(what, image, size, path);
    e2fsck_clean(name, path);
    free(image);
}

/* The partitions of the Linux-made test disk (tests/make-ext4-disk.sh
 * makes it): start and size in MiB. */
static void linux_volumes(const char *disk_path)
{
    static const struct { uint64_t start_mib, size_mib; const char *name; } parts[] = {
        { 1, 64, "Ext4Home" }, { 65, 32, "Ext4Old" }, { 97, 32, "Ext2Disk" }, { 129, 32, "Ext4Tiny" },
    };
    for (size_t i = 0; i < sizeof parts / sizeof *parts; i++)
        linux_volume(disk_path, parts[i].start_mib << 20, parts[i].size_mib << 20, parts[i].name);
}

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "--linux") == 0) {
        out_dir = argc > 3 ? argv[3] : ".";
        e2fsck = getenv("E2FSCK");
        linux_volumes(argv[2]);
        printf("ext4 host check (Linux volumes): %s\n", failures ? "FAILED" : "all good");
        return failures ? 1 : 0;
    }
    if (argc < 2) {
        fprintf(stderr, "usage: ext4_check OUT_DIR [CUTS]\n");
        return 2;
    }
    out_dir = argv[1];
    e2fsck = getenv("E2FSCK");
    int cuts = argc > 2 ? atoi(argv[2]) : 200;
    operations(32u << 20, "operations-1k.img", true);
    operations(600u << 20, "operations-4k.img", false);
    power_cuts(cuts);
    if (failures > 0) {
        printf("ext4 host check: %d failure(s)\n", failures);
        return 1;
    }
    printf("ext4 host check: all good%s\n", e2fsck ? " (e2fsck agrees)" : "");
    return 0;
}
