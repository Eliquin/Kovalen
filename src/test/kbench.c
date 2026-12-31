/*
 * kbench.c - the benchmark runner (see kbench.h for what it measures and
 * how to write a benchmark).
 *
 * HOW A NUMBER IS MADE
 * kbench_time first finds how many operations take about 1 ms together
 * (doubling from one), so the clock's resolution and the cost of reading
 * it vanish in the sample; then it takes 21 samples of that many. Each
 * sample becomes picoseconds per operation (integers: the kernel has no
 * floating point), the samples are sorted, and the median, p10, p90 and
 * minimum are printed with one decimal place in nanoseconds.
 *
 * Why the median: an interrupt or another CPU's TLB shootdown lands in a
 * sample now and then and makes it slow. The median ignores a few of
 * those; p90 shows how often they come. The minimum is printed too:
 * bench_compare.py judges on it, because interference only ever adds
 * time (docs/BENCHMARKS.md, "Why several boots, and why the minimum").
 *
 * Everything a benchmark needs from the outside world (the runner's
 * buffers, the threads of kbench_parallel) is allocated before its suite
 * starts and freed after, so a benchmark that measures the heap is not
 * disturbed by the runner's own allocations in the middle.
 */
#include <stdarg.h>
#include "test/kbench.h"
#include "test/ktest.h"
#include "boot/boot_info.h"
#include "boot/build_info.h"
#include "drivers/timer.h"
#include "arch/x86_64/io.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/cpu.h"
#include "sched/preempt.h"
#include "sched/thread.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "lib/bits.h"
#include "lib/kprintf.h"
#include "lib/panic.h"
#include "lib/string.h"

extern const struct kbench *const __kernel_benches_start[];
extern const struct kbench *const __kernel_benches_end[];

#define SAMPLES          21
#define SAMPLE_TARGET_NS 1000000ull         /* one sample: about 1 ms     */
#define MAX_ITERATIONS   (1ull << 26)
#define ROUNDS           5                  /* kbench_parallel            */
#define ROUND_NS         200000000ull       /* 200 ms each                */
#define PARALLEL_CHUNK   64                 /* operations between looks at
                                             * the stop flag              */

struct kbench_context {
    const char *suite;          /* "mm.pmm": the name with the first '_' a '.' */
    bool failed;
    /* kbench_latency */
    uint32_t *latency;          /* KBENCH_LATENCY_MAX samples, ns (capped) */
    size_t latency_kept;
    uint64_t latency_seen;
    uint64_t latency_max;
    bool latency_open;
};

uint64_t kbench_now_ns(void)
{
    return timer_uptime_ns();
}

void kbench_fail(struct kbench_context *kb, const char *format, ...)
{
    char message[192];
    va_list args;
    va_start(args, format);
    kvsnprintf(message, sizeof message, format, args);
    va_end(args);
    kb->failed = true;
    kprintf("KBENCH-FAIL %s %s\n", kb->suite, message);
}

/* Insertion sort: at most a few thousand values, once per measurement. */
static void sort_u64(uint64_t *v, size_t n)
{
    for (size_t i = 1; i < n; i++) {
        uint64_t x = v[i];
        size_t j = i;
        while (j > 0 && v[j - 1] > x) {
            v[j] = v[j - 1];
            j--;
        }
        v[j] = x;
    }
}

static void sort_u32(uint32_t *v, size_t n)
{
    for (size_t i = 1; i < n; i++) {
        uint32_t x = v[i];
        size_t j = i;
        while (j > 0 && v[j - 1] > x) {
            v[j] = v[j - 1];
            j--;
        }
        v[j] = x;
    }
}

/* The value at fraction per_mille of sorted v[0..n) (nearest rank). */
static size_t rank(size_t n, unsigned per_mille)
{
    size_t r = (n * per_mille + 999) / 1000;
    return r == 0 ? 0 : r - 1;
}

/* Picoseconds as "123.4" nanoseconds. */
static void format_ps(char *out, size_t size, uint64_t ps)
{
    uint64_t tenths = (ps + 50) / 100;
    ksnprintf(out, size, "%lu.%lu", tenths / 10, tenths % 10);
}

static bool label_ok(struct kbench_context *kb, const char *label)
{
    /* One word, so the result lines stay easy to read by a script. */
    if (label == NULL || label[0] == '\0' || strlen(label) > 64)
        goto bad;
    for (const char *c = label; *c; c++)
        if (*c == ' ' || *c == '\t' || *c == '\n')
            goto bad;
    return true;
bad:
    kbench_fail(kb, "a label must be one word of 1-64 characters");
    return false;
}

/* One time result: the samples (ps per operation) sorted, reported. */
static void report_time(struct kbench_context *kb, const char *label, uint64_t *ps,
                        size_t count, uint64_t iterations)
{
    sort_u64(ps, count);
    char med[24], p10[24], p90[24], min[24];
    format_ps(med, sizeof med, ps[count / 2]);
    format_ps(p10, sizeof p10, ps[rank(count, 100)]);
    format_ps(p90, sizeof p90, ps[rank(count, 900)]);
    format_ps(min, sizeof min, ps[0]);
    kprintf("KBENCH %s/%s ns_per_op median=%s p10=%s p90=%s min=%s n=%zu iters=%lu\n",
            kb->suite, label, med, p10, p90, min, count, iterations);
}

void kbench_time(struct kbench_context *kb, const char *label, kbench_fn fn, void *arg)
{
    if (!label_ok(kb, label))
        return;
    /* Warm up (caches, a first slab or page table), then find n. */
    fn(arg, 1);
    uint64_t n = 1;
    for (;;) {
        uint64_t start = timer_uptime_ns();
        fn(arg, n);
        uint64_t took = timer_uptime_ns() - start;
        if (took >= SAMPLE_TARGET_NS || n >= MAX_ITERATIONS)
            break;
        /* Jump close to the target when the time is already measurable. */
        if (took > SAMPLE_TARGET_NS / 16)
            n = n * SAMPLE_TARGET_NS / took + 1;
        else
            n *= 2;
        if (n > MAX_ITERATIONS)
            n = MAX_ITERATIONS;
    }
    uint64_t ps[SAMPLES];
    for (int s = 0; s < SAMPLES; s++) {
        uint64_t start = timer_uptime_ns();
        fn(arg, n);
        uint64_t took = timer_uptime_ns() - start;
        ps[s] = took * 1000 / n;
    }
    report_time(kb, label, ps, SAMPLES, n);
}

void kbench_time_samples(struct kbench_context *kb, const char *label, uint64_t *ps,
                         size_t count, uint64_t iterations)
{
    if (!label_ok(kb, label))
        return;
    if (count == 0 || count > KBENCH_SAMPLES_MAX) {
        kbench_fail(kb, "%s: %zu samples (1-%d)", label, count, KBENCH_SAMPLES_MAX);
        return;
    }
    report_time(kb, label, ps, count, iterations);
}

void kbench_latency_begin(struct kbench_context *kb)
{
    if (kb->latency == NULL) {
        kbench_fail(kb, "no memory for latency samples");
        return;
    }
    kb->latency_kept = 0;
    kb->latency_seen = 0;
    kb->latency_max = 0;
    kb->latency_open = true;
}

void kbench_record(struct kbench_context *kb, uint64_t ns)
{
    if (!kb->latency_open)
        return;
    kb->latency_seen++;
    if (ns > kb->latency_max)
        kb->latency_max = ns;
    if (kb->latency_kept < KBENCH_LATENCY_MAX)
        kb->latency[kb->latency_kept++] = ns > UINT32_MAX ? UINT32_MAX : (uint32_t)ns;
}

void kbench_latency_end(struct kbench_context *kb, const char *label)
{
    bool open = kb->latency_open;
    kb->latency_open = false;
    if (!open || !label_ok(kb, label))
        return;
    size_t n = kb->latency_kept;
    if (n == 0) {
        kbench_fail(kb, "%s: no latency samples recorded", label);
        return;
    }
    sort_u32(kb->latency, n);
    /* The max over every operation, kept or not. */
    kprintf("KBENCH %s/%s ns latency p50=%u p99=%u p999=%u max=%lu n=%lu\n", kb->suite, label,
            kb->latency[rank(n, 500)], kb->latency[rank(n, 990)], kb->latency[rank(n, 999)],
            kb->latency_max, kb->latency_seen);
}

void kbench_value(struct kbench_context *kb, const char *label, const char *unit,
                  uint64_t value)
{
    if (!label_ok(kb, label) || !label_ok(kb, unit))
        return;
    kprintf("KBENCH %s/%s %s value=%lu\n", kb->suite, label, unit, value);
}

/* ------------------------------------------------------- in parallel -- */

/*
 * The rounds: the main thread starts round r by raising `start_round` to
 * r and ends it by raising `stop_round` to r; each worker runs while its
 * round is started and not stopped, stores its count, and adds one to
 * `finished`. Round numbers only grow, so a worker that is slow to notice
 * a start can't miss it or run in the wrong round.
 */
struct parallel_run {
    kbench_parallel_fn fn;
    void *arg;
    unsigned start_round;       /* atomic */
    unsigned stop_round;        /* atomic */
    unsigned finished;          /* atomic: workers done with this round  */
    int quit;                   /* atomic */
    uint64_t ops[KBENCH_THREADS_MAX];
};

struct parallel_worker {
    struct parallel_run *run;
    unsigned index;
};

static int parallel_thread(void *argument)
{
    struct parallel_worker *w = argument;
    struct parallel_run *run = w->run;
    unsigned done_round = 0;
    for (;;) {
        unsigned round;
        while ((round = __atomic_load_n(&run->start_round, __ATOMIC_ACQUIRE)) == done_round) {
            if (__atomic_load_n(&run->quit, __ATOMIC_ACQUIRE))
                return 0;
            thread_yield();
        }
        uint64_t ops = 0;
        while (__atomic_load_n(&run->stop_round, __ATOMIC_ACQUIRE) < round) {
            run->fn(run->arg, w->index, PARALLEL_CHUNK);
            ops += PARALLEL_CHUNK;
        }
        run->ops[w->index] = ops;
        done_round = round;
        __atomic_add_fetch(&run->finished, 1, __ATOMIC_RELEASE);
    }
}

void kbench_parallel(struct kbench_context *kb, const char *label, unsigned threads,
                     kbench_parallel_fn fn, void *arg)
{
    if (!label_ok(kb, label))
        return;
    if (threads == 0 || threads > KBENCH_THREADS_MAX) {
        kbench_fail(kb, "%s: %u threads (1-%d)", label, threads, KBENCH_THREADS_MAX);
        return;
    }
    struct parallel_run run = { .fn = fn, .arg = arg };
    struct parallel_worker workers[KBENCH_THREADS_MAX];
    struct thread *t[KBENCH_THREADS_MAX] = { NULL };
    unsigned started = 0;
    for (unsigned i = 0; i < threads; i++) {
        workers[i].run = &run;
        workers[i].index = i;
        t[i] = thread_create("kbench", parallel_thread, &workers[i]);
        if (t[i] == NULL)
            break;
        started++;
    }
    uint64_t per_second[ROUNDS];
    int rounds_done = 0;
    if (started == threads) {
        thread_sleep_ms(20);            /* let them all reach their wait */
        for (unsigned r = 1; r <= ROUNDS; r++) {
            __atomic_store_n(&run.finished, 0, __ATOMIC_RELAXED);
            uint64_t start = timer_uptime_ns();
            __atomic_store_n(&run.start_round, r, __ATOMIC_RELEASE);
            thread_sleep_ms(ROUND_NS / 1000000);
            __atomic_store_n(&run.stop_round, r, __ATOMIC_RELEASE);
            uint64_t took = timer_uptime_ns() - start;
            while (__atomic_load_n(&run.finished, __ATOMIC_ACQUIRE) < threads)
                thread_yield();
            uint64_t total = 0;
            for (unsigned i = 0; i < threads; i++)
                total += run.ops[i];
            per_second[rounds_done++] = took == 0 ? 0 : total * 1000000000ull / took;
        }
    }
    __atomic_store_n(&run.quit, 1, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < started; i++)
        thread_join(t[i]);
    if (started != threads) {
        kbench_fail(kb, "%s: only %u of %u threads could be made", label, started, threads);
        return;
    }
    sort_u64(per_second, (size_t)rounds_done);
    kprintf("KBENCH %s/%s ops_per_s median=%lu min=%lu max=%lu threads=%u cpus=%u n=%d\n",
            kb->suite, label, per_second[rounds_done / 2], per_second[0],
            per_second[rounds_done - 1], threads, popcount64(smp_online_cpus()), rounds_done);
}

/* ------------------------------------------------------------ runner -- */

static void suite_name(const char *name, char *out, size_t size)
{
    strlcpy(out, name, size);
    char *underscore = strchr(out, '_');
    if (underscore != NULL)
        *underscore = '.';
}

/* Refuse the whole run before any suite (a boot option that can't be
 * honoured): never a different set of benchmarks than asked. */
static bool refuse_bench_run(const char *key, const char *what)
{
    kprintf("KBENCH-FAIL runner the boot option %s= is %s: no benchmark runs, rather than a "
            "different set than asked\n", key, what);
    kprintf("KBENCH-END 0 suite run(s), 1 failed. SOME BENCHMARKS FAILED\n");
    ktest_exit_qemu(false);
    return false;
}

bool kbench_run_all(void)
{
    size_t total = (size_t)((uintptr_t)__kernel_benches_end -
                            (uintptr_t)__kernel_benches_start) /
                   sizeof(__kernel_benches_start[0]);
    const char *cmdline = boot_info()->cmdline;
    char only[160] = "", number[16];
    uint64_t repeat = 1, timeout_s = KTEST_TIMEOUT_DEFAULT_S;
    /* As strict as the test runner (audit 13): kbench.only= that is
     * empty or too long used to run every suite, a bad kbench.repeat=
     * once. */
    enum ktest_option_result r = ktest_option(cmdline, "kbench.only", only, sizeof only);
    if (r == KTEST_OPTION_EMPTY || r == KTEST_OPTION_TOO_LONG)
        return refuse_bench_run("kbench.only", r == KTEST_OPTION_EMPTY ? "empty" :
                                "too long (at most 159 characters)");
    static const struct { const char *key; uint64_t min, max; } numbers[] = {
        { "kbench.repeat", 1, 100 }, { "kbench.timeout", 0, 86400 },
    };
    uint64_t *values[] = { &repeat, &timeout_s };
    for (size_t k = 0; k < sizeof numbers / sizeof numbers[0]; k++) {
        r = ktest_option(cmdline, numbers[k].key, number, sizeof number);
        if (r == KTEST_OPTION_ABSENT)
            continue;
        if (r != KTEST_OPTION_FOUND ||
            !ktest_parse_number(number, numbers[k].min, numbers[k].max, values[k]))
            return refuse_bench_run(numbers[k].key, numbers[k].min == 1 ?
                                    "not a whole number from 1 to 100" :
                                    "not a whole number of seconds (0: no limit)");
    }

    /* The header: everything needed to know which numbers are comparable. */
    struct pmm_stats pmm;
    pmm_get_stats(&pmm);
    kprintf("KBENCH-HEADER kernel=%s commit=%s built=%s cpus=%u ram_mib=%lu "
            "clock_resolution_ns=%lu repeat=%lu only=%s\n",
            kovalen_kernel_name, kovalen_build_commit[0] ? kovalen_build_commit : "unknown",
            kovalen_build_date, popcount64(smp_online_cpus()),
            pmm.total_pages * PAGE_SIZE >> 20, timer_resolution_ns(), repeat,
            only[0] ? only : "all");

    ktest_mark_running(true);
    uint32_t *latency = kmalloc(KBENCH_LATENCY_MAX * sizeof(uint32_t));
    if (latency == NULL) {
        kprintf("KBENCH-FAIL runner no memory for the latency samples\n");
        kprintf("KBENCH-END 0 suite run(s), 1 failed. SOME BENCHMARKS FAILED\n");
        ktest_mark_running(false);
        ktest_exit_qemu(false);
        return false;
    }
    /* A suite that never ends (a parallel worker that never finishes its
     * round, a lock never let go) is named by the watchdog (ktest.h). */
    if (!ktest_watch_start())
        kprintf("KBENCH-NOTE runner no watchdog thread: a hung suite is seen only by the "
                "host's time limit\n");
    size_t failed = 0, ran = 0;
    for (uint64_t round = 0; round < repeat; round++) {
        for (size_t i = 0; i < total; i++) {
            const struct kbench *b = __kernel_benches_start[i];
            if (!ktest_name_matches(b->name, only))
                continue;
            char name[64];
            suite_name(b->name, name, sizeof name);
            struct kbench_context kb = { .suite = name, .latency = latency };
            struct ktest_leftovers before;
            ktest_leftovers_before(&before);
            uint64_t start = timer_uptime_ms();
            ktest_watch_begin("benchmark suite", b->name, b->file, timeout_s * 1000);
            b->function(&kb);
            ktest_watch_end();
            /* The same after-check as a test's (audit 13): it used to
             * look at the spinlock count and interrupts only - so CPUs
             * left paused panicked as "spinlocks held", and an account,
             * a fault switch or a program carried into the next suite. */
            char left[320], note[160];
            if (ktest_leftovers_check(&before, left, sizeof left, note, sizeof note) > 0)
                kbench_fail(&kb, "left: %s", left);
            if (note[0] != '\0')
                kprintf("KBENCH-NOTE %s kernel threads it started still run: %s\n", name, note);
            kprintf("KBENCH-SUITE %s %s (%lu ms)\n", name, kb.failed ? "FAILED" : "done",
                    timer_uptime_ms() - start);
            failed += kb.failed;
            ran++;
        }
    }
    ktest_watch_stop();
    kfree(latency);

    /* A benchmark must leave the allocators as consistent as a test does. */
    char problem[192];
    if (!pmm_check_consistency(problem, sizeof problem)) {
        kprintf("KBENCH-FAIL runner page allocator inconsistent: %s\n", problem);
        failed++;
    } else if (!kheap_check_consistency(problem, sizeof problem)) {
        kprintf("KBENCH-FAIL runner kernel heap inconsistent: %s\n", problem);
        failed++;
    }
    bool ok = failed == 0 && ran > 0;
    if (ran == 0)
        kprintf("KBENCH-FAIL runner no benchmark matches '%s'\n", only);
    kprintf("KBENCH-END %zu suite run(s), %zu failed. %s\n", ran, failed,
            ok ? "ALL BENCHMARKS RAN" : "SOME BENCHMARKS FAILED");
    ktest_mark_running(false);
    ktest_exit_qemu(ok);
    return ok;
}
