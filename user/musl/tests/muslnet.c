/*
 * muslnet.c - musl's name lookups on Kovalen (docs/MUSL.md section 5.6c):
 * getaddrinfo, gethostbyname and getnameinfo as a ported program (or a
 * Rust program, through std) calls them.
 *
 * Localhost names (RFC 6761 section 6.3: "localhost", "localhost." and
 * every name ending in ".localhost") must be 127.0.0.1 at once, asked of
 * no DNS server; IPv6 alone has no address (Kovalen has none); the
 * loopback address's name is "localhost"; and the hosts file is
 * /config/hosts, the one Kovalen's own resolver reads. Each answer is
 * timed: a lookup that went to a server would take seconds (musl waits
 * 5 s for one that never answers). Exits 0 only if everything holds.
 *
 * `muslnet dns` (as root: it serves port 53) checks K720: musl asks the
 * person's own name servers ([dns] of /config/network.conf), here a
 * small server of its own on 127.0.0.1:53 that answers one name, and
 * every question carries a new id from the kernel's random generator.
 *
 * `muslnet sigpipe` checks K465: sending on a stream after shutdown
 * fails with EPIPE and raises SIGPIPE in the sending thread, as on Linux,
 * unless MSG_NOSIGNAL is given - through send, sendto, sendmsg, write
 * and writev; ignored, only EPIPE; blocked, it waits pending; left at
 * its default, it ends the program (a copy of this program, spawned).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdatomic.h>
#include <sys/epoll.h>
#include <sys/sendfile.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <signal.h>
#include <spawn.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(condition)                                                      \
	do {                                                                  \
		if (!(condition)) {                                           \
			fprintf(stderr, "muslnet: FAILED %s (line %d)\n",     \
			        #condition, __LINE__);                        \
			failures++;                                           \
		}                                                             \
	} while (0)

/* A lookup answered locally takes well under this; one sent to a server
 * that never answers takes musl's 5 s. */
#define LOCAL_MS 500

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* getaddrinfo(name) for `family` with `flags`: its result, the first
 * address as text in `text` (at least INET6_ADDRSTRLEN), the time. */
static int lookup(const char *name, int family, int flags, char *text, long long *ms)
{
	struct addrinfo hints = { .ai_family = family, .ai_socktype = SOCK_STREAM,
	                          .ai_flags = flags }, *list = NULL;
	long long t0 = now_ms();
	int r = getaddrinfo(name, "80", &hints, &list);
	*ms = now_ms() - t0;
	text[0] = '\0';
	if (r == 0 && list != NULL) {
		if (list->ai_family == AF_INET)
			inet_ntop(AF_INET, &((struct sockaddr_in *)list->ai_addr)->sin_addr,
			          text, INET6_ADDRSTRLEN);
		else if (list->ai_family == AF_INET6)
			inet_ntop(AF_INET6, &((struct sockaddr_in6 *)list->ai_addr)->sin6_addr,
			          text, INET6_ADDRSTRLEN);
	}
	if (list != NULL)
		freeaddrinfo(list);
	return r;
}

static void localhost_names(void)
{
	static const char *const names[] = { "localhost", "localhost.", "LocalHost",
	                                     "app.localhost", "a.b.localhost." };
	char text[INET6_ADDRSTRLEN];
	long long ms;
	for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
		int r = lookup(names[i], AF_UNSPEC, 0, text, &ms);
		printf("muslnet: %s -> %s (%s, %lld ms)\n", names[i], text,
		       r == 0 ? "ok" : gai_strerror(r), ms);
		CHECK(r == 0);
		CHECK(strcmp(text, "127.0.0.1") == 0);
		CHECK(ms < LOCAL_MS);
	}
	/* IPv4 asked for: the same. IPv6 alone: no address, unasked; with
	 * AI_V4MAPPED the IPv4 answer, mapped. */
	CHECK(lookup("localhost", AF_INET, 0, text, &ms) == 0 && strcmp(text, "127.0.0.1") == 0);
	int r = lookup("localhost", AF_INET6, 0, text, &ms);
	CHECK(r == EAI_NODATA);
	CHECK(ms < LOCAL_MS);
	CHECK(lookup("localhost", AF_INET6, AI_V4MAPPED, text, &ms) == 0 &&
	      strcmp(text, "::ffff:127.0.0.1") == 0);
	/* AI_NUMERICHOST: a name is still no number. */
	CHECK(lookup("localhost", AF_UNSPEC, AI_NUMERICHOST, text, &ms) == EAI_NONAME);

	/* gethostbyname, the old interface. */
	struct hostent *h = gethostbyname("localhost");
	CHECK(h != NULL && h->h_addrtype == AF_INET && h->h_length == 4);
	if (h != NULL && h->h_addr_list[0] != NULL)
		CHECK(memcmp(h->h_addr_list[0], "\x7f\0\0\1", 4) == 0);

	/* The way back: 127.x is "localhost", without a PTR question. */
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(80),
	                         .sin_addr.s_addr = htonl(0x7f000001) };
	char host[256], serv[32];
	long long t0 = now_ms();
	CHECK(getnameinfo((struct sockaddr *)&a, sizeof a, host, sizeof host, serv, sizeof serv,
	                  NI_NUMERICSERV) == 0);
	CHECK(strcmp(host, "localhost") == 0 && strcmp(serv, "80") == 0);
	a.sin_addr.s_addr = htonl(0x7f000102);
	CHECK(getnameinfo((struct sockaddr *)&a, sizeof a, host, sizeof host, NULL, 0,
	                  NI_NAMEREQD) == 0 && strcmp(host, "localhost") == 0);
	CHECK(now_ms() - t0 < LOCAL_MS);
	CHECK(getnameinfo((struct sockaddr *)&a, sizeof a, host, sizeof host, NULL, 0,
	                  NI_NUMERICHOST) == 0 && strcmp(host, "127.0.1.2") == 0);
	struct sockaddr_in6 six = { .sin6_family = AF_INET6 };
	six.sin6_addr.s6_addr[15] = 1;                  /* ::1 */
	CHECK(getnameinfo((struct sockaddr *)&six, sizeof six, host, sizeof host, NULL, 0,
	                  NI_NAMEREQD) == 0 && strcmp(host, "localhost") == 0);
}

/* What the lookup gives is usable: a TCP connection to "localhost". */
static void connect_by_name(void)
{
	int l = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(l >= 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000001) };
	socklen_t size = sizeof a;
	CHECK(bind(l, (struct sockaddr *)&a, sizeof a) == 0 && listen(l, 1) == 0 &&
	      getsockname(l, (struct sockaddr *)&a, &size) == 0);
	char port[8];
	snprintf(port, sizeof port, "%u", ntohs(a.sin_port));
	struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *list;
	CHECK(getaddrinfo("localhost", port, &hints, &list) == 0);
	int c = socket(list->ai_family, list->ai_socktype, list->ai_protocol);
	CHECK(c >= 0 && connect(c, list->ai_addr, list->ai_addrlen) == 0);
	int s = accept(l, NULL, NULL);
	CHECK(s >= 0 && write(c, "hi", 2) == 2);
	char b[2] = { 0 };
	CHECK(read(s, b, 2) == 2 && memcmp(b, "hi", 2) == 0);
	freeaddrinfo(list);
	close(s);
	close(c);
	close(l);
}

/* /config/hosts, both ways - only if this account has none: a person's
 * real file is never touched. */
static void hosts_file(void)
{
	struct stat st;
	if (stat("/config/hosts", &st) == 0 || errno != ENOENT) {
		printf("muslnet: /config/hosts exists here; its check is skipped\n");
		return;
	}
	int f = open("/config/hosts", O_WRONLY | O_CREAT | O_EXCL, 0644);
	if (f < 0) {
		printf("muslnet: can't make /config/hosts (errno %d); its check is skipped\n", errno);
		return;
	}
	static const char text[] = "# muslnet's\n10.1.2.3   kv-muslnet-host kv-alias # here\n";
	CHECK(write(f, text, sizeof text - 1) == (ssize_t)(sizeof text - 1));
	close(f);
	char got[INET6_ADDRSTRLEN];
	long long ms;
	CHECK(lookup("kv-alias", AF_INET, 0, got, &ms) == 0 && strcmp(got, "10.1.2.3") == 0);
	CHECK(ms < LOCAL_MS);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(0x0a010203) };
	char host[256];
	CHECK(getnameinfo((struct sockaddr *)&a, sizeof a, host, sizeof host, NULL, 0,
	                  NI_NAMEREQD) == 0 && strcmp(host, "kv-muslnet-host") == 0);
	/* A hosts line can't make a localhost name point elsewhere: those
	 * are answered first. */
	f = open("/config/hosts", O_WRONLY | O_APPEND);
	static const char bad[] = "10.9.9.9 evil.localhost\n";
	CHECK(f >= 0 && write(f, bad, sizeof bad - 1) == (ssize_t)(sizeof bad - 1));
	close(f);
	CHECK(lookup("evil.localhost", AF_INET, 0, got, &ms) == 0 && strcmp(got, "127.0.0.1") == 0);
	CHECK(unlink("/config/hosts") == 0);
}

/* ------------------------------------------------ K720: name servers -- */

#define DNS_NAME   "k720.kovalen.test"
#define DNS_ANSWER 0xC0000237u          /* 192.0.2.55 */
#define DNS_IDS    16

static int dns_socket = -1;
static volatile int dns_stop;
static unsigned short dns_ids[DNS_IDS];
static volatile int dns_count, dns_answered;

/* The test's server: an A question for DNS_NAME gets DNS_ANSWER; any
 * other question an empty NOERROR answer. Each question's id is noted. */
static void *dns_server(void *unused)
{
	(void)unused;
	unsigned char q[512], a[600];
	while (!dns_stop) {
		struct sockaddr_in from;
		socklen_t fl = sizeof from;
		ssize_t n = recvfrom(dns_socket, q, sizeof q, 0, (struct sockaddr *)&from, &fl);
		if (n < 17)
			continue;
		if (dns_count < DNS_IDS)
			dns_ids[dns_count] = (unsigned short)(q[0] << 8 | q[1]);
		dns_count++;
		/* The question: from byte 12 to its end (name, type, class). */
		size_t i = 12;
		char name[256];
		size_t nl = 0;
		while (i < (size_t)n && q[i] != 0 && q[i] < 64 && i + q[i] < (size_t)n) {
			if (nl) name[nl++] = '.';
			memcpy(name + nl, q + i + 1, q[i]);
			nl += q[i];
			i += q[i] + 1;
			if (nl > 200) break;
		}
		name[nl] = 0;
		if (i + 5 > (size_t)n)
			continue;
		size_t qend = i + 5;
		unsigned type = (unsigned)(q[i + 1] << 8 | q[i + 2]);
		memcpy(a, q, qend);
		a[2] = 0x81;                    /* a response, recursion desired */
		a[3] = 0x80;                    /* recursion available, NOERROR */
		a[6] = a[7] = 0;
		a[8] = a[9] = a[10] = a[11] = 0;
		size_t len = qend;
		if (type == 1 && strcmp(name, DNS_NAME) == 0) {
			static const unsigned char rr[] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4 };
			memcpy(a + len, rr, sizeof rr);
			len += sizeof rr;
			a[len++] = DNS_ANSWER >> 24;
			a[len++] = DNS_ANSWER >> 16 & 0xFF;
			a[len++] = DNS_ANSWER >> 8 & 0xFF;
			a[len++] = DNS_ANSWER & 0xFF;
			a[7] = 1;
			dns_answered++;
		}
		sendto(dns_socket, a, len, 0, (struct sockaddr *)&from, fl);
	}
	return NULL;
}

static int name_servers(void)
{
	struct stat st;
	if (stat("/config/network.conf", &st) == 0 || errno != ENOENT) {
		printf("muslnet: /config/network.conf exists here; the check needs a clean account\n");
		return 1;
	}
	dns_socket = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(53),
	                          .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	CHECK(dns_socket >= 0);
	CHECK(bind(dns_socket, (struct sockaddr *)&me, sizeof me) == 0);
	struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
	setsockopt(dns_socket, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	pthread_t server;
	CHECK(pthread_create(&server, NULL, dns_server, NULL) == 0);
	int f = open("/config/network.conf", O_WRONLY | O_CREAT | O_EXCL, 0644);
	CHECK(f >= 0);
	static const char conf[] = "# muslnet's (K720)\n[dns]\nmode = \"custom\"\n"
	                           "servers = [\"0.0.0.0\", \"127.0.0.1\"]\n";
	CHECK(f >= 0 && write(f, conf, sizeof conf - 1) == (ssize_t)(sizeof conf - 1));
	if (f >= 0)
		close(f);

	/* The name, through the person's server, several times: each
	 * question a new id. */
	char got[INET6_ADDRSTRLEN];
	long long ms;
	for (int k = 0; k < 4; k++) {
		CHECK(lookup(DNS_NAME, AF_INET, 0, got, &ms) == 0 && strcmp(got, "192.0.2.55") == 0);
		CHECK(ms < 2000);
	}
	CHECK(dns_answered >= 4);
	int same = 0;
	for (int i = 1; i < dns_count && i < DNS_IDS; i++)
		for (int j = 0; j < i; j++)
			same += dns_ids[i] == dns_ids[j];
	CHECK(dns_count >= 4 && same == 0);
	/* A name the server doesn't know: no address, quickly. */
	CHECK(lookup("nosuch.kovalen.test", AF_INET, 0, got, &ms) != 0 && ms < 2000);
	struct hostent *h = gethostbyname(DNS_NAME);
	CHECK(h != NULL && h->h_length == 4 && h->h_addr_list[0] != NULL &&
	      ((unsigned char *)h->h_addr_list[0])[3] == 55);
	printf("muslnet: %d questions, ids %04x %04x %04x %04x\n", dns_count, dns_ids[0],
	       dns_ids[1], dns_ids[2], dns_ids[3]);

	/* Automatic again: the person's server is no longer asked. */
	CHECK(unlink("/config/network.conf") == 0);
	f = open("/config/network.conf", O_WRONLY | O_CREAT | O_EXCL, 0644);
	static const char automatic[] = "[dns]\nmode = \"automatic\"\nservers = [\"127.0.0.1\"]\n";
	CHECK(f >= 0 && write(f, automatic, sizeof automatic - 1) == (ssize_t)(sizeof automatic - 1));
	if (f >= 0)
		close(f);
	int before = dns_count;
	int r = lookup(DNS_NAME, AF_INET, 0, got, &ms);
	CHECK(dns_count == before);
	/* With no DHCP server either, nobody is asked: at once, "try again"
	 * (musl asked 127.0.0.1 and waited 5 s). */
	if (r == EAI_AGAIN)
		CHECK(ms < 500);
	printf("muslnet: automatic: %s in %lld ms\n", r == 0 ? "found" : gai_strerror(r), ms);
	CHECK(unlink("/config/network.conf") == 0);
	dns_stop = 1;
	pthread_join(server, NULL);
	close(dns_socket);
	if (failures == 0)
		printf("muslnet: all checks passed\n");
	return failures == 0 ? 0 : 1;
}

/* ------------------------------------------------ SIGPIPE (K465) -- */

extern char **environ;
static volatile sig_atomic_t pipes;

static void on_pipe(int sig)
{
	(void)sig;
	pipes++;
}

/* A connected TCP pair on 127.0.0.1 whose sending side *c has been shut
 * for writing: every send on it is EPIPE. 0, or -1. */
static int shut_pair(int *c, int *s)
{
	int l = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t al = sizeof a;
	if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof a) != 0 || listen(l, 1) != 0 ||
	    getsockname(l, (struct sockaddr *)&a, &al) != 0)
		return -1;
	*c = socket(AF_INET, SOCK_STREAM, 0);
	if (*c < 0 || connect(*c, (struct sockaddr *)&a, sizeof a) != 0)
		return -1;
	*s = accept(l, NULL, NULL);
	close(l);
	if (*s < 0 || shutdown(*c, SHUT_WR) != 0)
		return -1;
	return 0;
}

/* The child's side: one send after shutdown, with or without
 * MSG_NOSIGNAL, SIGPIPE at its default. Exits 0 if it lived (it must,
 * with MSG_NOSIGNAL), 3 if the setup failed. */
static int sigpipe_child(int nosignal)
{
	int c, s;
	if (shut_pair(&c, &s) != 0)
		return 3;
	ssize_t r = send(c, "x", 1, nosignal ? MSG_NOSIGNAL : 0);
	return r == -1 && errno == EPIPE ? 0 : 4;
}

/* How a spawned `muslnet MODE` ended: its wait status, or -1. */
static int spawn_status(const char *self, const char *mode)
{
	char *argv[] = { (char *)self, (char *)mode, 0 };
	pid_t pid;
	int status;
	if (posix_spawn(&pid, self, NULL, NULL, argv, environ) != 0)
		return -1;
	if (waitpid(pid, &status, 0) != pid)
		return -1;
	return status;
}

static int sigpipes(const char *self)
{
	int c, s;
	CHECK(shut_pair(&c, &s) == 0);
	struct sigaction sa = { .sa_handler = on_pipe };
	sigemptyset(&sa.sa_mask);
	CHECK(sigaction(SIGPIPE, &sa, NULL) == 0);

	errno = 0;
	CHECK(send(c, "x", 1, 0) == -1 && errno == EPIPE && pipes == 1);
	CHECK(send(c, "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE && pipes == 1);
	CHECK(sendto(c, "x", 1, 0, NULL, 0) == -1 && errno == EPIPE && pipes == 2);
	CHECK(sendto(c, "x", 1, MSG_NOSIGNAL | MSG_DONTWAIT, NULL, 0) == -1 && errno == EPIPE &&
	      pipes == 2);
	CHECK(write(c, "x", 1) == -1 && errno == EPIPE && pipes == 3);
	struct iovec v[2] = { { "a", 1 }, { "b", 1 } };
	CHECK(writev(c, v, 2) == -1 && errno == EPIPE && pipes == 4);
	struct msghdr m = { .msg_iov = v, .msg_iovlen = 2 };
	CHECK(sendmsg(c, &m, MSG_NOSIGNAL) == -1 && errno == EPIPE && pipes == 4);
	CHECK(sendmsg(c, &m, 0) == -1 && errno == EPIPE && pipes == 5);

	/* Ignored: the error alone. */
	CHECK(signal(SIGPIPE, SIG_IGN) != SIG_ERR);
	CHECK(send(c, "x", 1, 0) == -1 && errno == EPIPE && pipes == 5);

	/* Blocked: pending afterwards, taken by sigtimedwait, no handler. */
	CHECK(sigaction(SIGPIPE, &sa, NULL) == 0);
	sigset_t set, pending;
	sigemptyset(&set);
	sigaddset(&set, SIGPIPE);
	CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
	CHECK(write(c, "x", 1) == -1 && errno == EPIPE && pipes == 5);
	CHECK(sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE));
	struct timespec none = { 0, 0 };
	CHECK(sigtimedwait(&set, NULL, &none) == SIGPIPE);
	CHECK(send(c, "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE);
	CHECK(sigpending(&pending) == 0 && !sigismember(&pending, SIGPIPE));
	CHECK(sigprocmask(SIG_UNBLOCK, &set, NULL) == 0);
	CHECK(pipes == 5);

	/* A send that works raises nothing. */
	CHECK(send(s, "ok", 2, 0) == 2 && pipes == 5);
	char b[2];
	CHECK(recv(c, b, 2, MSG_WAITALL) == 2 && memcmp(b, "ok", 2) == 0);
	close(c);
	close(s);
	signal(SIGPIPE, SIG_DFL);

	/* At its default SIGPIPE ends the program; MSG_NOSIGNAL spares it. */
	int st = spawn_status(self, "sigpipe-default");
	CHECK(st != -1 && WIFSIGNALED(st) && WTERMSIG(st) == SIGPIPE);
	st = spawn_status(self, "sigpipe-nosignal");
	CHECK(st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
	if (failures == 0)
		printf("muslnet: all checks passed\n");
	return failures == 0 ? 0 : 1;
}

/* ------------------------------------------- audit 14: socket rules -- */

static int udp_pair(int *a, int *b, struct sockaddr_in *to)
{
	*a = socket(AF_INET, SOCK_DGRAM, 0);
	*b = socket(AF_INET, SOCK_DGRAM, 0);
	if (*a < 0 || *b < 0)
		return -1;
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t len = sizeof sa;
	if (bind(*b, (struct sockaddr *)&sa, sizeof sa) != 0 ||
	    getsockname(*b, (struct sockaddr *)&sa, &len) != 0 ||
	    connect(*a, (struct sockaddr *)&sa, sizeof sa) != 0)
		return -1;
	*to = sa;
	return 0;
}

static int tcp_pair(int *c, int *s)
{
	*c = *s = -1;
	int l = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t len = sizeof sa;
	if (l < 0 || bind(l, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(l, 1) != 0 ||
	    getsockname(l, (struct sockaddr *)&sa, &len) != 0)
		return -1;
	*c = socket(AF_INET, SOCK_STREAM, 0);
	if (*c < 0 || connect(*c, (struct sockaddr *)&sa, sizeof sa) != 0)
		return -1;
	*s = accept(l, NULL, NULL);
	close(l);
	return *s >= 0 ? 0 : -1;
}

static unsigned char pattern_at(long i)
{
	return (unsigned char)(i * 7 + (i >> 9));
}

/* sendfile without an offset on a non-blocking socket that fills up:
 * the file's position moves by what was SENT, so nothing read is lost
 * (before: by what was read, the unsent part of the last piece gone). */
static void check_sendfile_short_write(void)
{
	const long size = 1 << 20;
	const char *path = "/tmp/muslnet-sendfile";
	int f = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	CHECK(f >= 0);
	if (f < 0)
		return;
	static unsigned char block[8192];
	for (long at = 0; at < size; at += (long)sizeof block) {
		for (long i = 0; i < (long)sizeof block; i++)
			block[i] = pattern_at(at + i);
		CHECK(write(f, block, sizeof block) == (ssize_t)sizeof block);
	}
	CHECK(lseek(f, 0, SEEK_SET) == 0);
	int c = -1, s = -1;
	CHECK(tcp_pair(&c, &s) == 0);
	if (c < 0 || s < 0) {
		close(f);
		return;
	}
	CHECK(fcntl(c, F_SETFL, O_NONBLOCK) == 0);
	long sent = 0, got = 0;
	int shorts = 0, bad = 0;
	long long end = now_ms() + 20000;
	while (got < size && now_ms() < end) {
		if (sent < size) {
			ssize_t n = sendfile(c, f, NULL, (size_t)(size - sent));
			if (n > 0) {
				sent += n;
				if (sent < size)
					shorts++;
			} else if (n < 0 && errno != EAGAIN) {
				CHECK(!"sendfile failed");
				break;
			}
			CHECK(lseek(f, 0, SEEK_CUR) == sent);
			if (lseek(f, 0, SEEK_CUR) != sent)
				break;
		}
		ssize_t r = recv(s, block, sizeof block, MSG_DONTWAIT);
		for (ssize_t i = 0; i < r; i++)
			bad += block[i] != pattern_at(got + i);
		if (r > 0)
			got += r;
	}
	CHECK(sent == size && got == size && bad == 0);
	CHECK(shorts > 0);                  /* the socket did fill up */
	/* The input must be a file, as on Linux. */
	int p[2];
	CHECK(pipe(p) == 0);
	errno = 0;
	CHECK(sendfile(c, p[0], NULL, 10) == -1 && errno == EINVAL);
	close(p[0]);
	close(p[1]);
	close(c);
	close(s);
	close(f);
	unlink(path);
}

/* recvmmsg with MSG_WAITFORONE: one datagram there, eight asked - the
 * one comes back at once (it used to wait for all eight; the 2 s
 * receive timeout here only keeps an old layer from hanging the test). */
static void check_recvmmsg(void)
{
	int a = -1, b = -1;
	struct sockaddr_in to;
	CHECK(udp_pair(&a, &b, &to) == 0);
	if (a < 0 || b < 0)
		return;
	struct timeval tv = { 2, 0 };
	CHECK(setsockopt(b, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0);
	CHECK(send(a, "one", 3, 0) == 3);
	char bufs[8][16];
	struct iovec iov[8];
	struct mmsghdr v[8];
	memset(v, 0, sizeof v);
	for (int i = 0; i < 8; i++) {
		iov[i].iov_base = bufs[i];
		iov[i].iov_len = sizeof bufs[i];
		v[i].msg_hdr.msg_iov = &iov[i];
		v[i].msg_hdr.msg_iovlen = 1;
	}
	long long start = now_ms();
	CHECK(recvmmsg(b, v, 8, MSG_WAITFORONE, NULL) == 1);
	CHECK(now_ms() - start < 1000);
	CHECK(v[0].msg_len == 3 && memcmp(bufs[0], "one", 3) == 0);
	/* Three there: all three, then no wait. */
	for (int i = 0; i < 3; i++)
		CHECK(send(a, "abc", 3, 0) == 3);
	usleep(20000);
	start = now_ms();
	CHECK(recvmmsg(b, v, 8, MSG_WAITFORONE, NULL) == 3);
	CHECK(now_ms() - start < 1000);
	/* MSG_DONTWAIT with nothing there: EAGAIN. */
	errno = 0;
	CHECK(recvmmsg(b, v, 8, MSG_DONTWAIT, NULL) == -1 && errno == EAGAIN);
	/* The timeout is looked at after each datagram (Linux's rule): a
	 * zero one returns after the first. */
	CHECK(send(a, "x", 1, 0) == 1 && send(a, "y", 1, 0) == 1);
	usleep(20000);
	struct timespec zero = { 0, 0 };
	CHECK(recvmmsg(b, v, 8, 0, &zero) == 1);
	CHECK(recvmmsg(b, v, 8, MSG_DONTWAIT, NULL) == 1);
	struct timespec bad = { 0, 1000000000L };
	errno = 0;
	CHECK(recvmmsg(b, v, 8, 0, &bad) == -1 && errno == EINVAL);
	close(a);
	close(b);
}

/* writev and readv on a UDP socket keep a datagram whole: 6 KiB in two
 * pieces is ONE datagram of 6 KiB (above 4 KiB it went piece by piece,
 * two datagrams), and readv scatters one datagram over its pieces (it
 * filled the first only and the rest was lost). Bigger than a datagram
 * can be: EMSGSIZE. */
static void check_udp_vectors(void)
{
	int a = -1, b = -1;
	struct sockaddr_in to;
	CHECK(udp_pair(&a, &b, &to) == 0);
	if (a < 0 || b < 0)
		return;
	static char head[16], body[12000], got[16384];
	for (int i = 0; i < (int)sizeof head; i++)
		head[i] = (char)('A' + i);
	for (int i = 0; i < (int)sizeof body; i++)
		body[i] = (char)i;
	struct iovec out[2] = { { head, sizeof head }, { body, 6144 - sizeof head } };
	CHECK(writev(a, out, 2) == 6144);
	CHECK(recv(b, got, sizeof got, 0) == 6144);
	CHECK(memcmp(got, head, sizeof head) == 0 && memcmp(got + 16, body, 6128) == 0);
	errno = 0;
	CHECK(recv(b, got, sizeof got, MSG_DONTWAIT) == -1 && errno == EAGAIN);
	/* 12016 bytes (above the stack's gather: a mapping) in, readv out. */
	out[1].iov_len = sizeof body;
	CHECK(writev(a, out, 2) == (ssize_t)(sizeof head + sizeof body));
	static char h2[16], b2[16000];
	struct iovec in[2] = { { h2, sizeof h2 }, { b2, sizeof b2 } };
	CHECK(readv(b, in, 2) == (ssize_t)(sizeof head + sizeof body));
	CHECK(memcmp(h2, head, sizeof head) == 0 && memcmp(b2, body, sizeof body) == 0);
	/* sendmsg past the largest datagram. */
	static char huge[40000];
	struct iovec big[2] = { { huge, sizeof huge }, { huge, sizeof huge } };
	errno = 0;
	CHECK(writev(a, big, 2) == -1 && errno == EMSGSIZE);
	close(a);
	close(b);
}

/* MSG_DONTWAIT is this call's only. A thread in a blocking recv on the
 * same socket never gets EAGAIN from it (the layer used to switch the
 * whole socket to non-blocking around the call), and a mode set with
 * fcntl stays as it was set. */
static int dw_socket;
static atomic_int dw_received, dw_failed, dw_done;

static void *dw_reader(void *arg)
{
	(void)arg;
	char c[8];
	while (atomic_load(&dw_received) < 200) {
		ssize_t r = recv(dw_socket, c, sizeof c, 0);
		if (r < 0) {
			atomic_store(&dw_failed, errno);
			break;
		}
		atomic_fetch_add(&dw_received, 1);
	}
	atomic_store(&dw_done, 1);
	return NULL;
}

static void check_dontwait_is_per_call(void)
{
	int a = -1, b = -1;
	struct sockaddr_in to;
	CHECK(udp_pair(&a, &b, &to) == 0);
	if (a < 0 || b < 0)
		return;
	char c[8];
	errno = 0;
	CHECK(recv(b, c, sizeof c, MSG_DONTWAIT) == -1 && errno == EAGAIN);
	CHECK(!(fcntl(b, F_GETFL) & O_NONBLOCK));
	/* The mode set meanwhile stays: non-blocking, a DONTWAIT call, still
	 * non-blocking - a plain recv must not wait. */
	CHECK(fcntl(b, F_SETFL, O_NONBLOCK) == 0);
	CHECK(recv(b, c, sizeof c, MSG_DONTWAIT) == -1 && errno == EAGAIN);
	long long start = now_ms();
	errno = 0;
	CHECK(recv(b, c, sizeof c, 0) == -1 && errno == EAGAIN);
	CHECK(now_ms() - start < 500);
	CHECK(fcntl(b, F_SETFL, 0) == 0);
	/* The race. */
	dw_socket = b;
	atomic_store(&dw_received, 0);
	atomic_store(&dw_failed, 0);
	atomic_store(&dw_done, 0);
	pthread_t t;
	CHECK(pthread_create(&t, NULL, dw_reader, NULL) == 0);
	int stolen = 0;
	long long end = now_ms() + 10000;
	while (!atomic_load(&dw_done) && now_ms() < end) {
		for (int i = 0; i < 50; i++)
			if (recv(b, c, sizeof c, MSG_DONTWAIT) > 0)
				stolen++;
		send(a, "d", 1, 0);
	}
	if (!atomic_load(&dw_done)) {
		for (int i = 0; i < 300; i++)
			send(a, "d", 1, 0);
	}
	CHECK(pthread_join(t, NULL) == 0);
	CHECK(atomic_load(&dw_failed) == 0);
	CHECK(atomic_load(&dw_received) >= 200);
	close(a);
	close(b);
}

/* Small stacks: recvmsg with 60000 bytes of pieces and an epoll_wait,
 * each on a thread with a 16 KiB stack (the layer used to take the
 * pieces' total, up to 64 KiB, and 16 KiB for every epoll_wait, from the
 * stack). */
static int small_udp;
static int small_epoll;
static atomic_int small_ok;

static void *small_stack_calls(void *arg)
{
	(void)arg;
	static char p1[30000], p2[30000];
	struct iovec in[2] = { { p1, sizeof p1 }, { p2, sizeof p2 } };
	struct msghdr m = { .msg_iov = in, .msg_iovlen = 2 };
	ssize_t r = recvmsg(small_udp, &m, 0);
	struct epoll_event ev[4];
	int n = epoll_wait(small_epoll, ev, 4, 1000);
	if (r == 100 && n == 1)
		atomic_store(&small_ok, 1);
	return NULL;
}

static void check_small_stacks(void)
{
	int a = -1, b = -1;
	struct sockaddr_in to;
	CHECK(udp_pair(&a, &b, &to) == 0);
	if (a < 0 || b < 0)
		return;
	small_udp = b;
	small_epoll = epoll_create1(0);
	CHECK(small_epoll >= 0);
	int p[2];
	CHECK(pipe(p) == 0);
	struct epoll_event e = { .events = EPOLLIN, .data.fd = p[0] };
	CHECK(epoll_ctl(small_epoll, EPOLL_CTL_ADD, p[0], &e) == 0);
	CHECK(write(p[1], "x", 1) == 1);
	static char hundred[100];
	CHECK(send(a, hundred, sizeof hundred, 0) == 100);
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	CHECK(pthread_attr_setstacksize(&attr, 16384) == 0);
	atomic_store(&small_ok, 0);
	pthread_t t;
	CHECK(pthread_create(&t, &attr, small_stack_calls, NULL) == 0);
	CHECK(pthread_join(t, NULL) == 0);
	CHECK(atomic_load(&small_ok) == 1);
	pthread_attr_destroy(&attr);
	/* maxevents above the old 1024 cap: Linux takes it. */
	static struct epoll_event many[4096];
	CHECK(epoll_wait(small_epoll, many, 4096, 0) == 1);
	close(p[0]);
	close(p[1]);
	close(small_epoll);
	close(a);
	close(b);
}

static int socket_rules(void)
{
	check_sendfile_short_write();
	check_recvmmsg();
	check_udp_vectors();
	check_dontwait_is_per_call();
	check_small_stacks();
	if (failures == 0)
		printf("muslnet: all checks passed\n");
	return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "sigpipe") == 0)
		return sigpipes(argv[0]);
	if (argc == 2 && strcmp(argv[1], "sigpipe-default") == 0)
		return sigpipe_child(0);
	if (argc == 2 && strcmp(argv[1], "sigpipe-nosignal") == 0)
		return sigpipe_child(1);
	if (argc == 2 && strcmp(argv[1], "dns") == 0)
		return name_servers();
	if (argc == 2 && strcmp(argv[1], "sockets") == 0)
		return socket_rules();
	localhost_names();
	connect_by_name();
	hosts_file();
	if (failures == 0)
		printf("muslnet: all checks passed\n");
	return failures == 0 ? 0 : 1;
}
