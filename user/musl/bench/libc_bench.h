/*
 * libc_bench.h - one set of measurements, built twice: with Kovalen's
 * musl (user/musl/tests/muslbench.c) and with Kovalen's own library
 * (user/programs/libbench.c), so the two C libraries are compared like
 * with like (docs/MUSL.md section 8.2). The including file defines:
 *
 *   BENCH_NAME          "muslbench" / "libbench"
 *   bench_now_ns()      the monotonic clock in ns
 *   bench_getpid()      the cheapest system call
 *   bench_clock()       one clock_gettime(CLOCK_MONOTONIC)
 *   bench_malloc(n), bench_free(p)
 *   bench_thread_t, bench_thread_start(&t, fn), bench_thread_join(t)
 *                       fn: void bench_fn(void)
 *   bench_futex_wait(addr, expected), bench_futex_wake(addr)
 *   bench_stat(path), bench_open(path) (made if not there; a handle
 *                       or descriptor, < 0 failed), bench_fstat(h),
 *                       bench_close(h), bench_remove(path)
 *
 * Each number is the median of ROUNDS timed runs. `--quick` does a tenth
 * of the work (the KTEST); the numbers in docs/MUSL.md come from a full
 * run.
 */
#ifndef LIBC_BENCH_H
#define LIBC_BENCH_H

#define ROUNDS 5

static int bench_quick;

static unsigned long long bench_median(unsigned long long *v, int n)
{
	for (int i = 1; i < n; i++)
		for (int j = i; j > 0 && v[j] < v[j - 1]; j--) {
			unsigned long long t = v[j];
			v[j] = v[j - 1];
			v[j - 1] = t;
		}
	return v[n / 2];
}

static void bench_report(const char *what, unsigned long long total_ns, unsigned long long count)
{
	unsigned long long per = count ? total_ns / count : 0;
	unsigned long long tenths = count ? (total_ns * 10 / count) % 10 : 0;
	printf("%s: %-22s %9llu.%llu ns\n", BENCH_NAME, what, per, tenths);
}

/* Keep the compiler from dropping work whose result is unused. */
#define BENCH_KEEP(p) __asm__ __volatile__("" : : "r"(p) : "memory")

#define BENCH_LOOP(name, n, body)                                             \
	do {                                                                  \
		unsigned long long count_ = bench_quick ? (n) / 10 : (n);     \
		unsigned long long runs_[ROUNDS];                             \
		for (int r_ = 0; r_ < ROUNDS; r_++) {                         \
			unsigned long long start_ = bench_now_ns();           \
			for (unsigned long long i_ = 0; i_ < count_; i_++) {  \
				body;                                         \
			}                                                     \
			runs_[r_] = bench_now_ns() - start_;                  \
		}                                                             \
		bench_report(name, bench_median(runs_, ROUNDS), count_);      \
	} while (0)

static char bench_src[1 << 20], bench_dst[1 << 20];

/* ------------------------------------------------ futex ping-pong -- */

static volatile unsigned bench_turn;    /* 0: main's turn, 1: partner's */
static unsigned long long bench_hand_overs;

static void bench_partner(void)
{
	for (unsigned long long i = 0; i < bench_hand_overs; i++) {
		while (__atomic_load_n(&bench_turn, __ATOMIC_ACQUIRE) != 1)
			bench_futex_wait(&bench_turn, 0);
		__atomic_store_n(&bench_turn, 0, __ATOMIC_RELEASE);
		bench_futex_wake(&bench_turn);
	}
}

static void bench_ping_pong(void)
{
	bench_hand_overs = bench_quick ? 2000 : 20000;
	unsigned long long runs[ROUNDS];
	for (int r = 0; r < ROUNDS; r++) {
		bench_turn = 0;
		bench_thread_t t;
		if (bench_thread_start(&t, bench_partner) != 0) {
			printf("%s: futex ping-pong: no thread\n", BENCH_NAME);
			return;
		}
		unsigned long long start = bench_now_ns();
		for (unsigned long long i = 0; i < bench_hand_overs; i++) {
			__atomic_store_n(&bench_turn, 1, __ATOMIC_RELEASE);
			bench_futex_wake(&bench_turn);
			while (__atomic_load_n(&bench_turn, __ATOMIC_ACQUIRE) != 0)
				bench_futex_wait(&bench_turn, 1);
		}
		runs[r] = bench_now_ns() - start;
		bench_thread_join(t);
	}
	bench_report("futex ping-pong (1 way)", bench_median(runs, ROUNDS), bench_hand_overs * 2);
}

static void bench_nothing(void)
{
}

static int bench_main(int argc, char **argv)
{
	bench_quick = argc > 1 && argv[1][0] == '-' && argv[1][1] == '-' && argv[1][2] == 'q';
	for (unsigned i = 0; i < sizeof bench_src; i++)
		bench_src[i] = (char)('a' + i % 26);
	bench_src[1000] = 0;            /* strlen's string: 1000 bytes */

	BENCH_LOOP("system call (getpid)", 200000, bench_getpid());
	BENCH_LOOP("clock_gettime", 200000, bench_clock());
	BENCH_LOOP("memcpy 64 B", 2000000, { memcpy(bench_dst, bench_src + (i_ & 63), 64);
	                                      BENCH_KEEP(bench_dst); });
	BENCH_LOOP("memcpy 4 KiB", 200000, { memcpy(bench_dst, bench_src, 4096);
	                                      BENCH_KEEP(bench_dst); });
	BENCH_LOOP("memcpy 1 MiB", 200, { memcpy(bench_dst, bench_src + 1, sizeof bench_dst - 1);
	                                   BENCH_KEEP(bench_dst); });
	BENCH_LOOP("strlen 1000 B", 200000, { BENCH_KEEP(bench_src);
	                                       size_t n_ = strlen(bench_src); BENCH_KEEP(n_); });
	BENCH_LOOP("malloc+free 64 B", 1000000, { void *p_ = bench_malloc(64); BENCH_KEEP(p_);
	                                           bench_free(p_); });
	BENCH_LOOP("malloc+free 4 KiB", 200000, { void *p_ = bench_malloc(4096); BENCH_KEEP(p_);
	                                           bench_free(p_); });
	BENCH_LOOP("malloc+free 256 KiB", 2000, { char *p_ = bench_malloc(256 << 10);
	                                           p_[0] = 1; BENCH_KEEP(p_); bench_free(p_); });
	BENCH_LOOP("thread start+join", 500, { bench_thread_t t_;
	                                        if (bench_thread_start(&t_, bench_nothing) == 0)
	                                                bench_thread_join(t_); });
	bench_ping_pong();
	/* A file's details by path and by handle (musl's stat also needs the
	 * nanoseconds: SYS_FILE_TIMES, K236): the boot image's /bin/hello,
	 * and a file in /tmp (the RAM file system). */
	BENCH_LOOP("stat /bin/hello", 20000, bench_stat("/bin/hello"));
	int h_ = bench_open("/tmp/" BENCH_NAME ".stat");
	if (h_ >= 0) {
		BENCH_LOOP("stat /tmp file", 20000, bench_stat("/tmp/" BENCH_NAME ".stat"));
		BENCH_LOOP("fstat /tmp file", 20000, bench_fstat(h_));
		bench_close(h_);
		bench_remove("/tmp/" BENCH_NAME ".stat");
	}
	printf("%s: done\n", BENCH_NAME);
	return 0;
}

#endif
