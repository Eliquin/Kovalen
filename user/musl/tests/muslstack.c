/*
 * muslstack.c - a program asks for a bigger main stack (PLAN.md K232,
 * docs/MUSL.md section 4.6). Built three times (user/musl/musl.mk):
 *
 *   muslstack      linked with -Wl,-z,stack-size=8 MiB      gets 8 MiB
 *   muslstack256   linked plainly                           gets 256 KiB
 *   muslstackhuge  linked with -Wl,-z,stack-size=128 MiB    refused at
 *                  load (more than the 64 MiB allowed): never runs
 *
 * STACK_SIZE is the size the build asked for (256 KiB when it asked for
 * nothing). Run plainly, it checks:
 *
 *   - getrlimit(RLIMIT_STACK) reports STACK_SIZE, soft and hard;
 *     setrlimit may lower it (and getrlimit then says so) but not raise
 *     it past the real size (EPERM);
 *   - a child that recurses until it has used all but 64 KiB of the
 *     stack survives and exits 0 - every page touched on the way;
 *   - a child that recurses without end gets SIGSEGV at the stack's
 *     bottom: its handler, on an alternate stack, finds the fault address
 *     within a page below (the address of a local in main) - STACK_SIZE
 *     (main's frame is near the top: only the arguments, the environment
 *     and the start code's frames are above it, so 32 KiB of slack);
 *   - muslstackhuge does not start: posix_spawn fails with ENOEXEC.
 *
 * Exits 0 only if everything holds.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef STACK_SIZE
#define STACK_SIZE (256ul * 1024)
#endif

#define SLACK (32ul * 1024)     /* main's frame below the stack's top, at most */

extern char **environ;
static int failures;

#define CHECK(condition)                                                      \
	do {                                                                  \
		if (!(condition)) {                                           \
			fprintf(stderr, "muslstack: FAILED %s (line %d, errno %d)\n", \
			        #condition, __LINE__, errno);                 \
			failures++;                                           \
		}                                                             \
	} while (0)

/* An address near the top of the main stack: a local of main's. */
static volatile uintptr_t top;
/* How much stack "deep" uses before it turns back (0: never). */
static volatile uintptr_t target;

/* About 1 KiB a call, writing into each frame: every page is touched. */
static int deep(int n)
{
	volatile char pad[1000];
	pad[0] = (char)n;
	if (target != 0 && top - (uintptr_t)pad >= target)
		return pad[0];
	return deep(n + 1) + pad[0];
}

/* On the alternate stack: was the fault just below the stack's bottom? */
static void on_fault(int sig, siginfo_t *info, void *context)
{
	(void)sig;
	(void)context;
	uintptr_t address = (uintptr_t)info->si_addr;
	uintptr_t lowest = top - STACK_SIZE - 4096, highest = top - STACK_SIZE + SLACK;
	_exit(address >= lowest && address < highest ? 42 : 43);
}

static int child(const char *how)
{
	if (strcmp(how, "deep") == 0) {
		target = STACK_SIZE - 64 * 1024;
		deep(0);
		return 0;
	}
	if (strcmp(how, "overflow") == 0) {
		static char alternate[64 * 1024];
		stack_t ss = { .ss_sp = alternate, .ss_size = sizeof alternate };
		if (sigaltstack(&ss, 0) != 0)
			return 2;
		struct sigaction sa;
		memset(&sa, 0, sizeof sa);
		sa.sa_sigaction = on_fault;
		sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
		sigaction(SIGSEGV, &sa, 0);
		target = 0;
		deep(0);
		return 3;               /* should not get here */
	}
	return 99;
}

/* Run ourselves with `how`; its wait status, or -1. */
static int run(const char *self, const char *how)
{
	pid_t pid;
	char *argv[] = { (char *)self, (char *)how, 0 };
	if (posix_spawn(&pid, self, 0, 0, argv, environ) != 0)
		return -1;
	int status = 0;
	pid_t got = 0;
	/* At most 20 s (8 MiB of pages touched one by one, under emulation). */
	for (int i = 0; i < 2000 && (got = waitpid(pid, &status, WNOHANG)) == 0; i++) {
		struct timespec ts = { 0, 10 * 1000000L };
		nanosleep(&ts, 0);
	}
	if (got == 0) {
		fprintf(stderr, "muslstack: %s: still running after 20 s\n", how);
		kill(pid, SIGKILL);
		waitpid(pid, &status, 0);
		return -1;
	}
	return got == pid ? status : -1;
}

int main(int argc, char **argv)
{
	volatile char here = 0;
	top = (uintptr_t)&here;
	if (argc > 1)
		return child(argv[1]);

	/* The limit is the real size, and only goes down. */
	struct rlimit r;
	CHECK(getrlimit(RLIMIT_STACK, &r) == 0);
	CHECK(r.rlim_cur == STACK_SIZE && r.rlim_max == STACK_SIZE);
	struct rlimit raise = { STACK_SIZE, STACK_SIZE + 4096 };
	errno = 0;
	CHECK(setrlimit(RLIMIT_STACK, &raise) == -1 && errno == EPERM);
	raise.rlim_cur = raise.rlim_max = RLIM_INFINITY;
	errno = 0;
	CHECK(setrlimit(RLIMIT_STACK, &raise) == -1 && errno == EPERM);

	/* Deep recursion that fits survives; one that does not ends at
	 * the guard below the stack. */
	int status = run(argv[0], "deep");
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "muslstack: deep: status %#x, want exit 0\n", status);
		failures++;
	}
	status = run(argv[0], "overflow");
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 42) {
		fprintf(stderr, "muslstack: overflow: status %#x, want exit 42 "
		        "(43: the fault was not at the stack's bottom)\n", status);
		failures++;
	}

	/* A program asking for more than 64 MiB is not started. */
	pid_t pid;
	char *huge[] = { "muslstackhuge", 0 };
	int err = posix_spawn(&pid, "muslstackhuge", 0, 0, huge, environ);
	if (err != ENOEXEC) {
		fprintf(stderr, "muslstack: muslstackhuge: posix_spawn %d, want ENOEXEC\n", err);
		failures++;
		if (err == 0)
			waitpid(pid, &status, 0);
	}

	/* Lowering is accepted, and reported. */
	struct rlimit lower = { 128 * 1024, STACK_SIZE };
	CHECK(setrlimit(RLIMIT_STACK, &lower) == 0);
	CHECK(getrlimit(RLIMIT_STACK, &r) == 0);
	CHECK(r.rlim_cur == 128 * 1024 && r.rlim_max == STACK_SIZE);
	lower.rlim_cur = lower.rlim_max = 128 * 1024;
	CHECK(setrlimit(RLIMIT_STACK, &lower) == 0);
	struct rlimit back = { STACK_SIZE, STACK_SIZE };
	errno = 0;
	CHECK(setrlimit(RLIMIT_STACK, &back) == -1 && errno == EPERM);

	printf("muslstack: a %lu KiB main stack\n", (unsigned long)(STACK_SIZE / 1024));
	if (failures == 0)
		printf("muslstack: all checks passed\n");
	return failures == 0 ? 0 : 1;
}
