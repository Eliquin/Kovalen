/*
 * tcp_bench.c - benchmarks of TCP, UDP and the sockets (src/net/tcp.c,
 * tcp_out.c, udp.c, socket.c). Step one of this part of G7 in the
 * gardening pass (PLAN.md, docs/BENCHMARKS.md): the "before" of every
 * change to them.
 *
 *   net.tcp   over loopback (127.0.0.1), between two kernel sockets:
 *               a stream's throughput (8 MiB a sample, sent in 64 KiB
 *               calls, received as it comes: the inet thread carries
 *               every segment, as it does for programs) - time per MiB
 *               (judged), MiB/s and segments per MiB (values);
 *               a 1-byte request and its 1-byte answer (NODELAY): the
 *               round trip, p50/p99;
 *               a connection opened, accepted and closed (both ends: the
 *               handshake, the FINs; TIME_WAIT ended after each, outside
 *               the time): latency;
 *               a 64-byte UDP datagram sent and received, one at a time
 *               (time per datagram) and in bursts of 32 (datagrams per
 *               second, as time per datagram);
 *               a socket created and closed: UDP; TCP (never connected).
 *
 * NOT MEASURED: TCP over the e1000. The test machine's network is QEMU's
 * user-mode one, which has no TCP server to talk to without one started
 * on the host, and the bench boots start none. The card's own costs are
 * drivers.net's (netaudio_bench.c); everything TCP does above the card
 * is measured here, the same code whichever interface carries it.
 *
 * Each case cleans up what it made (sockets, TIME_WAIT) and calls
 * kbench_fail when it can't measure what it means to.
 */
#include "test/kbench.h"
#include "net/inet.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define STREAM_MIB      8
#define STREAM_SAMPLES  7
#define STREAM_CALL     (64u * 1024)
#define PING_ROUNDS     2000
#define CONNECT_ROUNDS  200
#define UDP_PAYLOAD     64
#define UDP_BURST       32
#define BENCH_TIMEOUT   5000    /* ms: any one wait; longer means something broke */

/* A connected pair over loopback: `client` (non-blocking) and `server`
 * (blocking, with a receive timeout so a lost segment fails the bench
 * instead of hanging it). */
struct pair {
    struct sock *listener, *client, *server;
};

static void pair_close(struct pair *p)
{
    if (p->client != NULL)
        sock_close(p->client);
    if (p->server != NULL)
        sock_close(p->server);
    if (p->listener != NULL)
        sock_close(p->listener);
    p->client = p->server = p->listener = NULL;
    tcp_end_time_wait_for_tests();
}

static int pair_open(struct pair *p, bool nodelay)
{
    memset(p, 0, sizeof *p);
    int err = sock_create(SOCKET_STREAM, &p->listener);
    if (err < 0)
        return err;
    if ((err = sock_bind(p->listener, INET_LOOPBACK, 0)) < 0 ||
        (err = sock_listen(p->listener, 4)) < 0 ||
        (err = sock_setopt(p->listener, SOCKET_OPT_RECV_TIMEOUT, BENCH_TIMEOUT)) < 0 ||
        (err = sock_create(SOCKET_STREAM, &p->client)) < 0)
        goto fail;
    sock_setopt(p->client, SOCKET_OPT_SEND_TIMEOUT, BENCH_TIMEOUT);
    sock_setopt(p->client, SOCKET_OPT_RECV_TIMEOUT, BENCH_TIMEOUT);
    sock_setopt(p->client, SOCKET_OPT_NODELAY, nodelay);
    if ((err = sock_connect(p->client, INET_LOOPBACK, p->listener->local_port)) < 0 ||
        (err = sock_accept(p->listener, &p->server)) < 0)
        goto fail;
    sock_setopt(p->server, SOCKET_OPT_SEND_TIMEOUT, BENCH_TIMEOUT);
    sock_setopt(p->server, SOCKET_OPT_RECV_TIMEOUT, BENCH_TIMEOUT);
    sock_setopt(p->server, SOCKET_OPT_NODELAY, nodelay);
    return 0;
fail:
    pair_close(p);
    return err;
}

/* ------------------------------------------------------------ stream -- */

/* Where a stalled connection stands: both ends' sequence numbers,
 * windows, buffers and timers, and the loopback's drops - so a failure
 * says why, not only that it waited too long. */
static void describe_stall(struct kbench_context *kb, const char *what, struct pair *p,
                           int err)
{
    struct ip_stats ip;
    ip_get_stats(&ip);
    uint64_t now = tcp_now();
    const struct tcp_conn *a = &p->client->tcp, *b = &p->server->tcp;
    kbench_fail(kb, "%s: %d; client: state %u una %u nxt %u max %u wnd %u cwnd %u sbuf %u "
                "rexmt %ld persist %ld backoff %u/%u; server: rcv_nxt %u adv %u rbuf %u/%u "
                "delack %ld; loopback dropped %lu",
                what, err, a->state, a->snd_una - a->iss, a->snd_nxt - a->iss,
                a->snd_max - a->iss, a->snd_wnd, a->cwnd, a->sbuf_len,
                a->t_rexmt ? (long)(a->t_rexmt - now) : -1L,
                a->t_persist ? (long)(a->t_persist - now) : -1L, a->backoff,
                a->persist_backoff, b->rcv_nxt - b->irs, b->rcv_adv - b->irs, b->rbuf_len,
                b->rbuf_size, b->t_delack ? (long)(b->t_delack - now) : -1L,
                ip.loopback_dropped);
}

/* `bytes` from client to server; the client sends without waiting, the
 * server waits for what comes (so both directions of the pipe run) -
 * unless the server has read everything sent, when the client waits for
 * room instead (else both would wait for each other). */
static int stream(struct pair *p, uint8_t *buffer, size_t bytes)
{
    size_t sent = 0, received = 0;
    sock_setopt(p->client, SOCKET_OPT_NONBLOCK, 1);
    while (received < bytes) {
        if (sent < bytes) {
            size_t n = bytes - sent < STREAM_CALL ? bytes - sent : STREAM_CALL;
            long r = sock_send(p->client, buffer, n);
            if (r == -EAGAIN && sent == received) {
                /* The buffer is full of bytes the server has already
                 * read, their ACKs not yet taken in: nothing will come
                 * for the server to wait for, so wait for room here. */
                sock_setopt(p->client, SOCKET_OPT_NONBLOCK, 0);
                r = sock_send(p->client, buffer, n);
                sock_setopt(p->client, SOCKET_OPT_NONBLOCK, 1);
            }
            if (r > 0)
                sent += (size_t)r;
            else if (r != -EAGAIN)
                return r < 0 ? (int)r : -EIO;
        }
        long r = sock_recv(p->server, buffer, STREAM_CALL);
        if (r <= 0)
            return r < 0 ? (int)r : -ECONNRESET;
        received += (size_t)r;
    }
    sock_setopt(p->client, SOCKET_OPT_NONBLOCK, 0);
    return 0;
}

static void bench_stream(struct kbench_context *kb)
{
    struct pair p;
    int err = pair_open(&p, false);
    if (err < 0) {
        kbench_fail(kb, "stream: a loopback connection: %d", err);
        return;
    }
    uint8_t *buffer = kmalloc(STREAM_CALL);
    if (buffer == NULL) {
        kbench_fail(kb, "stream: no memory");
        pair_close(&p);
        return;
    }
    memset(buffer, 0x5A, STREAM_CALL);
    if ((err = stream(&p, buffer, 1u << 20)) < 0) {        /* warm up: cwnd, caches */
        describe_stall(kb, "stream: warming up", &p, err);
        goto out;
    }
    struct tcp_stats before, after;
    tcp_get_stats(&before);
    uint64_t ps[STREAM_SAMPLES];
    for (unsigned s = 0; s < STREAM_SAMPLES; s++) {
        uint64_t start = kbench_now_ns();
        err = stream(&p, buffer, (size_t)STREAM_MIB << 20);
        uint64_t took = kbench_now_ns() - start;
        if (err < 0) {
            describe_stall(kb, "stream", &p, err);
            goto out;
        }
        ps[s] = took * 1000 / STREAM_MIB;
    }
    tcp_get_stats(&after);
    kbench_time_samples(kb, "loopback_stream_per_MiB", ps, STREAM_SAMPLES, STREAM_MIB);
    if (ps[STREAM_SAMPLES / 2] > 0)
        kbench_value(kb, "loopback_stream_MiB_per_s", "MiB_per_s",
                     1000000000000ull / ps[STREAM_SAMPLES / 2]);
    kbench_value(kb, "loopback_stream_segments", "per_MiB",
                 (after.segments_out - before.segments_out) / (STREAM_SAMPLES * STREAM_MIB));
out:
    kfree(buffer);
    pair_close(&p);
}

/* -------------------------------------------------------- round trip -- */

static void bench_ping(struct kbench_context *kb)
{
    struct pair p;
    int err = pair_open(&p, true);
    if (err < 0) {
        kbench_fail(kb, "ping: a loopback connection: %d", err);
        return;
    }
    kbench_latency_begin(kb);
    for (unsigned i = 0; i < PING_ROUNDS; i++) {
        char b = (char)i;
        uint64_t start = kbench_now_ns();
        long r = sock_send(p.client, &b, 1);
        if (r == 1)
            r = sock_recv(p.server, &b, 1);
        if (r == 1)
            r = sock_send(p.server, &b, 1);
        if (r == 1)
            r = sock_recv(p.client, &b, 1);
        if (r != 1) {
            kbench_fail(kb, "ping: round %u: %ld", i, r);
            pair_close(&p);
            return;
        }
        kbench_record(kb, kbench_now_ns() - start);
    }
    kbench_latency_end(kb, "loopback_1_byte_round_trip");
    pair_close(&p);
}

/* -------------------------------------------- connections and sockets -- */

static void bench_connect(struct kbench_context *kb)
{
    struct sock *l;
    int err = sock_create(SOCKET_STREAM, &l);
    if (err < 0) {
        kbench_fail(kb, "connect: a listener: %d", err);
        return;
    }
    if ((err = sock_bind(l, INET_LOOPBACK, 0)) < 0 || (err = sock_listen(l, 4)) < 0 ||
        (err = sock_setopt(l, SOCKET_OPT_RECV_TIMEOUT, BENCH_TIMEOUT)) < 0) {
        kbench_fail(kb, "connect: a listener: %d", err);
        sock_close(l);
        return;
    }
    kbench_latency_begin(kb);
    for (unsigned i = 0; i < CONNECT_ROUNDS; i++) {
        struct sock *c, *a = NULL;
        if ((err = sock_create(SOCKET_STREAM, &c)) < 0)
            break;
        sock_setopt(c, SOCKET_OPT_SEND_TIMEOUT, BENCH_TIMEOUT);
        sock_setopt(c, SOCKET_OPT_RECV_TIMEOUT, BENCH_TIMEOUT);
        uint64_t start = kbench_now_ns();
        err = sock_connect(c, INET_LOOPBACK, l->local_port);
        if (err == 0)
            err = sock_accept(l, &a);
        if (err == 0) {
            /* Both close; the client's end of the stream comes back as 0. */
            sock_shutdown(c, SOCKET_SHUT_WRITE);
            char b;
            sock_setopt(a, SOCKET_OPT_RECV_TIMEOUT, BENCH_TIMEOUT);
            long r = sock_recv(a, &b, 1);
            sock_close(a);
            if (r == 0)
                r = sock_recv(c, &b, 1);
            err = r == 0 ? 0 : r < 0 ? (int)r : -EIO;
        }
        uint64_t took = kbench_now_ns() - start;
        sock_close(c);
        tcp_end_time_wait_for_tests();
        if (err < 0)
            break;
        kbench_record(kb, took);
    }
    if (err < 0)
        kbench_fail(kb, "connect: %d", err);
    else
        kbench_latency_end(kb, "loopback_connect_accept_close");
    sock_close(l);
    tcp_end_time_wait_for_tests();
}

struct udp_pair {
    struct sock *a, *b;
    uint16_t port;
    bool failed;
};

static void udp_one(void *arg, uint64_t n)
{
    struct udp_pair *u = arg;
    uint8_t data[UDP_PAYLOAD] = { 0 };
    for (uint64_t i = 0; i < n && !u->failed; i++) {
        if (sock_sendto(u->a, data, sizeof data, INET_LOOPBACK, u->port) != UDP_PAYLOAD ||
            sock_recv(u->b, data, sizeof data) != UDP_PAYLOAD)
            u->failed = true;
    }
}

/* One operation is a whole burst; the result is reported per datagram. */
static void udp_burst(void *arg, uint64_t n)
{
    struct udp_pair *u = arg;
    uint8_t data[UDP_PAYLOAD] = { 0 };
    for (uint64_t i = 0; i < n && !u->failed; i++) {
        for (unsigned j = 0; j < UDP_BURST; j++)
            if (sock_sendto(u->a, data, sizeof data, INET_LOOPBACK, u->port) != UDP_PAYLOAD)
                u->failed = true;
        for (unsigned j = 0; j < UDP_BURST && !u->failed; j++)
            if (sock_recv(u->b, data, sizeof data) != UDP_PAYLOAD)
                u->failed = true;
    }
}

static void bench_udp(struct kbench_context *kb)
{
    struct udp_pair u = { 0 };
    int err = sock_create(SOCKET_DATAGRAM, &u.a);
    if (err == 0 && (err = sock_create(SOCKET_DATAGRAM, &u.b)) < 0) {
        sock_close(u.a);
        u.a = NULL;
    }
    if (err < 0) {
        kbench_fail(kb, "udp: sockets: %d", err);
        return;
    }
    if ((err = sock_bind(u.b, INET_LOOPBACK, 0)) < 0) {
        kbench_fail(kb, "udp: bind: %d", err);
        goto out;
    }
    sock_setopt(u.b, SOCKET_OPT_RECV_TIMEOUT, BENCH_TIMEOUT);
    u.port = u.b->local_port;
    kbench_time(kb, "loopback_udp_64_send_receive", udp_one, &u);
    if (u.failed) {
        kbench_fail(kb, "udp: a datagram was lost or cut");
        goto out;
    }
    /* Reported per burst by kbench_time; the per-datagram figure is the
     * burst's divided by UDP_BURST (the label says the burst size). */
    kbench_time(kb, "loopback_udp_64_burst_of_32", udp_burst, &u);
    if (u.failed)
        kbench_fail(kb, "udp: a datagram of a burst was lost or cut");
out:
    sock_close(u.a);
    sock_close(u.b);
}

static void create_close(void *arg, uint64_t n)
{
    uint32_t type = (uint32_t)(uintptr_t)arg;
    for (uint64_t i = 0; i < n; i++) {
        struct sock *s;
        if (sock_create(type, &s) == 0)
            sock_close(s);
    }
}

KBENCH(net_tcp)
{
    /* The sockets are created by the kernel (root): no account limit
     * gets in the way, and none is left charged. */
    size_t sockets = sock_count();
    bench_stream(kb);
    bench_ping(kb);
    bench_connect(kb);
    bench_udp(kb);
    kbench_time(kb, "socket_create_close_udp", create_close, (void *)(uintptr_t)SOCKET_DATAGRAM);
    kbench_time(kb, "socket_create_close_tcp", create_close, (void *)(uintptr_t)SOCKET_STREAM);
    if (sock_count() != sockets)
        kbench_fail(kb, "%zu sockets left behind", sock_count() - sockets);
}
