/*
 * ip_test.c - the IPv4 layer: checksums, fragment reassembly (in order,
 * out of order, repeated, overlapping, too big, timed out, too many at
 * once), UDP delivery and "port unreachable", and garbage packets.
 *
 * Packets are made here and fed to ip_input_packet() - the receive path
 * of the loopback interface and the test tap - so no network is needed.
 * The checks only a frame from the wire gets (who may send: 0.0.0.0 only
 * for a DHCP answer, G7) go through ip_receive() on an adapter of the
 * tests' own that is never registered. G7 also added: a first piece with
 * options refuses its datagram; a 64 KiB datagram from 45 pieces, last
 * first, comes out whole in the reassembly's own buffer.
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

/* The same from sender `source`. */
static uint8_t *feed_from(uint32_t source, uint16_t id, const uint8_t *data, size_t offset,
                          size_t size, bool more, uint64_t now, size_t *whole_length)
{
    size_t length = IP_HEADER + size;
    uint8_t *p = kmalloc(length);
    if (p == NULL)
        return NULL;
    header(p, length, id, offset, more, IP_PROTO_UDP, source, ME);
    memcpy(p + IP_HEADER, data + offset, size);
    uint8_t *whole = ip_reassemble(p, length, now, whole_length);
    kfree(p);
    return whole;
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

/* K1062: SipHash-2-4, the IP IDs' keyed hash, against the paper's own
 * test vectors (key 00..0f, message 00..len-1). */
KTEST(ip_id_hash_is_siphash_2_4)
{
    uint8_t key[16], message[16];
    for (int i = 0; i < 16; i++)
        key[i] = message[i] = (uint8_t)i;
    KCHECK_EQ(ip_siphash24(key, message, 0), 0x726fdb47dd0e0e31ull);
    KCHECK_EQ(ip_siphash24(key, message, 8), 0x93f5f5799a932462ull);
    KCHECK_EQ(ip_siphash24(key, message, 15), 0xa129ca6149be45e5ull);
}

/* The ID of one UDP packet we send from ME to `to` (the tap has it). */
static bool id_sent_to(uint32_t to, uint16_t *id)
{
    uint8_t payload[8] = { 0 };
    size_t before = sent();
    if (ip_send(ME, to, IP_PROTO_UDP, payload, sizeof payload) != 0 || sent() != before + 1)
        return false;
    uint64_t flags = spin_lock_irqsave(&tap_lock);
    *id = be16(last_sent + 4);
    spin_unlock_irqrestore(&tap_lock, flags);
    return true;
}

/* K1062: what we send to one machine must not show in the IDs another
 * sees. Before, one counter for the whole machine: A's next ID was its
 * last plus every packet sent to anyone meanwhile. Now A's go up by one
 * per packet to A, whatever went to B. (A and B share a counter with
 * chance 1/2048: two different Bs are tried, and one must leave A's
 * sequence alone - a global counter fails both.) */
KTEST(ip_ids_to_two_destinations_tell_nothing_of_each_other)
{
    ip_set_test_tap(tap, 1500);
    const uint32_t a = PEER;
    const uint32_t others[2] = { NET_IPV4(192, 0, 2, 77), NET_IPV4(198, 51, 100, 99) };
    bool untouched = false;
    for (int round = 0; round < 2; round++) {
        uint16_t a1, a2, b[5];
        KCHECK(id_sent_to(a, &a1));
        for (int i = 0; i < 5; i++)
            KCHECK(id_sent_to(others[round], &b[i]));
        KCHECK(id_sent_to(a, &a2));
        /* B's own run is one by one (unique while fragments live). */
        for (int i = 1; i < 5; i++)
            KCHECK_EQ((uint16_t)(b[i] - b[i - 1]), 1);
        untouched |= (uint16_t)(a2 - a1) == 1;
    }
    KCHECK(untouched);
    ip_set_test_tap(NULL, 0);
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
    /* More half-done datagrams than slots, each from a sender of its own:
     * the oldest goes, the rest stay. */
    for (uint16_t id = 20; id < 20 + IP_REASSEMBLY_SLOTS + 1; id++)
        KCHECK(feed_from(PEER + id, id, data, 0, 8, true, base + (id - 20), &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), IP_REASSEMBLY_SLOTS);
    /* The oldest (20) was thrown away: its last piece completes nothing... */
    KCHECK(feed_from(PEER + 20, 20, data, 8, 8, false, base + 40, &length) == NULL);
    /* ...while the newest still completes. */
    uint8_t *whole = feed_from(PEER + 20 + IP_REASSEMBLY_SLOTS, 20 + IP_REASSEMBLY_SLOTS, data,
                               8, 8, false, base + 40, &length);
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

/* --------------------------------------------- who may send (G7) -- */

static int zero_discard(struct netdev *dev, const void *frame, size_t length)
{
    (void)dev;
    (void)frame;
    (void)length;
    return 0;
}

static const struct netdev_ops zero_ops = { .transmit = zero_discard };
static struct netdev zero_dev = {
    .name = "IP test adapter", .driver = "iptest", .ifname = "ipt0",
    .mac = { 0x02, 0x00, 0x00, 0x1B, 0x00, 0x01 }, .ops = &zero_ops,
};

/* A frame from `source` to `destination`: UDP from port `from` to `to`
 * (protocol UDP) or 8 bytes of anything else. The UDP length field says
 * 0, so a datagram ip.c lets through goes no further than net.c's own
 * check: nothing reaches netk. Was it dropped by ip_receive? */
static bool dropped(uint32_t source, uint32_t destination, uint8_t protocol, uint16_t from,
                    uint16_t to, bool fragment)
{
    static uint8_t frame[ETH_HEADER + IP_HEADER + 16];
    memset(frame, 0, sizeof frame);
    memcpy(frame, zero_dev.mac, ETH_ALEN);
    put_be16(frame + 12, ETHERTYPE_IPV4);
    uint8_t *ip = frame + ETH_HEADER;
    header(ip, IP_HEADER + 16, 9, 0, fragment, protocol, source, destination);
    put_be16(ip + IP_HEADER, from);
    put_be16(ip + IP_HEADER + 2, to);
    uint64_t before = __atomic_load_n(&zero_dev.rx_dropped, __ATOMIC_RELAXED);
    ip_receive(&zero_dev, frame, sizeof frame);
    ip_reassembly_flush();                      /* (a fragment would wait) */
    return __atomic_load_n(&zero_dev.rx_dropped, __ATOMIC_RELAXED) == before + 1;
}

KTEST(ip_refuses_source_zero_but_for_a_dhcp_answer)
{
    struct ip_stats before, after;
    ip_get_stats(&before);
    /* With an address: 0.0.0.0 is nobody, whatever it sends. */
    zero_dev.ip = (struct netdev_ipv4){ .address = NET_IPV4(10, 97, 0, 1),
                                        .netmask = NET_IPV4(255, 255, 255, 0) };
    uint32_t me = zero_dev.ip.address;
    bool to_us_udp = dropped(0, me, IP_PROTO_UDP, 68, 67, false);
    bool to_us_dhcp_ports = dropped(0, me, IP_PROTO_UDP, 67, 68, false);
    bool to_us_tcp = dropped(0, me, IP_PROTO_TCP, 1000, 80, false);
    bool to_us_icmp = dropped(0, me, IP_PROTO_ICMP, 0x0800, 0, false);
    bool broadcast = dropped(0, IPV4_BROADCAST, IP_PROTO_UDP, 68, 67, false);
    /* A real sender gets through (to a protocol nobody speaks). */
    bool real = !dropped(NET_IPV4(10, 97, 0, 2), me, 253, 0, 0, false);
    /* Without an address: only UDP 67 -> 68, the server's answer. */
    zero_dev.ip = (struct netdev_ipv4){ 0 };
    bool answer = !dropped(0, IPV4_BROADCAST, IP_PROTO_UDP, 67, 68, false);
    bool answer_to_offer = !dropped(0, NET_IPV4(10, 97, 0, 50), IP_PROTO_UDP, 67, 68, false);
    bool wrong_port = dropped(0, IPV4_BROADCAST, IP_PROTO_UDP, 67, 69, false);
    bool from_client = dropped(0, IPV4_BROADCAST, IP_PROTO_UDP, 68, 67, false);
    bool not_udp = dropped(0, IPV4_BROADCAST, IP_PROTO_TCP, 67, 68, false);
    bool in_pieces = dropped(0, IPV4_BROADCAST, IP_PROTO_UDP, 67, 68, true);
    ip_get_stats(&after);
    KCHECK(to_us_udp);
    KCHECK(to_us_dhcp_ports);
    KCHECK(to_us_tcp);
    KCHECK(to_us_icmp);
    KCHECK(broadcast);
    KCHECK(real);
    KCHECK(answer);
    KCHECK(answer_to_offer);
    KCHECK(wrong_port);
    KCHECK(from_client);
    KCHECK(not_udp);
    KCHECK(in_pieces);
    KCHECK(after.zero_source >= before.zero_source + 9);
}

/* --------------------------------------------- reassembly (G7) -- */

/* A piece whose header carries 4 bytes of options (four NOPs). */
static uint8_t *fragment_with_options(uint16_t id, size_t offset, size_t size, bool more,
                                      size_t *length)
{
    *length = IP_HEADER + 4 + size;
    uint8_t *p = kmalloc(*length);
    if (p == NULL)
        return NULL;
    header(p, *length, id, offset, more, IP_PROTO_UDP, PEER, ME);
    p[0] = 0x46;
    memset(p + IP_HEADER, 1, 4);                /* NOP, NOP, NOP, NOP */
    put_be16(p + 10, 0);
    put_be16(p + 10, net_checksum(p, IP_HEADER + 4));
    memcpy(p + IP_HEADER + 4, data + offset, size);
    return p;
}

KTEST(ip_reassembly_refuses_a_first_piece_with_options)
{
    fill();
    ip_reassembly_flush();
    struct ip_stats before, after;
    ip_get_stats(&before);
    size_t length, plength;
    /* The first piece last: the pieces before it go with it. */
    KCHECK(feed(40, data, 800, 200, false, now_ms(), &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 1);
    uint8_t *p = fragment_with_options(40, 0, 800, true, &plength);
    KCHECK(p != NULL);
    uint8_t *whole = ip_reassemble(p, plength, now_ms(), &length);
    kfree(p);
    KCHECK(whole == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 0);
    /* The first piece first: nothing is kept for it. */
    p = fragment_with_options(41, 0, 800, true, &plength);
    KCHECK(p != NULL);
    whole = ip_reassemble(p, plength, now_ms(), &length);
    kfree(p);
    KCHECK(whole == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 0);
    ip_get_stats(&after);
    KCHECK(after.reassembly_options >= before.reassembly_options + 2);
    /* Options on a later piece don't matter (its header is not used):
     * the datagram comes out whole, with the first piece's plain header. */
    KCHECK(feed(42, data, 0, 800, true, now_ms(), &length) == NULL);
    p = fragment_with_options(42, 800, 200, false, &plength);
    KCHECK(p != NULL);
    whole = ip_reassemble(p, plength, now_ms(), &length);
    kfree(p);
    KCHECK(whole != NULL);
    KCHECK_EQ(length, IP_HEADER + 1000);
    KCHECK_EQ(whole[0], 0x45);
    KCHECK_EQ(net_checksum(whole, IP_HEADER), 0);
    KCHECK_EQ(memcmp(whole + IP_HEADER, data, 1000), 0);
    kfree(whole);
}

/* Refuse datagram `id` by its first piece (with options), at `now`. */
static bool refuse(uint16_t id, uint64_t now)
{
    size_t plength, length;
    uint8_t *p = fragment_with_options(id, 0, 800, true, &plength);
    if (p == NULL)
        return false;
    uint8_t *whole = ip_reassemble(p, plength, now, &length);
    kfree(p);
    kfree(whole);
    return whole == NULL;
}

/* K405: the later pieces of a datagram refused for its options are
 * dropped at once - no slot, no 64 KiB buffer, no 30 s wait - for as long
 * as they could still have been put together, and the memory for that is
 * bounded (a fixed table: the refusal that would end first goes). */
KTEST(ip_reassembly_drops_the_rest_of_a_refused_datagram_at_once)
{
    fill();
    ip_reassembly_flush();
    struct ip_stats before, after;
    ip_get_stats(&before);
    size_t length;
    uint64_t t0 = now_ms();
    KCHECK(refuse(50, t0));
    KCHECK(feed(50, data, 800, 800, true, t0, &length) == NULL);
    KCHECK(feed(50, data, 1600, 200, false, t0 + 1000, &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 0);      /* (was 1 before K405) */
    ip_get_stats(&after);
    KCHECK_EQ(after.reassembly_refused_pieces - before.reassembly_refused_pieces, 2);
    /* Another datagram from the same peer is not touched. */
    KCHECK(feed(51, data, 0, 800, true, t0, &length) == NULL);
    uint8_t *whole = feed(51, data, 800, 200, false, t0, &length);
    KCHECK(whole != NULL);
    kfree(whole);
    KCHECK_EQ(ip_reassembly_pending(), 0);
    /* Its time is bounded: after IP_REASSEMBLY_TIMEOUT a piece with that
     * id is a new datagram again (an id comes round again in time). */
    KCHECK(feed(50, data, 800, 800, true, t0 + IP_REASSEMBLY_TIMEOUT, &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 1);
    ip_reassembly_flush();
    /* Its memory is bounded: of 9 refused at once, the first is
     * forgotten for the ninth, the rest are remembered. */
    for (uint16_t id = 60; id < 69; id++)
        KCHECK(refuse(id, t0 + (id - 60)));
    KCHECK(feed(68, data, 800, 200, false, t0 + 10, &length) == NULL);
    KCHECK(feed(61, data, 800, 200, false, t0 + 10, &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 0);
    KCHECK(feed(60, data, 800, 200, false, t0 + 10, &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 1);
    /* A clock that went back never keeps a refusal longer than its time. */
    ip_reassembly_flush();
    KCHECK(refuse(70, t0 + 100000));
    KCHECK(feed(70, data, 800, 200, false, t0, &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 1);
    ip_reassembly_flush();
}

/* K422 review: the pieces of one datagram must all come in on one
 * adapter (the firewall judges it by that adapter's profile). A piece on
 * another throws the datagram away, and its later pieces are refused. */
static uint8_t *feed_on(uint16_t id, uint32_t adapter, size_t offset, size_t size, bool more,
                        size_t *whole_length)
{
    size_t length;
    uint8_t *p = fragment(id, data, offset, size, more, &length);
    uint8_t *whole = ip_reassemble_on(p, length, adapter, now_ms(), whole_length);
    kfree(p);
    return whole;
}

KTEST(ip_reassembly_refuses_pieces_from_two_adapters)
{
    fill();
    ip_reassembly_flush();
    size_t length;
    /* All on adapter 1: whole. */
    KCHECK(feed_on(60, 1, 0, 800, true, &length) == NULL);
    uint8_t *whole = feed_on(60, 1, 800, 200, false, &length);
    KCHECK(whole != NULL);
    kfree(whole);
    /* The first piece on 1, the last on 2: nothing, nothing kept. */
    KCHECK(feed_on(61, 1, 0, 800, true, &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 1);
    KCHECK(feed_on(61, 2, 800, 200, false, &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 0);
    /* And its pieces after that are refused, on either adapter. */
    KCHECK(feed_on(61, 1, 800, 200, false, &length) == NULL);
    KCHECK(feed_on(61, 1, 0, 800, true, &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 0);
    /* The same id from the same peer on two adapters at once doesn't
     * mix either: the second adapter's piece ends the first's datagram. */
    KCHECK(feed_on(62, 2, 800, 200, false, &length) == NULL);
    KCHECK(feed_on(62, 1, 0, 800, true, &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 0);
}

KTEST(ip_reassembles_a_64k_datagram_last_piece_first)
{
    ip_reassembly_flush();
    const size_t total = IP_DATAGRAM_MAX - IP_HEADER, piece = 1480;
    const size_t pieces = (total + piece - 1) / piece;
    uint8_t *source = kmalloc(total);
    KCHECK(source != NULL);
    for (size_t i = 0; i < total; i++)
        source[i] = (uint8_t)(i * 7 + i / 251);
    uint8_t *whole = NULL;
    size_t length = 0;
    bool early = false;
    for (size_t k = pieces; k-- > 0;) {
        size_t offset = k * piece, size = total - offset < piece ? total - offset : piece;
        size_t plength = IP_HEADER + size;
        uint8_t *p = kmalloc(plength);
        if (p == NULL)
            break;
        header(p, plength, 50, offset, k + 1 < pieces, IP_PROTO_UDP, PEER, ME);
        memcpy(p + IP_HEADER, source + offset, size);
        whole = ip_reassemble(p, plength, now_ms(), &length);
        kfree(p);
        early |= whole != NULL && k > 0;
    }
    bool same = whole != NULL && length == IP_DATAGRAM_MAX &&
                memcmp(whole + IP_HEADER, source, total) == 0;
    bool header_ok = whole != NULL && be16(whole + 2) == IP_DATAGRAM_MAX &&
                     be16(whole + 6) == 0 && net_checksum(whole, IP_HEADER) == 0;
    kfree(whole);
    kfree(source);
    KCHECK(!early);
    KCHECK(same);
    KCHECK(header_ok);
    KCHECK_EQ(ip_reassembly_pending(), 0);
}

/*
 * K1071 (audit 11, net-correctness): the reassembly slots were shared, so
 * one sender's stream of first pieces pushed every other sender's
 * half-built datagrams out (the oldest always gave way). Now a sender
 * holds at most IP_REASSEMBLY_PER_SOURCE: its next datagram replaces its
 * own oldest, and another sender's datagram, started before the flood,
 * still completes.
 */
KTEST(ip_reassembly_keeps_other_senders_datagrams_through_ones_flood)
{
    fill();
    ip_reassembly_flush();
    size_t length;
    uint64_t base = timer_uptime_ms() - 100;
    struct ip_stats before, after;
    ip_get_stats(&before);
    const uint32_t other = PEER + 50;
    KCHECK(feed_from(other, 7, data, 0, 8, true, base, &length) == NULL);
    /* The flood: many more first pieces than slots, all from PEER. */
    for (uint16_t id = 100; id < 100 + 4 * IP_REASSEMBLY_SLOTS; id++)
        KCHECK(feed_from(PEER, id, data, 0, 8, true, base + 1 + (id - 100), &length) == NULL);
    KCHECK_EQ(ip_reassembly_pending(), 1 + IP_REASSEMBLY_PER_SOURCE);
    /* The other sender's datagram is still there and completes... */
    uint8_t *whole = feed_from(other, 7, data, 8, 8, false, base + 60, &length);
    KCHECK(whole != NULL);
    KCHECK_EQ(length, IP_HEADER + 16);
    kfree(whole);
    /* ...and so does the flood's newest; its older ones are gone. */
    uint16_t newest = 100 + 4 * IP_REASSEMBLY_SLOTS - 1;
    whole = feed_from(PEER, newest, data, 8, 8, false, base + 60, &length);
    KCHECK(whole != NULL);
    kfree(whole);
    KCHECK(feed_from(PEER, 100, data, 8, 8, false, base + 60, &length) == NULL);
    ip_get_stats(&after);
    KCHECK(after.reassembly_source_limited - before.reassembly_source_limited >=
           4 * IP_REASSEMBLY_SLOTS - IP_REASSEMBLY_PER_SOURCE);
    ip_reassembly_flush();
}
