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
#include <sys/time.h>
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

int main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "dns") == 0)
		return name_servers();
	localhost_names();
	connect_by_name();
	hosts_file();
	if (failures == 0)
		printf("muslnet: all checks passed\n");
	return failures == 0 ? 0 : 1;
}
