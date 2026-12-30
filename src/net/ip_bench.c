/*
 * ip_bench.c - benchmarks of IPv4's receive path, the firewall's check,
 * fragment reassembly and the ARP cache (suite net.ip). Step one of G7
 * for this part of src/net (PLAN.md, docs/BENCHMARKS.md): the "before"
 * of every change to ip.c, the ARP code in net.c and firewall.c.
 *
 *   receive_to_no_protocol   one frame through ip_receive on an adapter
 *                            of the benchmark's own: the header checks,
 *                            "is it for us, and from someone believable"
 *                            (the martian checks walk the adapters), and
 *                            dispatch to a protocol nobody speaks - the
 *                            IPv4 layer's own cost per packet
 *   receive_udp_firewalled   a UDP datagram nobody asked for, to a port
 *                            no rule allows: the socket lookup, the
 *                            firewall's walk and its drop record - what
 *                            a scan or a flood costs us per packet
 *   firewall_allows_N_rules  firewall_allows for a port no rule matches,
 *                            with 0, 16 and as many rules as fit (the
 *                            whole list walked: the worst case)
 *   reassemble_64k           a 64 KiB datagram (65,515 bytes of data) put
 *                            back together from 45 pieces of 1,480 bytes,
 *                            in order, and handed out whole
 *   arp_lookup_hit / _miss   net_arp_lookup under the net lock, as ip_send
 *                            does for every packet: a known machine, and
 *                            one the cache doesn't hold (the whole walk)
 *
 * The adapter is a struct netdev that is never registered: its transmit
 * throws frames away, nothing else sees it, and its ARP entries are
 * forgotten before the suite returns (net_test_arp_forget). Its address
 * is in 10.99.0.0/24, a network the test machine is not on.
 */
#include "test/kbench.h"
#include "net/inet.h"
#include "net/net.h"
#include "net/firewall.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

#define BENCH_ADDRESS   NET_IPV4(10, 99, 0, 1)
#define BENCH_PEER      NET_IPV4(10, 99, 0, 2)
#define BENCH_UNKNOWN   NET_IPV4(10, 99, 0, 3)
#define PROTO_NOBODY    253             /* RFC 3692: for experiments      */
#define PIECE           1480            /* data per fragment: an Ethernet MTU's */
#define DATAGRAM_DATA   (IP_DATAGRAM_MAX - IP_HEADER)   /* 65,515 bytes   */
#define PIECES          ((DATAGRAM_DATA + PIECE - 1) / PIECE)
#define RULE_PORT       50000           /* the benchmark's rules: 50000 and up */

static int discard(struct netdev *dev, const void *frame, size_t length)
{
    (void)dev;
    (void)frame;
    (void)length;
    return 0;
}

static const struct netdev_ops bench_ops = { .transmit = discard };
static struct netdev bench_dev = {
    .name = "benchmark adapter", .driver = "bench", .ifname = "bench0",
    .mac = { 0x02, 0x00, 0x00, 0xBE, 0x4C, 0x01 }, .ops = &bench_ops,
};

/* An Ethernet frame with an IPv4 header and `payload` bytes after it. */
static size_t make_frame(uint8_t *frame, uint8_t protocol, uint32_t source,
                         uint32_t destination, size_t payload)
{
    memcpy(frame, bench_dev.mac, ETH_ALEN);
    memset(frame + 6, 0x02, ETH_ALEN);
    put_be16(frame + 12, ETHERTYPE_IPV4);
    uint8_t *ip = frame + ETH_HEADER;
    memset(ip, 0, IP_HEADER);
    ip[0] = 0x45;
    put_be16(ip + 2, (uint16_t)(IP_HEADER + payload));
    put_be16(ip + 4, 1);
    ip[8] = 64;
    ip[9] = protocol;
    put_be32(ip + 12, source);
    put_be32(ip + 16, destination);
    put_be16(ip + 10, net_checksum(ip, IP_HEADER));
    return ETH_HEADER + IP_HEADER + payload;
}

/* ------------------------------------------------------------ receive -- */

struct frame_arg {
    uint8_t frame[ETH_FRAME_MAX];
    size_t length;
};

static void receive(void *arg, uint64_t n)
{
    struct frame_arg *f = arg;
    for (uint64_t i = 0; i < n; i++)
        ip_receive(&bench_dev, f->frame, f->length);
}

/* --------------------------------------------------------- firewall -- */

static void allows(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++)
        (void)firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, BENCH_PEER, 9);
}

/* ------------------------------------------------------- reassembly -- */

struct pieces {
    uint8_t *packet[PIECES];
    size_t length[PIECES];
    uint16_t id;
    bool failed;
};

static void reassemble(void *arg, uint64_t n)
{
    struct pieces *p = arg;
    for (uint64_t i = 0; i < n; i++) {
        /* A new datagram each time: its own ID, patched into each piece
         * (and the header checksum, which the reassembler doesn't check -
         * ip_receive did - is left as it is). */
        p->id++;
        uint8_t *whole = NULL;
        size_t whole_length = 0;
        uint64_t now = timer_uptime_ms();
        for (size_t k = 0; k < PIECES; k++) {
            put_be16(p->packet[k] + 4, p->id);
            whole = ip_reassemble(p->packet[k], p->length[k], now, &whole_length);
            if (whole != NULL && k + 1 < PIECES)
                p->failed = true;               /* done too early: a bug */
        }
        if (whole == NULL || whole_length != IP_HEADER + DATAGRAM_DATA)
            p->failed = true;
        kfree(whole);
    }
}

static bool make_pieces(struct pieces *p)
{
    memset(p, 0, sizeof *p);
    for (size_t k = 0; k < PIECES; k++) {
        size_t offset = k * PIECE;
        size_t size = DATAGRAM_DATA - offset < PIECE ? DATAGRAM_DATA - offset : PIECE;
        bool more = k + 1 < PIECES;
        uint8_t *ip = kmalloc(IP_HEADER + size);
        if (ip == NULL)
            return false;
        p->packet[k] = ip;
        p->length[k] = IP_HEADER + size;
        memset(ip, 0, IP_HEADER);
        ip[0] = 0x45;
        put_be16(ip + 2, (uint16_t)(IP_HEADER + size));
        put_be16(ip + 6, (uint16_t)((more ? 0x2000 : 0) | (offset / 8)));
        ip[8] = 64;
        ip[9] = PROTO_NOBODY;
        put_be32(ip + 12, BENCH_PEER);
        put_be32(ip + 16, BENCH_ADDRESS);
        for (size_t b = 0; b < size; b++)
            ip[IP_HEADER + b] = (uint8_t)(offset + b);
    }
    return true;
}

static void drop_pieces(struct pieces *p)
{
    for (size_t k = 0; k < PIECES; k++)
        kfree(p->packet[k]);
}

/* -------------------------------------------------------------- ARP -- */

static void lookup(void *arg, uint64_t n)
{
    uint32_t address = *(const uint32_t *)arg;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t flags = spin_lock_irqsave(&net_lock);
        (void)net_arp_lookup(&bench_dev, address);
        spin_unlock_irqrestore(&net_lock, flags);
    }
}

/* An ARP reply from BENCH_PEER to us: what fills the cache. */
static void learn_peer(void)
{
    net_test_arp_ask(&bench_dev, BENCH_PEER);   /* its answer is learned (K1063) */
    uint8_t arp[28];
    put_be16(arp, 1);
    put_be16(arp + 2, ETHERTYPE_IPV4);
    arp[4] = ETH_ALEN;
    arp[5] = 4;
    put_be16(arp + 6, 2);
    static const uint8_t peer_mac[ETH_ALEN] = { 0x02, 0x00, 0x00, 0xBE, 0x4C, 0x02 };
    memcpy(arp + 8, peer_mac, ETH_ALEN);
    put_be32(arp + 14, BENCH_PEER);
    memcpy(arp + 18, bench_dev.mac, ETH_ALEN);
    put_be32(arp + 24, BENCH_ADDRESS);
    net_test_arp_input(&bench_dev, arp, sizeof arp);
}

/* ------------------------------------------------------------ suite -- */

KBENCH(net_ip)
{
    bench_dev.ip = (struct netdev_ipv4){ .address = BENCH_ADDRESS,
                                         .netmask = NET_IPV4(255, 255, 255, 0) };

    static struct frame_arg f;
    f.length = make_frame(f.frame, PROTO_NOBODY, BENCH_PEER, BENCH_ADDRESS, 64);
    kbench_time(kb, "receive_to_no_protocol", receive, &f);

    /* UDP 10.99.0.2:4000 -> us:9 ("discard"), no checksum (0: allowed). */
    f.length = make_frame(f.frame, IP_PROTO_UDP, BENCH_PEER, BENCH_ADDRESS, UDP_HEADER + 32);
    uint8_t *udp = f.frame + ETH_HEADER + IP_HEADER;
    memset(udp, 0, UDP_HEADER + 32);
    put_be16(udp, 4000);
    put_be16(udp + 2, 9);
    put_be16(udp + 4, UDP_HEADER + 32);
    if (firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_UDP, BENCH_PEER, 9)) {
        kbench_fail(kb, "the firewall lets UDP port 9 in: the drop path can't be measured");
        return;
    }
    kbench_time(kb, "receive_udp_firewalled", receive, &f);

    /* The firewall: the rules already there (none on the test machine,
     * unless firewall.conf says otherwise - reported), then 16 and full. */
    struct net_fw_status status;
    firewall_get_status(&status);
    kbench_value(kb, "rules_present", "rules", status.rules);
    kbench_time(kb, "firewall_allows_0_rules", allows, NULL);
    size_t added = 0;
    int err = 0;
    while (err == 0 && added < NET_FW_RULES_MAX) {
        if (status.rules + added == 16)
            kbench_time(kb, "firewall_allows_16_rules", allows, NULL);
        err = firewall_allow_temporary(FIREWALL_TCP, (uint16_t)(RULE_PORT + added),
                                       (uint16_t)(RULE_PORT + added));
        if (err == 0)
            added++;
    }
    if (err != -ENOSPC && status.rules + added < NET_FW_RULES_MAX)
        kbench_fail(kb, "adding a rule: %s", error_name(err));
    else
        kbench_time(kb, "firewall_allows_max_rules", allows, NULL);
    for (size_t i = 0; i < added; i++)
        firewall_remove_temporary(FIREWALL_TCP, (uint16_t)(RULE_PORT + i),
                                  (uint16_t)(RULE_PORT + i));

    /* Reassembly. */
    static struct pieces p;
    if (!make_pieces(&p)) {
        drop_pieces(&p);
        kbench_fail(kb, "no memory for the pieces of a 64 KiB datagram");
        return;
    }
    p.id = 0x4000;
    kbench_time(kb, "reassemble_64k", reassemble, &p);
    drop_pieces(&p);
    if (p.failed)
        kbench_fail(kb, "reassembly didn't give back the whole 64 KiB datagram");
    if (ip_reassembly_pending() != 0)
        kbench_fail(kb, "reassembly left a datagram half built");

    /* ARP. */
    learn_peer();
    uint64_t flags = spin_lock_irqsave(&net_lock);
    bool known = net_arp_lookup(&bench_dev, BENCH_PEER) != NULL;
    spin_unlock_irqrestore(&net_lock, flags);
    if (!known) {
        net_test_arp_forget(&bench_dev);
        kbench_fail(kb, "the ARP reply to the benchmark's adapter wasn't learned");
        return;
    }
    static uint32_t hit = BENCH_PEER, miss = BENCH_UNKNOWN;
    kbench_time(kb, "arp_lookup_hit", lookup, &hit);
    kbench_time(kb, "arp_lookup_miss", lookup, &miss);
    net_test_arp_forget(&bench_dev);
}
