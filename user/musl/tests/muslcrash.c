/*
 * muslcrash.c - a musl program that faults takes down only itself
 * (docs/MUSL.md section 8). Run plainly, it starts itself again in each
 * way of crashing and checks, with waitpid, that the child ended by the
 * right signal while it - the parent - and the system go on:
 *
 *   null          a write through a NULL pointer          SIGSEGV
 *   stack         unbounded recursion on the main stack   SIGSEGV
 *   thread-stack  the same on a thread's stack (musl's    SIGSEGV
 *                 guard page)
 *   thread-null   one thread faults while another runs:   SIGSEGV
 *                 the whole program ends, nothing else
 *   abort         abort()                                 SIGABRT
 *   handler       a SIGSEGV handler (SA_RESETHAND) that   SIGSEGV
 *                 returns: the fault comes again and ends it
 *
 * Exits 0 only if everything holds.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static int failures;

#define CHECK(condition)                                                      \
	do {                                                                  \
		if (!(condition)) {                                           \
			fprintf(stderr, "muslcrash: FAILED %s (line %d, errno %d)\n", \
			        #condition, __LINE__, errno);                 \
			failures++;                                           \
		}                                                             \
	} while (0)

static volatile int *volatile nowhere;

static volatile int depth_limit = 1 << 30;  /* never reached: the stack ends first */

static int deep(int n)
{
	volatile char pad[512];
	pad[0] = (char)n;
	if (n >= depth_limit)
		return pad[0];
	return deep(n + 1) + pad[0];
}

static void *thread_deep(void *arg)
{
	(void)arg;
	deep(0);
	return 0;
}

static void *thread_null(void *arg)
{
	(void)arg;
	struct timespec ts = { 0, 10 * 1000000L };
	nanosleep(&ts, 0);
	*nowhere = 1;
	return 0;
}

static void returns(int sig)
{
	(void)sig;
}

static int crash(const char *how)
{
	if (strcmp(how, "null") == 0) {
		*nowhere = 1;
	} else if (strcmp(how, "stack") == 0) {
		deep(0);
	} else if (strcmp(how, "thread-stack") == 0) {
		pthread_t t;
		pthread_attr_t a;
		pthread_attr_init(&a);
		pthread_attr_setstacksize(&a, 64 * 1024);
		pthread_create(&t, &a, thread_deep, 0);
		pthread_join(t, 0);
	} else if (strcmp(how, "thread-null") == 0) {
		pthread_t t;
		pthread_create(&t, 0, thread_null, 0);
		for (;;) {              /* the main thread keeps working */
			struct timespec ts = { 0, 1000000L };
			nanosleep(&ts, 0);
		}
	} else if (strcmp(how, "abort") == 0) {
		abort();
	} else if (strcmp(how, "handler") == 0) {
		/* Once: the fault comes again on return, now with the
		 * default action (as on Linux; without SA_RESETHAND it
		 * would come back to the handler for ever). */
		struct sigaction sa;
		memset(&sa, 0, sizeof sa);
		sa.sa_handler = returns;
		sa.sa_flags = SA_RESETHAND;
		sigaction(SIGSEGV, &sa, 0);
		*nowhere = 1;
	}
	return 99;                  /* should not get here */
}

static void expect(const char *self, const char *how, int sig)
{
	pid_t pid;
	char *argv[] = { (char *)self, (char *)how, 0 };
	if (posix_spawn(&pid, self, 0, 0, argv, environ) != 0) {
		CHECK(!"spawn");
		return;
	}
	int status = 0;
	/* At most 10 s: a child that hangs instead of crashing is a failure. */
	pid_t got = 0;
	for (int i = 0; i < 1000 && (got = waitpid(pid, &status, WNOHANG)) == 0; i++) {
		struct timespec ts = { 0, 10 * 1000000L };
		nanosleep(&ts, 0);
	}
	if (got == 0) {
		fprintf(stderr, "muslcrash: %s: still running after 10 s\n", how);
		kill(pid, SIGKILL);
		waitpid(pid, &status, 0);
		failures++;
		return;
	}
	CHECK(got == pid);
	if (!WIFSIGNALED(status) || WTERMSIG(status) != sig) {
		fprintf(stderr, "muslcrash: %s: status %#x, want signal %d\n", how, status, sig);
		failures++;
	}
}

int main(int argc, char **argv)
{
	if (argc > 1)
		return crash(argv[1]);
	expect(argv[0], "null", SIGSEGV);
	expect(argv[0], "stack", SIGSEGV);
	expect(argv[0], "thread-stack", SIGSEGV);
	expect(argv[0], "thread-null", SIGSEGV);
	expect(argv[0], "abort", SIGABRT);
	expect(argv[0], "handler", SIGSEGV);
	/* And the parent goes on: memory, threads, output. */
	void *p = malloc(1 << 20);
	CHECK(p != 0);
	free(p);
	if (failures == 0)
		printf("muslcrash: all checks passed\n");
	return failures == 0 ? 0 : 1;
}
