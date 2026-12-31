/*
 * sockettest - checks SYS_SOCKET from user mode, over the loopback
 * interface (127.0.0.1), as an ordinary user. Run by the kernel tests
 * (src/net/socket_test.c).
 *
 *   sockettest             every check below; exit code = failures
 *   sockettest hold PORT   (for the cleanup test) connect to 127.0.0.1
 *                          PORT, say "hi", then wait forever - until the
 *                          kernel test kills this program mid-connection
 *   sockettest net         (for the network permission tests,
 *                          src/net/netaccess_test.c) try what an app's
 *                          `network` line decides: a TCP and a UDP socket
 *                          and a ping; and NET_OFF, which only root may.
 *                          Exit code: 0 all allowed, 10 all refused with
 *                          -EACCES, 20 and more: something else
 *   sockettest net-child   the same, in a child it starts (/bin/sockettest
 *                          net): its exit code, or 30 if it can't start it
 *   sockettest net-terminal  the same, typed into a terminal window's
 *                          shell (SYS_TERMINAL_OPEN; audit 13): 0 or 10
 *                          as `net` said there, 31 no terminal, 32 no
 *                          answer in time
 *   sockettest out         (for the firewall's outgoing rules, G7b:
 *                          src/security/apps_test.c, installed as an app)
 *                          connect a UDP socket to 127.0.0.1:9 and to
 *                          127.0.0.2:9. Exit code: 0 the first allowed
 *                          and the second refused (-EACCES), 1 both
 *                          allowed, 2 both refused, 3 anything else
 *   sockettest loopback    only the TCP stream and UDP checks, all over
 *                          127.0.0.1: what must keep working with the
 *                          network switched off (netaccess_test.c)
 *
 *   sockettest hosts       (as root; audit 14, L7) /config/hosts with an
 *                          address token too long to be one and lines past
 *                          the 16 KiB the client reads: neither may name a
 *                          host. The file is put back as it was. Exit
 *                          code = failures
 *
 *   sockettest udp-send ADDRESS PORT COUNT SIZE
 *                          (for the per-app counters and cap, G7b:
 *                          src/net/fwguard_test.c) send COUNT datagrams of
 *                          SIZE bytes to ADDRESS (a number, as abi/net.h
 *                          writes addresses) PORT, then one to 127.0.0.1.
 *                          Exit code: 0 all sent, 40 a send failed with
 *                          -EDQUOT (the app's cap) after the loopback one
 *                          still went, 41 any other failure, 2 bad
 *                          arguments. Prints how many were sent
 *
 * The checks: hostile arguments (bad handles, pointers, options), TCP
 * through a listening socket with data both ways and a clean close, a
 * megabyte with a checksum, refused connections, timeouts and
 * non-blocking mode, an accept with no handle slot left (a reset, K1071),
 * handle_wait on sockets, UDP with port-unreachable
 * errors, the port rules (in use, below 1024), the sockets list, and
 * the BSD-style helpers in sockets.h.
 */
#include "kovalen.h"
#include "sockets.h"
#include "dns.h"

static int failures;

#define EXPECT(call, expected)                                                 \
    do {                                                                       \
        int64_t got_ = (int64_t)(call);                                        \
        if (got_ != (int64_t)(expected)) {                                     \
            printf("sockettest: FAILED line %d: %s = %ld (%s), expected %ld\n", \
                   __LINE__, #call, (long)got_,                                \
                   got_ < 0 ? error_name((int)-got_) : "", (long)(expected));  \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            printf("sockettest: FAILED line %d: %s\n", __LINE__, #condition);  \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define KERNEL_ADDRESS  0xffffffff80000000ull
#define UNMAPPED        0x0000000000001000ull
#define CODE            0x400000ull         /* our own code: read-only */
#define LOOPBACK        NET_IPV4(127, 0, 0, 1)

/* ------------------------------------------------------- arguments -- */

static void test_arguments(void)
{
    EXPECT(syscall2(SYS_SOCKET, 99, 0), -EINVAL);
    EXPECT(syscall3(SYS_SOCKET, (uint64_t)-1, 0, 0), -EINVAL);
    EXPECT(socket_create(0, 0), -EINVAL);
    EXPECT(socket_create(3, 0), -EINVAL);
    EXPECT(socket_create(SOCKET_STREAM, 0x80), -EINVAL);
    EXPECT(socket_send(-1, "x", 1), -EBADF);
    EXPECT(socket_send(1000, "x", 1), -EBADF);
    EXPECT(socket_poll(12345), -EBADF);
    int shm = shm_create(4096);                 /* a handle, but not a socket */
    CHECK(shm >= 0);
    EXPECT(socket_send(shm, "x", 1), -ENOTSOCK);
    handle_close(shm);

    int s = socket_create(SOCKET_STREAM, 0);
    CHECK(s >= 0);
    EXPECT(syscall3(SYS_SOCKET, SOCKET_BIND, s, KERNEL_ADDRESS), -EFAULT);
    EXPECT(syscall3(SYS_SOCKET, SOCKET_BIND, s, UNMAPPED), -EFAULT);
    struct socket_address bad = { LOOPBACK, 5000, 1 };          /* reserved != 0 */
    EXPECT(syscall3(SYS_SOCKET, SOCKET_BIND, s, &bad), -EINVAL);
    EXPECT(socket_bind(s, NET_IPV4(10, 9, 8, 7), 5000), -EADDRNOTAVAIL);
    EXPECT(socket_bind(s, 0, 80), -EACCES);    /* below 1024: root only */
    EXPECT(socket_send(s, "x", 1), -ENOTCONN);
    EXPECT(syscall4(SYS_SOCKET, SOCKET_SEND, s, KERNEL_ADDRESS, 10), -EFAULT);
    EXPECT(socket_setopt(s, 999, 1), -EINVAL);
    EXPECT(socket_getopt(s, 999), -EINVAL);
    EXPECT(socket_setopt(s, SOCKET_OPT_RECV_BUFFER, 1ull << 40), 0);   /* clamped */
    EXPECT(socket_getopt(s, SOCKET_OPT_RECV_BUFFER), SOCKET_BUFFER_MAX);
    EXPECT(socket_getopt(s, SOCKET_OPT_TYPE), SOCKET_STREAM);
    EXPECT(socket_getopt(s, SOCKET_OPT_STATE), SOCKET_STATE_CLOSED);
    EXPECT(socket_shutdown(s, 7), -EINVAL);
    EXPECT(socket_listen(s, 4), 0);
    struct socket_address me;
    EXPECT(socket_name(s, false, &me), 0);
    CHECK(me.port >= SOCKET_EPHEMERAL_FIRST);  /* listen picked a port */
    EXPECT(socket_name(s, true, &me), -ENOTCONN);
    EXPECT(syscall4(SYS_SOCKET, SOCKET_NAME, s, CODE, 0), -EFAULT);
    EXPECT(syscall3(SYS_SOCKET, SOCKET_ACCEPT, s, KERNEL_ADDRESS), -EFAULT);
    socket_setopt(s, SOCKET_OPT_NONBLOCK, 1);
    EXPECT(socket_accept(s, NULL), -EAGAIN);
    EXPECT(socket_connect(s, LOOPBACK, 1), -EINVAL);    /* it listens */
    handle_close(s);

    uint8_t random[SOCKET_RANDOM_MAX];
    EXPECT(socket_random(random, sizeof random), 0);
    EXPECT(socket_random(random, SOCKET_RANDOM_MAX + 1), -EINVAL);
    EXPECT(socket_random((void *)KERNEL_ADDRESS, 8), -EFAULT);
    EXPECT(socket_list((void *)KERNEL_ADDRESS, 4), -EFAULT);
}

/* ------------------------------------------------------------- TCP -- */

static uint32_t checksum_bytes(uint32_t sum, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        sum = (sum << 5) + sum + p[i];          /* djb2: catches misordering */
    return sum;
}

static uint8_t pattern(size_t i)
{
    return (uint8_t)(i * 31 + (i >> 9));
}

static void test_tcp_stream(void)
{
    int l = tcp_listen(0, 4);
    CHECK(l >= 0);
    struct socket_address where;
    EXPECT(socket_name(l, false, &where), 0);
    /* A non-blocking connect: in progress, then WRITABLE. */
    int c = socket_create(SOCKET_STREAM, SOCKET_NONBLOCK);
    EXPECT(socket_connect(c, LOOPBACK, where.port), -EINPROGRESS);
    CHECK(socket_wait(c, HANDLE_WRITABLE, 2000) & HANDLE_WRITABLE);
    EXPECT(socket_getopt(c, SOCKET_OPT_ERROR), 0);
    EXPECT(socket_getopt(c, SOCKET_OPT_STATE), SOCKET_STATE_ESTABLISHED);
    CHECK(socket_wait(l, HANDLE_READABLE, 2000) & HANDLE_READABLE);
    struct socket_address peer;
    int a = socket_accept(l, &peer);
    CHECK(a >= 0);
    struct socket_address c_name;
    socket_name(c, false, &c_name);
    EXPECT(peer.port, c_name.port);
    EXPECT(peer.address, LOOPBACK);
    socket_setopt(c, SOCKET_OPT_NONBLOCK, 0);

    /* Nothing to read yet: non-blocking says so; a timeout waits. */
    socket_setopt(a, SOCKET_OPT_NONBLOCK, 1);
    char b[64];
    EXPECT(socket_recv(a, b, sizeof b), -EAGAIN);
    socket_setopt(a, SOCKET_OPT_NONBLOCK, 0);
    socket_setopt(a, SOCKET_OPT_RECV_TIMEOUT, 100);
    uint64_t t0 = uptime_ms();
    EXPECT(socket_recv(a, b, sizeof b), -EAGAIN);
    uint64_t waited = uptime_ms() - t0;
    CHECK(waited >= 90 && waited < 1000);
    EXPECT(socket_recv(a, (void *)KERNEL_ADDRESS, 10), -EFAULT);

    /* Data both ways. */
    EXPECT(socket_send(c, "ping", 4), 4);
    CHECK(socket_wait(a, HANDLE_READABLE, 2000) & HANDLE_READABLE);
    EXPECT(socket_recv(a, b, sizeof b), 4);
    CHECK(memcmp(b, "ping", 4) == 0);
    EXPECT(socket_send(a, "pong!", 5), 5);
    EXPECT(socket_recv(c, b, sizeof b), 5);
    EXPECT(syscall4(SYS_SOCKET, SOCKET_SEND, c, KERNEL_ADDRESS, 10), -EFAULT);
    EXPECT(socket_send(c, "x", 1), 1);
    EXPECT(syscall4(SYS_SOCKET, SOCKET_RECV, a, CODE, 10), -EFAULT);    /* "x" stays */

    /* A megabyte one way while the other side reads: same bytes, same order. */
    const size_t total = 1024 * 1024;
    uint8_t *chunk = malloc(16384);
    size_t sent = 0, received = 0;
    uint32_t sum_sent = 5381, sum_received = 5381;
    socket_setopt(a, SOCKET_OPT_RECV_TIMEOUT, 2000);
    EXPECT(socket_recv(a, b, sizeof b), 1);     /* the "x" */
    socket_setopt(c, SOCKET_OPT_NONBLOCK, 1);
    socket_setopt(a, SOCKET_OPT_NONBLOCK, 1);
    uint64_t start = uptime_ms();
    while (received < total && uptime_ms() - start < 20000) {
        if (sent < total) {
            size_t n = total - sent < 16384 ? total - sent : 16384;
            for (size_t i = 0; i < n; i++)
                chunk[i] = pattern(sent + i);
            long r = socket_send(c, chunk, n);
            if (r > 0) {
                sum_sent = checksum_bytes(sum_sent, chunk, (size_t)r);
                sent += (size_t)r;
            }
        }
        long r = socket_recv(a, chunk, 16384);
        if (r > 0) {
            sum_received = checksum_bytes(sum_received, chunk, (size_t)r);
            received += (size_t)r;
        } else {
            struct handle_wait w[2] = { { .handle = a, .wanted = HANDLE_READABLE },
                                        { .handle = c, .wanted = HANDLE_WRITABLE } };
            handle_wait(w, 2, 100);
        }
    }
    uint64_t ms = uptime_ms() - start;
    EXPECT(received, total);
    EXPECT(sum_received, sum_sent);
    printf("sockettest: 1 MiB over loopback in %lu ms\n", (unsigned long)ms);
    free(chunk);

    /* Closing: the reader sees the end (0) once, then 0 again; the writer
     * after shutdown gets -EPIPE. */
    socket_setopt(a, SOCKET_OPT_NONBLOCK, 0);
    EXPECT(socket_shutdown(c, SOCKET_SHUT_WRITE), 0);
    EXPECT(socket_send(c, "late", 4), -EPIPE);
    EXPECT(socket_recv(a, b, sizeof b), 0);
    EXPECT(socket_recv(a, b, sizeof b), 0);
    CHECK(socket_poll(a) & HANDLE_READABLE);
    EXPECT(socket_send(a, "bye", 3), 3);        /* half-closed: the other way works */
    socket_setopt(c, SOCKET_OPT_NONBLOCK, 0);
    EXPECT(socket_recv(c, b, sizeof b), 3);
    handle_close(a);
    EXPECT(socket_recv(c, b, sizeof b), 0);
    handle_close(c);
    handle_close(l);
}

static void test_tcp_errors(void)
{
    /* Nobody listens on that port: refused at once (a reset). */
    int c = socket_create(SOCKET_STREAM, 0);
    EXPECT(socket_connect(c, LOOPBACK, 9), -ECONNREFUSED);
    handle_close(c);
    EXPECT(tcp_connect("127.0.0.1", 9, 1000), -ECONNREFUSED);
    EXPECT(tcp_connect("no such name!", 9, 1000), -EINVAL);

    /* A port in use; with REUSEADDR on both, still not two listeners. */
    int l = tcp_listen(0, 4);
    struct socket_address where;
    socket_name(l, false, &where);
    int other = socket_create(SOCKET_STREAM, 0);
    EXPECT(socket_bind(other, 0, where.port), -EADDRINUSE);
    socket_setopt(other, SOCKET_OPT_REUSEADDR, 1);
    EXPECT(socket_bind(other, 0, where.port), -EADDRINUSE);
    handle_close(other);

    /* Accept with a timeout: -EAGAIN when nobody comes. */
    socket_setopt(l, SOCKET_OPT_RECV_TIMEOUT, 50);
    EXPECT(socket_accept(l, NULL), -EAGAIN);

    /* The peer closes with data we never read: we get a reset. */
    int a, k = tcp_connect_address(LOOPBACK, where.port, 2000);
    CHECK(k >= 0);
    socket_setopt(l, SOCKET_OPT_RECV_TIMEOUT, 2000);
    a = socket_accept(l, NULL);
    CHECK(a >= 0);
    EXPECT(socket_send(k, "unread", 6), 6);
    sleep_ms(20);
    handle_close(a);                            /* closes with "unread" unread: RST */
    char b[16];
    socket_setopt(k, SOCKET_OPT_RECV_TIMEOUT, 2000);
    EXPECT(socket_recv(k, b, sizeof b), -ECONNRESET);
    CHECK(socket_poll(k) & HANDLE_HUNG_UP);
    EXPECT(socket_send(k, "x", 1), -EPIPE);
    handle_close(k);
    handle_close(l);
}

/* K1071: an accept that can't give the program a handle (its table is
 * full) refuses the connection with a reset - the peer must not take a
 * FIN for "the server read nothing and said goodbye". */
static void test_accept_without_room(void)
{
    int l = tcp_listen(0, 4);
    CHECK(l >= 0);
    struct socket_address where;
    socket_name(l, false, &where);
    int k = tcp_connect_address(LOOPBACK, where.port, 2000);
    CHECK(k >= 0);
    /* Fill the handle table (unconnected sockets are cheap). */
    enum { FILL_MAX = 256 };
    static int filler[FILL_MAX];
    int filled = 0;
    int64_t last = 0;
    while (filled < FILL_MAX && (last = socket_create(SOCKET_DATAGRAM, 0)) >= 0)
        filler[filled++] = (int)last;
    EXPECT(last, -EMFILE);
    socket_setopt(l, SOCKET_OPT_RECV_TIMEOUT, 2000);
    EXPECT(socket_accept(l, NULL), -EMFILE);
    if (filled > 0)
        handle_close(filler[--filled]);
    char b[8];
    socket_setopt(k, SOCKET_OPT_RECV_TIMEOUT, 2000);
    EXPECT(socket_recv(k, b, sizeof b), -ECONNRESET);   /* not 0: a FIN */
    while (filled > 0)
        handle_close(filler[--filled]);
    handle_close(k);
    handle_close(l);
}

/* Many connections at once, served from one handle_wait loop. */
static void test_many_connections(void)
{
    enum { N = 24 };
    int l = tcp_listen(0, N);
    struct socket_address where;
    socket_name(l, false, &where);
    int clients[N], servers[N];
    for (int i = 0; i < N; i++)
        clients[i] = tcp_connect_address(LOOPBACK, where.port, 2000);
    for (int i = 0; i < N; i++) {
        servers[i] = socket_accept(l, NULL);
        CHECK(servers[i] >= 0);
    }
    for (int i = 0; i < N; i++) {
        char text[8];
        snprintf(text, sizeof text, "c%02d", i);
        socket_send(clients[i], text, 3);
    }
    struct handle_wait w[N];
    int got = 0;
    uint64_t start = uptime_ms();
    bool seen[N] = { false };
    while (got < N && uptime_ms() - start < 3000) {
        for (int i = 0; i < N; i++)
            w[i] = (struct handle_wait){ .handle = servers[i], .wanted = HANDLE_READABLE };
        if (handle_wait(w, N, 500) <= 0)
            continue;
        for (int i = 0; i < N; i++) {
            char b[8];
            if (!(w[i].ready & HANDLE_READABLE) || seen[i])
                continue;
            long n = socket_recv(servers[i], b, sizeof b);
            if (n == 3) {
                char expect[8];
                snprintf(expect, sizeof expect, "c%02d", i);
                CHECK(memcmp(b, expect, 3) == 0);
                seen[i] = true;
                got++;
            }
        }
    }
    EXPECT(got, N);
    for (int i = 0; i < N; i++) {
        handle_close(clients[i]);
        handle_close(servers[i]);
    }
    handle_close(l);
}

/* ------------------------------------------------------------- UDP -- */

static void test_udp(void)
{
    int u = udp_open(0);
    int v = udp_open(0);
    CHECK(u >= 0 && v >= 0);
    struct socket_address ua, va;
    socket_name(u, false, &ua);
    socket_name(v, false, &va);
    int taken = socket_create(SOCKET_DATAGRAM, 0);
    EXPECT(socket_bind(taken, 0, ua.port), -EADDRINUSE);
    handle_close(taken);
    EXPECT(socket_sendto(u, "hello", 5, LOOPBACK, va.port), 5);
    char b[64];
    struct socket_address from;
    socket_setopt(v, SOCKET_OPT_RECV_TIMEOUT, 2000);
    EXPECT(socket_recvfrom(v, b, sizeof b, &from), 5);
    CHECK(memcmp(b, "hello", 5) == 0);
    EXPECT(from.port, ua.port);
    EXPECT(from.address, LOOPBACK);
    /* A datagram longer than the buffer: cut off, the rest is gone. */
    EXPECT(socket_sendto(u, "0123456789", 10, LOOPBACK, va.port), 10);
    EXPECT(socket_recv(v, b, 4), 4);
    /* ...and SOCKET_RECV_DATAGRAM says so: the whole length, TRUNCATED. */
    struct socket_datagram info;
    memset(&info, 0xFF, sizeof info);
    EXPECT(socket_sendto(u, "0123456789", 10, LOOPBACK, va.port), 10);
    EXPECT(socket_recv_datagram(v, b, 4, &info), 4);
    EXPECT(info.length, 10);
    EXPECT(info.flags, SOCKET_DATAGRAM_TRUNCATED);
    EXPECT(info.from.port, ua.port);
    EXPECT(info.from.address, LOOPBACK);
    EXPECT(info.from.reserved, 0);
    EXPECT(info.reserved, 0);
    EXPECT(socket_sendto(u, "whole", 5, LOOPBACK, va.port), 5);
    EXPECT(socket_recv_datagram(v, b, sizeof b, &info), 5);
    EXPECT(info.length, 5);
    EXPECT(info.flags, 0);
    int t = socket_create(SOCKET_STREAM, 0);
    EXPECT(socket_recv_datagram(t, b, sizeof b, &info), -EINVAL);  /* UDP only */
    handle_close(t);
    socket_setopt(v, SOCKET_OPT_NONBLOCK, 1);
    EXPECT(socket_recv(v, b, sizeof b), -EAGAIN);
    /* Too big for any network: -EMSGSIZE, not fragments. */
    uint8_t *big = calloc(1, 70000);
    EXPECT(socket_sendto(u, big, 65000, LOOPBACK, 9), -EMSGSIZE);    /* MTU 16384 */
    free(big);
    /* An empty datagram is a datagram. */
    EXPECT(socket_sendto(u, b, 0, LOOPBACK, va.port), 0);
    sleep_ms(10);
    EXPECT(socket_recv(v, b, sizeof b), 0);
    /* Connected to a port where nobody is: the ICMP "port unreachable"
     * comes back as -ECONNREFUSED. */
    int w = socket_create(SOCKET_DATAGRAM, 0);
    EXPECT(socket_connect(w, LOOPBACK, 9), 0);
    EXPECT(socket_send(w, "anyone?", 7), 7);
    socket_setopt(w, SOCKET_OPT_RECV_TIMEOUT, 2000);
    EXPECT(socket_recv(w, b, sizeof b), -ECONNREFUSED);
    /* A connected socket hears only its peer. */
    EXPECT(socket_connect(v, LOOPBACK, 9), 0);
    EXPECT(socket_sendto(u, "stranger", 8, LOOPBACK, va.port), 8);
    sleep_ms(10);
    EXPECT(socket_recv(v, b, sizeof b), -EAGAIN);
    handle_close(u);
    handle_close(v);
    handle_close(w);
}

/* ------------------------------ one call without waiting (audit 14) -- */

/* SOCKET_CALL_DONTWAIT: this call alone doesn't wait; the socket's own
 * mode stays as it was. Only on the five data calls; any other bit
 * above the operation, or the bit on another operation, is -EINVAL. */
static void test_dontwait(void)
{
    int u = udp_open(0);
    int v = udp_open(0);
    CHECK(u >= 0 && v >= 0);
    struct socket_address va;
    socket_name(v, false, &va);
    char b[16];
    uint64_t op_recv = SOCKET_RECV | SOCKET_CALL_DONTWAIT;
    EXPECT(syscall4(SYS_SOCKET, op_recv, v, b, sizeof b), -EAGAIN);
    struct socket_address from;
    EXPECT(syscall5(SYS_SOCKET, SOCKET_RECVFROM | SOCKET_CALL_DONTWAIT, (uint64_t)v,
                    (uint64_t)b, sizeof b, (uint64_t)&from), -EAGAIN);
    struct socket_datagram info;
    EXPECT(syscall5(SYS_SOCKET, SOCKET_RECV_DATAGRAM | SOCKET_CALL_DONTWAIT, (uint64_t)v,
                    (uint64_t)b, sizeof b, (uint64_t)&info), -EAGAIN);
    /* The socket still blocks: a plain receive waits for its timeout. */
    socket_setopt(v, SOCKET_OPT_RECV_TIMEOUT, 200);
    uint64_t t0 = uptime_ms();
    EXPECT(socket_recv(v, b, sizeof b), -EAGAIN);
    CHECK(uptime_ms() - t0 >= 150);
    /* Something there: a DONTWAIT receive takes it. */
    EXPECT(socket_sendto(u, "hi", 2, LOOPBACK, va.port), 2);
    sleep_ms(10);
    EXPECT(syscall4(SYS_SOCKET, op_recv, v, b, sizeof b), 2);
    struct socket_address to = { LOOPBACK, va.port, 0 };
    EXPECT(syscall5(SYS_SOCKET, SOCKET_SENDTO | SOCKET_CALL_DONTWAIT, (uint64_t)u,
                    (uint64_t)"x", 1, (uint64_t)&to), 1);
    sleep_ms(10);
    /* A non-blocking socket stays non-blocking after one. */
    socket_setopt(v, SOCKET_OPT_NONBLOCK, 1);
    EXPECT(syscall4(SYS_SOCKET, op_recv, v, b, sizeof b), 1);
    EXPECT(socket_recv(v, b, sizeof b), -EAGAIN);
    /* Refused: on other operations, and unknown bits. */
    struct socket_address any = { 0 };
    EXPECT(syscall3(SYS_SOCKET, SOCKET_BIND | SOCKET_CALL_DONTWAIT, u, &any), -EINVAL);
    EXPECT(syscall3(SYS_SOCKET, SOCKET_LISTEN | SOCKET_CALL_DONTWAIT, u, 1), -EINVAL);
    EXPECT(syscall4(SYS_SOCKET, SOCKET_RECV | (1u << 17), v, b, sizeof b), -EINVAL);
    EXPECT(syscall4(SYS_SOCKET, (uint64_t)SOCKET_RECV | (1ull << 32), v, b, sizeof b), -EINVAL);
    handle_close(u);
    handle_close(v);
}

/* ----------------------------------------------------- the whole list -- */

static void test_list_and_dns(void)
{
    int l = tcp_listen(0, 1);
    struct socket_address where;
    socket_name(l, false, &where);
    long count = socket_list(NULL, 0);
    CHECK(count >= 1);
    struct socket_info *list = calloc((size_t)count + 8, sizeof *list);
    long n = socket_list(list, (size_t)count + 8);
    bool found = false;
    struct account_entry me;
    EXPECT(identity(&me), 0);
    for (long i = 0; i < n && i < count + 8; i++) {
        if (list[i].local.port == where.port && list[i].state == SOCKET_STATE_LISTEN &&
            list[i].pid == getpid())
            found = true;
        /* K410: an ordinary account sees only its own account's sockets
         * (the kernel's own, root's DHCP or DNS ones, are not listed). */
        if (me.uid != 0)
            EXPECT(list[i].uid, me.uid);
    }
    CHECK(found);
    free(list);
    handle_close(l);

    /* Names that need no server. */
    uint32_t address = 0;
    EXPECT(dns_resolve("localhost", &address, 1000), 0);
    EXPECT(address, LOOPBACK);
    EXPECT(dns_resolve("10.0.2.2", &address, 1000), 0);
    EXPECT(address, NET_IPV4(10, 0, 2, 2));
    EXPECT(dns_resolve("bad..name", &address, 1000), -EINVAL);
    /* RFC 6761: every localhost name is 127.0.0.1 and asks no server -
     * not even one named here, which would refuse at once (port 9). An
     * AAAA question about one has no address (no IPv6), also unasked. */
    struct dns_options refusing = { .server = LOOPBACK, .port = 9, .timeout_ms = 300 };
    struct dns_lookup_result local;
    static const char *const local_names[] = { "localhost.", "LocalHost", "app.localhost",
                                               "a.b.localhost." };
    for (size_t i = 0; i < sizeof local_names / sizeof local_names[0]; i++) {
        address = 0;
        EXPECT(dns_resolve(local_names[i], &address, 1000), 0);
        EXPECT(address, LOOPBACK);
        EXPECT(dns_lookup(local_names[i], &refusing, &local), 0);
        CHECK(local.answer.count == 1 && local.answer.addresses[0] == LOOPBACK &&
              local.attempts == 0 && local.from_hosts);
    }
    struct dns_options six = refusing;
    six.type = DNS_TYPE_AAAA;
    EXPECT(dns_lookup("localhost", &six, &local), -ENODATA);
    CHECK(local.attempts == 0);
    struct dns_options no_hosts = refusing;
    no_hosts.no_hosts = true;
    EXPECT(dns_lookup("localhost", &no_hosts, &local), 0);
    /* Not localhost names: asked of the (refusing) server. */
    EXPECT(dns_lookup("localhost.example", &refusing, &local), -ECONNREFUSED);
    EXPECT(dns_lookup("notlocalhost", &refusing, &local), -ECONNREFUSED);
    /* A "DNS server" on loopback that never answers: a timeout, on time. */
    int quiet = udp_open(0);
    struct socket_address q;
    socket_name(quiet, false, &q);
    struct dns_options o = { .server = LOOPBACK, .port = q.port, .timeout_ms = 300 };
    struct dns_lookup_result r;
    uint64_t t0 = uptime_ms();
    EXPECT(dns_lookup("example.org", &o, &r), -ETIMEDOUT);
    CHECK(uptime_ms() - t0 < 1500);
    CHECK(r.attempts >= 1);
    handle_close(quiet);
    /* No server there at all: refused. */
    o.port = 9;
    EXPECT(dns_lookup("example.org", &o, &r), -ECONNREFUSED);
    /* An unbounded timeout (tcp_connect takes TIMEOUT_FOREVER) asks the
     * server too: the deadline once wrapped round to the past, and every
     * such lookup failed at once with -ETIMEDOUT, asking nobody (audit
     * 14, L5). */
    o.timeout_ms = TIMEOUT_FOREVER;
    EXPECT(dns_lookup("example.org", &o, &r), -ECONNREFUSED);
    CHECK(r.attempts >= 1);
}

/* ------------------------------------------------- the DNS cache, threads -- */

/* A DNS "server" on loopback answering every A question about "nNN.test"
 * with 10.99.0.NN, with a TTL of a minute - so answers go into the cache. */
static volatile bool dns_server_stop;

static int fake_dns_server(void *argument)
{
    int s = *(int *)argument;
    socket_setopt(s, SOCKET_OPT_RECV_TIMEOUT, 100);
    while (!dns_server_stop) {
        uint8_t m[512 + 16];
        struct socket_address from;
        long n = socket_recvfrom(s, m, 512, &from);
        if (n < 12 + 5 + 4 || m[12] < 2 || m[13] != 'n' || 12 + 1 + m[12] > n)
            continue;                           /* a time-out, or not ours */
        unsigned number = 0;
        for (unsigned i = 14; i < 13u + m[12]; i++)
            number = number * 10 + (unsigned)(m[i] - '0');
        m[2] = 0x81;                            /* an answer, recursion asked */
        m[3] = 0x80;                            /* ... and available, no error */
        m[6] = 0;
        m[7] = 1;                               /* one answer */
        static const uint8_t record[] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 10, 99, 0 };
        memcpy(m + n, record, sizeof record);
        m[n + sizeof record] = (uint8_t)number;
        socket_sendto(s, m, (size_t)n + sizeof record + 1, from.address, from.port);
    }
    return 0;
}

#define DNS_THREADS  4
#define DNS_ROUNDS   400
#define DNS_NAMES    48                         /* more than the cache's 32 */

static uint16_t dns_server_port;
static volatile int dns_wrong;

static int dns_client_thread(void *argument)
{
    int number = (int)(intptr_t)argument;
    struct dns_options o = { .server = LOOPBACK, .port = dns_server_port, .timeout_ms = 2000 };
    for (int i = 0; i < DNS_ROUNDS; i++) {
        int k = (number * 13 + i * 7) % DNS_NAMES;
        char name[16];
        snprintf(name, sizeof name, "n%d.test", k);
        struct dns_lookup_result r;
        int err = dns_lookup(name, &o, &r);
        if (err != 0 || r.answer.count != 1 ||
            r.answer.addresses[0] != NET_IPV4(10, 99, 0, (uint32_t)k)) {
            printf("sockettest: FAILED: thread %d, %s: %d, %u address(es), first %x%s\n",
                   number, name, err, (unsigned)r.answer.count,
                   (unsigned)r.answer.addresses[0], r.from_cache ? " (cache)" : "");
            __atomic_add_fetch(&dns_wrong, 1, __ATOMIC_RELAXED);
            return 1;
        }
    }
    return 0;
}

/* The resolver's cache is the process's: threads resolving at once must
 * each get their own name's address, never another's half-written entry
 * (audit 14, R4-M3: no lock). Many names, so entries are replaced all the
 * time while others read. */
static void test_dns_cache_threads(void)
{
    int s = udp_open(0);
    CHECK(s >= 0);
    if (s < 0)
        return;
    struct socket_address where;
    EXPECT(socket_name(s, false, &where), 0);
    dns_server_port = where.port;
    dns_server_stop = false;
    thread_t server;
    EXPECT(thread_create(&server, fake_dns_server, &s), 0);
    thread_t clients[DNS_THREADS];
    for (int i = 0; i < DNS_THREADS; i++)
        EXPECT(thread_create(&clients[i], dns_client_thread, (void *)(intptr_t)i), 0);
    for (int i = 0; i < DNS_THREADS; i++) {
        int code = -1;
        EXPECT(thread_join(clients[i], &code), 0);
        EXPECT(code, 0);
    }
    dns_server_stop = true;
    EXPECT(thread_join(server, NULL), 0);
    EXPECT(dns_wrong, 0);
    handle_close(s);
}

/* ------------------------------------------------------------ hold -- */

/* For the kernel's cleanup test: hold a connection and wait to be killed. */
static int hold(const char *port_text)
{
    int64_t port;
    if (!parse_int(port_text, &port))
        return 2;
    int c = tcp_connect_address(LOOPBACK, (uint16_t)port, 2000);
    if (c < 0)
        return 3;
    socket_send(c, "hi", 2);
    int u = udp_open(0);
    char b[8];
    socket_recv(u, b, sizeof b);                /* blocks until killed */
    return 4;
}

static int net_permission(void)
{
    int tcp = socket_create(SOCKET_STREAM, 0);
    int udp = socket_create(SOCKET_DATAGRAM, 0);
    struct net_ping_result r;
    int ping = net_ping(LOOPBACK, 100, &r);
    int off = net_set_off(true);
    if (tcp >= 0)
        handle_close(tcp);
    if (udp >= 0)
        handle_close(udp);
    printf("sockettest net: tcp %d, udp %d, ping %d, network off %d\n", tcp, udp, ping, off);
    if (off != -EPERM)
        return 21;                              /* only root may */
    if (tcp >= 0 && udp >= 0 && ping != -EACCES)
        return 0;
    if (tcp == -EACCES && udp == -EACCES && ping == -EACCES)
        return 10;
    return 20;
}

/* `sockettest hosts` (audit 14, L7): an over-long address token is not
 * cut into another address, and the hosts file's lines past its 16 KiB
 * limit - the one the limit cuts too - are not read. */
#define HOSTS_PATH  "/config/hosts"
#define HOSTS_LIMIT 16384               /* dns_client.c HOSTS_MAX_BYTES */
static int hosts_limits(void)
{
    /* What is there now, to put back. */
    char *old = NULL;
    size_t old_size = 0;
    bool had = false;
    int f = file_open(HOSTS_PATH, FILE_READ);
    if (f >= 0) {
        had = true;
        old = malloc(64 * 1024);
        CHECK(old != NULL);
        long n;
        while (old != NULL && old_size < 64 * 1024 &&
               (n = file_read(f, old + old_size, 64 * 1024 - old_size)) > 0)
            old_size += (size_t)n;
        handle_close(f);
    }
    char *text = malloc(HOSTS_LIMIT + 256);
    CHECK(text != NULL);
    if (text == NULL)
        return failures;
    size_t len = (size_t)snprintf(text, 256, "192.168.100.1000 cutaddr\n10.1.2.3 goodname # c\n");
    /* Comment lines up to 14 bytes before the limit, then a line the
     * limit cuts after "10.7.7.7 bound", then one wholly past it. */
    size_t target = HOSTS_LIMIT - 14;
    while (len < target) {
        size_t line = target - len > 64 ? 64 : target - len;
        memset(text + len, '#', line);
        text[len + line - 1] = '\n';
        len += line;
    }
    len += (size_t)snprintf(text + len, 256, "10.7.7.7 boundaryname\n10.9.9.9 farname\n");
    EXPECT(file_save_atomic(HOSTS_PATH, text, len), 0);
    free(text);

    struct dns_options refusing = { .server = LOOPBACK, .port = 9, .timeout_ms = 300,
                                    .no_cache = true };
    struct dns_lookup_result r;
    EXPECT(dns_lookup("goodname", &refusing, &r), 0);
    CHECK(r.from_hosts && r.answer.count == 1 && r.answer.addresses[0] == NET_IPV4(10, 1, 2, 3));
    /* Not from the hosts file: asked of the (refusing) server. */
    EXPECT(dns_lookup("cutaddr", &refusing, &r), -ECONNREFUSED);
    EXPECT(dns_lookup("bound", &refusing, &r), -ECONNREFUSED);
    EXPECT(dns_lookup("boundaryname", &refusing, &r), -ECONNREFUSED);
    EXPECT(dns_lookup("farname", &refusing, &r), -ECONNREFUSED);

    if (had)
        EXPECT(file_save_atomic(HOSTS_PATH, old != NULL ? old : "", old != NULL ? old_size : 0), 0);
    else
        EXPECT(file_delete(HOSTS_PATH), 0);
    free(old);
    printf("sockettest hosts: %d failure(s)\n", failures);
    return failures;
}

static int outgoing(void)
{
    int results[2];
    static const uint32_t to[2] = { LOOPBACK, NET_IPV4(127, 0, 0, 2) };
    for (int i = 0; i < 2; i++) {
        int s = socket_create(SOCKET_DATAGRAM, 0);
        results[i] = s < 0 ? s : socket_connect(s, to[i], 9);
        if (s >= 0)
            handle_close(s);
    }
    printf("sockettest out: 127.0.0.1 %d, 127.0.0.2 %d\n", results[0], results[1]);
    if (results[0] == 0 && results[1] == -EACCES)
        return 0;
    if (results[0] == 0 && results[1] == 0)
        return 1;
    if (results[0] == -EACCES && results[1] == -EACCES)
        return 2;
    return 3;
}

static int net_permission_child(void)
{
    const char *argv[] = { "sockettest", "net" };
    int64_t pid = spawn("sockettest", argv, 2);
    if (pid < 0)
        return 30;
    int code = 30;
    if (wait_child(pid, &code) < 0)
        return 30;
    return code;
}

/* `net` typed into a terminal window's shell (kosh): a program it starts
 * is still ours, under our app's network line (audit 13, finding 2: the
 * kernel's shell started it with no parent, outside the refusal). */
static char terminal_seen[8192];
static size_t terminal_used;

/* Read the terminal until `text` has come (after what was already
 * searched), for up to `ms`: true when it did. */
static bool terminal_wait_for(int h, const char *text, uint64_t ms, size_t *searched)
{
    uint64_t start = uptime_ms();
    for (;;) {
        char *found = strstr(terminal_seen + *searched, text);
        if (found != NULL) {
            *searched = (size_t)(found - terminal_seen) + strlen(text);
            return true;
        }
        if (uptime_ms() - start >= ms)
            return false;
        struct handle_wait item = { .handle = h, .wanted = HANDLE_READABLE };
        handle_wait(&item, 1, 100);
        if (terminal_used == sizeof terminal_seen - 1) {
            size_t drop = terminal_used / 2;
            memmove(terminal_seen, terminal_seen + drop, terminal_used - drop + 1);
            terminal_used -= drop;
            *searched = *searched > drop ? *searched - drop : 0;
        }
        long n = terminal_read(h, terminal_seen + terminal_used,
                               sizeof terminal_seen - 1 - terminal_used);
        if (n < 0)
            return false;
        terminal_used += (size_t)n;
        terminal_seen[terminal_used] = '\0';
    }
}

static int net_permission_terminal(void)
{
    int h = terminal_open("/");
    if (h < 0) {
        printf("sockettest net-terminal: terminal_open: %s\n", error_name(h));
        return 31;
    }
    size_t searched = 0;
    int code = 32;
    /* kosh's prompt first, then the line. The answers are quoted as
     * typed, so the echoed line never reads as one. */
    static const char line[] =
        "sockettest net && echo NET-\"ALLOWED\" || echo NET-\"REFUSED\"\n";
    if (!terminal_wait_for(h, "@kovalen:", 8000, &searched)) {
        code = 31;
    } else if (terminal_write(h, line, sizeof line - 1, TERMINAL_INPUT_TEXT) !=
               (long)sizeof line - 1) {
        code = 31;
    } else {
        /* From the start each time: the typed line can't match, and a
         * shift of the buffer can't leave a stale place behind. */
        uint64_t start = uptime_ms();
        while (code == 32 && uptime_ms() - start < 8000) {
            size_t allowed = 0, refused = 0;
            if (terminal_wait_for(h, "NET-ALLOWED", 0, &allowed))
                code = 0;
            else if (terminal_wait_for(h, "NET-REFUSED", 200, &refused))
                code = 10;
        }
    }
    if (code != 0 && code != 10)
        printf("sockettest net-terminal: no answer; the terminal said \"%s\"\n", terminal_seen);
    handle_close(h);
    return code;
}

/* For the cap test: COUNT datagrams to ADDRESS:PORT, then one over
 * loopback, which a cap never stops. */
static int udp_send_many(char **argv)
{
    int64_t address, port, count, size;
    if (!parse_int(argv[2], &address) || !parse_int(argv[3], &port) ||
        !parse_int(argv[4], &count) || !parse_int(argv[5], &size) || address <= 0 ||
        address > 0xFFFFFFFFll || port <= 0 || port > 65535 || count < 0 || size < 1 ||
        size > 1400)
        return 2;
    int u = udp_open(0);
    if (u < 0)
        return 41;
    static char data[1400];
    int64_t sent = 0;
    long err = 0;
    for (; sent < count; sent++) {
        err = socket_sendto(u, data, (size_t)size, (uint32_t)address, (uint16_t)port);
        if (err != size)
            break;
    }
    long local = socket_sendto(u, data, 1, LOOPBACK, 9);
    handle_close(u);
    printf("sockettest udp-send: %ld of %ld sent (%ld), loopback %ld\n", (long)sent,
           (long)count, sent < count ? err : 0, local);
    if (sent == count)
        return local == 1 ? 0 : 41;
    return err == -EDQUOT && local == 1 ? 40 : 41;
}

int main(int argc, char **argv)
{
    if (argc == 6 && strcmp(argv[1], "udp-send") == 0)
        return udp_send_many(argv);
    if (argc == 3 && strcmp(argv[1], "hold") == 0)
        return hold(argv[2]);
    if (argc == 2 && strcmp(argv[1], "net") == 0)
        return net_permission();
    if (argc == 2 && strcmp(argv[1], "net-terminal") == 0)
        return net_permission_terminal();
    if (argc == 2 && strcmp(argv[1], "net-child") == 0)
        return net_permission_child();
    if (argc == 2 && strcmp(argv[1], "out") == 0)
        return outgoing();
    if (argc == 2 && strcmp(argv[1], "hosts") == 0)
        return hosts_limits();
    if (argc == 2 && strcmp(argv[1], "loopback") == 0) {
        test_tcp_stream();
        test_udp();
        printf("sockettest loopback: %d failure(s)\n", failures);
        return failures;
    }
    test_arguments();
    test_tcp_stream();
    test_tcp_errors();
    test_accept_without_room();
    test_many_connections();
    test_udp();
    test_dontwait();
    test_list_and_dns();
    test_dns_cache_threads();
    if (failures == 0)
        printf("sockettest: all checks passed\n");
    return failures;
}
