/*
 * ext4_journal.c - the journal (Linux calls it jbd2): how ext4 survives a
 * power cut in the middle of a change. See ext4_internal.h for the other
 * parts of the driver.
 *
 * Written from the public description of the format (the Linux kernel's
 * "ext4 Data Structures and Algorithms", chapter "Journal"); no code was
 * taken from Linux or e2fsprogs.
 *
 * WHY A JOURNAL
 * Creating one file changes several blocks: a bit in the inode bitmap, the
 * inode itself, an entry in the folder, the free counts in the group
 * descriptor and the superblock. The disk writes them one at a time, and
 * the power can go between any two: then the bitmap says "in use" for an
 * inode no folder names, or a folder names an inode the bitmap calls free
 * - and the next file created there overwrites it.
 *
 * So changes are collected in a TRANSACTION, in memory (struct
 * transaction: a copy of every metadata block changed). To COMMIT it:
 *   1. its blocks are written to the journal - a file set aside for this
 *      (inode 8), used as a circular log - after a DESCRIPTOR block that
 *      says where each belongs, and REVOKE blocks for blocks freed;
 *   2. the disk is synced (and the file data the new metadata points at,
 *      written earlier, reaches the disk with it: "ordered" data);
 *   3. a COMMIT block is written and synced: from now on the transaction
 *      counts. A crash before this point loses it whole; after it, the
 *      next mount REPLAYS it - copies its blocks in place again;
 *   4. only then are the blocks written in place (through the block
 *      cache, which writes them out in its own time).
 * The journal's space is reused once what it holds is in place
 * (CHECKPOINT: sync, then mark the journal empty in its superblock).
 *
 * A block written in place never comes before its commit, so the volume
 * on the disk is always either before or after a whole transaction, or
 * a journal away from it. Reads during a transaction see its copies
 * (ext4_meta_read) - nothing else does until it commits.
 *
 * FREED BLOCKS stay marked in use until the transaction that frees them
 * commits (ext4_tx_free_blocks): reused earlier, new data could land in a
 * block that the disk - if the power went before the commit - still says
 * belongs to the old file. And a freed METADATA block is REVOKED: an older
 * copy of it may still be in the journal, and replaying that over what
 * the block holds by then would destroy it.
 *
 * THE FORMAT (all numbers big-endian): every journal block that is not
 * plain data starts with the magic 0xC03B3998, a type and the
 * transaction's sequence number. The journal's own superblock (block 0)
 * says how long the log is, where its oldest transaction starts (0: the
 * journal is empty) and that transaction's number. A descriptor holds TAGS
 * (where the next block goes, flags); a data block that happens to start
 * with the magic is written with those four bytes zeroed and the tag's
 * ESCAPE flag set. With checksums (csum v3, what Linux uses on volumes
 * with metadata_csum) every descriptor, revoke and commit block ends with
 * a CRC-32C, and each tag carries one of its data block.
 *
 * REPLAY (at mount, if the journal is not empty) is four passes over the
 * log from its start: find the last transaction whose commit block is
 * there and right; collect every revoke; check every block that would be
 * written; copy the blocks of the committed transactions in place,
 * skipping revoked ones. Then the journal is marked empty. A committed
 * transaction that is damaged is never written in part: the ones before
 * it are, the journal is kept as found and the volume stays read-only
 * (see "REPLAY IN FOUR PASSES" below). Anything we don't understand in the
 * journal leaves the volume read-only.
 */
#include <stdint.h>
#include <stdbool.h>
#include "fs/ext4_internal.h"
#include "block/block.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/crc32.h"
#include "lib/klog.h"
#include "lib/format.h"

#define JBD2_MAGIC          0xC03B3998u
#define JT_DESCRIPTOR       1
#define JT_COMMIT           2
#define JT_SUPERBLOCK_V1    3
#define JT_SUPERBLOCK_V2    4
#define JT_REVOKE           5

/* The journal superblock. */
#define JSB_BLOCK_SIZE      0x0C
#define JSB_MAXLEN          0x10
#define JSB_FIRST           0x14
#define JSB_SEQUENCE        0x18
#define JSB_START           0x1C
#define JSB_COMPAT          0x24
#define JSB_INCOMPAT        0x28
#define JSB_RO_COMPAT       0x2C
#define JSB_UUID            0x30
#define JSB_CHECKSUM_TYPE   0x50
#define JSB_CHECKSUM        0xFC
#define JSB_SIZE            1024

#define JCOMPAT_CHECKSUM    0x01        /* old (v1) commit checksums */
#define JINCOMPAT_REVOKE    0x01
#define JINCOMPAT_64BIT     0x02
#define JINCOMPAT_ASYNC     0x04
#define JINCOMPAT_CSUM_V2   0x08
#define JINCOMPAT_CSUM_V3   0x10
#define JINCOMPAT_KNOWN     (JINCOMPAT_REVOKE | JINCOMPAT_64BIT | JINCOMPAT_ASYNC | \
                             JINCOMPAT_CSUM_V2 | JINCOMPAT_CSUM_V3)
#define JCSUM_CRC32C        4

#define TAG_ESCAPE          0x1
#define TAG_SAME_UUID       0x2
#define TAG_LAST            0x8

#define COMMIT_CHECKSUM     0x10        /* in the commit block */
#define COMMIT_SEC          0x30
#define COMMIT_NSEC         0x38
#define REVOKE_COUNT        0x0C        /* bytes used, header included */
#define REVOKE_HEADER       16

#define RUNS_MAX            4096        /* a journal in more pieces: refused */
#define TX_BUFFERS_MAX      2048        /* the most blocks one transaction holds */

/* ------------------------------------------------------ the log itself -- */

static bool csum_on(const struct journal *j)
{
    return j->csum_v2 || j->csum_v3;
}

/* Where journal block `lblk` is on the volume (0 if outside). */
static uint64_t journal_place(const struct journal *j, uint32_t lblk)
{
    uint32_t low = 0, high = j->run_count;
    while (low < high) {
        uint32_t mid = (low + high) / 2;
        const struct journal_run *r = &j->runs[mid];
        if (lblk < r->lblk)
            high = mid;
        else if (lblk >= r->lblk + r->count)
            low = mid + 1;
        else
            return r->pblk + (lblk - r->lblk);
    }
    return 0;
}

static int journal_read(struct volume *v, uint32_t lblk, void *buffer)
{
    uint64_t block = journal_place(&v->journal, lblk);
    if (block == 0)
        return -EIO;
    return ext4_read_blocks(v, block, 1, buffer);
}

static int journal_write(struct volume *v, uint32_t lblk, const void *buffer)
{
    uint64_t block = journal_place(&v->journal, lblk);
    if (block == 0 || block >= v->blocks_count)
        return -EIO;
    return block_write(v->dev, block * v->sectors_per_block, v->sectors_per_block, buffer);
}

/* The log block after `pos`, going round. */
static uint32_t log_next(const struct journal *j, uint32_t pos)
{
    return pos + 1 >= j->maxlen ? j->first : pos + 1;
}

/* A block's checksum, with checksums on: over the whole block, the
 * checksum field (at `at`) as zeros. */
static uint32_t block_csum(const struct journal *j, const uint8_t *b, uint32_t size, uint32_t at)
{
    static const uint8_t zeros[4];
    uint32_t c = crc32c_raw(j->seed, b, at);
    c = crc32c_raw(c, zeros, 4);
    return crc32c_raw(c, b + at + 4, size - at - 4);
}

/* A data block's checksum, for its tag: the sequence number, then the
 * block as it is in the log. */
static uint32_t data_csum(const struct journal *j, uint32_t sequence, const uint8_t *b,
                          uint32_t size)
{
    uint8_t seq[4];
    put_be32(seq, sequence);
    return crc32c_raw(crc32c_raw(j->seed, seq, 4), b, size);
}

/* How many bytes a tag takes (without the 16-byte UUID that may follow). */
static uint32_t tag_bytes(const struct journal *j)
{
    if (j->csum_v3)
        return 16;
    uint32_t size = 12;
    if (j->csum_v2)
        size += 2;
    return j->b64 ? size : size - 4;
}

static void header(uint8_t *b, uint32_t type, uint32_t sequence)
{
    put_be32(b, JBD2_MAGIC);
    put_be32(b + 4, type);
    put_be32(b + 8, sequence);
}

static int write_journal_superblock(struct volume *v)
{
    struct journal *j = &v->journal;
    if (csum_on(j)) {
        put_be32(j->jsb + JSB_CHECKSUM, 0);
        put_be32(j->jsb + JSB_CHECKSUM, crc32c_raw(~0u, j->jsb, JSB_SIZE));
    }
    return journal_write(v, 0, j->jsb);
}

/* --------------------------------------------------------------- replay -- */

/*
 * REPLAY IN FOUR PASSES, AND WHAT A DAMAGED TRANSACTION DOES
 *
 *   SCAN    finds the committed transactions: those whose commit block is
 *           there, with its sequence number and (with checksums) a right
 *           checksum. The first block that doesn't fit is the end of the
 *           log - normally where the power went before a commit.
 *   REVOKE  collects every revoke record of the committed transactions.
 *   VERIFY  checks every block that would be written, before any is: its
 *           checksum (with checksums on), and that its target is a block
 *           of the volume and not one of the journal's own. The first
 *           committed transaction with a bad block is DAMAGED.
 *   REPLAY  writes the transactions before the damaged one (all of them
 *           if none is), each whole, oldest first; revoked blocks skipped.
 *
 * Linux's jbd2 also fails the recovery on a bad data block, and ext4 then
 * refuses the mount. Here the transactions before the damaged one are
 * written and the volume is mounted read-only, its journal left exactly
 * as found (start, sequence) - so the damaged transaction, and those after
 * it, are still there for e2fsck or a later repair. Writing them first is
 * safe for whoever replays the journal next: a replay writes each logged
 * block's copy over its target, and copies only, never a computed result,
 * so writing the same transactions again gives the same blocks (replay is
 * idempotent, which is also why a replay cut by the power is simply
 * started again). Each transaction is written whole, so the volume is
 * never left in the middle of one that was meant to be atomic.
 *
 * Revoke records of every committed transaction count, those of the
 * damaged one and later included: a revoke says the block was freed, and
 * may hold file data by then; writing an older copy over it could destroy
 * that, which the complete replay would never do. Damage in a descriptor
 * or revoke block of a committed transaction (found as jbd2 does: a wrong
 * checksum followed by a right commit block no older than the last one;
 * an older one is stale log from before, the end) leaves the later
 * revokes unknown - then nothing is written at all.
 */

/* Revoked blocks while replaying: block -> the newest transaction that
 * revoked it (open addressing; 0 = empty slot, so blocks are stored + 1).
 * At most REVOKES_MAX different blocks (a table of at most 6 MiB): a
 * journal that revokes more is refused, not replayed in part. */
#define REVOKES_MAX         (1u << 18)

struct revoke_table {
    uint64_t *blocks;
    uint32_t *sequences;
    uint32_t size, used;
};

static uint32_t revoke_slot(const struct revoke_table *t, uint64_t block)
{
    uint64_t h = (block + 1) * 0x9E3779B97F4A7C15ull;
    return (uint32_t)(h >> 32) & (t->size - 1);
}

static int revoke_add(struct revoke_table *t, uint64_t block, uint32_t sequence)
{
    if (block == UINT64_MAX)
        return 0;                       /* can't be a block (and + 1 would be 0) */
    if (t->used * 2 >= t->size) {
        if (t->used >= REVOKES_MAX)
            return -E2BIG;
        struct revoke_table bigger = { .size = t->size ? t->size * 2 : 256 };
        bigger.blocks = kcalloc(bigger.size, sizeof *bigger.blocks);
        bigger.sequences = kcalloc(bigger.size, sizeof *bigger.sequences);
        if (bigger.blocks == NULL || bigger.sequences == NULL) {
            kfree(bigger.blocks);
            kfree(bigger.sequences);
            return -ENOMEM;
        }
        for (uint32_t i = 0; i < t->size; i++)
            if (t->blocks[i] != 0) {
                uint32_t s = revoke_slot(&bigger, t->blocks[i] - 1);
                while (bigger.blocks[s] != 0)
                    s = (s + 1) & (bigger.size - 1);
                bigger.blocks[s] = t->blocks[i];
                bigger.sequences[s] = t->sequences[i];
                bigger.used++;
            }
        kfree(t->blocks);
        kfree(t->sequences);
        *t = bigger;
    }
    uint32_t s = revoke_slot(t, block);
    while (t->blocks[s] != 0 && t->blocks[s] != block + 1)
        s = (s + 1) & (t->size - 1);
    if (t->blocks[s] == 0) {
        t->blocks[s] = block + 1;
        t->sequences[s] = sequence;
        t->used++;
    } else if ((int32_t)(sequence - t->sequences[s]) > 0) {
        t->sequences[s] = sequence;
    }
    return 0;
}

/* Is `block`, logged in transaction `sequence`, revoked by it or a later
 * one? (Sequence numbers wrap: compared as a difference.) */
static bool revoked(const struct revoke_table *t, uint64_t block, uint32_t sequence)
{
    if (t->size == 0 || block == UINT64_MAX)
        return false;
    uint32_t s = revoke_slot(t, block);
    while (t->blocks[s] != 0) {
        if (t->blocks[s] == block + 1)
            return (int32_t)(t->sequences[s] - sequence) >= 0;
        s = (s + 1) & (t->size - 1);
    }
    return false;
}

enum pass { PASS_SCAN, PASS_REVOKE, PASS_VERIFY, PASS_REPLAY };

struct replay {
    uint8_t *block, *data;
    uint32_t end;                       /* SCAN: the first sequence not committed */
    uint32_t good_end;                  /* VERIFY: the first not to be written */
    uint64_t last_time;                 /* SCAN: the last commit's time (seconds) */
    struct revoke_table revokes;
    struct journal_run *by_place;       /* the journal's runs, by volume block */
    uint32_t replayed, skipped;
    /* The first damaged committed transaction, if any. */
    bool damaged, structural;           /* structural: a descriptor or revoke block */
    uint32_t damaged_sequence;
    uint64_t damaged_block;             /* the block of the volume concerned */
};

/* Is volume block `block` one of the journal's own? (by_place is sorted.) */
static bool in_journal(const struct journal *j, const struct replay *r, uint64_t block)
{
    uint32_t low = 0, high = j->run_count;
    while (low < high) {
        uint32_t mid = (low + high) / 2;
        const struct journal_run *run = &r->by_place[mid];
        if (block < run->pblk)
            high = mid;
        else if (block - run->pblk >= run->count)
            low = mid + 1;
        else
            return true;
    }
    return false;
}

/* The runs sorted by where they are on the volume. Insertion sort: the
 * runs of a journal file are almost always in order already (one run, as
 * mke2fs makes it), and there are at most RUNS_MAX. */
static int sort_runs(const struct journal *j, struct replay *r)
{
    r->by_place = kmalloc((j->run_count ? j->run_count : 1) * sizeof *r->by_place);
    if (r->by_place == NULL)
        return -ENOMEM;
    for (uint32_t i = 0; i < j->run_count; i++) {
        struct journal_run run = j->runs[i];
        uint32_t k = i;
        while (k > 0 && r->by_place[k - 1].pblk > run.pblk) {
            r->by_place[k] = r->by_place[k - 1];
            k--;
        }
        r->by_place[k] = run;
    }
    return 0;
}

static void mark_damaged(struct replay *r, uint32_t sequence, uint64_t block, bool structural)
{
    r->damaged = true;
    r->structural = structural;
    r->damaged_sequence = sequence;
    r->damaged_block = block;
}

/*
 * One pass over the log from its start. SCAN finds where the committed
 * transactions end (r->end) and any damage in their descriptor and revoke
 * blocks; REVOKE and VERIFY stop at r->end, REPLAY at r->good_end. The log
 * is hostile input: every count is bounded by the block it is in, and the
 * whole walk by one lap of the log (`budget`).
 */
static int replay_pass(struct volume *v, enum pass pass, struct replay *r)
{
    struct journal *j = &v->journal;
    uint32_t bs = v->block_size;
    uint32_t tail = csum_on(j) ? 4 : 0;
    uint32_t pos = j->start, sequence = j->sequence;
    uint32_t stop = pass == PASS_REPLAY ? r->good_end : r->end;
    uint32_t budget = j->maxlen - j->first;     /* never more than once round */
    bool suspect = false;               /* SCAN: a block of this transaction is bad */
    uint64_t suspect_block = 0;
    if (pass == PASS_VERIFY)
        r->good_end = r->end;
    while (budget > 0) {
        if (pass != PASS_SCAN && sequence == stop)
            break;
        int err = journal_read(v, pos, r->block);
        if (err < 0)
            return pass == PASS_SCAN ? 0 : err;
        budget--;
        uint8_t *b = r->block;
        if (get_be32(b) != JBD2_MAGIC || get_be32(b + 8) != sequence) {
            if (pass != PASS_SCAN)
                return -EIO;            /* it was there for SCAN: the disk changed */
            break;
        }
        uint32_t type = get_be32(b + 4);
        if (type == JT_DESCRIPTOR || type == JT_REVOKE) {
            if (csum_on(j) && csum_wrong(block_csum(j, b, bs, bs - 4) == get_be32(b + bs - 4))) {
                /* After the end of the log this is normal: stale blocks
                 * of an older use of the journal. Inside a committed
                 * transaction it is damage. Which one, the commit block
                 * that follows (if any) says - see JT_COMMIT. */
                if (pass != PASS_SCAN)
                    return -EIO;
                if (!suspect)
                    suspect_block = journal_place(j, pos);
                suspect = true;
            }
        }
        if (type == JT_DESCRIPTOR) {
            uint32_t at = 12, size = tag_bytes(j);
            bool last = false;
            uint32_t data_pos = log_next(j, pos);
            while (!last && at + size <= bs - tail) {
                const uint8_t *t = b + at;
                uint64_t target = get_be32(t);
                uint32_t flags = j->csum_v3 ? get_be32(t + 4) : get_be16(t + 6);
                if (j->b64)
                    target |= (uint64_t)get_be32(t + 8) << 32;
                last = (flags & TAG_LAST) != 0;
                at += size + ((flags & TAG_SAME_UUID) ? 0 : 16);
                if (budget == 0)
                    return pass == PASS_SCAN ? 0 : -EIO;
                budget--;
                if ((pass == PASS_VERIFY || pass == PASS_REPLAY) &&
                    revoked(&r->revokes, target, sequence)) {
                    if (pass == PASS_REPLAY)
                        r->skipped++;
                } else if (pass == PASS_VERIFY || pass == PASS_REPLAY) {
                    err = journal_read(v, data_pos, r->data);
                    if (err < 0)
                        return err;
                    bool right = true;
                    if (j->csum_v3)
                        right = data_csum(j, sequence, r->data, bs) == get_be32(t + 12);
                    else if (j->csum_v2)
                        right = (data_csum(j, sequence, r->data, bs) & 0xFFFF) ==
                                get_be16(t + 4);
                    bool fits = target < v->blocks_count && !in_journal(j, r, target);
                    if (csum_wrong(right) || !fits) {
                        if (pass == PASS_REPLAY)
                            return -EIO;    /* VERIFY passed it: the disk changed */
                        mark_damaged(r, sequence, target, false);
                        r->good_end = sequence;
                        return 0;
                    }
                    if (pass == PASS_REPLAY) {
                        if (flags & TAG_ESCAPE)
                            put_be32(r->data, JBD2_MAGIC);
                        err = block_write(v->dev, target * v->sectors_per_block,
                                          v->sectors_per_block, r->data);
                        if (err < 0)
                            return err;
                        r->replayed++;
                    }
                }
                data_pos = log_next(j, data_pos);
            }
            pos = data_pos;
        } else if (type == JT_REVOKE) {
            if (pass == PASS_REVOKE) {
                uint32_t used = get_be32(b + REVOKE_COUNT);
                uint32_t record = j->b64 ? 8 : 4;
                if (used > bs - tail)
                    used = bs - tail;
                for (uint32_t at = REVOKE_HEADER; at + record <= used; at += record) {
                    uint64_t block = j->b64 ? (uint64_t)get_be32(b + at) << 32 |
                                                  get_be32(b + at + 4)
                                            : get_be32(b + at);
                    err = revoke_add(&r->revokes, block, sequence);
                    if (err < 0)
                        return err;
                }
            }
            pos = log_next(j, pos);
        } else if (type == JT_COMMIT) {
            if (csum_on(j) &&
                csum_wrong(block_csum(j, b, bs, COMMIT_CHECKSUM) == get_be32(b + COMMIT_CHECKSUM))) {
                if (pass != PASS_SCAN)
                    return -EIO;
                break;                  /* a torn commit: not committed, the end */
            }
            if (pass == PASS_SCAN) {
                uint64_t time = (uint64_t)get_be32(b + COMMIT_SEC) << 32 |
                                get_be32(b + COMMIT_SEC + 4);
                if (suspect) {
                    /* Committed after the last one: this transaction was
                     * written whole and is damaged now. Older: stale. */
                    if (time >= r->last_time)
                        mark_damaged(r, sequence, suspect_block, true);
                    break;
                }
                r->last_time = time;
                r->end = sequence + 1;
            }
            sequence++;
            pos = log_next(j, pos);
        } else {
            if (pass != PASS_SCAN)
                return -EIO;
            break;
        }
    }
    return 0;
}

/*
 * Replay the journal (see above). 0 with *kept false: replayed whole, the
 * journal empty. 0 with *kept true: a committed transaction is damaged;
 * the ones before it were written, the journal is as it was and
 * why_read_only says what happened. < 0: an error (-E2BIG: too many
 * revoked blocks); the journal is as it was. *wrote: blocks were written
 * (the volume must be read again).
 */
static int replay(struct volume *v, bool *kept, bool *wrote)
{
    struct journal *j = &v->journal;
    struct replay r = { .end = j->sequence, .good_end = j->sequence };
    *kept = false;
    *wrote = false;
    r.block = kmalloc(v->block_size);
    r.data = kmalloc(v->block_size);
    int err = r.block == NULL || r.data == NULL ? -ENOMEM : sort_runs(j, &r);
    if (err == 0)
        err = replay_pass(v, PASS_SCAN, &r);
    /* Damage in a descriptor or revoke block: what the later transactions
     * revoke is unknown, so nothing is written. */
    bool verify = err == 0 && r.end != j->sequence && !(r.damaged && r.structural);
    if (verify)
        err = replay_pass(v, PASS_REVOKE, &r);
    if (verify && err == 0)
        err = replay_pass(v, PASS_VERIFY, &r);
    if (err == 0 && r.good_end != j->sequence) {
        err = replay_pass(v, PASS_REPLAY, &r);
        *wrote = r.replayed > 0;
    }
    if (err == 0)
        err = block_sync(v->dev);
    if (err == 0 && r.damaged) {
        /* Kept as found: start and sequence unchanged, nothing after the
         * damaged transaction written. */
        *kept = true;
        uint32_t n = r.damaged_sequence;
        if (r.good_end != j->sequence)
            ksnprintf(v->why_read_only, sizeof v->why_read_only,
                      "journal transaction %u is damaged (block %lu): replayed up to %u; "
                      "read-only - run a check", n, (unsigned long)r.damaged_block, n - 1);
        else
            ksnprintf(v->why_read_only, sizeof v->why_read_only,
                      "journal transaction %u is damaged (block %lu): nothing replayed; "
                      "read-only - run a check", n, (unsigned long)r.damaged_block);
        klog_fail("ext4: %s: %s (%u transaction(s) written, %u block(s); the journal is kept "
                  "for e2fsck)", v->dev->name, v->why_read_only, r.good_end - j->sequence,
                  r.replayed);
    } else if (err == 0) {
        klog_info("ext4: %s: journal replayed: %u transaction(s), %u block(s) written, %u "
                  "revoked", v->dev->name, r.end - j->sequence, r.replayed, r.skipped);
        /* Empty now - last, so that a power cut in the middle of the
         * replay leaves it all there to be replayed again. The next
         * transaction gets a number no block left in the log can have. */
        j->sequence = r.end + 1;
        j->start = 0;
        put_be32(j->jsb + JSB_START, 0);
        put_be32(j->jsb + JSB_SEQUENCE, j->sequence);
        err = write_journal_superblock(v);
        if (err == 0)
            err = block_sync(v->dev);
    }
    if (r.replayed > 0)
        *wrote = true;
    kfree(r.revokes.blocks);
    kfree(r.revokes.sequences);
    kfree(r.by_place);
    kfree(r.block);
    kfree(r.data);
    return err;
}

/* -------------------------------------------------------------- opening -- */

static void say_read_only(struct volume *v, const char *why)
{
    if (v->why_read_only[0] == '\0')
        strlcpy(v->why_read_only, why, sizeof v->why_read_only);
    klog_warn("ext4: %s: %s: read-only", v->dev->name, why);
}

/* The journal inode's blocks, as runs. */
static int map_journal(struct volume *v, uint32_t ino, uint32_t *blocks)
{
    struct journal *j = &v->journal;
    struct node *n;
    int err = ext4_node_get(v, ino, &n);
    if (err < 0)
        return err;
    uint64_t total = n->size / v->block_size;
    if (!is_file(n) || n->inline_data != NULL || total < 4 || total > UINT32_MAX)
        err = -EIO;
    uint32_t capacity = 0;
    for (uint64_t lblk = 0; err == 0 && lblk < total;) {
        struct mapping m;
        err = ext4_map_block(v, n, lblk, &m);
        if (err == 0 && m.zero)
            err = -EIO;                 /* a hole in the journal: damage */
        if (err < 0)
            break;
        uint64_t count = m.count < total - lblk ? m.count : total - lblk;
        if (j->run_count > 0) {
            struct journal_run *last = &j->runs[j->run_count - 1];
            if (last->pblk + last->count == m.physical) {
                last->count += (uint32_t)count;
                lblk += count;
                continue;
            }
        }
        if (j->run_count == RUNS_MAX) {
            err = -EIO;
            break;
        }
        if (j->run_count == capacity) {
            capacity = capacity ? capacity * 2 : 16;
            struct journal_run *runs = krealloc(j->runs, capacity * sizeof *runs);
            if (runs == NULL) {
                err = -ENOMEM;
                break;
            }
            j->runs = runs;
        }
        j->runs[j->run_count++] = (struct journal_run){ (uint32_t)lblk, (uint32_t)count,
                                                        m.physical };
        lblk += count;
    }
    ext4_node_put(v, n);
    *blocks = (uint32_t)total;
    return err;
}

int ext4_journal_open(struct volume *v, bool *replayed)
{
    struct journal *j = &v->journal;
    *replayed = false;
    uint32_t ino = get32(v->sb + SB_JOURNAL_INUM);
    if ((v->incompat & INCOMPAT_JOURNAL_DEV) || ino == 0) {
        say_read_only(v, "its journal is on another device");
        return 0;
    }
    uint32_t blocks = 0;
    int err = map_journal(v, ino, &blocks);
    if (err == 0) {
        j->jsb = kmalloc(v->block_size);
        err = j->jsb == NULL ? -ENOMEM : journal_read(v, 0, j->jsb);
    }
    if (err < 0) {
        say_read_only(v, "its journal can't be read (damaged?)");
        return 0;
    }
    uint8_t *s = j->jsb;
    uint32_t type = get_be32(s + 4);
    j->maxlen = get_be32(s + JSB_MAXLEN);
    j->first = get_be32(s + JSB_FIRST);
    j->sequence = get_be32(s + JSB_SEQUENCE);
    j->start = get_be32(s + JSB_START);
    bool v2 = type == JT_SUPERBLOCK_V2;
    j->compat = v2 ? get_be32(s + JSB_COMPAT) : 0;
    j->incompat = v2 ? get_be32(s + JSB_INCOMPAT) : 0;
    j->ro_compat = v2 ? get_be32(s + JSB_RO_COMPAT) : 0;
    memcpy(j->uuid, s + JSB_UUID, 16);
    j->csum_v3 = (j->incompat & JINCOMPAT_CSUM_V3) != 0;
    j->csum_v2 = !j->csum_v3 && (j->incompat & JINCOMPAT_CSUM_V2);
    j->b64 = (j->incompat & JINCOMPAT_64BIT) != 0;
    j->seed = crc32c_raw(~0u, j->uuid, 16);
    if (get_be32(s) != JBD2_MAGIC || (type != JT_SUPERBLOCK_V1 && !v2) ||
        get_be32(s + JSB_BLOCK_SIZE) != v->block_size || j->maxlen > blocks ||
        j->maxlen < 4 || j->first == 0 || j->first >= j->maxlen ||
        (j->start != 0 && (j->start < j->first || j->start >= j->maxlen))) {
        say_read_only(v, "its journal is damaged");
        return 0;
    }
    if (csum_on(j)) {
        /* The superblock's checksum is seeded with ~0, not the UUID. */
        uint8_t saved[4];
        memcpy(saved, s + JSB_CHECKSUM, 4);
        memset(s + JSB_CHECKSUM, 0, 4);
        bool right = crc32c_raw(~0u, s, JSB_SIZE) == get_be32(saved);
        memcpy(s + JSB_CHECKSUM, saved, 4);
        if (s[JSB_CHECKSUM_TYPE] != JCSUM_CRC32C || csum_wrong(right)) {
            say_read_only(v, "its journal's superblock is damaged (wrong checksum)");
            return 0;
        }
    }
    if ((j->incompat & ~(uint32_t)JINCOMPAT_KNOWN) || j->ro_compat != 0 ||
        (j->compat & ~(uint32_t)JCOMPAT_CHECKSUM)) {
        say_read_only(v, j->start != 0
                             ? "its journal uses features Kovalen doesn't know, so the last "
                               "changes Linux made can't be replayed"
                             : "its journal uses features Kovalen doesn't know");
        return 0;
    }
    if (j->start != 0 && (j->incompat & JINCOMPAT_ASYNC) && !csum_on(j)) {
        /* Async commit writes the commit block without waiting for the
         * rest; only block checksums (v2/v3) would show a transaction torn
         * by a power cut, and Kovalen doesn't check the old v1 commit
         * checksum. Not replayed rather than replayed unchecked. */
        say_read_only(v, "its journal commits without waiting and has no block checksums, so "
                         "Linux's last changes can't be checked and replayed");
        return 0;
    }
    if (j->start != 0) {
        if (v->dev->read_only) {
            say_read_only(v, "it was not unmounted cleanly, and replaying its journal needs "
                             "a disk that may be written; what is shown is from before "
                             "Linux's last changes");
            return 0;
        }
        bool kept, wrote;
        err = replay(v, &kept, &wrote);
        /* Blocks written: the volume must be read again, whatever came of
         * it. The journal is as it was unless it was replayed whole. */
        *replayed = wrote;
        if (err < 0) {
            say_read_only(v, err == -E2BIG ? "its journal revokes more blocks than Kovalen "
                                             "can keep track of while replaying it"
                                           : "its journal could not be replayed");
            return 0;
        }
        if (kept)
            return 0;                   /* why_read_only says why; "needs recovery" stays */
        *replayed = true;
        /* "Needs recovery" is done: off in the superblock too. */
        uint8_t *sb = kmalloc(SUPERBLOCK_SIZE);
        err = sb == NULL ? -ENOMEM
                         : block_read(v->dev, SUPERBLOCK_OFFSET / SECTOR_SIZE,
                                      SUPERBLOCK_SIZE / SECTOR_SIZE, sb);
        if (err == 0 && get16(sb + SB_MAGIC) == MAGIC) {
            put32(sb + SB_INCOMPAT, get32(sb + SB_INCOMPAT) & ~(uint32_t)INCOMPAT_RECOVER);
            if (get32(sb + SB_RO_COMPAT) & RO_COMPAT_METADATA_CSUM)
                put32(sb + SB_CHECKSUM, ext4_sb_csum(sb));
            err = block_write(v->dev, SUPERBLOCK_OFFSET / SECTOR_SIZE,
                              SUPERBLOCK_SIZE / SECTOR_SIZE, sb);
            if (err == 0)
                err = block_sync(v->dev);
        }
        kfree(sb);
        if (err < 0) {
            say_read_only(v, "its journal could not be replayed");
            return 0;
        }
    }
    j->present = true;
    return 0;
}

/*
 * Ready to write: the features Linux uses for this volume (checksums v3
 * with metadata_csum, 64-bit block numbers with 64bit, revoke records),
 * set while the journal is empty, as Linux does at mount.
 */
int ext4_journal_start(struct volume *v)
{
    struct journal *j = &v->journal;
    if (!j->present || j->start != 0)
        return -EIO;
    if (j->maxlen - j->first < 64)
        return -ENOSPC;                 /* too small to hold a transaction */
    j->compat = 0;
    j->incompat = JINCOMPAT_REVOKE | ((v->incompat & INCOMPAT_64BIT) ? JINCOMPAT_64BIT : 0) |
                  (v->csum ? JINCOMPAT_CSUM_V3 : 0);
    j->ro_compat = 0;
    j->csum_v3 = v->csum;
    j->csum_v2 = false;
    j->b64 = (j->incompat & JINCOMPAT_64BIT) != 0;
    if (j->sequence == 0)
        j->sequence = 1;
    j->head = j->first;
    uint8_t *s = j->jsb;
    put_be32(s + 4, JT_SUPERBLOCK_V2);
    put_be32(s + JSB_SEQUENCE, j->sequence);
    put_be32(s + JSB_START, 0);
    put_be32(s + JSB_COMPAT, j->compat);
    put_be32(s + JSB_INCOMPAT, j->incompat);
    put_be32(s + JSB_RO_COMPAT, 0);
    s[JSB_CHECKSUM_TYPE] = j->csum_v3 ? JCSUM_CRC32C : 0;

    struct transaction *tx = &v->tx;
    uint32_t log = j->maxlen - j->first;
    tx->limit = log / 4;
    if (tx->limit > TX_BUFFERS_MAX / 4)
        tx->limit = TX_BUFFERS_MAX / 4;
    return write_journal_superblock(v);
}

void ext4_journal_free(struct volume *v)
{
    struct transaction *tx = &v->tx;
    for (uint32_t i = 0; i < tx->count; i++)
        kfree(tx->buffers[i].data);
    kfree(tx->buffers);
    kfree(tx->slots);
    kfree(tx->revoked);
    kfree(tx->frees);
    memset(tx, 0, sizeof *tx);
    kfree(v->journal.runs);
    kfree(v->journal.jsb);
    v->journal.runs = NULL;
    v->journal.jsb = NULL;
}

/* -------------------------------------------------- the transaction -- */

static uint32_t slot_of(const struct transaction *tx, uint64_t block)
{
    uint64_t h = (block + 1) * 0x9E3779B97F4A7C15ull;
    return (uint32_t)(h >> 32) & (tx->slot_count - 1);
}

static struct tx_buffer *tx_find(struct transaction *tx, uint64_t block)
{
    if (tx->slot_count == 0)
        return NULL;
    for (uint32_t s = slot_of(tx, block); tx->slots[s] != 0; s = (s + 1) & (tx->slot_count - 1)) {
        struct tx_buffer *b = &tx->buffers[tx->slots[s] - 1];
        if (b->block == block)
            return b;
    }
    return NULL;
}

static int tx_index(struct transaction *tx)
{
    uint32_t size = 64;
    while (size < tx->capacity * 2)
        size *= 2;
    uint32_t *slots = kcalloc(size, sizeof *slots);
    if (slots == NULL)
        return -ENOMEM;
    kfree(tx->slots);
    tx->slots = slots;
    tx->slot_count = size;
    for (uint32_t i = 0; i < tx->count; i++) {
        uint32_t s = slot_of(tx, tx->buffers[i].block);
        while (slots[s] != 0)
            s = (s + 1) & (size - 1);
        slots[s] = i + 1;
    }
    return 0;
}

/* A new buffer for `block` in the transaction (not there yet), holding
 * `data` (one block, kmalloc'd: the transaction owns it from now on, or
 * it is freed here on failure). */
static int tx_add_data(struct volume *v, uint64_t block, uint8_t *data, struct tx_buffer **out)
{
    struct transaction *tx = &v->tx;
    int err = 0;
    if (v->failed)
        err = -EIO;
    else if (!v->writable || !v->journal.present)
        err = -EROFS;
    else if (tx->count >= TX_BUFFERS_MAX) {
        ext4_fail(v, "a change grew too big for the journal");
        err = -EIO;
    }
    if (err == 0 && tx->count == tx->capacity) {
        uint32_t capacity = tx->capacity ? tx->capacity * 2 : 64;
        struct tx_buffer *buffers = krealloc(tx->buffers, capacity * sizeof *buffers);
        if (buffers == NULL) {
            err = -ENOMEM;
        } else {
            tx->buffers = buffers;
            tx->capacity = capacity;
        }
    }
    if (err == 0 && tx->slot_count < tx->capacity * 2 && tx_index(tx) < 0)
        err = -ENOMEM;
    if (err < 0) {
        kfree(data);
        return err;
    }
    struct tx_buffer *b = &tx->buffers[tx->count];
    b->block = block;
    b->data = data;
    uint32_t s = slot_of(tx, block);
    while (tx->slots[s] != 0)
        s = (s + 1) & (tx->slot_count - 1);
    tx->slots[s] = ++tx->count;
    *out = b;
    return 0;
}

static int tx_add(struct volume *v, uint64_t block, struct tx_buffer **out)
{
    uint8_t *data = kmalloc(v->block_size);
    if (data == NULL)
        return -ENOMEM;
    return tx_add_data(v, block, data, out);
}

int ext4_meta_read(struct volume *v, uint64_t block, void *out)
{
    struct tx_buffer *b = tx_find(&v->tx, block);
    if (b != NULL && b->data != NULL) {
        memcpy(out, b->data, v->block_size);
        return 0;
    }
    return ext4_read_blocks(v, block, 1, out);
}

int ext4_meta_write(struct volume *v, uint64_t block, uint8_t **out)
{
    if (block >= v->blocks_count)
        return -EIO;
    struct tx_buffer *b = tx_find(&v->tx, block);
    if (b != NULL && b->data != NULL) {
        *out = b->data;
        return 0;
    }
    if (b != NULL)
        return -EIO;                    /* freed in this transaction: a bug or damage */
    /* Read first, then join the transaction: a block that can't be read
     * never enters it, so there is nothing to undo (the old undo rebuilt
     * the index and, when that failed for memory, left a slot pointing at
     * the freed buffer: audit 9, K1006). */
    if (v->failed)
        return -EIO;
    if (!v->writable || !v->journal.present)
        return -EROFS;
    uint8_t *data = kmalloc(v->block_size);
    if (data == NULL)
        return -ENOMEM;
    int err = ext4_read_blocks(v, block, 1, data);
    if (err < 0) {
        kfree(data);
        return err;
    }
    err = tx_add_data(v, block, data, &b);
    if (err < 0)
        return err;
    *out = b->data;
    return 0;
}

int ext4_meta_fresh(struct volume *v, uint64_t block, uint8_t **out)
{
    if (block >= v->blocks_count)
        return -EIO;
    struct tx_buffer *b = tx_find(&v->tx, block);
    if (b != NULL && b->data == NULL)
        return -EIO;
    if (b == NULL) {
        int err = tx_add(v, block, &b);
        if (err < 0)
            return err;
    }
    memset(b->data, 0, v->block_size);
    *out = b->data;
    return 0;
}

/* A metadata block was freed: its copy leaves the transaction, and a
 * revoke record keeps older copies in the journal from being replayed. */
void ext4_meta_freed(struct volume *v, uint64_t block)
{
    struct transaction *tx = &v->tx;
    struct tx_buffer *b = tx_find(tx, block);
    if (b != NULL && b->data != NULL) {
        kfree(b->data);
        b->data = NULL;                 /* stays in the index: never written */
    }
    if (tx->revoked_count == tx->revoked_capacity) {
        uint32_t capacity = tx->revoked_capacity ? tx->revoked_capacity * 2 : 64;
        uint64_t *list = krealloc(tx->revoked, capacity * sizeof *list);
        if (list == NULL) {
            ext4_fail(v, "out of memory for the journal's revoke records");
            return;
        }
        tx->revoked = list;
        tx->revoked_capacity = capacity;
    }
    tx->revoked[tx->revoked_count++] = block;
}

int ext4_tx_free_blocks(struct volume *v, uint64_t start, uint64_t count)
{
    struct transaction *tx = &v->tx;
    if (tx->free_count > 0) {
        struct block_range *last = &tx->frees[tx->free_count - 1];
        if (last->start + last->count == start) {
            last->count += count;
            tx->freed_blocks += count;
            return 0;
        }
    }
    if (tx->free_count == tx->free_capacity) {
        uint32_t capacity = tx->free_capacity ? tx->free_capacity * 2 : 64;
        struct block_range *list = krealloc(tx->frees, capacity * sizeof *list);
        if (list == NULL)
            return -ENOMEM;
        tx->frees = list;
        tx->free_capacity = capacity;
    }
    tx->frees[tx->free_count++] = (struct block_range){ start, count };
    tx->freed_blocks += count;
    return 0;
}

bool ext4_tx_has_changes(const struct volume *v)
{
    const struct transaction *tx = &v->tx;
    return tx->count > 0 || tx->revoked_count > 0 || tx->free_count > 0 || v->sb_dirty;
}

int ext4_tx_room(struct volume *v, uint32_t blocks)
{
    if (v->failed)
        return -EIO;
    const struct transaction *tx = &v->tx;
    /* Each freed range may still touch a bitmap and a descriptor block
     * when it is given back at the commit. */
    uint64_t coming = (uint64_t)tx->count + 2ull * tx->free_count + tx->revoked_count / 64 +
                      blocks + 4;
    if (coming > tx->limit)
        return ext4_commit(v);
    return 0;
}

/* ------------------------------------------------------------ commit -- */

/* Blocks of log the transaction needs: revoke blocks, descriptors with
 * their data, the commit. */
static uint32_t log_blocks_needed(const struct volume *v, uint32_t live)
{
    const struct journal *j = &v->journal;
    uint32_t bs = v->block_size, tail = csum_on(j) ? 4 : 0;
    uint32_t per_desc = (bs - 12 - tail - 16) / tag_bytes(j);
    uint32_t per_revoke = (bs - REVOKE_HEADER - tail) / (j->b64 ? 8 : 4);
    uint32_t descs = (live + per_desc - 1) / per_desc;
    uint32_t revokes = (v->tx.revoked_count + per_revoke - 1) / per_revoke;
    return descs + live + revokes + 1;
}

static uint32_t log_free(const struct journal *j)
{
    uint32_t size = j->maxlen - j->first;
    if (j->start == 0)
        return size;
    uint32_t used = j->head >= j->start ? j->head - j->start : size - (j->start - j->head);
    return size - used - 1;
}

uint32_t ext4_tx_max(const struct volume *v)
{
    const struct journal *j = &v->journal;
    uint32_t size = j->maxlen - j->first, most = TX_BUFFERS_MAX;
    /* With room for its descriptor blocks and the commit (an empty log
     * after a checkpoint). */
    while (most > 0 && log_blocks_needed(v, most) + 1 > size)
        most -= most > 64 ? 64 : most;
    return most;
}

int ext4_checkpoint(struct volume *v)
{
    struct journal *j = &v->journal;
    if (v->failed)
        return -EIO;
    if (!j->present || j->start == 0)
        return 0;
    int err = block_sync(v->dev);        /* everything committed, in place */
    if (err == 0) {
        put_be32(j->jsb + JSB_START, 0);
        put_be32(j->jsb + JSB_SEQUENCE, j->sequence);
        err = write_journal_superblock(v);
    }
    if (err == 0)
        err = block_sync(v->dev);
    if (err < 0) {
        ext4_fail(v, "writing to the disk failed");
        return -EIO;
    }
    j->start = 0;
    j->head = j->first;
    return 0;
}

/* Write the transaction's blocks to the log, then the commit block. */
static int write_log(struct volume *v)
{
    struct journal *j = &v->journal;
    struct transaction *tx = &v->tx;
    uint32_t bs = v->block_size, tail = csum_on(j) ? 4 : 0;
    uint32_t live = 0;
    for (uint32_t i = 0; i < tx->count; i++)
        if (tx->buffers[i].data != NULL)
            live++;
    uint32_t needed = log_blocks_needed(v, live);
    if (needed > log_free(j)) {
        int err = ext4_checkpoint(v);
        if (err < 0)
            return err;
    }
    if (needed > log_free(j))
        return -ENOSPC;
    uint8_t *b = kmalloc(bs), *copy = kmalloc(bs);
    if (b == NULL || copy == NULL) {
        kfree(b);
        kfree(copy);
        return -ENOMEM;
    }
    int err = 0;
    uint32_t sequence = j->sequence;
    if (j->start == 0) {
        /* The journal was empty: its superblock must say where this
         * transaction starts (synced with it, below). */
        j->start = j->head;
        put_be32(j->jsb + JSB_START, j->start);
        put_be32(j->jsb + JSB_SEQUENCE, sequence);
        err = write_journal_superblock(v);
    }
    uint32_t pos = j->head;

    /* Revoke records. */
    uint32_t record = j->b64 ? 8 : 4;
    for (uint32_t i = 0; err == 0 && i < tx->revoked_count;) {
        memset(b, 0, bs);
        header(b, JT_REVOKE, sequence);
        uint32_t at = REVOKE_HEADER;
        for (; i < tx->revoked_count && at + record <= bs - tail; i++, at += record) {
            uint64_t block = tx->revoked[i];
            if (j->b64) {
                put_be32(b + at, (uint32_t)(block >> 32));
                put_be32(b + at + 4, (uint32_t)block);
            } else {
                put_be32(b + at, (uint32_t)block);
            }
        }
        put_be32(b + REVOKE_COUNT, at);
        if (tail)
            put_be32(b + bs - 4, block_csum(j, b, bs, bs - 4));
        err = journal_write(v, pos, b);
        pos = log_next(j, pos);
    }

    /* Descriptors, each followed by the blocks its tags describe. */
    uint32_t size = tag_bytes(j);
    for (uint32_t i = 0; err == 0 && i < tx->count;) {
        memset(b, 0, bs);
        header(b, JT_DESCRIPTOR, sequence);
        uint32_t desc_pos = pos, at = 12, last_tag = 0;
        bool first = true;
        pos = log_next(j, pos);
        for (; err == 0 && i < tx->count; i++) {
            struct tx_buffer *buffer = &tx->buffers[i];
            if (buffer->data == NULL)
                continue;
            uint32_t room = size + (first ? 16 : 0);
            if (at + room > bs - tail)
                break;
            memcpy(copy, buffer->data, bs);
            uint32_t flags = first ? 0 : TAG_SAME_UUID;
            if (get_be32(copy) == JBD2_MAGIC) {
                memset(copy, 0, 4);
                flags |= TAG_ESCAPE;
            }
            uint8_t *t = b + at;
            put_be32(t, (uint32_t)buffer->block);
            if (j->csum_v3) {
                put_be32(t + 4, flags);
                put_be32(t + 8, (uint32_t)(buffer->block >> 32));
                put_be32(t + 12, data_csum(j, sequence, copy, bs));
            } else {
                put_be16(t + 6, (uint16_t)flags);
                if (j->b64)
                    put_be32(t + 8, (uint32_t)(buffer->block >> 32));
            }
            if (first)
                memcpy(t + size, j->uuid, 16);
            last_tag = at;
            at += room;
            first = false;
            err = journal_write(v, pos, copy);
            pos = log_next(j, pos);
        }
        if (first)
            break;                      /* nothing left (all freed) */
        uint8_t *t = b + last_tag;
        if (j->csum_v3)
            put_be32(t + 4, get_be32(t + 4) | TAG_LAST);
        else
            put_be16(t + 6, (uint16_t)(get_be16(t + 6) | TAG_LAST));
        if (tail)
            put_be32(b + bs - 4, block_csum(j, b, bs, bs - 4));
        if (err == 0)
            err = journal_write(v, desc_pos, b);
    }

    /* Everything so far - and the file data written before - on the
     * disk; then the commit block, on the disk. */
    if (err == 0)
        err = block_sync(v->dev);
    if (err == 0) {
        memset(b, 0, bs);
        header(b, JT_COMMIT, sequence);
        int64_t now;
        uint32_t ns;
        ext4_now(v, &now, &ns);
        put_be32(b + COMMIT_SEC, (uint32_t)((uint64_t)now >> 32));
        put_be32(b + COMMIT_SEC + 4, (uint32_t)now);
        put_be32(b + COMMIT_NSEC, ns);
        if (tail)
            put_be32(b + COMMIT_CHECKSUM, block_csum(j, b, bs, COMMIT_CHECKSUM));
        err = journal_write(v, pos, b);
        if (err == 0)
            err = block_sync(v->dev);
    }
    if (err == 0) {
        j->head = log_next(j, pos);
        j->sequence = sequence + 1;
    }
    kfree(b);
    kfree(copy);
    return err;
}

int ext4_commit(struct volume *v)
{
    if (v->failed)
        return -EIO;
    if (!v->writable || !ext4_tx_has_changes(v))
        return 0;
    struct transaction *tx = &v->tx;
    /* What it frees goes back into the bitmaps; then the descriptors and
     * the superblock, with every count, join it. */
    int err = ext4_apply_frees(v, tx->frees, tx->free_count);
    if (err == 0) {
        tx->free_count = 0;
        tx->freed_blocks = 0;
        err = ext4_store_groups(v);
    }
    uint8_t *sb_block = NULL;
    if (err == 0)
        err = ext4_meta_write(v, v->sb_block, &sb_block);
    if (err == 0) {
        int64_t now;
        uint32_t ns;
        ext4_now(v, &now, &ns);
        put32(v->sb + SB_WTIME, (uint32_t)now);
        v->sb[SB_WTIME_HI] = (uint8_t)(now >> 32);
        ext4_sb_update(v);
        memcpy(sb_block + v->sb_offset, v->sb, SUPERBLOCK_SIZE);
        v->sb_dirty = false;
        err = write_log(v);
    }
    if (err < 0) {
        ext4_fail(v, err == -ENOSPC ? "a change grew too big for the journal"
                                    : "writing the journal failed");
        return -EIO;
    }
    /* Committed: now in place, through the block cache. A failure here is
     * not fatal to the volume - the journal holds it all - but nothing
     * more may be written. */
    for (uint32_t i = 0; i < tx->count; i++) {
        struct tx_buffer *b = &tx->buffers[i];
        if (b->data != NULL && err == 0)
            err = block_write(v->dev, b->block * v->sectors_per_block, v->sectors_per_block,
                              b->data);
        kfree(b->data);
        b->data = NULL;
    }
    tx->count = 0;
    tx->revoked_count = 0;
    if (tx->slots != NULL)
        memset(tx->slots, 0, tx->slot_count * sizeof *tx->slots);
    if (err < 0) {
        ext4_fail(v, "writing to the disk failed");
        return -EIO;
    }
    return 0;
}
