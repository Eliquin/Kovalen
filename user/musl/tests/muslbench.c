/*
 * muslbench.c - user/musl/bench/libc_bench.h's measurements with
 * Kovalen's musl (docs/MUSL.md section 8.2; its twin is
 * user/programs/libbench.c). The futex calls are musl's raw syscall(),
 * so the ping-pong measures the translation and the kernel, as
 * libbench's measures user/lib's.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

#define BENCH_NAME "muslbench"

static unsigned long long bench_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

#define bench_getpid() getpid()
#define bench_clock() do { struct timespec ts_; clock_gettime(CLOCK_MONOTONIC, &ts_); \
                           BENCH_KEEP(&ts_); } while (0)
#define bench_malloc(n) malloc(n)
#define bench_free(p) free(p)

typedef pthread_t bench_thread_t;

static void *bench_trampoline(void *fn)
{
	((void (*)(void))fn)();
	return 0;
}

static int bench_thread_start(bench_thread_t *t, void (*fn)(void))
{
	return pthread_create(t, 0, bench_trampoline, (void *)fn);
}

#define bench_thread_join(t) pthread_join((t), 0)
#define bench_futex_wait(a, v) syscall(SYS_futex, (a), 128 /* WAIT|PRIVATE */, (v), 0)
#define bench_futex_wake(a) syscall(SYS_futex, (a), 129 /* WAKE|PRIVATE */, 1)
#define bench_stat(path) do { struct stat s_; BENCH_KEEP(stat((path), &s_)); \
                              BENCH_KEEP(&s_); } while (0)
#define bench_open(path) open((path), O_RDWR | O_CREAT, 0600)
#define bench_close(h) close(h)
#define bench_remove(path) unlink(path)
#define bench_fstat(h) do { struct stat s_; BENCH_KEEP(fstat((h), &s_)); \
                           BENCH_KEEP(&s_); } while (0)

#include "../bench/libc_bench.h"

int main(int argc, char **argv)
{
	return bench_main(argc, argv);
}
