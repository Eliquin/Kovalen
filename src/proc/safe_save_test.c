/*
 * safe_save_test.c - the power goes while a program saves a file
 * (PLAN.md "Safe saving", step 2: the data on the disk before the name
 * changes).
 *
 * A saver writes the new version under a temporary name and renames it
 * over the old one. The block cache writes back later, in disk order, so
 * unless the saver syncs before the rename, the renamed directory entry
 * can reach the disk before the file's data: a power cut then leaves a
 * complete-looking name over an empty or short file. These tests run the
 * real programs - kondensar (create --replace, add), Paint's save and
 * Photos' "save the turned picture" (their `--selftest save PATH N`: the
 * app's own save code, no window) - on a FAT32 and an exFAT RAM disk with
 * the old file already there, with the disk's writes cut after a budget of
 * sectors (test/ktest_disk.h: silently, as a power cut), at many places
 * across everything the save and the unmount after it write. After each
 * cut the volume is mounted again from what reached the disk, and the
 * file's name must hold the whole old file or the whole new one, byte for
 * byte (an archive is also tested by `kondensar test`): never a short or
 * empty file, never missing. Then the disk is put back as it was before
 * the save (powercut_rewind) for the next cut. Kondensar's extraction
 * over old files is cut the same way, every file it writes checked
 * (safe_save_kondensar_extract_survives_power_cuts).
 *
 * The programs and their data are the test ISO's own (no boot module of
 * its own: K216): the sources of the archives are made here, in /tmp.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/cred.h"
#include "fs/vfs.h"
#include "fs/fat.h"
#include "fs/ext4.h"
#include "fs/storage.h"
#include "block/block.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "test/ktest.h"
#include "test/ktest_disk.h"

#define MOUNT         "/tmp/ktsafe"
#define SOURCES       "/tmp/ktsafe-src"
#define FAT_SECTORS   (40u * 2048)          /* FAT32 needs 65525 clusters */
#define EXFAT_SECTORS (16u * 2048)
#define CUTS          32                    /* per saver and file system */
#define FILE_MAX      (4u << 20)

enum volume_kind { VOLUME_FAT32, VOLUME_EXFAT, VOLUME_EXT4 };

static struct block_device *disk;
static char target[FILE_PATH_MAX];          /* the file saved, on the volume */
static char *output;                        /* what the last program said */

/* ---------------------------------------------------------- the volume -- */

/* A RAM disk with a fresh volume, registered (not mounted), its writes
 * through the power-cut wrapper. */
static int make_volume(enum volume_kind kind)
{
    disk = ramdisk_create("ktsafe", kind == VOLUME_FAT32 ? FAT_SECTORS : EXFAT_SECTORS);
    if (disk == NULL)
        return -ENOMEM;
    /* "Ejected": a USB stick plugged in meanwhile makes the kernel mount
     * every volume it finds; this one only by hand, here. */
    disk->ejected = true;
    int err = 0;
    if (kind == VOLUME_EXFAT) {
        struct ktest_exfat_layout layout;
        err = ktest_make_exfat(disk, 12, "KTSAFE", &layout);
    }
    if (err == 0)
        err = block_register(disk);
    if (err == 0 && kind == VOLUME_FAT32)
        err = fat_format(disk, "KTSAFE");
    if (err == 0 && kind == VOLUME_EXT4)
        err = ext4_format(disk, "KTSAFE");
    if (err == 0)
        err = powercut_attach(disk);
    return err;
}

static void drop_volume(void)
{
    if (disk == NULL)
        return;
    storage_unmount(MOUNT);
    vfs_rmdir(MOUNT);
    block_unregister(disk);
    powercut_detach(disk);
    ramdisk_destroy(disk);
    disk = NULL;
}

static int mount_it(void)
{
    return storage_mount(disk, MOUNT, NULL);
}

/* What the cache holds of the disk forgotten (only what reached the disk
 * counts after a cut): out of the device list and back. */
static int forget_cache(void)
{
    int err = block_unregister(disk);
    return err < 0 ? err : block_register(disk);
}

/* The disk back as it was at powercut_mark, nothing of it cached. */
static int rewind_disk(void)
{
    int err = block_unregister(disk);
    if (err == 0)
        err = powercut_rewind();
    int again = block_register(disk);
    return err < 0 ? err : again;
}

/* ---------------------------------------------------------- the programs -- */

/* Run a program as root, its output kept in `output` (shown when a check
 * fails) and its input an empty file (a program the test starts is not
 * the console's foreground one). The exit code, or a negative error. */
static int run(const char *const *argv, size_t argc)
{
    kfree(output);
    output = NULL;
    struct vfs_file *log, *in;
    int err = vfs_open("/tmp/ktsafe.out", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log);
    if (err < 0)
        return err;
    err = vfs_open("/tmp/ktsafe.in", FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &in);
    if (err < 0) {
        vfs_close(log);
        return err;
    }
    struct spawn_std std = {
        .object = { &in->object, &log->object, &log->object },
        .rights = { RIGHT_READ, RIGHT_WRITE, RIGHT_WRITE },
    };
    struct cred root = CRED_ROOT;
    struct process *p;
    err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &root, &std, &p);
    vfs_close(log);
    vfs_close(in);
    if (err < 0)
        return err;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(120000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, timer_deadline_ms(10000));
        code = -ETIMEDOUT;
    }
    process_release(p);
    void *data;
    size_t size;
    if (vfs_read_whole("/tmp/ktsafe.out", 1 << 16, &data, &size) == 0) {
        output = kmalloc(size + 1);
        if (output != NULL) {
            memcpy(output, data, size);
            output[size] = '\0';
        }
        kfree(data);
    }
    return code;
}

#define RUN(...) ({                                                          \
    const char *run_argv_[] = { __VA_ARGS__ };                               \
    run(run_argv_, sizeof run_argv_ / sizeof run_argv_[0]);                  \
})

#define KCHECK_RUN(code, want) do {                                          \
    int got_ = (code);                                                       \
    if (got_ != (want))                                                      \
        kprintf("\n    the program said:\n%s\n", output ? output : "(nothing)"); \
    KCHECK_EQ(got_, want);                                                   \
} while (0)

/* The savers: each makes the old file, and saves the new one over it. */
struct saver {
    const char *name;                       /* of the file, on the volume */
    int (*make_old)(void);
    int (*save)(void);
    bool archive;                           /* `kondensar test` it too */
};

static int kz_old(void)
{
    return RUN("kondensar", "create", "-q", "-0", target, SOURCES "/a/.");
}
static int kz_create_new(void)
{
    return RUN("kondensar", "create", "-q", "-0", "--replace", target, SOURCES "/b/.");
}
static int kz_add_new(void)
{
    return RUN("kondensar", "add", "-q", "-0", target, SOURCES "/b");
}
static int paint_old(void)  { return RUN("paint", "--selftest", "save", target, "1"); }
static int paint_new(void)  { return RUN("paint", "--selftest", "save", target, "2"); }
static int photos_old(void) { return RUN("imgview", "--selftest", "save", target, "1"); }
static int photos_new(void) { return RUN("imgview", "--selftest", "save", target, "2"); }

static const struct saver kz_create_saver = { "Archive.zip", kz_old, kz_create_new, true };
static const struct saver kz_add_saver = { "Archive.zip", kz_old, kz_add_new, true };
static const struct saver paint_saver = { "Picture.bmp", paint_old, paint_new, false };
static const struct saver photos_saver = { "Photo.bmp", photos_old, photos_new, false };

/* --------------------------------------------------------- the sources -- */

static int put_file(const char *path, size_t size, uint32_t seed)
{
    uint8_t *data = kmalloc(size);
    if (data == NULL)
        return -ENOMEM;
    uint32_t x = seed * 2654435761u + 1;
    for (size_t i = 0; i < size; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        data[i] = (uint8_t)x;
    }
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err == 0) {
        long n = vfs_write(f, data, size);
        err = n < 0 ? (int)n : (size_t)n != size ? -EIO : 0;
        vfs_close(f);
    }
    kfree(data);
    return err;
}

/* What the archives hold: a/ (the old archive) and b/ (the new one, or
 * what is added), random bytes - stored, so the archives are as big. */
static int make_sources(void)
{
    vfs_mkdir(SOURCES);
    vfs_mkdir(SOURCES "/a");
    vfs_mkdir(SOURCES "/b");
    int err = 0;
    for (uint32_t i = 0; i < 5 && err == 0; i++) {
        char path[64];
        ksnprintf(path, sizeof path, SOURCES "/a/old-%u.bin", i);
        err = put_file(path, 9000 + 7000 * i, i + 1);
        ksnprintf(path, sizeof path, SOURCES "/b/new-%u.bin", i);
        if (err == 0)
            err = put_file(path, 15000 + 9000 * i, i + 100);
    }
    return err;
}

static void drop_sources(void)
{
    for (uint32_t i = 0; i < 5; i++) {
        char path[64];
        ksnprintf(path, sizeof path, SOURCES "/a/old-%u.bin", i);
        vfs_unlink(path);
        ksnprintf(path, sizeof path, SOURCES "/b/new-%u.bin", i);
        vfs_unlink(path);
    }
    vfs_rmdir(SOURCES "/a");
    vfs_rmdir(SOURCES "/b");
    vfs_rmdir(SOURCES);
}

/* --------------------------------------------------------- the power cuts -- */

static const char *volume_name(enum volume_kind kind)
{
    return kind == VOLUME_FAT32 ? "FAT32" : kind == VOLUME_EXFAT ? "exFAT" : "ext4";
}

/* The names in the volume's root, for a message. */
static void show_root(void)
{
    struct vfs_file *dir;
    if (vfs_open(MOUNT, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return;
    struct file_entry e;
    kprintf("\n    on the volume:");
    while (vfs_readdir(dir, &e) > 0)
        kprintf(" \"%s\" (%lu)", e.name, (unsigned long)e.size);
    kprintf("\n");
    vfs_close(dir);
}

static void power_cuts(struct ktest_context *ktest_ctx, enum volume_kind kind,
                       const struct saver *s)
{
    void *old = NULL, *new = NULL, *now = NULL;
    size_t old_size = 0, new_size = 0, now_size = 0;
    ksnprintf(target, sizeof target, MOUNT "/%s", s->name);

    /* The old file, on the disk: where every cut starts from. */
    KCHECK_EQ(make_volume(kind), 0);
    KCHECK_EQ(mount_it(), 0);
    KCHECK_RUN(s->make_old(), 0);
    KCHECK_EQ(vfs_read_whole(target, FILE_MAX, &old, &old_size), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    powercut_mark();

    /* The save, uncut: what it writes, and the new file. */
    powercut_arm(UINT64_MAX);
    KCHECK_EQ(mount_it(), 0);
    KCHECK_RUN(s->save(), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    uint64_t total = powercut_written();
    KCHECK_EQ(mount_it(), 0);
    KCHECK_EQ(vfs_read_whole(target, FILE_MAX, &new, &new_size), 0);
    if (s->archive) {
        KCHECK_RUN(RUN("kondensar", "test", "-q", target), 0);
        KCHECK(old_size > 50000 && new_size > old_size);
    }
    KCHECK(old_size != new_size || memcmp(old, new, old_size) != 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(rewind_disk(), 0);

    /* The same save, the power going after 1/33, 2/33, ... of it. */
    unsigned olds = 0, news = 0;
    for (unsigned c = 1; c <= CUTS && !ktest_ctx->failed; c++) {
        uint64_t budget = total * c / (CUTS + 1);
        powercut_arm(budget);
        if (mount_it() == 0) {
            s->save();                      /* it can't tell: every write "worked" */
            storage_unmount(MOUNT);         /* the rest lost with the power */
        }
        powercut_arm(UINT64_MAX);
        KCHECK_EQ(forget_cache(), 0);
        /* What reached the disk: the old file or the new one, whole. */
        KCHECK_EQ(mount_it(), 0);
        kfree(now);
        now = NULL;
        int err = vfs_read_whole(target, FILE_MAX, &now, &now_size);
        bool is_old = err == 0 && now_size == old_size && memcmp(now, old, old_size) == 0;
        bool is_new = err == 0 && now_size == new_size && memcmp(now, new, new_size) == 0;
        if (!is_old && !is_new) {
            kprintf("\n    %s, %s: the power cut after %lu of %lu sectors left %s",
                    volume_name(kind), s->name, (unsigned long)budget, (unsigned long)total,
                    err == -ENOENT ? "no file of that name"
                    : err < 0 ? "a file that can't be read" : "neither the old file nor the new");
            if (err == 0)
                kprintf(" (%lu bytes; old %lu, new %lu)", (unsigned long)now_size,
                        (unsigned long)old_size, (unsigned long)new_size);
            show_root();
        }
        KCHECK(is_old || is_new);
        if (s->archive && (is_old || is_new))
            KCHECK_RUN(RUN("kondensar", "test", "-q", target), 0);
        olds += is_old;
        news += is_new;
        storage_unmount(MOUNT);
        KCHECK_EQ(rewind_disk(), 0);
    }
    if (!ktest_ctx->failed)
        kprintf("\n    %s, %s: %u cuts across %lu sectors: %u left the old file, %u the new",
                volume_name(kind), s->name, CUTS, (unsigned long)total, olds, news);
    /* The cuts span the save: some before the new name, some after. */
    KCHECK(olds > 0 && news > 0);
    kfree(old);
    kfree(new);
    kfree(now);
}

static void both_volumes(struct ktest_context *ktest_ctx, const struct saver *s)
{
    for (int kind = VOLUME_FAT32; kind <= VOLUME_EXFAT && !ktest_ctx->failed; kind++) {
        power_cuts(ktest_ctx, (enum volume_kind)kind, s);
        drop_volume();
    }
    drop_volume();
    kfree(output);
    output = NULL;
}

/* ------------------------------------------------------------- the tests -- */

KTEST(safe_save_kondensar_create_survives_power_cuts)
{
    KCHECK_EQ(make_sources(), 0);
    if (!ktest_ctx->failed)
        both_volumes(ktest_ctx, &kz_create_saver);
    drop_sources();
}

KTEST(safe_save_kondensar_add_survives_power_cuts)
{
    KCHECK_EQ(make_sources(), 0);
    if (!ktest_ctx->failed)
        both_volumes(ktest_ctx, &kz_add_saver);
    drop_sources();
}

KTEST(safe_save_paint_survives_power_cuts)
{
    both_volumes(ktest_ctx, &paint_saver);
}

KTEST(safe_save_photos_survives_power_cuts)
{
    both_volumes(ktest_ctx, &photos_saver);
}

/* ------------------------------------------------ extracting over files -- */

/*
 * Kondensar extracting an archive over files of the same names (PLAN.md
 * K250): every file is written under a temporary name, synced by itself
 * (SYS_FILE_SYNC) and only then renamed over the old one - on FAT32,
 * exFAT and ext4 (its journal: the sync is a commit). The power goes
 * at 32 places across the extraction and the unmount after it; after
 * each cut, every name must hold its whole old file or its whole new one
 * (a file the archive adds: whole or not there at all) - never short,
 * empty or unreadable. Before K250 the files were synced once, at the end.
 */
#define EXTRACT_FILES 6                     /* f-0 .. f-4 old and new; f-5 new */
#define OLD_ZIP       "/tmp/ktsafe-old.zip"
#define NEW_ZIP       "/tmp/ktsafe-new.zip"

static size_t old_size_of(unsigned i) { return 7000 + 6000 * i; }
static size_t new_size_of(unsigned i) { return 12000 + 9000 * i; }

static int make_extract_sources(void)
{
    vfs_mkdir(SOURCES);
    vfs_mkdir(SOURCES "/x");
    vfs_mkdir(SOURCES "/y");
    int err = 0;
    for (unsigned i = 0; i < EXTRACT_FILES && err == 0; i++) {
        char path[64];
        if (i < EXTRACT_FILES - 1) {
            ksnprintf(path, sizeof path, SOURCES "/x/f-%u.bin", i);
            err = put_file(path, old_size_of(i), i + 300);
        }
        ksnprintf(path, sizeof path, SOURCES "/y/f-%u.bin", i);
        if (err == 0)
            err = put_file(path, new_size_of(i), i + 400);
    }
    if (err == 0)
        err = RUN("kondensar", "create", "-q", "-0", "--replace", OLD_ZIP, SOURCES "/x/.");
    if (err == 0)
        err = RUN("kondensar", "create", "-q", "-0", "--replace", NEW_ZIP, SOURCES "/y/.");
    return err;
}

static void drop_extract_sources(void)
{
    for (unsigned i = 0; i < EXTRACT_FILES; i++) {
        char path[64];
        ksnprintf(path, sizeof path, SOURCES "/x/f-%u.bin", i);
        vfs_unlink(path);
        ksnprintf(path, sizeof path, SOURCES "/y/f-%u.bin", i);
        vfs_unlink(path);
    }
    vfs_rmdir(SOURCES "/x");
    vfs_rmdir(SOURCES "/y");
    vfs_rmdir(SOURCES);
    vfs_unlink(OLD_ZIP);
    vfs_unlink(NEW_ZIP);
}

/* What f-i holds on the volume: 0 the old file, 1 the new one, 2 not
 * there (only right for the file the archive adds), -1 anything else. */
static int extracted_state(unsigned i, const char *where)
{
    char path[FILE_PATH_MAX], source[64];
    ksnprintf(path, sizeof path, MOUNT "/f-%u.bin", i);
    void *now = NULL, *want = NULL;
    size_t now_size = 0, want_size = 0;
    int err = vfs_read_whole(path, FILE_MAX, &now, &now_size);
    if (err == -ENOENT)
        return i == EXTRACT_FILES - 1 ? 2 : -1;
    int state = -1;
    for (int which = 0; which < 2 && err == 0 && state < 0; which++) {
        if (which == 0 && i == EXTRACT_FILES - 1)
            continue;
        ksnprintf(source, sizeof source, SOURCES "/%s/f-%u.bin", which == 0 ? "x" : "y", i);
        if (vfs_read_whole(source, FILE_MAX, &want, &want_size) == 0 && want_size == now_size &&
            memcmp(want, now, now_size) == 0)
            state = which;
        kfree(want);
        want = NULL;
    }
    if (state < 0)
        kprintf("\n    %s: f-%u.bin is %s (%lu bytes; old %lu, new %lu)", where, i,
                err < 0 ? "unreadable" : "neither the old file nor the new",
                (unsigned long)now_size, (unsigned long)old_size_of(i),
                (unsigned long)new_size_of(i));
    kfree(now);
    return state;
}

static void extract_power_cuts(struct ktest_context *ktest_ctx, enum volume_kind kind)
{
    /* The old files, on the disk: where every cut starts from. */
    KCHECK_EQ(make_volume(kind), 0);
    KCHECK_EQ(mount_it(), 0);
    KCHECK_RUN(RUN("kondensar", "extract", "-q", OLD_ZIP, "-C", MOUNT, "--overwrite"), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    powercut_mark();

    /* The extraction, uncut: what it writes, and every file new. */
    powercut_arm(UINT64_MAX);
    KCHECK_EQ(mount_it(), 0);
    KCHECK_RUN(RUN("kondensar", "extract", "-q", NEW_ZIP, "-C", MOUNT, "--overwrite"), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    uint64_t total = powercut_written();
    KCHECK_EQ(mount_it(), 0);
    for (unsigned i = 0; i < EXTRACT_FILES; i++)
        KCHECK_EQ(extracted_state(i, "uncut"), 1);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(rewind_disk(), 0);

    /* The same extraction, the power going after 1/33, 2/33, ... of it. */
    unsigned olds = 0, news = 0;
    for (unsigned c = 1; c <= CUTS && !ktest_ctx->failed; c++) {
        uint64_t budget = total * c / (CUTS + 1);
        powercut_arm(budget);
        if (mount_it() == 0) {
            RUN("kondensar", "extract", "-q", NEW_ZIP, "-C", MOUNT, "--overwrite");
            storage_unmount(MOUNT);
        }
        powercut_arm(UINT64_MAX);
        KCHECK_EQ(forget_cache(), 0);
        KCHECK_EQ(mount_it(), 0);
        char where[96];
        ksnprintf(where, sizeof where, "%s, the power cut after %lu of %lu sectors",
                  volume_name(kind), (unsigned long)budget, (unsigned long)total);
        bool whole = true;
        for (unsigned i = 0; i < EXTRACT_FILES; i++) {
            int state = extracted_state(i, where);
            whole = whole && state >= 0;
            olds += state == 0;
            news += state == 1;
        }
        if (!whole)
            show_root();
        KCHECK(whole);
        storage_unmount(MOUNT);
        KCHECK_EQ(rewind_disk(), 0);
    }
    if (!ktest_ctx->failed)
        kprintf("\n    %s, extracting %u files over old ones: %u cuts across %lu sectors: "
                "%u old files and %u new ones found whole, none short",
                volume_name(kind), EXTRACT_FILES, CUTS, (unsigned long)total, olds, news);
    /* The cuts span the extraction: some before the files, some after. */
    KCHECK(olds > 0 && news > 0);
}

KTEST(safe_save_kondensar_extract_survives_power_cuts)
{
    KCHECK_EQ(make_extract_sources(), 0);
    for (int kind = VOLUME_FAT32; kind <= VOLUME_EXT4 && !ktest_ctx->failed; kind++) {
        extract_power_cuts(ktest_ctx, (enum volume_kind)kind);
        drop_volume();
    }
    drop_volume();
    drop_extract_sources();
    kfree(output);
    output = NULL;
}

/* What the syncs cost: an archive of 1000 files (4 MiB, stored) made on
 * the host-made FAT32 disk (an AHCI disk in QEMU) and extracted there
 * again, timed - one or two syncs for the archive, one per file (its own
 * fsync, K250) and one at the end for the extraction. Nothing is asserted
 * about the times (they are the machine's); the archive must test good
 * and all the files arrive. Without that disk there is nothing to time. */
#define COST_FILES 1000
#define COST_DIR   "/disk/ktsafe-cost"

KTEST(safe_save_kondensar_sync_cost)
{
    struct fs_info info;
    if (vfs_mounted_at("/disk") == NULL || vfs_statfs("/disk", &info) < 0 ||
        strcmp(info.label, "HOSTFAT") != 0)
        return;
    vfs_mkdir(SOURCES);
    vfs_mkdir(SOURCES "/many");
    int err = 0;
    for (uint32_t i = 0; i < COST_FILES && err == 0; i++) {
        char path[64];
        ksnprintf(path, sizeof path, SOURCES "/many/file-%04u.bin", i);
        err = put_file(path, 4096, i + 7);
    }
    KCHECK_EQ(err, 0);
    vfs_mkdir(COST_DIR);
    vfs_mkdir(COST_DIR "/out");
    uint64_t start = timer_uptime_ms();
    KCHECK_RUN(RUN("kondensar", "create", "-q", "-0", "--replace", COST_DIR "/many.zip",
                   SOURCES "/many/."), 0);
    uint64_t created = timer_uptime_ms();
    KCHECK_RUN(RUN("kondensar", "extract", "-q", COST_DIR "/many.zip", "-C", COST_DIR "/out",
                   "--overwrite"), 0);
    uint64_t extracted = timer_uptime_ms();
    kprintf("\n    %u files, 4 MiB, on the host's FAT32 disk: create %lu ms, extract %lu ms",
            COST_FILES, (unsigned long)(created - start), (unsigned long)(extracted - created));
    for (uint32_t i = 0; i < COST_FILES; i++) {
        char path[96];
        ksnprintf(path, sizeof path, COST_DIR "/out/file-%04u.bin", i);
        struct file_info fi;
        KCHECK(vfs_stat(path, &fi) == 0 && fi.size == 4096);
        vfs_unlink(path);
        ksnprintf(path, sizeof path, SOURCES "/many/file-%04u.bin", i);
        vfs_unlink(path);
    }
    vfs_unlink(COST_DIR "/many.zip");
    vfs_rmdir(COST_DIR "/out");
    vfs_rmdir(COST_DIR);
    vfs_rmdir(SOURCES "/many");
    vfs_rmdir(SOURCES);
    kfree(output);
    output = NULL;
}
