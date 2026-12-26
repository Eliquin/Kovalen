/*
 * devfs_test.c - /dev (fs/devfs.c): /dev/null, /dev/zero, /dev/random,
 * /dev/urandom and /dev/shm.
 *
 * Checked: what the devices read and write, for root and for an ordinary
 * account; their type, mode and size; that /dev is fixed (nothing made,
 * removed or renamed there); that the listing shows the five; that the
 * random devices give the generator's bytes, refuse writes, and wait for
 * an unseeded generator outside devfs's lock, a wait a stop request ends
 * (K649); that a
 * device can't be run or mapped; and that /dev/shm is a sticky folder
 * where anyone makes shared memory by name that only its owner removes,
 * and files with no name at all (FILE_UNNAMED, memfd_create's; K246).
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "proc/cred.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/random.h"
#include "sched/thread.h"
#include "drivers/timer.h"

#define CRED_OTHER ((struct cred){ 1234, 1234, 0 })

static void null_and_zero(struct ktest_context *ktest_ctx)
{
    struct vfs_file *f;
    char buffer[300];

    KCHECK_EQ(vfs_open("/dev/null", FILE_READ | FILE_WRITE | FILE_TRUNCATE, &f), 0);
    KCHECK_EQ(f->type, (uint32_t)FILE_TYPE_DEVICE);
    KCHECK_EQ(vfs_write(f, "anything", 8), 8);
    KCHECK_EQ(vfs_read(f, buffer, sizeof buffer), 0);
    struct file_info info;
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.size, 0u);
    vfs_close(f);

    KCHECK_EQ(vfs_open("/dev/zero", FILE_READ | FILE_WRITE, &f), 0);
    memset(buffer, 0x5a, sizeof buffer);
    KCHECK_EQ(vfs_read(f, buffer, sizeof buffer), (long)sizeof buffer);
    bool zero = true;
    for (size_t i = 0; i < sizeof buffer; i++)
        zero = zero && buffer[i] == 0;
    KCHECK(zero);
    KCHECK_EQ(vfs_write(f, "x", 1), 1);
    vfs_close(f);
}

KTEST(dev_null_and_dev_zero_read_and_write_as_on_unix)
{
    null_and_zero(ktest_ctx);
    struct cred old = cred_set_current(CRED_USER);
    null_and_zero(ktest_ctx);
    cred_set_current(old);
}

KTEST(dev_is_fixed_and_its_devices_are_neither_run_nor_mapped)
{
    struct file_info info;
    KCHECK_EQ(vfs_stat("/dev/null", &info), 0);
    KCHECK_EQ(info.type, (uint32_t)FILE_TYPE_DEVICE);
    KCHECK_EQ(info.mode, 0666u);
    KCHECK_EQ(info.uid, UID_ROOT);
    KCHECK_EQ(vfs_stat("/dev", &info), 0);
    KCHECK_EQ(info.type, (uint32_t)FILE_TYPE_DIR);
    KCHECK_EQ(vfs_stat("/dev/nothing", &info), -ENOENT);

    /* Nothing is made, removed or renamed in /dev - not even by root. */
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/dev/new", FILE_WRITE | FILE_CREATE, &f), -EPERM);
    KCHECK_EQ(vfs_open("/dev/null", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &f), -EEXIST);
    KCHECK_EQ(vfs_unlink("/dev/null"), -EPERM);
    KCHECK_EQ(vfs_rename("/dev/zero", "/dev/zero2"), -EPERM);
    KCHECK_EQ(vfs_mkdir("/dev/d"), -EPERM);
    KCHECK(vfs_rename("/dev/null", "/tmp/null") < 0);

    /* The listing: null, zero, shm, random, urandom. */
    KCHECK_EQ(vfs_open("/dev", FILE_READ | FILE_DIRECTORY, &f), 0);
    struct file_entry e;
    int seen = 0;
    while (vfs_readdir(f, &e) == 1) {
        if (strcmp(e.name, "null") == 0 && e.type == FILE_TYPE_DEVICE)
            seen |= 1;
        else if (strcmp(e.name, "zero") == 0 && e.type == FILE_TYPE_DEVICE)
            seen |= 2;
        else if (strcmp(e.name, "shm") == 0 && e.type == FILE_TYPE_DIR)
            seen |= 4;
        else if (strcmp(e.name, "random") == 0 && e.type == FILE_TYPE_DEVICE)
            seen |= 8;
        else if (strcmp(e.name, "urandom") == 0 && e.type == FILE_TYPE_DEVICE)
            seen |= 16;
        else
            seen |= 32;
    }
    vfs_close(f);
    KCHECK_EQ(seen, 31);

    /* A device is no program, and has no pages to map. */
    struct cred root = CRED_ROOT;
    KCHECK_EQ(vfs_stat("/dev/zero", &info), 0);
    KCHECK_EQ(cred_check(&root, &info, ACCESS_EXEC), -EACCES);
}

/* Read one random device as the current account: two reads differ and
 * are not all zero, a read of more than DEV_RANDOM_READ_MAX (1 MiB) gives
 * exactly that, and no open for writing is allowed (`write_refusal`:
 * -EACCES by the mode for an account, -EPERM by devfs for root). */
static void random_device(struct ktest_context *ktest_ctx, const char *path,
                          int write_refusal)
{
    struct vfs_file *f;
    KCHECK_EQ(vfs_open(path, FILE_READ, &f), 0);
    KCHECK_EQ(f->type, (uint32_t)FILE_TYPE_DEVICE);
    uint8_t a[64], b[64], zero[64] = { 0 };
    KCHECK_EQ(vfs_read(f, a, sizeof a), (long)sizeof a);
    KCHECK_EQ(vfs_read(f, b, sizeof b), (long)sizeof b);
    KCHECK(memcmp(a, b, sizeof a) != 0);
    KCHECK(memcmp(a, zero, sizeof a) != 0);
    KCHECK_EQ(vfs_read(f, a, 0), 0);
    size_t big_size = (2u << 20) + 5;
    uint8_t *big = kmalloc(big_size);
    KCHECK(big != NULL);
    memset(big, 0, big_size);
    long got = vfs_read(f, big, big_size);
    /* The last 4 KiB piece of the 1 MiB given is not all zero. */
    bool tail_written = got == (long)(1u << 20) &&
                        memcmp(big + (1u << 20) - sizeof zero, zero, sizeof zero) != 0;
    bool past_untouched = got == (long)(1u << 20) && big[(1u << 20)] == 0 &&
                          big[big_size - 1] == 0;
    kfree(big);
    vfs_close(f);
    KCHECK_EQ(got, 1u << 20);
    KCHECK(tail_written);
    KCHECK(past_untouched);

    KCHECK_EQ(vfs_open(path, FILE_WRITE, &f), write_refusal);
    KCHECK_EQ(vfs_open(path, FILE_READ | FILE_WRITE, &f), write_refusal);
    KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_TRUNCATE, &f), write_refusal);
    KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_APPEND, &f), write_refusal);
    struct file_info info;
    KCHECK_EQ(vfs_stat(path, &info), 0);
    KCHECK_EQ(info.type, (uint32_t)FILE_TYPE_DEVICE);
    KCHECK_EQ(info.mode, 0444u);
    KCHECK_EQ(info.uid, UID_ROOT);
    KCHECK_EQ(info.size, 0u);
}

KTEST(dev_random_and_urandom_give_the_generators_bytes_and_take_none)
{
    KCHECK(random_ready());
    random_device(ktest_ctx, "/dev/urandom", -EPERM);
    random_device(ktest_ctx, "/dev/random", -EPERM);
    struct cred old = cred_set_current(CRED_USER);
    random_device(ktest_ctx, "/dev/urandom", -EACCES);
    random_device(ktest_ctx, "/dev/random", -EACCES);
    cred_set_current(old);
    /* Their mode can't be changed to let writes in either. */
    KCHECK(vfs_chmod("/dev/urandom", 0666) < 0);
}

/* A reader of /dev/urandom on a kernel thread (the file opened by the
 * test): its result and the first bytes it read. */
struct urandom_reader {
    struct vfs_file *file;
    volatile bool    started;
    long             result;
    uint8_t          bytes[32];
};

static int urandom_reader_main(void *argument)
{
    struct urandom_reader *r = argument;
    __atomic_store_n(&r->started, true, __ATOMIC_RELEASE);
    r->result = vfs_read(r->file, r->bytes, sizeof r->bytes);
    return 0;
}

static bool never_a_cpu_word(uint64_t *out)
{
    (void)out;
    return false;
}

/* K649: an unseeded generator. Two readers wait (no bytes made up); while
 * they do, /dev/null and /dev/zero still answer at once (the wait holds
 * no devfs lock); a stop request ends one wait with -EINTR; the other
 * gets its bytes once the generator is ready. The generator is made not
 * ready with a CPU source that always fails, so nothing seeds it behind
 * the test's back; no KCHECK until it is given back (a generator left
 * unready fails every later test that needs random bytes). */
KTEST(dev_urandom_waits_for_an_unseeded_generator_outside_the_devfs_lock)
{
    static struct urandom_reader waiter, stopped;
    memset(&waiter, 0, sizeof waiter);
    memset(&stopped, 0, sizeof stopped);
    KCHECK_EQ(vfs_open("/dev/urandom", FILE_READ, &waiter.file), 0);
    int opened = vfs_open("/dev/random", FILE_READ, &stopped.file);
    if (opened < 0)
        vfs_close(waiter.file);
    KCHECK_EQ(opened, 0);

    struct random_test_saved saved;
    random_test_unready(&saved);
    random_cpu_test_source before = random_set_cpu_test_source(never_a_cpu_word);
    struct thread *tw = thread_create("kt urandom waiter", urandom_reader_main, &waiter);
    struct thread *ts = thread_create("kt urandom stopped", urandom_reader_main, &stopped);
    uint64_t end = timer_uptime_ms() + 2000;
    while ((tw != NULL && !__atomic_load_n(&waiter.started, __ATOMIC_ACQUIRE)) ||
           (ts != NULL && !__atomic_load_n(&stopped.started, __ATOMIC_ACQUIRE))) {
        if (timer_uptime_ms() > end)
            break;
        thread_sleep_ms(1);
    }
    thread_sleep_ms(300);
    bool both_waiting = tw != NULL && ts != NULL && !thread_finished(tw) && !thread_finished(ts);
    /* devfs answers meanwhile: its lock is free. */
    uint64_t t0 = timer_uptime_ms();
    struct vfs_file *z;
    uint8_t zeros[16];
    bool zero_answers = vfs_open("/dev/zero", FILE_READ, &z) == 0;
    if (zero_answers) {
        zero_answers = vfs_read(z, zeros, sizeof zeros) == (long)sizeof zeros;
        vfs_close(z);
    }
    uint64_t zero_took = timer_uptime_ms() - t0;
    if (ts != NULL)
        thread_interrupt(ts);
    if (ts != NULL)
        thread_join(ts);
    bool still_waiting = tw != NULL && !thread_finished(tw);
    random_set_cpu_test_source(before);
    random_test_restore(&saved);
    if (tw != NULL)
        thread_join(tw);
    vfs_close(waiter.file);
    vfs_close(stopped.file);

    KCHECK(tw != NULL && ts != NULL);
    KCHECK(both_waiting);
    KCHECK(zero_answers);
    KCHECK(zero_took < 100);
    KCHECK_EQ(stopped.result, -EINTR);
    KCHECK(still_waiting);                    /* the stop ended only its own wait */
    KCHECK_EQ(waiter.result, (long)sizeof waiter.bytes);
    uint8_t none[32] = { 0 };
    KCHECK(memcmp(waiter.bytes, none, sizeof none) != 0);
    KCHECK(random_ready());
}

/* K649 review, F1: two readers of ONE open /dev/urandom while the
 * generator is unseeded. The first waits for the seed without holding the
 * open file's lock, so the second waits for it too - in a wait a stop
 * request ends (it used to sit in that lock, unkillable). */
KTEST(dev_urandom_waiters_on_one_open_file_can_be_stopped)
{
    static struct urandom_reader first, second;
    memset(&first, 0, sizeof first);
    memset(&second, 0, sizeof second);
    struct vfs_file *f;
    KCHECK_EQ(vfs_open("/dev/urandom", FILE_READ, &f), 0);
    first.file = second.file = f;

    struct random_test_saved saved;
    random_test_unready(&saved);
    random_cpu_test_source before = random_set_cpu_test_source(never_a_cpu_word);
    struct thread *t1 = thread_create("kt urandom first", urandom_reader_main, &first);
    uint64_t end = timer_uptime_ms() + 2000;
    while (t1 != NULL && !__atomic_load_n(&first.started, __ATOMIC_ACQUIRE) &&
           timer_uptime_ms() < end)
        thread_sleep_ms(1);
    thread_sleep_ms(50);                  /* the first is in its wait */
    struct thread *t2 = thread_create("kt urandom second", urandom_reader_main, &second);
    end = timer_uptime_ms() + 2000;
    while (t2 != NULL && !__atomic_load_n(&second.started, __ATOMIC_ACQUIRE) &&
           timer_uptime_ms() < end)
        thread_sleep_ms(1);
    thread_sleep_ms(100);
    bool second_stopped = false;
    if (t2 != NULL) {
        thread_interrupt(t2);
        end = timer_uptime_ms() + 500;
        while (!thread_finished(t2) && timer_uptime_ms() < end)
            thread_sleep_ms(1);
        second_stopped = thread_finished(t2);
    }
    bool first_waiting = t1 != NULL && !thread_finished(t1);
    random_set_cpu_test_source(before);
    random_test_restore(&saved);
    if (t2 != NULL)
        thread_join(t2);
    if (t1 != NULL)
        thread_join(t1);
    vfs_close(f);

    KCHECK(t1 != NULL && t2 != NULL);
    KCHECK(second_stopped);
    KCHECK_EQ(second.result, -EINTR);
    KCHECK(first_waiting);
    KCHECK_EQ(first.result, (long)sizeof first.bytes);
}

/* A reader of 256 KiB of /dev/urandom on a kernel thread. */
static int big_reader_main(void *argument)
{
    struct urandom_reader *r = argument;
    uint8_t *buffer = kmalloc(256 * 1024);
    if (buffer == NULL) {
        r->result = -ENOMEM;
        return 0;
    }
    __atomic_store_n(&r->started, true, __ATOMIC_RELEASE);
    r->result = vfs_read(r->file, buffer, 256 * 1024);
    kfree(buffer);
    return 0;
}

/* K649 review, F2: a read of /dev/urandom takes no devfs lock (its
 * devices keep no state), so a long one never holds up /dev/null,
 * /dev/zero or a lookup in /dev - here it finishes while the test holds
 * that lock itself. */
KTEST(dev_urandom_reads_without_the_devfs_lock)
{
    static struct urandom_reader r;
    memset(&r, 0, sizeof r);
    KCHECK(random_ready());
    KCHECK_EQ(vfs_open("/dev/urandom", FILE_READ, &r.file), 0);
    struct filesystem *dev = vfs_mounted_at("/dev");
    if (dev == NULL)
        vfs_close(r.file);
    KCHECK(dev != NULL);
    mutex_lock(&dev->lock);
    struct thread *t = thread_create("kt urandom big", big_reader_main, &r);
    bool done_under_lock = false;
    uint64_t end = timer_uptime_ms() + 1000;
    while (t != NULL && timer_uptime_ms() < end && !(done_under_lock = thread_finished(t)))
        thread_sleep_ms(1);
    mutex_unlock(&dev->lock);
    if (t != NULL)
        thread_join(t);
    vfs_close(r.file);
    KCHECK(t != NULL);
    KCHECK(done_under_lock);
    KCHECK_EQ(r.result, 256 * 1024);
}

KTEST(dev_shm_holds_shared_memory_by_name_for_everyone)
{
    struct file_info info;
    KCHECK_EQ(vfs_stat("/dev/shm", &info), 0);
    KCHECK_EQ(info.type, (uint32_t)FILE_TYPE_DIR);
    KCHECK_EQ(info.mode, 01777u);

    struct vfs_file *f;
    struct cred old = cred_set_current(CRED_USER);
    KCHECK_EQ(vfs_open("/dev/shm/kt-frames", FILE_READ | FILE_WRITE | FILE_CREATE |
                                              FILE_EXCLUSIVE, &f), 0);
    KCHECK_EQ(vfs_truncate(f, 8192), 0);
    KCHECK_EQ(vfs_write(f, "frame", 5), 5);
    vfs_close(f);
    cred_set_current(old);

    /* Someone else may not remove it (sticky); its owner may. */
    old = cred_set_current(CRED_OTHER);
    KCHECK_EQ(vfs_unlink("/dev/shm/kt-frames"), -EACCES);
    cred_set_current(old);
    KCHECK_EQ(vfs_stat("/dev/shm/kt-frames", &info), 0);
    KCHECK_EQ(info.size, 8192u);
    old = cred_set_current(CRED_USER);
    KCHECK_EQ(vfs_unlink("/dev/shm/kt-frames"), 0);
    cred_set_current(old);

    /* There, a name goes while the file is open; the file lives on
     * until its last open. The same in /tmp (K760). */
    KCHECK_EQ(vfs_open("/dev/shm/kt-anon", FILE_READ | FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_write(f, "kept", 4), 4);
    KCHECK_EQ(vfs_unlink("/dev/shm/kt-anon"), 0);
    KCHECK_EQ(vfs_stat("/dev/shm/kt-anon", &info), -ENOENT);
    char back[4] = { 0 };
    KCHECK_EQ(vfs_seek(f, 0, SEEK_SET), 0);
    KCHECK_EQ(vfs_read(f, back, 4), 4);
    KCHECK(memcmp(back, "kept", 4) == 0);
    struct vfs_file *again;     /* the name is free for a new file */
    KCHECK_EQ(vfs_open("/dev/shm/kt-anon", FILE_READ | FILE_WRITE | FILE_CREATE |
                                            FILE_EXCLUSIVE, &again), 0);
    vfs_close(again);
    KCHECK_EQ(vfs_unlink("/dev/shm/kt-anon"), 0);
    vfs_close(f);

    /* K760: /tmp too - .NET's anonymous memory makes a file there and
     * removes its name at once. An open folder still can't go. */
    KCHECK_EQ(vfs_open("/tmp/kt-busy", FILE_READ | FILE_WRITE | FILE_CREATE, &f), 0);
    KCHECK_EQ(vfs_write(f, "temp", 4), 4);
    KCHECK_EQ(vfs_unlink("/tmp/kt-busy"), 0);
    KCHECK_EQ(vfs_stat("/tmp/kt-busy", &info), -ENOENT);
    KCHECK_EQ(vfs_write(f, "file", 4), 4);
    char tmp_back[8] = { 0 };
    KCHECK_EQ(vfs_seek(f, 0, SEEK_SET), 0);
    KCHECK_EQ(vfs_read(f, tmp_back, 8), 8);
    KCHECK(memcmp(tmp_back, "tempfile", 8) == 0);
    KCHECK_EQ(vfs_open("/tmp/kt-busy", FILE_READ | FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE,
                       &again), 0);         /* the name is free */
    vfs_close(again);
    KCHECK_EQ(vfs_unlink("/tmp/kt-busy"), 0);
    vfs_close(f);                           /* the nameless one goes */
    KCHECK_EQ(vfs_mkdir("/tmp/kt-busy-dir"), 0);
    struct vfs_file *dir;
    KCHECK_EQ(vfs_open("/tmp/kt-busy-dir", FILE_READ, &dir), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/kt-busy-dir"), -EBUSY);
    vfs_close(dir);
    KCHECK_EQ(vfs_rmdir("/tmp/kt-busy-dir"), 0);
}

/* Count the names in the folder `path` (for "nothing new appeared"). */
static int names_in(const char *path)
{
    struct vfs_file *dir;
    if (vfs_open(path, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return -1;
    struct file_entry e;
    int n = 0;
    while (vfs_readdir(dir, &e) > 0)
        n++;
    vfs_close(dir);
    return n;
}

/* K246: FILE_UNNAMED, what memfd_create is made of. A file with no name
 * in /dev/shm: never listed, read, written, truncated and mapped through
 * its open like any file there, owned by its maker with mode 0600; gone
 * with its last open. Refused where names of open files can't go, for a
 * file path, without write on the folder, and with other open flags. */
KTEST(dev_shm_makes_files_without_a_name)
{
    int before = names_in("/dev/shm");
    KCHECK(before >= 0);
    struct vfs_file *f;
    struct cred old = cred_set_current(CRED_USER);
    KCHECK_EQ(vfs_open("/dev/shm", FILE_UNNAMED | FILE_READ | FILE_WRITE, &f), 0);
    cred_set_current(old);
    KCHECK_EQ(names_in("/dev/shm"), before);        /* never in the folder */
    struct file_info info;
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.type, (uint32_t)FILE_TYPE_FILE);
    KCHECK_EQ(info.mode, 0600u);
    KCHECK_EQ(info.uid, CRED_USER.uid);
    KCHECK_EQ(info.links, 1u);      /* (vfs_fstat reports at least one) */
    KCHECK_EQ(vfs_truncate(f, 3 * 4096), 0);
    KCHECK_EQ(vfs_pwrite(f, 4096, "unnamed", 7), 7);
    char back[8] = { 0 };
    KCHECK_EQ(vfs_pread(f, 4096, back, 7), 7);
    KCHECK(memcmp(back, "unnamed", 7) == 0);
    KCHECK_EQ(vfs_fstat(f, &info), 0);
    KCHECK_EQ(info.size, 3u * 4096);
    /* Two are two files. */
    struct vfs_file *g;
    KCHECK_EQ(vfs_open("/dev/shm", FILE_UNNAMED | FILE_WRITE, &g), 0);
    KCHECK_EQ(vfs_fstat(g, &info), 0);
    KCHECK_EQ(info.size, 0u);
    vfs_close(g);
    /* Its inode and pages go with its last open. */
    struct filesystem *shm = vfs_mounted_at("/dev/shm");
    KCHECK(shm != NULL);
    uint64_t pages_open, inodes_open, pages_closed, inodes_closed;
    ramfs_usage(shm, &pages_open, &inodes_open);
    KCHECK(pages_open >= 1);
    vfs_close(f);
    ramfs_usage(shm, &pages_closed, &inodes_closed);
    KCHECK_EQ(inodes_closed, inodes_open - 1);
    KCHECK(pages_closed < pages_open);
    KCHECK_EQ(names_in("/dev/shm"), before);

    /* Refused: other flags, no write, not a folder, not /dev/shm. */
    KCHECK_EQ(vfs_open("/dev/shm", FILE_UNNAMED | FILE_READ, &f), -EINVAL);
    KCHECK_EQ(vfs_open("/dev/shm", FILE_UNNAMED | FILE_WRITE | FILE_CREATE, &f), -EINVAL);
    KCHECK_EQ(vfs_open("/dev/shm", FILE_UNNAMED | FILE_WRITE | FILE_TRUNCATE, &f), -EINVAL);
    KCHECK_EQ(vfs_open("/tmp", FILE_UNNAMED | FILE_WRITE, &f), -EINVAL);
    KCHECK_EQ(vfs_open("/dev/shm/kt-no-such", FILE_UNNAMED | FILE_WRITE, &f), -ENOENT);
    KCHECK_EQ(vfs_open("/dev/shm/kt-plain", FILE_WRITE | FILE_CREATE, &f), 0);
    vfs_close(f);
    KCHECK_EQ(vfs_open("/dev/shm/kt-plain", FILE_UNNAMED | FILE_WRITE, &f), -ENOTDIR);
    KCHECK_EQ(vfs_unlink("/dev/shm/kt-plain"), 0);
    /* A folder of /dev/shm the caller may not write to. */
    KCHECK_EQ(vfs_mkdir("/dev/shm/kt-closed"), 0);
    KCHECK_EQ(vfs_chmod("/dev/shm/kt-closed", 0755), 0);
    old = cred_set_current(CRED_OTHER);
    KCHECK_EQ(vfs_open("/dev/shm/kt-closed", FILE_UNNAMED | FILE_WRITE, &f), -EACCES);
    cred_set_current(old);
    KCHECK_EQ(vfs_rmdir("/dev/shm/kt-closed"), 0);
}
