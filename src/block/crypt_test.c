/*
 * crypt_test.c - encrypted volumes (block/crypt.c) on RAM disks: made,
 * opened with the right password only, ext4 inside, nothing readable on
 * the disk under it, slots added, changed and removed, the recovery key,
 * a damaged header copy, and the power cut at every sector of a key
 * slot's change (torn writes included): the volume must always open,
 * with the old password or the new one.
 */
#include "test/ktest.h"
#include "block/crypt.h"
#include "block/block.h"
#include "fs/vfs.h"
#include "fs/ext4.h"
#include "fs/storage.h"
#include "abi/file.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/sha256.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "drivers/timer.h"

#define SECTORS   (12u * 2048)          /* 12 MiB */
#define MOUNT     "/tmp/ktcrypt"
#define ROUNDS    CRYPT_MIN_ITERATIONS

static struct block_device *disk;
static const struct block_ops *saved_ops;

static int make_disk(const uint8_t *image, uint64_t sectors)
{
    disk = ramdisk_create("ktcryptd", sectors);
    if (disk == NULL)
        return -ENOMEM;
    disk->ejected = true;
    int err = image != NULL ? disk->ops->write(disk, 0, sectors, image) : 0;
    return err == 0 ? block_register(disk) : err;
}

static void drop_disk(void)
{
    if (disk == NULL)
        return;
    block_unregister(disk);
    if (saved_ops != NULL) {
        disk->ops = saved_ops;
        saved_ops = NULL;
    }
    ramdisk_destroy(disk);
    disk = NULL;
}

/* What the disk itself holds (around the cache). */
static uint8_t *snapshot(uint64_t sectors)
{
    uint8_t *image = kmalloc(sectors * SECTOR_SIZE);
    if (image == NULL)
        return NULL;
    const struct block_ops *ops = saved_ops != NULL ? saved_ops : disk->ops;
    if (ops->read(disk, 0, sectors, image) < 0) {
        kfree(image);
        return NULL;
    }
    return image;
}

static long write_file(const char *path, const char *text)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long n = vfs_write(f, text, strlen(text));
    vfs_close(f);
    return n;
}

static long read_file(const char *path, char *out, size_t size)
{
    struct vfs_file *f;
    int err = vfs_open(path, FILE_READ, &f);
    if (err < 0)
        return err;
    long n = vfs_read(f, out, size - 1);
    vfs_close(f);
    if (n >= 0)
        out[n] = '\0';
    return n;
}

static bool image_contains(const uint8_t *image, uint64_t bytes, const char *text)
{
    size_t n = strlen(text);
    for (uint64_t i = 0; i + n <= bytes; i++)
        if (image[i] == (uint8_t)text[0] && memcmp(image + i, text, n) == 0)
            return true;
    return false;
}

static int check_it(struct filesystem *fs, void *report)
{
    return ext4_check(fs, report);
}

static const char secret_text[] = "The quick brown fox keeps Alice's secret diary.";

KTEST(crypt_volume_holds_ext4_and_shows_nothing_underneath)
{
    KCHECK_EQ(make_disk(NULL, SECTORS), 0);
    struct crypt_volume *v = NULL;
    int err = crypt_create(disk, "alice", "alice's password", ROUNDS, "ktcrypt0", &v);
    KCHECK_EQ(err, 0);
    bool ready = true;
    KCHECK(crypt_probe(disk, &ready, NULL));
    KCHECK(!ready);
    KCHECK_EQ(crypt_set_ready(v), 0);
    KCHECK(crypt_probe(disk, &ready, NULL) && ready);
    KCHECK_EQ(block_in_use(disk), 1);       /* nothing else mounts it */
    KCHECK_EQ(ext4_format(crypt_device(v), "KtCrypt"), 0);
    KCHECK_EQ(storage_mount(crypt_device(v), MOUNT, NULL), 0);
    long n = write_file(MOUNT "/diary.txt", secret_text);
    KCHECK_EQ(storage_unmount(MOUNT), 0);
    vfs_rmdir(MOUNT);
    KCHECK_EQ(n, (long)strlen(secret_text));
    KCHECK_EQ(crypt_close(v), 0);
    KCHECK_EQ(block_in_use(disk), 0);
    KCHECK_EQ(block_sync(disk), 0);

    /* The disk itself: no file text, no ext4 signature, no key. */
    uint8_t *image = snapshot(SECTORS);
    KCHECK(image != NULL);
    bool leaked = image_contains(image, (uint64_t)SECTORS * SECTOR_SIZE, secret_text) ||
                  image_contains(image, (uint64_t)SECTORS * SECTOR_SIZE, "diary.txt") ||
                  image_contains(image, (uint64_t)SECTORS * SECTOR_SIZE, "KtCrypt") ||
                  image_contains(image, (uint64_t)SECTORS * SECTOR_SIZE, "alice");
    kfree(image);
    KCHECK(!leaked);

    /* Wrong password, wrong name: no. Right: the file is there. */
    KCHECK_EQ(crypt_open(disk, "alice", "wrong", "ktcrypt0", &v), -EACCES);
    KCHECK_EQ(crypt_open(disk, "bob", "alice's password", "ktcrypt0", &v), -EACCES);
    KCHECK_EQ(crypt_open(disk, "alice", "alice's password", "ktcrypt0", &v), 0);
    KCHECK_EQ(storage_mount(crypt_device(v), MOUNT, NULL), 0);
    char text[128];
    n = read_file(MOUNT "/diary.txt", text, sizeof text);
    struct ext4_check_report report;
    int checked = vfs_with_filesystem(MOUNT, check_it, &report);
    storage_unmount(MOUNT);
    vfs_rmdir(MOUNT);
    KCHECK_EQ(n, (long)strlen(secret_text));
    KCHECK_STR_EQ(text, secret_text);
    KCHECK_EQ(checked, 0);
    KCHECK_EQ(report.problems, 0);
    KCHECK_EQ(crypt_close(v), 0);
    drop_disk();
}

KTEST(crypt_key_slots_add_change_remove_and_recover)
{
    KCHECK_EQ(make_disk(NULL, SECTORS), 0);
    struct crypt_volume *v = NULL;
    KCHECK_EQ(crypt_create(disk, "root", "root's one", ROUNDS, "ktcrypt0", &v), 0);
    KCHECK(crypt_slot_has(v, "root"));
    KCHECK(!crypt_slot_has(v, "bob"));
    KCHECK_EQ(crypt_slot_set(v, "bob", "bob's one", ROUNDS), 0);
    KCHECK(crypt_slot_has(v, "bob"));
    char recovery[CRYPT_RECOVERY_TEXT], plain[40];
    KCHECK_EQ(crypt_recovery_make(recovery), 0);
    KCHECK(crypt_recovery_normalize(recovery, plain, sizeof plain));
    KCHECK_EQ(crypt_slot_set(v, CRYPT_RECOVERY, plain, ROUNDS), 0);
    struct crypt_info info;
    crypt_get_info(v, &info);
    KCHECK_EQ(info.slots_used, 3);
    KCHECK(info.recovery);
    KCHECK_EQ(info.iterations, ROUNDS);
    KCHECK_EQ(crypt_check(disk, "bob", "bob's one"), 0);
    KCHECK_EQ(crypt_check(disk, "root", "root's one"), 0);
    KCHECK_EQ(crypt_check(disk, CRYPT_RECOVERY, plain), 0);
    /* The recovery key typed in lower case with spaces is the same. */
    char typed[CRYPT_RECOVERY_TEXT];
    strlcpy(typed, recovery, sizeof typed);
    for (char *c = typed; *c; c++) {
        if (*c >= 'A' && *c <= 'Z')
            *c = (char)(*c + 32);
        else if (*c == '-')
            *c = ' ';
    }
    char again[40];
    KCHECK(crypt_recovery_normalize(typed, again, sizeof again));
    KCHECK_STR_EQ(again, plain);
    KCHECK(!crypt_recovery_normalize("not a key", again, sizeof again));

    /* A password change: the old one stops working. */
    KCHECK_EQ(crypt_slot_set(v, "bob", "bob's new", ROUNDS), 0);
    KCHECK_EQ(crypt_check(disk, "bob", "bob's one"), -EACCES);
    KCHECK_EQ(crypt_check(disk, "bob", "bob's new"), 0);
    crypt_get_info(v, &info);
    KCHECK_EQ(info.slots_used, 3);

    /* Removed: gone. The last can't go. */
    KCHECK_EQ(crypt_slot_remove(v, "bob"), 0);
    KCHECK_EQ(crypt_slot_remove(v, "bob"), -ENOENT);
    KCHECK_EQ(crypt_check(disk, "bob", "bob's new"), -EACCES);
    KCHECK_EQ(crypt_slot_remove(v, CRYPT_RECOVERY), 0);
    KCHECK_EQ(crypt_slot_remove(v, "root"), -EBUSY);
    /* A name with no slot isn't the recovery slot, and back. */
    KCHECK_EQ(crypt_check(disk, CRYPT_RECOVERY, plain), -EACCES);
    KCHECK_EQ(crypt_close(v), 0);

    /* The volume opens with what is left. */
    KCHECK_EQ(crypt_open(disk, "root", "root's one", "ktcrypt0", &v), 0);
    /* Sixteen slots, no more. */
    int err = 0;
    for (int i = 0; i < CRYPT_SLOTS - 1 && err == 0; i++) {
        char name[16];
        ksnprintf(name, sizeof name, "user%d", i);
        err = crypt_slot_set(v, name, "x", ROUNDS);
    }
    KCHECK_EQ(err, 0);
    KCHECK_EQ(crypt_slot_set(v, "onetoomany", "x", ROUNDS), -ENOSPC);
    KCHECK_EQ(crypt_close(v), 0);
    drop_disk();
}

KTEST(crypt_survives_a_damaged_header_copy)
{
    KCHECK_EQ(make_disk(NULL, SECTORS), 0);
    struct crypt_volume *v = NULL;
    KCHECK_EQ(crypt_create(disk, "root", "pw", ROUNDS, "ktcrypt0", &v), 0);
    KCHECK_EQ(crypt_close(v), 0);
    /* Copy A garbled: copy B opens it, and A is written again. */
    uint8_t *sector = kzalloc(SECTOR_SIZE);
    KCHECK(sector != NULL);
    memset(sector, 0x5a, SECTOR_SIZE);
    KCHECK_EQ(block_write(disk, 3, 1, sector), 0);
    KCHECK_EQ(crypt_check(disk, "root", "pw"), 0);
    KCHECK_EQ(crypt_open(disk, "root", "pw", "ktcrypt0", &v), 0);
    KCHECK_EQ(crypt_close(v), 0);
    KCHECK_EQ(block_read(disk, 3, 1, sector), 0);
    KCHECK(sector[0] != 0x5a || sector[1] != 0x5a);
    /* Both garbled: no volume. */
    memset(sector, 0x5a, SECTOR_SIZE);
    KCHECK_EQ(block_write(disk, 3, 1, sector), 0);
    KCHECK_EQ(block_write(disk, 11, 1, sector), 0);
    kfree(sector);
    KCHECK(!crypt_probe(disk, NULL, NULL));
    KCHECK_EQ(crypt_check(disk, "root", "pw"), -ENOENT);
    drop_disk();
}

/* --------------------------------------------------------- power cuts -- */

static uint64_t budget, written;
static int cut_write(struct block_device *dev, uint64_t lba, size_t count, const void *buffer)
{
    if (written >= budget)
        return 0;                       /* the power is gone: nothing lands */
    size_t n = count;
    if (written + n > budget)
        n = (size_t)(budget - written);  /* torn: only the first sectors */
    written += n;
    return saved_ops->write(dev, lba, n, buffer);
}
static struct block_ops cut_ops;

static void wrap_disk(uint64_t limit)
{
    saved_ops = disk->ops;
    cut_ops = *saved_ops;
    cut_ops.write = cut_write;
    disk->ops = &cut_ops;
    budget = limit;
    written = 0;
}

KTEST(crypt_key_slot_changes_survive_power_cuts)
{
    /* A volume with root's and alice's slots, kept as it is. */
    const uint64_t sectors = CRYPT_MIN_SECTORS;
    KCHECK_EQ(make_disk(NULL, sectors), 0);
    struct crypt_volume *v = NULL;
    KCHECK_EQ(crypt_create(disk, "root", "root pw", ROUNDS, "ktcrypt0", &v), 0);
    KCHECK_EQ(crypt_slot_set(v, "alice", "old pw", ROUNDS), 0);
    KCHECK_EQ(crypt_close(v), 0);
    KCHECK_EQ(block_sync(disk), 0);
    uint8_t *base = snapshot(sectors);
    drop_disk();
    KCHECK(base != NULL);

    /* How many sectors a change writes. */
    KCHECK_EQ(make_disk(base, sectors), 0);
    KCHECK_EQ(crypt_open(disk, "alice", "old pw", "ktcrypt0", &v), 0);
    wrap_disk(UINT64_MAX);
    KCHECK_EQ(crypt_slot_set(v, "alice", "new pw", ROUNDS), 0);
    uint64_t total = written;
    crypt_close(v);
    drop_disk();
    KCHECK_EQ(total, 16);

    int old_ones = 0, new_ones = 0;
    for (uint64_t cut = 0; cut <= total && !ktest_ctx->failed; cut++) {
        KCHECK_EQ(make_disk(base, sectors), 0);
        KCHECK_EQ(crypt_open(disk, "alice", "old pw", "ktcrypt0", &v), 0);
        wrap_disk(cut);
        crypt_slot_set(v, "alice", "new pw", ROUNDS);   /* maybe "done", maybe not */
        crypt_close(v);
        uint8_t *left = snapshot(sectors);
        drop_disk();
        KCHECK(left != NULL);
        KCHECK_EQ(make_disk(left, sectors), 0);
        kfree(left);
        int with_old = crypt_check(disk, "alice", "old pw");
        int with_new = crypt_check(disk, "alice", "new pw");
        int root = crypt_check(disk, "root", "root pw");
        /* Exactly one of alice's, and root's always. */
        if ((with_old == 0) == (with_new == 0) || root != 0)
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "cut at %lu: old %d new %d root %d", cut,
                       with_old, with_new, root);
        old_ones += with_old == 0;
        new_ones += with_new == 0;
        /* And it opens (repairing the torn copy), with both copies good. */
        if (crypt_open(disk, "root", "root pw", "ktcrypt0", &v) == 0)
            crypt_close(v);
        else
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "cut at %lu: doesn't open", cut);
        drop_disk();
    }
    klog_info("crypt test: %lu power cuts: %d left the old password, %d the new", total + 1,
              old_ones, new_ones);
    KCHECK(old_ones > 0 && new_ones > 0);
    kfree(base);
}

/* What PBKDF2 costs here, for the record (CRYPT_ITERATIONS per login). */
KTEST(crypt_pbkdf2_cost)
{
    uint8_t out[32];
    uint64_t start = timer_uptime_ms();
    pbkdf2_sha256("password", 8, "salt-salt-salt-salt", 19, 20000, out, sizeof out);
    uint64_t ms = timer_uptime_ms() - start;
    klog_info("crypt test: 20000 PBKDF2 rounds in %lu ms: %u rounds would take about %lu ms",
              ms, CRYPT_ITERATIONS, ms * (CRYPT_ITERATIONS / 20000));
}
