/*
 * muslhello.c - the first program built with Kovalen's musl (docs/MUSL.md,
 * Phase 1): plain, unmodified C against the standard library, built with
 * tools/kovalen-musl-gcc. It prints a greeting and then checks what Phase
 * 1 promises - the start (arguments, the auxiliary vector, static TLS from
 * PT_TLS), stdio, malloc, clocks and sleeping, random bytes, uname - and
 * exits 0 only if all of it holds ("random-wait", "random-wait-insecure":
 * only getrandom's wait for an unseeded generator, K466, K584;
 * "urandom-wait": the same for a read of /dev/urandom, K649;
 * "urandom-keep", "urandom-signal": what a read of it leaves behind in
 * the kernel and how a signal ends a long one, K649's review;
 * "spawn-closed": a spawn while the computer shuts down, K1281). The kernel's test
 * (src/proc/musl_test.c) runs it and reads its exit code and output.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <spawn.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(condition)                                                      \
	do {                                                                  \
		if (!(condition)) {                                           \
			fprintf(stderr, "muslhello: FAILED %s (line %d, errno %d)\n", \
			        #condition, __LINE__, errno);                 \
			failures++;                                           \
		}                                                             \
	} while (0)

/* Static TLS: musl finds its initial image through AT_PHDR's PT_TLS. */
static __thread int tls_initialised = 42;
static __thread char tls_zeroed[64];

static long long now_ns(clockid_t clock)
{
	struct timespec ts;
	if (clock_gettime(clock, &ts) != 0)
		return -1;
	return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* "muslhello random-wait", run by the kernel's test on a generator made
 * not ready (K466): GRND_NONBLOCK says EAGAIN, a plain getrandom waits
 * until the test makes the generator ready again, as Linux's blocks.
 * "random-wait-insecure": GRND_INSECURE waits the same way (K584: Linux
 * never fails it, and Rust's HashMap panics on EAGAIN), unless
 * GRND_NONBLOCK comes with it. */
static int random_wait(unsigned flags)
{
	unsigned char r[32];
	errno = 0;
	CHECK(getrandom(r, sizeof r, GRND_NONBLOCK) == -1 && errno == EAGAIN);
	errno = 0;
	CHECK(getrandom(r, sizeof r, GRND_NONBLOCK | GRND_INSECURE) == -1 && errno == EAGAIN);
	printf("muslhello: waiting for the generator\n");
	fflush(stdout);
	CHECK(getrandom(r, sizeof r, flags) == sizeof r);
	if (failures != 0)
		return 1;
	printf("muslhello: random-wait passed\n");
	return 0;
}

/* Read `size` bytes of `path` the way .NET's minipal reads /dev/urandom
 * (src/native/minipal/random.c): open O_RDONLY | O_CLOEXEC, read until
 * all are there, trying again on EINTR. 0, or -1 with errno. */
static int read_device(const char *path, unsigned char *out, size_t size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	size_t done = 0;
	while (done < size) {
		ssize_t n = read(fd, out + done, size - done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			int saved = n < 0 ? errno : EIO;
			close(fd);
			errno = saved;
			return -1;
		}
		done += (size_t)n;
	}
	close(fd);
	return 0;
}

/* "muslhello urandom-wait" (K649): a read of /dev/urandom on a generator
 * the kernel's test made not ready waits until it is ready, as getrandom
 * does: never unseeded bytes. */
static int urandom_wait(void)
{
	unsigned char r[32], zero[32] = { 0 };
	printf("muslhello: waiting for the generator\n");
	fflush(stdout);
	CHECK(read_device("/dev/urandom", r, sizeof r) == 0);
	CHECK(memcmp(r, zero, sizeof r) != 0);
	if (failures != 0)
		return 1;
	printf("muslhello: urandom-wait passed\n");
	return 0;
}

/* "muslhello urandom-keep": 16 KiB of /dev/urandom in one read (one
 * chunk of the kernel's pooled buffer), then only its FNV-1a hash on
 * standard output - in a short write, which uses no pooled buffer: the
 * kernel's test looks for those bytes still in the pool. */
static int urandom_keep(void)
{
	static unsigned char r[16384];
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	CHECK(fd >= 0);
	CHECK(fd >= 0 && read(fd, r, sizeof r) == (ssize_t)sizeof r);
	if (fd >= 0)
		close(fd);
	uint64_t h = 0xcbf29ce484222325ull;
	for (size_t i = 0; i < sizeof r; i++)
		h = (h ^ r[i]) * 0x100000001b3ull;
	if (failures != 0)
		return 1;
	printf("fnv %016llx\n", (unsigned long long)h);
	return 0;
}

static volatile sig_atomic_t usr1_seen;

static void on_usr1(int sig)
{
	(void)sig;
	usr1_seen++;
}

/* "muslhello urandom-signal": reads of 8 MiB of /dev/urandom, again and
 * again, while the kernel's test sends SIGUSR1 (no SA_RESTART). A signal
 * that comes during a read ends it early with the bytes so far: at least
 * one read must come back short. */
static int urandom_signal(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_usr1;
	sigemptyset(&sa.sa_mask);
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
	size_t size = 8u << 20;
	unsigned char *buffer = malloc(size);
	CHECK(buffer != NULL);
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	CHECK(fd >= 0);
	if (buffer == NULL || fd < 0)
		return 1;
	printf("muslhello: reading\n");
	fflush(stdout);
	int shorter = 0, interrupted = 0;
	for (int i = 0; i < 4000 && usr1_seen < 10; i++) {
		ssize_t n = read(fd, buffer, size);
		if (n > 0 && (size_t)n < size)
			shorter++;
		else if (n < 0 && errno == EINTR)
			interrupted++;
		else
			CHECK(n == (ssize_t)size);
	}
	close(fd);
	free(buffer);
	printf("muslhello: %d signals, %d short reads, %d EINTR\n", (int)usr1_seen, shorter,
	       interrupted);
	CHECK(usr1_seen > 0);
	CHECK(shorter > 0);
	return failures != 0 ? 1 : 0;
}

/* "muslhello spawn-closed" (K1281): the kernel's test closes the door to
 * new programs, as a shutdown does, and sends SIGUSR1. A spawn then must
 * fail with Kovalen's own ESHUTTINGDOWN (142), named by <errno.h> and
 * strerror - not EBUSY, not an unnamed number. */
static int spawn_closed(char *self)
{
	CHECK(ESHUTTINGDOWN == 142);
	CHECK(strcmp(strerror(ESHUTTINGDOWN), "The computer is shutting down") == 0);
	sigset_t usr1;
	sigemptyset(&usr1);
	sigaddset(&usr1, SIGUSR1);
	CHECK(sigprocmask(SIG_BLOCK, &usr1, NULL) == 0);
	printf("muslhello: waiting\n");
	fflush(stdout);
	int sig = 0;
	CHECK(sigwait(&usr1, &sig) == 0 && sig == SIGUSR1);
	char *argv[] = { self, "quiet", NULL };
	char *envp[] = { NULL };
	pid_t pid = 0;
	int r = posix_spawn(&pid, "/bin/muslhello", NULL, NULL, argv, envp);
	printf("muslhello: posix_spawn said %d (%s)\n", r, strerror(r));
	CHECK(r == ESHUTTINGDOWN);
	return failures != 0 ? 1 : 0;
}

int main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "spawn-closed") == 0)
		return spawn_closed(argv[0]);
	if (argc == 2 && strcmp(argv[1], "random-wait") == 0)
		return random_wait(0);
	if (argc == 2 && strcmp(argv[1], "random-wait-insecure") == 0)
		return random_wait(GRND_INSECURE);
	if (argc == 2 && strcmp(argv[1], "urandom-wait") == 0)
		return urandom_wait();
	if (argc == 2 && strcmp(argv[1], "urandom-keep") == 0)
		return urandom_keep();
	if (argc == 2 && strcmp(argv[1], "urandom-signal") == 0)
		return urandom_signal();
	printf("Hello from musl on Kovalen!\n");
	fflush(stdout);
	/* "quiet": the greeting alone - the start-up cost a benchmark compares
	 * with `rusthello quiet` (src/proc/rust_bench.c). */
	if (argc == 2 && strcmp(argv[1], "quiet") == 0)
		return ferror(stdout) ? 1 : 0;

	CHECK(argc >= 1 && argv[0] != NULL && argv[argc] == NULL);
	CHECK(getauxval(AT_PAGESZ) == 4096);
	CHECK(getauxval(AT_RANDOM) != 0);
	CHECK(getauxval(AT_PHDR) != 0 && getauxval(AT_PHENT) == 56 && getauxval(AT_PHNUM) > 0);
	CHECK(getauxval(AT_HWCAP) & (1u << 25));        /* SSE: every x86-64 has it */
	CHECK(sysconf(_SC_PAGESIZE) == 4096);

	CHECK(tls_initialised == 42);
	tls_initialised++;
	CHECK(tls_initialised == 43);
	for (size_t i = 0; i < sizeof tls_zeroed; i++)
		CHECK(tls_zeroed[i] == 0);

	/* malloc (musl's mallocng, on mmap), small and large. */
	char *small = malloc(100);
	char *big = malloc(4 << 20);
	CHECK(small != NULL && big != NULL);
	if (small && big) {
		memset(small, 'a', 100);
		memset(big, 'b', 4 << 20);
		CHECK(small[99] == 'a' && big[(4 << 20) - 1] == 'b');
	}
	free(small);
	free(big);
	void *aligned = aligned_alloc(4096, 8192);
	CHECK(aligned != NULL && ((uintptr_t)aligned & 4095) == 0);
	free(aligned);
	void *map = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(map != MAP_FAILED);
	if (map != MAP_FAILED) {
		CHECK(((char *)map)[5000] == 0);
		CHECK(mprotect(map, 4096, PROT_READ) == 0);
		CHECK(munmap(map, 3 * 4096) == 0);
	}

	/* Formatting and maths. */
	char text[64];
	snprintf(text, sizeof text, "%d %s %.3f %x", -12, "ok", sqrt(2.0), 255);
	CHECK(strcmp(text, "-12 ok 1.414 ff") == 0);
	CHECK(strtod("2.5e3", NULL) == 2500.0);

	/* Clocks and sleeping. */
	long long t0 = now_ns(CLOCK_MONOTONIC);
	struct timespec nap = { 0, 20 * 1000 * 1000 };
	CHECK(nanosleep(&nap, NULL) == 0);
	long long t1 = now_ns(CLOCK_MONOTONIC);
	CHECK(t0 > 0 && t1 - t0 >= 20 * 1000 * 1000);
	CHECK(now_ns(CLOCK_REALTIME) > 1500000000LL * 1000000000LL);   /* after 2017 */
	CHECK(now_ns(CLOCK_PROCESS_CPUTIME_ID) >= 0);
	struct timespec res;
	CHECK(clock_getres(CLOCK_MONOTONIC, &res) == 0 && res.tv_sec == 0 && res.tv_nsec > 0);
	errno = 0;
	CHECK(clock_gettime((clockid_t)99, &res) == -1 && errno == EINVAL);

	/* Random bytes: two draws differ. */
	unsigned char r1[32], r2[32];
	CHECK(getrandom(r1, sizeof r1, 0) == sizeof r1);
	CHECK(getrandom(r2, sizeof r2, 0) == sizeof r2);
	CHECK(memcmp(r1, r2, sizeof r1) != 0);
	/* GRND_RANDOM with GRND_INSECURE: EINVAL, as Linux (review of Rust step 1). */
	CHECK(getrandom(r1, sizeof r1, GRND_RANDOM | GRND_INSECURE) == -1 && errno == EINVAL);
	/* /dev/urandom and /dev/random (K649): the kernel's generator, as
	 * ports such as .NET's minipal read it; nothing can be written. */
	CHECK(read_device("/dev/urandom", r1, sizeof r1) == 0);
	CHECK(read_device("/dev/random", r2, sizeof r2) == 0);
	CHECK(memcmp(r1, r2, sizeof r1) != 0);
	errno = 0;
	CHECK(open("/dev/urandom", O_WRONLY) == -1 && errno == EACCES);

	struct utsname u;
	CHECK(uname(&u) == 0 && strcmp(u.sysname, "Kovalen") == 0);
	CHECK(getpid() > 0);
	/* "muslhello file": standard output was redirected to a file (the
	 * kernel's test does both), else it is the console. */
	int to_file = argc > 1 && strcmp(argv[1], "file") == 0;
	CHECK(isatty(1) == !to_file);
	if (to_file)
		CHECK(lseek(1, 0, SEEK_CUR) > 0);      /* the greeting is in it */
	errno = 0;
	CHECK(write(77, "x", 1) == -1 && errno == EBADF);
	errno = 0;
	CHECK(fork() == -1 && errno == ENOSYS);

	if (failures) {
		fprintf(stderr, "muslhello: %d checks failed\n", failures);
		return 1;
	}
	printf("muslhello: all checks passed\n");
	return 0;
}
