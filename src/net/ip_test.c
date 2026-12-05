/*
 * ip_test.c - the IPv4 layer: checksums, fragment reassembly (in order,
 * out of order, repeated, overlapping, too big, timed out, too many at
 * once), UDP delivery and "port unreachable", and garbage packets.
 *
 * Packets are made here and fed to ip_input_packet() - the receive path
 * of the loopback interface and the test tap - so no network is needed.
 * What the stack sends to the documentation networks is caught by the
 * test tap (see tcp_test.c for the idea).
 */
#include "test/ktest.h"
#include "net/inet.h"
#include "net/net.h"
#include "net/firewall.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

#define ME      TEST_NET_A
#define PEER    TEST_NET_B

static struct spinlock tap_lock = SPINLOCK_INIT("ip test tap");
static uint8_t last_sent[128];
static size_t sent_count;

static void tap(const uint8_t *ip, size_t length)
{
    uint64_t flags = spin_lock_irqsave(&tap_lock);
    memcpy(last_sent, ip, length < sizeof last_sent ? length : sizeof last_sent);
    sent_count++;
    spin_unlock_irqrestore(&tap_lock, flags);
}

static size_t sent(void)
{
    return __atomic_load_n(&sent_count, __ATOMIC_RELAXED);
}

/* An IPv4 header: `length` total bytes, fragment `offset` (bytes), MF. */
static void header(uint8_t *p, size_t length, uint16_t id, size_t offset, bool more,
                   uint8_t protocol, uint32_t source, uint32_t destination)
{
    memset(p, 0, IP_HEADER);
    p[0] = 0x45;
    put_be16(p + 2, (uint16_t)length);
    put_be16(p + 4, id);
    put_be16(p + 6, (uint16_t)((more ? 0x2000 : 0) | (offset / 8)));
    p[8] = 64;
    p[9] = protocol;
    put_be32(p + 12, source);
    put_be32(p + 16, destination);
    put_be16(p + 10, net_checksum(p, IP_HEADER));
}

/* A fragment of `data` (bytes offset..offset+size) as one packet. */
static uint8_t *fragment(uint16_t id, const uint8_t *data, size_t offset, size_t size, bool more,
                         size_t *length)
{
    *length = IP_HEADER + size;
    uint8_t *p = kmalloc(*length);
    header(p, *length, id, offset, more, IP_PROTO_UDP, PEER, ME);
    memcpy(p + IP_HEADER, data + offset, size);
    return p;
}

/* Feed one fragment to the reassembler; the whole datagram if complete. */
static uint8_t *feed(uint16_t id, const uint8_t *data, size_t offset, size_t size, bool more,
                     uint64_t now, size_t *whole_length)
{
    size_t length;
    uint8_t *p = fragment(id, data, offset, size, more, &length);
    uint8_t *whole = ip_reassemble(p, length, now, whole_length);
    kfree(p);
    return whole;
}

/* The time a piece arrives: the real uptime. The network thread runs
 * ip_reassembly_expire(real uptime) on another CPU whenever it likes, so
 * a piece stamped "0" looks minutes old to it and its half-built
 * datagram can vanish between two pieces of a test (K85). */
static uint64_t now_ms(void)
{
    return timer_uptime_ms();
}

static uint8_t data[4000];

static void fill(void)
{
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(i * 13 + 5);
}

/* ---------------------------------------------------------- the tests -- */

KTEST(inet_checksum_includes_the_pseudo_header)
{
    /* A UDP datagram 10.0.0.1:1000 -> 10.0.0.2:53 with "abc". */
    uint8_t udp[11] = { 0x03, 0xE8, 0x00, 0x35, 0x00, 0x0B, 0, 0, 'a', 'b', 'c' };
    uint16_t sum = inet_checksum(NET_IPV4(10, 0, 0, 1), NET_IPV4(10, 0, 0, 2), IP_PROTO_UDP,
                                 udp, sizeof udp);
    /* By hand: 0a00+0001+0a00+0002+0011+000b + 03e8+0035+000b+6162+6300. */
    uint32_t s = 0x0a00 + 0x0001 + 0x0a00 + 0x0002 + 0x0011 + 0x000b +
                 0x03e8 + 0x0035 + 0x000b + 0x6162 + 0x6300;
    while (s >> 16)
        s = (s & 0xFFFF) + (s >> 16);
    KCHECK_EQ(sum, (uint16_t)~s);
    put_be16(udp + 6, sum);
    KCHECK_EQ(inet_checksum(NET_IPV4(10, 0, 0, 1), NET_IPV4(10, 0, 0, 2), IP_PROTO_UDP, udp,
                            sizeof udp), 0);
    /* Any other address breaks it: the pseudo header is in the sum. */
    KCHECK(inet_checksum(NET_IPV4(10, 0, 0, 3), NET_IPV4(10, 0, 0, 2), IP_PROTO_UDP, udp,
                         sizeof udp) != 0);
}

KTEST(ip_reassembles_fragments_in_any_order)
{
    fill();
    ip_reassembly_flush();
    size_t length;
    /* In order: 3 pieces. */
    KCHECK(feed(1, data, 0, 1480, true, now_ms(), &length) == NULL);
    KCHECK(feed(1, data, 1480, 1480, true, now_ms(), &length) == NULL);
    uint8_t *whole = feed(1, data, 2960, 1000, false, now_ms(), &length);
    KCHECK(whole != NULL);
    KCHECK_EQ(length, IP_HEADER + 3960);
    KCHECK_EQ(be16(whole + 6), 0);              /* no fragment fields left */
    KCHECK_EQ(net_checksum(whole, IP_HEADER), 0);
    KCHECK_EQ(memcmp(whole + IP_HEADER, data, 3960), 0);
    kfree(whole);
    KCHECK_EQ(ip_reassembly_pending(), 0);
    /* Backwards, with an identical repeat in the middle (harmless). */
    KCHECK(feed(2, data, 2960, 1000, false, now_ms(), &length) == NULL);
    KCHECK(feed(2, data, 1480, 1480, true, now_ms(), &length) == NULL);
    KCHECK(feed(2, data, 1480, 1480, true, now_ms(), &length) == NULL);
    whole = feed(2, data, 0, 1480, true, now_ms(), &length);
    KCHECK(whole != NULL);
    KCHECK_EQ(memcmp(whole + IP_HEADER, data, 3960), 0);
    kfree(whole);
    /* Two datagrams interleaved, told apart by their ID. */
    KCHECK(feed(3, data, 0, 8, true, now_ms(), &length) == NULL);
    KCHECK(feed(4, data, 8, 8, false, now_ms(), &length) == NULL);
    whole = feed(4, data, 0, 8, true, now_ms(), &length);
    KCHECK(whole != NULL);
    kfree(whole);
    whole = feed(3, data, 8, 16, false, now_ms(), &length);
    KCHECK(whole != NULL);
    KCHECK_EQ(length, IP_HEADER + 24);
    kfree(whole);
    KCHECK_EQ(ip_reassembly_pending(), 0);
}

KTEST(ip_reassembly_refuses_overlaps_and_impossible_pieces)
{
    fill();
    ip_reassembly_flush();
    size_t length;
    struct ip_stats before, after;
    ip_get_stats(&before);
    /* A repeat that says something different: the datagram is dropped
     * (RFC 5722 - overlaps are how filters get fooled). */
    static uint8_t other[4000];
    memcpy(other, data, sizeof other);
    other[100] ^= 1;
    KCHECK(feed(10, data, 0, 800, true, now_ms(), &length) == NULL);
    KCHECK(feed(10, other, 0, 800, true, now_ms(), &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 0);
    /* A partial overlap. */
    KCHECK(feed(11, data, 0, 800, true, now_ms(), &length) == NULL);
    KCHECK(feed(11, data, 400, 800, false, now_ms(), &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 0);
    /* Two different ends. */
    KCHECK(feed(12, data, 800, 100, false, now_ms(), &length) == NULL);
    KCHECK(feed(12, data, 800, 200, false, now_ms(), &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 0);
    /* Data after the end. */
    KCHECK(feed(13, data, 1600, 800, true, now_ms(), &length) == NULL);
    KCHECK(feed(13, data, 0, 800, false, now_ms(), &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 0);
    /* A middle piece that isn't whole 8-byte blocks: ignored. */
    KCHECK(feed(14, data, 0, 801, true, now_ms(), &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 0);
    /* Reaching past 65535 bytes (the "ping of death"): ignored. */
    size_t plength;
    uint8_t *p = fragment(15, data, 0, 600, false, &plength);
    put_be16(p + 6, (uint16_t)(65000 / 8));
    put_be16(p + 10, 0);
    put_be16(p + 10, net_checksum(p, IP_HEADER));
    KCHECK(ip_reassemble(p, plength, now_ms(), &length) == NULL);
    kfree(p);
    KCHECK_EQ(ip_reassembly_pending(), 0);
    /* A total length bigger than what arrived. */
    p = fragment(16, data, 0, 600, true, &plength);
    KCHECK(ip_reassemble(p, plength - 1, now_ms(), &length) == NULL);
    kfree(p);
    ip_get_stats(&after);
    KCHECK(after.reassembly_failed >= before.reassembly_failed + 4);
}

KTEST(ip_reassembly_is_bounded_and_times_out)
{
    fill();
    ip_reassembly_flush();
    size_t length;
    /* Times near the real clock, never ahead of it: the network thread
     * expires slots by the real uptime every 100 ms, so a made-up time
     * like "20 ms" would look minutes old to it (K85). */
    uint64_t base = timer_uptime_ms() - 50;
    /* More half-done datagrams than slots: the oldest goes, the rest stay. */
    for (uint16_t id = 20; id < 20 + IP_REASSEMBLY_SLOTS + 1; id++)
        KCHECK(feed(id, data, 0, 8, true, base + (id - 20), &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), IP_REASSEMBLY_SLOTS);
    /* The oldest (20) was thrown away: its last piece completes nothing... */
    KCHECK(feed(20, data, 8, 8, false, base + 40, &length) == NULL);
    /* ...while the newest (24) still completes. */
    uint8_t *whole = feed(20 + IP_REASSEMBLY_SLOTS, data, 8, 8, false, base + 40, &length);
    KCHECK(whole != NULL);
    kfree(whole);
    /* Unfinished ones are forgotten after the timeout, not before. */
    ip_reassembly_flush();
    KCHECK(feed(30, data, 0, 8, true, base, &length) == NULL);
    ip_reassembly_expire(base + IP_REASSEMBLY_TIMEOUT - 1);
    KCHECK_EQ(ip_reassembly_pending(), 1);
    ip_reassembly_expire(base + IP_REASSEMBLY_TIMEOUT);
    KCHECK_EQ(ip_reassembly_pending(), 0);
    KCHECK(feed(30, data, 8, 8, false, base + IP_REASSEMBLY_TIMEOUT, &length) == NULL);
    ip_reassembly_flush();
}

KTEST(udp_fragmented_datagram_reaches_its_socket)
{
    fill();
    ip_reassembly_flush();
    ip_set_test_tap(tap, 1500);
    /* The pretend peer is "the network": its datagrams need a rule (and
     * the closed port 7002 too, or the firewall drops them silently). */
    firewall_allow_temporary(FIREWALL_UDP, 7001, 7002);
    struct sock *s;
    KCHECK_EQ(sock_create(SOCKET_DATAGRAM, &s), 0);
    KCHECK_EQ(sock_bind(s, 0, 7001), 0);
    sock_setopt(s, SOCKET_OPT_NONBLOCK, 1);
    /* A 3000-byte UDP datagram from PEER:4444 in three pieces. */
    static uint8_t udp[3008];
    put_be16(udp, 4444);
    put_be16(udp + 2, 7001);
    put_be16(udp + 4, sizeof udp);
    memcpy(udp + 8, data, 3000);
    put_be16(udp + 6, 0);
    put_be16(udp + 6, inet_checksum(PEER, ME, IP_PROTO_UDP, udp, sizeof udp));
    size_t length;
    uint8_t *p;
    size_t pieces[][2] = { { 1480, 1528 }, { 0, 1480 }, { 2960, 48 } };
    for (int i = 0; i < 3; i++) {
        p = fragment(77, udp, pieces[i][0], pieces[i][1], i != 2, &length);
        ip_input_packet(p, length);
        kfree(p);
    }
    static uint8_t got[3100];
    uint32_t from;
    uint16_t port;
    KCHECK_EQ(sock_recvfrom(s, got, sizeof got, &from, &port), 3000);
    KCHECK_EQ(memcmp(got, data, 3000), 0);
    KCHECK_EQ(from, PEER);
    KCHECK_EQ(port, 4444);
    /* A bad checksum: dropped. */
    udp[100] ^= 0xFF;
    p = kmalloc(IP_HEADER + 200);
    header(p, IP_HEADER + 200, 78, 0, false, IP_PROTO_UDP, PEER, ME);
    memcpy(p + IP_HEADER, udp, 200);
    put_be16(p + IP_HEADER + 4, 200);
    ip_input_packet(p, IP_HEADER + 200);
    KCHECK_EQ(sock_recv(s, got, sizeof got), -EAGAIN);
    /* To a port where nobody listens: ICMP "port unreachable" back
     * (after a second, so the rate limit has room again). */
    thread_sleep_ms(1000);
    size_t before = sent();
    uint8_t closed[IP_HEADER + 12];
    header(closed, sizeof closed, 79, 0, false, IP_PROTO_UDP, PEER, ME);
    uint8_t *u = closed + IP_HEADER;
    put_be16(u, 4444);
    put_be16(u + 2, 7002);
    put_be16(u + 4, 12);
    put_be16(u + 6, 0);                         /* no checksum: allowed */
    memcpy(u + 8, "ping", 4);
    ip_input_packet(closed, sizeof closed);
    KCHECK(sent() > before);
    KCHECK_EQ(last_sent[9], 1);                 /* ICMP */
    KCHECK_EQ(be32(last_sent + 16), PEER);
    KCHECK_EQ(last_sent[IP_HEADER], 3);         /* destination unreachable */
    KCHECK_EQ(last_sent[IP_HEADER + 1], 3);     /* port */
    KCHECK_EQ(memcmp(last_sent + IP_HEADER + 8, closed, IP_HEADER + 8), 0);
    kfree(p);
    sock_close(s);
    firewall_remove_temporary(FIREWALL_UDP, 7001, 7002);
    ip_set_test_tap(NULL, 0);
}

/* Random and half-random packets into the IP receive path: nothing may
 * crash, hang or leak (the heap is checked after all tests). */
KTEST(ip_survives_garbage_packets)
{
    ip_set_test_tap(tap, 1500);
    ip_reassembly_flush();
    firewall_allow_temporary(FIREWALL_UDP, 7003, 7003);
    firewall_allow_temporary(FIREWALL_TCP, 7004, 7004);
    struct sock *u, *t;
    KCHECK_EQ(sock_create(SOCKET_DATAGRAM, &u), 0);
    KCHECK_EQ(sock_bind(u, 0, 7003), 0);
    KCHECK_EQ(sock_create(SOCKET_STREAM, &t), 0);
    KCHECK_EQ(sock_bind(t, 0, 7004), 0);
    KCHECK_EQ(sock_listen(t, 4), 0);
    uint64_t r = 0x123456789ull;
    static uint8_t p[1600];
    for (int i = 0; i < 30000; i++) {
        r ^= r << 13; r ^= r >> 7; r ^= r << 17;
        size_t length = r % sizeof p;
        for (size_t j = 0; j < length; j++) {
            r ^= r << 13; r ^= r >> 7; r ^= r << 17;
            p[j] = (uint8_t)r;
        }
        if (i % 3 != 0 && length >= IP_HEADER) {
            /* A valid header around garbage, so the bytes get to UDP,
             * TCP, ICMP and reassembly. */
            static const uint8_t protocols[] = { IP_PROTO_UDP, IP_PROTO_TCP, 1 };
            bool frag = i % 5 == 0;
            header(p, length, (uint16_t)(r & 7), frag ? (r >> 8) % 64 * 8 : 0,
                   frag && (r & 0x100), protocols[(r >> 16) % 3], PEER, ME);
            if (length >= IP_HEADER + 4 && i % 2 == 0)
                put_be16(p + IP_HEADER + 2, (r >> 20) & 1 ? 7003 : 7004);
        }
        ip_input_packet(p, length);
    }
    sock_close(u);
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    tcp_abort(t, 0);
    spin_unlock_irqrestore(&inet_lock, flags);
    sock_close(t);
    ip_reassembly_flush();
    firewall_remove_temporary(FIREWALL_UDP, 7003, 7003);
    firewall_remove_temporary(FIREWALL_TCP, 7004, 7004);
    ip_set_test_tap(NULL, 0);
    thread_sleep_ms(5);
}
