/*
 * lock_test.c - advisory file locks (fs/lock.h, SYS_LOCK).
 *
 * The kernel side: two opens of a file in /tmp (the RAM file system) play
 * two programs, kernel threads do the waiting. Then the same on the other
 * file systems (FAT on the test disk, read-only bootfs, and the host-made
 * NTFS and exFAT volumes when the test disk is there). Then real programs
 * (user/programs/locktest.c): the system call's own checks, one program's
 * cap, and what happens to locks and waiters when a program is killed or
 * signalled.
 */
#include "test/ktest.h"
#include "fs/lock.h"
#include "fs/vfs.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/signal.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "mm/leakcheck.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"

#define PATH "/tmp/ktlock"

static int lk(struct vfs_file *f, uint32_t type, uint64_t start, uint64_t length)
{
    struct file_lock l = { type, 0, start, length, 0 };
    return vfs_lock(f, FILE_LOCK_TRY, &l, 0);
}

static int lk_wait(struct vfs_file *f, uint32_t type, uint64_t start, uint64_t length,
                   uint64_t timeout_ms)
{
    struct file_lock l = { type, 0, start, length, 0 };
    return vfs_lock(f, FILE_LOCK_WAIT, &l, timeout_ms);
}

/* What would stop `type` on [start, start + length) for f: its type
 * (FILE_LOCK_UNLOCK: nothing), and the range in *out. */
static uint32_t query(struct vfs_file *f, uint32_t type, uint64_t start, uint64_t length,
                      struct file_lock *out)
{
    *out = (struct file_lock){ type, 0, start, length, 77 };
    if (vfs_lock_query(f, out) < 0)
        return 99;
    return out->type;
}

/* A new, empty file at `path`, open for reading and writing. A file left
 * open by an earlier test that failed makes this fail (-EEXIST), so its
 * locks can't spill into the next test (and hang it). */
static int fresh(const char *path, struct vfs_file **out)
{
    vfs_unlink(path);
    return vfs_open(path, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, out);
}

/* Two read-write opens of a new, empty PATH. */
static int two_opens(const char *path, struct vfs_file **a, struct vfs_file **b)
{
    int err = fresh(path, a);
    if (err < 0)
        return err;
    err = vfs_open(path, FILE_READ | FILE_WRITE, b);
    if (err < 0)
        vfs_close(*a);
    return err;
}

static void done(struct vfs_file *a, struct vfs_file *b, const char *path)
{
    vfs_close(a);
    vfs_close(b);
    vfs_unlink(path);
}

/* Wait (at most 5 s) until `n` threads wait for a lock. */
static bool waiters_become(uint32_t n)
{
    uint64_t deadline = timer_deadline_ms(5000);
    while (vfs_lock_waiters() != n) {
        if (timer_ticks() >= deadline)
            return false;
        thread_sleep_ms(1);
    }
    return true;
}

/* A kernel thread that waits for a lock. */
struct waiter {
    struct vfs_file *file;
    uint32_t         type;
    uint64_t         start, length, timeout_ms;
};

static int waiter_main(void *argument)
{
    struct waiter *w = argument;
    return -lk_wait(w->file, w->type, w->start, w->length, w->timeout_ms);
}

/* ------------------------------------------------------------ the rules -- */

KTEST(file_locks_shared_locks_share_and_exclusive_ones_do_not)
{
    struct vfs_file *a, *b;
    KCHECK_EQ(two_opens(PATH, &a, &b), 0);
    size_t before = vfs_lock_count(NULL);

    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 0, 0), 0);
    KCHECK_EQ(lk(b, FILE_LOCK_SHARED, 0, 0), 0);            /* readers together */
    KCHECK_EQ(lk(b, FILE_LOCK_EXCLUSIVE, 0, 0), -EAGAIN);   /* a still reads */
    KCHECK_EQ(lk(a, FILE_LOCK_UNLOCK, 0, 0), 0);
    KCHECK_EQ(lk(b, FILE_LOCK_EXCLUSIVE, 0, 0), 0);         /* an upgrade, now alone */
    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 0, 0), -EAGAIN);
    KCHECK_EQ(lk(a, FILE_LOCK_EXCLUSIVE, 5, 1), -EAGAIN);
    KCHECK_EQ(lk(b, FILE_LOCK_SHARED, 0, 0), 0);            /* a downgrade... */
    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 0, 0), 0);            /* ...lets readers in */
    KCHECK_EQ(vfs_lock_count(NULL), before + 2);
    /* Unlocking what isn't locked is no error. */
    KCHECK_EQ(lk(a, FILE_LOCK_UNLOCK, 1000, 10), 0);
    KCHECK_EQ(lk(a, FILE_LOCK_UNLOCK, 0, 0), 0);
    KCHECK_EQ(lk(b, FILE_LOCK_UNLOCK, 0, 0), 0);
    KCHECK_EQ(vfs_lock_count(NULL), before);
    done(a, b, PATH);
}

KTEST(file_locks_ranges_overlap_touch_split_and_merge)
{
    struct vfs_file *a, *b;
    KCHECK_EQ(two_opens(PATH, &a, &b), 0);
    struct filesystem *fs = a->fs;
    size_t before = vfs_lock_count(fs);

    /* Touching ranges of two opens don't conflict; overlapping ones do. */
    KCHECK_EQ(lk(a, FILE_LOCK_EXCLUSIVE, 0, 10), 0);
    KCHECK_EQ(lk(b, FILE_LOCK_EXCLUSIVE, 10, 10), 0);
    KCHECK_EQ(lk(b, FILE_LOCK_EXCLUSIVE, 9, 1), -EAGAIN);
    KCHECK_EQ(lk(b, FILE_LOCK_SHARED, 5, 0), -EAGAIN);      /* to the end: overlaps */
    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 20, 0), 0);           /* after b's */
    KCHECK_EQ(lk(b, FILE_LOCK_EXCLUSIVE, 1000000, 1), -EAGAIN);
    KCHECK_EQ(lk(a, FILE_LOCK_UNLOCK, 0, 0), 0);
    KCHECK_EQ(lk(b, FILE_LOCK_UNLOCK, 0, 0), 0);
    KCHECK_EQ(vfs_lock_count(fs), before);

    /* Split: a shared hole in the middle of an exclusive range. */
    struct file_lock q;
    KCHECK_EQ(lk(a, FILE_LOCK_EXCLUSIVE, 0, 100), 0);
    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 40, 20), 0);
    KCHECK_EQ(vfs_lock_count(fs), before + 3);
    KCHECK_EQ(lk(b, FILE_LOCK_SHARED, 45, 5), 0);           /* the hole reads */
    KCHECK_EQ(lk(b, FILE_LOCK_SHARED, 35, 10), -EAGAIN);
    KCHECK_EQ(query(b, FILE_LOCK_SHARED, 0, 0, &q), FILE_LOCK_EXCLUSIVE);
    KCHECK_EQ(q.start, 0);
    KCHECK_EQ(q.length, 40);
    KCHECK_EQ(query(b, FILE_LOCK_SHARED, 60, 0, &q), FILE_LOCK_EXCLUSIVE);
    KCHECK_EQ(q.start, 60);
    KCHECK_EQ(q.length, 40);
    KCHECK_EQ(lk(b, FILE_LOCK_UNLOCK, 0, 0), 0);
    /* Back to exclusive over the hole: one record again. */
    KCHECK_EQ(lk(a, FILE_LOCK_EXCLUSIVE, 40, 20), 0);
    KCHECK_EQ(vfs_lock_count(fs), before + 1);
    KCHECK_EQ(query(b, FILE_LOCK_SHARED, 50, 1, &q), FILE_LOCK_EXCLUSIVE);
    KCHECK_EQ(q.start, 0);
    KCHECK_EQ(q.length, 100);
    /* Unlock in the middle: two pieces. */
    KCHECK_EQ(lk(a, FILE_LOCK_UNLOCK, 10, 10), 0);
    KCHECK_EQ(vfs_lock_count(fs), before + 2);
    KCHECK_EQ(lk(b, FILE_LOCK_EXCLUSIVE, 10, 10), 0);
    KCHECK_EQ(lk(b, FILE_LOCK_UNLOCK, 0, 0), 0);
    KCHECK_EQ(lk(a, FILE_LOCK_UNLOCK, 0, 0), 0);

    /* Merge: same-type ranges that touch or overlap become one. */
    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 0, 10), 0);
    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 10, 10), 0);
    KCHECK_EQ(vfs_lock_count(fs), before + 1);
    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 30, 10), 0);
    KCHECK_EQ(vfs_lock_count(fs), before + 2);
    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 15, 20), 0);          /* bridges the gap */
    KCHECK_EQ(vfs_lock_count(fs), before + 1);
    KCHECK_EQ(query(b, FILE_LOCK_EXCLUSIVE, 0, 0, &q), FILE_LOCK_SHARED);
    KCHECK_EQ(q.start, 0);
    KCHECK_EQ(q.length, 40);
    KCHECK_EQ(q.pid, 0);                                    /* the kernel took it */
    KCHECK_EQ(q.reserved, 0);
    KCHECK_EQ(query(b, FILE_LOCK_SHARED, 0, 0, &q), FILE_LOCK_UNLOCK);   /* readers share */
    KCHECK_EQ(query(b, FILE_LOCK_EXCLUSIVE, 40, 0, &q), FILE_LOCK_UNLOCK);
    /* An open's own locks never stop it. */
    KCHECK_EQ(query(a, FILE_LOCK_EXCLUSIVE, 0, 0, &q), FILE_LOCK_UNLOCK);
    /* Different types next to each other stay apart. */
    KCHECK_EQ(lk(a, FILE_LOCK_EXCLUSIVE, 40, 0), 0);
    KCHECK_EQ(vfs_lock_count(fs), before + 2);
    KCHECK_EQ(query(b, FILE_LOCK_SHARED, 39, 2, &q), FILE_LOCK_EXCLUSIVE);
    KCHECK_EQ(q.start, 40);
    KCHECK_EQ(q.length, 0);                                 /* to the end */
    done(a, b, PATH);
    KCHECK_EQ(vfs_lock_count(fs), before);                  /* closing freed them */
}

KTEST(file_locks_refuse_bad_ranges_modes_and_directories)
{
    struct vfs_file *rw, *ro, *wo, *dir;
    KCHECK_EQ(fresh(PATH, &rw), 0);
    KCHECK_EQ(vfs_open(PATH, FILE_READ, &ro), 0);
    KCHECK_EQ(vfs_open(PATH, FILE_WRITE, &wo), 0);
    KCHECK_EQ(vfs_open("/tmp", FILE_READ | FILE_DIRECTORY, &dir), 0);
    struct file_lock q;

    KCHECK_EQ(lk(ro, FILE_LOCK_EXCLUSIVE, 0, 0), -EBADF);   /* a writer's lock */
    KCHECK_EQ(lk(wo, FILE_LOCK_SHARED, 0, 0), -EBADF);      /* a reader's lock */
    KCHECK_EQ(lk(ro, FILE_LOCK_SHARED, 0, 0), 0);
    KCHECK_EQ(lk(wo, FILE_LOCK_EXCLUSIVE, 0, 0), -EAGAIN);
    KCHECK_EQ(lk(wo, FILE_LOCK_UNLOCK, 0, 0), 0);           /* unlocking needs nothing */
    KCHECK_EQ(lk(dir, FILE_LOCK_SHARED, 0, 0), -EISDIR);
    KCHECK_EQ(query(dir, FILE_LOCK_SHARED, 0, 0, &q), 99);
    KCHECK_EQ(lk(rw, 3, 0, 0), -EINVAL);                    /* no such type */
    KCHECK_EQ(lk(rw, FILE_LOCK_SHARED, FILE_LOCK_OFFSET_MAX + 1, 0), -EINVAL);
    KCHECK_EQ(lk(rw, FILE_LOCK_SHARED, FILE_LOCK_OFFSET_MAX, 2), -EINVAL);
    KCHECK_EQ(lk(rw, FILE_LOCK_SHARED, 1, UINT64_MAX), -EINVAL);
    KCHECK_EQ(lk(rw, FILE_LOCK_SHARED, FILE_LOCK_OFFSET_MAX, 1), 0);    /* the last byte */
    KCHECK_EQ(lk(rw, FILE_LOCK_SHARED, 0, FILE_LOCK_OFFSET_MAX + 1), 0); /* every byte */
    struct file_lock l = { FILE_LOCK_SHARED, 1, 0, 0, 0 };
    KCHECK_EQ(vfs_lock(rw, FILE_LOCK_TRY, &l, 0), -EINVAL);  /* reserved */
    l.reserved = 0;
    KCHECK_EQ(vfs_lock(rw, FILE_LOCK_QUERY, &l, 0), -EINVAL);  /* not a lock call */
    KCHECK_EQ(vfs_lock(rw, 7, &l, 0), -EINVAL);
    KCHECK_EQ(query(rw, FILE_LOCK_UNLOCK, 0, 0, &q), 99);   /* ask about a lock */
    /* Advisory: a lock stops no read or write. */
    KCHECK_EQ(lk(rw, FILE_LOCK_EXCLUSIVE, 0, 0), -EAGAIN);  /* ro reads */
    KCHECK_EQ(lk(ro, FILE_LOCK_UNLOCK, 0, 0), 0);
    KCHECK_EQ(lk(rw, FILE_LOCK_EXCLUSIVE, 0, 0), 0);
    KCHECK_EQ(vfs_write(wo, "abc", 3), 3);
    char buffer[3];
    KCHECK_EQ(vfs_read(ro, buffer, 3), 3);
    vfs_close(dir);
    vfs_close(wo);
    vfs_close(ro);
    vfs_close(rw);
    vfs_unlink(PATH);
}

/* ------------------------------------------------------------- waiting -- */

KTEST(file_locks_try_fails_at_once_and_a_wait_times_out)
{
    struct vfs_file *a, *b;
    KCHECK_EQ(two_opens(PATH, &a, &b), 0);
    KCHECK_EQ(lk(a, FILE_LOCK_EXCLUSIVE, 0, 0), 0);
    uint64_t start = timer_uptime_ms();
    KCHECK_EQ(lk(b, FILE_LOCK_SHARED, 0, 0), -EAGAIN);
    KCHECK(timer_uptime_ms() - start < 50);
    start = timer_uptime_ms();
    KCHECK_EQ(lk_wait(b, FILE_LOCK_SHARED, 0, 0, 60), -ETIMEDOUT);
    KCHECK(timer_uptime_ms() - start >= 60);
    KCHECK_EQ(vfs_lock_waiters(), 0);
    /* Nothing in the way: a wait doesn't wait. */
    KCHECK_EQ(lk(a, FILE_LOCK_UNLOCK, 100, 0), 0);
    KCHECK_EQ(lk_wait(b, FILE_LOCK_SHARED, 100, 0, 0), 0);
    done(a, b, PATH);
}

KTEST(file_locks_a_wait_ends_when_the_lock_goes)
{
    struct vfs_file *a, *b;
    KCHECK_EQ(two_opens(PATH, &a, &b), 0);
    KCHECK_EQ(lk(a, FILE_LOCK_EXCLUSIVE, 0, 10), 0);
    struct waiter w = { b, FILE_LOCK_EXCLUSIVE, 5, 10, 0 };      /* no time limit */
    struct thread *t = thread_create("lock waiter", waiter_main, &w);
    KCHECK(t != NULL);
    KCHECK(waiters_become(1));
    thread_sleep_ms(20);
    KCHECK(!thread_finished(t));
    KCHECK_EQ(lk(a, FILE_LOCK_UNLOCK, 0, 5), 0);            /* not yet out of the way */
    thread_sleep_ms(20);
    KCHECK(!thread_finished(t));
    KCHECK_EQ(lk(a, FILE_LOCK_UNLOCK, 0, 0), 0);
    KCHECK_EQ(thread_join(t), 0);
    KCHECK_EQ(vfs_lock_waiters(), 0);
    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 7, 1), -EAGAIN);      /* b has it now */

    /* Closing the holder wakes a waiter too. */
    w = (struct waiter){ a, FILE_LOCK_SHARED, 0, 0, 5000 };
    t = thread_create("lock waiter", waiter_main, &w);
    KCHECK(t != NULL);
    KCHECK(waiters_become(1));
    vfs_close(b);
    KCHECK_EQ(thread_join(t), 0);
    vfs_close(a);
    vfs_unlink(PATH);
}

KTEST(file_locks_a_wait_is_interrupted)
{
    struct vfs_file *a, *b;
    KCHECK_EQ(two_opens(PATH, &a, &b), 0);
    size_t before = vfs_lock_count(NULL);
    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 0, 0), 0);
    struct waiter w = { b, FILE_LOCK_EXCLUSIVE, 0, 0, 0 };
    struct thread *t = thread_create("lock waiter", waiter_main, &w);
    KCHECK(t != NULL);
    KCHECK(waiters_become(1));
    thread_interrupt(t);                                    /* as a kill does */
    KCHECK_EQ(thread_join(t), EINTR);
    KCHECK_EQ(vfs_lock_waiters(), 0);
    KCHECK_EQ(vfs_lock_count(NULL), before + 1);            /* only a's */
    done(a, b, PATH);
    KCHECK_EQ(vfs_lock_count(NULL), before);
}

KTEST(file_locks_a_wait_for_itself_is_a_deadlock)
{
    struct vfs_file *a, *b;
    KCHECK_EQ(two_opens(PATH, &a, &b), 0);
    KCHECK_EQ(lk(a, FILE_LOCK_EXCLUSIVE, 0, 1), 0);
    KCHECK_EQ(lk(b, FILE_LOCK_EXCLUSIVE, 1, 1), 0);
    /* a waits for b's byte... */
    struct waiter w = { a, FILE_LOCK_EXCLUSIVE, 1, 1, 0 };
    struct thread *t = thread_create("lock waiter", waiter_main, &w);
    KCHECK(t != NULL);
    KCHECK(waiters_become(1));
    /* ...so b waiting for a's would never end. */
    uint64_t start = timer_uptime_ms();
    KCHECK_EQ(lk_wait(b, FILE_LOCK_EXCLUSIVE, 0, 1, 0), -EDEADLK);
    KCHECK(timer_uptime_ms() - start < 1000);
    KCHECK_EQ(lk(b, FILE_LOCK_UNLOCK, 1, 1), 0);            /* b gives way */
    /* Now b may wait for a: a's waiter was woken (it gets b's byte), so it
     * waits for nobody, whether it has run yet or not. */
    KCHECK_EQ(lk_wait(b, FILE_LOCK_EXCLUSIVE, 0, 1, 50), -ETIMEDOUT);
    KCHECK_EQ(thread_join(t), 0);
    KCHECK_EQ(query(b, FILE_LOCK_SHARED, 0, 0, &(struct file_lock){ 0 }), FILE_LOCK_EXCLUSIVE);
    /* Two waits for the same holder are no deadlock. */
    struct vfs_file *c;
    KCHECK_EQ(vfs_open(PATH, FILE_READ | FILE_WRITE, &c), 0);
    w = (struct waiter){ b, FILE_LOCK_SHARED, 0, 1, 5000 };
    t = thread_create("lock waiter", waiter_main, &w);
    KCHECK(t != NULL);
    KCHECK(waiters_become(1));
    struct waiter w2 = { c, FILE_LOCK_SHARED, 0, 1, 5000 };
    struct thread *t2 = thread_create("lock waiter 2", waiter_main, &w2);
    KCHECK(t2 != NULL);
    KCHECK(waiters_become(2));
    KCHECK_EQ(lk(a, FILE_LOCK_UNLOCK, 0, 0), 0);
    KCHECK_EQ(thread_join(t), 0);
    KCHECK_EQ(thread_join(t2), 0);
    vfs_close(c);
    done(a, b, PATH);
}

/* -------------------------------------------------------------- limits -- */

KTEST(file_locks_stop_at_the_system_limit)
{
    struct vfs_file *a, *b;
    KCHECK_EQ(two_opens(PATH, &a, &b), 0);
    size_t before = vfs_lock_count(NULL);
    KCHECK(before < FILE_LOCKS_MAX);
    size_t room = FILE_LOCKS_MAX - before;
    for (size_t i = 0; i < room; i++)
        KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 2 * i, 1), 0);    /* apart: a record each */
    KCHECK_EQ(vfs_lock_count(NULL), FILE_LOCKS_MAX);
    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 2 * room, 1), -ENOLCK);
    KCHECK_EQ(lk(b, FILE_LOCK_SHARED, 2 * room, 1), -ENOLCK);
    /* What needs no new record still works: the same range again, or
     * filling a gap (two records become one). */
    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 0, 1), 0);
    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 1, 1), 0);
    KCHECK_EQ(vfs_lock_count(NULL), FILE_LOCKS_MAX - 1);
    KCHECK_EQ(lk(b, FILE_LOCK_SHARED, 2 * room, 1), 0);
    KCHECK_EQ(lk(b, FILE_LOCK_SHARED, 2 * room + 2, 1), -ENOLCK);
    KCHECK_EQ(lk(a, FILE_LOCK_UNLOCK, 0, 0), 0);            /* frees them all */
    KCHECK_EQ(vfs_lock_count(NULL), before + 1);
    done(a, b, PATH);
    KCHECK_EQ(vfs_lock_count(NULL), before);
}

KTEST(file_locks_give_back_their_memory)
{
    struct mem_snapshot before, after;
    mem_snapshot_now(&before);
    struct vfs_file *a, *b;
    KCHECK_EQ(two_opens(PATH, &a, &b), 0);
    for (int round = 0; round < 50; round++) {
        KCHECK_EQ(lk(a, FILE_LOCK_EXCLUSIVE, 0, 100), 0);
        KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 10, 10), 0);
        KCHECK_EQ(lk(a, FILE_LOCK_UNLOCK, 50, 1), 0);
        KCHECK_EQ(lk(b, FILE_LOCK_SHARED, 12, 2), 0);
        KCHECK_EQ(lk(b, FILE_LOCK_EXCLUSIVE, 0, 0), -EAGAIN);
        KCHECK_EQ(lk_wait(b, FILE_LOCK_EXCLUSIVE, 0, 0, 1), -ETIMEDOUT);
        KCHECK_EQ(lk(a, FILE_LOCK_UNLOCK, 0, 0), 0);
        if (round % 2) {
            KCHECK_EQ(lk(b, FILE_LOCK_UNLOCK, 0, 0), 0);
        } else {
            vfs_close(b);                                   /* closing drops it */
            KCHECK_EQ(vfs_open(PATH, FILE_READ | FILE_WRITE, &b), 0);
        }
    }
    done(a, b, PATH);
    /* A leak here would grow by one or more objects per round (50 rounds);
     * during the full run the rest of the kernel may free an object of its
     * own while this test runs, so "not more than before" is the check. */
    KCHECK(mem_settle_like(&before, 10000, &after));
    KCHECK(after.heap_allocations <= before.heap_allocations);
    KCHECK_EQ(vfs_lock_count(NULL), 0);
}

/* ------------------------------------------------- other file systems -- */

/* Two opens (with `flags`) of the existing `path`: their locks meet. A
 * writable open also gets an exclusive lock in the way of the other. */
static void two_opens_meet(struct ktest_context *ktest_ctx, const char *path, unsigned flags)
{
    struct vfs_file *a, *b;
    KCHECK_EQ(vfs_open(path, flags, &a), 0);
    KCHECK_EQ(vfs_open(path, flags, &b), 0);
    struct file_lock q;
    KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 0, 0), 0);
    KCHECK_EQ(lk(b, FILE_LOCK_SHARED, 0, 0), 0);
    KCHECK_EQ(query(b, FILE_LOCK_EXCLUSIVE, 0, 0, &q), FILE_LOCK_SHARED);
    if (flags & FILE_WRITE) {
        KCHECK_EQ(lk(b, FILE_LOCK_EXCLUSIVE, 0, 0), -EAGAIN);
        KCHECK_EQ(lk(a, FILE_LOCK_UNLOCK, 0, 0), 0);
        KCHECK_EQ(lk(b, FILE_LOCK_EXCLUSIVE, 0, 0), 0);
        KCHECK_EQ(lk(a, FILE_LOCK_SHARED, 0, 1), -EAGAIN);
    } else {
        KCHECK_EQ(lk(b, FILE_LOCK_EXCLUSIVE, 0, 0), -EBADF);
    }
    struct filesystem *fs = a->fs;
    vfs_close(a);
    vfs_close(b);
    KCHECK_EQ(vfs_lock_count(fs), 0);
}

KTEST(file_locks_work_on_every_file_system)
{
    /* bootfs: read-only, readers still lock. */
    two_opens_meet(ktest_ctx, "/bin/hello", FILE_READ);

    /* FAT on the host-made test disk, if it is there. */
    if (vfs_mounted_at("/disk") != NULL) {
        struct fs_info info;
        if (vfs_statfs("/disk", &info) == 0 && !info.read_only &&
            strcmp(info.type, "fat32") == 0) {
            struct vfs_file *f;
            KCHECK_EQ(vfs_open("/disk/ktlock.tmp", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE,
                               &f), 0);
            vfs_close(f);
            two_opens_meet(ktest_ctx, "/disk/ktlock.tmp", FILE_READ | FILE_WRITE);
            KCHECK_EQ(vfs_unlink("/disk/ktlock.tmp"), 0);
            kprintf("[fat32] ");
        }
    }

    /* NTFS and exFAT on the host-made laptop disk (read-only), if there. */
    for (int i = 0; i < 20; i++) {
        char base[FILE_PATH_MAX], path[FILE_PATH_MAX];
        if (i == 0)
            strlcpy(base, "/disk", sizeof base);
        else
            ksnprintf(base, sizeof base, "/disk%d", i);
        struct fs_info info;
        if (vfs_mounted_at(base) == NULL || vfs_statfs(base, &info) < 0)
            continue;
        if (strcmp(info.type, "ntfs") == 0 && strcmp(info.label, "Windows") == 0)
            ksnprintf(path, sizeof path, "%s/Users/Test/Documents/hello.txt", base);
        else if (strcmp(info.type, "exfat") == 0 && strcmp(info.label, "Backup") == 0)
            ksnprintf(path, sizeof path, "%s/readme.txt", base);
        else
            continue;
        two_opens_meet(ktest_ctx, path, FILE_READ);
        kprintf("[%s %s] ", info.type, base);
    }
}

/* ---------------------------------------------------- real programs -- */

static struct process *start(const char *const *argv, size_t argc)
{
    struct cred user = CRED_USER;
    struct process *p;
    if (process_spawn_as(argv[0], argv, argc, NULL, "/", 0, &user, &p) < 0)
        return NULL;
    return p;
}

/* Its exit code (or -99999 if it hung: then it is killed). Releases p. */
static int finish(struct process *p, uint64_t ms)
{
    int code = -99999;
    if (process_wait(p, &code, false, timer_deadline_ms(ms)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -99999;
    }
    process_release(p);
    return code;
}

KTEST(file_locks_locktest_passes)
{
    size_t before = vfs_lock_count(NULL);
    const char *argv[] = { "locktest" };
    struct process *p = start(argv, 1);
    KCHECK(p != NULL);
    KCHECK_EQ(finish(p, 60000), 0);
    KCHECK_EQ(vfs_lock_count(NULL), before);
    KCHECK_EQ(vfs_lock_waiters(), 0);
}

/* A file the test programs (running as user) may open for writing. */
static int shared_file(const char *path, struct vfs_file **out)
{
    int err = fresh(path, out);
    if (err == 0 && (err = vfs_chmod(path, 0666)) < 0)
        vfs_close(*out);
    return err;
}

KTEST(file_locks_of_a_killed_program_go)
{
    struct vfs_file *k;
    KCHECK_EQ(shared_file(PATH, &k), 0);
    size_t before = vfs_lock_count(NULL);
    const char *argv[] = { "locktest", "hold", PATH };
    struct process *p = start(argv, 3);
    KCHECK(p != NULL);
    /* It takes the whole file and then sleeps. */
    uint64_t deadline = timer_deadline_ms(10000);
    while (vfs_lock_count(NULL) == before && timer_ticks() < deadline)
        thread_sleep_ms(2);
    struct file_lock q;
    KCHECK_EQ(query(k, FILE_LOCK_SHARED, 0, 0, &q), FILE_LOCK_EXCLUSIVE);
    KCHECK_EQ(q.pid, p->pid);
    KCHECK_EQ(lk(k, FILE_LOCK_SHARED, 0, 0), -EAGAIN);
    KCHECK_EQ(process_kill(p), 0);
    KCHECK(finish(p, 10000) != -99999);
    KCHECK_EQ(vfs_lock_count(NULL), before);
    KCHECK_EQ(lk(k, FILE_LOCK_EXCLUSIVE, 0, 0), 0);
    vfs_close(k);
    vfs_unlink(PATH);
}

KTEST(file_locks_a_killed_waiter_leaves_nothing)
{
    struct vfs_file *k;
    KCHECK_EQ(shared_file(PATH, &k), 0);
    KCHECK_EQ(lk(k, FILE_LOCK_EXCLUSIVE, 0, 0), 0);
    size_t before = vfs_lock_count(NULL);
    const char *argv[] = { "locktest", "wait", PATH };
    struct process *p = start(argv, 3);
    KCHECK(p != NULL);
    KCHECK(waiters_become(1));
    KCHECK_EQ(process_kill(p), 0);
    KCHECK(finish(p, 10000) != -99999);
    KCHECK_EQ(vfs_lock_waiters(), 0);
    KCHECK_EQ(vfs_lock_count(NULL), before);
    vfs_close(k);
    vfs_unlink(PATH);
}

KTEST(file_locks_a_signal_ends_a_wait_with_eintr)
{
    struct vfs_file *k;
    KCHECK_EQ(shared_file(PATH, &k), 0);
    KCHECK_EQ(lk(k, FILE_LOCK_SHARED, 0, 0), 0);
    const char *argv[] = { "locktest", "waitsig", PATH };
    struct process *p = start(argv, 3);
    KCHECK(p != NULL);
    KCHECK(waiters_become(1));
    KCHECK_EQ(signal_send_kernel(p, SIGUSR1, 0), 0);
    KCHECK_EQ(finish(p, 10000), 0);                         /* it saw -EINTR */
    KCHECK_EQ(vfs_lock_waiters(), 0);

    /* And a wait the program's holder ends: the lock is its after all. */
    const char *argv2[] = { "locktest", "wait", PATH };
    p = start(argv2, 3);
    KCHECK(p != NULL);
    KCHECK(waiters_become(1));
    KCHECK_EQ(lk(k, FILE_LOCK_UNLOCK, 0, 0), 0);
    KCHECK_EQ(finish(p, 10000), 0);
    vfs_close(k);
    vfs_unlink(PATH);
}

/* K237: a program's POSIX locks, seen from outside it - held while it
 * runs, gone when it closes ANOTHER handle to the file, and gone at its
 * end (the kill closes its handles; the sweep finds any left). */
static bool lock_count_becomes(size_t want, uint64_t ms)
{
    uint64_t deadline = timer_deadline_ms(ms);
    while (vfs_lock_count(NULL) != want && timer_ticks() < deadline)
        thread_sleep_ms(2);
    return vfs_lock_count(NULL) == want;
}

KTEST(file_locks_posix_ones_go_with_any_handle_and_the_program)
{
    struct vfs_file *k;
    KCHECK_EQ(shared_file(PATH, &k), 0);
    size_t before = vfs_lock_count(NULL);
    const char *hold[] = { "locktest", "posixhold", PATH };
    struct process *p = start(hold, 3);
    KCHECK(p != NULL);
    KCHECK(lock_count_becomes(before + 1, 10000));
    struct file_lock q;
    KCHECK_EQ(query(k, FILE_LOCK_SHARED, 0, 0, &q), FILE_LOCK_EXCLUSIVE);
    KCHECK_EQ(q.pid, p != NULL ? p->pid : 0);
    KCHECK_EQ(lk(k, FILE_LOCK_SHARED, 0, 0), -EAGAIN);  /* another program's */
    KCHECK_EQ(process_kill(p), 0);
    KCHECK(finish(p, 10000) != -99999);
    KCHECK_EQ(vfs_lock_count(NULL), before);
    KCHECK_EQ(lk(k, FILE_LOCK_EXCLUSIVE, 0, 0), 0);
    KCHECK_EQ(lk(k, FILE_LOCK_UNLOCK, 0, 0), 0);

    /* posixdrop: takes the lock, opens the file again and closes that
     * other handle - the lock goes, though the program still runs with
     * the handle that took it. */
    const char *drop[] = { "locktest", "posixdrop", PATH };
    p = start(drop, 3);
    KCHECK(p != NULL);
    const char *mark = PATH ".dropped";
    uint64_t deadline = timer_deadline_ms(10000);
    struct vfs_file *m = NULL;
    while (vfs_open(mark, FILE_READ, &m) < 0 && timer_ticks() < deadline)
        thread_sleep_ms(5);
    KCHECK(m != NULL);
    if (m != NULL)
        vfs_close(m);
    KCHECK(p != NULL && p->state == PROCESS_ALIVE);     /* the first handle still open */
    KCHECK_EQ(vfs_lock_count(NULL), before);
    KCHECK_EQ(lk(k, FILE_LOCK_EXCLUSIVE, 0, 0), 0);     /* nobody's in the way */
    KCHECK_EQ(lk(k, FILE_LOCK_UNLOCK, 0, 0), 0);
    KCHECK_EQ(process_kill(p), 0);
    KCHECK(finish(p, 10000) != -99999);
    KCHECK_EQ(vfs_lock_count(NULL), before);
    vfs_close(k);
    vfs_unlink(mark);
    vfs_unlink(PATH);
}
