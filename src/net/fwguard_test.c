/*
 * fwguard_test.c - the firewall's scan and flood guard (fwguard.h) and
 * each app's byte counters and cap (netlog.h), G7b.
 *
 *   - scans: twenty closed ports in ten seconds block a source, nineteen
 *     don't; nmap's -T2 is caught in the fast window, -T1 in the slow one,
 *     a slower scan and a client knocking on one port never; each repeat
 *     doubles the block, up to an hour; past blocks are forgotten later;
 *   - the table under a flood of spoofed sources: a running block is never
 *     given up, a scan in progress outlives one-packet sources, a source
 *     pushed out comes back with its past blocks (the buckets), and a set
 *     whose every entry is blocked tracks no one new;
 *   - the token buckets on the guard's clock, a flood becoming a block,
 *     the gateway never limited (but blocked when it scans), loopback and
 *     our own address never blocked;
 *   - the whole path through udp.c and tcp.c (a blocked source's datagram
 *     and SYN go nowhere, another source's still do), the audit records
 *     and their rate, the list, lifting a block, root only;
 *   - blocks kept across the network-off switch and a netk restart;
 *   - each app's counts (network and loopback apart) over several
 *     sockets, the cap with its hour, and loopback never capped.
 * The installed-app side (several processes of one app; the cap through
 * the system call) is in security/apps_test.c, where an app can be
 * installed.
 *
 * Sources are in 203.0.113.0/24 (TEST-NET-3) for the guard's own checks,
 * and in 198.51.100.0/24 for the end-to-end ones, where ip.c's test tap
 * takes our answers (tcp_test.c's harness). The guard's clock is the
 * test's (fwguard_test_clock), so nothing here waits for minutes.
 */
#include "test/ktest.h"
#include "net/fwguard.h"
#include "net/netlog.h"
#include "net/netaccess.h"
#include "net/netk_ktest.h"
#include "net/firewall.h"
#include "net/inet.h"
#include "net/net.h"
#include "net/service.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "security/security.h"
#include "proc/cred.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include <stddef.h>

#define T0          10000000ull                 /* the guard's clock at the start */
#define ME          TEST_NET_A                  /* 198.51.100.1 */
#define SCANNER     NET_IPV4(203, 0, 113, 7)
#define CLIENT      NET_IPV4(203, 0, 113, 8)

#define WAIT_UNTIL(condition, ms) ({                                         \
    uint64_t wait_end_ = timer_uptime_ms() + (ms);                           \
    while (!(condition) && timer_uptime_ms() < wait_end_)                    \
        thread_sleep_ms(10);                                                 \
    (condition);                                                             \
})

static uint64_t clock_now;

static void clock_set(uint64_t ms)
{
    clock_now = ms;
    fwguard_test_clock(ms);
}

static void clock_step(uint64_t ms)
{
    clock_set(clock_now + ms);
}

static void begin(void)
{
    /* An earlier test's adapter change (netk restarted, an address from
     * DHCP) not yet seen by the firewall would forget this test's blocks
     * half way ("another network"): wait for it, up to 5 s (no adapter
     * change pending: at once). */
    for (uint32_t waited = 0; waited < 5000 && !firewall_test_network_seen(); waited += 10)
        thread_sleep_ms(10);
    fwguard_test_reset();
    clock_set(T0);
}

static void end(void)
{
    fwguard_test_reset();
    fwguard_test_clock(0);
}

/* A closed-port probe (UDP) from `source` to `port`; true: dropped (the
 * probe that got its source blocked). */
static bool probe(uint32_t source, uint16_t port)
{
    return fwguard_udp(FIREWALL_ADAPTER_UNKNOWN, source, ME, port, false);
}

static uint64_t block_length(uint32_t source)
{
    uint64_t until = 0;
    if (!fwguard_blocked(source, &until, NULL))
        return 0;
    return until - clock_now;
}

/* ---------------------------------------------------------------- scans -- */

static void scan_checks(struct ktest_context *ktest_ctx)
{
    /* Nineteen different ports in ten seconds: not yet. The twentieth: a
     * block of FWGUARD_BLOCK_FIRST_MS, a scan, and that probe dropped. */
    for (uint16_t p = 0; p < FWGUARD_SCAN_PORTS - 1; p++) {
        KCHECK(!probe(SCANNER, (uint16_t)(1000 + p)));
        clock_step(100);
    }
    KCHECK(!fwguard_blocked(SCANNER, NULL, NULL));
    KCHECK(!fwguard_refuses(SCANNER));
    KCHECK(probe(SCANNER, 2000));
    uint64_t until = 0;
    uint32_t reason = 0;
    KCHECK(fwguard_blocked(SCANNER, &until, &reason));
    KCHECK_EQ(reason, NET_GUARD_SCAN);
    KCHECK_EQ(until, clock_now + FWGUARD_BLOCK_FIRST_MS);
    KCHECK(fwguard_refuses(SCANNER));
    KCHECK(!fwguard_refuses(CLIENT));
    struct net_guard_entry list[4];
    KCHECK_EQ(fwguard_list(list, 4), 1);
    KCHECK_EQ(list[0].address, SCANNER);
    KCHECK_EQ(list[0].ports, FWGUARD_SCAN_PORTS);
    KCHECK_EQ(list[0].strikes, 1u);
    KCHECK_EQ(list[0].left_ms, FWGUARD_BLOCK_FIRST_MS);
    KCHECK_EQ(list[0].dropped, 1u);                 /* fwguard_refuses' packet */

    /* The block ends by itself; the next scan blocks twice as long, and so
     * on, up to the most. */
    uint64_t expect = FWGUARD_BLOCK_FIRST_MS;
    for (int round = 2; round <= 9; round++) {
        clock_step(block_length(SCANNER));
        KCHECK(!fwguard_blocked(SCANNER, NULL, NULL));
        for (uint16_t p = 0; p < FWGUARD_SCAN_PORTS; p++)
            probe(SCANNER, (uint16_t)(3000 + p));
        expect = expect * 2 > FWGUARD_BLOCK_MAX_MS ? FWGUARD_BLOCK_MAX_MS : expect * 2;
        KCHECK_EQ(block_length(SCANNER), expect);
    }
    KCHECK_EQ(expect, FWGUARD_BLOCK_MAX_MS);
    /* Quiet for FWGUARD_FORGET_MS after the last block: forgotten, back
     * to the first length. */
    clock_step(block_length(SCANNER) + FWGUARD_FORGET_MS);
    for (uint16_t p = 0; p < FWGUARD_SCAN_PORTS; p++)
        probe(SCANNER, (uint16_t)(4000 + p));
    KCHECK_EQ(block_length(SCANNER), FWGUARD_BLOCK_FIRST_MS);

    /* A client knocking on one closed port for a long time: one port. */
    for (int i = 0; i < 2000; i++) {
        KCHECK(!probe(CLIENT, 8080));
        clock_step(5);
    }
    KCHECK(!fwguard_blocked(CLIENT, NULL, NULL));
}

/* nmap's timing templates (fwguard.h): -T2 waits 0.4 s between probes,
 * -T1 15 s; a scan slower than both windows is not seen. */
static void timing_checks(struct ktest_context *ktest_ctx)
{
    const uint32_t polite = NET_IPV4(203, 0, 113, 20);
    const uint32_t sneaky = NET_IPV4(203, 0, 113, 21);
    const uint32_t slower = NET_IPV4(203, 0, 113, 22);
    uint16_t p = 0;
    uint64_t start = clock_now;
    while (!fwguard_blocked(polite, NULL, NULL) && p < 100) {
        probe(polite, (uint16_t)(100 + p++));
        clock_step(400);
    }
    KCHECK(fwguard_blocked(polite, NULL, NULL));
    KCHECK(clock_now - start <= FWGUARD_SCAN_WINDOW_MS);        /* in the first window */

    p = 0;
    start = clock_now;
    while (!fwguard_blocked(sneaky, NULL, NULL) && p < 200) {
        probe(sneaky, (uint16_t)(100 + p++));
        clock_step(15000);
    }
    KCHECK(fwguard_blocked(sneaky, NULL, NULL));
    KCHECK_EQ(p, FWGUARD_SLOW_PORTS);                           /* the slow window */
    KCHECK(clock_now - start <= FWGUARD_SLOW_WINDOW_MS);

    /* One a minute: 15 in each 15-minute window. Four hours of it. */
    for (p = 0; p < 240; p++) {
        KCHECK(!probe(slower, (uint16_t)(100 + p)));
        clock_step(60000);
    }
    KCHECK(!fwguard_blocked(slower, NULL, NULL));
}

KTEST(fwguard_blocks_scans_by_their_speed_and_doubles_each_block)
{
    begin();
    scan_checks(ktest_ctx);
    fwguard_test_reset();
    timing_checks(ktest_ctx);
    end();
}

/* ------------------------------------------------- the table, flooded -- */

/* Addresses in 203.0.113.0/16-ish space that fall in `set`, from `next`. */
static uint32_t in_set(unsigned set, uint32_t *next)
{
    for (;;) {
        uint32_t a = (*next)++;
        if (fwguard_test_set_of(a) == set)
            return a;
    }
}

static void block_by_scan(uint32_t source)
{
    for (uint16_t p = 0; p < FWGUARD_SCAN_PORTS; p++)
        probe(source, (uint16_t)(5000 + p));
}

static void flood_checks(struct ktest_context *ktest_ctx)
{
    /* A real scanner, blocked; then a scan in progress (half way) from
     * another. Then 200,000 spoofed sources, one probe each - many times
     * the table, so every set is churned through again and again. */
    const uint32_t other = NET_IPV4(203, 0, 113, 9);
    block_by_scan(SCANNER);
    KCHECK(fwguard_blocked(SCANNER, NULL, NULL));
    for (uint16_t p = 0; p < FWGUARD_SCAN_PORTS / 2; p++)
        probe(other, (uint16_t)(6000 + p));
    for (uint32_t i = 0; i < 200000; i++)
        probe(NET_IPV4(100, 64, 0, 0) + i, 7);     /* (100.64/10: not the scanner's) */
    KCHECK(fwguard_blocked(SCANNER, NULL, NULL));
    KCHECK(fwguard_refuses(SCANNER));
    /* The half-done scan was not pushed out: the rest of it blocks. */
    for (uint16_t p = FWGUARD_SCAN_PORTS / 2; p < FWGUARD_SCAN_PORTS; p++)
        probe(other, (uint16_t)(6000 + p));
    KCHECK(fwguard_blocked(other, NULL, NULL));
}

/* A set's every entry blocked: a ninth source is not tracked, nobody is
 * pushed out. Then a source pushed out keeps its past blocks. */
static void set_checks(struct ktest_context *ktest_ctx)
{
    const unsigned set = fwguard_test_set_of(SCANNER);
    uint32_t next = NET_IPV4(198, 18, 0, 1);       /* 198.18/15: benchmarking */
    /* The scanner blocked once, its block run out. */
    block_by_scan(SCANNER);
    clock_step(block_length(SCANNER));
    KCHECK(!fwguard_blocked(SCANNER, NULL, NULL));
    /* Eight others of its set scan and are blocked: the eighth needs the
     * scanner's entry (the one not blocked) - its past block goes to its
     * bucket. */
    uint32_t mates[FWGUARD_WAYS];
    for (int i = 0; i < FWGUARD_WAYS; i++) {
        mates[i] = in_set(set, &next);
        block_by_scan(mates[i]);
        KCHECK(fwguard_blocked(mates[i], NULL, NULL));
    }
    /* A ninth of the set: no room, not tracked, the eight stay blocked. */
    struct net_guard_status before, after;
    fwguard_get_status(&before);
    uint32_t ninth = in_set(set, &next);
    block_by_scan(ninth);
    KCHECK(!fwguard_blocked(ninth, NULL, NULL));
    fwguard_get_status(&after);
    KCHECK(after.untracked >= before.untracked + FWGUARD_SCAN_PORTS);
    for (int i = 0; i < FWGUARD_WAYS; i++)
        KCHECK(fwguard_blocked(mates[i], NULL, NULL));
    /* Their blocks run out; the scanner comes back: its second block is
     * twice the first, though its entry was given up meanwhile. */
    clock_step(FWGUARD_BLOCK_FIRST_MS);
    block_by_scan(SCANNER);
    KCHECK_EQ(block_length(SCANNER), 2ull * FWGUARD_BLOCK_FIRST_MS);
}

KTEST(fwguard_table_under_a_spoofed_flood_keeps_real_scanners_blocked)
{
    begin();
    flood_checks(ktest_ctx);
    fwguard_test_reset();
    set_checks(ktest_ctx);
    end();
}

/* ----------------------------------------------------------- the buckets -- */

static void bucket_checks(struct ktest_context *ktest_ctx)
{
    /* TCP: a burst of FWGUARD_TCP_BURST new connections at once, then one
     * per 1000 / FWGUARD_TCP_PER_S ms. */
    for (uint32_t i = 0; i < FWGUARD_TCP_BURST; i++)
        KCHECK(!fwguard_tcp(FIREWALL_ADAPTER_UNKNOWN, CLIENT, 80, 0x02, true));
    KCHECK(fwguard_tcp(FIREWALL_ADAPTER_UNKNOWN, CLIENT, 80, 0x02, true));               /* over: dropped */
    clock_step(1000 / FWGUARD_TCP_PER_S);
    KCHECK(!fwguard_tcp(FIREWALL_ADAPTER_UNKNOWN, CLIENT, 80, 0x02, true));
    KCHECK(fwguard_tcp(FIREWALL_ADAPTER_UNKNOWN, CLIENT, 80, 0x02, true));
    /* Segments that are not a new connection never take a token. */
    for (int i = 0; i < 100; i++) {
        KCHECK(!fwguard_tcp(FIREWALL_ADAPTER_UNKNOWN, CLIENT, 80, 0x10, true));          /* an ACK  */
        KCHECK(!fwguard_tcp(FIREWALL_ADAPTER_UNKNOWN, CLIENT, 80, 0x04, false));         /* a reset */
    }
    KCHECK(!fwguard_blocked(CLIENT, NULL, NULL));
    /* A second at the rate: all pass, nothing blocked. */
    clock_step(5000);
    for (uint32_t i = 0; i < FWGUARD_TCP_PER_S * 10; i++) {
        KCHECK(!fwguard_tcp(FIREWALL_ADAPTER_UNKNOWN, CLIENT, 80, 0x02, true));
        clock_step(1000 / FWGUARD_TCP_PER_S);
    }
    KCHECK(!fwguard_blocked(CLIENT, NULL, NULL));
    /* Flooding on: once a burst's worth was dropped before the bucket
     * filled again, a block for a flood. */
    uint32_t dropped = 0;
    for (uint32_t i = 0; i < 1000 && !fwguard_blocked(CLIENT, NULL, NULL); i++)
        dropped += fwguard_tcp(FIREWALL_ADAPTER_UNKNOWN, CLIENT, 80, 0x02, true);
    uint32_t reason = 0;
    KCHECK(fwguard_blocked(CLIENT, NULL, &reason));
    KCHECK_EQ(reason, NET_GUARD_FLOOD);
    KCHECK_EQ(dropped, FWGUARD_TCP_BURST);
    KCHECK_EQ(block_length(CLIENT), FWGUARD_BLOCK_FIRST_MS);

    /* UDP has its own bucket, larger. */
    const uint32_t udp = NET_IPV4(203, 0, 113, 30);
    for (uint32_t i = 0; i < FWGUARD_UDP_BURST; i++)
        KCHECK(!fwguard_udp(FIREWALL_ADAPTER_UNKNOWN, udp, ME, 53, true));
    KCHECK(fwguard_udp(FIREWALL_ADAPTER_UNKNOWN, udp, ME, 53, true));
    clock_step(1000);
    for (uint32_t i = 0; i < FWGUARD_UDP_PER_S; i++)
        KCHECK(!fwguard_udp(FIREWALL_ADAPTER_UNKNOWN, udp, ME, 53, true));
    KCHECK(!fwguard_blocked(udp, NULL, NULL));
    /* Broadcasts are neither limited nor probes. */
    for (uint32_t i = 0; i < 5000; i++)
        KCHECK(!fwguard_udp(FIREWALL_ADAPTER_UNKNOWN, udp, IPV4_BROADCAST, (uint16_t)(i % 3000 + 1), i & 1));
    KCHECK(!fwguard_blocked(udp, NULL, NULL));

    /* Loopback and our own addresses: never, whatever they do. */
    block_by_scan(INET_LOOPBACK);
    for (uint32_t i = 0; i < 3 * FWGUARD_TCP_BURST; i++)
        fwguard_tcp(FIREWALL_ADAPTER_UNKNOWN, INET_LOOPBACK, 80, 0x02, true);
    KCHECK(!fwguard_blocked(INET_LOOPBACK, NULL, NULL));
    for (size_t i = 0; i < netdev_count(); i++) {
        uint32_t mine = netdev_at(i)->ip.address;
        if (mine == 0)
            continue;
        block_by_scan(mine);
        KCHECK(!fwguard_blocked(mine, NULL, NULL));
    }
}

KTEST(fwguard_token_buckets_on_the_test_clock)
{
    begin();
    bucket_checks(ktest_ctx);
    end();
}

/* The gateway (from DHCP, 10.0.2.2 on QEMU): never limited, blocked when
 * it scans (fwguard.h, WHO IS NEVER BLOCKED). */
static void gateway_checks(struct ktest_context *ktest_ctx, uint32_t gateway)
{
    for (uint32_t i = 0; i < 20 * FWGUARD_TCP_BURST; i++)
        KCHECK(!fwguard_tcp(FIREWALL_ADAPTER_UNKNOWN, gateway, 80, 0x02, true));
    for (uint32_t i = 0; i < 3 * FWGUARD_UDP_BURST; i++)
        KCHECK(!fwguard_udp(FIREWALL_ADAPTER_UNKNOWN, gateway, ME, 53, true));
    KCHECK(!fwguard_blocked(gateway, NULL, NULL));
    block_by_scan(gateway);
    uint32_t reason = 0;
    KCHECK(fwguard_blocked(gateway, NULL, &reason));
    KCHECK_EQ(reason, NET_GUARD_SCAN);
}

KTEST_WITH_NETK(fwguard_never_limits_the_gateway_but_blocks_it_when_it_scans)
{
    struct netdev *dev = NULL;
    for (size_t i = 0; i < netdev_count() && dev == NULL; i++)
        if (strcmp(netdev_at(i)->driver, "e1000") == 0)
            dev = netdev_at(i);
    if (dev == NULL) {
        kprintf("      (skipped - no e1000 network card in this machine)\n");
        return;
    }
    KCHECK(WAIT_UNTIL(dev->ip.address != 0 && dev->ip.gateway != 0, 15000));
    begin();
    gateway_checks(ktest_ctx, dev->ip.gateway);
    end();
}

/* -------------------------------------------------- the whole path -- */

static int tap_seen;                            /* SYN-ACKs to 198.51.100.x */

static void count_tap(const uint8_t *ip, size_t length)
{
    if (length >= 40 && ip[9] == IP_PROTO_TCP && (ip[20 + 13] & 0x12) == 0x12)
        __atomic_fetch_add(&tap_seen, 1, __ATOMIC_RELAXED);
}

static void inject_udp(uint32_t from, uint16_t port)
{
    uint8_t p[20 + UDP_HEADER + 4];
    memset(p, 0, sizeof p);
    p[0] = 0x45;
    put_be16(p + 2, sizeof p);
    p[8] = 64;
    p[9] = IP_PROTO_UDP;
    put_be32(p + 12, from);
    put_be32(p + 16, ME);
    put_be16(p + 10, net_checksum(p, 20));
    put_be16(p + 20, 40000);
    put_be16(p + 22, port);
    put_be16(p + 24, UDP_HEADER + 4);           /* checksum 0: none */
    memcpy(p + 28, "ping", 4);
    ip_input_packet(p, sizeof p);
}

static void inject_tcp(uint32_t from, uint16_t source_port, uint16_t port, uint8_t flags);

static void inject_syn(uint32_t from, uint16_t source_port, uint16_t port)
{
    inject_tcp(from, source_port, port, 0x02);
}

/* A TCP segment with `flags` (no options, no data) from `from`. */
static void inject_tcp(uint32_t from, uint16_t source_port, uint16_t port, uint8_t flags)
{
    uint8_t p[40];
    memset(p, 0, sizeof p);
    p[0] = 0x45;
    put_be16(p + 2, sizeof p);
    p[8] = 64;
    p[9] = IP_PROTO_TCP;
    put_be32(p + 12, from);
    put_be32(p + 16, ME);
    put_be16(p + 10, net_checksum(p, 20));
    uint8_t *t = p + 20;
    put_be16(t, source_port);
    put_be16(t + 2, port);
    put_be32(t + 4, 1000);
    put_be32(t + 8, (flags & 0x10) ? 5000 : 0);
    t[12] = 5 << 4;
    t[13] = flags;
    put_be16(t + 14, 8192);
    put_be16(t + 16, inet_checksum(from, ME, IP_PROTO_TCP, t, 20));
    ip_input_packet(p, sizeof p);
}

static bool blocked_event_after(uint64_t after, const char *address)
{
    static struct security_event events[128];
    size_t n = security_events_copy(events, 128, after);
    for (size_t i = 0; i < n; i++)
        if (events[i].kind == SECURITY_EVENT_NETWORK_BLOCKED &&
            strstr(events[i].detail, address) != NULL &&
            strstr(events[i].detail, "scan") != NULL)
            return true;
    return false;
}

#define OPEN_UDP    7801
#define OPEN_TCP    7802

static void path_checks(struct ktest_context *ktest_ctx, struct sock *u, struct sock *l)
{
    const uint32_t scanner = NET_IPV4(198, 51, 100, 77);
    const uint32_t client = NET_IPV4(198, 51, 100, 78);
    uint64_t events = security_events_last();
    /* A scan of closed UDP ports through udp.c (nobody there, no rule). */
    for (uint16_t p = 0; p < FWGUARD_SCAN_PORTS; p++)
        inject_udp(scanner, (uint16_t)(9100 + p));
    KCHECK(fwguard_blocked(scanner, NULL, NULL));
    /* Its datagram to the open port: dropped; the client's: delivered. */
    char b[8];
    uint32_t from;
    uint16_t from_port;
    inject_udp(scanner, OPEN_UDP);
    KCHECK_EQ(sock_recvfrom(u, b, sizeof b, &from, &from_port), -EAGAIN);
    inject_udp(client, OPEN_UDP);
    KCHECK_EQ(sock_recvfrom(u, b, sizeof b, &from, &from_port), 4);
    KCHECK_EQ(from, client);
    /* Its SYN to the listener: nothing comes back; the client's: SYN-ACK. */
    __atomic_store_n(&tap_seen, 0, __ATOMIC_RELAXED);
    inject_syn(scanner, 41000, OPEN_TCP);
    thread_sleep_ms(20);
    KCHECK_EQ(__atomic_load_n(&tap_seen, __ATOMIC_RELAXED), 0);
    inject_syn(client, 41001, OPEN_TCP);
    KCHECK(WAIT_UNTIL(__atomic_load_n(&tap_seen, __ATOMIC_RELAXED) == 1, 2000));
    KCHECK_EQ(l->tcp.half_open_count, 1u);
    /* The record reaches the security log from the inet thread. */
    KCHECK(WAIT_UNTIL(blocked_event_after(events, "198.51.100.77"), 2000));
    KCHECK_EQ(fwguard_test_audit_queued(), 0u);
    /* A TCP scan through tcp.c, from yet another source. */
    const uint32_t tcp_scanner = NET_IPV4(198, 51, 100, 79);
    for (uint16_t p = 0; p < FWGUARD_SCAN_PORTS; p++)
        inject_syn(tcp_scanner, 42000, (uint16_t)(9300 + p));
    KCHECK(fwguard_blocked(tcp_scanner, NULL, NULL));
}

KTEST(fwguard_drops_a_blocked_source_on_the_udp_and_tcp_paths)
{
    begin();
    firewall_allow_temporary(FIREWALL_UDP, OPEN_UDP, OPEN_UDP);
    firewall_allow_temporary(FIREWALL_TCP, OPEN_TCP, OPEN_TCP);
    ip_set_test_tap(count_tap, 1500);
    struct sock *u = NULL, *l = NULL;
    bool ready = sock_create(SOCKET_DATAGRAM, &u) == 0 && sock_create(SOCKET_STREAM, &l) == 0;
    if (ready) {
        sock_setopt(u, SOCKET_OPT_NONBLOCK, 1);
        sock_setopt(l, SOCKET_OPT_NONBLOCK, 1);
        ready = sock_bind(u, 0, OPEN_UDP) == 0 && sock_bind(l, 0, OPEN_TCP) == 0 &&
                sock_listen(l, 4) == 0;
    }
    KCHECK(ready);
    if (ready)
        path_checks(ktest_ctx, u, l);
    if (l != NULL)
        sock_close(l);                          /* (resets the half-open one) */
    if (u != NULL)
        sock_close(u);
    ip_set_test_tap(NULL, 0);
    thread_sleep_ms(5);
    firewall_remove_temporary(FIREWALL_UDP, OPEN_UDP, OPEN_UDP);
    firewall_remove_temporary(FIREWALL_TCP, OPEN_TCP, OPEN_TCP);
    end();
}

/* --------------------------------------------- stragglers (K497) -- */

#define ENDED_PORT  7810                        /* ENDED_PORT .. + SLOW_PORTS */

/* What a connection this machine ended with a reset still gets from its
 * peer is no probe. Thirty listeners in turn on thirty ports, each with
 * one half-open connection from the same client; closing the listener
 * resets the child (tcp_user_close), and the client's FIN, already on
 * its way, finds no socket. Before K497 the thirty were thirty closed
 * ports probed - a block as a scan (seen with REPEAT=2 of the network
 * test against the host). Now: no block, thirty stragglers counted.
 * The same client from another port (no connection of ours ended) is
 * still a scanner, and a straggler after FWGUARD_ENDED_MS counts again. */
static void straggler_checks(struct ktest_context *ktest_ctx)
{
    const uint32_t client = NET_IPV4(198, 51, 100, 81);
    const uint32_t other = NET_IPV4(198, 51, 100, 82);
    const uint16_t ports = FWGUARD_SLOW_PORTS;
    for (uint16_t p = 0; p < ports; p++) {
        struct sock *l = NULL;
        bool ready = sock_create(SOCKET_STREAM, &l) == 0;
        if (ready) {
            sock_setopt(l, SOCKET_OPT_NONBLOCK, 1);
            ready = sock_bind(l, 0, (uint16_t)(ENDED_PORT + p)) == 0 && sock_listen(l, 4) == 0;
        }
        KCHECK(ready);
        if (ready) {
            inject_syn(client, 43000, (uint16_t)(ENDED_PORT + p));
            KCHECK_EQ(l->tcp.half_open_count, 1u);
        }
        if (l != NULL)
            sock_close(l);                      /* resets the half-open child */
        /* Its FIN|ACK, sent before our reset reached it. */
        inject_tcp(client, 43000, (uint16_t)(ENDED_PORT + p), 0x11);
    }
    KCHECK(!fwguard_blocked(client, NULL, NULL));
    struct net_guard_status st;
    fwguard_get_status(&st);
    KCHECK(st.version >= 2u);                   /* (3 since K413) */
    KCHECK_EQ(st.stragglers, (uint64_t)ports);
    KCHECK_EQ(st.scans, 0u);

    /* Another source port: no connection of ours with it - probes. */
    for (uint16_t p = 0; p < FWGUARD_SCAN_PORTS; p++)
        inject_tcp(client, 43001, (uint16_t)(ENDED_PORT + p), 0x11);
    KCHECK(fwguard_blocked(client, NULL, NULL));
    KCHECK_EQ(fwguard_unblock(client), 0);

    /* Only the exact connection: the same ports from another address
     * are probes as well. */
    for (uint16_t p = 0; p < FWGUARD_SCAN_PORTS; p++)
        inject_tcp(other, 43000, (uint16_t)(ENDED_PORT + p), 0x11);
    KCHECK(fwguard_blocked(other, NULL, NULL));

    /* Remembered FWGUARD_ENDED_MS, then forgotten: the straggler counts. */
    clock_step(FWGUARD_ENDED_MS);
    KCHECK(!fwguard_tcp_after_end(client, 43000, ME, ENDED_PORT));

    /* The ring: FWGUARD_ENDED_SLOTS ends; one more forgets the oldest. */
    for (uint16_t i = 0; i <= FWGUARD_ENDED_SLOTS; i++)
        fwguard_tcp_ended(ME, (uint16_t)(20000 + i), client, 44000);
    KCHECK(!fwguard_tcp_after_end(client, 44000, ME, 20000));
    KCHECK(fwguard_tcp_after_end(client, 44000, ME, 20001));
    KCHECK(fwguard_tcp_after_end(client, 44000, ME, (uint16_t)(20000 + FWGUARD_ENDED_SLOTS)));
    KCHECK(!fwguard_tcp_after_end(client, 44001, ME, 20001));
    /* Loopback and our own address are never remembered (never probes). */
    fwguard_tcp_ended(ME, 30000, NET_IPV4(127, 0, 0, 1), 44000);
    KCHECK(!fwguard_tcp_after_end(NET_IPV4(127, 0, 0, 1), 44000, ME, 30000));
}

KTEST(fwguard_does_not_count_stragglers_of_connections_we_reset_as_probes)
{
    begin();
    firewall_allow_temporary(FIREWALL_TCP, ENDED_PORT, ENDED_PORT + FWGUARD_SLOW_PORTS);
    ip_set_test_tap(count_tap, 1500);
    straggler_checks(ktest_ctx);
    ip_set_test_tap(NULL, 0);
    thread_sleep_ms(5);
    firewall_remove_temporary(FIREWALL_TCP, ENDED_PORT, ENDED_PORT + FWGUARD_SLOW_PORTS);
    fwguard_flush_audit();
    end();
}

/* ------------------------------------- root's settings (K413) -- */

static int guard_set(uint32_t op, uint32_t address, uint8_t prefix)
{
    struct net_guard_change c;
    memset(&c, 0, sizeof c);
    c.op = op;
    c.allow.address = address;
    c.allow.prefix = prefix;
    return firewall_guard_set(&c);
}

static void settings_checks(struct ktest_context *ktest_ctx)
{
    struct net_guard_status st;
    /* Off: every block lifted, and nothing counted - forty closed ports
     * block nobody. The settings are in the status (version 3). */
    block_by_scan(SCANNER);
    KCHECK(fwguard_blocked(SCANNER, NULL, NULL));
    KCHECK_EQ(guard_set(NET_GUARD_SET_OFF, 0, 0), 0);
    KCHECK(!fwguard_blocked(SCANNER, NULL, NULL));
    KCHECK(!fwguard_refuses(SCANNER));
    for (uint16_t p = 0; p < 40; p++)
        KCHECK(!probe(CLIENT, (uint16_t)(6000 + p)));
    KCHECK(!fwguard_blocked(CLIENT, NULL, NULL));
    fwguard_get_status(&st);
    KCHECK_EQ(st.version, 3u);
    KCHECK(st.flags & NET_GUARD_STATUS_OFF);
    struct fwguard_config config;
    fwguard_config_get(&config);
    KCHECK(!config.on);
    /* On again: a scan blocks again. */
    KCHECK_EQ(guard_set(NET_GUARD_SET_ON, 0, 0), 0);
    block_by_scan(CLIENT);
    KCHECK(fwguard_blocked(CLIENT, NULL, NULL));

    /* The allow-list: adding 203.0.113.0/24 lifts CLIENT's block; a
     * scan from inside it is never counted; outside it still is. */
    KCHECK_EQ(guard_set(NET_GUARD_SET_ALLOW_ADD, NET_IPV4(203, 0, 113, 0), 24), 0);
    KCHECK(!fwguard_blocked(CLIENT, NULL, NULL));
    for (uint16_t p = 0; p < 40; p++)
        KCHECK(!probe(SCANNER, (uint16_t)(6000 + p)));
    KCHECK(!fwguard_blocked(SCANNER, NULL, NULL));
    fwguard_get_status(&st);
    KCHECK_EQ(st.allow_count, 1u);
    KCHECK_EQ(st.allow[0].address, NET_IPV4(203, 0, 113, 0));
    KCHECK_EQ(st.allow[0].prefix, 24u);
    KCHECK(st.allowed >= 40u);
    block_by_scan(NET_IPV4(198, 51, 100, 90));
    KCHECK(fwguard_blocked(NET_IPV4(198, 51, 100, 90), NULL, NULL));
    /* Refused: twice, a /0 (that is "off"), bits past the prefix,
     * loopback, an unknown op, reserved fields, data with on/off. */
    KCHECK_EQ(guard_set(NET_GUARD_SET_ALLOW_ADD, NET_IPV4(203, 0, 113, 0), 24), -EEXIST);
    KCHECK_EQ(guard_set(NET_GUARD_SET_ALLOW_ADD, 0, 0), -EINVAL);
    KCHECK_EQ(guard_set(NET_GUARD_SET_ALLOW_ADD, NET_IPV4(10, 1, 2, 3), 24), -EINVAL);
    KCHECK_EQ(guard_set(NET_GUARD_SET_ALLOW_ADD, NET_IPV4(127, 0, 0, 1), 32), -EINVAL);
    KCHECK_EQ(guard_set(NET_GUARD_SET_ALLOW_ADD, NET_IPV4(10, 1, 2, 3), 33), -EINVAL);
    KCHECK_EQ(guard_set(9, 0, 0), -EINVAL);
    KCHECK_EQ(guard_set(NET_GUARD_SET_OFF, NET_IPV4(10, 1, 2, 3), 32), -EINVAL);
    struct net_guard_change bad;
    memset(&bad, 0, sizeof bad);
    bad.op = NET_GUARD_SET_ON;
    bad.reserved = 1;
    KCHECK_EQ(firewall_guard_set(&bad), -EINVAL);
    /* Full at NET_GUARD_ALLOW_MAX. */
    for (uint32_t i = 1; i < NET_GUARD_ALLOW_MAX; i++)
        KCHECK_EQ(guard_set(NET_GUARD_SET_ALLOW_ADD, NET_IPV4(10, 50, i, 0), 24), 0);
    KCHECK_EQ(guard_set(NET_GUARD_SET_ALLOW_ADD, NET_IPV4(10, 51, 0, 0), 16), -ENOSPC);
    for (uint32_t i = 1; i < NET_GUARD_ALLOW_MAX; i++)
        KCHECK_EQ(guard_set(NET_GUARD_SET_ALLOW_REMOVE, NET_IPV4(10, 50, i, 0), 24), 0);
    /* Taken off: counted again. */
    KCHECK_EQ(guard_set(NET_GUARD_SET_ALLOW_REMOVE, NET_IPV4(203, 0, 113, 0), 24), 0);
    KCHECK_EQ(guard_set(NET_GUARD_SET_ALLOW_REMOVE, NET_IPV4(203, 0, 113, 0), 24), -ENOENT);
    block_by_scan(SCANNER);
    KCHECK(fwguard_blocked(SCANNER, NULL, NULL));

    /* Root's only, and never an agent's - checked before the pointer is
     * touched (0 here: an -EFAULT would mean it was). */
    struct cred old = cred_set_current(CRED_USER);
    int64_t as_user = fwguard_syscall(NET_GUARD_SET, 0, 0);
    cred_set_current(old);
    KCHECK_EQ(as_user, -EPERM);
    struct cred agent = CRED_ROOT;
    agent.agent = 7;                            /* (no agent is root: the last word) */
    old = cred_set_current(agent);
    int64_t as_agent = fwguard_syscall(NET_GUARD_SET, 0, 0);
    cred_set_current(old);
    KCHECK_EQ(as_agent, -EPERM);
    KCHECK_EQ(fwguard_syscall(NET_GUARD_SET, 0, 0), -EFAULT);    /* root: it reads */
    /* A version 2 caller (128 bytes) is told version 2. */
    KCHECK_EQ(offsetof(struct net_guard_status, flags), (size_t)NET_GUARD_STATUS_SIZE_V1);
}

KTEST(fwguard_root_switch_and_allow_list)
{
    begin();
    settings_checks(ktest_ctx);
    fwguard_flush_audit();
    end();
    firewall_test_settle(5000);
}

/* Kept in firewall.conf (version 5): written by the firewall thread, and
 * read back as at boot. */
static bool guard_in_file(bool *on, uint32_t address, uint8_t prefix)
{
    struct firewall_saved *got = kmalloc(sizeof *got);
    if (got == NULL)
        return false;
    bool found = false;
    if (firewall_store_read(FIREWALL_STORE_PATH, got) == 0 && got->problems == 0) {
        *on = got->conf.guard;
        for (size_t i = 0; i < got->conf.guard_allow_count; i++)
            found |= got->conf.guard_allow[i].address == address &&
                     got->conf.guard_allow[i].prefix == prefix;
    }
    kfree(got);
    return found;
}

KTEST(fwguard_settings_are_kept_in_firewall_conf_across_a_reload)
{
    const uint32_t net = NET_IPV4(192, 0, 2, 0);
    KCHECK_EQ(guard_set(NET_GUARD_SET_ALLOW_ADD, net, 28), 0);
    KCHECK_EQ(guard_set(NET_GUARD_SET_OFF, 0, 0), 0);
    firewall_test_settle(5000);
    bool on = true;
    KCHECK(guard_in_file(&on, net, 28));
    KCHECK(!on);
    /* Forgotten in memory (as after a restart), then the file read again:
     * back as root left it. */
    fwguard_test_reset();
    struct fwguard_config config;
    fwguard_config_get(&config);
    KCHECK(config.on && config.allow_count == 0);
    firewall_test_reload();
    bool back = false;
    for (uint32_t waited = 0; waited < 5000 && !back; waited += 10) {
        fwguard_config_get(&config);
        back = !config.on && config.allow_count == 1 && config.allow[0].address == net &&
               config.allow[0].prefix == 28;
        if (!back)
            thread_sleep_ms(10);
    }
    KCHECK(back);
    firewall_test_settle(5000);
    /* Put back: on, the list empty - in the file too. */
    KCHECK_EQ(guard_set(NET_GUARD_SET_ON, 0, 0), 0);
    KCHECK_EQ(guard_set(NET_GUARD_SET_ALLOW_REMOVE, net, 28), 0);
    firewall_test_settle(5000);
    on = false;
    KCHECK(!guard_in_file(&on, net, 28));
    KCHECK(on);
}

/* ------------------------------------------- audit, list, lifting -- */

/* Block records since `after` naming `address` (a prefix of the text);
 * *more: one of them said some were not written. */
static size_t blocked_events(uint64_t after, const char *address, bool *more)
{
    static struct security_event events[128];
    size_t n = security_events_copy(events, 128, after), found = 0;
    for (size_t i = 0; i < n; i++) {
        if (events[i].kind != SECURITY_EVENT_NETWORK_BLOCKED ||
            strstr(events[i].detail, address) == NULL)
            continue;
        found++;
        if (more != NULL && strstr(events[i].detail, "unrecorded") != NULL)
            *more = true;
    }
    return found;
}

static void audit_checks(struct ktest_context *ktest_ctx)
{
    /* Fifteen scanners in a minute: ten records, the rest counted - and
     * the next record, a minute later, says how many were not written. */
    uint64_t events = security_events_last();
    for (uint32_t i = 0; i < 15; i++)
        block_by_scan(NET_IPV4(203, 0, 113, 100) + i);
    struct net_guard_status st;
    fwguard_get_status(&st);
    KCHECK_EQ(st.blocks_started, 15u);
    KCHECK_EQ(st.scans, 15u);
    KCHECK_EQ(st.blocked_now, 15u);
    KCHECK_EQ(st.audit_suppressed, (uint64_t)(15 - FWGUARD_AUDIT_PER_MINUTE));
    /* (The inet thread may be writing them already: it was kicked.) */
    fwguard_flush_audit();
    KCHECK(WAIT_UNTIL(fwguard_test_audit_queued() == 0, 2000));
    KCHECK_EQ(blocked_events(events, "203.0.113.1", NULL), (size_t)FWGUARD_AUDIT_PER_MINUTE);

    /* The list: newest first, with the time left. The next minute's first
     * record says how many were not written. */
    uint64_t step = 60000 - clock_now % 60000;
    clock_step(step);
    events = security_events_last();
    block_by_scan(NET_IPV4(203, 0, 113, 200));
    struct net_guard_entry list[20];
    KCHECK_EQ(fwguard_list(list, 20), 16);
    KCHECK_EQ(list[0].address, NET_IPV4(203, 0, 113, 200));
    KCHECK_EQ(list[1].left_ms, FWGUARD_BLOCK_FIRST_MS - step);
    KCHECK_EQ(fwguard_list(list, 2), 16);       /* only 2 written, 16 there */
    fwguard_flush_audit();
    KCHECK(WAIT_UNTIL(fwguard_test_audit_queued() == 0, 2000));
    bool told = false;
    KCHECK_EQ(blocked_events(events, "203.0.113.200", &told), 1u);
    KCHECK(told);

    /* Lifting: root's, through the system call; the kernel's directly. */
    struct cred old = cred_set_current(CRED_USER);
    int64_t as_user = fwguard_syscall(NET_GUARD_UNBLOCK, NET_IPV4(203, 0, 113, 200), 0);
    cred_set_current(old);
    KCHECK_EQ(as_user, -EPERM);
    KCHECK_EQ(fwguard_syscall(NET_GUARD_UNBLOCK, NET_IPV4(203, 0, 113, 200), 0), 0);
    KCHECK(!fwguard_blocked(NET_IPV4(203, 0, 113, 200), NULL, NULL));
    KCHECK_EQ(fwguard_unblock(NET_IPV4(203, 0, 113, 200)), -ENOENT);
    /* Lifted means its repeats are forgotten too: a first block again. */
    block_by_scan(NET_IPV4(203, 0, 113, 200));
    KCHECK_EQ(block_length(NET_IPV4(203, 0, 113, 200)), FWGUARD_BLOCK_FIRST_MS);
    KCHECK_EQ(fwguard_unblock(0), 0);
    KCHECK_EQ(fwguard_list(list, 20), 0);
    KCHECK(!fwguard_refuses(NET_IPV4(203, 0, 113, 100)));
    KCHECK_EQ(fwguard_syscall(NET_GUARD_UNBLOCK, 1ull << 32, 0), -EINVAL);
    KCHECK_EQ(fwguard_syscall(NET_GUARD_STATUS, 0, 8), -EINVAL);
    KCHECK_EQ(fwguard_syscall(NET_GUARD_LAST + 1, 0, 0), -EINVAL);
}

KTEST(fwguard_audit_records_are_rate_limited_and_blocks_can_be_listed_and_lifted)
{
    begin();
    audit_checks(ktest_ctx);
    fwguard_flush_audit();
    end();
}

/* ------------------------------------------ NET_REPORT's version 2 -- */

/* K417: NET_REPORT carries the guard's counters (version 2), the same as
 * NET_GUARD_STATUS; a version 1 caller (560 bytes) is told version 1 and
 * gets nothing past its struct; a size between the two is version 1 too,
 * so `version` never names a field that was cut off. */
static void report_checks(struct ktest_context *ktest_ctx, struct net_report *r)
{
    for (uint32_t i = 0; i < 3; i++)
        block_by_scan(NET_IPV4(203, 0, 113, 40) + i);
    struct net_guard_status st;
    fwguard_get_status(&st);
    KCHECK_EQ(netaccess_report(r, sizeof *r), 0);
    KCHECK_EQ(r->version, 2u);
    KCHECK_EQ(r->size, (uint32_t)NET_REPORT_SIZE_V2);
    KCHECK_EQ(r->guard_blocked_now, 3u);
    KCHECK_EQ(r->guard_blocks_started, st.blocks_started);
    KCHECK_EQ(r->guard_scans, 3u);
    KCHECK_EQ(r->guard_floods, 0u);
    KCHECK_EQ(r->guard_tracked, st.tracked);
    KCHECK_EQ(r->guard_dropped_blocked, st.dropped_blocked);
    KCHECK_EQ(r->guard_dropped_limited, st.dropped_limited);
    KCHECK_EQ(r->guard_untracked, st.untracked);

    KCHECK_EQ(netaccess_report(r, NET_REPORT_SIZE_V1), 0);
    KCHECK_EQ(r->version, 1u);
    KCHECK_EQ(r->size, (uint32_t)NET_REPORT_SIZE_V1);
    KCHECK_EQ(netaccess_report(r, NET_REPORT_SIZE_V2 - 8), 0);
    KCHECK_EQ(r->version, 1u);
    KCHECK_EQ(r->size, (uint32_t)(NET_REPORT_SIZE_V2 - 8));
    KCHECK_EQ(netaccess_report(r, NET_REPORT_SIZE_V1 - 1), -EINVAL);
    /* The system call refuses a short struct before touching memory. */
    KCHECK_EQ(netaccess_syscall(NET_REPORT, 0, NET_REPORT_SIZE_V1 - 1, 0), -EINVAL);
}

KTEST(net_report_version_2_carries_the_guards_counters_and_version_1_still_works)
{
    struct net_report *r = kmalloc(sizeof *r);
    KCHECK(r != NULL);
    if (r == NULL)
        return;
    begin();
    report_checks(ktest_ctx, r);
    fwguard_unblock(0);
    fwguard_flush_audit();
    end();
    kfree(r);
}

/* ------------------------------------- kept across off and a restart -- */

KTEST_WITH_NETK(fwguard_blocks_outlive_the_network_switch_and_a_netk_restart)
{
    begin();
    block_by_scan(SCANNER);
    KCHECK(fwguard_blocked(SCANNER, NULL, NULL));
    KCHECK_EQ(netaccess_set_off(true), 0);
    KCHECK_EQ(netaccess_set_off(false), 0);
    KCHECK(fwguard_blocked(SCANNER, NULL, NULL));
    struct process *netk = net_service_process();
    KCHECK(netk != NULL);
    if (netk != NULL) {
        KCHECK_EQ(process_kill(netk), 0);
        process_put(netk);
        KCHECK(WAIT_UNTIL(!net_service_attached(), 2000));
        KCHECK(fwguard_blocked(SCANNER, NULL, NULL));
        KCHECK_EQ(net_service_test_begin(), 0);
        KCHECK(fwguard_blocked(SCANNER, NULL, NULL));
    }
    end();
}

/* ------------------------------------------------- each app's use -- */

static void tap_drop(const uint8_t *ip, size_t length)
{
    (void)ip;
    (void)length;
}

static const struct net_app_usage *usage_of(const struct net_app_usage *list, size_t n,
                                            const char *app)
{
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i].app, app) == 0)
            return &list[i];
    return NULL;
}

static void app_checks(struct ktest_context *ktest_ctx, struct sock *a, struct sock *b,
                       struct sock *c)
{
    /* Two sockets of the same app ("ktapp"), one of another: counted by
     * app, the network and loopback apart. */
    netlog_test_tag(a, "ktapp");
    netlog_test_tag(b, "ktapp");
    netlog_test_tag(c, "ktother");
    KCHECK_EQ(sock_sendto(a, "12345", 5, TEST_NET_B, 9), 5);
    KCHECK_EQ(sock_sendto(b, "123", 3, TEST_NET_B, 9), 3);
    KCHECK_EQ(sock_bind(c, INET_LOOPBACK, 0), 0);
    KCHECK_EQ(sock_sendto(a, "xy", 2, INET_LOOPBACK, c->local_port), 2);
    char buf[8];
    uint32_t from;
    uint16_t port;
    sock_setopt(c, SOCKET_OPT_RECV_TIMEOUT, 2000);
    KCHECK_EQ(sock_recvfrom(c, buf, sizeof buf, &from, &port), 2);
    struct net_app_usage list[NETLOG_APPS + 2];
    size_t n = netlog_app_usage(list, NETLOG_APPS + 2);
    const struct net_app_usage *u = usage_of(list, n, "ktapp");
    KCHECK(u != NULL);
    KCHECK_EQ(u->bytes_out, 8u);
    KCHECK_EQ(u->local_out, 2u);
    KCHECK_EQ(u->bytes_in, 0u);
    KCHECK_EQ(u->flags, 0u);
    const struct net_app_usage *o = usage_of(list, n, "ktother");
    KCHECK(o != NULL);
    KCHECK_EQ(o->local_in, 2u);
    KCHECK_EQ(o->bytes_in + o->bytes_out + o->local_out, 0u);

    /* The cap: checked before each send; the kernel's own sockets are
     * never capped. Below 4096, or a nonsense name: refused. */
    netlog_test_clock(T0);
    KCHECK_EQ(netlog_app_cap("ktapp", 100), -EINVAL);
    KCHECK_EQ(netlog_app_cap("bad/name", 10000), -EINVAL);
    KCHECK_EQ(netlog_app_cap("", 10000), -EINVAL);
    KCHECK_EQ(netlog_app_cap("never-seen", 0), -ENOENT);
    KCHECK_EQ(netlog_app_cap("ktapp", NET_APP_CAP_MIN), 0);
    KCHECK_EQ(netlog_may_send(a, TEST_NET_B), 0);
    static char big[1400];
    uint64_t sent = 0;
    while (sent < NET_APP_CAP_MIN) {
        KCHECK_EQ(sock_sendto(a, big, sizeof big, TEST_NET_B, 9), (long)sizeof big);
        sent += sizeof big;
    }
    uint64_t events = security_events_last();
    KCHECK_EQ(netlog_may_send(a, TEST_NET_B), -EDQUOT);
    KCHECK_EQ(netlog_may_send(b, TEST_NET_B), -EDQUOT);        /* the app, not the socket */
    KCHECK_EQ(netlog_may_send(a, INET_LOOPBACK), 0);           /* loopback: never */
    KCHECK_EQ(netlog_may_send(c, TEST_NET_B), 0);              /* another app */
    KCHECK_EQ(security_events_last() - events, 1u);            /* once an hour */
    n = netlog_app_usage(list, NETLOG_APPS + 2);
    u = usage_of(list, n, "ktapp");
    KCHECK(u != NULL);
    KCHECK_EQ(u->flags, NET_APP_CAPPED | NET_APP_OVER_CAP);
    KCHECK_EQ(u->cap_bytes, NET_APP_CAP_MIN);
    KCHECK_EQ(u->hour_used, sent);
    KCHECK_EQ(u->hour_left_ms, NET_APP_HOUR_MS);
    KCHECK_EQ(u->sends_refused, 2u);
    /* Receiving goes on (never dropped), and is counted. */
    netlog_count_in(a, 100, TEST_NET_B);
    /* The hour starts over: allowed again. */
    netlog_test_clock(T0 + NET_APP_HOUR_MS);
    KCHECK_EQ(netlog_may_send(a, TEST_NET_B), 0);
    n = netlog_app_usage(list, NETLOG_APPS + 2);
    u = usage_of(list, n, "ktapp");
    KCHECK(u != NULL);
    KCHECK_EQ(u->hour_used, 0u);
    KCHECK_EQ(u->bytes_in, 100u);
    KCHECK_EQ(u->flags, NET_APP_CAPPED);
    /* Taken away. */
    KCHECK_EQ(netlog_app_cap("ktapp", 0), 0);
    n = netlog_app_usage(list, NETLOG_APPS + 2);
    u = usage_of(list, n, "ktapp");
    KCHECK(u != NULL);
    KCHECK_EQ(u->flags, 0u);
    /* The system's programs have an entry of their own, by its name. */
    KCHECK_EQ(netlog_app_cap(NET_APP_SYSTEM_NAME, 1000000), 0);
    KCHECK_EQ(netlog_app_cap(NET_APP_SYSTEM_NAME, 0), 0);
}

KTEST(app_bytes_are_counted_per_app_and_the_cap_stops_sends)
{
    netlog_test_apps_reset();
    ip_set_test_tap(tap_drop, 1500);
    struct sock *a = NULL, *b = NULL, *c = NULL;
    bool ready = sock_create(SOCKET_DATAGRAM, &a) == 0 &&
                 sock_create(SOCKET_DATAGRAM, &b) == 0 &&
                 sock_create(SOCKET_DATAGRAM, &c) == 0;
    KCHECK(ready);
    if (ready)
        app_checks(ktest_ctx, a, b, c);
    if (a != NULL)
        sock_close(a);
    if (b != NULL)
        sock_close(b);
    if (c != NULL)
        sock_close(c);
    ip_set_test_tap(NULL, 0);
    netlog_test_clock(0);
    netlog_test_apps_reset();
}

/* ------------------------------------- the guard in `firewall explain` -- */

/* G7b's two halves joined: an address the guard blocked is explained as
 * the guard's block (before any rule, even an allow rule for it), and
 * once root lifts it the rules answer again. */
KTEST(fwguard_block_is_what_firewall_explain_names)
{
    begin();
    const uint32_t scanner = NET_IPV4(198, 51, 100, 77);
    block_by_scan(scanner);
    KCHECK(fwguard_blocked(scanner, NULL, NULL));
    struct net_fw_explain *e = kzalloc(sizeof *e);
    KCHECK(e != NULL);
    if (e != NULL) {
        e->direction = NET_FW_IN;
        e->protocol = NET_FW_PROTO_TCP;
        e->port = 22;
        e->peer = scanner;
        KCHECK_EQ(firewall_explain(e), 0);
        KCHECK_EQ(e->verdict, NET_FW_VERDICT_BLOCK);
        KCHECK_EQ(e->reason, NET_FW_REASON_GUARD);
        KCHECK_EQ(e->rule_id, 0);
        KCHECK(strstr(e->text, "port scan") != NULL);
        KCHECK(strstr(e->text, "net unblock 198.51.100.77") != NULL);
        /* A reply to our own traffic is not the guard's business. */
        e->flags = NET_FW_EXPLAIN_REPLY;
        KCHECK_EQ(firewall_explain(e), 0);
        KCHECK(e->reason != NET_FW_REASON_GUARD);
        e->flags = 0;
        KCHECK_EQ(fwguard_unblock(scanner), 0);
        KCHECK_EQ(firewall_explain(e), 0);
        KCHECK(e->reason != NET_FW_REASON_GUARD);
        kfree(e);
    }
    end();
}

/* "Another network" (which forgets the guard's blocks) is by identity: a
 * different gateway MAC or Wi-Fi name; the same network whose name is
 * learned a moment later is not another one. */
KTEST(firewall_another_network_is_told_by_gateway_and_name)
{
    struct net_fw_network a[1], b[1];
    memset(a, 0, sizeof a);
    a[0].gateway_mac[5] = 0x11;
    a[0].ssid_len = 4;
    memcpy(a[0].ssid, "home", 4);
    memcpy(b, a, sizeof b);
    KCHECK(firewall_test_same_networks(a, 1, b, 1));
    b[0].flags = NET_FW_NETWORK_UNKNOWN;            /* name not learned yet */
    b[0].ssid_len = 0;
    KCHECK(firewall_test_same_networks(a, 1, b, 1));
    memcpy(b, a, sizeof b);
    memcpy(b[0].ssid, "cafe", 4);                  /* another Wi-Fi name */
    KCHECK(!firewall_test_same_networks(a, 1, b, 1));
    memcpy(b, a, sizeof b);
    b[0].gateway_mac[5] = 0x12;                    /* another router */
    KCHECK(!firewall_test_same_networks(a, 1, b, 1));
    KCHECK(!firewall_test_same_networks(a, 1, b, 0));
}

/* K422: "another network" is per adapter. A source the guard blocked
 * remembers the adapter it came in on; when that adapter is on another
 * network its block is forgotten, and the blocks of what came in on the
 * other adapter stay. The same network again, or an adapter away for a
 * while and back on the same network, forgets nothing. */
static void block_on(uint32_t adapter, uint32_t source)
{
    for (uint16_t p = 0; p < FWGUARD_SCAN_PORTS; p++)
        fwguard_udp(adapter, source, ME, (uint16_t)(4000 + p), false);
}

KTEST(firewall_a_network_change_on_one_adapter_leaves_the_others_guard_blocks)
{
    begin();
    static const uint8_t both[2] = { 0, 1 };
    struct net_fw_network n[2];
    memset(n, 0, sizeof n);
    n[0].gateway_mac[0] = n[1].gateway_mac[0] = 0x02;
    n[0].gateway_mac[5] = 0x41;
    n[1].gateway_mac[5] = 0x42;
    firewall_test_networks(n, both, 2);
    block_on(0, SCANNER);
    block_on(1, CLIENT);
    KCHECK(fwguard_blocked(SCANNER, NULL, NULL));
    KCHECK(fwguard_blocked(CLIENT, NULL, NULL));
    /* The same networks looked at again: nothing forgotten. */
    firewall_test_networks(n, both, 2);
    KCHECK(fwguard_blocked(SCANNER, NULL, NULL));
    KCHECK(fwguard_blocked(CLIENT, NULL, NULL));
    /* Adapter 0 on another network: what came in on it is forgotten;
     * adapter 1's block stays. */
    n[0].gateway_mac[5] = 0x51;
    firewall_test_networks(n, both, 2);
    KCHECK(!fwguard_blocked(SCANNER, NULL, NULL));
    KCHECK(fwguard_blocked(CLIENT, NULL, NULL));
    /* Adapter 1 without a network a while, then back on the same one:
     * still blocked. */
    firewall_test_networks(n, both, 1);
    KCHECK(fwguard_blocked(CLIENT, NULL, NULL));
    firewall_test_networks(n, both, 2);
    KCHECK(fwguard_blocked(CLIENT, NULL, NULL));
    /* Now adapter 1 moves: forgotten too. */
    n[1].gateway_mac[5] = 0x52;
    firewall_test_networks(n, both, 2);
    KCHECK(!fwguard_blocked(CLIENT, NULL, NULL));
    /* A source seen on no known adapter (loopback, a test's packet) is
     * left to its block's own end: no adapter's move forgets it. */
    block_on(FIREWALL_ADAPTER_UNKNOWN, SCANNER);
    n[0].gateway_mac[5] = 0x61;
    firewall_test_networks(n, both, 2);
    KCHECK(fwguard_blocked(SCANNER, NULL, NULL));
    firewall_test_network(NULL);
    end();
}
