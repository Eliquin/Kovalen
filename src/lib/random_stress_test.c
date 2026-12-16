/*
 * random_stress_test.c - the random generator (lib/random.h) under load
 * and with a failing CPU source (an outside review of src/lib):
 *
 *   random_generator_survives_concurrent_use: four threads asking for
 *     bytes (random_bytes and random_bytes_secure; sizes under, at and
 *     over one 4 KiB key chunk) while one thread folds the pool into new
 *     keys as fast as it can (random_fold_now, its once-a-second limit
 *     lifted for the test) and one feeds input events. No two 32-byte
 *     outputs may be the same, the reseeds must go up, nothing may panic.
 *     The scheduler spreads the threads over the CPUs there are (there is
 *     no pinning call): run with TEST_SMP=1, 2 and 4; the test prints the
 *     CPUs the askers ran on.
 *   random_cpu_source_failures_are_handled: a scripted source in place of
 *     RDSEED/RDRAND (random_set_cpu_test_source, test runs only) on a
 *     generator made NOT READY for the test (random_test_unready):
 *     (a) every read failing: no credit, still not ready, failures counted;
 *     (c) all-zero and all-one words: mixed in, not counted (cpu_suspect);
 *     (d) not ready: random_bytes still answers, random_bytes_secure
 *         waits its time and gives -EAGAIN with nothing written - and a
 *         waiter is answered as soon as good words make it ready;
 *     (b) a value repeated: the source is broken, logged, never used again.
 *   The real source and the ready state are put back after
 *   (random_test_restore): later tests find the generator as it was.
 */
#include "test/ktest.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "mm/kheap.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "arch/x86_64/percpu.h"

/* ------------------------------------------------------------- stress -- */

#define ASKERS          4
#define OUTPUTS_EACH    300
#define OUTPUT_SIZE     32

struct stress {
    uint8_t (*outputs)[OUTPUT_SIZE];        /* ASKERS * OUTPUTS_EACH        */
    uint8_t *big;                           /* per asker: 9000 bytes        */
    uint64_t cpus_seen[ASKERS];             /* bit per CPU (first 64)       */
    int      failures[ASKERS];
    bool     stop;                          /* atomic: folder and feeder    */
    uint64_t folds, events;
    int      index[ASKERS];
};

struct asker {
    struct stress *st;
    int id;
};

static int ask(void *arg)
{
    struct asker *a = arg;
    struct stress *st = a->st;
    uint8_t *big = st->big + (size_t)a->id * 9000;
    static const size_t sizes[] = { 1, 100, 4096, 4096 + 333, 9000 };
    for (int i = 0; i < OUTPUTS_EACH; i++) {
        uint8_t *out = st->outputs[a->id * OUTPUTS_EACH + i];
        if (i % 2 == 0) {
            random_bytes(out, OUTPUT_SIZE);
        } else if (random_bytes_secure(out, OUTPUT_SIZE, 1000) != 0) {
            st->failures[a->id]++;
        }
        size_t n = sizes[i % (sizeof sizes / sizeof sizes[0])];
        random_bytes(big, n);
        if (i % 3 == 0 && random_bytes_secure(big, n, 1000) != 0)
            st->failures[a->id]++;
        uint32_t cpu = this_cpu_index();
        if (cpu < 64)
            st->cpus_seen[a->id] |= 1ull << cpu;
    }
    return 0;
}

static int fold_loop(void *arg)
{
    struct stress *st = arg;
    while (!__atomic_load_n(&st->stop, __ATOMIC_ACQUIRE)) {
        if (random_fold_now() == 0)
            st->folds++;
        thread_yield();
    }
    return 0;
}

static int feed_loop(void *arg)
{
    struct stress *st = arg;
    uint64_t x = 0x9E3779B97F4A7C15ull;
    while (!__atomic_load_n(&st->stop, __ATOMIC_ACQUIRE)) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        random_note_event((enum random_source)(x & 1), x);
        st->events++;
        if ((x & 0xF) == 0)
            thread_yield();
    }
    return 0;
}

/* Shell sort of the outputs' first 8 bytes with their index, then the
 * neighbours compared whole: any two equal outputs end up side by side. */
static int duplicates(uint8_t (*outputs)[OUTPUT_SIZE], size_t n)
{
    uint64_t *keys = kmalloc(n * sizeof *keys);
    uint32_t *order = kmalloc(n * sizeof *order);
    if (keys == NULL || order == NULL) {
        kfree(keys);
        kfree(order);
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        memcpy(&keys[i], outputs[i], 8);
        order[i] = (uint32_t)i;
    }
    for (size_t gap = n / 2; gap > 0; gap /= 2)
        for (size_t i = gap; i < n; i++)
            for (size_t j = i; j >= gap && keys[j - gap] > keys[j]; j -= gap) {
                uint64_t k = keys[j]; keys[j] = keys[j - gap]; keys[j - gap] = k;
                uint32_t o = order[j]; order[j] = order[j - gap]; order[j - gap] = o;
            }
    int dup = 0;
    for (size_t i = 1; i < n; i++)
        if (keys[i] == keys[i - 1] &&
            memcmp(outputs[order[i]], outputs[order[i - 1]], OUTPUT_SIZE) == 0)
            dup++;
    kfree(keys);
    kfree(order);
    return dup;
}

KTEST(random_generator_survives_concurrent_use)
{
    struct stress *st = kmalloc(sizeof *st);
    KCHECK(st != NULL);
    memset(st, 0, sizeof *st);
    st->outputs = kmalloc(sizeof *st->outputs * ASKERS * OUTPUTS_EACH);
    st->big = kmalloc(9000 * ASKERS);
    KCHECK(st->outputs != NULL && st->big != NULL);
    struct random_stats before, after;
    random_get_stats(&before);
    static struct entropy_source judges[RANDOM_SOURCES];
    random_test_sources(judges, false);
    random_test_fold_unlimited(true);

    struct thread *folder = thread_create("rnd-fold", fold_loop, st);
    struct thread *feeder = thread_create("rnd-feed", feed_loop, st);
    struct asker askers[ASKERS];
    struct thread *threads[ASKERS];
    for (int i = 0; i < ASKERS; i++) {
        askers[i] = (struct asker){ st, i };
        threads[i] = thread_create("rnd-ask", ask, &askers[i]);
        KCHECK(threads[i] != NULL);
    }
    KCHECK(folder != NULL && feeder != NULL);
    for (int i = 0; i < ASKERS; i++)
        thread_join(threads[i]);
    __atomic_store_n(&st->stop, true, __ATOMIC_RELEASE);
    thread_join(folder);
    thread_join(feeder);
    random_test_fold_unlimited(false);
    random_get_stats(&after);
    random_test_sources(judges, true);      /* the flood failed their health tests */

    uint64_t cpus = 0;
    for (int i = 0; i < ASKERS; i++) {
        KCHECK_EQ(st->failures[i], 0);      /* ready: secure never waits out */
        cpus |= st->cpus_seen[i];
    }
    KCHECK_EQ(duplicates(st->outputs, ASKERS * OUTPUTS_EACH), 0);
    KCHECK(st->folds > 0);
    KCHECK(after.folds >= before.folds + st->folds);
    KCHECK(after.reseeds >= before.reseeds + st->folds);
    KCHECK(after.events >= before.events + st->events);
    KCHECK(random_ready());
    kprintf("  %u CPU(s): askers ran on CPU mask 0x%lx; %lu folds, %lu events, %lu reseeds\n",
            cpu_count(), cpus, st->folds, st->events, after.reseeds - before.reseeds);
    if (cpu_count() > 1)
        KCHECK(cpus != 0);
    kfree(st->outputs);
    kfree(st->big);
    kfree(st);
}

/* --------------------------------------------- a failing CPU source -- */

static bool never(uint64_t *out)
{
    (void)out;
    return false;
}

static uint64_t script_n;

static bool zeros_and_ones(uint64_t *out)
{
    *out = (script_n++ & 1) ? UINT64_MAX : 0;
    return true;
}

static bool good_words(uint64_t *out)
{
    uint64_t x = 0xD1B54A32D192ED03ull * ++script_n;
    *out = x ^ (x >> 29);
    return true;
}

static bool the_same(uint64_t *out)
{
    *out = 0x1234567812345678ull;
    return true;
}

static int secure_waiter(void *arg)
{
    uint8_t *buf = arg;
    return random_bytes_secure(buf, 32, 5000);
}

/* Is there a log line since `from` containing `words`? */
static bool logged_since(uint64_t from, const char *words)
{
    struct klog_entry *e = kmalloc(16 * sizeof *e);
    if (e == NULL)
        return false;
    struct klog_entries_info info;
    bool found = false;
    for (;;) {
        size_t n = klog_entries(from, e, 16, &info);
        for (size_t i = 0; i < n; i++)
            found |= strstr(e[i].text, words) != NULL;
        if (n == 0 || found)
            break;
        from = e[n - 1].sequence + 1;
    }
    kfree(e);
    return found;
}

/* The cases, on a generator made not ready (a failed check returns here,
 * and the KTEST below still puts everything back). */
static void cpu_cases(struct ktest_context *ktest_ctx)
{
    struct random_stats a, b;
    KCHECK(!random_ready());

    /* (a) Every read fails: counted, no credit, still not ready. */
    random_set_cpu_test_source(never);
    random_get_stats(&a);
    KCHECK_EQ(random_fold_now(), 0);
    random_get_stats(&b);
    KCHECK_EQ(b.cpu_failures - a.cpu_failures, 4);
    KCHECK_EQ(b.cpu_bits, a.cpu_bits);
    KCHECK(!b.ready && !random_ready());

    /* (c) All zeros, all ones: mixed in, not counted. */
    random_set_cpu_test_source(zeros_and_ones);
    random_get_stats(&a);
    KCHECK_EQ(random_fold_now(), 0);
    random_get_stats(&b);
    KCHECK_EQ(b.cpu_suspect - a.cpu_suspect, 4);
    KCHECK_EQ(b.cpu_bits, a.cpu_bits);
    KCHECK_EQ(b.cpu_words, a.cpu_words);
    KCHECK(!random_ready());

    /* (d) Not ready: bytes still come (not all alike), a secure request
     * waits its time and writes nothing. */
    uint8_t x[32], y[32];
    random_bytes(x, sizeof x);
    random_bytes(y, sizeof y);
    KCHECK(memcmp(x, y, sizeof x) != 0);
    memset(x, 0xAB, sizeof x);
    uint64_t t0 = timer_uptime_ms();
    KCHECK_EQ(random_bytes_secure(x, sizeof x, 60), -EAGAIN);
    KCHECK(timer_uptime_ms() - t0 >= 60);
    for (size_t i = 0; i < sizeof x; i++)
        KCHECK_EQ(x[i], 0xAB);
    /* A waiter, answered once good words make it ready. */
    static uint8_t waited[32];
    memset(waited, 0, sizeof waited);
    struct thread *w = thread_create("rnd-wait", secure_waiter, waited);
    KCHECK(w != NULL);
    thread_sleep_ms(50);
    random_set_cpu_test_source(good_words);
    random_get_stats(&a);
    KCHECK_EQ(random_fold_now(), 0);    /* 4 words: 256 bits, ready */
    random_get_stats(&b);
    KCHECK_EQ(b.cpu_words - a.cpu_words, 4);
    KCHECK(random_ready());
    KCHECK_EQ(thread_join(w), 0);
    static const uint8_t zero[32];
    KCHECK(memcmp(waited, zero, sizeof zero) != 0);

    /* (b) The same value twice in a row: broken, said in the log, never
     * read again - good words after it are not taken either. */
    struct klog_entries_info info;
    klog_entries(UINT64_MAX, NULL, 0, &info);
    uint64_t from = info.next;
    random_set_cpu_test_source(the_same);
    KCHECK_EQ(random_fold_now(), 0);
    random_get_stats(&b);
    KCHECK(b.cpu_broken);
    KCHECK(logged_since(from, "same value twice in a row"));
    random_set_cpu_test_source(good_words);
    random_get_stats(&a);
    KCHECK_EQ(random_fold_now(), 0);
    random_get_stats(&b);
    KCHECK_EQ(b.cpu_words, a.cpu_words);
    KCHECK_EQ(b.cpu_failures, a.cpu_failures);
}

KTEST(random_cpu_source_failures_are_handled)
{
    struct random_test_saved saved;
    random_test_fold_unlimited(true);
    random_test_unready(&saved);
    cpu_cases(ktest_ctx);
    random_test_restore(&saved);
    random_test_fold_unlimited(false);
    struct random_stats b;
    random_get_stats(&b);
    KCHECK(random_ready());
    KCHECK_EQ(b.cpu_broken, saved.cpu_broken);
}
