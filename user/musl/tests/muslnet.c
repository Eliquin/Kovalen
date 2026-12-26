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
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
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

int main(void)
{
	localhost_names();
	connect_by_name();
	hosts_file();
	if (failures == 0)
		printf("muslnet: all checks passed\n");
	return failures == 0 ? 0 : 1;
}
