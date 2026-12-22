/*
 * libbench - user/musl/bench/libc_bench.h's measurements with Kovalen's
 * own library, user/lib (docs/MUSL.md section 8.2; its twin, built with
 * musl, is user/musl/tests/muslbench.c). `libbench --quick` does a tenth
 * of the work.
 */
#include "kovalen.h"

#define BENCH_NAME "libbench"

static unsigned long long bench_now_ns(void)
{
	return uptime_ns();
}

#define bench_getpid() getpid()
#define bench_clock() do { uint64_t ns_; clock_get_ns(CLOCK_ID_MONOTONIC, &ns_); \
                           BENCH_KEEP(&ns_); } while (0)
#define bench_malloc(n) malloc(n)
#define bench_free(p) free(p)

typedef thread_t bench_thread_t;

static int bench_trampoline(void *fn)
{
	((void (*)(void))fn)();
	return 0;
}

static int bench_thread_start(bench_thread_t *t, void (*fn)(void))
{
	return thread_create(t, bench_trampoline, (void *)fn) < 0 ? -1 : 0;
}

#define bench_thread_join(t) thread_join((t), NULL)
#define bench_futex_wait(a, v) futex_wait((a), (v), 1000)
#define bench_futex_wake(a) futex_wake((a), 1)
#define bench_stat(path) do { struct file_info i_; BENCH_KEEP(file_stat((path), &i_)); \
                              BENCH_KEEP(&i_); } while (0)
#define bench_open(path) file_open((path), FILE_READ | FILE_WRITE | FILE_CREATE)
#define bench_close(h) handle_close(h)
#define bench_remove(path) file_delete(path)
#define bench_fstat(h) do { struct file_info i_; BENCH_KEEP(file_fstat((h), &i_)); \
                           BENCH_KEEP(&i_); } while (0)

#include "../musl/bench/libc_bench.h"

int main(int argc, char **argv)
{
	return bench_main(argc, argv);
}
