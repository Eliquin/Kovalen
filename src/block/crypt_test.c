/*
 * crypt_test.c - encrypted volumes (block/crypt.c) on RAM disks: made,
 * opened with the right password only, ext4 inside, nothing readable on
 * the disk under it, slots added, changed and removed, the recovery key,
 * a damaged header copy, and the power cut at every sector of a key
 * slot's change (torn writes included): the volume must always open,
 * with the old password or the new one. Since G5 also: a header with
 * anything this code doesn't write (correctly checksummed, so only the
 * field checks can refuse it) is no volume; iteration counts outside the
 * bounds are refused; and reads and writes racing the key's wipe never
 * use a half-wiped key, nor hang. G5's second round: a block read through
 * a volume is cached once, not twice (K378); the volume's ops refuse
 * ranges outside it; two opens at once make one volume; a header at its
 * last sequence number takes no change; a volume keeping writes its disk
 * refused doesn't close; a refused flush under it closes but says so (BLOCK-01); a refused recovery key is wiped.
 */
#include "test/ktest.h"
#include "block/crypt.h"
#include "block/block.h"
#include "session/vault.h"
#include "lib/panic.h"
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
#include "sched/thread.h"

#define SECTORS   (12u * 2048)          /* 12 MiB */
#define MOUNT     "/tmp/ktcrypt"
#define ROUNDS    CRYPT_MIN_ITERATIONS

static struct block_device *disk;
static const struct block_ops *saved_ops;

static int make_disk(const uint8_t *image, uint64_t sectors)
{
    /* A mount here (storage_mount -> homes_attach) looks for encrypted
     * homes while /home is in memory, and a ready volume on this disk is
     * one: in a full run, where an earlier test can leave /home in
     * memory, the vault took this disk as the homes - and, until K495,
     * kept a reference to it, so block_unregister waited for ever. The
     * vault keeps none now (session/vault.c, found_get); it still looks
     * away while this disk is here, so the test's volumes are never taken
     * as the homes by the tests after it. One it knows already is let go
     * first. */
    if (vault_present())
        KASSERT(vault_test_forget() == 0);
    vault_test_ignore_volumes(true);
    disk = ramdisk_create("ktcryptd", sectors);
    if (disk == NULL)
        return -ENOMEM;
    disk->ejected = true;
    int err = image != NULL ? disk->ops->write(disk, 0, sectors, image) : 0;
    return err == 0 ? block_register(disk) : err;
}

static void drop_disk(void)
{
    if (disk == NULL) {
        vault_test_ignore_volumes(false);
        return;
    }
    block_unregister(disk);
    if (saved_ops != NULL) {
        disk->ops = saved_ops;
        saved_ops = NULL;
    }
    ramdisk_destroy(disk);
    disk = NULL;
    vault_test_ignore_volumes(false);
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

/* The guard: while the test's disk is here, a ready volume on it is not
 * taken as the homes, whatever state an earlier test left /home in. (The
 * reference K495 was about: session/vault_test.c,
 * vault_never_keeps_a_reference_to_a_found_disk.) */
KTEST(crypt_test_volumes_are_never_taken_as_the_homes)
{
    KCHECK_EQ(make_disk(NULL, SECTORS), 0);
    struct crypt_volume *v = NULL;
    KCHECK_EQ(crypt_create(disk, "alice", "alice's password", ROUNDS, "ktcrypt0", &v), 0);
    if (v != NULL) {
        KCHECK_EQ(crypt_set_ready(v), 0);
        KCHECK(!vault_scan());
        KCHECK(!vault_present());
        KCHECK_EQ(crypt_close(v), 0);
    }
    KCHECK(!vault_scan());                  /* closed, ready on the disk */
    KCHECK(!vault_present());
    KCHECK_EQ(block_in_use(disk), 0);
    drop_disk();
}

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

/* ------------------------------------------------ strict header -- */

/* The header's layout (crypt.c, struct header), for editing it here. */
#define H_CIPHER        24
#define H_FLAGS         52
#define H_DATA_OFFSET   56
#define H_DATA_SECTORS  64
#define H_RESERVED0     124
#define H_SLOTS         128
#define H_SLOT          192
#define S_KIND          0
#define S_ITERATIONS    4
#define S_KDF           8
#define S_RESERVED      168
#define H_RESERVED      (H_SLOTS + 16 * H_SLOT)
#define H_CHECKSUM      4064

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

/* Both copies := `h`, checksummed right: only the field checks remain. */
static int put_header(uint8_t *h)
{
    sha256(h, H_CHECKSUM, h + H_CHECKSUM);
    int err = block_write(disk, 0, 8, h);
    if (err == 0)
        err = block_write(disk, 8, 8, h);
    return err;
}

KTEST(crypt_header_with_unknown_metadata_is_no_volume)
{
    KCHECK_EQ(make_disk(NULL, CRYPT_MIN_SECTORS), 0);
    struct crypt_volume *v = NULL;
    KCHECK_EQ(crypt_create(disk, "root", "pw", ROUNDS, "ktcrypt0", &v), 0);
    char recovery[CRYPT_RECOVERY_TEXT], plain[40];
    KCHECK_EQ(crypt_recovery_make(recovery), 0);
    KCHECK(crypt_recovery_normalize(recovery, plain, sizeof plain));
    KCHECK_EQ(crypt_slot_set(v, CRYPT_RECOVERY, plain, ROUNDS), 0);
    KCHECK_EQ(crypt_close(v), 0);
    uint8_t *good = kmalloc(4096), *h = kmalloc(4096);
    KCHECK(good != NULL && h != NULL);
    if (good == NULL || h == NULL) {
        kfree(good);
        kfree(h);
        drop_disk();
        return;
    }
    KCHECK_EQ(block_read(disk, 0, 8, good), 0);
    /* Which slot is which (the account's is 0, the recovery's 1). */
    KCHECK_EQ(get32(good + H_SLOTS + S_KIND), 1);
    KCHECK_EQ(get32(good + H_SLOTS + H_SLOT + S_KIND), 2);

    /* The header as written, re-sealed: still a volume. */
    memcpy(h, good, 4096);
    KCHECK_EQ(put_header(h), 0);
    KCHECK(crypt_probe(disk, NULL, NULL));
    KCHECK_EQ(crypt_check(disk, "root", "pw"), 0);

    uint8_t *slot0 = h + H_SLOTS, *slot1 = h + H_SLOTS + H_SLOT, *slot2 = slot1 + H_SLOT;
    const uint64_t data = CRYPT_MIN_SECTORS - CRYPT_DATA_OFFSET;
    for (int c = 0; c < 23 && !ktest_ctx->failed; c++) {
        memcpy(h, good, 4096);
        switch (c) {
        case 0:  put64(h + H_DATA_OFFSET, CRYPT_DATA_OFFSET + 8); break;
        case 1:  put64(h + H_DATA_OFFSET, CRYPT_HEADER_SECTORS); break;
        case 2:  put64(h + H_DATA_SECTORS, 0); break;
        case 3:  put64(h + H_DATA_SECTORS, data - 4); break;      /* not 4 KiB blocks */
        case 4:  put64(h + H_DATA_SECTORS, data + 8); break;      /* past the end */
        case 5:  put64(h + H_DATA_SECTORS, UINT64_MAX & ~7ull); break;  /* the sum wraps */
        case 6:  put32(h + H_FLAGS, 1u << 1); break;              /* unknown flag */
        case 7:  put32(h + H_RESERVED0, 1); break;
        case 8:  h[H_RESERVED + 100] = 1; break;
        case 9:  h[H_CIPHER + 22] = 'x'; break;                   /* after the NUL */
        case 10: put32(slot0 + S_KIND, 3); break;                 /* unknown kind */
        case 11: slot2[40] = 1; break;                            /* an "empty" slot */
        case 12: put32(slot2 + S_ITERATIONS, ROUNDS); break;      /* empty, with a count */
        case 13: memcpy(slot0 + S_KDF, "pbkdf2-sha512", 13); break;
        case 14: slot0[S_KDF + 15] = 'x'; break;                  /* after the NUL */
        case 15: put32(slot0 + S_ITERATIONS, CRYPT_MIN_ITERATIONS - 1); break;
        case 16: put32(slot0 + S_ITERATIONS, CRYPT_MAX_ITERATIONS + 1); break;
        case 17: put32(slot0 + S_ITERATIONS, UINT32_MAX); break;
        case 18: slot0[S_RESERVED + 23] = 1; break;
        case 19: put32(slot0 + S_KIND, 2); break;                 /* two recovery slots */
        case 20: memcpy(slot2, slot1, H_SLOT); break;             /* the same, copied */
        case 21: h[0] = 'k'; break;                               /* the magic */
        case 22: memset(slot0, 0, 2 * H_SLOT); break;             /* no slot at all */
        }
        KCHECK_EQ(put_header(h), 0);
        bool found = crypt_probe(disk, NULL, NULL);
        int checked = crypt_check(disk, "root", "pw");
        int opened = crypt_open(disk, "root", "pw", "ktcrypt0", &v);
        int probed = crypt_probe_slot(disk, "root");
        if (opened == 0)
            crypt_close(v);
        if (found || checked != -ENOENT || opened != -ENOENT || probed != -ENOENT)
            ktest_fail(ktest_ctx, __FILE__, __LINE__,
                       "change %d: probe %d check %d open %d slot %d", c, found, checked,
                       opened, probed);
    }

    /* One copy damaged that way, the other good: the good one is used
     * (and the volume opens; the repair writes it back over the bad). */
    memcpy(h, good, 4096);
    put64(h + H_DATA_SECTORS, data + 8);
    sha256(h, H_CHECKSUM, h + H_CHECKSUM);
    KCHECK_EQ(block_write(disk, 0, 8, good), 0);
    KCHECK_EQ(block_write(disk, 8, 8, h), 0);
    KCHECK_EQ(crypt_check(disk, "root", "pw"), 0);
    KCHECK_EQ(crypt_open(disk, "root", "pw", "ktcrypt0", &v), 0);
    KCHECK_EQ(crypt_close(v), 0);
    KCHECK_EQ(block_read(disk, 8, 8, h), 0);
    uint64_t sectors;
    memcpy(&sectors, h + H_DATA_SECTORS, 8);
    KCHECK_EQ(sectors, data);
    kfree(good);
    kfree(h);
    drop_disk();
}

KTEST(crypt_refuses_iteration_counts_outside_the_bounds)
{
    KCHECK_EQ(make_disk(NULL, CRYPT_MIN_SECTORS), 0);
    struct crypt_volume *v = NULL;
    KCHECK_EQ(crypt_create(disk, "root", "pw", CRYPT_MIN_ITERATIONS - 1, "ktcrypt0", &v),
              -EINVAL);
    KCHECK_EQ(crypt_create(disk, "root", "pw", CRYPT_MAX_ITERATIONS + 1, "ktcrypt0", &v),
              -EINVAL);
    KCHECK(!crypt_probe(disk, NULL, NULL));             /* nothing was written */
    KCHECK_EQ(crypt_create(disk, "root", "pw", CRYPT_MIN_ITERATIONS, "ktcrypt0", &v), 0);
    KCHECK_EQ(crypt_slot_set(v, "bob", "x", 1), -EINVAL);
    KCHECK_EQ(crypt_slot_set(v, "bob", "x", UINT32_MAX), -EINVAL);
    KCHECK(!crypt_slot_has(v, "bob"));
    KCHECK_EQ(crypt_close(v), 0);
    drop_disk();
}

/* ------------------------------------------- reads racing the wipe -- */

/*
 * Reader and writer threads use the volume's own read and write (under
 * the cache, so every call decrypts or encrypts) while another thread
 * wipes the key: each call must give the right data or -EIO - never
 * sectors decrypted with a half-wiped key - and everything must end.
 */
#define RACE_SECTORS    256u
#define RACE_READERS    4

struct race {
    struct crypt_volume *v;
    uint32_t ok_reads, eio, bad, other;     /* atomics */
};

static void race_fill(uint8_t *buffer, uint64_t lba, size_t count)
{
    for (size_t s = 0; s < count; s++)
        for (size_t i = 0; i < SECTOR_SIZE; i++)
            buffer[s * SECTOR_SIZE + i] = (uint8_t)((lba + s) * 131 + i * 7 + (i >> 8));
}

static int race_reader(void *arg)
{
    struct race *r = arg;
    struct block_device *dev = crypt_device(r->v);
    uint8_t *got = kmalloc(8 * SECTOR_SIZE), *want = kmalloc(8 * SECTOR_SIZE);
    if (got == NULL || want == NULL) {
        __atomic_add_fetch(&r->other, 1, __ATOMIC_RELAXED);
        kfree(got);
        kfree(want);
        return -ENOMEM;
    }
    uint64_t lba = (uint64_t)(uintptr_t)got % RACE_SECTORS;
    for (uint32_t n = 0; n < 1000000; n++) {
        lba = (lba + 8 * 7) % (RACE_SECTORS - 8);
        int err = dev->ops->read(dev, lba, 8, got);
        if (err == -EIO) {
            __atomic_add_fetch(&r->eio, 1, __ATOMIC_RELAXED);
            break;                          /* wiped: it stays so */
        }
        if (err != 0) {
            __atomic_add_fetch(&r->other, 1, __ATOMIC_RELAXED);
            break;
        }
        race_fill(want, lba, 8);
        if (memcmp(got, want, 8 * SECTOR_SIZE) != 0) {
            __atomic_add_fetch(&r->bad, 1, __ATOMIC_RELAXED);
            break;
        }
        __atomic_add_fetch(&r->ok_reads, 1, __ATOMIC_RELAXED);
    }
    kfree(got);
    kfree(want);
    return 0;
}

/* Writes the same contents back, so the readers' check still holds. */
static int race_writer(void *arg)
{
    struct race *r = arg;
    struct block_device *dev = crypt_device(r->v);
    uint8_t *data = kmalloc(8 * SECTOR_SIZE);
    if (data == NULL) {
        __atomic_add_fetch(&r->other, 1, __ATOMIC_RELAXED);
        return -ENOMEM;
    }
    for (uint32_t n = 0; n < 1000000; n++) {
        uint64_t lba = (n * 8u) % RACE_SECTORS;
        race_fill(data, lba, 8);
        int err = dev->ops->write(dev, lba, 8, data);
        if (err == 0 && n % 16 == 0)
            err = dev->ops->flush(dev);
        if (err == -EIO) {
            __atomic_add_fetch(&r->eio, 1, __ATOMIC_RELAXED);
            break;
        }
        if (err != 0) {
            __atomic_add_fetch(&r->other, 1, __ATOMIC_RELAXED);
            break;
        }
    }
    kfree(data);
    return 0;
}

KTEST(crypt_reads_racing_the_key_wipe_never_use_a_wiped_key)
{
    KCHECK_EQ(make_disk(NULL, CRYPT_MIN_SECTORS), 0);
    struct race r = { 0 };
    KCHECK_EQ(crypt_create(disk, "root", "pw", ROUNDS, "ktcrypt0", &r.v), 0);
    if (r.v == NULL) {
        drop_disk();
        return;
    }
    struct block_device *dev = crypt_device(r.v);
    uint8_t *data = kmalloc(RACE_SECTORS * SECTOR_SIZE);
    KCHECK(data != NULL);
    if (data != NULL) {
        race_fill(data, 0, RACE_SECTORS);
        KCHECK_EQ(dev->ops->write(dev, 0, RACE_SECTORS, data), 0);
        kfree(data);
    }
    struct thread *t[RACE_READERS + 1];
    int started = 0;
    for (int i = 0; i < RACE_READERS + 1; i++) {
        t[i] = thread_create(i < RACE_READERS ? "ktcrypt read" : "ktcrypt write",
                             i < RACE_READERS ? race_reader : race_writer, &r);
        started += t[i] != NULL;
    }
    KCHECK_EQ(started, RACE_READERS + 1);
    /* Let them run a while (and overlap), then wipe under them. */
    uint64_t until = timer_uptime_ms() + 2000;
    while (__atomic_load_n(&r.ok_reads, __ATOMIC_RELAXED) < 200 && timer_uptime_ms() < until)
        thread_yield();
    crypt_wipe(r.v);
    for (int i = 0; i < RACE_READERS + 1; i++)
        if (t[i] != NULL)
            thread_join(t[i]);
    klog_info("crypt test: %u good reads, then %u threads stopped with -EIO", r.ok_reads, r.eio);
    KCHECK_EQ(r.bad, 0);
    KCHECK_EQ(r.other, 0);
    KCHECK(r.ok_reads > 0);
    KCHECK_EQ(r.eio, (uint32_t)started);
    /* Wiped: no I/O, no header change; and it still closes. */
    uint8_t sector[SECTOR_SIZE];
    KCHECK_EQ(dev->ops->read(dev, 0, 1, sector), -EIO);
    KCHECK_EQ(dev->ops->flush(dev), -EIO);
    KCHECK_EQ(crypt_slot_set(r.v, "bob", "x", ROUNDS), -EIO);
    KCHECK_EQ(crypt_close(r.v), 0);
    drop_disk();
}

/* What PBKDF2 costs here, for the record (CRYPT_ITERATIONS per login). */
KTEST(crypt_pbkdf2_cost)
{
    uint8_t out[32];
    uint64_t start = timer_uptime_ms();
    KCHECK_EQ(pbkdf2_sha256("password", 8, "salt-salt-salt-salt", 19, 20000, out, sizeof out),
              0);
    uint64_t ms = timer_uptime_ms() - start;
    klog_info("crypt test: 20000 PBKDF2 rounds in %lu ms: %u rounds would take about %lu ms",
              ms, CRYPT_ITERATIONS, ms * (CRYPT_ITERATIONS / 20000));
}

/* ------------------------------------------- G5's second round -- */

static uint64_t cached_blocks(void)
{
    struct block_cache_stats s;
    block_cache_stats(&s);
    return s.blocks;
}

/*
 * K378: a block read through a volume is cached ONCE - the volume's plain
 * copy - not a second time encrypted in the cache of the disk under it.
 * Measured as what the cache gains reading 1 MiB through the volume after
 * dropping every clean block: 256 blocks, not 512. And the data is
 * right, written and read past the disk's cache, and on the disk
 * encrypted.
 */
/* The steps; *v is open or NULL whenever a KCHECK returns from here, and
 * the KTEST closes it and drops the disk: a disk left behind fails every
 * later test's make_disk (-EEXIST). */
static void cached_once_body(struct ktest_context *ktest_ctx, struct crypt_volume **v,
                             uint8_t *data, uint8_t *back)
{
    struct block_device *dev = crypt_device(*v);
    race_fill(data, 4096, 2048);
    KCHECK_EQ(block_write(dev, 4096, 2048, data), 0);
    KCHECK_EQ(block_sync(dev), 0);
    block_cache_drop_clean();
    uint64_t before = cached_blocks();
    KCHECK_EQ(block_read(dev, 4096, 2048, back), 0);
    uint64_t gained = cached_blocks() - before;
    klog_info("crypt test: 1 MiB read through a volume cached %lu blocks (256: once)",
              gained);
    KCHECK(gained >= 256 && gained < 256 + 64);
    KCHECK(memcmp(back, data, 2048 * SECTOR_SIZE) == 0);
    /* On the disk: encrypted (not the plain text) and found again after
     * the volume's own cache is gone. */
    int closed = crypt_close(*v);
    *v = NULL;
    KCHECK_EQ(closed, 0);
    uint8_t *image = snapshot(SECTORS);
    KCHECK(image != NULL);
    bool plain = memcmp(image + (CRYPT_DATA_OFFSET + 4096) * SECTOR_SIZE, data, SECTOR_SIZE) == 0;
    kfree(image);
    KCHECK(!plain);
    KCHECK_EQ(crypt_open(disk, "root", "pw", "ktcrypt0", v), 0);
    if (*v != NULL) {
        memset(back, 0, 2048 * SECTOR_SIZE);
        KCHECK_EQ(block_read(crypt_device(*v), 4096, 2048, back), 0);
        KCHECK(memcmp(back, data, 2048 * SECTOR_SIZE) == 0);
        closed = crypt_close(*v);
        *v = NULL;
        KCHECK_EQ(closed, 0);
    }
}

KTEST(crypt_data_is_cached_once)
{
    KCHECK_EQ(make_disk(NULL, SECTORS), 0);
    struct crypt_volume *v = NULL;
    int made = crypt_create(disk, "root", "pw", ROUNDS, "ktcrypt0", &v);
    uint8_t *data = kmalloc(2048 * SECTOR_SIZE), *back = kmalloc(2048 * SECTOR_SIZE);
    bool buffers = data != NULL && back != NULL;
    if (made == 0 && v != NULL && buffers)
        cached_once_body(ktest_ctx, &v, data, back);
    /* Put back, whatever the body got to. */
    if (v != NULL)
        crypt_close(v);
    kfree(data);
    kfree(back);
    drop_disk();
    KCHECK_EQ(made, 0);
    KCHECK(buffers);
}

/* The volume's own read and write refuse ranges outside it (the sum
 * with the data offset must stay inside the partition). */
KTEST(crypt_volume_ops_refuse_ranges_outside_it)
{
    KCHECK_EQ(make_disk(NULL, CRYPT_MIN_SECTORS), 0);
    struct crypt_volume *v = NULL;
    KCHECK_EQ(crypt_create(disk, "root", "pw", ROUNDS, "ktcrypt0", &v), 0);
    if (v == NULL) {
        drop_disk();
        return;
    }
    struct block_device *dev = crypt_device(v);
    uint8_t *buffer = kzalloc(16 * SECTOR_SIZE);
    KCHECK(buffer != NULL);
    if (buffer != NULL) {
        KCHECK_EQ(dev->ops->read(dev, dev->sectors, 8, buffer), -EINVAL);
        KCHECK_EQ(dev->ops->read(dev, dev->sectors - 8, 16, buffer), -EINVAL);
        KCHECK_EQ(dev->ops->write(dev, dev->sectors, 8, buffer), -EINVAL);
        KCHECK_EQ(dev->ops->write(dev, UINT64_MAX - 7, 8, buffer), -EINVAL);
        KCHECK_EQ(dev->ops->read(dev, dev->sectors - 8, 8, buffer), 0);
        kfree(buffer);
    }
    KCHECK_EQ(crypt_close(v), 0);
    drop_disk();
}

/* Two opens of one device at the same moment: one volume, not two. */
struct opener {
    const char *device;
    struct crypt_volume *v;
    int result;
};

static int open_main(void *arg)
{
    struct opener *o = arg;
    o->result = crypt_open(disk, "root", "pw", o->device, &o->v);
    return 0;
}

KTEST(crypt_opens_at_once_make_one_volume)
{
    KCHECK_EQ(make_disk(NULL, CRYPT_MIN_SECTORS), 0);
    struct crypt_volume *v = NULL;
    KCHECK_EQ(crypt_create(disk, "root", "pw", ROUNDS, "ktcrypt0", &v), 0);
    if (v != NULL)
        KCHECK_EQ(crypt_close(v), 0);
    for (int round = 0; round < 8 && !ktest_ctx->failed; round++) {
        struct opener o[2] = { { "ktcrypt0", NULL, 1 }, { "ktcrypt1", NULL, 1 } };
        struct thread *t[2];
        for (int i = 0; i < 2; i++)
            t[i] = thread_create("ktcrypt open", open_main, &o[i]);
        for (int i = 0; i < 2; i++)
            if (t[i] != NULL)
                thread_join(t[i]);
        KCHECK(t[0] != NULL && t[1] != NULL);
        int opened = (o[0].result == 0) + (o[1].result == 0);
        int busy = (o[0].result == -EBUSY) + (o[1].result == -EBUSY);
        if (t[0] != NULL && t[1] != NULL && (opened != 1 || busy != 1))
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "round %d: opens said %d and %d", round,
                       o[0].result, o[1].result);
        for (int i = 0; i < 2; i++)
            if (o[i].result == 0)
                KCHECK_EQ(crypt_close(o[i].v), 0);
        KCHECK(!block_in_use(disk));    /* no user left behind by the loser */
    }
    drop_disk();
}

/* A header whose sequence number is at its end opens, but takes no
 * change: counting on would wrap, and the new copy lose to the old. */
KTEST(crypt_header_at_its_last_sequence_takes_no_change)
{
    KCHECK_EQ(make_disk(NULL, CRYPT_MIN_SECTORS), 0);
    struct crypt_volume *v = NULL;
    KCHECK_EQ(crypt_create(disk, "root", "pw", ROUNDS, "ktcrypt0", &v), 0);
    if (v != NULL)
        KCHECK_EQ(crypt_close(v), 0);
    uint8_t *h = kmalloc(4096), *after = kmalloc(4096);
    KCHECK(h != NULL && after != NULL);
    if (h == NULL || after == NULL) {
        kfree(h);
        kfree(after);
        drop_disk();
        return;
    }
    KCHECK_EQ(block_read(disk, 0, 8, h), 0);
    put64(h + 16, UINT64_MAX);                          /* the sequence */
    KCHECK_EQ(put_header(h), 0);
    KCHECK_EQ(crypt_open(disk, "root", "pw", "ktcrypt0", &v), 0);
    if (v != NULL) {
        KCHECK_EQ(crypt_slot_set(v, "bob", "x", ROUNDS), -ERANGE);
        KCHECK(!crypt_slot_has(v, "bob"));
        KCHECK_EQ(crypt_set_ready(v), -ERANGE);
        KCHECK_EQ(crypt_close(v), 0);
    }
    KCHECK_EQ(block_read(disk, 0, 8, after), 0);
    KCHECK(memcmp(h, after, 4096) == 0);                /* untouched */
    KCHECK_EQ(block_read(disk, 8, 8, after), 0);
    KCHECK(memcmp(h, after, 4096) == 0);
    KCHECK_EQ(crypt_check(disk, "root", "pw"), 0);
    kfree(h);
    kfree(after);
    drop_disk();
}

/*
 * Writes the disk under a volume refuses for good are kept in the
 * VOLUME's cache now (its writes go past the disk's): closing would drop
 * them, so crypt_close says -EIO and leaves it open; a retry once the
 * disk works writes them, and then it closes - with the data on the disk.
 */
static int failing_write(struct block_device *dev, uint64_t lba, size_t count,
                         const void *buffer)
{
    (void)dev;
    (void)lba;
    (void)count;
    (void)buffer;
    return -EIO;
}

KTEST(crypt_close_keeps_a_volume_with_unwritten_data)
{
    KCHECK_EQ(make_disk(NULL, CRYPT_MIN_SECTORS), 0);
    struct crypt_volume *v = NULL;
    KCHECK_EQ(crypt_create(disk, "root", "pw", ROUNDS, "ktcrypt0", &v), 0);
    uint8_t *data = kmalloc(8 * SECTOR_SIZE), *back = kmalloc(8 * SECTOR_SIZE);
    KCHECK(data != NULL && back != NULL);
    if (v == NULL || data == NULL || back == NULL) {
        kfree(data);
        kfree(back);
        if (v != NULL)
            crypt_close(v);
        drop_disk();
        return;
    }
    struct block_device *dev = crypt_device(v);
    race_fill(data, 800, 8);
    KCHECK_EQ(block_write(dev, 800, 8, data), 0);
    saved_ops = disk->ops;
    cut_ops = *saved_ops;
    cut_ops.write = failing_write;
    disk->ops = &cut_ops;
    for (int i = 0; i < 5 && dev->failed_blocks == 0; i++)
        KCHECK_EQ(block_sync(dev), -EIO);
    KCHECK_EQ(dev->failed_blocks, 1);
    KCHECK(dev->read_only);
    KCHECK_EQ(crypt_close(v), -EIO);                    /* kept: still open */
    KCHECK(block_exists("ktcrypt0"));
    KCHECK_EQ(block_read(dev, 800, 8, back), 0);        /* and readable */
    KCHECK(memcmp(back, data, 8 * SECTOR_SIZE) == 0);
    disk->ops = saved_ops;
    saved_ops = NULL;
    KCHECK_EQ(block_retry_failed(dev), 0);
    KCHECK_EQ(dev->failed_blocks, 0);
    KCHECK_EQ(crypt_close(v), 0);
    KCHECK_EQ(crypt_open(disk, "root", "pw", "ktcrypt0", &v), 0);
    if (v != NULL) {
        memset(back, 0, 8 * SECTOR_SIZE);
        KCHECK_EQ(block_read(crypt_device(v), 800, 8, back), 0);
        KCHECK(memcmp(back, data, 8 * SECTOR_SIZE) == 0);
        KCHECK_EQ(crypt_close(v), 0);
    }
    kfree(data);
    kfree(back);
    drop_disk();
}

/*
 * A disk under a volume that refuses its cache flush (outside review of
 * src/block, BLOCK-01): crypt_close threw block_sync's result away and
 * said 0. Now it asks once more, then closes - the keys wiped, as the
 * person asked - and says CRYPT_CLOSED_UNFLUSHED, never a clean close;
 * the disk keeps the flush due, and it is sent once the disk takes it.
 */
static int flushes_refused;                 /* __atomic */

static int refusing_flush(struct block_device *dev)
{
    (void)dev;
    __atomic_add_fetch(&flushes_refused, 1, __ATOMIC_RELAXED);
    return -EIO;
}

static int working_flush(struct block_device *dev)
{
    (void)dev;
    return 0;
}

KTEST(crypt_close_says_when_the_disk_under_refused_its_flush)
{
    KCHECK_EQ(make_disk(NULL, CRYPT_MIN_SECTORS), 0);
    struct crypt_volume *v = NULL;
    KCHECK_EQ(crypt_create(disk, "root", "pw", ROUNDS, "ktcrypt0", &v), 0);
    uint8_t *data = kmalloc(8 * SECTOR_SIZE);
    KCHECK(data != NULL);
    if (v == NULL || data == NULL) {
        kfree(data);
        if (v != NULL)
            crypt_close(v);
        drop_disk();
        return;
    }
    saved_ops = disk->ops;
    cut_ops = *saved_ops;
    cut_ops.flush = refusing_flush;
    disk->ops = &cut_ops;
    race_fill(data, 900, 8);
    KCHECK_EQ(block_write(crypt_device(v), 900, 8, data), 0);
    __atomic_store_n(&flushes_refused, 0, __ATOMIC_RELAXED);
    KCHECK_EQ(crypt_close(v), CRYPT_CLOSED_UNFLUSHED);  /* closed, and said */
    v = NULL;
    KCHECK(!block_exists("ktcrypt0"));                  /* the keys are gone */
    KCHECK(__atomic_load_n(&flushes_refused, __ATOMIC_RELAXED) >= 2); /* asked again */
    KCHECK(disk->unflushed);                            /* still due */
    /* The disk takes flushes again: the one still due is sent. */
    cut_ops.flush = working_flush;
    KCHECK_EQ(block_sync(disk), 0);
    KCHECK(!disk->unflushed);
    disk->ops = saved_ops;
    saved_ops = NULL;
    /* The data did reach the disk: it opens and reads back. */
    KCHECK_EQ(crypt_open(disk, "root", "pw", "ktcrypt0", &v), 0);
    if (v != NULL) {
        uint8_t *back = kmalloc(8 * SECTOR_SIZE);
        KCHECK(back != NULL);
        if (back != NULL) {
            KCHECK_EQ(block_read(crypt_device(v), 900, 8, back), 0);
            KCHECK(memcmp(back, data, 8 * SECTOR_SIZE) == 0);
            kfree(back);
        }
        KCHECK_EQ(crypt_close(v), 0);                   /* a clean close: 0 */
    }
    kfree(data);
    drop_disk();
}

/* A typed recovery key that is refused leaves nothing of it in `out`. */
KTEST(crypt_recovery_normalize_wipes_what_it_refuses)
{
    char out[40];
    KCHECK(!crypt_recovery_normalize("ABCD", out, 0));
    memset(out, 'x', sizeof out);
    KCHECK(!crypt_recovery_normalize("ABCD-EFGH-JKMN-PQRS-TUVW-XYZ2-3456-789A-B", out,
                                     sizeof out));              /* 33 letters */
    bool wiped = true;
    for (size_t i = 0; i < sizeof out; i++)
        wiped = wiped && out[i] == 0;
    KCHECK(wiped);
    memset(out, 'x', sizeof out);
    KCHECK(!crypt_recovery_normalize("ABCD-EFGH-0000", out, sizeof out));    /* no 0 */
    wiped = true;
    for (size_t i = 0; i < sizeof out; i++)
        wiped = wiped && out[i] == 0;
    KCHECK(wiped);
    KCHECK(crypt_recovery_normalize("abcd-efgh-jkmn-pqrs-tuvw-xyz2-3456-789a", out,
                                    sizeof out));
    KCHECK_EQ(strcmp(out, "ABCDEFGHJKMNPQRSTUVWXYZ23456789A"), 0);
    KCHECK(!crypt_recovery_normalize("ABCDEFGHJKMNPQRSTUVWXYZ23456789A", out, 32));
}
