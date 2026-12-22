/*
 * random_seed_test.c - the saved random seed (security/random_seed.h) and
 * the person's "fold in now" (lib/random.h random_fold_now, SYS_SECURITY's
 * SECURITY_RANDOM_FOLD), on a security store of the test's own: a RAM
 * file system at /tmp/ktseed with Kovalen/System in it, attached in place
 * of the real one and put back after.
 *
 * Each case of random_seed.h: a fresh seed (counted), one read before
 * (put back, or no ledger), one from a start that did not save, one from
 * another machine, a damaged one (refused and replaced, not used), none
 * at all (both files made), one the volume won't read (kept aside as
 * .damaged-N and replaced, K476), a read-only volume (nothing read, nothing
 * written), the saves (periodic and shutdown; refused before a load), and
 * a power cut between the ledger's write and the seed's; and (K472) the
 * machine's tie where the firmware names no machine: the disks' serials
 * and wired adapters' MACs, in any order, placeholders passed over, and
 * the hash of a machine the firmware does name unchanged.
 */
#include "test/ktest.h"
#include "security/random_seed.h"
#include "security/security.h"
#include "lib/random.h"
#include "lib/random_seed_file.h"
#include "proc/cred.h"
#include "proc/syscall_hwinfo.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "abi/security.h"
#include "abi/hwinfo.h"
#include "lib/blake2b.h"
#include "lib/kprintf.h"
#include "drivers/net/netdev.h"

#define TOP     "/tmp/ktseed"
#define STORE   TOP "/Kovalen/System"
#define SEED    STORE "/" RANDOM_SEED_FILE_NAME
#define LEDGER  STORE "/" RANDOM_SEED_LEDGER_NAME


static const uint8_t here[RANDOM_SEED_MACHINE] = { 'k', 't', 'e', 's', 't', 1, 2, 3 };
static const uint8_t elsewhere[RANDOM_SEED_MACHINE] = { 'o', 't', 'h', 'e', 'r', 9 };

struct fixture {
    struct filesystem *fs, *saved_fs;
    char *saved_mount, *saved_folder;
};

static bool setup(struct fixture *f)
{
    memset(f, 0, sizeof *f);
    f->saved_mount = kmalloc(2 * FILE_PATH_MAX);
    if (f->saved_mount == NULL)
        return false;
    f->saved_folder = f->saved_mount + FILE_PATH_MAX;
    security_store_test_get(&f->saved_fs, f->saved_mount, f->saved_folder);
    f->fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    if (f->fs == NULL || vfs_mkdir(TOP) < 0 || vfs_mount(TOP, f->fs) < 0) {
        kfree(f->saved_mount);
        return false;
    }
    vfs_mkdir(TOP "/Kovalen");
    vfs_mkdir(STORE);
    security_store_attach(f->fs, TOP, "Kovalen/System");
    random_seed_test_reset(here);
    return true;
}

static void teardown(struct ktest_context *ktest_ctx, struct fixture *f)
{
    f->fs->read_only = false;
    if (f->saved_fs != NULL)
        security_store_attach(f->saved_fs, f->saved_mount, f->saved_folder);
    else
        security_store_detach();
    random_seed_test_reset(NULL);
    int unmounted = vfs_unmount(TOP);
    for (int i = 0; i < 50 && unmounted == -EBUSY; i++) {
        thread_sleep_ms(100);
        unmounted = vfs_unmount(TOP);
    }
    KCHECK_EQ(unmounted, 0);
    vfs_rmdir(TOP);
    kfree(f->saved_mount);
}

/* A seed file as a writer would make it. */
static void put_seed(struct ktest_context *ktest_ctx, uint32_t origin, uint32_t flags,
                     uint64_t generation, const uint8_t *machine, uint8_t fill,
                     uint8_t bytes_out[RANDOM_SEED_FILE_SIZE])
{
    struct random_seed_record r;
    memset(&r, 0, sizeof r);
    r.origin = origin;
    r.flags = flags;
    r.generation = generation;
    memcpy(r.machine, machine, RANDOM_SEED_MACHINE);
    memset(r.nonce, fill ^ 0x5A, sizeof r.nonce);
    memset(r.seed, fill, sizeof r.seed);
    uint8_t bytes[RANDOM_SEED_FILE_SIZE];
    random_seed_encode(&r, bytes);
    KCHECK_EQ(security_store_write_kernel(SECURITY_REQUEST_REPLACE, RANDOM_SEED_FILE_NAME, bytes,
                                          sizeof bytes), 0);
    if (bytes_out != NULL)
        memcpy(bytes_out, bytes, sizeof bytes);
}

static void put_ledger(struct ktest_context *ktest_ctx, uint64_t consumed)
{
    struct random_seed_ledger l = { .consumed = consumed };
    uint8_t bytes[RANDOM_SEED_LEDGER_SIZE];
    random_seed_ledger_encode(&l, bytes);
    KCHECK_EQ(security_store_write_kernel(SECURITY_REQUEST_REPLACE, RANDOM_SEED_LEDGER_NAME, bytes,
                                          sizeof bytes), 0);
}

/* What is on the disk now. */
static bool read_seed(struct random_seed_record *r)
{
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(SEED, 4096, &data, &size) < 0)
        return false;
    bool ok = random_seed_parse(data, size, r) == RANDOM_SEED_PARSED;
    kfree(data);
    return ok;
}

static bool read_ledger(uint64_t *consumed)
{
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(LEDGER, 4096, &data, &size) < 0)
        return false;
    struct random_seed_ledger l;
    bool ok = random_seed_ledger_parse(data, size, &l) == RANDOM_SEED_PARSED;
    if (ok)
        *consumed = l.consumed;
    kfree(data);
    return ok;
}

static void stats(uint64_t *mixed, uint64_t *counted)
{
    struct random_stats st;
    random_get_stats(&st);
    *mixed = st.seeds_mixed;
    *counted = st.seeds_counted;
}

static uint32_t reported_state(void)
{
    struct hwinfo_random r;
    memset(&r, 0, sizeof r);
    random_seed_report(&r);
    return r.seed_state;
}

/* A fresh seed: from a clean shutdown, READY, this machine, newer than the
 * ledger. Counted; both files replaced before it was used; the new one a
 * "boot" seed of the next generation, not the old bytes. */
KTEST(random_seed_fresh_is_counted_and_replaced_first)
{
    struct fixture f;
    KCHECK(setup(&f));
    put_ledger(ktest_ctx, 3);
    uint8_t old[RANDOM_SEED_FILE_SIZE];
    put_seed(ktest_ctx, RANDOM_SEED_ORIGIN_SHUTDOWN, RANDOM_SEED_FLAG_READY, 5, here, 0xA1, old);
    uint64_t m0, c0, m1, c1;
    stats(&m0, &c0);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_COUNTED);
    stats(&m1, &c1);
    KCHECK_EQ(m1 - m0, 1);
    KCHECK_EQ(c1 - c0, 1);
    KCHECK_EQ(reported_state(), HWINFO_RANDOM_SEED_COUNTED);
    uint64_t consumed = 0;
    KCHECK(read_ledger(&consumed));
    KCHECK_EQ(consumed, 5);
    struct random_seed_record now;
    KCHECK(read_seed(&now));
    KCHECK_EQ(now.origin, RANDOM_SEED_ORIGIN_BOOT);
    KCHECK_EQ(now.generation, 6);
    KCHECK(memcmp(now.machine, here, sizeof here) == 0);
    uint8_t same[RANDOM_SEED_BYTES];
    memset(same, 0xA1, sizeof same);
    KCHECK(memcmp(now.seed, same, sizeof same) != 0);
    /* No temporary file is left behind. */
    struct file_info info;
    KCHECK_EQ(vfs_stat(SEED ".new", &info), -ENOENT);
    teardown(ktest_ctx, &f);
}

/* The same file read again - put back by hand, or a stick image copied:
 * mixed in, never counted. Without a ledger it can't be told new: the
 * same. */
KTEST(random_seed_read_before_is_mixed_not_counted)
{
    struct fixture f;
    KCHECK(setup(&f));
    put_ledger(ktest_ctx, 0);
    uint8_t old[RANDOM_SEED_FILE_SIZE];
    put_seed(ktest_ctx, RANDOM_SEED_ORIGIN_PERIODIC, RANDOM_SEED_FLAG_READY, 9, here, 0xB2, old);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_COUNTED);
    /* Put the old file back; a new start reads it. */
    KCHECK_EQ(security_store_write_kernel(SECURITY_REQUEST_REPLACE, RANDOM_SEED_FILE_NAME, old,
                                          sizeof old), 0);
    random_seed_test_reset(here);
    uint64_t m0, c0, m1, c1;
    stats(&m0, &c0);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_SEEN_BEFORE);
    stats(&m1, &c1);
    KCHECK_EQ(m1 - m0, 1);
    KCHECK_EQ(c1 - c0, 0);
    /* The ledger damaged (or gone): nothing says the seed is new. */
    random_seed_test_reset(here);
    KCHECK_EQ(security_store_write_kernel(SECURITY_REQUEST_REPLACE, RANDOM_SEED_LEDGER_NAME,
                                          "x", 1), 0);   /* damaged: as good as none */
    put_seed(ktest_ctx, RANDOM_SEED_ORIGIN_SHUTDOWN, RANDOM_SEED_FLAG_READY, 50, here, 0xB3, NULL);
    stats(&m0, &c0);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_SEEN_BEFORE);
    stats(&m1, &c1);
    KCHECK_EQ(c1 - c0, 0);
    uint64_t consumed = 0;
    KCHECK(read_ledger(&consumed));             /* made again */
    KCHECK_EQ(consumed, 50);
    teardown(ktest_ctx, &f);
}

/* Written at a start (the last one ended without a save), before READY,
 * or on another computer: mixed in, not counted. */
KTEST(random_seed_unclean_or_foreign_is_mixed_not_counted)
{
    struct fixture f;
    KCHECK(setup(&f));
    static const struct {
        uint32_t origin, flags;
        const uint8_t *machine;
        uint32_t state;
    } cases[] = {
        { RANDOM_SEED_ORIGIN_BOOT, RANDOM_SEED_FLAG_READY, here, HWINFO_RANDOM_SEED_NOT_CLEAN },
        { RANDOM_SEED_ORIGIN_SHUTDOWN, 0, here, HWINFO_RANDOM_SEED_NOT_CLEAN },
        { RANDOM_SEED_ORIGIN_SHUTDOWN, RANDOM_SEED_FLAG_READY, elsewhere,
          HWINFO_RANDOM_SEED_OTHER_MACHINE },
    };
    uint64_t generation = 100;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        random_seed_test_reset(here);
        put_ledger(ktest_ctx, generation);
        put_seed(ktest_ctx, cases[i].origin, cases[i].flags, generation + 1, cases[i].machine,
                 (uint8_t)(0xC0 + i), NULL);
        uint64_t m0, c0, m1, c1;
        stats(&m0, &c0);
        KCHECK_EQ(random_seed_load_now(), cases[i].state);
        stats(&m1, &c1);
        KCHECK_EQ(m1 - m0, 1);
        KCHECK_EQ(c1 - c0, 0);
        generation += 10;
    }
    teardown(ktest_ctx, &f);
}

/* A damaged file (one byte changed, cut short, another file's bytes):
 * refused, not used, and replaced by a good one. */
KTEST(random_seed_damaged_is_refused_and_replaced)
{
    struct fixture f;
    KCHECK(setup(&f));
    for (int kind = 0; kind < 3; kind++) {
        random_seed_test_reset(here);
        put_ledger(ktest_ctx, 7);
        uint8_t bytes[RANDOM_SEED_FILE_SIZE];
        put_seed(ktest_ctx, RANDOM_SEED_ORIGIN_SHUTDOWN, RANDOM_SEED_FLAG_READY, 8, here, 0xD4,
                 bytes);
        size_t size = sizeof bytes;
        if (kind == 0)
            bytes[100] ^= 0x01;                 /* a bit of the seed */
        else if (kind == 1)
            size = 90;                          /* a torn write */
        else
            memcpy(bytes, "KVRSUSED", 8);       /* the ledger's magic */
        KCHECK_EQ(security_store_write_kernel(SECURITY_REQUEST_REPLACE, RANDOM_SEED_FILE_NAME,
                                              bytes, size), 0);
        uint64_t m0, c0, m1, c1;
        stats(&m0, &c0);
        KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_DAMAGED);
        stats(&m1, &c1);
        KCHECK_EQ(m1 - m0, 0);                  /* never half used */
        KCHECK_EQ(c1 - c0, 0);
        struct random_seed_record now;
        KCHECK(read_seed(&now));
        KCHECK_EQ(now.origin, RANDOM_SEED_ORIGIN_BOOT);
        KCHECK_EQ(now.generation, 8);           /* the ledger's 7, plus one */
    }
    teardown(ktest_ctx, &f);
}

/* Holds `path` exactly these bytes? */
static bool holds(const char *path, const void *want, size_t size)
{
    void *data = NULL;
    size_t got = 0;
    if (vfs_read_whole(path, 4096, &data, &got) < 0)
        return false;
    bool same = got == size && memcmp(data, want, size) == 0;
    kfree(data);
    return same;
}

/* `path`'s bytes, exactly `size` of them, into out. */
static bool snapshot(const char *path, void *out, size_t size)
{
    void *data = NULL;
    size_t got = 0;
    if (vfs_read_whole(path, 4096, &data, &got) < 0)
        return false;
    bool ok = got == size;
    if (ok)
        memcpy(out, data, size);
    kfree(data);
    return ok;
}

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

/* A seed file the volume won't read (K476; the store's fault injection,
 * security_store_test_fail_reads): kept aside as random-seed.damaged-N,
 * byte for byte, its owner and mode kept, and a fresh seed written in its
 * place - so the saves work and the next start counts again (before, it
 * stayed and every start went without a seed). The same for the ledger
 * (the seed is then mixed in, not counted). An error that may pass is
 * tried again; one that lasts (no memory) leaves the file where it is.
 * Every place taken: it stays, no seed this start, nothing written. */
KTEST(random_seed_unreadable_is_kept_aside_and_replaced)
{
    struct fixture f;
    KCHECK(setup(&f));
    put_ledger(ktest_ctx, 30);
    uint8_t old[RANDOM_SEED_FILE_SIZE];
    put_seed(ktest_ctx, RANDOM_SEED_ORIGIN_SHUTDOWN, RANDOM_SEED_FLAG_READY, 31, here, 0x3C, old);
    struct file_info before, after;
    KCHECK_EQ(vfs_stat(SEED, &before), 0);
    uint64_t m0, c0, m1, c1;
    stats(&m0, &c0);
    security_store_test_fail_reads(RANDOM_SEED_FILE_NAME, -EIO, 1);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_UNREADABLE);
    security_store_test_fail_reads(NULL, 0, 0);
    stats(&m1, &c1);
    KCHECK_EQ(m1 - m0, 0);                      /* not used */
    KCHECK(holds(SEED ".damaged-1", old, sizeof old));
    KCHECK_EQ(vfs_stat(SEED ".damaged-1", &after), 0);
    KCHECK_EQ(after.mode, before.mode);
    KCHECK_EQ(after.uid, before.uid);
    KCHECK_EQ(after.gid, before.gid);
    struct random_seed_record now;
    KCHECK(read_seed(&now));                    /* a fresh one in its place */
    KCHECK_EQ(now.origin, RANDOM_SEED_ORIGIN_BOOT);
    KCHECK_EQ(now.generation, 31);              /* the ledger's 30, plus one */
    KCHECK_EQ(reported_state(), HWINFO_RANDOM_SEED_UNREADABLE);
    /* The saves work, and the next start counts the shutdown's seed. */
    KCHECK_EQ(random_seed_save_now(RANDOM_SEED_ORIGIN_SHUTDOWN), 0);
    KCHECK(read_seed(&now));
    KCHECK_EQ(now.generation, 32);
    random_seed_test_reset(here);
    stats(&m0, &c0);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_COUNTED);
    stats(&m1, &c1);
    KCHECK_EQ(c1 - c0, 1);

    /* The ledger: kept aside; the seed mixed in, not counted; a new
     * ledger written. The next one goes to .damaged-2 (none written over). */
    random_seed_test_reset(here);
    uint8_t ledger_old[RANDOM_SEED_LEDGER_SIZE];
    KCHECK(snapshot(LEDGER, ledger_old, sizeof ledger_old));
    security_store_test_fail_reads(RANDOM_SEED_LEDGER_NAME, -EIO, 1);
    stats(&m0, &c0);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_SEEN_BEFORE);
    security_store_test_fail_reads(NULL, 0, 0);
    stats(&m1, &c1);
    KCHECK_EQ(m1 - m0, 1);
    KCHECK_EQ(c1 - c0, 0);
    KCHECK(holds(LEDGER ".damaged-1", ledger_old, sizeof ledger_old));
    uint64_t consumed = 0;
    KCHECK(read_ledger(&consumed));
    KCHECK(consumed >= 33);
    random_seed_test_reset(here);
    uint8_t second[RANDOM_SEED_FILE_SIZE];
    KCHECK(snapshot(SEED, second, sizeof second));
    security_store_test_fail_reads(RANDOM_SEED_FILE_NAME, -EIO, 1);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_UNREADABLE);
    security_store_test_fail_reads(NULL, 0, 0);
    KCHECK(holds(SEED ".damaged-1", old, sizeof old));
    KCHECK(holds(SEED ".damaged-2", second, sizeof second));

    /* An error that may pass: tried again, the file used. */
    random_seed_test_reset(here);
    security_store_test_fail_reads(RANDOM_SEED_FILE_NAME, -EAGAIN, 2);
    stats(&m0, &c0);
    KCHECK(random_seed_load_now() != HWINFO_RANDOM_SEED_UNREADABLE);
    security_store_test_fail_reads(NULL, 0, 0);
    stats(&m1, &c1);
    KCHECK_EQ(m1 - m0, 1);
    KCHECK(!exists(SEED ".damaged-3"));
    /* One that lasts: left where it is, nothing written. */
    random_seed_test_reset(here);
    uint8_t kept[RANDOM_SEED_FILE_SIZE];
    KCHECK(snapshot(SEED, kept, sizeof kept));
    security_store_test_fail_reads(RANDOM_SEED_FILE_NAME, -ENOMEM, 100);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_UNREADABLE);
    security_store_test_fail_reads(NULL, 0, 0);
    KCHECK(holds(SEED, kept, sizeof kept));
    KCHECK(!exists(SEED ".damaged-3"));
    KCHECK_EQ(random_seed_save_now(RANDOM_SEED_ORIGIN_PERIODIC), -ESRCH);

    /* Every place taken: it stays, untouched, and no saves to it. */
    for (unsigned i = 3; i <= SECURITY_STORE_ASIDE_MAX; i++) {
        char name[48];
        ksnprintf(name, sizeof name, RANDOM_SEED_FILE_NAME ".damaged-%u", i);
        KCHECK_EQ(security_store_write_kernel(SECURITY_REQUEST_APPEND, name, "x", 1), 0);
    }
    random_seed_test_reset(here);
    security_store_test_fail_reads(RANDOM_SEED_FILE_NAME, -EIO, 1);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_UNREADABLE);
    security_store_test_fail_reads(NULL, 0, 0);
    KCHECK(holds(SEED, kept, sizeof kept));
    KCHECK_EQ(random_seed_save_now(RANDOM_SEED_ORIGIN_PERIODIC), -ESRCH);
    teardown(ktest_ctx, &f);
}

/* No seed yet (a first start on this volume): both files made; the
 * periodic and the shutdown saves follow with the next generations; the
 * next start counts the last one. */
KTEST(random_seed_missing_is_made_then_saved_and_counted_next_start)
{
    struct fixture f;
    KCHECK(setup(&f));
    KCHECK_EQ(random_seed_save_now(RANDOM_SEED_ORIGIN_PERIODIC), -ESRCH);  /* not loaded */
    KCHECK_EQ(random_seed_save_now(RANDOM_SEED_ORIGIN_BOOT), -EINVAL);
    uint64_t m0, c0, m1, c1;
    stats(&m0, &c0);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_NONE);
    stats(&m1, &c1);
    KCHECK_EQ(m1 - m0, 0);
    uint64_t consumed = 99;
    KCHECK(read_ledger(&consumed));
    KCHECK_EQ(consumed, 0);
    struct random_seed_record now;
    KCHECK(read_seed(&now));
    KCHECK_EQ(now.origin, RANDOM_SEED_ORIGIN_BOOT);
    KCHECK_EQ(now.generation, 1);

    KCHECK_EQ(random_seed_save_now(RANDOM_SEED_ORIGIN_PERIODIC), 0);
    KCHECK(read_seed(&now));
    KCHECK_EQ(now.origin, RANDOM_SEED_ORIGIN_PERIODIC);
    KCHECK_EQ(now.generation, 2);
    KCHECK(now.flags & RANDOM_SEED_FLAG_READY);
    KCHECK_EQ(random_seed_save_now(RANDOM_SEED_ORIGIN_SHUTDOWN), 0);
    KCHECK(read_seed(&now));
    KCHECK_EQ(now.origin, RANDOM_SEED_ORIGIN_SHUTDOWN);
    KCHECK_EQ(now.generation, 3);
    struct hwinfo_random r;
    memset(&r, 0, sizeof r);
    random_seed_report(&r);
    KCHECK_EQ(r.seed_saves, 2);
    KCHECK_EQ(r.seed_error, 0);
    KCHECK(r.seed_saved_ms > 0);

    /* The next start: the shutdown's seed, fresh - counted. */
    random_seed_test_reset(here);
    stats(&m0, &c0);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_COUNTED);
    stats(&m1, &c1);
    KCHECK_EQ(c1 - c0, 1);
    teardown(ktest_ctx, &f);
}

/* A power cut after the ledger was written but before the new seed: the
 * old seed is still there, marked as read - mixed in, not counted. */
KTEST(random_seed_cut_between_ledger_and_seed_is_not_counted_twice)
{
    struct fixture f;
    KCHECK(setup(&f));
    put_ledger(ktest_ctx, 20);                             /* what the cut left: */
    put_seed(ktest_ctx, RANDOM_SEED_ORIGIN_SHUTDOWN, RANDOM_SEED_FLAG_READY, 20, here, 0xE5, NULL);
    uint64_t m0, c0, m1, c1;
    stats(&m0, &c0);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_SEEN_BEFORE);
    stats(&m1, &c1);
    KCHECK_EQ(c1 - c0, 0);
    struct random_seed_record now;
    KCHECK(read_seed(&now));
    KCHECK_EQ(now.generation, 21);
    teardown(ktest_ctx, &f);
}

/* A system volume that takes no writes: nothing read, nothing written,
 * nothing mixed in; saves refused. Said once. */
KTEST(random_seed_read_only_volume_is_never_written)
{
    struct fixture f;
    KCHECK(setup(&f));
    put_ledger(ktest_ctx, 1);
    uint8_t before[RANDOM_SEED_FILE_SIZE];
    put_seed(ktest_ctx, RANDOM_SEED_ORIGIN_SHUTDOWN, RANDOM_SEED_FLAG_READY, 2, here, 0xF6, before);
    f.fs->read_only = true;
    uint64_t m0, c0, m1, c1;
    stats(&m0, &c0);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_READ_ONLY);
    KCHECK_EQ(random_seed_load_now(), HWINFO_RANDOM_SEED_READ_ONLY);
    stats(&m1, &c1);
    KCHECK_EQ(m1 - m0, 0);
    KCHECK_EQ(random_seed_save_now(RANDOM_SEED_ORIGIN_SHUTDOWN), -EROFS);
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole(SEED, 4096, &data, &size), 0);
    KCHECK_EQ(size, sizeof before);
    KCHECK(data != NULL && memcmp(data, before, sizeof before) == 0);   /* untouched */
    kfree(data);
    f.fs->read_only = false;
    teardown(ktest_ctx, &f);
}

/* "Fold in now": a reseed at once, at most once a second (-EAGAIN, and
 * nothing done); through SYS_SECURITY with its rules: arguments 0, an
 * agent refused. HWINFO_RANDOM counts it. */
KTEST(random_fold_now_reseeds_at_most_once_a_second)
{
    struct random_stats a, b;
    /* Wait out a fold another test (or a person) made just before. */
    int err;
    for (int i = 0; i < 30 && (err = random_fold_now()) == -EAGAIN; i++)
        thread_sleep_ms(100);
    KCHECK_EQ(err, 0);
    random_get_stats(&a);
    KCHECK_EQ(random_fold_now(), -EAGAIN);
    KCHECK_EQ(security_syscall(SECURITY_RANDOM_FOLD, 0, 0, 0, 0), -EAGAIN);
    random_get_stats(&b);
    KCHECK_EQ(b.folds, a.folds);
    KCHECK_EQ(b.reseeds, a.reseeds);
    KCHECK_EQ(security_syscall(SECURITY_RANDOM_FOLD, 1, 0, 0, 0), -EINVAL);
    KCHECK_EQ(security_syscall(SECURITY_RANDOM_FOLD, 0, 0, 0, 7), -EINVAL);
    thread_sleep_ms(RANDOM_FOLD_MIN_MS + 50);
    /* An agent's program, even of the person: refused (its lot refuses
     * it before the call is reached - agents_test.c; this is the call's
     * own check behind that). */
    struct cred saved = cred_set_current((struct cred){ 1000, 1000, 77 });
    KCHECK_EQ(security_syscall(SECURITY_RANDOM_FOLD, 0, 0, 0, 0), -EPERM);
    cred_set_current(saved);
    KCHECK_EQ(security_syscall(SECURITY_RANDOM_FOLD, 0, 0, 0, 0), 0);  /* root */
    random_get_stats(&b);
    KCHECK_EQ(b.folds, a.folds + 1);
    KCHECK(b.reseeds > a.reseeds);
    KCHECK(b.last_fold_ms > a.last_fold_ms);
}

/* HWINFO_RANDOM: versioned, counts that add up, the caps; an agent (or
 * another account) gets the kept answer, at most a second old. */
KTEST(random_hwinfo_reports_counts_and_coarsens_for_others)
{
    struct hwinfo_random *r = kmalloc(sizeof *r), *again = kmalloc(sizeof *again);
    KCHECK(r != NULL && again != NULL);
    if (r == NULL || again == NULL) {
        kfree(r);
        kfree(again);
        return;
    }
    KCHECK_EQ(hwinfo_fill(HWINFO_RANDOM, 0, true, r), 0);
    KCHECK_EQ(r->h.size, sizeof *r);
    KCHECK_EQ(r->h.version, 1);
    KCHECK(r->flags & HWINFO_RANDOM_READY);
    KCHECK(!(r->flags & HWINFO_RANDOM_COARSE));
    KCHECK_EQ(r->ready_bits, 256);
    KCHECK(r->credited_bits >= 256);
    KCHECK(r->ready_ms > 0);
    KCHECK_EQ(r->source_count, RANDOM_SOURCES);
    KCHECK_EQ(strcmp(r->sources[0].name, "keyboard"), 0);
    KCHECK_EQ(strcmp(r->sources[1].name, "pointer"), 0);
    KCHECK_EQ(r->sources[0].cap_bits_per_s, 4);
    KCHECK_EQ(r->sources[1].cap_bits_per_s, 8);
    for (uint32_t i = 0; i < r->source_count; i++) {
        uint64_t sum = 0;
        for (int v = 0; v < HWINFO_RANDOM_VERDICTS; v++)
            sum += r->sources[i].verdicts[v];
        KCHECK_EQ(sum, r->sources[i].events);
        KCHECK_EQ(r->sources[i].earned_eighths, r->sources[i].verdicts[0] * 2);
    }
    if (r->flags & HWINFO_RANDOM_CPU_COUNTED)
        KCHECK(r->cpu_source != HWINFO_RANDOM_CPU_NONE && r->cpu_bits > 0);
    /* An agent: the kept answer, marked so; events after it don't show
     * until it is a second old. */
    struct cred saved = cred_set_current((struct cred){ 1000, 1000, 77 });
    KCHECK_EQ(hwinfo_fill(HWINFO_RANDOM, 0, false, r), 0);
    for (int i = 0; i < 5; i++)
        random_note_event(RANDOM_SOURCE_KEYBOARD, 0x900 + (uint64_t)i);
    KCHECK_EQ(hwinfo_fill(HWINFO_RANDOM, 0, false, again), 0);
    cred_set_current(saved);
    KCHECK(r->flags & HWINFO_RANDOM_COARSE);
    KCHECK(again->flags & HWINFO_RANDOM_COARSE);
    uint64_t first = r->sources[0].events, second = again->sources[0].events;
    /* (The kept answer may have been made again between the two if the
     * second crossed its age: then it shows the five.) */
    KCHECK(second == first || second >= first + 5);
    KCHECK_EQ(hwinfo_fill(HWINFO_RANDOM, 0, true, again), 0);   /* root: exact */
    KCHECK(again->sources[0].events >= first + 5);
    kfree(r);
    kfree(again);
}

/* ------------------------------------------- the machine's tie (K472) -- */

static void names_checks(struct ktest_context *ktest_ctx, struct hwinfo_smbios *sm)
{
    /* As QEMU gives it: no UUID, no serial. */
    memset(sm, 0, sizeof *sm);
    strlcpy(sm->system_manufacturer, "QEMU", sizeof sm->system_manufacturer);
    strlcpy(sm->system_product, "Standard PC (Q35 + ICH9, 2009)", sizeof sm->system_product);
    KCHECK(!random_seed_test_names_machine(sm));
    static const char *const fillers[] = { "To Be Filled By O.E.M.", "Default string",
                                           "00000000", "XXXXXXXXXX", "System Serial Number",
                                           "0123456789", "Not Specified", " " };
    for (size_t i = 0; i < sizeof fillers / sizeof fillers[0]; i++) {
        strlcpy(sm->system_serial, fillers[i], sizeof sm->system_serial);
        strlcpy(sm->board_serial, fillers[i], sizeof sm->board_serial);
        KCHECK(!random_seed_test_names_machine(sm));
    }
    static const uint8_t template_uuid[16] = { 3, 0, 2, 0, 4, 0, 5, 0, 0, 6, 0, 7, 0, 8, 0, 9 };
    memcpy(sm->system_uuid, template_uuid, 16);
    KCHECK(!random_seed_test_names_machine(sm));
    memset(sm->system_uuid, 0xFF, 16);
    KCHECK(!random_seed_test_names_machine(sm));
    /* A serial of its own, or a UUID: named. */
    strlcpy(sm->board_serial, "PF2X7KQ1", sizeof sm->board_serial);
    KCHECK(random_seed_test_names_machine(sm));
    sm->board_serial[0] = '\0';
    sm->system_uuid[3] = 0x42;
    KCHECK(random_seed_test_names_machine(sm));
}

static void tie_checks(struct ktest_context *ktest_ctx, struct hwinfo_smbios *sm)
{
    names_checks(ktest_ctx, sm);
    if (ktest_ctx->failed)
        return;
    uint8_t a[32], b[32], c[32];
    /* Weak firmware: the disks' serials make the difference ... */
    memset(sm->system_uuid, 0, 16);
    static const char *const one[] = { "n:KTDISKAAAA" }, *const two[] = { "n:KTDISKBBBB" };
    static const char *const both[] = { "n:KTDISKBBBB", "s:QM00005" };
    static const char *const swapped[] = { "s:QM00005", "n:KTDISKBBBB" };
    random_seed_test_disks(one, 1);
    random_seed_test_machine_hash(sm, a);
    random_seed_test_disks(two, 1);
    random_seed_test_machine_hash(sm, b);
    KCHECK(memcmp(a, b, 32) != 0);
    /* ... and not the order they were found in. */
    random_seed_test_disks(both, 2);
    random_seed_test_machine_hash(sm, a);
    random_seed_test_disks(swapped, 2);
    random_seed_test_machine_hash(sm, b);
    KCHECK(memcmp(a, b, 32) == 0);
    /* A wired adapter's MAC too (changed for a moment, put back). */
    struct netdev *wired = NULL;
    for (size_t i = 0; i < netdev_count() && wired == NULL; i++)
        if (!netdev_at(i)->wireless)
            wired = netdev_at(i);
    if (wired != NULL) {
        uint8_t mac[ETH_ALEN];
        memcpy(mac, wired->mac, ETH_ALEN);
        wired->mac[5] ^= 0x10;
        random_seed_test_machine_hash(sm, c);
        memcpy(wired->mac, mac, ETH_ALEN);
        KCHECK(memcmp(a, c, 32) != 0);
        random_seed_test_machine_hash(sm, c);
        KCHECK(memcmp(a, c, 32) == 0);
    } else {
        kprintf("      (no wired adapter: the MAC part skipped)\n");
    }
    /* Placeholder serials are never noted. */
    random_seed_test_disks(NULL, 0);
    random_seed_note_disk('n', "To be filled by O.E.M.");
    random_seed_note_disk('s', "");
    random_seed_note_disk('s', "KTSATA1");
    random_seed_note_disk('s', "KTSATA1");
    char got[4][24];
    KCHECK_EQ(random_seed_test_get_disks(got, 4), 1);
    KCHECK(strcmp(got[0], "s:KTSATA1") == 0);

    /* Firmware that names the machine: exactly the hash before K472 -
     * the disks and adapters play no part, so a saved seed still counts. */
    strlcpy(sm->system_serial, "PF2X7KQ1", sizeof sm->system_serial);
    random_seed_test_disks(one, 1);
    random_seed_test_machine_hash(sm, a);
    random_seed_test_disks(two, 1);
    random_seed_test_machine_hash(sm, b);
    KCHECK(memcmp(a, b, 32) == 0);
    static const char domain[] = "Kovalen random seed machine v1";
    struct blake2b h;
    uint8_t digest[BLAKE2B_SIZE];
    blake2b_init(&h);
    blake2b_update(&h, domain, sizeof domain);
    blake2b_update(&h, sm->system_uuid, sizeof sm->system_uuid);
    blake2b_update(&h, sm->system_serial, sizeof sm->system_serial);
    blake2b_update(&h, sm->board_serial, sizeof sm->board_serial);
    blake2b_update(&h, sm->system_manufacturer, sizeof sm->system_manufacturer);
    blake2b_update(&h, sm->system_product, sizeof sm->system_product);
    blake2b_update(&h, sm->board_product, sizeof sm->board_product);
    blake2b_final(&h, digest);
    KCHECK(memcmp(a, digest, 32) == 0);
}

KTEST(random_seed_machine_tie_uses_disks_and_macs_without_firmware_names)
{
    struct hwinfo_smbios *sm = kmalloc(sizeof *sm);
    char (*saved)[24] = kmalloc(16 * 24);
    KCHECK(sm != NULL && saved != NULL);
    size_t had = random_seed_test_get_disks(saved, 16);
    const char *list[16];
    for (size_t i = 0; i < had; i++)
        list[i] = saved[i];
    tie_checks(ktest_ctx, sm);
    random_seed_test_disks(list, had);      /* the machine's own, back */
    kfree(sm);
    kfree(saved);
}
