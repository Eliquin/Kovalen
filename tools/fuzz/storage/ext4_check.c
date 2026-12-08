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
#include "fs/ext4_internal.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "proc/cred.h"

static const char *out_dir;
static const char *e2fsck;
static int failures;
static int err_ignored;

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

/* A tool of Linux's e2fsprogs, next to e2fsck. */
static void tool_path(char *out, size_t size, const char *tool)
{
    snprintf(out, size, "%s", e2fsck);
    char *slash = strrchr(out, '/');
    snprintf(slash ? slash + 1 : out, 32, "%s", tool);
}

/* Does dumpe2fs list `feature` for the image? */
static bool has_feature(const char *image, const char *feature)
{
    char command[1400], dumpe2fs[600];
    tool_path(dumpe2fs, sizeof dumpe2fs, "dumpe2fs");
    snprintf(command, sizeof command,
             "%s -h '%s' 2>/dev/null | grep '^Filesystem features:' | grep -qw '%s'",
             dumpe2fs, image, feature);
    return system(command) == 0;
}

/* ------------------------------------------------------------- format -- */

/* New volumes of many sizes (odd ones too): each e2fsck-clean, with
 * flex_bg, resize_inode and dir_index, and still clean once written to. */
static void format_sizes(void)
{
    static const uint64_t kib[] = {
        4096, 4097, 5000, 8193, 8200, 9000, 16384, 33000, 66000, 131073, 270000,
        524287, 524288, 600000, 2100000, 4300000,
    };
    printf("  new volumes of %zu sizes\n", sizeof kib / sizeof *kib);
    for (size_t i = 0; i < sizeof kib / sizeof *kib; i++) {
        size_t size = (size_t)kib[i] << 10;
        char what[64], name[64], path[512];
        snprintf(what, sizeof what, "a new %llu KiB volume", (unsigned long long)kib[i]);
        snprintf(name, sizeof name, "format-%llu.img", (unsigned long long)kib[i]);
        uint8_t *image = new_volume(size, "Sizes");
        if (image == NULL)
            continue;
        save(name, image, size, path);
        e2fsck_clean(what, path);
        if (e2fsck != NULL) {
            CHECK(has_feature(path, "flex_bg"), "%s: no flex_bg", what);
            CHECK(has_feature(path, "resize_inode"), "%s: no resize_inode", what);
            CHECK(has_feature(path, "dir_index"), "%s: no dir_index", what);
        }
        struct fuzz_disk d;
        fuzz_disk_init(&d, "vol0", image, size, false);
        struct filesystem *fs = mount(&d);
        if (fs != NULL) {
            CHECK(!fs->read_only, "%s mounts read-only", what);
            /* Enough to reach past group 0 on the small ones. */
            static uint8_t data[1 << 20];
            fill(data, sizeof data, (uint32_t)i, 0);
            int files = size < (64u << 20) ? 2 : 6;
            for (int f = 0; f < files; f++) {
                char p[64];
                snprintf(p, sizeof p, "file-%d", f);
                CHECK_EQ(write_file(fs, p, data, sizeof data), 0);
            }
            CHECK_EQ(fs->ops->mkdir(fs, "folder"), 0);
            own_check(fs, what);
            unmount(fs);
            save(name, image, size, path);
            e2fsck_clean(what, path);
        }
        free(image);
    }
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

/* -------------------------------------------------------- big folders -- */

/* Does the folder at `path` have an index, and how deep (-1: none)? */
static int index_depth(struct filesystem *fs, const char *path)
{
    struct volume *v = fs->data;
    struct node *n;
    if (ext4_walk(v, path, &n) < 0)
        return -2;
    int depth = -1;
    if (n->flags & FL_INDEX) {
        struct mapping m;
        uint8_t *b = malloc(v->block_size);
        if (ext4_map_block(v, n, 0, &m) == 0 && !m.zero && ext4_meta_read(v, m.physical, b) == 0)
            depth = b[0x1E];
        free(b);
    }
    ext4_node_put(v, n);
    return depth;
}

/* Linux's debugfs, next to e2fsck. */
static void debugfs_path(char *out, size_t size)
{
    snprintf(out, size, "%s", e2fsck);
    char *slash = strrchr(out, '/');
    snprintf(slash ? slash + 1 : out, 32, "debugfs");
}

/* The index's entries with the "continued" bit (a hash split over two
 * leaves), as Linux's debugfs lists them. */
static int continued_entries(const char *image, const char *folder)
{
    if (e2fsck == NULL)
        return -1;
    char command[1200], debugfs[600];
    debugfs_path(debugfs, sizeof debugfs);
    snprintf(command, sizeof command, "%s -R 'htree %s' '%s' 2>/dev/null", debugfs, folder, image);
    FILE *p = popen(command, "r");
    if (p == NULL)
        return -1;
    char line[512];
    int odd = 0;
    while (fgets(line, sizeof line, p) != NULL) {
        unsigned hash, block;
        int entry;
        if (sscanf(line, "Entry #%d: Hash 0x%x, block %u", &entry, &hash, &block) == 3 &&
            (hash & 1))
            odd++;
    }
    pclose(p);
    return odd;
}

static void big_name(char *out, size_t size, const char *folder, int i)
{
    /* Names of many lengths. */
    snprintf(out, size, "%s/file %05d %.*s", folder, i, i % 47,
             "with some padding to make the names longer.....");
}

static void big_folders(size_t size, const char *name)
{
    printf("  big folders on a new %zu MiB volume\n", size >> 20);
    uint8_t *image = new_volume(size, "Big");
    if (image == NULL)
        return;
    struct fuzz_disk d;
    fuzz_disk_init(&d, "vol0", image, size, false);
    struct filesystem *fs = mount(&d);
    if (fs == NULL)
        return;
    const struct fs_ops *ops = fs->ops;
    const int count = 5000;
    char p[300], q[300];
    CHECK_EQ(ops->mkdir(fs, "big"), 0);
    CHECK_EQ(ops->mkdir(fs, "other"), 0);
    for (int i = 0; i < count; i++) {
        big_name(p, sizeof p, "big", i);
        CHECK_EQ(write_file(fs, p, p, strlen(p)), 0);
        if (i == 10)
            CHECK_EQ(index_depth(fs, "big"), -1);     /* one block: no index yet */
    }
    CHECK_EQ(index_depth(fs, "big"), size < (64u << 20) ? 1 : 0);
    CHECK_EQ(count_entries(fs, "big"), count);
    struct file_info info;
    for (int i = 0; i < count; i++) {
        big_name(p, sizeof p, "big", i);
        CHECK_EQ(ops->stat(fs, p, &info), 0);
        CHECK_EQ(info.size, strlen(p));
    }
    CHECK_EQ(ops->stat(fs, "big/not there", &info), -ENOENT);
    /* Every third goes; every fifth moves to the other folder; every
     * seventh is renamed in place; then new names come. */
    for (int i = 0; i < count; i += 3) {
        big_name(p, sizeof p, "big", i);
        CHECK_EQ(ops->unlink(fs, p), 0);
    }
    int moved = 0;
    for (int i = 1; i < count; i++) {
        if (i % 3 == 0)
            continue;
        big_name(p, sizeof p, "big", i);
        if (i % 5 == 0) {
            big_name(q, sizeof q, "other", i);
            CHECK_EQ(ops->rename(fs, p, q), 0);
            moved++;
        } else if (i % 7 == 0) {
            snprintf(q, sizeof q, "big/renamed %d", i);
            CHECK_EQ(ops->rename(fs, p, q), 0);
        }
    }
    for (int i = 0; i < count / 2; i++) {
        snprintf(p, sizeof p, "big/again %d", i);
        CHECK_EQ(ops->mkdir(fs, p), 0);
    }
    /* A file over another (rename replaces it), across the folders. */
    big_name(p, sizeof p, "other", 10);
    big_name(q, sizeof q, "big", 1);
    CHECK_EQ(ops->rename(fs, p, q), 0);
    int left = count - (count + 2) / 3 - moved + count / 2;
    moved--;
    CHECK_EQ(ops->rename(fs, q, "big/again 3"), -EISDIR);
    CHECK_EQ(count_entries(fs, "big"), left);
    CHECK_EQ(count_entries(fs, "other"), moved);
    /* A folder with an index moves, and its ".." follows. */
    CHECK_EQ(ops->rename(fs, "other", "big/again 7/other"), 0);
    CHECK_EQ(ops->stat(fs, "big/again 7/other", &info), 0);
    CHECK_EQ(index_depth(fs, "big/again 7/other"), 0);
    CHECK_EQ(info.links, 2);
    info = info_of(fs, "big/again 7", &err_ignored);
    CHECK_EQ(info.links, 3);
    for (int i = 1; i < count; i++) {
        big_name(p, sizeof p, "big", i);
        int want = i % 3 == 0 || i % 5 == 0 || i % 7 == 0 ? -ENOENT : 0;
        CHECK_EQ(ops->stat(fs, p, &info), want);
    }
    read_tree(fs, "", 0);
    own_check(fs, name);
    unmount(fs);
    fs = mount(&d);
    if (fs != NULL) {
        CHECK_EQ(count_entries(fs, "big"), left);
        snprintf(p, sizeof p, "big/renamed %d", 7 * 11);
        CHECK_EQ(fs->ops->stat(fs, p, &info), 0);
        own_check(fs, name);
        unmount(fs);
    }
    char path[512];
    save(name, image, size, path);
    e2fsck_clean(name, path);
    free(image);
}

/* Names whose hashes are equal, in pairs: many, so that leaves are split
 * between two names of one hash and the index needs its "continued" bit. */
struct named_hash {
    uint32_t hash, index;
};

static int by_hash(const void *a, const void *b)
{
    const struct named_hash *x = a, *y = b;
    return x->hash < y->hash ? -1 : x->hash > y->hash ? 1 : (int)x->index - (int)y->index;
}

static void collisions(size_t size, const char *name)
{
    printf("  hash collisions on a new %zu MiB volume\n", size >> 20);
    uint8_t *image = new_volume(size, "Same");
    if (image == NULL)
        return;
    struct fuzz_disk d;
    fuzz_disk_init(&d, "vol0", image, size, false);
    struct filesystem *fs = mount(&d);
    if (fs == NULL)
        return;
    struct volume *v = fs->data;
    uint32_t version = v->def_hash_version + (v->hash_unsigned ? 3 : 0);
    const uint32_t tries = 3u << 20;
    struct named_hash *all = malloc(tries * sizeof *all);
    for (uint32_t i = 0; i < tries; i++) {
        char n[32];
        snprintf(n, sizeof n, "c%07u", i);
        all[i] = (struct named_hash){ ext4_dx_hash(v, version, n, strlen(n)), i };
    }
    qsort(all, tries, sizeof *all, by_hash);
    uint32_t *pairs = malloc(tries * sizeof *pairs);
    uint32_t found = 0;
    for (uint32_t i = 0; i + 1 < tries; i++)
        if (all[i].hash == all[i + 1].hash) {
            pairs[found++] = all[i].index;
            pairs[found++] = all[i + 1].index;
            i++;
        }
    free(all);
    printf("    %u names in pairs of one hash\n", found);
    CHECK(found >= 1000, "too few colliding names: %u", found);
    const struct fs_ops *ops = fs->ops;
    char p[64];
    CHECK_EQ(ops->mkdir(fs, "same"), 0);
    for (uint32_t i = 0; i < found; i++) {
        snprintf(p, sizeof p, "same/c%07u", pairs[i]);
        CHECK_EQ(write_file(fs, p, p, 3), 0);
    }
    struct file_info info;
    for (uint32_t i = 0; i < found; i++) {
        snprintf(p, sizeof p, "same/c%07u", pairs[i]);
        CHECK_EQ(ops->stat(fs, p, &info), 0);
    }
    /* One name of every fourth pair goes; its twin must still be found. */
    for (uint32_t i = 0; i + 1 < found; i += 8) {
        snprintf(p, sizeof p, "same/c%07u", pairs[i + 1]);
        CHECK_EQ(ops->unlink(fs, p), 0);
        snprintf(p, sizeof p, "same/c%07u", pairs[i]);
        CHECK_EQ(ops->stat(fs, p, &info), 0);
    }
    CHECK_EQ(count_entries(fs, "same"), (int)(found - (found + 7) / 8));
    own_check(fs, name);
    unmount(fs);
    char path[512];
    save(name, image, size, path);
    e2fsck_clean(name, path);
    int odd = continued_entries(path, "same");
    if (odd >= 0) {
        printf("    %d index entries marked \"continued\"\n", odd);
        CHECK(odd > 0, "no leaf was split between two names of one hash");
    }
    free(pairs);
    free(image);
}

/* An index as deep as it may go: without largedir (two levels), the
 * folder is full - a clean -ENOSPC; with it, a third level. Long names
 * and 1 KiB blocks: three names a leaf, so it fills soon. */
static void index_limits(bool largedir)
{
    const size_t size = 96u << 20;
    printf("  a folder index to its limit (%s)\n", largedir ? "largedir: 3 levels" : "2 levels");
    uint8_t *image = new_volume(size, "Deep");
    if (image == NULL)
        return;
    if (largedir) {
        uint8_t *sb = image + 1024;
        uint32_t incompat;
        memcpy(&incompat, sb + SB_INCOMPAT, 4);
        incompat |= INCOMPAT_LARGEDIR;
        memcpy(sb + SB_INCOMPAT, &incompat, 4);
        uint32_t c = ext4_sb_csum(sb);
        memcpy(sb + SB_CHECKSUM, &c, 4);
    }
    struct fuzz_disk d;
    fuzz_disk_init(&d, "vol0", image, size, false);
    struct filesystem *fs = mount(&d);
    if (fs == NULL)
        return;
    const struct fs_ops *ops = fs->ops;
    CHECK_EQ(ops->mkdir(fs, "deep"), 0);
    char p[300];
    int made = 0, err = 0, files = 0, limit = largedir ? 80000 : 200000;
    while (made < limit) {
        if (made % 60000 == 0) {
            snprintf(p, sizeof p, "target-%d", files++);
            CHECK_EQ(write_file(fs, p, "x", 1), 0);
        }
        char q[300];
        snprintf(q, sizeof q, "deep/%06d%0244d", made, 0);
        err = ops->link(fs, p, q);
        if (err < 0)
            break;
        made++;
        if (largedir && made % 1000 == 0 && index_depth(fs, "deep") == 2)
            break;                      /* three levels, and some names in them */
    }
    printf("    %d names, then %d; index depth %d\n", made, err, index_depth(fs, "deep"));
    struct fs_info info;
    ops->statfs(fs, &info);
    if (largedir) {
        CHECK_EQ(err, 0);
        CHECK_EQ(index_depth(fs, "deep"), 2);
    } else {
        CHECK_EQ(err, -ENOSPC);
        CHECK(info.free_bytes > (8u << 20), "the volume, not the index, ran out");
        CHECK_EQ(index_depth(fs, "deep"), 1);
        CHECK(!fs->read_only, "a full index made the volume read-only");
        /* A name out, a name in. */
        snprintf(p, sizeof p, "deep/%06d%0244d", 77, 0);
        CHECK_EQ(ops->unlink(fs, p), 0);
        CHECK_EQ(ops->link(fs, "target-0", p), 0);
    }
    CHECK_EQ(count_entries(fs, "deep"), made);
    own_check(fs, "deep index");
    unmount(fs);
    char path[512];
    save(largedir ? "index-largedir.img" : "index-full.img", image, size, path);
    e2fsck_clean(largedir ? "a 3-level index" : "a full 2-level index", path);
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
    /* "wrap" has an index now: names out of it, and across to "docs". */
    for (int i = 0; i < 1500; i += 2) {
        char a[64], b[64];
        snprintf(a, sizeof a, "wrap/%04d", i);
        snprintf(b, sizeof b, "docs/w%04d", i);
        if (i % 4 == 0)
            ops->rename(fs, a, b);
        else
            ops->unlink(fs, a);
        if (i % 100 == 98)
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

/* -------------------------------------------------------------- grow -- */

static uint64_t blocks_of(const uint8_t *image)
{
    uint32_t lo, hi, incompat;
    memcpy(&lo, image + 1024 + 0x04, 4);
    memcpy(&hi, image + 1024 + 0x150, 4);
    memcpy(&incompat, image + 1024 + 0x60, 4);
    return lo | ((incompat & 0x80) ? (uint64_t)hi << 32 : 0);
}

/* An image file into memory, `size` bytes (zeros past the file's end). */
static uint8_t *load_image(const char *path, size_t size)
{
    uint8_t *image = calloc(1, size);
    FILE *in = fopen(path, "rb");
    if (in == NULL) {
        fail("can't read %s", path);
        free(image);
        return NULL;
    }
    size_t got = fread(image, 1, size, in);
    (void)got;
    fclose(in);
    return image;
}

/* Files "keep-N" of 300 KiB each, a folder of names; checked by keep_check. */
static void keep_write(struct filesystem *fs, int count)
{
    static uint8_t data[300 << 10];
    fs->ops->mkdir(fs, "names");
    for (int i = 0; i < count; i++) {
        char p[64];
        snprintf(p, sizeof p, "keep-%d", i);
        fill(data, sizeof data, (uint32_t)i + 7, 0);
        CHECK_EQ(write_file(fs, p, data, sizeof data), 0);
    }
    for (int i = 0; i < 400; i++) {
        char p[64];
        snprintf(p, sizeof p, "names/a file named %04d", i);
        CHECK_EQ(write_file(fs, p, p, 8), 0);
    }
}

static void keep_check(struct filesystem *fs, int count, const char *what)
{
    static uint8_t data[300 << 10];
    for (int i = 0; i < count; i++) {
        char p[64];
        snprintf(p, sizeof p, "keep-%d", i);
        long got = read_file(fs, p, 0, data, sizeof data);
        CHECK(got == (long)sizeof data && matches(data, sizeof data, (uint32_t)i + 7, 0),
              "%s: %s is not as written", what, p);
    }
    CHECK_EQ(count_entries(fs, "names"), 400);
}

/* Use the new room: files filling about half of what is free. */
static void use_room(struct filesystem *fs, const char *what)
{
    struct fs_info st;
    if (fs->ops->statfs(fs, &st) != 0) {
        fail("%s: statfs", what);
        return;
    }
    static uint8_t data[1 << 20];
    uint64_t want = st.free_bytes / 2 / sizeof data;
    if (want > 1200)
        want = 1200;
    for (uint64_t i = 0; i < want; i++) {
        char p[64];
        snprintf(p, sizeof p, "room-%llu", (unsigned long long)i);
        fill(data, sizeof data, (uint32_t)i, 0);
        int err = write_file(fs, p, data, sizeof data);
        if (err != 0) {
            fail("%s: writing %s into the new room: %d", what, p, err);
            break;
        }
    }
}

/* Grow the volume in `image` (on a device of `size` bytes) to fill it:
 * clean for e2fsck, the old files intact, the new room usable. */
static void grow_and_check(uint8_t *image, size_t size, const char *name, const char *what,
                           int keep)
{
    uint64_t before = blocks_of(image);
    struct fuzz_disk d;
    fuzz_disk_init(&d, "vol0", image, size, false);
    char why[200] = "";
    int err = ext4_grow(&d.dev, size / 512, why, sizeof why);
    fuzz_block_users = 0;
    if (err != 0) {
        fail("%s: grow: %d (%s)", what, err, why);
        return;
    }
    CHECK(blocks_of(image) > before, "%s: no bigger (%llu blocks)", what,
          (unsigned long long)before);
    char path[512];
    save(name, image, size, path);
    e2fsck_clean(what, path);
    struct filesystem *fs = mount(&d);
    if (fs == NULL)
        return;
    CHECK(!fs->read_only, "%s: read-only after growing: %s", what, ext4_why_read_only(fs));
    if (keep >= 0)
        keep_check(fs, keep, what);
    use_room(fs, what);
    own_check(fs, what);
    unmount(fs);
    fuzz_block_users = 0;
    save(name, image, size, path);
    char again[160];
    snprintf(again, sizeof again, "%s, then written", what);
    e2fsck_clean(again, path);
}

/* Kovalen's volumes: from `from` MiB to each size in turn. */
static void grow_kovalen(size_t from, const size_t *to, int count, uint32_t step_limit)
{
    size_t size = to[count - 1] << 20;
    printf("  growing a new %zu MiB volume to %zu MiB in %d go(es)%s\n", from, to[count - 1],
           count, step_limit ? ", in small steps" : "");
    uint8_t *image = calloc(1, size);
    struct fuzz_disk d;
    fuzz_disk_init(&d, "vol0", image, from << 20, false);
    if (ext4_format(&d.dev, "Grow") != 0) {
        fail("format %zu MiB", from);
        free(image);
        return;
    }
    struct filesystem *fs = mount(&d);
    if (fs == NULL) {
        free(image);
        return;
    }
    keep_write(fs, 6);
    unmount(fs);
    fuzz_block_users = 0;
    ext4_grow_step_limit = step_limit;
    for (int i = 0; i < count; i++) {
        char what[96];
        snprintf(what, sizeof what, "%zu MiB grown to %zu MiB", from, to[i]);
        grow_and_check(image, to[i] << 20, "grown.img", what, 6);
    }
    ext4_grow_step_limit = 0;
    free(image);
}

/* What can't be done is refused, with words, and changes nothing. */
static void grow_refusals(void)
{
    printf("  growing: what is refused\n");
    const size_t size = 64u << 20;
    uint8_t *image = calloc(1, size);
    struct fuzz_disk d;
    fuzz_disk_init(&d, "vol0", image, 16u << 20, false);
    if (ext4_format(&d.dev, "No") != 0) {
        fail("format 16 MiB");
        free(image);
        return;
    }
    uint8_t *copy = malloc(size);
    memcpy(copy, image, size);
    char why[200];
    /* Smaller. */
    fuzz_disk_init(&d, "vol0", image, 16u << 20, false);
    CHECK(ext4_grow(&d.dev, (8u << 20) / 512, why, sizeof why) < 0 && strstr(why, "smaller"),
          "shrinking isn't refused: %s", why);
    /* Bigger than the device. */
    CHECK(ext4_grow(&d.dev, (64u << 20) / 512, why, sizeof why) < 0, "past the device: %s",
          why);
    /* No reserved blocks: only as far as the last descriptor block goes. */
    image[1024 + 0xCE] = 0;
    image[1024 + 0xCF] = 0;
    struct ext4_grow_info info;
    fuzz_disk_init(&d, "vol0", image, size, false);
    CHECK_EQ(ext4_grow_peek(&d.dev, &info), 0);
    CHECK(info.max_sectors <= (128u << 20) / 512 + 2 && strstr(info.why_not, "resize_inode"),
          "no reserved blocks: %llu sectors, %s", (unsigned long long)info.max_sectors,
          info.why_not);
    memcpy(image, copy, size);
    /* meta_bg. */
    image[1024 + 0x60] |= 0x10;
    CHECK(ext4_grow(&d.dev, size / 512, why, sizeof why) < 0 && strstr(why, "meta_bg"),
          "meta_bg isn't refused: %s", why);
    CHECK(memcmp(image + 2048, copy + 2048, size - 2048) == 0, "a refusal changed the disk");
    memcpy(image, copy, size);
    /* A volume with errors (Kovalen won't write it). */
    image[1024 + 0x3A] |= 0x2;
    CHECK(ext4_grow(&d.dev, size / 512, why, sizeof why) < 0 && strstr(why, "e2fsck"),
          "a volume with errors isn't refused: %s", why);
    fuzz_block_users = 0;
    free(copy);
    free(image);
}

/* Power cuts while growing (in small steps): after each, the volume is
 * clean - the old size or the new - for Linux's replay and for ours. */
static void grow_cuts(int cuts)
{
    const size_t from = 24u << 20, size = 400u << 20;
    uint8_t *base = calloc(1, size);
    struct fuzz_disk d;
    fuzz_disk_init(&d, "vol0", base, from, false);
    if (ext4_format(&d.dev, "Cut") != 0) {
        fail("format");
        free(base);
        return;
    }
    struct filesystem *fs = mount(&d);
    if (fs == NULL)
        return;
    keep_write(fs, 4);
    unmount(fs);
    fuzz_block_users = 0;
    uint64_t old_blocks = blocks_of(base);

    uint8_t *image = malloc(size);
    free(durable);                  /* power_cuts' */
    durable = malloc(size);
    ext4_grow_step_limit = 200;
    /* Count the writes. */
    memcpy(image, base, size);
    fuzz_disk_init(&d, "cut0", image, size, false);
    fuzz_write_hook = cut_write;
    fuzz_sync_hook = cut_sync;
    budget = UINT64_MAX;
    written = 0;
    power_off = false;
    waiting_count = 0;
    char why[200];
    int err = ext4_grow(&d.dev, size / 512, why, sizeof why);
    cut_sync(&d.dev);
    fuzz_write_hook = NULL;
    fuzz_sync_hook = NULL;
    fuzz_block_users = 0;
    if (err != 0) {
        fail("grow (counting): %d %s", err, why);
        return;
    }
    uint64_t new_blocks = blocks_of(image), total = written;
    printf("  power cuts while growing %zu to %zu MiB: %d places in %llu sectors\n",
           from >> 20, size >> 20, cuts, (unsigned long long)total);
    int bad = 0, at_old = 0, at_new = 0, between = 0;
    for (int c = 0; c <= cuts; c++) {
        uint64_t cut = total * (uint64_t)c / (uint64_t)cuts;
        memcpy(image, base, size);
        memcpy(durable, base, size);
        fuzz_disk_init(&d, "cut0", image, size, false);
        waiting_count = 0;
        budget = cut;
        written = 0;
        power_off = false;
        chance = (uint32_t)c * 2654435761u + 3;
        fuzz_write_hook = cut_write;
        fuzz_sync_hook = cut_sync;
        ext4_grow(&d.dev, size / 512, why, sizeof why);
        if (!power_off)
            land(true);
        fuzz_write_hook = NULL;
        fuzz_sync_hook = NULL;
        fuzz_block_users = 0;
        memcpy(image, durable, size);
        int before = failures;
        char crashed[512], path[512];
        save("grow-crashed.img", image, size, crashed);
        if (e2fsck != NULL) {
            int code = run_e2fsck("-fy -E journal_only", crashed, true);
            if (code > 1) {
                fail("grow cut %d: e2fsck can't replay the journal (%d)", c, code);
            } else if (run_e2fsck("-fn", crashed, true) != 0) {
                fail("grow cut %d (sector %llu): not clean after Linux's replay", c,
                     (unsigned long long)cut);
                run_e2fsck("-fn", crashed, false);
            }
        }
        fs = mount(&d);
        if (fs == NULL) {
            bad++;
            continue;
        }
        uint64_t blocks = volume_of(fs)->blocks_count;
        if (blocks == old_blocks)
            at_old++;
        else if (blocks == new_blocks)
            at_new++;
        else
            between++;
        keep_check(fs, 4, "after a power cut while growing");
        own_check(fs, "after a power cut while growing");
        unmount(fs);
        fuzz_block_users = 0;
        save("grow-replayed.img", image, size, path);
        char what[96];
        snprintf(what, sizeof what, "grow cut %d, replayed by Kovalen", c);
        e2fsck_clean(what, path);
        /* And growing again finishes the job. */
        err = ext4_grow(&d.dev, size / 512, why, sizeof why);
        fuzz_block_users = 0;
        CHECK(err == 0 && blocks_of(image) == new_blocks, "grow cut %d: growing again: %d %s",
              c, err, why);
        save("grow-finished.img", image, size, path);
        snprintf(what, sizeof what, "grow cut %d, grown again", c);
        e2fsck_clean(what, path);
        if (failures != before)
            bad++;
    }
    ext4_grow_step_limit = 0;
    printf("  power cuts while growing: %d at the old size, %d part way, %d at the new; %d "
           "bad\n", at_old, between, at_new, bad);
    free(durable);
    durable = NULL;
    free(image);
    free(base);
}

/* Linux's volumes: grown by Kovalen; grown by resize2fs and written by
 * Kovalen; without a resize inode. */
static void grow_linux(void)
{
    if (e2fsck == NULL)
        return;
    char tools[400], img[400], command[8192];
    snprintf(tools, sizeof tools, "%s", e2fsck);
    char *slash = strrchr(tools, '/');
    if (slash != NULL)
        *slash = '\0';
    snprintf(img, sizeof img, "%s/linux-grow.img", out_dir);
    static const struct {
        const char *what, *mkfs;
        size_t from, to;
        bool resize2fs;     /* Linux grows it, Kovalen writes it */
    } cases[] = {
        { "Linux's 1 KiB-block volume grown by Kovalen", "-b 1024", 48, 700, false },
        { "Linux's 4 KiB-block volume grown by Kovalen", "-b 4096", 300, 9000, false },
        { "Linux's 32-bit volume grown by Kovalen", "-b 4096 -O ^64bit", 200, 4200, false },
        { "Linux's volume grown by resize2fs", "-b 1024", 40, 500, true },
        { "Linux's 4 KiB volume grown by resize2fs", "-b 4096", 200, 3000, true },
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        printf("  %s (%zu to %zu MiB)\n", cases[i].what, cases[i].from, cases[i].to);
        snprintf(command, sizeof command,
                 "(rm -f '%s' && truncate -s %zuM '%s' && %s/mke2fs -q -F -t ext4 %s '%s' && "
                 "%s/debugfs -w -R 'mkdir names' '%s' && truncate -s %zuM '%s'%s%s%s%s) "
                 ">/dev/null 2>&1",
                 img, cases[i].from, img, tools, cases[i].mkfs, img, tools, img, cases[i].to,
                 img, cases[i].resize2fs ? " && " : "", cases[i].resize2fs ? tools : "",
                 cases[i].resize2fs ? "/resize2fs " : "", cases[i].resize2fs ? img : "");
        if (system(command) != 0) {
            printf("    (mke2fs or resize2fs didn't make it: skipped)\n");
            continue;
        }
        size_t size = cases[i].to << 20;
        uint8_t *image = load_image(img, size);
        if (image == NULL)
            continue;
        if (cases[i].resize2fs) {
            struct fuzz_disk d;
            fuzz_disk_init(&d, "vol0", image, size, false);
            struct filesystem *fs = mount(&d);
            if (fs != NULL) {
                CHECK(!fs->read_only, "%s: read-only: %s", cases[i].what,
                      ext4_why_read_only(fs));
                CHECK(volume_of(fs)->blocks_count * volume_of(fs)->block_size == size,
                      "%s: not grown by resize2fs", cases[i].what);
                use_room(fs, cases[i].what);
                own_check(fs, cases[i].what);
                unmount(fs);
                fuzz_block_users = 0;
                char path[512];
                save("linux-grown-written.img", image, size, path);
                e2fsck_clean(cases[i].what, path);
            }
        } else {
            grow_and_check(image, size, "linux-grown.img", cases[i].what, -1);
        }
        free(image);
    }
    /* No resize inode: grows only as far as its last descriptor block
     * reaches, and says so. */
    printf("  Linux's volume without a resize inode\n");
    snprintf(command, sizeof command,
             "(rm -f '%s' && truncate -s 20M '%s' && %s/mke2fs -q -F -t ext4 -b 1024 "
             "-O ^resize_inode '%s') >/dev/null 2>&1", img, img, tools, img);
    if (system(command) != 0)
        return;
    size_t size = 400u << 20;
    uint8_t *image = load_image(img, size);
    if (image == NULL)
        return;
    struct fuzz_disk d;
    fuzz_disk_init(&d, "vol0", image, size, false);
    struct ext4_grow_info info;
    char why[200];
    CHECK_EQ(ext4_grow_peek(&d.dev, &info), 0);
    CHECK(info.max_sectors > info.sectors && info.max_sectors < size / 512,
          "no resize inode: %llu..%llu sectors", (unsigned long long)info.sectors,
          (unsigned long long)info.max_sectors);
    CHECK(ext4_grow(&d.dev, size / 512, why, sizeof why) == -ENOSPC && strstr(why, "at most"),
          "past the descriptors' room isn't refused: %s", why);
    fuzz_block_users = 0;
    grow_and_check(image, (size_t)info.max_sectors * 512, "linux-grown.img",
                   "Linux's volume without a resize inode, grown as far as it goes", -1);
    free(image);
}

static void grow_tests(int cuts)
{
    static const size_t small[] = { 300 };
    static const size_t steps[] = { 9, 10, 17, 33, 70, 200 };
    static const size_t big[] = { 9000 };
    grow_kovalen(24, small, 1, 0);
    grow_kovalen(8, steps, 6, 0);
    grow_kovalen(24, small, 1, 200);
    grow_kovalen(600, big, 1, 0);
    grow_refusals();
    grow_linux();
    grow_cuts(cuts / 4 > 10 ? cuts / 4 : 10);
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
    /* Thousands of names through the htree Linux made: in, out, across. */
    char a[300], b[300];
    for (int i = 0; i < 3000; i++) {
        snprintf(a, sizeof a, "big-folder/kovalen %04d with a longer name.txt", i);
        CHECK_EQ(write_file(fs, a, a, 10), 0);
    }
    STEP("3000 names into the htree folder");
    for (int i = 1; i < 600; i += 2) {
        snprintf(a, sizeof a, "big-folder/entry-%04d.txt", i);
        CHECK_EQ(ops->unlink(fs, a), 0);
    }
    for (int i = 0; i < 3000; i += 3) {
        snprintf(a, sizeof a, "big-folder/kovalen %04d with a longer name.txt", i);
        snprintf(b, sizeof b, "docs/moved %04d", i);
        CHECK_EQ(ops->rename(fs, a, b), 0);
    }
    STEP("names out of the htree folder, and across");
    struct file_info info;
    for (int i = 0; i < 3000; i++) {
        snprintf(a, sizeof a, "big-folder/kovalen %04d with a longer name.txt", i);
        CHECK_EQ(ops->stat(fs, a, &info), i % 3 == 0 ? -ENOENT : 0);
    }
    for (int i = 0; i < 600; i++) {
        snprintf(a, sizeof a, "big-folder/entry-%04d.txt", i);
        CHECK_EQ(ops->stat(fs, a, &info), i % 2 == 1 || i == 0 ? -ENOENT : 0);
    }
    CHECK_EQ(count_entries(fs, "big-folder"), 299 + 1 + 2000);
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

/* A volume Linux made whose folder hashes take chars as UNSIGNED (the
 * superblock's flag; what Linux on ARM makes), with an htree of names
 * past ASCII - where signed and unsigned hashes differ. */
static void linux_unsigned_volume(void)
{
    if (e2fsck == NULL)
        return;
    printf("  writing a volume with unsigned name hashes, made by Linux\n");
    char tools[400], tree[400], img[400], command[8192];
    snprintf(tools, sizeof tools, "%s", e2fsck);
    char *slash = strrchr(tools, '/');
    if (slash != NULL)
        *slash = '\0';
    snprintf(tree, sizeof tree, "%s/unsigned-tree", out_dir);
    snprintf(img, sizeof img, "%s/linux-unsigned.img", out_dir);
    snprintf(command, sizeof command, "mkdir -p '%s/u' && find '%s' -mindepth 2 -delete", tree,
             tree);
    if (system(command) != 0) {
        fail("unsigned: can't make %s", tree);
        return;
    }
    for (int i = 0; i < 700; i++) {
        char path[700];
        snprintf(path, sizeof path, "%s/u/\xc3\xa9t\xc3\xa9 %04d \xe6\x97\xa5\xe6\x9c\xac", tree, i);
        FILE *f = fopen(path, "w");
        if (f != NULL)
            fclose(f);
    }
    snprintf(command, sizeof command,
             "(rm -f '%s' && truncate -s 32M '%s' && %s/mke2fs -q -F -t ext4 -b 1024 -d '%s' '%s' "
             "&& %s/debugfs -w -R 'ssv flags 2' '%s' && %s/e2fsck -fyD '%s'; %s/e2fsck -fn '%s') "
             ">/dev/null 2>&1",
             img, img, tools, tree, img, tools, img, tools, img, tools, img);
    if (system(command) != 0) {
        printf("    (mke2fs, debugfs or e2fsck didn't make it: skipped)\n");
        return;
    }
    const size_t size = 32u << 20;
    uint8_t *image = calloc(1, size);
    FILE *in = fopen(img, "rb");
    if (in == NULL || fread(image, 1, size, in) != size) {
        fail("unsigned: can't read %s", img);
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
    struct volume *v = fs->data;
    CHECK(v->hash_unsigned, "the unsigned flag isn't seen");
    CHECK_EQ(index_depth(fs, "u"), 0);
    const struct fs_ops *ops = fs->ops;
    struct file_info info;
    char a[300];
    for (int i = 0; i < 700; i++) {
        snprintf(a, sizeof a, "u/\xc3\xa9t\xc3\xa9 %04d \xe6\x97\xa5\xe6\x9c\xac", i);
        CHECK_EQ(ops->stat(fs, a, &info), 0);
    }
    for (int i = 0; i < 1500; i++) {
        snprintf(a, sizeof a, "u/\xc3\xbc\xc3\xb1\xc3\xae %04d \xf0\x9f\x8c\x8d", i);
        CHECK_EQ(write_file(fs, a, a, 4), 0);
    }
    for (int i = 0; i < 700; i += 2) {
        snprintf(a, sizeof a, "u/\xc3\xa9t\xc3\xa9 %04d \xe6\x97\xa5\xe6\x9c\xac", i);
        CHECK_EQ(ops->unlink(fs, a), 0);
    }
    CHECK_EQ(count_entries(fs, "u"), 350 + 1500);
    own_check(fs, "unsigned hashes");
    unmount(fs);
    char path[512];
    save("linux-unsigned-written.img", image, size, path);
    e2fsck_clean("a volume with unsigned hashes", path);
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
        linux_unsigned_volume();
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
    /* EXT4_ONLY=mkfs,ops,big,cuts,grow runs only those parts (for working on one). */
    const char *only = getenv("EXT4_ONLY");
    if (only == NULL || strstr(only, "mkfs"))
        format_sizes();
    if (only == NULL || strstr(only, "ops")) {
        operations(32u << 20, "operations-1k.img", true);
        operations(600u << 20, "operations-4k.img", false);
    }
    if (only == NULL || strstr(only, "big")) {
        big_folders(32u << 20, "big-1k.img");
        big_folders(600u << 20, "big-4k.img");
        collisions(32u << 20, "collisions-1k.img");
        index_limits(false);
        index_limits(true);
    }
    if (only == NULL || strstr(only, "cuts"))
        power_cuts(cuts);
    if (only == NULL || strstr(only, "grow"))
        grow_tests(cuts);
    if (failures > 0) {
        printf("ext4 host check: %d failure(s)\n", failures);
        return 1;
    }
    printf("ext4 host check: all good%s\n", e2fsck ? " (e2fsck agrees)" : "");
    return 0;
}
