/*
 * ext4_journal_test.c - tests for replaying the ext4 journal
 * (ext4_journal.c) from logs made by hand: what a replay writes, and what
 * it refuses, block by block.
 *
 * Each test formats a volume (ext4_format), puts a file of 8 blocks on it
 * and finds those blocks on the disk. Then it writes, straight into the
 * image, a journal holding four committed transactions that each give
 * some of those blocks new contents (as if Linux had logged them), marks
 * the volume "needs recovery" and mounts it. Afterwards the file's blocks
 * on the disk say exactly which transactions were written, whole or not
 * at all.
 *
 *   - all good: everything written, the journal emptied, writable;
 *   - a damaged data block (wrong checksum) in the middle transaction, a
 *     target outside the volume, or one inside the journal: the
 *     transactions before it written, nothing of it or after it, the
 *     journal kept exactly as found, the volume read-only and saying why;
 *   - damage in the first transaction: nothing written;
 *   - a damaged block that a later transaction revokes is no damage;
 *   - a descriptor block damaged inside a committed transaction (a right
 *     commit block after it, no older than the one before): nothing
 *     written; the same with an older commit (stale log): the end;
 *   - sequence numbers that wrap through 0;
 *   - the power cut after every write of the replay, and writes failing
 *     after each one: mounted again, the result is the complete replay.
 */
#include "test/ktest.h"
#include "test/ktest_disk.h"
#include "fs/vfs.h"
#include "fs/ext4.h"
#include "fs/ext4_internal.h"
#include "fs/storage.h"
#include "block/block.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/crc32.h"
#include "lib/errno.h"
#include "lib/kprintf.h"

#define MOUNT       "/tmp/ktext4j"
#define BYTES       (8ull * 1024 * 1024)
#define FILE_BLOCKS 8
#define TXS         4

#define JMAGIC      0xC03B3998u
#define J_DESC      1
#define J_COMMIT    2
#define J_REVOKE    5
#define JI_REVOKE   0x01
#define JI_64BIT    0x02
#define JI_CSUM_V3  0x10
#define TAG_SAME    0x2
#define TAG_LAST    0x8

static struct block_device *disk;

static void unmount_it(void);
static void drop_disk(void);

static int make_disk(const uint8_t *image)
{
    if (disk != NULL) {                 /* left by a check that failed */
        unmount_it();
        drop_disk();
    }
    disk = ramdisk_create("ktext4j", BYTES / SECTOR_SIZE);
    if (disk == NULL)
        return -ENOMEM;
    disk->ejected = true;               /* mounted by hand only, here */
    int err = image != NULL ? disk->ops->write(disk, 0, BYTES / SECTOR_SIZE, image) : 0;
    if (err == 0)
        err = block_register(disk);
    if (err == 0 && image == NULL)
        err = ext4_format(disk, "KtJournal");
    return err;
}

static void drop_disk(void)
{
    if (disk == NULL)
        return;
    if (block_unregister(disk) < 0 || powercut_detach(disk) < 0)
        return;                         /* still in use: kept (a leak), never freed */
    ramdisk_destroy(disk);
    disk = NULL;
}

static int mount_it(void)
{
    return storage_mount(disk, MOUNT, NULL);
}

static void unmount_it(void)
{
    storage_unmount(MOUNT);
    vfs_rmdir(MOUNT);
}

/* The disk below the cache (after a sync, unless the writes that failed
 * must stay unwritten). */
static uint8_t *snapshot_as(bool sync)
{
    uint8_t *image = kmalloc(BYTES);
    if (image == NULL)
        return NULL;
    if (sync)
        block_sync(disk);
    if (disk->ops->read(disk, 0, BYTES / SECTOR_SIZE, image) < 0) {
        kfree(image);
        return NULL;
    }
    return image;
}

static uint8_t *snapshot(void)
{
    return snapshot_as(true);
}

static void fill(uint8_t *b, uint32_t size, uint32_t seed)
{
    for (uint32_t i = 0; i < size; i++)
        b[i] = (uint8_t)(((i + 1) * 2654435761u ^ seed * 40503u) >> 13);
}

static int run_check(struct filesystem *fs, void *arg)
{
    return ext4_check(fs, arg);
}

/* ------------------------------------------------------------ the volume -- */

struct base {
    uint8_t *image;
    uint32_t bs;
    uint64_t blocks_count;
    uint64_t file[FILE_BLOCKS];         /* where the file's blocks are */
    uint64_t journal;                   /* the journal's first block   */
};

static uint32_t orig_seed(int i) { return 100u + (uint32_t)i; }
static uint32_t new_seed(int tx, int i) { return 200u + (uint32_t)tx * 10u + (uint32_t)i; }

/* A fresh volume with /target.bin (8 blocks of known contents), found. */
static int make_base(struct base *out)
{
    memset(out, 0, sizeof *out);
    int err = make_disk(NULL);
    if (err == 0)
        err = mount_it();
    if (err < 0) {
        drop_disk();
        return err;
    }
    uint32_t bs = 1024;
    uint8_t *data = kmalloc(FILE_BLOCKS * 4096);
    struct vfs_file *f = NULL;
    if (data == NULL)
        err = -ENOMEM;
    if (err == 0)
        err = vfs_open(MOUNT "/target.bin", FILE_WRITE | FILE_CREATE, &f);
    if (err == 0) {
        bs = volume_of(vfs_mounted_at(MOUNT))->block_size;
        for (int i = 0; i < FILE_BLOCKS; i++)
            fill(data + i * bs, bs, orig_seed(i));
        long n = vfs_write(f, data, FILE_BLOCKS * bs);
        vfs_close(f);
        err = n == (long)(FILE_BLOCKS * bs) ? vfs_sync_path(MOUNT) : -EIO;
    }
    unmount_it();
    if (err == 0) {
        out->image = snapshot();
        err = out->image == NULL ? -ENOMEM : 0;
    }
    drop_disk();
    if (err == 0) {
        out->bs = bs;
        out->blocks_count = BYTES / bs;
        /* The journal's map, as the superblock keeps a copy of it
         * (s_jnl_blocks: one extent, as ext4_format makes it). */
        uint32_t start;
        memcpy(&start, out->image + 1024 + 0x10C + 12 + 8, 4);
        out->journal = start;
        /* The file's blocks, by their contents. */
        uint8_t *want = data;
        for (int i = 0; i < FILE_BLOCKS && err == 0; i++) {
            fill(want, bs, orig_seed(i));
            out->file[i] = 0;
            for (uint64_t b = 1; b < out->blocks_count; b++)
                if (memcmp(out->image + b * bs, want, bs) == 0) {
                    out->file[i] = b;
                    break;
                }
            if (out->file[i] == 0)
                err = -ENOENT;
        }
    }
    kfree(data);
    if (err < 0) {
        kfree(out->image);
        out->image = NULL;
    }
    return err;
}

/* ------------------------------------------------- a journal, by hand -- */

struct jlog {
    uint8_t *image;
    const struct base *base;
    uint32_t bs, seed, pos, first, maxlen;
    bool csum;
    uint64_t time;
};

static uint8_t *jblock(struct jlog *l, uint32_t lblk)
{
    return l->image + (l->base->journal + lblk) * l->bs;
}

static uint32_t jnext(struct jlog *l)
{
    uint32_t p = l->pos;
    l->pos = l->pos + 1 >= l->maxlen ? l->first : l->pos + 1;
    return p;
}

static uint32_t bcsum(const struct jlog *l, const uint8_t *b, uint32_t at)
{
    static const uint8_t zeros[4];
    uint32_t c = crc32c_raw(l->seed, b, at);
    c = crc32c_raw(c, zeros, 4);
    return crc32c_raw(c, b + at + 4, l->bs - at - 4);
}

static uint32_t dcsum(const struct jlog *l, uint32_t seq, const uint8_t *b)
{
    uint8_t s[4];
    put_be32(s, seq);
    return crc32c_raw(crc32c_raw(l->seed, s, 4), b, l->bs);
}

static void jheader(uint8_t *b, uint32_t type, uint32_t seq)
{
    put_be32(b, JMAGIC);
    put_be32(b + 4, type);
    put_be32(b + 8, seq);
}

/* Start a journal on `image` (a copy of the base): its log from `first`,
 * the first transaction numbered `seq`, checksums v3 or none. */
static void jstart(struct jlog *l, uint8_t *image, const struct base *base, uint32_t seq,
                   bool csum)
{
    memset(l, 0, sizeof *l);
    l->image = image;
    l->base = base;
    l->bs = base->bs;
    l->csum = csum;
    l->time = 1700000000;
    uint8_t *jsb = jblock(l, 0);
    l->maxlen = get_be32(jsb + 0x10);
    l->first = get_be32(jsb + 0x14);
    l->pos = l->first;
    l->seed = crc32c_raw(~0u, jsb + 0x30, 16);
    put_be32(jsb + 0x18, seq);
    put_be32(jsb + 0x1C, l->first);
    put_be32(jsb + 0x28, JI_REVOKE | JI_64BIT | (csum ? JI_CSUM_V3 : 0));
    jsb[0x50] = csum ? 4 : 0;
    memset(jsb + 0xFC, 0, 4);
    if (csum)
        put_be32(jsb + 0xFC, crc32c_raw(~0u, jsb, 1024));
    /* "Needs recovery", with the superblock's checksum right. */
    uint8_t *sb = image + 1024;
    put32(sb + SB_INCOMPAT, get32(sb + SB_INCOMPAT) | INCOMPAT_RECOVER);
    put32(sb + SB_CHECKSUM, ext4_sb_csum(sb));
}

static void jrevoke(struct jlog *l, uint32_t seq, const uint64_t *blocks, uint32_t n)
{
    uint8_t *b = jblock(l, jnext(l));
    memset(b, 0, l->bs);
    jheader(b, J_REVOKE, seq);
    uint32_t at = 16;
    for (uint32_t i = 0; i < n; i++, at += 8) {
        put_be32(b + at, (uint32_t)(blocks[i] >> 32));
        put_be32(b + at + 4, (uint32_t)blocks[i]);
    }
    put_be32(b + 12, at);
    if (l->csum)
        put_be32(b + l->bs - 4, bcsum(l, b, l->bs - 4));
}

/* A descriptor and its blocks: datas[i] goes to targets[i]. Returns the
 * descriptor's place in the log. */
static uint32_t jdescriptor(struct jlog *l, uint32_t seq, const uint64_t *targets,
                            uint8_t *const *datas, uint32_t n)
{
    uint32_t desc = jnext(l);
    uint8_t *d = jblock(l, desc);
    memset(d, 0, l->bs);
    jheader(d, J_DESC, seq);
    uint32_t at = 12, size = l->csum ? 16 : 12;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *copy = jblock(l, jnext(l));
        memcpy(copy, datas[i], l->bs);
        uint32_t flags = (i > 0 ? TAG_SAME : 0) | (i + 1 == n ? TAG_LAST : 0);
        if (get_be32(copy) == JMAGIC) {
            memset(copy, 0, 4);
            flags |= 0x1;               /* escaped */
        }
        uint8_t *t = d + at;
        put_be32(t, (uint32_t)targets[i]);
        if (l->csum) {
            put_be32(t + 4, flags);
            put_be32(t + 8, (uint32_t)(targets[i] >> 32));
            put_be32(t + 12, dcsum(l, seq, copy));
        } else {
            put_be16(t + 6, (uint16_t)flags);
            put_be32(t + 8, (uint32_t)(targets[i] >> 32));
        }
        at += size;
        if (i == 0) {
            memcpy(d + at, jblock(l, 0) + 0x30, 16);
            at += 16;
        }
    }
    if (l->csum)
        put_be32(d + l->bs - 4, bcsum(l, d, l->bs - 4));
    return desc;
}

static void jcommit(struct jlog *l, uint32_t seq, uint64_t time)
{
    uint8_t *b = jblock(l, jnext(l));
    memset(b, 0, l->bs);
    jheader(b, J_COMMIT, seq);
    put_be32(b + 0x30, (uint32_t)(time >> 32));
    put_be32(b + 0x34, (uint32_t)time);
    if (l->csum)
        put_be32(b + 0x10, bcsum(l, b, 0x10));
}

/* ------------------------------------------------------------ scenarios -- */

enum damage {
    NONE,
    DATA_MIDDLE,            /* transaction 2: a data block's copy changed      */
    DATA_FIRST,             /* transaction 0: the same                         */
    TARGET_OUTSIDE,         /* transaction 1: a target past the volume's end   */
    TARGET_IN_JOURNAL,      /* transaction 1: a target in the journal itself   */
    DATA_REVOKED,           /* transaction 1 damaged, its block revoked by 2   */
    DESCRIPTOR,             /* transaction 2's descriptor damaged              */
    DESCRIPTOR_STALE,       /* the same, with an older commit time: stale      */
};

/* Which of the file's blocks each transaction writes. Transaction 3's
 * block starts with the journal's magic (written escaped). */
static const int tx_blocks[TXS][2] = { { 0, 1 }, { 2, 3 }, { 4, 5 }, { 6, -1 } };

static void new_data(uint8_t *b, uint32_t bs, int tx, int i)
{
    fill(b, bs, new_seed(tx, i));
    if (tx == 3)
        put_be32(b, JMAGIC);
}

/* The base image with four transactions in its journal, damaged as asked. */
static uint8_t *make_crashed(const struct base *base, enum damage damage, uint32_t seq0,
                             bool csum)
{
    uint8_t *image = kmalloc(BYTES);
    uint8_t *data[2] = { kmalloc(base->bs), kmalloc(base->bs) };
    if (image == NULL || data[0] == NULL || data[1] == NULL) {
        kfree(image);
        kfree(data[0]);
        kfree(data[1]);
        return NULL;
    }
    memcpy(image, base->image, BYTES);
    struct jlog l;
    jstart(&l, image, base, seq0, csum);
    for (int tx = 0; tx < TXS; tx++) {
        uint32_t seq = seq0 + (uint32_t)tx;
        uint64_t targets[2];
        uint32_t n = 0;
        for (int k = 0; k < 2; k++) {
            int i = tx_blocks[tx][k];
            if (i < 0)
                continue;
            new_data(data[n], base->bs, tx, i);
            targets[n++] = base->file[i];
        }
        if (tx == 1 && damage == TARGET_OUTSIDE)
            targets[1] = base->blocks_count + 7;
        if (tx == 1 && damage == TARGET_IN_JOURNAL)
            targets[1] = base->journal + 5;
        if (tx == 2 && damage == DATA_REVOKED)
            jrevoke(&l, seq, &base->file[3], 1);
        uint32_t desc = jdescriptor(&l, seq, targets, data, n);
        bool hit = (damage == DATA_MIDDLE && tx == 2) || (damage == DATA_FIRST && tx == 0) ||
                   (damage == DATA_REVOKED && tx == 1);
        if (hit)
            jblock(&l, desc + 2)[100] ^= 0x40;  /* the second block's copy */
        if ((damage == DESCRIPTOR || damage == DESCRIPTOR_STALE) && tx == 2)
            jblock(&l, desc)[40] ^= 0x01;
        uint64_t time = l.time + (uint64_t)tx;
        if (damage == DESCRIPTOR_STALE && tx == 2)
            time = l.time - 1000;
        jcommit(&l, seq, time);
    }
    kfree(data[0]);
    kfree(data[1]);
    return image;
}

/* How many transactions should be on the disk after the mount. */
struct outcome {
    int written;                        /* transactions 0 .. written-1     */
    int unwritten_block;                /* one file block left as it was, or -1 */
    bool kept;                          /* journal kept, read-only         */
};

/* The file's blocks in `image` are as `o` says. */
static bool blocks_as(const struct base *base, const uint8_t *image, struct outcome o)
{
    uint8_t *want = kmalloc(base->bs);
    if (want == NULL)
        return false;
    bool right = true;
    for (int i = 0; i < FILE_BLOCKS; i++) {
        int tx = -1;
        for (int t = 0; t < o.written; t++)
            if (tx_blocks[t][0] == i || tx_blocks[t][1] == i)
                tx = t;
        if (i == o.unwritten_block)
            tx = -1;
        if (tx < 0)
            fill(want, base->bs, orig_seed(i));
        else
            new_data(want, base->bs, tx, i);
        if (memcmp(image + base->file[i] * base->bs, want, base->bs) != 0)
            right = false;
    }
    kfree(want);
    return right;
}

/* Mount `crashed`; check the outcome; *out: the disk as it was left. */
static void mount_and_check(struct ktest_context *ktest_ctx, const struct base *base,
                            const uint8_t *crashed, struct outcome o, char *why,
                            size_t why_size, uint8_t **out)
{
    *out = NULL;
    KCHECK_EQ(make_disk(crashed), 0);
    KCHECK_EQ(mount_it(), 0);
    struct fs_info fsi;
    KCHECK_EQ(vfs_statfs(MOUNT, &fsi), 0);
    KCHECK_EQ(fsi.read_only, o.kept ? 1 : 0);
    strlcpy(why, ext4_why_read_only(vfs_mounted_at(MOUNT)), why_size);
    struct ext4_check_report r;
    KCHECK_EQ(vfs_with_filesystem(MOUNT, run_check, &r), 0);
    KCHECK_EQ(r.problems, 0);
    KCHECK_EQ(r.journal_pending, o.kept);
    unmount_it();
    uint8_t *left = snapshot();
    drop_disk();
    KCHECK(left != NULL);
    *out = left;
    KCHECK(blocks_as(base, left, o));
    const uint8_t *jsb = left + base->journal * base->bs;
    const uint8_t *was = crashed + base->journal * base->bs;
    uint32_t incompat;
    memcpy(&incompat, left + 1024 + SB_INCOMPAT, 4);
    if (o.kept) {
        /* As found: same start, same sequence, still "needs recovery"
         * - for e2fsck, or the next mount. */
        KCHECK_EQ(get_be32(jsb + 0x1C), get_be32(was + 0x1C));
        KCHECK_EQ(get_be32(jsb + 0x18), get_be32(was + 0x18));
        KCHECK(incompat & INCOMPAT_RECOVER);
    } else {
        KCHECK_EQ(get_be32(jsb + 0x1C), 0);
    }
}

static void scenario(struct ktest_context *ktest_ctx, const struct base *base,
                     enum damage damage, uint32_t seq0, bool csum, struct outcome o,
                     const char *why_has, const char *why_has_too)
{
    uint8_t *crashed = make_crashed(base, damage, seq0, csum);
    KCHECK(crashed != NULL);
    if (crashed == NULL)
        return;
    char why[160];
    uint8_t *left;
    mount_and_check(ktest_ctx, base, crashed, o, why, sizeof why, &left);
    if (why_has != NULL) {
        KCHECK(strstr(why, why_has) != NULL);
        if (strstr(why, why_has) == NULL)
            kprintf("    why_read_only: \"%s\" (wanted \"%s\")\n", why, why_has);
    }
    if (why_has_too != NULL)
        KCHECK(strstr(why, why_has_too) != NULL);
    if (o.kept && left != NULL) {
        /* Mounted again: the same, nothing more written, nothing lost. */
        uint8_t *again;
        mount_and_check(ktest_ctx, base, left, o, why, sizeof why, &again);
        kfree(again);
    }
    kfree(left);
    kfree(crashed);
}

KTEST(ext4_journal_replays_committed_transactions_whole)
{
    struct base base;
    KCHECK_EQ(make_base(&base), 0);
    if (base.image == NULL)
        return;
    struct outcome all = { TXS, -1, false };
    scenario(ktest_ctx, &base, NONE, 1, true, all, NULL, NULL);
    scenario(ktest_ctx, &base, NONE, 1, false, all, NULL, NULL);
    /* Numbers wrapping through 0 in the middle of the log. */
    scenario(ktest_ctx, &base, NONE, 0xFFFFFFFEu, true, all, NULL, NULL);
    /* A damaged block that a later transaction revokes is never written:
     * no damage. */
    struct outcome revoked = { TXS, 3, false };
    scenario(ktest_ctx, &base, DATA_REVOKED, 1, true, revoked, NULL, NULL);
    /* A descriptor with a wrong checksum but an older commit: stale log
     * from before, the end of this one. */
    struct outcome two = { 2, -1, false };
    scenario(ktest_ctx, &base, DESCRIPTOR_STALE, 1, true, two, NULL, NULL);
    kfree(base.image);
}

KTEST(ext4_journal_keeps_a_damaged_transaction_and_stays_read_only)
{
    struct base base;
    KCHECK_EQ(make_base(&base), 0);
    if (base.image == NULL)
        return;
    char b5[48], bout[48], bjournal[48];
    ksnprintf(b5, sizeof b5, "(block %lu)", (unsigned long)base.file[5]);
    ksnprintf(bout, sizeof bout, "(block %lu)", (unsigned long)(base.blocks_count + 7));
    ksnprintf(bjournal, sizeof bjournal, "(block %lu)", (unsigned long)(base.journal + 5));
    /* The middle one: 0 and 1 written, 2 and 3 not at all. */
    struct outcome two = { 2, -1, true };
    scenario(ktest_ctx, &base, DATA_MIDDLE, 1, true, two,
             "journal transaction 3 is damaged", "replayed up to 2");
    scenario(ktest_ctx, &base, DATA_MIDDLE, 1, true, two, b5, "run a check");
    scenario(ktest_ctx, &base, DATA_MIDDLE, 0xFFFFFFFEu, true, two,
             "journal transaction 0 is damaged", "replayed up to 4294967295");
    /* The first one: nothing written. */
    struct outcome none = { 0, -1, true };
    scenario(ktest_ctx, &base, DATA_FIRST, 1, true, none,
             "journal transaction 1 is damaged", "nothing replayed");
    /* A target outside the volume, with and without checksums. */
    struct outcome one = { 1, -1, true };
    scenario(ktest_ctx, &base, TARGET_OUTSIDE, 1, true, one, "transaction 2 is damaged", bout);
    scenario(ktest_ctx, &base, TARGET_OUTSIDE, 1, false, one, "transaction 2 is damaged", bout);
    /* A target in the journal itself. */
    scenario(ktest_ctx, &base, TARGET_IN_JOURNAL, 1, true, one, "transaction 2 is damaged",
             bjournal);
    /* A damaged descriptor inside the committed log: what later
     * transactions revoke is unknown, so nothing is written. */
    scenario(ktest_ctx, &base, DESCRIPTOR, 1, true, none, "journal transaction 3 is damaged",
             "nothing replayed");
    kfree(base.image);
}

/* ------------------------------------------------ cut during the replay -- */

/* Writes that fail (with an error the driver sees) after a budget. */
static const struct block_ops *failing_inner;
static struct block_ops failing_ops;
static uint32_t failing_left;

static int failing_write(struct block_device *dev, uint64_t lba, size_t count,
                         const void *buffer)
{
    if (failing_left == 0)
        return -EIO;
    failing_left--;
    return failing_inner->write(dev, lba, count, buffer);
}

KTEST(ext4_journal_replay_cut_at_every_write_is_replayed_again)
{
    struct base base;
    KCHECK_EQ(make_base(&base), 0);
    if (base.image == NULL)
        return;
    uint8_t *crashed = make_crashed(&base, NONE, 1, true);
    KCHECK(crashed != NULL);
    struct outcome all = { TXS, -1, false };
    char why[160];
    /* How much a whole mount writes. */
    uint64_t total = 0;
    if (crashed != NULL && make_disk(crashed) == 0 && powercut_attach(disk) == 0) {
        powercut_arm(UINT64_MAX);
        if (mount_it() == 0)
            unmount_it();
        block_sync(disk);
        total = powercut_written();
    }
    drop_disk();
    KCHECK(total > 0);
    uint32_t spb = base.bs / SECTOR_SIZE;
    uint32_t cuts = 0;
    /* The power goes after every block written. */
    for (uint64_t budget = 0; budget <= total && !ktest_ctx->failed; budget += spb) {
        KCHECK_EQ(make_disk(crashed), 0);
        KCHECK_EQ(powercut_attach(disk), 0);
        powercut_arm(budget);
        if (mount_it() == 0)
            unmount_it();
        uint8_t *left = snapshot();
        drop_disk();
        KCHECK(left != NULL);
        if (left == NULL)
            break;
        uint8_t *after;
        mount_and_check(ktest_ctx, &base, left, all, why, sizeof why, &after);
        kfree(after);
        kfree(left);
        cuts++;
    }
    /* The writes fail - the driver sees it - after every count. */
    uint32_t fails = 0;
    for (uint32_t n = 0; n <= total / spb && !ktest_ctx->failed; n++) {
        KCHECK_EQ(make_disk(crashed), 0);
        failing_inner = disk->ops;
        failing_ops = *disk->ops;
        failing_ops.write = failing_write;
        failing_left = n;
        disk->ops = &failing_ops;
        if (mount_it() == 0)
            unmount_it();
        else
            vfs_rmdir(MOUNT);
        disk->ops = failing_inner;
        uint8_t *left = snapshot_as(false);    /* what failed stays unwritten */
        drop_disk();
        KCHECK(left != NULL);
        if (left == NULL)
            break;
        uint8_t *after;
        mount_and_check(ktest_ctx, &base, left, all, why, sizeof why, &after);
        kfree(after);
        kfree(left);
        fails++;
    }
    kprintf("    %u power cuts and %u failing-write counts, each replayed whole after\n", cuts,
            fails);
    KCHECK(cuts >= 8);
    kfree(crashed);
    kfree(base.image);
}

/* ------------------------------- K1000: a replay that rewrites the shape -- */

/* The base image with one committed transaction that logs the block
 * holding the superblock: as it is (`inode_size` 0), or with another
 * inode size (its checksum right: a superblock take_superblock accepts). */
static uint8_t *crashed_with_superblock(const struct base *base, uint16_t inode_size)
{
    uint8_t *image = kmalloc(BYTES);
    uint8_t *data = kmalloc(base->bs);
    if (image == NULL || data == NULL) {
        kfree(image);
        kfree(data);
        return NULL;
    }
    memcpy(image, base->image, BYTES);
    struct jlog l;
    jstart(&l, image, base, 1, true);
    uint64_t target = 1024 / base->bs;
    memcpy(data, image + target * base->bs, base->bs);
    if (inode_size != 0) {
        uint8_t *sb = data + 1024 % base->bs;
        put16(sb + SB_INODE_SIZE, inode_size);
        put32(sb + SB_CHECKSUM, ext4_sb_csum(sb));
    }
    uint8_t *datas[1] = { data };
    jdescriptor(&l, 1, &target, datas, 1);
    jcommit(&l, 1, l.time);
    kfree(data);
    return image;
}

/*
 * Review 1 A: the journal's replay may write any superblock that passes
 * the checks; the volume was then read again with its numbers while the
 * buffers sized by the first ones stayed - a larger inode or block size
 * overflowed them on the heap. A replayed superblock must keep the shape
 * now (block, inode and descriptor sizes, the journal inode): one that
 * changes it is damage, and the volume isn't mounted. Replaying the
 * superblock as it is (what Linux logs all the time) still mounts.
 */
KTEST(ext4_journal_replay_that_changes_the_inode_size_is_refused)
{
    struct base base;
    KCHECK_EQ(make_base(&base), 0);
    if (base.image == NULL)
        return;
    uint16_t inode_size = get16(base.image + 1024 + SB_INODE_SIZE);
    /* As it is: mounted, replayed. */
    uint8_t *same = crashed_with_superblock(&base, 0);
    KCHECK(same != NULL);
    if (same != NULL) {
        KCHECK_EQ(make_disk(same), 0);
        KCHECK_EQ(mount_it(), 0);
        unmount_it();
        drop_disk();
        kfree(same);
    }
    /* Twice the inode size (still no more than a block): refused. */
    uint16_t bigger = (uint16_t)(inode_size * 2 <= base.bs ? inode_size * 2 : inode_size / 2);
    uint8_t *other = crashed_with_superblock(&base, bigger);
    KCHECK(other != NULL);
    if (other != NULL) {
        KCHECK_EQ(make_disk(other), 0);
        int err = mount_it();
        KCHECK(err < 0);
        if (err == 0)
            unmount_it();
        drop_disk();
        kfree(other);
    }
    kfree(base.image);
}
