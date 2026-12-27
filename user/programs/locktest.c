/*
 * locktest - file locks (SYS_LOCK, abi/file.h FILE LOCKS) the way a
 * program uses them.
 *
 *   - shared locks share, exclusive ones don't, between two opens of one
 *     file; an open's own locks never stop it
 *   - byte ranges: what is in the way, and its holder (this program)
 *   - a shared lock needs the file open for reading, an exclusive one for
 *     writing (-EBADF); directories, pipes and bad arguments are refused
 *   - try (-EAGAIN at once), wait with a timeout (-ETIMEDOUT), a wait
 *     another thread's unlock ends, closing a handle drops its open's locks
 *   - one program's cap: FILE_LOCKS_PER_PROCESS records, then -ENOLCK
 *   - POSIX locks (FILE_LOCK_PROCESS, K237): one program's never conflict
 *     whichever handle took them, they do conflict with an open's lock,
 *     a query with the flag leaves them out, and closing ANY handle to
 *     the file drops them all
 *
 * With no argument it runs all of these; exit code = failed checks. The
 * kernel's tests (src/fs/lock_test.c) also use its helper modes:
 *   hold PATH      lock PATH exclusively and sleep (to be killed)
 *   wait PATH      wait for an exclusive lock on PATH: exit 0 when it
 *                  has it, else the error number
 *   waitsig PATH   the same with a SIGUSR1 handler: exit 0 if a signal
 *                  ended the wait with -EINTR
 *   posixhold PATH lock PATH exclusively as a POSIX lock and sleep
 *   posixdrop PATH the same, then open PATH again and close that handle
 *                  (which drops the lock), make PATH.dropped to say so,
 *                  keep the first handle and sleep
 */
#include "kovalen.h"

static int failures;

#define CHECK(cond, ...) do {                                           \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            printf("locktest FAILED (line %d): ", __LINE__);            \
            printf(__VA_ARGS__);                                        \
            printf("\n");                                               \
        }                                                               \
    } while (0)

static char path[64];

static void test_basics(void)
{
    int a = file_open(path, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    int b = file_open(path, FILE_READ | FILE_WRITE);
    CHECK(a >= 0 && b >= 0, "open: %d %d", a, b);

    CHECK(file_lock_try(a, FILE_LOCK_SHARED, 0, 0) == 0, "a shared");
    CHECK(file_lock_try(b, FILE_LOCK_SHARED, 0, 0) == 0, "b shared too");
    CHECK(file_lock_try(b, FILE_LOCK_EXCLUSIVE, 0, 0) == -EAGAIN, "b exclusive while a reads");
    CHECK(file_unlock(a, 0, 0) == 0, "a unlocks");
    CHECK(file_lock_try(b, FILE_LOCK_EXCLUSIVE, 0, 0) == 0, "b upgrades");

    struct file_lock q = { FILE_LOCK_SHARED, 0, 10, 5, 0 };
    CHECK(file_lock_query(a, &q) == 0 && q.type == FILE_LOCK_EXCLUSIVE && q.start == 0 &&
          q.length == 0 && q.pid == getpid(), "query: %u %lu %lu %ld", q.type,
          (unsigned long)q.start, (unsigned long)q.length, (long)q.pid);
    q = (struct file_lock){ FILE_LOCK_EXCLUSIVE, 0, 0, 0, 0 };
    CHECK(file_lock_query(b, &q) == 0 && q.type == FILE_LOCK_UNLOCK, "own locks never stop");

    /* Ranges. */
    CHECK(file_lock_try(b, FILE_LOCK_EXCLUSIVE, 0, 100) == 0, "locking part of its own again");
    CHECK(file_unlock(b, 100, 0) == 0, "b lets go after 100");
    CHECK(file_lock_try(a, FILE_LOCK_EXCLUSIVE, 100, 50) == 0, "a takes 100..149");
    CHECK(file_lock_try(a, FILE_LOCK_SHARED, 99, 1) == -EAGAIN, "99 is b's");
    CHECK(file_unlock(b, 40, 20) == 0, "a hole in b's");
    CHECK(file_lock_try(a, FILE_LOCK_EXCLUSIVE, 40, 20) == 0, "a takes the hole");
    CHECK(file_lock_try(a, FILE_LOCK_SHARED, 39, 2) == -EAGAIN, "39 is still b's");

    /* Advisory: reading and writing go on regardless. */
    CHECK(file_write(b, "data", 4) == 4, "write under another's lock");

    /* Closing b drops its locks. */
    CHECK(handle_close(b) == 0, "close b");
    CHECK(file_lock_try(a, FILE_LOCK_EXCLUSIVE, 0, 0) == 0, "a has it all now");
    CHECK(handle_close(a) == 0, "close a");
}

static void test_refusals(void)
{
    int ro = file_open(path, FILE_READ);
    int wo = file_open(path, FILE_WRITE);
    int dir = file_open("/tmp", FILE_READ | FILE_DIRECTORY);
    CHECK(ro >= 0 && wo >= 0 && dir >= 0, "opens");
    CHECK(file_lock_try(ro, FILE_LOCK_EXCLUSIVE, 0, 0) == -EBADF, "exclusive needs writing");
    CHECK(file_lock_try(wo, FILE_LOCK_SHARED, 0, 0) == -EBADF, "shared needs reading");
    CHECK(file_lock_try(ro, FILE_LOCK_SHARED, 0, 0) == 0, "shared to a reader");
    CHECK(file_lock_try(wo, FILE_LOCK_EXCLUSIVE, 0, 0) == -EAGAIN, "exclusive to a writer");
    CHECK(file_lock_try(dir, FILE_LOCK_SHARED, 0, 0) == -EISDIR, "a directory");
    CHECK(file_lock_try(ro, 3, 0, 0) == -EINVAL, "no such type");
    CHECK(file_lock_try(ro, FILE_LOCK_SHARED, FILE_LOCK_OFFSET_MAX, 2) == -EINVAL,
          "past the end");
    int ends[2];
    CHECK(pipe_create(ends, 0) == 0, "pipe");
    CHECK(file_lock_try(ends[0], FILE_LOCK_SHARED, 0, 0) == -EBADF, "a pipe");
    handle_close(ends[0]);
    handle_close(ends[1]);
    handle_close(dir);
    handle_close(wo);
    handle_close(ro);
}

/* ---- waiting ----------------------------------------------------------- */

struct wait_job {
    int      handle;
    int      result;
};

static int wait_thread(void *argument)
{
    struct wait_job *job = argument;
    job->result = file_lock_wait(job->handle, FILE_LOCK_EXCLUSIVE, 0, 0, 10000);
    return 0;
}

static void test_waiting(void)
{
    int a = file_open(path, FILE_READ | FILE_WRITE);
    int b = file_open(path, FILE_READ | FILE_WRITE);
    CHECK(a >= 0 && b >= 0, "opens");
    CHECK(file_lock_try(a, FILE_LOCK_SHARED, 0, 0) == 0, "a reads");
    uint64_t start = uptime_ms();
    CHECK(file_lock_wait(b, FILE_LOCK_EXCLUSIVE, 0, 0, 50) == -ETIMEDOUT, "times out");
    CHECK(uptime_ms() - start >= 50, "after the time: %lu ms",
          (unsigned long)(uptime_ms() - start));

    /* Another thread waits; this one's unlock lets it in. */
    struct wait_job job = { b, 1 };
    thread_t t;
    CHECK(thread_create(&t, wait_thread, &job) == 0, "thread");
    sleep_ms(30);
    CHECK(job.result == 1, "still waiting");
    CHECK(file_unlock(a, 0, 0) == 0, "unlock");
    int code;
    CHECK(thread_join(t, &code) == 0 && job.result == 0, "the waiter got it: %d", job.result);
    CHECK(file_lock_try(a, FILE_LOCK_SHARED, 0, 0) == -EAGAIN, "b has it");
    handle_close(b);
    handle_close(a);
}

/* ---- the cap ----------------------------------------------------------- */

static void test_cap(void)
{
    int a = file_open(path, FILE_READ | FILE_WRITE);
    CHECK(a >= 0, "open");
    int i;
    for (i = 0; i < FILE_LOCKS_PER_PROCESS; i++)
        if (file_lock_try(a, FILE_LOCK_SHARED, 2 * (uint64_t)i, 1) != 0)
            break;
    CHECK(i == FILE_LOCKS_PER_PROCESS, "locks before the cap: %d", i);
    CHECK(file_lock_try(a, FILE_LOCK_SHARED, 2 * (uint64_t)i, 1) == -ENOLCK, "the cap");
    /* A split needs two more: refused; a merge needs none. */
    CHECK(file_lock_try(a, FILE_LOCK_EXCLUSIVE, 0, 1) == 0, "same range, other type");
    CHECK(file_lock_try(a, FILE_LOCK_SHARED, 1, 1) == 0, "filling a gap merges");
    CHECK(file_unlock(a, 0, 0) == 0, "all go");
    CHECK(file_lock_try(a, FILE_LOCK_SHARED, 0, 1) == 0, "room again");
    handle_close(a);
}

/* ---- POSIX locks (K237) -------------------------------------------------- */

static long plock(int h, uint32_t op, uint32_t type, uint32_t flags, struct file_lock *out)
{
    struct file_lock l = { .type = type, .reserved = flags, .start = 0, .length = 0 };
    long r = syscall3(SYS_LOCK, op, h, &l);
    if (out != NULL)
        *out = l;
    return r;
}

static void test_posix(void)
{
    int a = file_open(path, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    int b = file_open(path, FILE_READ | FILE_WRITE);
    CHECK(a >= 0 && b >= 0, "open twice: %d %d", a, b);
    struct file_lock q;
    CHECK(plock(a, FILE_LOCK_TRY, FILE_LOCK_EXCLUSIVE, FILE_LOCK_PROCESS, NULL) == 0,
          "a POSIX lock through a");
    CHECK(plock(b, FILE_LOCK_TRY, FILE_LOCK_EXCLUSIVE, FILE_LOCK_PROCESS, NULL) == 0,
          "the program's own POSIX lock never stops it, through b too");
    CHECK(plock(b, FILE_LOCK_TRY, FILE_LOCK_EXCLUSIVE, 0, NULL) == -EAGAIN,
          "an open's lock is another owner: stopped by the program's");
    CHECK(plock(b, FILE_LOCK_QUERY, FILE_LOCK_EXCLUSIVE, FILE_LOCK_PROCESS, &q) == 0 &&
          q.type == FILE_LOCK_UNLOCK, "a POSIX query leaves the program's own out");
    CHECK(plock(b, FILE_LOCK_QUERY, FILE_LOCK_EXCLUSIVE, 0, &q) == 0 &&
          q.type == FILE_LOCK_EXCLUSIVE && q.pid == getpid() && q.reserved == 0,
          "an open's query sees it, and who holds it");
    CHECK(plock(a, FILE_LOCK_TRY, FILE_LOCK_SHARED, 1u << 4, NULL) == -EINVAL,
          "an unknown flag");
    /* Closing b - not the handle that took the lock - drops it (POSIX). */
    handle_close(b);
    CHECK(plock(a, FILE_LOCK_TRY, FILE_LOCK_EXCLUSIVE, 0, NULL) == 0,
          "closing another handle dropped the program's lock");
    CHECK(plock(a, FILE_LOCK_TRY, FILE_LOCK_UNLOCK, 0, NULL) == 0, "the open's lock goes");
    /* An open's lock is not dropped by a close of another handle. */
    b = file_open(path, FILE_READ | FILE_WRITE);
    CHECK(b >= 0 && plock(a, FILE_LOCK_TRY, FILE_LOCK_EXCLUSIVE, 0, NULL) == 0,
          "an open's lock through a");
    handle_close(b);
    b = file_open(path, FILE_READ | FILE_WRITE);
    CHECK(b >= 0 && plock(b, FILE_LOCK_TRY, FILE_LOCK_SHARED, 0, NULL) == -EAGAIN,
          "it stays after another handle's close");
    CHECK(plock(b, FILE_LOCK_TRY, FILE_LOCK_SHARED, FILE_LOCK_PROCESS, NULL) == -EAGAIN,
          "and stops the program's POSIX locks too");
    handle_close(b);
    handle_close(a);
}

/* ---- helper modes for the kernel tests --------------------------------- */

static void on_usr1(int signal, struct signal_info *info, struct signal_context *context)
{
    (void)signal; (void)info; (void)context;
}

static int helper(const char *mode, const char *file)
{
    if (strcmp(mode, "hold") == 0) {
        int h = file_open(file, FILE_READ | FILE_WRITE);
        if (h < 0 || file_lock_try(h, FILE_LOCK_EXCLUSIVE, 0, 0) < 0)
            return 1;
        for (;;)
            sleep_ms(1000);
    }
    if (strcmp(mode, "posixhold") == 0 || strcmp(mode, "posixdrop") == 0) {
        int h = file_open(file, FILE_READ | FILE_WRITE);
        if (h < 0 || plock(h, FILE_LOCK_TRY, FILE_LOCK_EXCLUSIVE, FILE_LOCK_PROCESS, NULL) < 0)
            return 1;
        if (strcmp(mode, "posixdrop") == 0) {
            int other = file_open(file, FILE_READ);
            if (other < 0)
                return 2;
            handle_close(other);
            char mark[80];
            snprintf(mark, sizeof mark, "%s.dropped", file);
            int m = file_open(mark, FILE_WRITE | FILE_CREATE);
            if (m < 0)
                return 3;
            handle_close(m);
        }
        for (;;)
            sleep_ms(1000);
    }
    if (strcmp(mode, "wait") == 0 || strcmp(mode, "waitsig") == 0) {
        bool sig = strcmp(mode, "waitsig") == 0;
        if (sig && signal_handle(SIGUSR1, on_usr1, 0) < 0)
            return 2;
        int h = file_open(file, FILE_READ | FILE_WRITE);
        if (h < 0)
            return 3;
        int r = file_lock_wait(h, FILE_LOCK_EXCLUSIVE, 0, 0, 0);
        if (sig)
            return r == -EINTR ? 0 : 4;
        return r < 0 ? -r : 0;
    }
    return 255;
}

int main(int argc, char **argv)
{
    if (argc == 3)
        return helper(argv[1], argv[2]);
    snprintf(path, sizeof path, "/tmp/locktest-%ld", (long)getpid());
    test_basics();
    test_refusals();
    test_waiting();
    test_cap();
    test_posix();
    file_delete(path);
    printf("locktest: %s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures;
}
