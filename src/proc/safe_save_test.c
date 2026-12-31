/*
 * safe_save_test.c - the power goes while a program saves a file
 * (PLAN.md "Safe saving", steps 1 and 2; docs/SAFE_SAVING.md).
 *
 * A saver writes the new version under a temporary name, syncs it and
 * replaces the old file with it (file_replace: one write on the disk
 * changes the name from the old data to the new). These tests run every
 * saver's real save code over an old file on a FAT32, an exFAT and an
 * ext4 RAM disk: the programs - kondensar (create --replace, add), and
 * the `--selftest save PATH N` modes of Paint, Photos, Notepad, Music,
 * Search, the calendar and securityk, `settingstest save` (the app's own
 * save code, no window) - and the kernel's own savers (the firewall's
 * rules, the time zone). The disk's writes are cut after a budget of
 * sectors (test/ktest_disk.h: silently, as a power cut), at 32 places
 * across everything the save and the unmount after it write, then at
 * places closing in on the write where the name changes. After each cut
 * the volume is mounted again from what reached the disk, and the file's
 * name must hold the whole old file or the whole new one, byte for byte
 * (an archive is also tested by `kondensar test`): never a short or
 * empty file, never missing. Then the disk is put back as it was before
 * the save (powercut_rewind) for the next cut. Kondensar's extraction
 * over old files is cut the same way, every file it writes checked
 * (safe_save_kondensar_extract_survives_power_cuts); exFAT's replace of a
 * set split across two sectors (made elsewhere) has its own test, and
 * safe_save_replace_rules checks the call's rules.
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
#include "fs/exfat.h"
#include "net/firewall.h"
#include "sched/clock.h"
#include "abi/clock.h"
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
    if (block_unregister(disk) < 0 || powercut_detach(disk) < 0)
        return;                         /* still in use: kept (a leak), never freed */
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

/* The program's output and input files go once it ended (its output is
 * in `output`): /tmp is RAM for every later test, and the runner fails a
 * test that leaves files there (src/test/ktest.c; K654). */
static void forget_std_files(void)
{
    vfs_unlink("/tmp/ktsafe.out");
    vfs_unlink("/tmp/ktsafe.in");
}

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
    if (err < 0) {
        forget_std_files();
        return err;
    }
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
    forget_std_files();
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

    /* The same save, the power going after 1/33, 2/33, ... of it; then
     * cuts halving the gap between the latest cut that left the old file
     * and the earliest that left the new one, down to the one sector
     * whose write changes the name - the cuts right before and after the
     * moment that matters most, which the even ones can miss (only a few
     * writes come after it). */
    unsigned olds = 0, news = 0, cuts = 0;
    uint64_t last_old = 0, first_new = total;
    for (unsigned c = 1; !ktest_ctx->failed; c++) {
        uint64_t budget;
        if (c <= CUTS)
            budget = total * c / (CUTS + 1);
        else if (first_new > last_old + 1)
            budget = last_old + (first_new - last_old) / 2;
        else
            break;
        cuts++;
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
        if (is_old && budget > last_old)
            last_old = budget;
        if (is_new && budget < first_new)
            first_new = budget;
        storage_unmount(MOUNT);
        KCHECK_EQ(rewind_disk(), 0);
    }
    if (!ktest_ctx->failed)
        kprintf("\n    %s, %s: %u cuts across %lu sectors: %u left the old file, %u the new "
                "(the new from sector %lu on)", volume_name(kind), s->name, cuts,
                (unsigned long)total, olds, news, (unsigned long)first_new);
    /* The cuts span the save: some before the new name, some after. */
    KCHECK(olds > 0 && news > 0);
    kfree(old);
    kfree(new);
    kfree(now);
}

/* The cuts on each kind of volume from FAT32 up to `last`. */
static void volumes_up_to(struct ktest_context *ktest_ctx, const struct saver *s,
                          enum volume_kind last)
{
    for (int kind = VOLUME_FAT32; kind <= (int)last && !ktest_ctx->failed; kind++) {
        power_cuts(ktest_ctx, (enum volume_kind)kind, s);
        drop_volume();
    }
    drop_volume();
    kfree(output);
    output = NULL;
}

static void both_volumes(struct ktest_context *ktest_ctx, const struct saver *s)
{
    volumes_up_to(ktest_ctx, s, VOLUME_EXFAT);
}

/* FAT32, exFAT and ext4. */
static void all_volumes(struct ktest_context *ktest_ctx, const struct saver *s)
{
    volumes_up_to(ktest_ctx, s, VOLUME_EXT4);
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
    all_volumes(ktest_ctx, &paint_saver);
}

KTEST(safe_save_photos_survives_power_cuts)
{
    all_volumes(ktest_ctx, &photos_saver);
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

/* ------------------------------------------------- every saver (K251) -- */

/*
 * The other savers, each through its own save code (K251): Notepad, the
 * Music library cache, the Search index, the settings library, the
 * calendar library and securityk's store files run as programs in their
 * `--selftest save` mode (settingstest's `save` for the settings library);
 * the firewall's rules and the time zone are the kernel's own, saved
 * here by the functions the kernel saves them with. All of them save
 * through file_replace (SYS_FILE_REPLACE) or vfs_save_atomic, so the same
 * cuts as above, on FAT32, exFAT and ext4: the name always holds the
 * whole old file or the whole new one.
 */
static int notepad_old(void)  { return RUN("notepad", "--selftest", "save", target, "1"); }
static int notepad_new(void)  { return RUN("notepad", "--selftest", "save", target, "2"); }
static int music_old(void)    { return RUN("music", "--selftest", "save", target, "1"); }
static int music_new(void)    { return RUN("music", "--selftest", "save", target, "2"); }
static int search_old(void)   { return RUN("search", "--selftest", "save", MOUNT "/srch", "1"); }
static int search_new(void)   { return RUN("search", "--selftest", "save", MOUNT "/srch", "2"); }
static int settings_old(void) { return RUN("settingstest", "save", MOUNT, "1"); }
static int settings_new(void) { return RUN("settingstest", "save", MOUNT, "2"); }
static int calendar_old(void) { return RUN("calendar", "--selftest", "save", target, "1"); }
static int calendar_new(void) { return RUN("calendar", "--selftest", "save", target, "2"); }
static int securityk_old(void) { return RUN("securityk", "--selftest", "save", target, "1"); }
static int securityk_new(void) { return RUN("securityk", "--selftest", "save", target, "2"); }

/* The firewall's rules: n * 20 of them (allow in and out, block), as
 * firewall.conf (G7b's version 2). */
static int firewall_save(unsigned n)
{
    struct firewall_conf *conf = kzalloc(sizeof *conf);
    if (conf == NULL)
        return -ENOMEM;
    conf->count = n * 20;
    for (size_t i = 0; i < conf->count; i++) {
        struct net_fw_rule2 *r = &conf->rules[i];
        r->action = i % 5 == 4 ? NET_FW_BLOCK : NET_FW_ALLOW;
        r->direction = r->action == NET_FW_BLOCK ? NET_FW_BOTH : i % 3 == 2 ? NET_FW_OUT
                                                                            : NET_FW_IN;
        r->protocol = i % 2 ? NET_FW_PROTO_UDP : NET_FW_PROTO_TCP;
        r->port_first = (uint16_t)(1000 + 10 * i + n);
        r->port_last = (uint16_t)(r->port_first + i % 3);
        r->profiles = NET_FW_PROFILE_ALL;
        if (i % 4 == 0) {
            r->prefix = 24;
            r->peer = 0x0A000000u | (uint32_t)(i << 8);
        }
        if (r->direction == NET_FW_OUT) {
            r->subject_kind = NET_FW_SUBJECT_APP;
            strlcpy(r->subject, "mail", sizeof r->subject);
        }
    }
    conf->enabled = n % 2 == 1;
    conf->ping = n > 1;
    int err = firewall_store_write(target, conf);
    kfree(conf);
    return err;
}
static int firewall_old(void) { return firewall_save(1); }
static int firewall_new(void) { return firewall_save(2); }

/* The time zone's clock.conf. */
static int zone_save_test(int32_t minutes, const char *name)
{
    struct clock_zone z = { .offset_minutes = minutes, .flags = CLOCK_ZONE_CHOSEN };
    strlcpy(z.name, name, sizeof z.name);
    return clock_zone_write(target, &z);
}
static int zone_old(void) { return zone_save_test(60, "Berlin, Paris, Rome"); }
static int zone_new(void) { return zone_save_test(-300, "New York, Toronto"); }

static const struct saver notepad_saver = { "Notes.txt", notepad_old, notepad_new, false };
static const struct saver music_saver = { "library.cache", music_old, music_new, false };
static const struct saver search_saver = { "srch/index", search_old, search_new, false };
static const struct saver settings_saver = { "safe.conf", settings_old, settings_new, false };
static const struct saver calendar_saver = { "events.txt", calendar_old, calendar_new, false };
static const struct saver securityk_saver = { "store.dat", securityk_old, securityk_new, false };
static const struct saver firewall_saver = { "firewall.conf", firewall_old, firewall_new, false };
static const struct saver zone_saver = { "clock.conf", zone_old, zone_new, false };

KTEST(safe_save_notepad_survives_power_cuts)   { all_volumes(ktest_ctx, &notepad_saver); }
KTEST(safe_save_music_survives_power_cuts)     { all_volumes(ktest_ctx, &music_saver); }
KTEST(safe_save_search_survives_power_cuts)    { all_volumes(ktest_ctx, &search_saver); }
KTEST(safe_save_settings_survives_power_cuts)  { all_volumes(ktest_ctx, &settings_saver); }
KTEST(safe_save_calendar_survives_power_cuts)  { all_volumes(ktest_ctx, &calendar_saver); }
KTEST(safe_save_securityk_survives_power_cuts) { all_volumes(ktest_ctx, &securityk_saver); }
KTEST(safe_save_firewall_survives_power_cuts)  { all_volumes(ktest_ctx, &firewall_saver); }
KTEST(safe_save_time_zone_survives_power_cuts) { all_volumes(ktest_ctx, &zone_saver); }

/* ------------------------------------------- an exFAT set across sectors -- */

/*
 * exFAT's replace rewrites the old set's file and stream entries in one
 * sector write. A set another system made may have them in two sectors
 * (Kovalen never places one so); then the replace first moves the set,
 * unchanged, where its head fits one sector (K320). Here such a set is made on purpose (in a new
 * folder: sets of 3 entries at 0, 3, ... 15 - the last entry of the
 * first sector), and replaced with the power cut at many places.
 */
#define SPLIT_DIR    MOUNT "/d"
#define SPLIT_SETS   6

static int split_put(const char *path, unsigned n)
{
    size_t size = 9000 + 5000 * n;
    uint8_t *data = kmalloc(size);
    if (data == NULL)
        return -ENOMEM;
    for (size_t i = 0; i < size; i++)
        data[i] = (uint8_t)(i * 31 + n * 7);
    int err = vfs_save_atomic(path, data, size, 0);
    kfree(data);
    return err;
}

static int split_old(void)
{
    exfat_test_place_anywhere = true;
    vfs_mkdir(SPLIT_DIR);
    int err = 0;
    for (unsigned i = 0; i < SPLIT_SETS && err == 0; i++) {
        char path[64];
        ksnprintf(path, sizeof path, SPLIT_DIR "/f%u", i);
        struct vfs_file *f;
        err = vfs_open(path, FILE_WRITE | FILE_CREATE, &f);
        if (err == 0)
            vfs_close(f);
    }
    exfat_test_place_anywhere = false;
    /* The last one written over in place (its set stays where it is). */
    if (err == 0) {
        struct vfs_file *f;
        err = vfs_open(target, FILE_WRITE | FILE_TRUNCATE, &f);
        if (err == 0) {
            uint8_t chunk[512];
            for (size_t i = 0; i < 9000 && err == 0; i += sizeof chunk) {
                for (size_t k = 0; k < sizeof chunk; k++)
                    chunk[k] = (uint8_t)((i + k) * 31 + 7);
                size_t n = 9000 - i < sizeof chunk ? 9000 - i : sizeof chunk;
                err = vfs_write(f, chunk, n) == (long)n ? 0 : -EIO;
            }
            vfs_close(f);
        }
    }
    return err;
}

static int split_new(void) { return split_put(target, 2); }

static const struct saver split_saver = { "d/f5", split_old, split_new, false };

KTEST(safe_save_exfat_split_set_survives_power_cuts)
{
    uint64_t moves = exfat_replace_moves;
    power_cuts(ktest_ctx, VOLUME_EXFAT, &split_saver);
    drop_volume();
    exfat_test_place_anywhere = false;
    /* The replace moved the set: what this test is for. */
    KCHECK(exfat_replace_moves > moves);
}

/*
 * K320: the same replace, the power cut after EVERY write request it
 * makes (from none to all). The replace first moves the split set,
 * unchanged, to where its head fits one sector (a copy, then the
 * original deleted), then rewrites the copy's head in one write. After
 * every cut the name must hold the whole old file or the whole new one;
 * where the cut fell between the copy and the delete, the folder lists
 * the name twice - both the old file, the same set byte for byte - and
 * `disk check` (exfat_fsck_device) reports it and drops the second,
 * after which the volume is clean, the name there once, the file as it
 * was. Some cuts must land there, or the test proves nothing.
 */
static unsigned names_like(const char *dir_path, const char *name)
{
    struct vfs_file *dir;
    if (vfs_open(dir_path, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return 0;
    struct file_entry e;
    unsigned n = 0;
    while (vfs_readdir(dir, &e) > 0)
        n += strcmp(e.name, name) == 0;
    vfs_close(dir);
    return n;
}

/* 0 the old file, 1 the new one, -1 neither (or unreadable). */
static int split_state(const void *old, size_t old_size, const void *new, size_t new_size)
{
    void *now = NULL;
    size_t now_size = 0;
    int state = -1;
    if (vfs_read_whole(target, FILE_MAX, &now, &now_size) == 0) {
        if (now_size == old_size && memcmp(now, old, old_size) == 0)
            state = 0;
        else if (now_size == new_size && memcmp(now, new, new_size) == 0)
            state = 1;
    }
    kfree(now);
    return state;
}

KTEST(safe_save_exfat_split_set_cut_at_every_write)
{
    void *old = NULL, *new = NULL;
    size_t old_size = 0, new_size = 0;
    ksnprintf(target, sizeof target, MOUNT "/%s", split_saver.name);
    KCHECK_EQ(make_volume(VOLUME_EXFAT), 0);
    KCHECK_EQ(mount_it(), 0);
    KCHECK_EQ(split_old(), 0);
    KCHECK_EQ(vfs_read_whole(target, FILE_MAX, &old, &old_size), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    powercut_mark();

    /* Uncut: how many write requests the save and its unmount make. */
    uint64_t moves = exfat_replace_moves;
    powercut_arm_writes(UINT64_MAX, POWERCUT_DROP);
    KCHECK_EQ(mount_it(), 0);
    KCHECK_EQ(split_new(), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    uint64_t total = powercut_requests();
    KCHECK(exfat_replace_moves > moves);    /* the set was split: it moved */
    KCHECK_EQ(mount_it(), 0);
    KCHECK_EQ(vfs_read_whole(target, FILE_MAX, &new, &new_size), 0);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    KCHECK_EQ(rewind_disk(), 0);

    unsigned olds = 0, news = 0, twice = 0;
    for (uint64_t cut = 0; cut <= total && !ktest_ctx->failed; cut++) {
        powercut_arm_writes(cut, POWERCUT_DROP);
        if (mount_it() == 0) {
            split_new();                    /* it can't tell: every write "worked" */
            storage_unmount(MOUNT);
        }
        powercut_arm_writes(UINT64_MAX, POWERCUT_DROP);
        KCHECK_EQ(forget_cache(), 0);
        KCHECK_EQ(mount_it(), 0);
        int state = split_state(old, old_size, new, new_size);
        unsigned names = names_like(MOUNT "/d", "f5");
        if (state < 0 || names < 1 || names > 2 || (names == 2 && state != 0)) {
            kprintf("\n    the cut after %lu of %lu write requests left %s, listed %u times",
                    (unsigned long)cut, (unsigned long)total,
                    state < 0 ? "neither the old file nor the new" : state ? "the new file"
                                                                     : "the old file", names);
        }
        KCHECK(state >= 0);
        KCHECK(names == 1 || (names == 2 && state == 0));
        olds += state == 0;
        news += state == 1;
        twice += names == 2;
        storage_unmount(MOUNT);
        /* The check: the second copy found and dropped, nothing else. */
        struct exfat_fsck_report r;
        KCHECK_EQ(exfat_fsck_device(disk, true, &r, NULL, NULL), 0);
        KCHECK(r.refused[0] == '\0');
        KCHECK_EQ(r.duplicate_sets, names - 1);
        KCHECK_EQ(exfat_fsck_device(disk, false, &r, NULL, NULL), 0);
        KCHECK_EQ(exfat_fsck_problems(&r), 0u);
        KCHECK(!r.marked_dirty);
        KCHECK_EQ(forget_cache(), 0);
        KCHECK_EQ(mount_it(), 0);
        KCHECK_EQ(split_state(old, old_size, new, new_size), state);
        KCHECK_EQ(names_like(MOUNT "/d", "f5"), 1u);
        storage_unmount(MOUNT);
        KCHECK_EQ(rewind_disk(), 0);
    }
    if (!ktest_ctx->failed)
        kprintf("\n    exFAT, a split set replaced: %lu cuts: %u left the old file (%u of them "
                "listed twice until the check), %u the new", (unsigned long)total + 1, olds,
                twice, news);
    KCHECK(olds > 0 && news > 0 && twice > 0);
    drop_volume();
    exfat_test_place_anywhere = false;
    kfree(old);
    kfree(new);
}

/* -------------------------------------------------- the replace's rules -- */

/* SYS_FILE_REPLACE's rules, the same on every file system that has it:
 * the RAM file system (/tmp), FAT32, exFAT and ext4. */
static void replace_rules(struct ktest_context *ktest_ctx, const char *dir)
{
    char a[96], b[96], c[96], sub[96];
    ksnprintf(a, sizeof a, "%s/rr-a.txt", dir);
    ksnprintf(b, sizeof b, "%s/rr-b.txt", dir);
    ksnprintf(c, sizeof c, "%s/RR-A.TXT", dir);
    ksnprintf(sub, sizeof sub, "%s/rr-dir", dir);
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(put_file(a, 3000, 1), 0);
    KCHECK_EQ(put_file(b, 5000, 2), 0);
    /* Over a file: b holds a's bytes, a is gone. */
    KCHECK_EQ(vfs_replace(a, b), 0);
    struct file_info info;
    KCHECK_EQ(vfs_stat(a, &info), -ENOENT);
    KCHECK(vfs_stat(b, &info) == 0 && info.size == 3000);
    /* Not there: a rename. */
    KCHECK_EQ(vfs_replace(b, a), 0);
    KCHECK(vfs_stat(a, &info) == 0 && info.size == 3000 && vfs_stat(b, &info) == -ENOENT);
    KCHECK_EQ(vfs_replace(b, a), -ENOENT);
    /* Folders, on either side. */
    KCHECK_EQ(vfs_mkdir(sub), 0);
    KCHECK_EQ(vfs_replace(a, sub), -EISDIR);
    KCHECK_EQ(vfs_replace(sub, a), -EISDIR);
    KCHECK_EQ(vfs_rmdir(sub), 0);
    /* Another volume. */
    KCHECK_EQ(put_file(b, 100, 3), 0);
    int other_volume = strcmp(dir, "/tmp") == 0 ? 0 : -EXDEV;
    KCHECK_EQ(vfs_replace(b, "/tmp/ktsafe-other.txt"), other_volume);
    vfs_unlink("/tmp/ktsafe-other.txt");
    vfs_unlink(b);
    /* A case change on a volume without case (FAT, exFAT): a rename. */
    struct filesystem *fs = vfs_mounted_at(dir);
    if (fs != NULL && fs->ignore_case) {
        KCHECK_EQ(vfs_replace(a, c), 0);
        KCHECK(vfs_stat(c, &info) == 0 && info.size == 3000);
    }
    /* An open file on FAT and exFAT: busy, nothing changed. */
    KCHECK_EQ(put_file(b, 200, 4), 0);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(a, FILE_READ, &f), 0);
    int busy = vfs_replace(b, a);
    vfs_close(f);
    KCHECK(busy == -EBUSY || busy == 0);
    if (busy == -EBUSY) {
        KCHECK_EQ(vfs_replace(b, a), 0);
    }
    KCHECK_EQ(vfs_read_whole(a, FILE_MAX, &data, &size), 0);
    KCHECK_EQ(size, 200);
    kfree(data);
    KCHECK_EQ(vfs_stat(b, &info), -ENOENT);
    vfs_unlink(a);
    vfs_unlink(c);
}

KTEST(safe_save_replace_rules)
{
    replace_rules(ktest_ctx, "/tmp");
    for (int kind = VOLUME_FAT32; kind <= VOLUME_EXT4 && !ktest_ctx->failed; kind++) {
        KCHECK_EQ(make_volume((enum volume_kind)kind), 0);
        KCHECK_EQ(mount_it(), 0);
        replace_rules(ktest_ctx, MOUNT);
        /* What a volume left by every replace looks like on the disk. */
        KCHECK_EQ(storage_unmount(MOUNT), 0);
        KCHECK_EQ(forget_cache(), 0);
        KCHECK_EQ(mount_it(), 0);
        drop_volume();
    }
    drop_volume();
}
