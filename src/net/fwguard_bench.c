/*
 * fwguard_bench.c - benchmarks of the paths the scan and flood guard and
 * the per-app byte counters sit on (suite net.guard). Step one of G7b for
 * src/net/fwguard.c (PLAN.md "G7b", docs/BENCHMARKS.md): these were
 * measured BEFORE the guard was hooked in, so each label below is the
 * same packet path before and after, and the difference is the guard's
 * cost (or saving).
 *
 *   udp_closed_same_source   a UDP datagram nobody asked for, to a port no
 *                            rule allows, always from one source and to
 *                            one port: the drop path a repeated knock (or
 *                            a slow scan) takes; with the guard, one
 *                            lookup in its table and a probe noted
 *   udp_closed_new_sources   the same, but every datagram from another
 *                            source and to another port: with the guard,
 *                            its table full and an entry given up for
 *                            every packet - the guard's worst case, what
 *                            a flood of spoofed sources costs us
 *   udp_open_new_sources     a datagram to a port root allowed, with a
 *                            socket there (read straight back), each from
 *                            another source: the "new datagram" path with
 *                            the guard's token bucket, table full
 *   udp_open_same_source     the same from ONE source, far faster than
 *                            the guard's rate: with the guard, over its
 *                            bucket - dropped early, so it gets cheaper
 *   tcp_syn_firewalled       a SYN to a port no rule allows (dropped
 *                            without a word): the scan path for TCP
 *   udp_send_64              64 bytes sent on a UDP socket to another
 *                            machine (the test tap takes the packet):
 *                            with the per-app counters, the socket is an
 *                            app's and every send is counted for it
 *   tcp_loopback_1k          1 KiB through a loopback TCP connection, sent
 *                            and read back: the counters on both the
 *                            sending and the receiving side
 *
 * Added with the guard (no "before" for them):
 *   refuses_nothing_blocked  fwguard_refuses while no source is blocked:
 *                            what every new packet pays then (one load)
 *   refuses_miss_full_table  the same with every set of the table holding
 *                            blocked sources, for a source not blocked
 *   refuses_hit_full_table   ...and for a blocked one (its packet dropped)
 *   cap_check_no_cap         netlog_may_send for an app without a cap: what
 *                            each piece a program sends pays
 *   cap_check_under_cap      ...for an app with a cap it is under
 *
 * The first four labels' sockets are the kernel's in the "before" build
 * and an app's (netlog_test_tag) after it, so the after numbers include
 * the per-app counting. The suite leaves the guard as it found it (every
 * source forgotten) and the apps' counts zeroed.
 *
 * The adapter is a struct netdev that is never registered (as in
 * ip_bench.c): its transmit throws frames away and nothing else sees it.
 * Its address is in 10.98.0.0/24; the "sources" are in 172.20.0.0/16,
 * networks the test machine is not on. Every port the suite allows is
 * allowed temporarily (never saved) and taken away again.
 */
#include "test/kbench.h"
#include "net/inet.h"
#include "net/net.h"
#include "net/firewall.h"
#include "net/fwguard.h"
#include "net/netlog.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

#define BENCH_ADDRESS   NET_IPV4(10, 98, 0, 1)
#define BENCH_PEER      NET_IPV4(10, 98, 0, 2)
#define SOURCES_BASE    NET_IPV4(172, 20, 0, 0)
#define SOURCES         65536u                  /* 172.20.0.0/16           */
#define CLOSED_PORT     9                       /* no rule allows it        */
#define OPEN_PORT       50100                   /* allowed for the suite    */
#define PAYLOAD         32

static int discard(struct netdev *dev, const void *frame, size_t length)
{
    (void)dev;
    (void)frame;
    (void)length;
    return 0;
}

static const struct netdev_ops bench_ops = { .transmit = discard };
static struct netdev bench_dev = {
    .name = "benchmark adapter", .driver = "bench", .ifname = "bench1",
    .mac = { 0x02, 0x00, 0x00, 0xBE, 0x4C, 0x11 }, .ops = &bench_ops,
};

struct frame_arg {
    uint8_t frame[ETH_FRAME_MAX];
    size_t length;
    uint8_t protocol;
    uint32_t next;                      /* the next source (new_sources)   */
    uint16_t port;                      /* the destination port            */
    bool new_sources;                   /* a new source and port each time */
    struct sock *reader;                /* read every datagram back        */
    bool failed;
};

/* An Ethernet frame: IPv4 from `source` to us, then a UDP or TCP header
 * and PAYLOAD (UDP) or no (TCP SYN) data. */
static void make_frame(struct frame_arg *f, uint32_t source, uint16_t port)
{
    uint8_t *frame = f->frame;
    memcpy(frame, bench_dev.mac, ETH_ALEN);
    memset(frame + 6, 0x02, ETH_ALEN);
    put_be16(frame + 12, ETHERTYPE_IPV4);
    uint8_t *ip = frame + ETH_HEADER;
    size_t payload = f->protocol == IP_PROTO_UDP ? UDP_HEADER + PAYLOAD : 20;
    memset(ip, 0, IP_HEADER + payload);
    ip[0] = 0x45;
    put_be16(ip + 2, (uint16_t)(IP_HEADER + payload));
    put_be16(ip + 4, 1);
    ip[8] = 64;
    ip[9] = f->protocol;
    put_be32(ip + 12, source);
    put_be32(ip + 16, BENCH_ADDRESS);
    put_be16(ip + 10, net_checksum(ip, IP_HEADER));
    uint8_t *t = ip + IP_HEADER;
    put_be16(t, 40000);
    put_be16(t + 2, port);
    if (f->protocol == IP_PROTO_UDP) {
        put_be16(t + 4, UDP_HEADER + PAYLOAD);  /* checksum 0: none (allowed) */
    } else {
        put_be32(t + 4, 0x12345678);            /* seq */
        t[12] = 5 << 4;                         /* 20 bytes of header */
        t[13] = 0x02;                           /* SYN */
        put_be16(t + 14, 65535);
        put_be16(t + 16, inet_checksum(source, BENCH_ADDRESS, IP_PROTO_TCP, t, 20));
    }
    f->length = ETH_HEADER + IP_HEADER + payload;
}

static void receive(void *arg, uint64_t n)
{
    struct frame_arg *f = arg;
    uint8_t buffer[PAYLOAD];
    for (uint64_t i = 0; i < n; i++) {
        if (f->new_sources) {
            /* Another source each time, and (closed) another port: the
             * frame is rebuilt, its checksums with it - the same work on
             * both sides of a before/after. */
            uint32_t source = SOURCES_BASE + 1 + f->next % (SOURCES - 2);
            uint16_t port = f->port != 0 ? f->port : (uint16_t)(1 + f->next % 1000);
            f->next++;
            make_frame(f, source, port);
        }
        ip_receive(&bench_dev, f->frame, f->length);
        if (f->reader != NULL) {
            uint32_t from;
            uint16_t from_port;
            long got = sock_recvfrom(f->reader, buffer, sizeof buffer, &from, &from_port);
            /* -EAGAIN is the bucket's work in udp_open_same_source (once
             * the guard is in); anything else is a broken benchmark. */
            if (got != PAYLOAD && got != -EAGAIN)
                f->failed = true;
        }
    }
}

/* ------------------------------------------------------------ sending -- */

static void tap_discard(const uint8_t *ip, size_t length)
{
    (void)ip;
    (void)length;
}

struct send_arg {
    struct sock *s;
    bool failed;
};

static void send_udp(void *arg, uint64_t n)
{
    struct send_arg *a = arg;
    static const uint8_t data[64];
    for (uint64_t i = 0; i < n; i++)
        if (sock_sendto(a->s, data, sizeof data, TEST_NET_B, CLOSED_PORT) != sizeof data)
            a->failed = true;
}

struct loop_arg {
    struct sock *client, *server;
    bool failed;
};

static void loopback_1k(void *arg, uint64_t n)
{
    struct loop_arg *a = arg;
    static uint8_t out[1024], in[1024];
    for (uint64_t i = 0; i < n && !a->failed; i++) {
        if (sock_send(a->client, out, sizeof out) != sizeof out) {
            a->failed = true;
            break;
        }
        size_t got = 0;
        while (got < sizeof in) {
            long r = sock_recv(a->server, in + got, sizeof in - got);
            if (r <= 0) {
                a->failed = true;
                break;
            }
            got += (size_t)r;
        }
    }
}

/* A loopback connection: 0, or the error (*a has what must be closed). */
static int loopback_pair(struct loop_arg *a, struct sock **listener)
{
    int err = sock_create(SOCKET_STREAM, listener);
    if (err < 0)
        return err;
    sock_setopt(*listener, SOCKET_OPT_NONBLOCK, 1);
    if ((err = sock_bind(*listener, INET_LOOPBACK, 0)) < 0 ||
        (err = sock_listen(*listener, 2)) < 0 ||
        (err = sock_create(SOCKET_STREAM, &a->client)) < 0 ||
        (err = sock_connect(a->client, INET_LOOPBACK, (*listener)->local_port)) < 0)
        return err;
    uint64_t end = timer_uptime_ms() + 3000;
    while ((err = sock_accept(*listener, &a->server)) != 0 && timer_uptime_ms() < end)
        thread_sleep_ms(2);
    if (err != 0)
        return err;
    sock_setopt(a->server, SOCKET_OPT_RECV_TIMEOUT, 2000);
    /* No Nagle: each 1 KiB goes at once, not after the reader's delayed
     * ACK (40 ms) - the loop measures the path, not the timer. */
    sock_setopt(a->client, SOCKET_OPT_NODELAY, 1);
    return 0;
}

/* ------------------------------------------------- the guard itself -- */

static void cap_check(void *arg, uint64_t n)
{
    struct sock *s = arg;
    for (uint64_t i = 0; i < n; i++)
        if (netlog_may_send(s, TEST_NET_B) != 0)
            __builtin_trap();                   /* a cap of 2^62 bytes: never */
}

static void refuses(void *arg, uint64_t n)
{
    uint32_t source = *(const uint32_t *)arg;
    for (uint64_t i = 0; i < n; i++)
        (void)fwguard_refuses(source);
}

/* Block sources until every set holds some: each scans 20 closed ports
 * (fwguard.h); 4 per set on average leaves room. Returns one blocked. */
static uint32_t fill_table(void)
{
    uint32_t blocked = 0;
    for (uint32_t i = 0; i < 4u * FWGUARD_SETS; i++) {
        uint32_t source = SOURCES_BASE + 0x8000 + i;
        for (uint16_t p = 0; p < FWGUARD_SCAN_PORTS; p++)
            fwguard_udp(FIREWALL_ADAPTER_UNKNOWN, source, BENCH_ADDRESS, (uint16_t)(20000 + p), false);
        if (fwguard_blocked(source, NULL, NULL))
            blocked = source;
    }
    return blocked;
}

static void guard(struct kbench_context *kb)
{
    fwguard_test_reset();
    static uint32_t peer = BENCH_PEER;
    kbench_time(kb, "refuses_nothing_blocked", refuses, &peer);
    static uint32_t hit;
    hit = fill_table();
    if (hit == 0) {
        kbench_fail(kb, "no source got blocked filling the table");
        return;
    }
    struct net_guard_status st;
    fwguard_get_status(&st);
    kbench_value(kb, "full_table_blocked", "sources", st.blocked_now);
    kbench_time(kb, "refuses_miss_full_table", refuses, &peer);
    kbench_time(kb, "refuses_hit_full_table", refuses, &hit);
    fwguard_test_reset();
}

/* ------------------------------------------------------------ suite -- */

static void packets(struct kbench_context *kb)
{
    static struct frame_arg f;

    /* Closed: one source, one port. */
    memset(&f, 0, sizeof f);
    f.protocol = IP_PROTO_UDP;
    make_frame(&f, BENCH_PEER, CLOSED_PORT);
    if (firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_UDP, BENCH_PEER, CLOSED_PORT)) {
        kbench_fail(kb, "the firewall lets UDP port 9 in: the drop path can't be measured");
        return;
    }
    kbench_time(kb, "udp_closed_same_source", receive, &f);

    /* Closed: a new source and port each time. */
    f.new_sources = true;
    f.next = 0;
    kbench_time(kb, "udp_closed_new_sources", receive, &f);

    /* TCP SYN to a closed port. */
    memset(&f, 0, sizeof f);
    f.protocol = IP_PROTO_TCP;
    make_frame(&f, BENCH_PEER, CLOSED_PORT);
    kbench_time(kb, "tcp_syn_firewalled", receive, &f);

    /* Open: a socket on OPEN_PORT, allowed for the suite. */
    struct sock *reader;
    int err = sock_create(SOCKET_DATAGRAM, &reader);
    if (err < 0) {
        kbench_fail(kb, "a UDP socket: %s", error_name(err));
        return;
    }
    sock_setopt(reader, SOCKET_OPT_NONBLOCK, 1);
    err = sock_bind(reader, 0, OPEN_PORT);
    int allowed = err < 0 ? err : firewall_allow_temporary(FIREWALL_UDP, OPEN_PORT, OPEN_PORT);
    if (err < 0 || allowed < 0) {
        kbench_fail(kb, "UDP port %u: %s", OPEN_PORT, error_name(err < 0 ? err : allowed));
    } else {
        memset(&f, 0, sizeof f);
        f.protocol = IP_PROTO_UDP;
        f.reader = reader;
        f.port = OPEN_PORT;
        f.new_sources = true;
        kbench_time(kb, "udp_open_new_sources", receive, &f);
        f.new_sources = false;
        make_frame(&f, BENCH_PEER, OPEN_PORT);
        kbench_time(kb, "udp_open_same_source", receive, &f);
        if (f.failed)
            kbench_fail(kb, "a datagram to the open port didn't come back whole");
    }
    if (allowed == 0)
        firewall_remove_temporary(FIREWALL_UDP, OPEN_PORT, OPEN_PORT);
    sock_close(reader);
}

static void sending(struct kbench_context *kb)
{
    /* UDP to "another machine": the test tap takes it. */
    struct send_arg s = { 0 };
    int err = sock_create(SOCKET_DATAGRAM, &s.s);
    if (err < 0) {
        kbench_fail(kb, "a UDP socket: %s", error_name(err));
        return;
    }
    netlog_test_tag(s.s, "kbench");             /* counted for an app */
    ip_set_test_tap(tap_discard, 1500);
    kbench_time(kb, "udp_send_64", send_udp, &s);
    /* The cap's check, without and with a cap (never reached). */
    kbench_time(kb, "cap_check_no_cap", cap_check, s.s);
    if (netlog_app_cap("kbench", 1ull << 62) < 0) {
        kbench_fail(kb, "no cap for the benchmark's app");
    } else {
        kbench_time(kb, "cap_check_under_cap", cap_check, s.s);
        netlog_app_cap("kbench", 0);
    }
    ip_set_test_tap(NULL, 0);
    sock_close(s.s);
    if (s.failed)
        kbench_fail(kb, "a 64-byte datagram wasn't sent");

    /* TCP over loopback. */
    struct loop_arg a = { 0 };
    struct sock *listener = NULL;
    err = loopback_pair(&a, &listener);
    if (err < 0) {
        kbench_fail(kb, "a loopback connection: %s", error_name(err));
    } else {
        netlog_test_tag(a.client, "kbench");
        netlog_test_tag(a.server, "kbench");
        kbench_time(kb, "tcp_loopback_1k", loopback_1k, &a);
    }
    if (a.failed)
        kbench_fail(kb, "1 KiB didn't come back through loopback");
    if (a.server != NULL)
        sock_close(a.server);
    if (a.client != NULL)
        sock_close(a.client);
    if (listener != NULL)
        sock_close(listener);
}

KBENCH(net_guard)
{
    bench_dev.ip = (struct netdev_ipv4){ .address = BENCH_ADDRESS,
                                         .netmask = NET_IPV4(255, 255, 255, 0) };
    fwguard_test_reset();
    packets(kb);
    guard(kb);
    sending(kb);
    fwguard_test_reset();                       /* as found: nobody remembered */
    netlog_test_apps_reset();
}
