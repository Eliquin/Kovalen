/*
 * threadtest - checks threads, thread-local storage, futexes and the
 * locks built on them (user/lib/thread.c, SYS_THREAD, SYS_FUTEX), and
 * SYS_SCHED. The kernel tests run it (src/proc/thread_test.c); it can
 * also be run by hand. Exit code 0 = every check passed.
 *
 *   threadtest           all the checks below, then "threadtest: ok"
 *   threadtest many N    create and join N threads, 32 at a time
 *   threadtest pthreadcalls   only the checks of the calls below
 *   threadtest requeuebucket  one sleeper hopped through scrambled words,
 *                        some hops within one bucket
 *   threadtest futexmany  many futexes at once in the shared buckets of
 *                        the kernel's futex table (K363): every wake
 *                        reaches only its own futex's sleepers, and as
 *                        many as it says
 *   threadtest requeuestorm MS  one sleeper moved from futex to futex
 *                        (bucket to bucket) by FUTEX_REQUEUE from several
 *                        threads for MS ms, then woken: exactly once (G2c)
 *   threadtest clearid   a clear-ID word that can be written wakes its
 *                        joiner as zero; one unmapped or made read-only
 *                        before the thread ends still wakes it, the word
 *                        left as it was (G4b; src/proc/thread_test.c
 *                        checks the log line)
 *   threadtest clearidshared   the same with the word in shared memory,
 *                        unmapped while the joiner sleeps on it: the
 *                        joiner's futex is named by the object, and the
 *                        wake still reaches it (K464)
 *   threadtest clearidstranger the word's shared object freed before the
 *                        thread ends: a sleeper on a new object at the
 *                        same place is not woken by its end (K868)
 *
 * Also the calls C libraries build pthreads on: THREAD_CREATE_EX and
 * clear ids, THREAD_EXIT_RANGE, FUTEX_WAIT_NS with bitsets, FUTEX_REQUEUE,
 * and thread names (THREAD_SET_NAME / THREAD_GET_NAME, K587).
 *
 * Helper modes, started by the checks themselves as child programs:
 *   blocked    threads blocked in every kind of wait; the parent kills it
 *   exitrace   threads spinning while one of them calls exit(42)
 *   crash      a thread dereferences NULL while the others spin
 *   deepcrash  a thread dereferences NULL two calls deep (the crash
 *              report lists its callers: src/proc/thread_test.c)
 *   lastexit   the main thread leaves first; the last thread's code wins
 *   spin       four threads burning CPU forever (suspend, priorities)
 *   suspendparent  try to suspend its own parent: must be refused
 */
#include "kovalen.h"

static int failures;

#define CHECK(condition)                                                    \
    do {                                                                    \
        if (!(condition)) {                                                 \
            printf("threadtest: FAILED line %d: %s\n", __LINE__, #condition); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

static int64_t parse_or(const char *text, int64_t fallback)
{
    int64_t value;
    return text != NULL && parse_int(text, &value) ? value : fallback;
}

/* ------------------------------------------------- basics and TLS -- */

static __thread int tls_counter = 7;            /* .tdata: starts at 7 */
static __thread uint64_t tls_zeros[16];         /* .tbss: starts zero  */
static __thread char tls_aligned[64] __attribute__((aligned(64)));

static int tls_worker(void *argument)
{
    int id = (int)(intptr_t)argument;
    uintptr_t aligned = (uintptr_t)tls_aligned;
    __asm__ ("" : "+r"(aligned));       /* really look: not folded away */
    if (tls_counter != 7 || (aligned & 63) != 0)
        return -1;
    tls_aligned[0] = (char)id;
    for (int i = 0; i < 16; i++)
        if (tls_zeros[i] != 0)
            return -2;
    for (int i = 0; i < 1000; i++) {
        tls_counter++;
        tls_zeros[i % 16] += (uint64_t)id;
        if (i % 100 == 0)
            yield();            /* let the others run in between */
    }
    if (tls_counter != 1007 || tls_zeros[3] != (uint64_t)id * 63)
        return -3;
    return 100 + id;
}

static void check_basics_and_tls(void)
{
    thread_t threads[8];
    for (int i = 0; i < 8; i++)
        CHECK(thread_create(&threads[i], tls_worker, (void *)(intptr_t)i) == 0);
    tls_counter = 50;           /* the main thread's copy only */
    for (int i = 0; i < 8; i++) {
        int code = -99;
        CHECK(thread_join(threads[i], &code) == 0);
        CHECK(code == 100 + i);
    }
    CHECK(tls_counter == 50);
    CHECK(thread_self() > 0);
    /* A joined handle is closed. */
    CHECK(thread_join(threads[0], NULL) == -EBADF);
}

/* ------------------------------------------------ thread names -- */

/* THREAD_SET_NAME / THREAD_GET_NAME (abi/thread.h, K587). */
static volatile uint32_t named_go;
static volatile int64_t named_id;

static int named_worker(void *argument)
{
    (void)argument;
    named_id = thread_self();
    futex_wake((volatile uint32_t *)&named_id, 1);
    while (named_go == 0)
        futex_wait(&named_go, 0, 1000);
    return 0;
}

static bool name_is(int64_t id, const char *expected)
{
    char name[THREAD_NAME_LENGTH_MAX + 1];
    long n = thread_get_name(id, name, sizeof name);
    if (n < 0 || strcmp(name, expected) != 0) {
        printf("threadtest: thread %ld is named \"%s\" (%ld), not \"%s\"\n", (long)id,
               n < 0 ? "" : name, n, expected);
        return false;
    }
    return n == (long)strlen(expected);
}

static void check_thread_names(void)
{
    /* A thread starts with its program's name; the caller may rename
     * itself, and "" gives the program's name back. */
    CHECK(name_is(0, "threadtest"));
    CHECK(thread_set_name(0, "tt-main") == 0);
    CHECK(name_is(0, "tt-main"));
    CHECK(name_is(thread_self(), "tt-main"));
    CHECK(thread_set_name(0, "") == 0);
    CHECK(name_is(0, "threadtest"));
    /* 31 bytes fit; 32 are refused whole, nothing cut. */
    char longest[THREAD_NAME_LENGTH_MAX + 2];
    memset(longest, 'a', sizeof longest);
    longest[THREAD_NAME_LENGTH_MAX] = '\0';
    CHECK(thread_set_name(0, longest) == 0);
    CHECK(name_is(0, longest));
    longest[THREAD_NAME_LENGTH_MAX] = 'b';
    longest[THREAD_NAME_LENGTH_MAX + 1] = '\0';
    CHECK(thread_set_name(0, longest) == -ENAMETOOLONG);
    CHECK(thread_get_name(0, longest, sizeof longest) == THREAD_NAME_LENGTH_MAX);
    /* Shown to people: controls, broken UTF-8 and the marks that turn
     * text around become '?'; good UTF-8 stays. */
    CHECK(thread_set_name(0, "tt\x1b[2J\x7f\xff\xe2\x80\xae!") == 0);
    CHECK(name_is(0, "tt?[2J????" "?!"));   /* split: no trigraph */
    CHECK(thread_set_name(0, "tt-\xc3\xbc") == 0);
    CHECK(name_is(0, "tt-\xc3\xbc"));
    /* Nor what shows as nothing: "tt<zero-width space>-main" would look
     * like "tt-main" in Task Manager. */
    CHECK(thread_set_name(0, "tt\xe2\x80\x8b-main\xef\xbb\xbf") == 0);
    CHECK(name_is(0, "tt?" "?" "?-main?" "??"));   /* split: no trigraph */
    CHECK(thread_set_name(0, "tt-\xc3\xbc") == 0);   /* back, for below */
    /* Bad pointers and sizes. */
    CHECK(thread_set_name(0, (const char *)0x1000) == -EFAULT);
    char small[4];
    CHECK(thread_get_name(0, small, sizeof small) == -ERANGE);
    CHECK(thread_get_name(0, (char *)0x1000, 32) == -EFAULT);
    /* Another thread of ours, by its id. */
    named_go = 0;
    named_id = 0;
    thread_t worker;
    CHECK(thread_create(&worker, named_worker, NULL) == 0);
    while (named_id == 0)
        futex_wait((volatile uint32_t *)&named_id, 0, 100);
    int64_t id = named_id;
    CHECK(name_is(id, "threadtest"));
    CHECK(thread_set_name(id, "tt-worker") == 0);
    CHECK(name_is(id, "tt-worker"));
    CHECK(name_is(0, "tt-\xc3\xbc"));         /* ours stayed */
    named_go = 1;
    futex_wake(&named_go, 1);
    CHECK(thread_join(worker, NULL) == 0);
    /* Ended, never ours (the kernel's first thread), no such thread:
     * -ESRCH, and nothing is named. */
    CHECK(thread_set_name(id, "tt-late") == -ESRCH);
    CHECK(thread_get_name(id, small, sizeof small) == -ESRCH);
    CHECK(thread_set_name(1, "tt-stolen") == -ESRCH);
    CHECK(thread_set_name(0x3fffffff, "tt-nobody") == -ESRCH);
    CHECK(thread_set_name(0, "") == 0);
}

/* ---------------------------------------------------- the locks -- */

#define WORKERS     8
#define INCREMENTS  20000

static mutex_t counter_lock = MUTEX_INIT;
static uint64_t counter;

static int increment_worker(void *argument)
{
    (void)argument;
    for (int i = 0; i < INCREMENTS; i++) {
        mutex_lock(&counter_lock);
        uint64_t v = counter;
        if (i % 1000 == 0)
            yield();            /* hold it across a switch: real contention */
        counter = v + 1;
        mutex_unlock(&counter_lock);
    }
    return 0;
}

static void check_mutex(void)
{
    thread_t t[WORKERS];
    counter = 0;
    for (int i = 0; i < WORKERS; i++)
        CHECK(thread_create(&t[i], increment_worker, NULL) == 0);
    for (int i = 0; i < WORKERS; i++)
        CHECK(thread_join(t[i], NULL) == 0);
    CHECK(counter == (uint64_t)WORKERS * INCREMENTS);
    CHECK(counter_lock.state == 0);
    CHECK(mutex_try_lock(&counter_lock));
    CHECK(!mutex_try_lock(&counter_lock));
    mutex_unlock(&counter_lock);
}

/* A queue of numbers between producers and consumers. */
#define QUEUE_SIZE 16
static mutex_t queue_lock = MUTEX_INIT;
static cond_t queue_not_empty = COND_INIT, queue_not_full = COND_INIT;
static int queue[QUEUE_SIZE], queue_head, queue_count;
static int64_t consumed_sum;

static int producer(void *argument)
{
    int base = (int)(intptr_t)argument;
    for (int i = 1; i <= 2000; i++) {
        mutex_lock(&queue_lock);
        while (queue_count == QUEUE_SIZE)
            cond_wait(&queue_not_full, &queue_lock);
        queue[(queue_head + queue_count++) % QUEUE_SIZE] = base + i;
        cond_signal(&queue_not_empty);
        mutex_unlock(&queue_lock);
    }
    return 0;
}

static int consumer(void *argument)
{
    int items = (int)(intptr_t)argument;
    int64_t sum = 0;
    for (int i = 0; i < items; i++) {
        mutex_lock(&queue_lock);
        while (queue_count == 0)
            cond_wait(&queue_not_empty, &queue_lock);
        sum += queue[queue_head];
        queue_head = (queue_head + 1) % QUEUE_SIZE;
        queue_count--;
        cond_signal(&queue_not_full);
        mutex_unlock(&queue_lock);
    }
    mutex_lock(&queue_lock);
    consumed_sum += sum;
    mutex_unlock(&queue_lock);
    return 0;
}

static void check_condvar(void)
{
    thread_t p[3], c[2];
    consumed_sum = 0;
    for (int i = 0; i < 2; i++)
        CHECK(thread_create(&c[i], consumer, (void *)(intptr_t)3000) == 0);
    for (int i = 0; i < 3; i++)
        CHECK(thread_create(&p[i], producer, (void *)(intptr_t)(i * 10000)) == 0);
    for (int i = 0; i < 3; i++)
        CHECK(thread_join(p[i], NULL) == 0);
    for (int i = 0; i < 2; i++)
        CHECK(thread_join(c[i], NULL) == 0);
    /* Sum of base + 1..2000 for bases 0, 10000, 20000. */
    int64_t expected = 3 * (2000 * 2001 / 2) + 2000LL * (0 + 10000 + 20000);
    CHECK(consumed_sum == expected);

    /* A timed wait nobody signals times out, holding the mutex again. */
    cond_t lonely = COND_INIT;
    mutex_lock(&queue_lock);
    CHECK(cond_wait_timeout(&lonely, &queue_lock, 20) == -ETIMEDOUT);
    CHECK(queue_lock.state != 0);
    mutex_unlock(&queue_lock);
}

static once_t once_control = ONCE_INIT;
static volatile uint32_t once_runs;

static void once_function(void)
{
    __atomic_add_fetch(&once_runs, 1, __ATOMIC_RELAXED);
    sleep_ms(5);                /* others arrive while it runs */
}

static int once_worker(void *argument)
{
    (void)argument;
    once(&once_control, once_function);
    return (int)once_runs;      /* it must be done when once() returns */
}

static void check_once(void)
{
    thread_t t[8];
    for (int i = 0; i < 8; i++)
        CHECK(thread_create(&t[i], once_worker, NULL) == 0);
    for (int i = 0; i < 8; i++) {
        int code = 0;
        CHECK(thread_join(t[i], &code) == 0);
        CHECK(code == 1);
    }
    CHECK(once_runs == 1);
}

static void check_futex_calls(void)
{
    static volatile uint32_t word = 5;
    CHECK(futex_wait(&word, 6, 1000) == -EAGAIN);
    CHECK(futex_wait(&word, 5, 10) == -ETIMEDOUT);
    CHECK(futex_wake(&word, 10) == 0);
    CHECK(futex_wait((volatile uint32_t *)((uintptr_t)&word + 1), 5, 0) == -EINVAL);
    CHECK(futex_wait((volatile uint32_t *)0x1000, 0, 0) == -EFAULT);
}

/* -------------------------------------------- many threads, limits -- */

static volatile uint32_t detached_left;

static int quick_worker(void *argument)
{
    return (int)(intptr_t)argument & 0xff;
}

static int detached_worker(void *argument)
{
    (void)argument;
    if (__atomic_sub_fetch(&detached_left, 1, __ATOMIC_RELEASE) == 0)
        futex_wake(&detached_left, 1);
    return 0;
}

/* Create and join `total` threads, `batch` at a time; false on a failure. */
static bool many_threads(int total, int batch)
{
    thread_t t[64];
    if (batch > 64)
        batch = 64;
    for (int done = 0; done < total; done += batch) {
        int n = total - done < batch ? total - done : batch;
        for (int i = 0; i < n; i++)
            if (thread_create_sized(&t[i], quick_worker, (void *)(intptr_t)(done + i),
                                    THREAD_STACK_MIN) != 0)
                return false;
        for (int i = 0; i < n; i++) {
            int code = -1;
            if (thread_join(t[i], &code) != 0 || code != ((done + i) & 0xff))
                return false;
        }
    }
    return true;
}

static void check_many_threads(void)
{
    CHECK(many_threads(2000, 32));

    /* Detached threads clean up after themselves. */
    detached_left = 500;
    for (int i = 0; i < 500; i++) {
        thread_t t;
        int err;
        while ((err = thread_create_sized(&t, detached_worker, NULL, THREAD_STACK_MIN)) == -EAGAIN)
            yield();            /* the limit: wait for some to finish */
        CHECK(err == 0);
        if (err != 0)
            return;
        CHECK(thread_detach(t) == 0);
    }
    uint32_t left;
    while ((left = __atomic_load_n(&detached_left, __ATOMIC_ACQUIRE)) != 0)
        futex_wait(&detached_left, left, 1000);
}

static volatile uint32_t gate;

static int gated_worker(void *argument)
{
    (void)argument;
    while (__atomic_load_n(&gate, __ATOMIC_ACQUIRE) == 0)
        futex_wait(&gate, 0, TIMEOUT_FOREVER);
    return 3;
}

static bool find_entry(int64_t pid, struct process_entry *out);
#define HANDLE_TABLE_ENTRIES 128        /* proc/object.h: per program */

static volatile uint32_t gated_left;

static int gated_worker_counted(void *argument)
{
    gated_worker(argument);
    if (__atomic_sub_fetch(&gated_left, 1, __ATOMIC_RELEASE) == 0)
        futex_wake(&gated_left, 1);
    return 0;
}

static void check_thread_limit(void)
{
    /* 100 joinable threads (each holds a handle; the table has 128)... */
    static thread_t t[100];
    int joinable = 0, err = 0;
    gate = 0;
    while (joinable < 100 &&
           (err = thread_create_sized(&t[joinable], gated_worker, NULL, THREAD_STACK_MIN)) == 0)
        joinable++;
    CHECK(joinable == 100);
    /* Then detached ones up to the thread limit: 256 per program, the
     * main thread included (proc/process.h). */
    int detached = 0;
    gated_left = 0;
    for (;;) {
        thread_t d;
        __atomic_add_fetch(&gated_left, 1, __ATOMIC_RELAXED);
        err = thread_create_sized(&d, gated_worker_counted, NULL, THREAD_STACK_MIN);
        if (err != 0) {
            __atomic_sub_fetch(&gated_left, 1, __ATOMIC_RELAXED);
            break;
        }
        thread_detach(d);
        detached++;
    }
    CHECK(err == -EAGAIN);
    CHECK(1 + joinable + detached == 256);
    __atomic_store_n(&gate, 1, __ATOMIC_RELEASE);
    futex_wake(&gate, UINT32_MAX);
    for (int i = 0; i < joinable; i++) {
        int code = 0;
        CHECK(thread_join(t[i], &code) == 0 && code == 3);
    }
    uint32_t left;
    while ((left = __atomic_load_n(&gated_left, __ATOMIC_ACQUIRE)) != 0)
        futex_wait(&gated_left, left, 1000);

    /* No free handle: THREAD_CREATE fails as a whole - no thread starts
     * (the count of this program's threads stays at 1). */
    int shm[HANDLE_TABLE_ENTRIES];
    int filled = 0;
    while (filled < HANDLE_TABLE_ENTRIES && (shm[filled] = shm_create(4096)) >= 0)
        filled++;
    thread_t extra;
    CHECK(thread_create(&extra, quick_worker, NULL) == -EMFILE);
    /* The gated threads said they were done just before they returned:
     * give them a moment to be gone. */
    struct process_entry e;
    for (int tries = 0; tries < 100 && !(find_entry(getpid(), &e) && e.threads == 1); tries++)
        sleep_ms(10);
    CHECK(find_entry(getpid(), &e) && e.threads == 1);
    for (int i = 0; i < filled; i++)
        handle_close(shm[i]);
}

/* Join with a timeout, and SYS_HANDLE_WAIT on a thread handle. */
static int sleeper(void *argument)
{
    sleep_ms((uint64_t)(intptr_t)argument);
    return 9;
}

static void check_join_timeout_and_wait(void)
{
    thread_t t;
    CHECK(thread_create(&t, sleeper, (void *)(intptr_t)200) == 0);
    CHECK(thread_join_timeout(t, NULL, 10) == -ETIMEDOUT);
    struct handle_wait w = { .handle = t, .wanted = HANDLE_READABLE };
    CHECK(handle_wait(&w, 1, 0) == 0);              /* not ended yet */
    CHECK(handle_wait(&w, 1, 5000) == 1 && (w.ready & HANDLE_READABLE));
    int code = 0;
    CHECK(thread_join(t, &code) == 0 && code == 9);
}

/* Two threads of one program wait for the same child: exactly one
 * collects it, the other hears -ECHILD (audit 2: both released it and the
 * kernel panicked). */
static volatile int64_t waiter_pid;
static int child_waiter(void *argument)
{
    int code = -1;
    int64_t r = wait_child(waiter_pid, &code);
    *(int64_t *)argument = r == waiter_pid ? code : r;
    return 0;
}

static void check_two_waiters(void)
{
    for (int round = 0; round < 10; round++) {
        const char *argv[] = { "threadtest", "nap" };
        waiter_pid = spawn("threadtest", argv, 2);
        CHECK(waiter_pid > 0);
        if (waiter_pid <= 0)
            return;
        int64_t got[2] = { 0, 0 };
        thread_t t[2];
        CHECK(thread_create(&t[0], child_waiter, &got[0]) == 0);
        CHECK(thread_create(&t[1], child_waiter, &got[1]) == 0);
        thread_join(t[0], NULL);
        thread_join(t[1], NULL);
        bool one = (got[0] == 7 && got[1] == -ECHILD) || (got[1] == 7 && got[0] == -ECHILD);
        CHECK(one);
        if (!one) {
            printf("  two waiters: %ld and %ld\n", (long)got[0], (long)got[1]);
            return;
        }
    }
}

/* Many threads using malloc at once. */
static int malloc_worker(void *argument)
{
    unsigned seed = (unsigned)(uintptr_t)argument * 2654435761u;
    void *blocks[32] = { 0 };
    for (int i = 0; i < 3000; i++) {
        seed = seed * 1103515245u + 12345u;
        int slot = (int)(seed >> 16) % 32;
        free(blocks[slot]);
        size_t size = (seed >> 8) % 3000 + 1;
        blocks[slot] = malloc(size);
        if (blocks[slot] == NULL)
            return 1;
        memset(blocks[slot], slot, size);
    }
    for (int i = 0; i < 32; i++)
        free(blocks[i]);
    return 0;
}

static void check_malloc_threads(void)
{
    thread_t t[6];
    for (int i = 0; i < 6; i++)
        CHECK(thread_create(&t[i], malloc_worker, (void *)(intptr_t)(i + 1)) == 0);
    for (int i = 0; i < 6; i++) {
        int code = 1;
        CHECK(thread_join(t[i], &code) == 0 && code == 0);
    }
    malloc_check();             /* stops the program if the heap is damaged */
}

/* One thread changes the working directory while another reads it: the
 * reader must always see one whole name, never a mix of the two (the
 * kernel copies it under a lock). */
static volatile uint32_t cwd_stop;

static int cwd_changer(void *argument)
{
    (void)argument;
    for (int i = 0; !cwd_stop; i++)
        chdir(i % 2 ? "/bin" : "/res/defaults");
    return 0;
}

static void check_cwd_race(void)
{
    thread_t t;
    cwd_stop = 0;
    CHECK(thread_create(&t, cwd_changer, NULL) == 0);
    int bad = 0;
    for (int i = 0; i < 5000; i++) {
        char cwd[FILE_PATH_MAX];
        if (getcwd(cwd, sizeof cwd) < 0 ||
            (strcmp(cwd, "/bin") != 0 && strcmp(cwd, "/res/defaults") != 0 &&
             strcmp(cwd, "/") != 0))
            bad++;
    }
    cwd_stop = 1;
    CHECK(thread_join(t, NULL) == 0);
    CHECK(bad == 0);
    chdir("/");
}

/* ------------------------------------------- whole-program endings -- */

static int run_child(const char *mode, int64_t kill_after_ms)
{
    const char *argv[] = { "threadtest", mode };
    int64_t pid = spawn("threadtest", argv, 2);
    if (pid < 0)
        return (int)pid;
    if (kill_after_ms >= 0) {
        sleep_ms((uint64_t)kill_after_ms);
        if (kill(pid) != 0)
            return -12345;
    }
    int code = 0;
    if (wait_child(pid, &code) < 0)
        return -23456;
    return code;
}

static void check_program_endings(void)
{
    CHECK(run_child("blocked", 100) == EXIT_KILLED);
    CHECK(run_child("spin", 50) == EXIT_KILLED);
    CHECK(run_child("exitrace", -1) == 42);
    CHECK(run_child("crash", -1) == EXIT_CRASHED(14));
    CHECK(run_child("lastexit", -1) == 7);
    CHECK(run_child("suspendparent", -1) == 0);
}

/* Find a program in the process list; false if it is not there. */
static bool find_entry(int64_t pid, struct process_entry *out)
{
    static struct process_entry list[PROCESS_LIST_MAX];
    long n = process_list(list, PROCESS_LIST_MAX);
    for (long i = 0; i < n; i++)
        if (list[i].pid == pid) {
            *out = list[i];
            return true;
        }
    return false;
}

static void check_sched(void)
{
    CHECK(sched_get_priority(0) == PRIORITY_NORMAL);
    CHECK(sched_set_priority(0, PRIORITY_LOW) == 0);
    CHECK(sched_get_priority(0) == PRIORITY_LOW);
    CHECK(sched_set_priority(0, PRIORITY_NORMAL) == 0);
    CHECK(sched_set_priority(0, 4) == -EINVAL);
    CHECK(process_suspend(0) == -EINVAL);
    CHECK(process_suspend(999999) == -ESRCH);

    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;
    CHECK(sched_set_priority(0, PRIORITY_HIGH) == (root ? 0 : -EPERM));
    CHECK(sched_set_priority(0, PRIORITY_NORMAL) == 0);

    /* A child with four spinning threads: suspend it, see it stop using
     * CPU time, resume it, see it go on; its priority follows. */
    const char *argv[] = { "threadtest", "spin" };
    int64_t pid = spawn("threadtest", argv, 2);
    CHECK(pid > 0);
    if (pid <= 0)
        return;
    sleep_ms(50);
    struct process_entry e;
    CHECK(find_entry(pid, &e) && e.threads == 5);
    CHECK(sched_set_priority(pid, PRIORITY_IDLE) == 0);
    CHECK(find_entry(pid, &e) && PROCESS_ENTRY_PRIORITY(e.flags) == PRIORITY_IDLE);
    CHECK(process_suspend(pid) == 0);
    sleep_ms(30);               /* everything that was running has stopped */
    CHECK(find_entry(pid, &e) && (e.flags & PROCESS_ENTRY_SUSPENDED));
    uint64_t before = e.cpu_time_ms;
    sleep_ms(200);
    CHECK(find_entry(pid, &e) && e.cpu_time_ms <= before + 2);
    CHECK(process_resume(pid) == 0);
    sleep_ms(200);
    CHECK(find_entry(pid, &e) && !(e.flags & PROCESS_ENTRY_SUSPENDED));
    /* Suspend again and kill it while suspended: the kill must win. */
    CHECK(process_suspend(pid) == 0);
    CHECK(kill(pid) == 0);
    int code = 0;
    CHECK(wait_child(pid, &code) >= 0 && code == EXIT_KILLED);
}

/* ------------------------------------------------- helper modes -- */

static volatile uint32_t never;         /* nobody ever changes it */
static mutex_t held = MUTEX_INIT;
static cond_t never_signalled = COND_INIT;

static int block_futex(void *a)
{
    (void)a;
    while (never == 0)
        futex_wait(&never, 0, TIMEOUT_FOREVER);
    return 0;
}
static int block_mutex(void *a) { (void)a; mutex_lock(&held); return 0; }
static int block_cond(void *a)
{
    (void)a;
    mutex_t m = MUTEX_INIT;
    mutex_lock(&m);
    while (never == 0)
        cond_wait(&never_signalled, &m);
    return 0;
}
static int block_sleep(void *a)
{
    (void)a;
    while (never == 0)
        sleep_ms(100000);
    return 0;
}
static int block_join(void *a)
{
    thread_t other;
    (void)a;
    if (thread_create(&other, block_futex, NULL) == 0)
        thread_join(other, NULL);
    return 0;
}
static int spin_forever(void *a)
{
    (void)a;
    for (volatile uint64_t i = 0; never == 0; i++)
        ;
    return 0;
}

static int mode_blocked(void)
{
    thread_t t;
    mutex_lock(&held);          /* block_mutex waits on it forever */
    int (*kinds[])(void *) = { block_futex, block_mutex, block_cond, block_sleep, block_join };
    for (int i = 0; i < 10; i++)
        if (thread_create(&t, kinds[i % 5], NULL) != 0)
            return 1;
    for (;;)
        futex_wait(&never, 0, TIMEOUT_FOREVER);
}

static int exit_soon(void *a) { (void)a; sleep_ms(20); exit(42); }

static int mode_exitrace(void)
{
    thread_t t;
    for (int i = 0; i < 4; i++)
        if (thread_create(&t, spin_forever, NULL) != 0)
            return 1;
    if (thread_create(&t, exit_soon, NULL) != 0)
        return 1;
    for (;;)
        yield();
}

static int crash_soon(void *a)
{
    (void)a;
    sleep_ms(20);
    *(volatile int *)0 = 1;     /* page fault: ends the whole program */
    return 0;
}

/* For the crash report's list of callers (K44): a thread that crashes
 * two calls deep, in functions that keep their frames (not inlined, not
 * tail calls: each uses the result of its call). */
static volatile int deep_depth;

static __attribute__((noinline)) int crash_deepest(int n)
{
    deep_depth = n;
    *(volatile int *)(uintptr_t)deep_depth = n;     /* NULL: a page fault */
    return deep_depth + 1;
}

static __attribute__((noinline)) int crash_deeper(int n)
{
    return crash_deepest(n - 1) + deep_depth;
}

static int crash_deep(void *a)
{
    (void)a;
    return crash_deeper(1) + deep_depth;
}

static int mode_deepcrash(void)
{
    thread_t t;
    if (thread_create(&t, crash_deep, NULL) != 0)
        return 1;
    thread_join(t, NULL);
    return 2;                   /* not reached: the crash ends the program */
}

static int mode_crash(void)
{
    thread_t t;
    for (int i = 0; i < 3; i++)
        if (thread_create(&t, spin_forever, NULL) != 0)
            return 1;
    if (thread_create(&t, crash_soon, NULL) != 0)
        return 1;
    for (;;)
        sleep_ms(1000);
}

static int last_one(void *a) { (void)a; sleep_ms(30); thread_exit(7); }

static int mode_lastexit(void)
{
    thread_t t;
    if (thread_create(&t, last_one, NULL) != 0)
        return 1;
    thread_detach(t);
    thread_exit(1);             /* not the last: the program goes on */
}

static int mode_spin(void)
{
    thread_t t;
    for (int i = 0; i < 4; i++)
        if (thread_create(&t, spin_forever, NULL) != 0)
            return 1;
    for (;;)
        sleep_ms(1000);
}

/* ------------------- THREAD_CREATE_EX, clear ids, FUTEX_WAIT_NS ... -- */
/*
 * The calls a C library like musl builds pthreads on (abi/thread.h). The
 * raw threads below have no TLS of their own (tls 0), so they use only
 * system calls and atomics - no printf, no errno.
 */

#define RAW_STACK (64 * 1024)

struct raw_start {
    volatile uint32_t id_seen;      /* what the thread's THREAD_SELF says */
    volatile uint32_t set_id;       /* THREAD_CREATE_EX writes it          */
    volatile uint32_t clear_id;     /* zeroed and woken at its end         */
    volatile uint32_t go;
    int               exit_code;
    int               set_own_clear;/* THREAD_SET_CLEAR_ID itself          */
    void             *unmap_base;   /* THREAD_EXIT_RANGE                   */
    size_t            unmap_length;
};

__attribute__((noreturn)) static void raw_entry(void *argument)
{
    struct raw_start *s = argument;
    s->id_seen = (uint32_t)syscall1(SYS_THREAD, THREAD_SELF);
    if (s->set_own_clear)
        syscall2(SYS_THREAD, THREAD_SET_CLEAR_ID, &s->clear_id);
    while (__atomic_load_n(&s->go, __ATOMIC_ACQUIRE) == 0)
        syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)&s->go, 0, TIMEOUT_FOREVER, 0);
    if (s->unmap_base != NULL)
        syscall4(SYS_THREAD, THREAD_EXIT_RANGE, s->exit_code, s->unmap_base, s->unmap_length);
    syscall3(SYS_THREAD, THREAD_EXIT, s->exit_code, 0);
    __builtin_unreachable();
}

static int64_t raw_create(struct raw_start *s, void *stack, size_t size, bool with_set,
                          bool with_clear)
{
    struct thread_create r = {
        .entry = (uint64_t)(uintptr_t)raw_entry, .argument = (uint64_t)(uintptr_t)s,
        .stack_top = ((uint64_t)(uintptr_t)stack + size) & ~15ull,
        .set_id = with_set ? (uint64_t)(uintptr_t)&s->set_id : 0,
        .clear_id = with_clear ? (uint64_t)(uintptr_t)&s->clear_id : 0,
    };
    return syscall2(SYS_THREAD, THREAD_CREATE_EX, &r);
}

static void raw_release(struct raw_start *s)
{
    __atomic_store_n(&s->go, 1, __ATOMIC_RELEASE);
    syscall3(SYS_FUTEX, FUTEX_WAKE, &s->go, 1);
}

/* Wait (at most 5 s) until the thread's clear_id word is 0. */
static bool raw_wait_cleared(struct raw_start *s)
{
    uint64_t end = uptime_ns() + 5000000000ull;
    for (;;) {
        uint32_t v = __atomic_load_n(&s->clear_id, __ATOMIC_ACQUIRE);
        if (v == 0)
            return true;
        if (uptime_ns() > end)
            return false;
        syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)&s->clear_id, v, 100000000ull, 0);
    }
}

static void check_thread_create_ex(void)
{
    /* set_id before the call returns, clear_id at the end. */
    static struct raw_start s;
    void *stack = malloc(RAW_STACK);
    CHECK(stack != NULL);
    s.clear_id = 0xffffffffu;
    s.exit_code = 3;
    int64_t id = raw_create(&s, stack, RAW_STACK, true, true);
    CHECK(id > 0);
    CHECK(s.set_id == (uint32_t)id);    /* written before it returned */
    CHECK(id < (1 << 30));              /* K234: ids fit C libraries' words */
    raw_release(&s);
    CHECK(raw_wait_cleared(&s));
    CHECK(s.id_seen == (uint32_t)id);
    free(stack);                        /* safe: the word was cleared */

    /* THREAD_SET_CLEAR_ID from the thread itself. */
    static struct raw_start t;
    stack = malloc(RAW_STACK);
    t.clear_id = 0xffffffffu;
    t.set_own_clear = 1;
    id = raw_create(&t, stack, RAW_STACK, false, false);
    CHECK(id > 0);
    raw_release(&t);
    CHECK(raw_wait_cleared(&t));
    CHECK(t.id_seen == (uint32_t)id);
    free(stack);

    /* Bad requests. */
    struct thread_create bad = { .entry = (uint64_t)(uintptr_t)raw_entry,
                                 .stack_top = ((uint64_t)(uintptr_t)&bad) & ~15ull, .flags = 1 };
    CHECK(syscall2(SYS_THREAD, THREAD_CREATE_EX, &bad) == -EINVAL);
    bad.flags = 0;
    bad.clear_id = 2;                   /* misaligned */
    CHECK(syscall2(SYS_THREAD, THREAD_CREATE_EX, &bad) == -EINVAL);
    bad.clear_id = 0;
    bad.set_id = 0x1000;                /* not writable */
    CHECK(syscall2(SYS_THREAD, THREAD_CREATE_EX, &bad) == -EFAULT);
    CHECK(syscall2(SYS_THREAD, THREAD_CREATE_EX, (void *)0x1000) == -EFAULT);
    CHECK(syscall2(SYS_THREAD, THREAD_SET_CLEAR_ID, 6) == -EINVAL);
    /* The main thread may set and clear its own. */
    CHECK(syscall2(SYS_THREAD, THREAD_SET_CLEAR_ID, &s.clear_id) ==
          syscall1(SYS_THREAD, THREAD_SELF));
    CHECK(syscall2(SYS_THREAD, THREAD_SET_CLEAR_ID, 0) > 0);
}

static void check_thread_exit_range(void)
{
    /* A stack of two mappings (a protected guard page below it, as
     * musl makes them): THREAD_EXIT_RANGE frees both. */
    int error = 0;
    size_t size = RAW_STACK + 4096;
    uint8_t *base = memory_map_ex(NULL, size, MEMORY_READ | MEMORY_WRITE,
                                  MEMORY_PRIVATE | MEMORY_ANONYMOUS, -1, 0, &error);
    CHECK(base != NULL);
    if (base == NULL)
        return;
    CHECK(memory_protect(base, 4096, 0) == 0);
    /* The start block lives outside the stack (it is read after). */
    static struct raw_start s;
    s.clear_id = 0xffffffffu;
    s.unmap_base = base;
    s.unmap_length = size;
    int64_t id = raw_create(&s, base + 4096, RAW_STACK, false, true);
    CHECK(id > 0);
    raw_release(&s);
    CHECK(raw_wait_cleared(&s));
    /* Gone: the kernel can't read a word there any more. */
    CHECK(futex_wait((volatile uint32_t *)(base + 8192), 0, 0) == -EFAULT);
    CHECK(futex_wait((volatile uint32_t *)(base + size - 64), 0, 0) == -EFAULT);
}

static volatile uint32_t ns_word, mask_woken;

static int mask_sleeper(void *argument)
{
    uint64_t mask = (uint64_t)(uintptr_t)argument;
    int r = (int)syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)&ns_word, 0, 3000000000ull, mask);
    if (r == 0)
        __atomic_add_fetch(&mask_woken, 1, __ATOMIC_RELEASE);
    return r == 0 ? 0 : 1;
}

/* Give the threads just started time to fall asleep in their futex. */
static void let_them_sleep(void)
{
    sleep_ms(100);
}

/* ------------------------------------------ clear-ID words (G4b) -- */
/*
 * A joiner sleeps on a raw thread's clear-ID word; the thread ends. With
 * the word writable the joiner wakes and finds 0. With the word's page
 * unmapped or made read-only while the joiner sleeps, the kernel can't
 * write it, but must still wake the joiner (abi/thread.h) - before, it
 * slept until its timeout (forever, in a C library's pthread_join).
 */

enum clearid_case { CLEARID_NORMAL, CLEARID_UNMAPPED, CLEARID_READ_ONLY,
                    CLEARID_SHARED_UNMAPPED };   /* K464: `threadtest clearidshared` */

static volatile uint32_t *clearid_word;
static volatile int64_t clearid_wait_result;

static int clearid_joiner(void *argument)
{
    (void)argument;
    /* 5 s: far longer than the test needs; -ETIMEDOUT means "not woken". */
    clearid_wait_result = syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)(uintptr_t)clearid_word,
                                   1, 5000000000ull, 0);
    return 0;
}

/* One round; false if the joiner was not yet asleep when the page went
 * (it then saw -EFAULT: nothing proven, the caller tries again). */
static bool clearid_round(enum clearid_case which)
{
    int error = 0;
    /* K464: the word in shared memory, so the joiner's futex is named by
     * the object (abi/thread.h); kept (its handle open) until the end, so
     * the object outlives the unmapping, as one another program maps
     * would. */
    int shm = which == CLEARID_SHARED_UNMAPPED ? shm_create(4096) : -1;
    uint8_t *page = which == CLEARID_SHARED_UNMAPPED
                        ? (shm >= 0 ? shm_map(shm, MAP_READ | MAP_WRITE, &error) : NULL)
                        : memory_map_ex(NULL, 4096, MEMORY_READ | MEMORY_WRITE,
                                        MEMORY_PRIVATE | MEMORY_ANONYMOUS, -1, 0, &error);
    CHECK(page != NULL);
    void *stack = malloc(RAW_STACK);
    CHECK(stack != NULL);
    if (page == NULL || stack == NULL) {
        free(stack);
        if (shm >= 0)
            handle_close(shm);
        return true;
    }
    clearid_word = (volatile uint32_t *)(page + 64);
    *clearid_word = 1;
    clearid_wait_result = 1;                /* not returned yet */
    static struct raw_start s;
    memset(&s, 0, sizeof s);
    s.exit_code = 5;
    struct thread_create r = {
        .entry = (uint64_t)(uintptr_t)raw_entry, .argument = (uint64_t)(uintptr_t)&s,
        .stack_top = ((uint64_t)(uintptr_t)stack + RAW_STACK) & ~15ull,
        .clear_id = (uint64_t)(uintptr_t)clearid_word,
    };
    CHECK(syscall2(SYS_THREAD, THREAD_CREATE_EX, &r) > 0);
    thread_t joiner;
    CHECK(thread_create(&joiner, clearid_joiner, NULL) == 0);
    let_them_sleep();
    if (which == CLEARID_UNMAPPED || which == CLEARID_SHARED_UNMAPPED)
        CHECK(memory_unmap(page) == 0);
    else if (which == CLEARID_READ_ONLY)
        CHECK(memory_protect(page, 4096, MEMORY_READ) == 0);
    uint64_t start = uptime_ns();
    raw_release(&s);                        /* it ends: the kernel's turn */
    int code = -1;
    CHECK(thread_join(joiner, &code) == 0);
    uint64_t took = uptime_ns() - start;
    bool conclusive = clearid_wait_result != -EFAULT;
    printf("threadtest clearid: case %d: wait %ld, word %u, %lu ms\n", (int)which,
           (long)clearid_wait_result,
           which == CLEARID_UNMAPPED || which == CLEARID_SHARED_UNMAPPED ? 0u : *clearid_word,
           (unsigned long)(took / 1000000));
    if (conclusive) {
        CHECK(clearid_wait_result == 0);    /* woken, not timed out */
        CHECK(took < 4000000000ull);
        if (which == CLEARID_NORMAL)
            CHECK(*clearid_word == 0);
        else if (which == CLEARID_READ_ONLY)
            CHECK(*clearid_word == 1);      /* left as it was */
    }
    /* Its stack may go once the raw thread has left the program (in an
     * inconclusive round nothing else says it has). */
    struct process_entry e;
    for (int i = 0; i < 500 && !(find_entry(getpid(), &e) && e.threads == 1); i++)
        sleep_ms(10);
    CHECK(find_entry(getpid(), &e) && e.threads == 1);
    free(stack);
    if (which != CLEARID_UNMAPPED && which != CLEARID_SHARED_UNMAPPED)
        CHECK(memory_unmap(page) == 0);
    if (shm >= 0)
        CHECK(handle_close(shm) == 0);
    return conclusive;
}

/* K464: the word in shared memory, unmapped while the joiner sleeps:
 * the joiner's futex is named by the object, and the kernel's wake must
 * still reach it (before, it slept for its whole 5 s). */
static int mode_clearidshared(void)
{
    int tries = 0;
    while (!clearid_round(CLEARID_SHARED_UNMAPPED) && ++tries < 5)
        ;
    CHECK(tries < 5);
    printf("threadtest clearidshared: done (%d retries), %d failure(s)\n", tries, failures);
    return failures != 0;
}

/*
 * K868: a thread's clear-ID word was in shared memory object X, which is
 * then unmapped and freed (its last handle closed) before the thread
 * ends. The kernel remembers X's futex name; a new object Y made right
 * after may get X's very address in the kernel's heap. A sleeper on Y at
 * the same offset is a stranger to the thread: its end must not wake it.
 * (Before, the name was only X's address and the offset, and the wake
 * reached the stranger once.) X's old user address is mapped over with
 * private memory at once, so the wake by address can't reach Y either.
 * Several rounds, as the heap may not hand X's place to Y every time;
 * the stranger waits 1.5 s and must time out every round.
 */
static volatile uint32_t *stranger_word;
static volatile int64_t stranger_result;

static int stranger_sleeper(void *argument)
{
    (void)argument;
    stranger_result = syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)(uintptr_t)stranger_word,
                               1, 1500000000ull, 0);
    return 0;
}

static int mode_clearidstranger(void)
{
    int woken = 0, rounds = 0;
    for (int round = 0; round < 8; round++) {
        int error = 0;
        int x = shm_create(4096);
        uint8_t *x_page = x >= 0 ? shm_map(x, MAP_READ | MAP_WRITE, &error) : NULL;
        void *stack = malloc(RAW_STACK);
        CHECK(x_page != NULL && stack != NULL);
        if (x_page == NULL || stack == NULL)
            return 1;
        volatile uint32_t *x_word = (volatile uint32_t *)(x_page + 64);
        *x_word = 1;
        static struct raw_start s;
        memset(&s, 0, sizeof s);
        struct thread_create r = {
            .entry = (uint64_t)(uintptr_t)raw_entry, .argument = (uint64_t)(uintptr_t)&s,
            .stack_top = ((uint64_t)(uintptr_t)stack + RAW_STACK) & ~15ull,
            .clear_id = (uint64_t)(uintptr_t)x_word,
        };
        CHECK(syscall2(SYS_THREAD, THREAD_CREATE_EX, &r) > 0);
        /* X goes: unmapped, its address taken by private memory, its
         * handle closed - nothing holds it any more. */
        CHECK(memory_unmap(x_page) == 0);
        uint8_t *cover = memory_map_ex(x_page, 4096, MEMORY_READ | MEMORY_WRITE,
                                       MEMORY_PRIVATE | MEMORY_ANONYMOUS | MEMORY_FIXED, -1, 0,
                                       &error);
        CHECK(cover == x_page);
        CHECK(handle_close(x) == 0);
        /* Y, made at once, and a stranger asleep on it at the same offset. */
        int y = shm_create(4096);
        uint8_t *y_page = y >= 0 ? shm_map(y, MAP_READ | MAP_WRITE, &error) : NULL;
        CHECK(y_page != NULL);
        if (y_page == NULL)
            return 1;
        stranger_word = (volatile uint32_t *)(y_page + 64);
        *stranger_word = 1;
        stranger_result = 1;
        thread_t sleeper;
        CHECK(thread_create(&sleeper, stranger_sleeper, NULL) == 0);
        let_them_sleep();
        raw_release(&s);                    /* the thread ends: its clear-ID wake */
        CHECK(thread_join(sleeper, NULL) == 0);
        rounds++;
        if (stranger_result == 0)
            woken++;
        else
            CHECK(stranger_result == -ETIMEDOUT);
        struct process_entry e;
        for (int i = 0; i < 500 && !(find_entry(getpid(), &e) && e.threads == 1); i++)
            sleep_ms(10);
        free(stack);
        CHECK(memory_unmap(cover) == 0);
        CHECK(memory_unmap(y_page) == 0);
        CHECK(handle_close(y) == 0);
    }
    CHECK(woken == 0);
    printf("threadtest clearidstranger: %d rounds, the stranger woken in %d, %d failure(s)\n",
           rounds, woken, failures);
    return failures != 0;
}

static int mode_clearid(void)
{
    static const char *const names[] = { "normal", "unmapped", "read-only" };
    for (int which = CLEARID_NORMAL; which <= CLEARID_READ_ONLY; which++) {
        int tries = 0;
        while (!clearid_round((enum clearid_case)which) && ++tries < 5)
            ;
        CHECK(tries < 5);
        printf("threadtest clearid: %s: done (%d retries)\n", names[which], tries);
    }
    printf("threadtest clearid: %d failure(s)\n", failures);
    return failures != 0;
}

static void check_futex_ns_and_bitset(void)
{
    /* Relative nanosecond timeouts: not shorter than asked, not much
     * longer. */
    ns_word = 0;
    uint64_t t0 = uptime_ns();
    CHECK(syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)&ns_word, 0, 3000000ull, 0) == -ETIMEDOUT);
    uint64_t took = uptime_ns() - t0;
    CHECK(took >= 3000000ull && took < 500000000ull);
    /* Absolute, monotonic: in the past is at once; 5 ms ahead waits. */
    CHECK(syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)&ns_word, 0, 1,
                   (uint64_t)FUTEX_NS_ABSOLUTE << 32) == -ETIMEDOUT);
    t0 = uptime_ns();
    CHECK(syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)&ns_word, 0, t0 + 5000000ull,
                   (uint64_t)FUTEX_NS_ABSOLUTE << 32) == -ETIMEDOUT);
    CHECK(uptime_ns() - t0 >= 5000000ull);
    /* Absolute, real time: 2 ms from the real-time clock's now. */
    uint64_t real = 0;
    CHECK(clock_get_ns(CLOCK_ID_REALTIME, &real) == 0);
    t0 = uptime_ns();
    CHECK(syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)&ns_word, 0, real + 2000000ull,
                   (uint64_t)(FUTEX_NS_ABSOLUTE | FUTEX_NS_REALTIME) << 32) == -ETIMEDOUT);
    CHECK(uptime_ns() - t0 >= 1000000ull);
    /* The word differs: -EAGAIN. Bad flags: -EINVAL. */
    CHECK(syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)&ns_word, 1, 1000000ull, 0) == -EAGAIN);
    CHECK(syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)&ns_word, 0, 1000000ull,
                   8ull << 32) == -EINVAL);

    /* Bitsets: sleepers with masks 1 and 2; a wake with mask 2 wakes
     * only the second; a wake with mask 0 (all) the first. */
    thread_t a, b;
    mask_woken = 0;
    CHECK(thread_create(&a, mask_sleeper, (void *)1) == 0);
    CHECK(thread_create(&b, mask_sleeper, (void *)2) == 0);
    let_them_sleep();
    CHECK(syscall4(SYS_FUTEX, FUTEX_WAKE_MASK, (uint64_t)&ns_word, 10, 4) == 0);
    CHECK(syscall4(SYS_FUTEX, FUTEX_WAKE_MASK, (uint64_t)&ns_word, 10, 2) == 1);
    int code = -1;
    CHECK(thread_join(b, &code) == 0 && code == 0);
    CHECK(syscall4(SYS_FUTEX, FUTEX_WAKE_MASK, (uint64_t)&ns_word, 10, 0) == 1);
    CHECK(thread_join(a, &code) == 0 && code == 0);
    CHECK(mask_woken == 2);
}

static volatile uint32_t rq_from, rq_to, rq_woken;

static int rq_sleeper(void *argument)
{
    (void)argument;
    int r = (int)syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)&rq_from, 0, 5000000000ull, 0);
    if (r == 0)
        __atomic_add_fetch(&rq_woken, 1, __ATOMIC_RELEASE);
    return r == 0 ? 0 : 1;
}

static void check_futex_requeue(void)
{
    rq_from = 0;
    rq_to = 0;
    rq_woken = 0;
    thread_t t[4];
    for (int i = 0; i < 4; i++)
        CHECK(thread_create(&t[i], rq_sleeper, NULL) == 0);
    let_them_sleep();
    /* A compare that fails does nothing. */
    CHECK(syscall5(SYS_FUTEX, FUTEX_REQUEUE, (uint64_t)&rq_from, 1 | (3ull << 32),
                   (uint64_t)&rq_to, FUTEX_REQUEUE_COMPARE | 7) == -EAGAIN);
    /* Wake one, move three: they no longer answer on rq_from. */
    CHECK(syscall5(SYS_FUTEX, FUTEX_REQUEUE, (uint64_t)&rq_from, 1 | (3ull << 32),
                   (uint64_t)&rq_to, FUTEX_REQUEUE_COMPARE | 0) == 4);
    sleep_ms(20);
    CHECK(rq_woken == 1);
    CHECK(futex_wake(&rq_from, 10) == 0);
    CHECK(futex_wake(&rq_to, 2) == 2);
    CHECK(futex_wake(&rq_to, 10) == 1);
    for (int i = 0; i < 4; i++) {
        int code = -1;
        CHECK(thread_join(t[i], &code) == 0 && code == 0);
    }
    CHECK(rq_woken == 4);
    /* Misaligned: -EINVAL. Bad compare flags: -EINVAL. */
    CHECK(syscall5(SYS_FUTEX, FUTEX_REQUEUE, (uint64_t)&rq_from + 1, 1, (uint64_t)&rq_to, 0) ==
          -EINVAL);
    CHECK(syscall5(SYS_FUTEX, FUTEX_REQUEUE, (uint64_t)&rq_from, 1, (uint64_t)&rq_to,
                   4ull << 32) == -EINVAL);
}

/* A requeued sleeper that times out leaves the futex it was moved to
 * cleanly (the waiter's bucket changed under it). */
static int rq_timeout_sleeper(void *argument)
{
    (void)argument;
    return (int)syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)&rq_from, 0, 150000000ull, 0);
}

static void check_futex_requeue_timeout(void)
{
    rq_from = 0;
    thread_t t[8];
    for (int i = 0; i < 8; i++)
        CHECK(thread_create(&t[i], rq_timeout_sleeper, NULL) == 0);
    let_them_sleep();
    CHECK(syscall5(SYS_FUTEX, FUTEX_REQUEUE, (uint64_t)&rq_from, 0 | (8ull << 32),
                   (uint64_t)&rq_to, 0) == 8);
    for (int i = 0; i < 8; i++) {
        int code = 0;
        CHECK(thread_join(t[i], &code) == 0 && code == -ETIMEDOUT);
    }
    CHECK(futex_wake(&rq_to, 100) == 0);   /* nobody left behind */
}

/* K856: a requeue onto the very word it moves from (from == to) with a
 * huge count. The kernel once moved each sleeper to the back of the same
 * list, met it again and went on until the count ran out - with
 * interrupts off. Now the sleepers stay where they are and are counted
 * once each; the call returns at once. */
static void check_futex_requeue_onto_itself(void)
{
    rq_from = 0;
    rq_woken = 0;
    thread_t t[2];
    for (int i = 0; i < 2; i++)
        CHECK(thread_create(&t[i], rq_sleeper, NULL) == 0);
    let_them_sleep();
    uint64_t started = uptime_ms();
    long r = syscall5(SYS_FUTEX, FUTEX_REQUEUE, (uint64_t)&rq_from, 0 | (1000000ull << 32),
                      (uint64_t)&rq_from, 0);
    uint64_t took = uptime_ms() - started;
    if (r != 2 || took > 1000)
        printf("threadtest: requeue onto itself gave %ld in %lu ms\n", r, (unsigned long)took);
    CHECK(r == 2);
    CHECK(took <= 1000);
    CHECK(futex_wake(&rq_from, 10) == 2);  /* still there, once each */
    for (int i = 0; i < 2; i++) {
        int code = -1;
        CHECK(thread_join(t[i], &code) == 0 && code == 0);
    }
    CHECK(rq_woken == 2);
}

/* ------------------------- requeues within one bucket (outside review) -- */
/*
 * One sleeper hopped by FUTEX_REQUEUE through RB_HOPS words picked in a
 * scrambled order from RB_WORDS. Neighbouring words never share a bucket
 * (Fibonacci hashing spreads them), but words picked at random do about
 * once in 256 hops, so among 4095 some hop is within one bucket (the
 * kernel test checks the counts: a move that did not cross). Such a move
 * takes one lock and puts the waiter at the back of the list it is
 * walking. Each hop must move exactly it; the last word's wake must wake
 * it once, and nobody may be left on any word.
 */
#define RB_WORDS 4096
static uint32_t rb_words[RB_WORDS];
static int rb_result = 99;

static int rb_sleeper(void *argument)
{
    (void)argument;
    rb_result = (int)syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)&rb_words[0], 0,
                              60000000000ull, 0);
    return 0;
}

static int mode_requeuebucket(void)
{
    thread_t t;
    CHECK(thread_create(&t, rb_sleeper, NULL) == 0);
    /* Until it sleeps: a move of nobody returns 0. */
    for (int i = 0; i < 2000; i++) {
        long r = syscall5(SYS_FUTEX, FUTEX_REQUEUE, (uint64_t)&rb_words[0], 0 | (1ull << 32),
                          (uint64_t)&rb_words[0], 0);
        if (r == 1)
            break;
        sleep_ms(1);
    }
    uint32_t at = 0, x = 0x2545f491u;
    for (int hop = 0; hop < RB_WORDS - 1; hop++) {
        uint32_t next;
        do {                            /* xorshift: a scrambled next word */
            x ^= x << 13; x ^= x >> 17; x ^= x << 5;
            next = x % RB_WORDS;
        } while (next == at);
        long r = syscall5(SYS_FUTEX, FUTEX_REQUEUE, (uint64_t)&rb_words[at], 0 | (1ull << 32),
                          (uint64_t)&rb_words[next], 0);
        if (r != 1) {
            printf("threadtest requeuebucket: hop %d (%u -> %u) moved %ld\n", hop, at, next, r);
            failures++;
            break;
        }
        at = next;
    }
    CHECK(futex_wake(&rb_words[at], UINT32_MAX) == 1);
    int code = -1;
    CHECK(thread_join(t, &code) == 0 && code == 0);
    CHECK(rb_result == 0);
    for (int i = 0; i < RB_WORDS; i++)
        if (futex_wake(&rb_words[i], UINT32_MAX) != 0) {
            printf("threadtest requeuebucket: someone left on word %d\n", i);
            failures++;
            break;
        }
    printf("threadtest requeuebucket: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}

/* ------------------------------------- many futexes at once (K363) -- */
/*
 * FUTEX_SLEEPERS threads sleep each on a word of its own and GROUP_SLEEPERS
 * more on one shared word - more futexes than the kernel's table has
 * buckets have room for without sharing, so many share a bucket (and a
 * lock) with others. The main thread then wakes words at random while
 * they sleep. A sleeper counts each time FUTEX_WAIT returned 0 (it was
 * woken; it then sleeps again while its word is still 0); the main thread
 * adds up what each FUTEX_WAKE returned. If a wake ever reached the wrong
 * futex in a shared bucket, or said it woke more or fewer than it did,
 * the two sums of some word would differ. Words nobody sleeps on must
 * always report 0.
 */
#define FUTEX_SLEEPERS  200
#define GROUP_SLEEPERS  8
#define UNUSED_WORDS    64

static uint32_t fm_words[FUTEX_SLEEPERS];
static uint32_t fm_woken[FUTEX_SLEEPERS];      /* by each sleeper      */
static uint32_t fm_group;
static uint32_t fm_group_woken;                /* by the group, atomic */
static uint32_t fm_unused[UNUSED_WORDS];
static uint32_t fm_left;                       /* sleepers still there  */

static int fm_sleeper(void *argument)
{
    int i = (int)(intptr_t)argument;
    uint32_t *word = i >= 0 ? &fm_words[i] : &fm_group;
    while (__atomic_load_n(word, __ATOMIC_ACQUIRE) == 0) {
        if (futex_wait(word, 0, TIMEOUT_FOREVER) == 0) {
            if (i >= 0)
                __atomic_add_fetch(&fm_woken[i], 1, __ATOMIC_RELAXED);
            else
                __atomic_add_fetch(&fm_group_woken, 1, __ATOMIC_RELAXED);
        }
    }
    if (__atomic_sub_fetch(&fm_left, 1, __ATOMIC_ACQ_REL) == 0)
        futex_wake(&fm_left, 1);
    return 0;
}

static int mode_futexmany(void)
{
    /* Detached: a program has fewer handles (128) than threads (256). */
    static uint32_t hits[FUTEX_SLEEPERS];
    uint32_t group_hits = 0;
    const int all = FUTEX_SLEEPERS + GROUP_SLEEPERS;
    int started = 0;
    __atomic_store_n(&fm_left, (uint32_t)all, __ATOMIC_RELEASE);
    for (; started < all; started++) {
        intptr_t i = started < FUTEX_SLEEPERS ? started : -1;
        thread_t t;
        if (thread_create_sized(&t, fm_sleeper, (void *)i, THREAD_STACK_MIN) != 0)
            break;
        CHECK(thread_detach(t) == 0);
    }
    CHECK(started == all);
    __atomic_sub_fetch(&fm_left, (uint32_t)(all - started), __ATOMIC_ACQ_REL);

    /* Wake at random until every sleeper was found asleep at least once
     * (or 60 s have passed). */
    uint64_t seed = 0x9e3779b97f4a7c15ull ^ uptime_ns();
    uint64_t end = uptime_ns() + 60000000000ull;
    int found = 0;
    while (found < FUTEX_SLEEPERS && uptime_ns() < end) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        int i = (int)(seed % FUTEX_SLEEPERS);
        int r = futex_wake(&fm_words[i], 2);
        CHECK(r == 0 || r == 1);                /* it has one sleeper */
        if (r == 1 && hits[i]++ == 0)
            found++;
        CHECK(futex_wake(&fm_unused[seed % UNUSED_WORDS], UINT32_MAX) == 0);
        if (seed % 8 == 0) {
            int g = futex_wake(&fm_group, 3);
            CHECK(g >= 0 && g <= 3);
            group_hits += (uint32_t)(g > 0 ? g : 0);
        }
        if (r == 0)
            yield();                            /* let the woken sleep again */
    }
    CHECK(found == FUTEX_SLEEPERS);

    /* The end: every word set, every sleeper woken for the last time. */
    for (int i = 0; i < FUTEX_SLEEPERS; i++) {
        __atomic_store_n(&fm_words[i], 1, __ATOMIC_RELEASE);
        int r = futex_wake(&fm_words[i], UINT32_MAX);
        CHECK(r == 0 || r == 1);
        hits[i] += (uint32_t)(r > 0 ? r : 0);
    }
    __atomic_store_n(&fm_group, 1, __ATOMIC_RELEASE);
    int r = futex_wake(&fm_group, UINT32_MAX);
    CHECK(r >= 0 && r <= GROUP_SLEEPERS);
    group_hits += (uint32_t)(r > 0 ? r : 0);
    uint32_t left;
    while ((left = __atomic_load_n(&fm_left, __ATOMIC_ACQUIRE)) != 0)
        futex_wait(&fm_left, left, 1000);

    for (int i = 0; i < FUTEX_SLEEPERS; i++)
        CHECK(fm_woken[i] == hits[i]);
    CHECK(fm_group_woken == group_hits);
    printf("threadtest futexmany: %d failure(s)\n", failures);
    return failures != 0;
}

/* ------------------------------ one sleeper requeued again and again (G2c) -- */
/*
 * One thread sleeps on rs_words[0]; RS_MOVERS threads (one per CPU and
 * more) then move it on with FUTEX_REQUEUE (wake 0, move 1) from word to
 * word, each mover from every word to the next, ROUNDS times over -
 * so the sleeper changes bucket in the kernel's table at every hop, from
 * several CPUs at once, while other movers look for it in the bucket it
 * just left. The words are a cache line apart, so they hash to different
 * buckets (the kernel test checks that moves did cross buckets). Phase 1:
 * after the movers are done, one FUTEX_WAKE over all the words must wake
 * it exactly once. Phase 2: the same with the wakes made WHILE the movers
 * still move it. Either way the sleeper must return 0 (woken, not timed
 * out), every wake after that must find nobody, and the sum of what the
 * wakes returned must be 1.
 */
#define RS_WORDS   8
#define RS_MOVERS  6
static struct { uint32_t word; uint8_t pad[60]; } rs_words[RS_WORDS] __attribute__((aligned(64)));
static uint32_t rs_stop;                        /* the movers stop      */
static uint32_t rs_sleeping;                    /* the sleeper is in it */
static int rs_sleeper_result;
static uint64_t rs_moved[RS_MOVERS];

static int rs_sleeper(void *argument)
{
    (void)argument;
    __atomic_store_n(&rs_sleeping, 1, __ATOMIC_RELEASE);
    /* 120 s: must be woken long before; -ETIMEDOUT would be a lost wake. */
    rs_sleeper_result = (int)syscall5(SYS_FUTEX, FUTEX_WAIT_NS, (uint64_t)&rs_words[0].word,
                                      0, 120000000000ull, 0);
    return 0;
}

static long rs_requeue(int from, int to)
{
    return syscall5(SYS_FUTEX, FUTEX_REQUEUE, (uint64_t)&rs_words[from].word, 0 | (1ull << 32),
                    (uint64_t)&rs_words[to].word, 0);
}

static int rs_mover(void *argument)
{
    int me = (int)(intptr_t)argument;
    uint64_t rounds = 0;
    while (!__atomic_load_n(&rs_stop, __ATOMIC_ACQUIRE)) {
        for (int i = 0; i < RS_WORDS; i++) {
            /* Movers start at different words, so they meet. */
            int from = (i + me) % RS_WORDS;
            long r = rs_requeue(from, (from + 1) % RS_WORDS);
            if (r < 0 || r > 1) {
                printf("threadtest requeuestorm: requeue gave %ld\n", r);
                return 1;
            }
            rs_moved[me] += (uint64_t)r;
        }
        if (++rounds % 64 == 0)
            yield();                    /* on one CPU, let the others go */
    }
    return 0;
}

/* Wake every word once; the number woken in all. */
static long rs_wake_all(void)
{
    long woken = 0;
    for (int i = 0; i < RS_WORDS; i++) {
        int r = futex_wake(&rs_words[i].word, UINT32_MAX);
        CHECK(r >= 0);
        woken += r > 0 ? r : 0;
    }
    return woken;
}

/* One phase; `wake_while_moving`: phase 2. */
static void rs_phase(uint64_t ms, bool wake_while_moving)
{
    rs_sleeper_result = 99;
    __atomic_store_n(&rs_stop, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&rs_sleeping, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < RS_MOVERS; i++)
        rs_moved[i] = 0;
    thread_t sleeper;
    CHECK(thread_create(&sleeper, rs_sleeper, NULL) == 0);
    /* Until it is asleep in the kernel: the first move that finds it. */
    while (!__atomic_load_n(&rs_sleeping, __ATOMIC_ACQUIRE))
        yield();
    uint64_t give_up = uptime_ms() + 10000;
    long first = 0;
    while ((first = rs_requeue(0, 1)) == 0 && uptime_ms() < give_up)
        sleep_ms(1);
    CHECK(first == 1);

    thread_t movers[RS_MOVERS];
    int made = 0;
    for (; made < RS_MOVERS; made++)
        if (thread_create(&movers[made], rs_mover, (void *)(intptr_t)made) != 0)
            break;
    CHECK(made == RS_MOVERS);
    long woken = 0;
    uint64_t end = uptime_ms() + ms;
    if (wake_while_moving) {
        sleep_ms(ms / 2);
        /* Wake while it hops: keep trying until a wake finds it (a wake
         * may look in a bucket just as the sleeper leaves it). */
        while (woken == 0 && uptime_ms() < end + 10000)
            woken += rs_wake_all();
    }
    while (uptime_ms() < end)
        sleep_ms(5);
    __atomic_store_n(&rs_stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < made; i++) {
        int code = -1;
        CHECK(thread_join(movers[i], &code) == 0 && code == 0);
    }
    if (!wake_while_moving)
        woken += rs_wake_all();
    int code = -1;
    CHECK(thread_join(sleeper, &code) == 0 && code == 0);
    CHECK(rs_sleeper_result == 0);          /* woken, not timed out */
    CHECK(woken == 1);                      /* exactly once */
    CHECK(rs_wake_all() == 0);              /* nobody left behind */
    uint64_t moved = 0;
    for (int i = 0; i < RS_MOVERS; i++)
        moved += rs_moved[i];
    printf("threadtest requeuestorm: phase %d: %lu moves, woken %ld time(s)\n",
           wake_while_moving ? 2 : 1, (unsigned long)moved, woken);
    CHECK(moved > 0);
}

static int mode_requeuestorm(uint64_t ms)
{
    rs_phase(ms, false);
    rs_phase(ms, true);
    printf("threadtest requeuestorm: %d failure(s)\n", failures);
    return failures != 0;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "all";
    if (strcmp(mode, "blocked") == 0)
        return mode_blocked();
    if (strcmp(mode, "exitrace") == 0)
        return mode_exitrace();
    if (strcmp(mode, "crash") == 0)
        return mode_crash();
    if (strcmp(mode, "lastexit") == 0)
        return mode_lastexit();
    if (strcmp(mode, "deepcrash") == 0)
        return mode_deepcrash();
    if (strcmp(mode, "spin") == 0)
        return mode_spin();
    if (strcmp(mode, "nap") == 0) {
        sleep_ms((uint64_t)parse_or(argc > 2 ? argv[2] : NULL, 50));
        return 7;
    }
    if (strcmp(mode, "suspendparent") == 0) {
        struct process_entry e;
        if (!find_entry(getpid(), &e) || e.parent_pid <= 0)
            return 2;
        return process_suspend(e.parent_pid) == -EPERM ? 0 : 1;
    }
    if (strcmp(mode, "pthreadcalls") == 0) {
        check_thread_create_ex();
        check_thread_exit_range();
        check_futex_ns_and_bitset();
        check_futex_requeue();
        check_futex_requeue_timeout();
        check_futex_requeue_onto_itself();
        check_thread_names();
        printf("threadtest pthreadcalls: %d failure(s)\n", failures);
        return failures != 0;
    }
    if (strcmp(mode, "futexmany") == 0)
        return mode_futexmany();
    if (strcmp(mode, "requeuebucket") == 0)
        return mode_requeuebucket();
    if (strcmp(mode, "clearid") == 0)
        return mode_clearid();
    if (strcmp(mode, "clearidshared") == 0)
        return mode_clearidshared();
    if (strcmp(mode, "clearidstranger") == 0)
        return mode_clearidstranger();
    if (strcmp(mode, "requeuestorm") == 0)
        return mode_requeuestorm((uint64_t)parse_or(argc > 2 ? argv[2] : NULL, 1000));
    if (strcmp(mode, "many") == 0)
        return many_threads((int)parse_or(argc > 2 ? argv[2] : NULL, 100), 32) ? 0 : 1;

    check_basics_and_tls();
    check_futex_calls();
    check_thread_create_ex();
    check_thread_exit_range();
    check_futex_ns_and_bitset();
    check_futex_requeue();
    check_futex_requeue_timeout();
    check_futex_requeue_onto_itself();
    check_thread_names();
    check_mutex();
    check_condvar();
    check_once();
    check_join_timeout_and_wait();
    check_two_waiters();
    check_malloc_threads();
    check_cwd_race();
    check_many_threads();
    check_thread_limit();
    check_program_endings();
    check_sched();
    if (failures != 0) {
        printf("threadtest: %d check(s) failed\n", failures);
        return 1;
    }
    printf("threadtest: ok\n");
    return 0;
}
