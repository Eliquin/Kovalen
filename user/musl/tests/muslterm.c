/*
 * muslterm.c - the console's modes through termios (docs/MUSL.md section
 * 5.5, proc/console_mode.h). Someone else types: the kernel's test
 * (musl_test.c, keys injected into the screen's console) or termtest
 * (keys sent to a terminal window). Each step says "muslterm: <step>"
 * on standard output when it is ready for the next keys, so the typist
 * knows when to type.
 *
 *   muslterm raw     cfmakeraw (no ICANON, ECHO, ISIG, ICRNL), then read
 *                    byte by byte: 'a' alone; Up as ESC [ A; Ctrl+C as
 *                    the byte 3 (not a signal); Enter as '\r'. Then VMIN
 *                    0 / VTIME 0 (just look: 0 bytes) and VMIN 0 / VTIME
 *                    2 (0 bytes after about 0.2 s). Ends WITHOUT putting
 *                    the mode back: the kernel must.
 *   muslterm secret  no ECHO, still ICANON: reads a line (typed
 *                    "hunter2", Enter) that must not be shown
 *   muslterm line    the default (ICANON, ECHO, ISIG): a line edited
 *                    with Backspace and an arrow key, "hellp", Backspace,
 *                    "o wo", Left, "rld", Enter -> "hello world\n"; then
 *                    Ctrl+D on an empty line: the end of input
 *   muslterm crash   raw mode, then a write through NULL (SIGSEGV): the
 *                    kernel must put the mode back all the same
 *   muslterm show    prints "muslterm: lflag ICANON ECHO ISIG" (those
 *                    set) - what a new program sees
 *
 * Exits 0 if everything held (crash: never returns).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));

#define CHECK(condition)                                                      \
	do {                                                                  \
		if (!(condition)) {                                           \
			say("FAILED %s (line %d, errno %d)", #condition,     \
			    __LINE__, errno);                                 \
			failures++;                                           \
		}                                                             \
	} while (0)

/* A line on standard output, written at once (no stdio buffer). */
static void say(const char *format, ...)
{
	char line[256] = "muslterm: ";
	int n = (int)strlen(line);
	va_list args;
	va_start(args, format);
	n += vsnprintf(line + n, sizeof line - 1 - (size_t)n, format, args);
	va_end(args);
	if (n > (int)sizeof line - 2)
		n = (int)sizeof line - 2;
	line[n++] = '\n';
	(void)!write(1, line, (size_t)n);
}

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* After "muslterm: <step>", one read: exactly `want` (n bytes). */
static void expect_read(const char *step, const char *want, size_t n)
{
	say("%s", step);
	char buffer[32];
	ssize_t got = read(0, buffer, sizeof buffer);
	CHECK(got == (ssize_t)n && memcmp(buffer, want, n) == 0);
	if (got != (ssize_t)n || memcmp(buffer, want, n) != 0) {
		char shown[3 * 32 + 1] = "";
		for (ssize_t i = 0; i < got && i < 32; i++)
			sprintf(shown + 3 * i, "%02x ", (unsigned char)buffer[i]);
		say("  %s: read %zd bytes: %s", step, got, shown);
	}
}

static void go_raw(void)
{
	struct termios t;
	CHECK(tcgetattr(0, &t) == 0);
	cfmakeraw(&t);
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	CHECK(tcsetattr(0, TCSAFLUSH, &t) == 0);
}

static int raw(void)
{
	struct termios before, t;
	CHECK(tcgetattr(0, &before) == 0);
	/* Nobody has set a mode: what a Linux program expects. */
	CHECK((before.c_lflag & (ICANON | ECHO | ISIG)) == (ICANON | ECHO | ISIG));
	CHECK(before.c_iflag & ICRNL);
	go_raw();
	CHECK(tcgetattr(0, &t) == 0);
	CHECK((t.c_lflag & (ICANON | ECHO | ISIG)) == 0);
	CHECK(!(t.c_iflag & ICRNL));
	CHECK(t.c_cc[VMIN] == 1 && t.c_cc[VTIME] == 0);
	/* Output is always translated: reported honestly. */
	CHECK(t.c_oflag & OPOST);

	expect_read("type a", "a", 1);
	expect_read("type up", "\x1b[A", 3);
	expect_read("type ctrl-c", "\x03", 1);
	expect_read("type enter", "\r", 1);

	/* VMIN 0, VTIME 0: just look. */
	t.c_cc[VMIN] = 0;
	t.c_cc[VTIME] = 0;
	CHECK(tcsetattr(0, TCSANOW, &t) == 0);
	char c;
	long long start = now_ms();
	CHECK(read(0, &c, 1) == 0);
	CHECK(now_ms() - start < 150);
	/* VMIN 0, VTIME 2: at most 0.2 s for a byte. */
	t.c_cc[VTIME] = 2;
	CHECK(tcsetattr(0, TCSANOW, &t) == 0);
	start = now_ms();
	CHECK(read(0, &c, 1) == 0);
	long long waited = now_ms() - start;
	CHECK(waited >= 150 && waited < 2000);
	/* And a key typed now comes at once. */
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	CHECK(tcsetattr(0, TCSANOW, &t) == 0);
	expect_read("type b", "b", 1);
	say("raw %s", failures == 0 ? "passed" : "FAILED");
	return failures;            /* the mode stays raw: the kernel puts it back */
}

static int secret(void)
{
	struct termios t;
	CHECK(tcgetattr(0, &t) == 0);
	t.c_lflag &= ~(tcflag_t)ECHO;
	CHECK(tcsetattr(0, TCSAFLUSH, &t) == 0);
	CHECK(tcgetattr(0, &t) == 0);
	CHECK(!(t.c_lflag & ECHO) && (t.c_lflag & ICANON));
	say("password?");
	char line[64];
	CHECK(fgets(line, sizeof line, stdin) != NULL);
	CHECK(strcmp(line, "hunter2\n") == 0);
	say("secret %s", failures == 0 ? "passed" : "FAILED");
	return failures;
}

static int line(void)
{
	struct termios t;
	CHECK(tcgetattr(0, &t) == 0);
	CHECK((t.c_lflag & (ICANON | ECHO | ISIG)) == (ICANON | ECHO | ISIG));
	say("name?");
	char text[64];
	CHECK(fgets(text, sizeof text, stdin) != NULL);
	CHECK(strcmp(text, "hello world\n") == 0);
	if (strcmp(text, "hello world\n") != 0)
		say("  read \"%s\"", text);
	say("type ctrl-d");
	CHECK(fgets(text, sizeof text, stdin) == NULL && feof(stdin));
	say("line %s", failures == 0 ? "passed" : "FAILED");
	return failures;
}

static volatile int *volatile nowhere;

static int crash(void)
{
	go_raw();
	say("raw, crashing");
	*nowhere = 1;
	return 1;
}

static int show(void)
{
	struct termios t;
	CHECK(tcgetattr(0, &t) == 0);
	say("lflag%s%s%s", (t.c_lflag & ICANON) ? " ICANON" : "",
	    (t.c_lflag & ECHO) ? " ECHO" : "", (t.c_lflag & ISIG) ? " ISIG" : "");
	return failures;
}

int main(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "";
	if (strcmp(what, "raw") == 0)
		return raw();
	if (strcmp(what, "secret") == 0)
		return secret();
	if (strcmp(what, "line") == 0)
		return line();
	if (strcmp(what, "crash") == 0)
		return crash();
	if (strcmp(what, "show") == 0)
		return show();
	say("usage: muslterm raw|secret|line|crash|show");
	return 2;
}
