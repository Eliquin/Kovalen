/*
 * kbench.h - benchmarks that run INSIDE the kernel, next to the tests.
 *
 * WHY
 * A change that claims to be faster - or that must not be slower - needs
 * numbers taken the same way before and after it (engineering_directive.md
 * section 5: "never claim a performance improvement without evidence").
 * Benchmarks are declared like tests and run in the same booted kernel,
 * with "selftest kbench" on the command line (`make bench`). Each result
 * is one line on the serial port:
 *
 *   KBENCH mm.pmm/alloc_free_page ns_per_op median=152.3 p10=150.1 p90=160.8 min=149.7 n=21 iters=8192
 *
 * tests/run-bench.sh keeps those lines in build/bench/NAME.txt, and
 * tools/bench_compare.py compares two such files: better, worse, or the
 * same within the measured noise.
 *
 * WRITING A BENCHMARK (in a *_bench.c file next to the code):
 *
 *     static void alloc_free(void *arg, uint64_t n)
 *     {
 *         for (uint64_t i = 0; i < n; i++)
 *             pmm_free_page(pmm_alloc_page());
 *     }
 *
 *     KBENCH(mm_pmm)
 *     {
 *         kbench_time(kb, "alloc_free_page", alloc_free, NULL);
 *     }
 *
 * The suite name ("mm_pmm") becomes "mm.pmm" in the results; `make bench
 * KBENCH=mm` runs every suite whose name contains "mm".
 *
 * THE THREE KINDS OF MEASUREMENT
 *  kbench_time      the cost of one operation: fn(arg, n) does it n times;
 *                   n is chosen so one sample takes about 1 ms, then 21
 *                   samples are taken; the median and the spread (p10,
 *                   p90) are reported in nanoseconds per operation.
 *  kbench_latency   the distribution of single operations the benchmark
 *                   times itself (kbench_record): p50, p99, p99.9, max.
 *                   For the worst case - a search with interrupts off.
 *  kbench_parallel  throughput with several threads at once, for lock
 *                   contention: operations per second in total.
 *
 * Interrupts stay on while measuring (the machine as it really runs); the
 * median keeps a stray interrupt out of the result, and p90 shows it.
 * QEMU without KVM is much slower than a real processor: compare numbers
 * only with numbers from the same kind of machine (the header of each
 * result file says which).
 */
#ifndef TEST_KBENCH_H
#define TEST_KBENCH_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

struct kbench_context;

struct kbench {
    const char *name;
    const char *file;
    void      (*function)(struct kbench_context *kb);
};

/* Like KTEST: a pointer to the description goes into the linker section
 * ".kernel_benches" (linker.ld), where the runner finds every suite. */
#define KBENCH(bench_name)                                                   \
    static void bench_name(struct kbench_context *kb);                       \
    static const struct kbench bench_name##_bench_descriptor = {             \
        .name = #bench_name, .file = __FILE__, .function = bench_name,       \
    };                                                                       \
    __attribute__((used, section(".kernel_benches")))                        \
    static const struct kbench *const bench_name##_bench_pointer =           \
        &bench_name##_bench_descriptor;                                      \
    static void bench_name(__attribute__((unused)) struct kbench_context *kb)

/* fn(arg, n): do the measured operation n times. */
typedef void (*kbench_fn)(void *arg, uint64_t n);

/* fn(arg, thread, n): thread number `thread` (0..threads-1) does its
 * operation n times. */
typedef void (*kbench_parallel_fn)(void *arg, unsigned thread, uint64_t n);

/* The cost of one operation (see the top). */
void kbench_time(struct kbench_context *kb, const char *label, kbench_fn fn, void *arg);

/* A time result measured elsewhere (a user program: proc.syscall): the
 * samples in picoseconds per operation, each over `iterations`
 * operations; reported as kbench_time reports its own. The array is
 * sorted in place. */
#define KBENCH_SAMPLES_MAX 64
void kbench_time_samples(struct kbench_context *kb, const char *label, uint64_t *ps,
                         size_t count, uint64_t iterations);

/* A latency distribution: begin, then kbench_record() once per operation
 * (its duration in ns; up to KBENCH_LATENCY_MAX samples, more are
 * counted but not kept), then end, which prints it. */
#define KBENCH_LATENCY_MAX 16384
void kbench_latency_begin(struct kbench_context *kb);
void kbench_record(struct kbench_context *kb, uint64_t ns);
void kbench_latency_end(struct kbench_context *kb, const char *label);

/* Throughput of `threads` threads (1..KBENCH_THREADS_MAX) running fn at
 * the same time: 5 rounds of about 200 ms, the median reported in
 * operations per second (all threads together). */
#define KBENCH_THREADS_MAX 8
void kbench_parallel(struct kbench_context *kb, const char *label, unsigned threads,
                     kbench_parallel_fn fn, void *arg);

/* A number the benchmark worked out itself (a count, a size): reported
 * as is, for the record; compared like the others. */
void kbench_value(struct kbench_context *kb, const char *label, const char *unit,
                  uint64_t value);

/* The benchmark cannot run as meant (memory refused, a set-up failed):
 * the suite is reported as failed, and `make bench` fails. */
void kbench_fail(struct kbench_context *kb, const char *format, ...)
    __attribute__((format(printf, 2, 3)));

/* Run every suite selected by the boot options (kbench.only=WORD[,WORD],
 * kbench.repeat=N), print the results, and tell QEMU to exit. True if no
 * suite failed. */
bool kbench_run_all(void);

/* The current time for kbench_record: timer_uptime_ns(). */
uint64_t kbench_now_ns(void);

#endif
