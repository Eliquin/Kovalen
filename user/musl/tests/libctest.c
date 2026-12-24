/*
 * libctest.c - libc-test (musl's test suite, user/musl/libc-test/) as one
 * program for Kovalen's test ISO.
 *
 * Every test of libc-test's src/functional and src/regression is linked
 * into this binary with its `main` renamed (tools/build_libc_test.sh), so
 * the ISO carries one module instead of a hundred and thirty. Run as
 *
 *     libctest run functional/argv     one test, as its own program would
 *     libctest                         every test, each in its own process
 *
 * With no arguments each test is started with posix_spawn ("run NAME"),
 * its output collected through a pipe, and its exit status judged as
 * libc-test's own runner does: 0 passes, anything else (or a signal, or
 * more than TIMEOUT_S seconds) fails. The failures are compared with the
 * list of expected ones (user/musl/libc-test/expected-failures.txt, each
 * with its reason, compiled in as lt_expected): the program exits 0 only
 * if no test failed that was not expected to. A test that passes although
 * it is on the list is reported, so the list can shrink.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct lt_test {
	const char *name;
	int (*main)(int, char **, char **);
};
extern const struct lt_test lt_tests[];
extern const int lt_count;
extern const char *const lt_expected[];     /* NULL-terminated */

#define TIMEOUT_S 10
#define OUTPUT_MAX 4096

extern char **environ;

static int expected(const char *name)
{
	for (int i = 0; lt_expected[i]; i++)
		if (strcmp(lt_expected[i], name) == 0)
			return 1;
	return 0;
}

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* Run one test in a child; its output in out. The wait status, or -1
 * (could not start), or -2 (timed out and killed). */
static int run_child(const char *self, const char *name, char *out, size_t *out_len)
{
	int p[2];
	*out_len = 0;
	if (pipe(p) != 0)
		return -1;
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, p[1], 1);
	posix_spawn_file_actions_adddup2(&fa, p[1], 2);
	char *argv[] = { (char *)self, "run", (char *)name, NULL };
	pid_t pid;
	int r = posix_spawn(&pid, self, &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	close(p[1]);
	if (r != 0) {
		close(p[0]);
		snprintf(out, OUTPUT_MAX, "posix_spawn: %s\n", strerror(r));
		*out_len = strlen(out);
		return -1;
	}
	long long deadline = now_ms() + TIMEOUT_S * 1000LL;
	int status = 0, done = 0, open_pipe = 1;
	while (!done || open_pipe) {
		if (open_pipe) {
			struct pollfd pf = { p[0], POLLIN, 0 };
			if (poll(&pf, 1, 50) > 0) {
				char buf[512];
				ssize_t n = read(p[0], buf, sizeof buf);
				if (n <= 0) {
					open_pipe = 0;
				} else {
					size_t room = OUTPUT_MAX - 1 - *out_len;
					size_t take = (size_t)n < room ? (size_t)n : room;
					memcpy(out + *out_len, buf, take);
					*out_len += take;
				}
			}
		}
		if (!done) {
			pid_t w = waitpid(pid, &status, WNOHANG);
			if (w == pid)
				done = 1;
		}
		if (done && open_pipe) {
			/* The child is gone; whatever is left is in the pipe. */
			struct pollfd pf = { p[0], POLLIN, 0 };
			if (poll(&pf, 1, 0) <= 0)
				open_pipe = 0;
		}
		if (!done && now_ms() > deadline) {
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
			close(p[0]);
			out[*out_len] = 0;
			return -2;
		}
	}
	close(p[0]);
	out[*out_len] = 0;
	return status;
}

/*
 * libc-test's tests make their files as /tmp/testsuite-XXXXXX and unlink
 * them at the end, often while still open - which Kovalen refuses outside
 * /dev/shm - or not at all when they fail first (fflush-exit, which has
 * no fork). Once the test's program has ended they can go: removed after
 * each test, so the run leaves nothing in /tmp (RAM, for every later
 * program; K654). Returns how many.
 */
static int remove_test_files(void)
{
	char names[16][64];
	int n = 0;
	DIR *d = opendir("/tmp");
	if (!d)
		return 0;
	struct dirent *e;
	while (n < 16 && (e = readdir(d)) != NULL)
		if (strncmp(e->d_name, "testsuite-", 10) == 0 && strlen(e->d_name) < 64)
			strcpy(names[n++], e->d_name);
	closedir(d);
	int removed = 0;
	for (int i = 0; i < n; i++) {
		char path[80];
		snprintf(path, sizeof path, "/tmp/%.63s", names[i]);
		removed += unlink(path) == 0;
	}
	return removed;
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "run") == 0) {
		for (int i = 0; i < lt_count; i++)
			if (strcmp(lt_tests[i].name, argv[2]) == 0) {
				char *targv[] = { argv[2], NULL };
				return lt_tests[i].main(1, targv, environ);
			}
		fprintf(stderr, "libctest: no test %s\n", argv[2]);
		return 2;
	}
	const char *only = argc == 2 ? argv[1] : NULL;
	int run = 0, passed = 0, failed = 0, failed_expected = 0, unexpected_pass = 0;
	static char out[OUTPUT_MAX];
	for (int i = 0; i < lt_count; i++) {
		const char *name = lt_tests[i].name;
		if (only && !strstr(name, only))
			continue;
		size_t len;
		int status = run_child(argv[0], name, out, &len);
		run++;
		int removed = remove_test_files();
		if (removed > 0)
			printf("libctest: %s left %d file(s) in /tmp; removed\n", name, removed);
		int ok = status >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
		int exp = expected(name);
		if (ok) {
			passed++;
			if (exp) {
				unexpected_pass++;
				printf("libctest: PASS %s (on the expected-failure list)\n", name);
			}
			continue;
		}
		failed++;
		if (exp) {
			failed_expected++;
			continue;
		}
		if (status == -2)
			printf("libctest: FAIL %s (timed out after %d s)\n", name, TIMEOUT_S);
		else if (status == -1)
			printf("libctest: FAIL %s (not started)\n", name);
		else if (WIFSIGNALED(status))
			printf("libctest: FAIL %s (signal %d)\n", name, WTERMSIG(status));
		else
			printf("libctest: FAIL %s (exit %d)\n", name, WEXITSTATUS(status));
		if (len)
			printf("%.*s%s", (int)(len > 1500 ? 1500 : len), out,
			       out[len - 1] == '\n' ? "" : "\n");
		fflush(stdout);
	}
	printf("libctest: %d run, %d passed, %d failed (%d expected), %d expected failures passed\n",
	       run, passed, failed, failed_expected, unexpected_pass);
	if (failed == failed_expected)
		printf("libctest: no unexpected failures\n");
	return failed == failed_expected ? 0 : 1;
}
