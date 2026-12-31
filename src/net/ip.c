/*
 * ip.c - IPv4 for the transports: the receive path from the wire to UDP
 * and TCP, putting fragments back together, the way out (routing, and
 * waiting for ARP), the loopback interface, and the "inet" thread.
 *
 * RECEIVING (the "net" thread, no lock held - see inet.h):
 *   ip_receive      check the header; is it for us? -> fragments are
 *                   collected (ip_reassemble) until the datagram is whole
 *   dispatch        TCP -> tcp_input, UDP -> udp_input, ICMP errors ->
 *                   the transport that sent the packet they complain
 *                   about; ICMP echo and DHCP go back to net.c
 *
 * SENDING (ip_send, any thread, maybe with inet_lock held):
 *   to ourselves    127.x.x.x or one of our addresses: the packet is
 *                   queued for the inet thread, which "receives" it - the
 *                   loopback interface. Never straight back into the
 *                   receive path: the sender holds inet_lock.
 *   to the network  route (on-link, or the gateway from DHCP), then the
 *                   next machine's MAC from the ARP cache. Not known yet:
 *                   the frame waits in a small queue, ARP asks once a
 *                   second, and after 3 s unanswered the frames are
 *                   dropped (TCP will try again; nothing blocks).
 *
 * FRAGMENTS. A router may cut a datagram that is too big for the next
 * link into pieces; only the receiver puts them back together. Each
 * piece names its offset (in 8-byte blocks). A bitmap records which
 * blocks arrived. Hostile pieces are the danger: an offset that runs past
 * 64 KiB (the "ping of death"), pieces that overlap with different data
 * (the "teardrop" family - which copy is the real one?), a flood of
 * first pieces that never complete. So: at most IP_REASSEMBLY_SLOTS
 * datagrams at once (the oldest gives way), at most
 * IP_REASSEMBLY_PER_SOURCE of them from one sender (its own oldest gives
 * way: one sender's flood can't push the others out, K1071), each
 * forgotten after 30 s,
 * and a piece that overlaps another with different bytes throws the
 * whole datagram away (as RFC 5722 does for IPv6). Exact repeats are
 * harmless and ignored. A datagram whose first piece carries IP options
 * is refused, not delivered without them (see "reassembly" below). The
 * buffers are allocated and freed outside the reassembly lock, which
 * keeps interrupts off. We never fragment what we send: TCP's segments
 * fit the route (MSS), and UDP refuses datagrams that don't (-EMSGSIZE).
 *
 * WHO MAY SEND. A packet from the wire must come from an address a
 * machine can have: not loopback, multicast, a broadcast, one of ours -
 * and not 0.0.0.0, "nobody yet" (RFC 1122 3.2.1.3: only a machine asking
 * for its address uses it, and only as a source of broadcasts we don't
 * answer). The one exception is narrow: while this adapter has no address
 * itself, a UDP datagram from port 67 to port 68 - a DHCP server's answer
 * (some send it from 0.0.0.0 before their own address is set up); net.c
 * and netk check the rest of it.
 */
#include "net/inet.h"
#include "net/net.h"
#include "net/fwguard.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/random.h"
#include "lib/sha256.h"

#define IP_TTL              64
#define ARP_QUEUE_MAX       64          /* frames waiting for ARP, in all */
#define ARP_QUEUE_PER_HOP   16
#define ARP_ASK_MS          1000
#define ARP_GIVE_UP_MS      3000
#define LOOPBACK_QUEUE_MAX  (8u * 1024 * 1024)  /* bytes waiting */
#define ICMP_ERRORS_PER_S   20

static struct ip_stats stats;
#define COUNT(field) __atomic_fetch_add(&stats.field, 1, __ATOMIC_RELAXED)

/* ------------------------------------------------- the identification --
 *
 * K1062: every IPv4 header we send (this file's and net.c's ICMP and DHCP)
 * takes its 16-bit Identification from ip_next_id. Until K1062 there were
 * two plain counters, one +1 per packet for the whole machine: anyone who
 * read our IDs twice (a ping, a SYN-ACK from any open port) learned how
 * many packets we had sent to EVERYONE in between - the off-path side
 * channel of "global IPID" attacks (a guessed TCP segment that lands makes
 * us answer the real peer, and the count shows it), the very channel
 * tcp.c's per-connection challenge-ACK limit was chosen to close.
 *
 * Now, as RFC 7739 section 5.1 suggests and Linux's ip_idents does
 * (net/ipv4/route.c; we do the same idea, not its code): a keyed hash of
 * (source, destination, protocol) picks one of IP_ID_BUCKETS counters,
 * and the hash's upper bits are added to it as an offset of that
 * destination's own. So a destination sees its own IDs go up by one per
 * packet sent TO IT (unique while a fragment may live, which reassembly
 * needs - our UDP goes without DF), and nothing about packets to anyone
 * else, unless the two share a bucket (1 in IP_ID_BUCKETS, and the
 * attacker can't choose: the key is secret). The hash is SipHash-2-4
 * (Aumasson and Bernstein, 2012, written here from the paper): a keyed
 * PRF fast enough for every packet, which HMAC-SHA256 is not.
 *
 * The key comes from random_bytes: before the generator is READY that
 * is the best there is, and the key is made again once it is READY (one
 * jump in every destination's sequence, once, at boot). No lock: a CPU
 * reading the key while another replaces it just gets another bucket,
 * which costs nothing but that one ID's place in its sequence. */
#define IP_ID_BUCKETS       2048        /* a power of two */

static uint16_t id_counters[IP_ID_BUCKETS];
static uint64_t id_key[2];                      /* atomic words */
static uint8_t  id_key_state;                   /* 0 none, 1 early, 2 from READY */

static uint64_t rotl64(uint64_t x, unsigned b)
{
    return (x << b) | (x >> (64 - b));
}

#define SIPROUND(v0, v1, v2, v3)                                                  \
    do {                                                                          \
        v0 += v1; v1 = rotl64(v1, 13); v1 ^= v0; v0 = rotl64(v0, 32);             \
        v2 += v3; v3 = rotl64(v3, 16); v3 ^= v2;                                  \
        v0 += v3; v3 = rotl64(v3, 21); v3 ^= v0;                                  \
        v2 += v1; v1 = rotl64(v1, 17); v1 ^= v2; v2 = rotl64(v2, 32);             \
    } while (0)

static uint64_t le64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--)
        v = v << 8 | p[i];
    return v;
}

static uint64_t siphash24_words(uint64_t k0, uint64_t k1, const uint8_t *data, size_t length)
{
    uint64_t v0 = k0 ^ 0x736f6d6570736575ull, v1 = k1 ^ 0x646f72616e646f6dull;
    uint64_t v2 = k0 ^ 0x6c7967656e657261ull, v3 = k1 ^ 0x7465646279746573ull;
    size_t whole = length & ~(size_t)7;
    for (size_t i = 0; i < whole; i += 8) {
        uint64_t m = le64(data + i);
        v3 ^= m;
        SIPROUND(v0, v1, v2, v3);
        SIPROUND(v0, v1, v2, v3);
        v0 ^= m;
    }
    uint64_t b = (uint64_t)length << 56;
    for (size_t i = 0; i < (length & 7); i++)
        b |= (uint64_t)data[whole + i] << (8 * i);
    v3 ^= b;
    SIPROUND(v0, v1, v2, v3);
    SIPROUND(v0, v1, v2, v3);
    v0 ^= b;
    v2 ^= 0xff;
    for (int i = 0; i < 4; i++)
        SIPROUND(v0, v1, v2, v3);
    return v0 ^ v1 ^ v2 ^ v3;
}

uint64_t ip_siphash24(const uint8_t key[16], const void *data, size_t length)
{
    return siphash24_words(le64(key), le64(key + 8), data, length);
}

static void id_key_refresh(void)
{
    uint8_t state = __atomic_load_n(&id_key_state, __ATOMIC_ACQUIRE);
    if (state == 2 || (state == 1 && !random_ready()))
        return;
    bool ready = random_ready();                /* before the bytes: never claims more */
    uint64_t key[2];
    random_bytes(key, sizeof key);
    __atomic_store_n(&id_key[0], key[0], __ATOMIC_RELAXED);
    __atomic_store_n(&id_key[1], key[1], __ATOMIC_RELAXED);
    __atomic_store_n(&id_key_state, ready ? 2 : 1, __ATOMIC_RELEASE);
    secure_zero(key, sizeof key);
}

uint16_t ip_next_id(uint32_t source, uint32_t destination, uint8_t protocol)
{
    id_key_refresh();
    uint8_t message[9];
    put_be32(message, source);
    put_be32(message + 4, destination);
    message[8] = protocol;
    uint64_t hash = siphash24_words(__atomic_load_n(&id_key[0], __ATOMIC_RELAXED),
                                    __atomic_load_n(&id_key[1], __ATOMIC_RELAXED), message,
                                    sizeof message);
    uint16_t count = __atomic_add_fetch(&id_counters[hash & (IP_ID_BUCKETS - 1)], 1,
                                        __ATOMIC_RELAXED);
    return (uint16_t)(count + (uint16_t)(hash >> 48));
}

/* ------------------------------------------------------------ checksums -- */

static uint32_t sum_bytes(uint32_t sum, const uint8_t *p, size_t length)
{
    for (; length > 1; p += 2, length -= 2)
        sum += (uint32_t)(p[0] << 8 | p[1]);
    if (length)
        sum += (uint32_t)p[0] << 8;
    return sum;
}

uint16_t inet_checksum(uint32_t source, uint32_t destination, uint8_t protocol,
                       const void *packet, size_t length)
{
    uint32_t sum = (source >> 16) + (source & 0xFFFF) + (destination >> 16) +
                   (destination & 0xFFFF) + protocol + (uint32_t)length;
    sum = sum_bytes(sum, packet, length);
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

static void put_ip_header(uint8_t *ip, uint32_t source, uint32_t destination,
                          uint8_t protocol, size_t payload, bool dont_fragment)
{
    ip[0] = 0x45;
    ip[1] = 0;
    put_be16(ip + 2, (uint16_t)(IP_HEADER + payload));
    put_be16(ip + 4, ip_next_id(source, destination, protocol));    /* K1062 */
    /* Don't fragment TCP: its segments are sized to the route, and a
     * router's "fragmentation needed" tells us when they aren't - unless
     * the connection's path is below TCP's floor (IP_SEND_MAY_FRAGMENT,
     * K1071: tcp.c PATH MTU). */
    put_be16(ip + 6, dont_fragment ? 0x4000 : 0);
    ip[8] = IP_TTL;
    ip[9] = protocol;
    put_be16(ip + 10, 0);
    put_be32(ip + 12, source);
    put_be32(ip + 16, destination);
    put_be16(ip + 10, net_checksum(ip, IP_HEADER));
}

/* -------------------------------------------------------------- routing -- */

static ip_tap_t test_tap;
static uint32_t test_mtu;
/* K422: the adapters the test link's two networks pretend to be behind
 * (ip_set_test_adapters): [0] 198.51.100.0/24, [1] 192.0.2.0/24. */
static uint32_t test_adapter[2] = { FIREWALL_ADAPTER_UNKNOWN, FIREWALL_ADAPTER_UNKNOWN };

static bool is_test_net(uint32_t a)
{
    return (a & 0xFFFFFF00u) == (TEST_NET_A & 0xFFFFFF00u) ||
           (a & 0xFFFFFF00u) == (TEST_NET_B & 0xFFFFFF00u);
}

void ip_set_test_tap(ip_tap_t tap, uint32_t mtu)
{
    test_mtu = mtu;
    if (tap == NULL)
        ip_set_test_adapters(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_ADAPTER_UNKNOWN);
    __atomic_store_n(&test_tap, tap, __ATOMIC_RELEASE);
}

void ip_set_test_adapters(uint32_t net_a, uint32_t net_b)
{
    __atomic_store_n(&test_adapter[0], net_a < NET_ADAPTERS_MAX ? net_a
                                                                : FIREWALL_ADAPTER_UNKNOWN,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&test_adapter[1], net_b < NET_ADAPTERS_MAX ? net_b
                                                                : FIREWALL_ADAPTER_UNKNOWN,
                     __ATOMIC_RELEASE);
}

/* The pretend adapter of a machine on the test link (tap on). */
static uint32_t test_adapter_of(uint32_t address)
{
    bool net_a = (address & 0xFFFFFF00u) == (TEST_NET_A & 0xFFFFFF00u);
    return __atomic_load_n(&test_adapter[net_a ? 0 : 1], __ATOMIC_ACQUIRE);
}

bool ip_is_local(uint32_t address)
{
    if ((address >> 24) == 127)
        return true;
    for (size_t i = 0; i < netdev_count(); i++)
        if (address != 0 && netdev_at(i)->ip.address == address)
            return true;
    return false;
}

bool ip_is_broadcast(uint32_t address)
{
    if (address == IPV4_BROADCAST || (address >> 28) >= 0xE)
        return true;
    for (size_t i = 0; i < netdev_count(); i++) {
        const struct netdev_ipv4 *ip = &netdev_at(i)->ip;
        if (ip->address != 0 && ip->netmask != 0 && ip->netmask != 0xFFFFFFFFu &&
            address == (ip->address | ~ip->netmask))
            return true;
    }
    return false;
}

int ip_route_on(uint32_t destination, uint32_t *source, uint32_t *mtu, uint32_t *adapter)
{
    *adapter = FIREWALL_ADAPTER_UNKNOWN;
    if (destination == 0 || destination == IPV4_BROADCAST || (destination >> 28) >= 0xE)
        return -ENETUNREACH;
    if (ip_is_local(destination)) {
        *source = (destination >> 24) == 127 ? INET_LOOPBACK : destination;
        *mtu = LOOPBACK_MTU;
        return 0;
    }
    if (__atomic_load_n(&test_tap, __ATOMIC_ACQUIRE) != NULL && is_test_net(destination)) {
        *source = (destination & 0xFFFFFF00u) == (TEST_NET_A & 0xFFFFFF00u) ? TEST_NET_B
                                                                             : TEST_NET_A;
        *mtu = test_mtu;
        *adapter = test_adapter_of(destination);
        return 0;
    }
    uint64_t flags = spin_lock_irqsave(&net_lock);
    struct netdev *dev;
    uint32_t hop;
    int err = net_route(destination, &dev, &hop);
    if (err == 0) {
        *source = dev->ip.address;
        *mtu = ETHERNET_MTU;
        *adapter = dev->index < NET_ADAPTERS_MAX ? dev->index : FIREWALL_ADAPTER_UNKNOWN;
    }
    spin_unlock_irqrestore(&net_lock, flags);
    return err;
}

int ip_route(uint32_t destination, uint32_t *source, uint32_t *mtu)
{
    uint32_t adapter;
    return ip_route_on(destination, source, mtu, &adapter);
}

uint32_t ip_route_adapter(uint32_t destination)
{
    uint32_t source, mtu, adapter;
    if (ip_route_on(destination, &source, &mtu, &adapter) < 0)
        return FIREWALL_ADAPTER_UNKNOWN;
    return adapter;
}

/* ----------------------------------------------------- waiting for ARP -- */

struct arp_wait {
    struct list_node node;
    struct netdev *dev;
    uint32_t hop;
    uint64_t queued_ms, asked_ms;
    size_t length;
    uint8_t frame[];                    /* destination MAC filled in later */
};
static struct list_node arp_waiting = LIST_INIT(arp_waiting);   /* net lock */
static size_t arp_waiting_count;

static void arp_wait_drop(struct arp_wait *w)
{
    list_remove(&w->node);
    arp_waiting_count--;
    kfree(w);
}

/* Net lock held: keep `frame` until `hop`'s MAC is known. */
static int arp_wait_queue(struct netdev *dev, uint32_t hop, const uint8_t *frame, size_t length)
{
    size_t same = 0;
    bool asked = false;
    list_for_each(node, &arp_waiting) {
        struct arp_wait *w = list_entry(node, struct arp_wait, node);
        if (w->dev == dev && w->hop == hop) {
            same++;
            asked = true;
        }
    }
    if (arp_waiting_count >= ARP_QUEUE_MAX || same >= ARP_QUEUE_PER_HOP) {
        COUNT(arp_dropped);
        return -ENOBUFS;
    }
    struct arp_wait *w = kmalloc(sizeof *w + length);
    if (w == NULL)
        return -ENOBUFS;
    w->dev = dev;
    w->hop = hop;
    w->queued_ms = w->asked_ms = timer_uptime_ms();
    w->length = length;
    memcpy(w->frame, frame, length);
    list_push_back(&arp_waiting, &w->node);
    arp_waiting_count++;
    COUNT(arp_queued);
    if (!asked)
        net_arp_request(dev, hop);
    /* Asked again or dropped by the net thread's timers (ip_tick): it may
     * be asleep with nothing else to wake for. */
    netdev_stack_timer(w->asked_ms + ARP_ASK_MS);
    return 0;
}

void ip_arp_learned(struct netdev *dev, uint32_t address, const uint8_t *mac)
{
    list_for_each_safe(node, &arp_waiting) {
        struct arp_wait *w = list_entry(node, struct arp_wait, node);
        if (w->dev != dev || w->hop != address)
            continue;
        memcpy(w->frame, mac, ETH_ALEN);
        if (netdev_transmit(dev, w->frame, w->length) < 0)
            COUNT(send_failed);
        arp_wait_drop(w);
    }
}

uint64_t ip_tick(uint64_t now_ms)
{
    /* Ask again once a second (one request per machine), give up after
     * a few seconds. */
    list_for_each_safe(node, &arp_waiting) {
        struct arp_wait *w = list_entry(node, struct arp_wait, node);
        if (now_ms - w->queued_ms >= ARP_GIVE_UP_MS) {
            COUNT(arp_dropped);
            arp_wait_drop(w);
        } else if (now_ms - w->asked_ms >= ARP_ASK_MS) {
            net_arp_request(w->dev, w->hop);
            list_for_each(other, &arp_waiting) {
                struct arp_wait *o = list_entry(other, struct arp_wait, node);
                if (o->dev == w->dev && o->hop == w->hop)
                    o->asked_ms = now_ms;
            }
        }
    }
    /* The next deadline: the earliest question or giving up of what is
     * still waiting (the net thread sleeps until then; G7). */
    uint64_t next = UINT64_MAX;
    list_for_each(node, &arp_waiting) {
        struct arp_wait *w = list_entry(node, struct arp_wait, node);
        uint64_t ask = w->asked_ms + ARP_ASK_MS, give_up = w->queued_ms + ARP_GIVE_UP_MS;
        uint64_t due = ask < give_up ? ask : give_up;
        if (due < next)
            next = due;
    }
    /* Reassembly's expiry is not here: ip_tick runs under net_lock with
     * interrupts off, and an expired datagram's 64 KiB buffer is freed;
     * net_tick calls ip_reassembly_expire after dropping the lock (G7). */
    return next;
}

/* ------------------------------------------------------------- loopback -- */

struct loop_packet {
    struct list_node node;
    size_t length;
    uint8_t data[];
};
static struct spinlock loop_lock = SPINLOCK_INIT("loopback");
static struct wait_queue loop_wake = WAIT_QUEUE_INIT(loop_wake, "inet");
static struct list_node loop_queue = LIST_INIT(loop_queue);
static size_t loop_bytes;
static bool kicked;
static uint64_t planned_wake_ms;        /* when the inet thread will look next */

void ip_kick(void)
{
    uint64_t flags = spin_lock_irqsave(&loop_lock);
    kicked = true;
    wait_queue_wake_all(&loop_wake);
    spin_unlock_irqrestore(&loop_lock, flags);
}

/*
 * ADDRESSES THAT WENT (K1071). When an adapter's address is released or
 * changed (net_set_address, net_lock held), connections that use the old
 * one may never hear from their peer again - its packets go to an address
 * that is no longer ours - and used to hang until their own time-outs
 * (minutes of retransmissions, or forever for an idle one without
 * keep-alive). net.c can't end them itself: it holds net_lock, and the
 * order is inet_lock before net_lock (inet.h). So the address is noted
 * here, under loop_lock (a leaf: nothing takes net_lock under it), and
 * the inet thread ends them (tcp_address_gone) when the note is due:
 *
 *   - REPLACED by another address (-EADDRNOTAVAIL): at once. The old one
 *     is not coming back to this adapter, and the network may already
 *     have given it to another machine.
 *   - RELEASED (-ENETDOWN: the link went down, the lease ran out, the
 *     network switch): only after ip_address_grace_ms, and only if it
 *     is still not ours then. Most releases are short - a Wi-Fi drop, a
 *     roam, a beacon-loss reconnect (10 s to notice, the first retry
 *     after 1 s), a cable moved - and DHCP then gives the same lease
 *     back within seconds. TCP's own retransmissions carry a connection
 *     across such a gap (RFC 1122 4.2.3.5: at least 100 s before giving
 *     up on data; Linux keeps connections when an address goes and lets
 *     retransmission decide), so ending them at once would turn every
 *     short drop into broken downloads and sessions. 60 s covers the
 *     beacon-loss reconnect plus a DHCP exchange with a few retries,
 *     while a connection whose network is really gone still learns it
 *     in a minute instead of hanging. An address that comes back takes
 *     its note away (ip_address_back), so the next release starts a
 *     whole grace again.
 *
 * No timer cost when nothing is noted: the earliest due note is one more
 * deadline for the inet thread's existing sleep. A few slots are plenty;
 * if more addresses go at once, `gone_overflow` asks the thread to judge
 * every connection by whether its address is still ours (at the
 * earliest of their times).
 */
#define GONE_SLOTS 8
uint32_t ip_address_grace_ms = 60000;   /* the tests shorten it */
static struct {
    uint32_t address;
    int error;
    uint64_t due_ms;                    /* uptime when it is acted on */
} gone[GONE_SLOTS];                                                /* loop_lock */
static size_t gone_count;                                          /* loop_lock */
static bool gone_overflow;                                         /* loop_lock */
static int gone_overflow_error;                                    /* loop_lock */
static uint64_t gone_overflow_due;                                 /* loop_lock */

void ip_address_gone(uint32_t address, int error)
{
    if (address == 0)
        return;
    uint64_t now = timer_uptime_ms();
    uint64_t due = error == -ENETDOWN ? now + ip_address_grace_ms : now;
    uint64_t flags = spin_lock_irqsave(&loop_lock);
    size_t i = 0;
    while (i < gone_count && gone[i].address != address)
        i++;
    if (i < gone_count) {
        /* Noted already (released, not back yet): the sooner time and
         * its reason win - a replacement ends them at once. */
        if (due < gone[i].due_ms) {
            gone[i].due_ms = due;
            gone[i].error = error;
        }
    } else if (gone_count < GONE_SLOTS) {
        gone[gone_count].address = address;
        gone[gone_count].error = error;
        gone[gone_count].due_ms = due;
        gone_count++;
    } else {
        if (!gone_overflow || due < gone_overflow_due) {
            gone_overflow_due = due;
            gone_overflow_error = error;
        }
        gone_overflow = true;
    }
    kicked = true;
    wait_queue_wake_all(&loop_wake);
    spin_unlock_irqrestore(&loop_lock, flags);
}

void ip_address_back(uint32_t address)
{
    if (address == 0)
        return;
    uint64_t flags = spin_lock_irqsave(&loop_lock);
    for (size_t i = 0; i < gone_count; i++)
        if (gone[i].address == address) {
            gone[i] = gone[--gone_count];
            break;
        }
    spin_unlock_irqrestore(&loop_lock, flags);
}

/* The inet thread, no lock held: end the connections of the addresses
 * whose note is due. Returns when the next note is due (UINT64_MAX:
 * none). */
static uint64_t ended_addresses(uint64_t now)
{
    uint32_t addresses[GONE_SLOTS];
    int errors[GONE_SLOTS];
    size_t n = 0;
    uint64_t next = UINT64_MAX;
    uint64_t flags = spin_lock_irqsave(&loop_lock);
    for (size_t i = 0; i < gone_count;) {
        if (gone[i].due_ms <= now) {
            addresses[n] = gone[i].address;
            errors[n] = gone[i].error;
            n++;
            gone[i] = gone[--gone_count];
        } else {
            if (gone[i].due_ms < next)
                next = gone[i].due_ms;
            i++;
        }
    }
    bool all = gone_overflow && gone_overflow_due <= now;
    int all_error = gone_overflow_error;
    if (all)
        gone_overflow = false;
    else if (gone_overflow && gone_overflow_due < next)
        next = gone_overflow_due;
    spin_unlock_irqrestore(&loop_lock, flags);
    for (size_t i = 0; i < n; i++)
        tcp_address_gone(addresses[i], errors[i]);
    if (all)
        tcp_address_gone(0, all_error);
    return next;
}

/* For tcp_address_gone(0, ...): is `address` one a connection may still
 * use - ours, or the test link's while a test has it (those are no
 * adapter's)? */
bool ip_address_still_usable(uint32_t address)
{
    if (ip_is_local(address))
        return true;
    return __atomic_load_n(&test_tap, __ATOMIC_ACQUIRE) != NULL && is_test_net(address);
}

static int loopback_send(uint32_t source, uint32_t destination, uint8_t protocol,
                         const void *packet, size_t length, bool dont_fragment)
{
    if (IP_HEADER + length > LOOPBACK_MTU)
        return -EMSGSIZE;
    struct loop_packet *p = kmalloc(sizeof *p + IP_HEADER + length);
    if (p == NULL) {
        COUNT(loopback_dropped);
        return -ENOBUFS;
    }
    p->length = IP_HEADER + length;
    put_ip_header(p->data, source, destination, protocol, length, dont_fragment);
    memcpy(p->data + IP_HEADER, packet, length);
    uint64_t flags = spin_lock_irqsave(&loop_lock);
    if (loop_bytes + p->length > LOOPBACK_QUEUE_MAX) {
        spin_unlock_irqrestore(&loop_lock, flags);
        kfree(p);
        COUNT(loopback_dropped);
        return 0;                       /* lost, as on a full link */
    }
    list_push_back(&loop_queue, &p->node);
    loop_bytes += p->length;
    kicked = true;
    wait_queue_wake_all(&loop_wake);
    spin_unlock_irqrestore(&loop_lock, flags);
    COUNT(loopback);
    return 0;
}

static struct loop_packet *loopback_take(void)
{
    uint64_t flags = spin_lock_irqsave(&loop_lock);
    struct list_node *node = list_pop_front(&loop_queue);
    struct loop_packet *p = NULL;
    if (node != NULL) {
        p = list_entry(node, struct loop_packet, node);
        loop_bytes -= p->length;
    }
    spin_unlock_irqrestore(&loop_lock, flags);
    return p;
}

/* The inet thread: delivers packets to ourselves and runs TCP's timers.
 * It sleeps until the next timer is due, a packet is queued, or a timer
 * is set sooner than it planned (tcp_timer_hint) - with no timer running
 * (no connection, or idle ones without keep-alive), until something
 * happens: no wake-up a second just to look (G7).
 *
 * A timer set while it looks: tcp_timer_hint lowers `hinted` to the
 * timer's time and then reads planned_wake_ms; the thread stores its plan
 * and then reads `hinted`, both in that order (sequentially consistent).
 * So either the hint sees the plan (and kicks if it is too late), or the
 * thread sees the earlier time and sleeps only until then. With no
 * longest sleep left, a missed timer would otherwise wait for the next
 * packet. Per segment the hint stays two loads (and rarely a compare-
 * and-swap): busy connections don't make the thread look again. */
static uint64_t hinted = UINT64_MAX;    /* earliest timer set since the look */

static int inet_thread(void *unused)
{
    (void)unused;
    for (;;) {
        for (int n = 0; n < 256; n++) {         /* a lap, then the timers */
            struct loop_packet *p = loopback_take();
            if (p == NULL)
                break;
            ip_input_packet(p->data, p->length);
            kfree(p);
        }
        __atomic_store_n(&hinted, UINT64_MAX, __ATOMIC_SEQ_CST);
        uint64_t now = timer_uptime_ms();
        uint64_t gone_next = ended_addresses(now);  /* K1071: before the timers */
        uint64_t next = tcp_timers(now);
        if (gone_next < next)
            next = gone_next;
        fwguard_flush_audit();          /* G7b: the guard's block records (fwguard.h) */
        sock_flush_syn_notes();         /* K1071: agents' refused SYNs (socket.c) */
        uint64_t flags = spin_lock_irqsave(&loop_lock);
        if (!kicked && list_empty(&loop_queue)) {
            uint64_t wake = next > now ? next : now + 1;
            __atomic_store_n(&planned_wake_ms, wake, __ATOMIC_SEQ_CST);
            uint64_t sooner = __atomic_load_n(&hinted, __ATOMIC_SEQ_CST);
            if (sooner < wake) {
                wake = sooner > now ? sooner : now + 1;
                __atomic_store_n(&planned_wake_ms, wake, __ATOMIC_SEQ_CST);
            }
            /* IDLE (K126): with no TCP timer due it sleeps until there
             * is work, which on an idle machine is minutes - not hung.
             * (Since G7 it has no 1 s longest sleep; the Legion's
             * watchdog took the plain wait for a hang, 15 December 2026.) */
            wait_queue_wait_idle(&loop_wake, &loop_lock,
                                 wake == UINT64_MAX ? WAIT_FOREVER
                                                    : timer_deadline_ms(wake - now));
        }
        kicked = false;
        __atomic_store_n(&planned_wake_ms, 0, __ATOMIC_SEQ_CST);   /* awake */
        spin_unlock_irqrestore(&loop_lock, flags);
    }
    return 0;
}

void tcp_timer_hint(uint64_t when)
{
    uint64_t seen = __atomic_load_n(&hinted, __ATOMIC_SEQ_CST);
    while (when < seen &&
           !__atomic_compare_exchange_n(&hinted, &seen, when, false, __ATOMIC_SEQ_CST,
                                        __ATOMIC_SEQ_CST))
        ;
    uint64_t planned = __atomic_load_n(&planned_wake_ms, __ATOMIC_SEQ_CST);
    if (planned != 0 && when < planned)
        ip_kick();
}

void ip_init(void)
{
    struct thread *t = thread_create("inet", inet_thread, NULL);
    if (t == NULL) {
        klog_warn("Network: no memory for the inet thread; TCP and loopback won't work");
        return;
    }
    thread_detach(t);
}

/* -------------------------------------------------------------- sending -- */

static uint8_t tx_frame[ETH_FRAME_MAX];         /* net lock */

int ip_send(uint32_t source, uint32_t destination, uint8_t protocol,
            const void *packet, size_t length)
{
    return ip_send_flags(source, destination, protocol, packet, length, 0);
}

int ip_send_flags(uint32_t source, uint32_t destination, uint8_t protocol,
                  const void *packet, size_t length, uint32_t flags_in)
{
    bool dont_fragment = protocol == IP_PROTO_TCP && !(flags_in & IP_SEND_MAY_FRAGMENT);
    if (IP_HEADER + length > IP_DATAGRAM_MAX)
        return -EMSGSIZE;
    if (ip_is_local(destination)) {
        if (source == 0)
            source = destination;
        int err = loopback_send(source, destination, protocol, packet, length, dont_fragment);
        if (err == 0)
            COUNT(sent);
        return err;
    }
    ip_tap_t tap = __atomic_load_n(&test_tap, __ATOMIC_ACQUIRE);
    if (tap != NULL && is_test_net(destination)) {
        if (IP_HEADER + length > test_mtu)
            return -EMSGSIZE;
        uint8_t *p = kmalloc(IP_HEADER + length);
        if (p == NULL)
            return -ENOBUFS;
        put_ip_header(p, source, destination, protocol, length, dont_fragment);
        memcpy(p + IP_HEADER, packet, length);
        tap(p, IP_HEADER + length);
        kfree(p);
        COUNT(sent);
        return 0;
    }
    if (ETH_HEADER + IP_HEADER + length > ETH_FRAME_MAX)
        return -EMSGSIZE;

    uint64_t flags = spin_lock_irqsave(&net_lock);
    struct netdev *dev;
    uint32_t hop;
    int err = net_route(destination, &dev, &hop);
    if (err == 0) {
        if (source == 0)
            source = dev->ip.address;
        uint8_t *ip = tx_frame + ETH_HEADER;
        memcpy(tx_frame + 6, dev->mac, ETH_ALEN);
        put_be16(tx_frame + 12, ETHERTYPE_IPV4);
        put_ip_header(ip, source, destination, protocol, length, dont_fragment);
        memcpy(ip + IP_HEADER, packet, length);
        size_t frame_length = ETH_HEADER + IP_HEADER + length;
        const uint8_t *mac = net_arp_lookup(dev, hop);
        if (mac != NULL) {
            memcpy(tx_frame, mac, ETH_ALEN);
            err = netdev_transmit(dev, tx_frame, frame_length);
            if (err == -EAGAIN)
                err = 0;                /* a full ring: lost, retried above us */
        } else {
            err = arp_wait_queue(dev, hop, tx_frame, frame_length);
            if (err == -ENOBUFS)
                err = 0;                /* dropped while ARP is pending */
        }
    }
    spin_unlock_irqrestore(&net_lock, flags);
    if (err == 0)
        COUNT(sent);
    else
        COUNT(send_failed);
    return err;
}

/* ------------------------------------------------------------ ICMP errors -- */

static uint64_t icmp_window_start;
static uint32_t icmp_window_count;

void icmp_send_unreachable(const uint8_t *ip, size_t length, uint8_t code)
{
    size_t header = (size_t)(ip[0] & 0xF) * 4;
    uint32_t source = be32(ip + 12), destination = be32(ip + 16);
    /* Never about broadcasts, multicasts, later fragments or ICMP errors
     * (RFC 1122 3.2.2): that way lie storms. */
    if (source == 0 || source == IPV4_BROADCAST || (source >> 28) >= 0xE ||
        destination == IPV4_BROADCAST || (destination >> 28) >= 0xE ||
        (be16(ip + 6) & 0x1FFF) != 0)
        return;
    /* At most ICMP_ERRORS_PER_S a second onto the network; our own
     * programs talking over loopback always hear why. */
    uint64_t now = timer_uptime_ms();
    if (now - __atomic_load_n(&icmp_window_start, __ATOMIC_RELAXED) >= 1000) {
        __atomic_store_n(&icmp_window_start, now, __ATOMIC_RELAXED);
        __atomic_store_n(&icmp_window_count, 0, __ATOMIC_RELAXED);
    }
    if (!ip_is_local(source) &&
        __atomic_add_fetch(&icmp_window_count, 1, __ATOMIC_RELAXED) > ICMP_ERRORS_PER_S)
        return;
    uint8_t message[8 + 60 + 8];
    size_t quoted = header + 8 < length ? header + 8 : length;
    memset(message, 0, 8);
    message[0] = 3;                             /* destination unreachable */
    message[1] = code;
    memcpy(message + 8, ip, quoted);
    put_be16(message + 2, net_checksum(message, 8 + quoted));
    ip_send(destination, source, IP_PROTO_ICMP, message, 8 + quoted);
}

/* An ICMP error about a packet we sent: tell the transport that sent it. */
static void icmp_error_input(const uint8_t *icmp, size_t length)
{
    if (length < 8 + IP_HEADER + 8 || icmp[0] != 3)
        return;
    const uint8_t *quoted = icmp + 8;
    size_t header = (size_t)(quoted[0] & 0xF) * 4;
    if ((quoted[0] >> 4) != 4 || header < IP_HEADER || 8 + header + 8 > length)
        return;
    uint32_t local = be32(quoted + 12), remote = be32(quoted + 16);
    const uint8_t *ports = quoted + header;
    int error;
    uint32_t mtu = 0;
    switch (icmp[1]) {
    case 0:  error = -ENETUNREACH; break;
    case 2:
    case 3:  error = -ECONNREFUSED; break;      /* protocol / port unreachable */
    case 4:  error = -EMSGSIZE; mtu = be16(icmp + 6); break;   /* fragmentation needed */
    default: error = -EHOSTUNREACH; break;
    }
    if (quoted[9] == IP_PROTO_UDP)
        udp_icmp_error(local, remote, be16(ports), be16(ports + 2), error);
    else if (quoted[9] == IP_PROTO_TCP)
        tcp_icmp_error(local, remote, be16(ports), be16(ports + 2), be32(ports + 4), error, mtu);
}

/* ------------------------------------------------------------ receiving -- */

/* Header checks every packet must pass. The header length and total
 * length in *header and *total. */
static bool header_ok(const uint8_t *ip, size_t length, size_t *header, size_t *total)
{
    if (length < IP_HEADER || (ip[0] >> 4) != 4)
        return false;
    *header = (size_t)(ip[0] & 0xF) * 4;
    *total = be16(ip + 2);
    return *header >= IP_HEADER && *total >= *header && *total <= length &&
           net_checksum(ip, *header) == 0;
}

/* A whole datagram, checked: to its protocol. `dev` and `eth` are NULL
 * for loopback and test packets. */
/* `adapter`: the one it arrived on (dev's index; without dev - loopback,
 * the tests - FIREWALL_ADAPTER_UNKNOWN or the test link's pretend one). */
static void dispatch(struct netdev *dev, uint32_t adapter, const uint8_t *eth,
                     const uint8_t *ip, size_t total, size_t header)
{
    uint32_t source = be32(ip + 12), destination = be32(ip + 16);
    const uint8_t *payload = ip + header;
    size_t length = total - header;
    COUNT(delivered);
    switch (ip[9]) {
    case IP_PROTO_TCP:
        tcp_input(adapter, source, destination, payload, length);
        break;
    case IP_PROTO_UDP:
        if (length >= UDP_HEADER && be16(payload) == 67 && be16(payload + 2) == 68) {
            if (dev != NULL)
                net_ipv4_local(dev, eth, ip, total);    /* DHCP */
            break;
        }
        udp_input(adapter, source, destination, ip, total, payload, length);
        break;
    case IP_PROTO_ICMP:
        if (length >= 8 && (payload[0] == 3 || payload[0] == 11)) {
            if (net_checksum(payload, length) == 0)
                icmp_error_input(payload, length);
        } else if (dev != NULL) {
            net_ipv4_local(dev, eth, ip, total);        /* echo: ping */
        }
        break;
    default:
        break;
    }
}

/* Header checked; put fragments together, then dispatch. */
static void deliver(struct netdev *dev, uint32_t adapter, const uint8_t *eth,
                    const uint8_t *ip, size_t total, size_t header)
{
    if ((be16(ip + 6) & 0x3FFF) == 0) {
        dispatch(dev, adapter, eth, ip, total, header);
        return;
    }
    COUNT(fragments);
    size_t whole_length;
    uint8_t *whole = ip_reassemble_on(ip, total, adapter, timer_uptime_ms(), &whole_length);
    if (whole == NULL)
        return;
    COUNT(reassembled);
    dispatch(dev, adapter, eth, whole, whole_length, IP_HEADER);
    kfree(whole);
}

void ip_receive(struct netdev *dev, const uint8_t *eth, size_t length)
{
    const uint8_t *ip = eth + ETH_HEADER;
    size_t header, total;
    COUNT(received);
    if (!header_ok(ip, length - ETH_HEADER, &header, &total)) {
        COUNT(bad_header);
        return;
    }
    uint32_t source = be32(ip + 12), destination = be32(ip + 16);
    uint32_t me = dev->ip.address, netmask = dev->ip.netmask;
    bool to_us = me != 0 && destination == me;
    bool broadcast = destination == IPV4_BROADCAST ||
                     (me != 0 && netmask != 0 && destination == (me | ~netmask));
    /* Martians: from 0.0.0.0 ("nobody yet"), loopback, multicast or
     * broadcast, or "from" us - any of our addresses, not just this
     * adapter's: a packet that claims to come from this machine would
     * pass the firewall as loopback. */
    bool bad_source = source == 0 || (source >> 24) == 127 || (source >> 28) >= 0xE ||
                      source == IPV4_BROADCAST || (me != 0 && source == me) ||
                      ip_is_local(source) || ip_is_broadcast(source);
    if (bad_source || !(to_us || broadcast)) {
        /* The one exception, kept off the common path (measured on QEMU:
         * deciding it for every packet made a packet's way through here
         * 47 % slower, net.ip/receive_to_no_protocol 255 -> 376 ns; here it
         * costs nothing measurable): before it has an address, an
         * adapter takes DHCP answers - sent to the address being offered,
         * and maybe from 0.0.0.0 (the top) - and nothing else from 0.0.0.0.
         * net.c checks the rest. Only the first piece of a fragmented
         * datagram has the UDP header: a DHCP answer is never fragmented
         * (576 bytes at most unless asked, RFC 2131 2). */
        bool dhcp = me == 0 && (!bad_source || source == 0) && ip[9] == IP_PROTO_UDP &&
                    (be16(ip + 6) & 0x3FFF) == 0 && total >= header + UDP_HEADER &&
                    be16(ip + header) == 67 && be16(ip + header + 2) == 68;
        if (!dhcp) {
            if (source == 0)
                COUNT(zero_source);
            COUNT(not_ours);
            __atomic_fetch_add(&dev->rx_dropped, 1, __ATOMIC_RELAXED);
            return;
        }
    }
    if (broadcast && ip[9] == IP_PROTO_TCP)
        return;                                 /* TCP is one to one */
    deliver(dev, dev->index < NET_ADAPTERS_MAX ? dev->index : FIREWALL_ADAPTER_UNKNOWN, eth, ip,
            total, header);
}

void ip_input_packet(const uint8_t *ip, size_t length)
{
    size_t header, total;
    COUNT(received);
    if (!header_ok(ip, length, &header, &total)) {
        COUNT(bad_header);
        return;
    }
    /* Loopback and the tests: no adapter - but a test's packet from a
     * machine on the test link came in on that network's pretend adapter
     * (K422). Loopback's sources are this machine, never on it. */
    uint32_t source = be32(ip + 12);
    uint32_t adapter = __atomic_load_n(&test_tap, __ATOMIC_ACQUIRE) != NULL && is_test_net(source)
                     ? test_adapter_of(source) : FIREWALL_ADAPTER_UNKNOWN;
    deliver(NULL, adapter, NULL, ip, total, header);
}

void ip_get_stats(struct ip_stats *out)
{
    *out = stats;
}

/* ---------------------------------------------------------- reassembly -- */

/*
 * Each datagram being put together has a slot and one buffer of
 * IP_DATAGRAM_MAX bytes: the first IP_HEADER bytes are the whole
 * datagram's header (the first piece's), the data follows at its own
 * offset. When the last hole closes, the header is fixed up in place and
 * the buffer itself is handed out - no second 64 KiB allocation and no
 * copy of the data (G7; before, the data was copied into a new block,
 * allocated with the lock held).
 *
 * MEMORY AND THE LOCK. The lock keeps interrupts off, so nothing big
 * happens under it: a new datagram's buffer is allocated with the lock
 * let go, and a slot is only chosen once the buffer is there, after
 * looking again whether another processor started the same datagram
 * meanwhile (then the spare buffer is freed). No slot is ever "reserved
 * but empty", so a failed allocation leaves nothing to undo. Buffers of
 * datagrams that fail, are pushed out or time out are freed after the
 * lock too.
 *
 * OPTIONS. A first piece whose header carries IP options refuses the
 * whole datagram (counted as reassembly_options). The old code silently
 * dropped the options and delivered the rest - changing the datagram on
 * the way up. Nothing Kovalen speaks needs options on a fragmented
 * datagram (RFC 7126 recommends dropping most of them anyway), so
 * refusing it is honest and costs nothing real.
 *
 * REFUSED DATAGRAMS (K405). The pieces of a refused datagram that come
 * after its first piece would otherwise start a new slot each and hold a
 * 64 KiB buffer until the 30 s timeout - and push a real datagram's slot
 * out. So a refused datagram is remembered: its source, destination, id
 * and protocol, in a small fixed table (REFUSED_MAX entries, the oldest
 * replaced), for IP_REASSEMBLY_TIMEOUT - as long as its pieces could
 * still be put together. A piece of one is dropped at once, no memory
 * spent (counted as reassembly_refused_pieces). Bounded both ways: a
 * flood of refused first pieces only replaces entries, and a spoofed one
 * can only make pieces of that same (source, id) be dropped - which a
 * spoofed overlapping piece can already do (RFC 5722).
 */
#define REFUSED_MAX 8

struct refused {
    uint64_t until_ms;                          /* 0: a free entry        */
    uint32_t source, destination;
    uint16_t id;
    uint8_t  protocol;
};
static struct refused refused[REFUSED_MAX];     /* under reassembly_lock */
#define BLOCKS  (65536 / 8)                     /* 8-byte blocks in 64 KiB */

struct reassembly {
    bool     used;
    bool     have_first;                        /* the piece at offset 0  */
    uint32_t source, destination;
    uint16_t id;
    uint8_t  protocol;
    uint32_t adapter;                           /* the first piece's (K422) */
    uint64_t started_ms;
    uint32_t total;                             /* data bytes; 0: unknown  */
    uint32_t highest;                           /* the furthest end stored */
    uint32_t blocks_have;                       /* bits set in the bitmap  */
    uint8_t *buffer;                            /* IP_DATAGRAM_MAX bytes   */
    uint8_t  bitmap[BLOCKS / 8];
};
static struct reassembly slots[IP_REASSEMBLY_SLOTS];
static struct spinlock reassembly_lock = SPINLOCK_INIT("ip reassembly");

/* Lock held: empty the slot; its buffer is the caller's to free (after
 * the lock). */
static uint8_t *slot_clear(struct reassembly *r)
{
    uint8_t *buffer = r->buffer;
    memset(r, 0, sizeof *r);
    return buffer;
}

static bool block_set(const struct reassembly *r, size_t b)
{
    return r->bitmap[b / 8] & (1u << (b % 8));
}

/* Lock held: the slot of the datagram `ip` is a piece of, or NULL. */
static struct reassembly *slot_find(const uint8_t *ip)
{
    uint32_t source = be32(ip + 12), destination = be32(ip + 16);
    uint16_t id = be16(ip + 4);
    for (size_t i = 0; i < IP_REASSEMBLY_SLOTS; i++) {
        struct reassembly *r = &slots[i];
        if (r->used && r->source == source && r->destination == destination && r->id == id &&
            r->protocol == ip[9])
            return r;
    }
    return NULL;
}

static bool refused_matches(const struct refused *f, const uint8_t *ip)
{
    return f->source == be32(ip + 12) && f->destination == be32(ip + 16) &&
           f->id == be16(ip + 4) && f->protocol == ip[9];
}

/* Is entry `f` in force at `now_ms`? Not if its time is up, nor if it
 * would last longer than it ever could (a clock that went back). */
static bool refused_live(const struct refused *f, uint64_t now_ms)
{
    return f->until_ms > now_ms && f->until_ms - now_ms <= IP_REASSEMBLY_TIMEOUT;
}

/* Lock held: remember that the datagram `ip` is a piece of was refused,
 * until now + IP_REASSEMBLY_TIMEOUT: its own entry again if it has one,
 * else a free one, else the one that would end first. */
static void refused_remember(const uint8_t *ip, uint64_t now_ms)
{
    struct refused *pick = NULL;
    bool pick_live = false;
    for (size_t i = 0; i < REFUSED_MAX; i++) {
        struct refused *f = &refused[i];
        bool live = refused_live(f, now_ms);
        if (live && refused_matches(f, ip)) {
            pick = f;
            break;
        }
        if (!live) {
            if (pick == NULL || pick_live) {
                pick = f;
                pick_live = false;
            }
        } else if (pick == NULL || (pick_live && f->until_ms < pick->until_ms)) {
            pick = f;
            pick_live = true;
        }
    }
    pick->until_ms = now_ms + IP_REASSEMBLY_TIMEOUT;
    pick->source = be32(ip + 12);
    pick->destination = be32(ip + 16);
    pick->id = be16(ip + 4);
    pick->protocol = ip[9];
}

/* Lock held: is `ip` a piece of a datagram refused lately? An entry whose
 * time is up (or "began" after now: never trust a clock going back) is
 * forgotten here too. */
static bool refused_piece(const uint8_t *ip, uint64_t now_ms)
{
    for (size_t i = 0; i < REFUSED_MAX; i++) {
        struct refused *f = &refused[i];
        if (f->until_ms == 0)
            continue;
        if (!refused_live(f, now_ms)) {
            memset(f, 0, sizeof *f);
            continue;
        }
        if (refused_matches(f, ip))
            return true;
    }
    return false;
}

/* Lock held: a slot for a new datagram, with `buffer` (allocated by the
 * caller, without the lock). A sender that holds IP_REASSEMBLY_PER_SOURCE
 * already gets its own oldest (K1071, audit 11: with four slots shared,
 * one sender's first pieces pushed every other sender's datagrams out);
 * any other gets a free one, or the oldest of all - thrown away, so a
 * flood of first pieces can't lock others out. The thrown-away slot's
 * buffer goes to *evicted for the caller to free. (A sender that forges
 * many source addresses is limited only by the slots as a whole; the
 * firewall's flood guard sees it.) */
static struct reassembly *slot_start(const uint8_t *ip, uint32_t adapter, uint8_t *buffer,
                                     uint64_t now_ms, uint8_t **evicted)
{
    uint32_t source = be32(ip + 12);
    struct reassembly *r = NULL, *own = NULL;
    size_t own_count = 0;
    for (size_t i = 0; i < IP_REASSEMBLY_SLOTS; i++) {
        struct reassembly *s = &slots[i];
        if (s->used && s->source == source) {
            own_count++;
            if (own == NULL || s->started_ms < own->started_ms)
                own = s;
        }
        if (r != NULL && !r->used)
            continue;                           /* a free one: taken */
        if (!s->used || r == NULL || s->started_ms < r->started_ms)
            r = s;
    }
    if (own_count >= IP_REASSEMBLY_PER_SOURCE) {
        r = own;
        COUNT(reassembly_source_limited);
    }
    if (r->used) {
        COUNT(reassembly_failed);
        *evicted = slot_clear(r);
    }
    r->used = true;
    r->source = be32(ip + 12);
    r->destination = be32(ip + 16);
    r->id = be16(ip + 4);
    r->protocol = ip[9];
    r->adapter = adapter;
    r->started_ms = now_ms;
    r->buffer = buffer;
    return r;
}

/* Lock held: the whole datagram, as one packet in the slot's own buffer:
 * the first piece's header with the length, fragment fields and checksum
 * made right. The slot is emptied; the buffer is the caller's. */
static uint8_t *assemble(struct reassembly *r, size_t *out_length)
{
    size_t length = IP_HEADER + r->total;
    uint8_t *whole = slot_clear(r);
    put_be16(whole + 2, (uint16_t)length);
    put_be16(whole + 6, 0);
    put_be16(whole + 10, 0);
    put_be16(whole + 10, net_checksum(whole, IP_HEADER));
    *out_length = length;
    return whole;
}

/* Lock held: store one checked piece (a first piece without options:
 * ip_reassemble refused the others). False: the datagram is to be thrown
 * away. */
static bool store_piece(struct reassembly *r, const uint8_t *ip, size_t header, size_t offset,
                        size_t piece, bool more)
{
    size_t end = offset + piece;
    if (!more) {
        if (r->total != 0 && r->total != end)
            return false;                       /* two different ends */
        if (r->highest > end)
            return false;                       /* data beyond the end */
        r->total = (uint32_t)end;
    } else if (r->total != 0 && end > r->total) {
        return false;
    }
    size_t first = offset / 8, last = (end + 7) / 8;
    size_t seen = 0;
    for (size_t b = first; b < last; b++)
        seen += block_set(r, b);
    if (seen == last - first && piece > 0) {
        /* A repeat: harmless if it says the same, an attack if not. */
        if (memcmp(r->buffer + IP_HEADER + offset, ip + header, piece) != 0)
            return false;
    } else if (seen != 0) {
        return false;                           /* overlaps: RFC 5722 */
    } else {
        memcpy(r->buffer + IP_HEADER + offset, ip + header, piece);
        for (size_t b = first; b < last; b++)
            r->bitmap[b / 8] |= (uint8_t)(1u << (b % 8));
        r->blocks_have += (uint32_t)(last - first);
        if (end > r->highest)
            r->highest = (uint32_t)end;
    }
    if (offset == 0) {
        memcpy(r->buffer, ip, IP_HEADER);       /* no options: checked before */
        r->have_first = true;
    }
    return true;
}

uint8_t *ip_reassemble(const uint8_t *ip, size_t length, uint64_t now_ms, size_t *out_length)
{
    return ip_reassemble_on(ip, length, 0, now_ms, out_length);
}

uint8_t *ip_reassemble_on(const uint8_t *ip, size_t length, uint32_t adapter, uint64_t now_ms,
                          size_t *out_length)
{
    size_t header = (size_t)(ip[0] & 0xF) * 4;
    size_t total = be16(ip + 2);
    if (header < IP_HEADER || total < header || total > length)
        return NULL;
    uint16_t fields = be16(ip + 6);
    bool more = fields & 0x2000;
    size_t offset = (size_t)(fields & 0x1FFF) * 8;
    size_t piece = total - header;
    /* Every piece but the last carries whole blocks; nothing may reach
     * past what an IPv4 datagram can hold. */
    if ((more && (piece == 0 || piece % 8 != 0)) || offset + piece > IP_DATAGRAM_MAX - IP_HEADER)
        return NULL;
    /* A first piece with options is refused before any memory is spent
     * on its datagram; pieces of it already here go too. */
    if (offset == 0 && header != IP_HEADER) {
        COUNT(reassembly_options);
        uint64_t flags = spin_lock_irqsave(&reassembly_lock);
        struct reassembly *r = slot_find(ip);
        uint8_t *dropped = r != NULL ? slot_clear(r) : NULL;
        refused_remember(ip, now_ms);           /* its later pieces too */
        spin_unlock_irqrestore(&reassembly_lock, flags);
        if (dropped != NULL)
            COUNT(reassembly_failed);
        kfree(dropped);
        return NULL;
    }

    uint8_t *spare = NULL, *evicted = NULL, *dropped = NULL, *whole = NULL;
    uint64_t flags = spin_lock_irqsave(&reassembly_lock);
    struct reassembly *r = slot_find(ip);
    if (r == NULL && refused_piece(ip, now_ms)) {
        /* A piece of a datagram already refused (K405): no slot, no
         * buffer, no 30 s wait. (A slot for it can't exist: the refusal
         * emptied it, and none is started while it is remembered.) */
        spin_unlock_irqrestore(&reassembly_lock, flags);
        COUNT(reassembly_refused_pieces);
        return NULL;
    }
    if (r == NULL) {
        /* A new datagram: its buffer is allocated without the lock, then
         * looked for again (another processor may have started it). */
        spin_unlock_irqrestore(&reassembly_lock, flags);
        spare = kmalloc(IP_DATAGRAM_MAX);
        if (spare == NULL) {
            COUNT(reassembly_failed);
            return NULL;
        }
        flags = spin_lock_irqsave(&reassembly_lock);
        r = slot_find(ip);
        if (r == NULL) {
            r = slot_start(ip, adapter, spare, now_ms, &evicted);
            spare = NULL;                       /* the slot's now */
        }
    }
    if (r->adapter != adapter) {
        /* K422 review: the datagram is judged by the firewall of the
         * adapter it came in on, so its pieces must all come in on one -
         * else a first piece sent on a Public network, completed by one on
         * a Home network, would be judged as Home. Pieces of one datagram
         * on two adapters are no real path: the whole datagram goes, and
         * its later pieces with it. */
        COUNT(reassembly_failed);
        dropped = slot_clear(r);
        refused_remember(ip, now_ms);
    } else if (!store_piece(r, ip, header, offset, piece, more)) {
        COUNT(reassembly_failed);
        dropped = slot_clear(r);
    } else if (r->have_first && r->total != 0 && r->blocks_have == (r->total + 7) / 8) {
        whole = assemble(r, out_length);
    }
    spin_unlock_irqrestore(&reassembly_lock, flags);
    kfree(spare);
    kfree(evicted);
    kfree(dropped);
    /* A datagram still incomplete is forgotten by the net thread's timers
     * (net_tick): the earliest such deadline wins, so a later piece of the
     * same datagram changes nothing (G7). */
    if (whole == NULL)
        netdev_stack_timer(now_ms + IP_REASSEMBLY_TIMEOUT);
    return whole;
}

uint64_t ip_reassembly_expire(uint64_t now_ms)
{
    uint64_t next = UINT64_MAX;
    uint8_t *expired[IP_REASSEMBLY_SLOTS] = { 0 };
    uint64_t flags = spin_lock_irqsave(&reassembly_lock);
    for (size_t i = 0; i < IP_REASSEMBLY_SLOTS; i++) {
        if (!slots[i].used)
            continue;
        /* A start "after" now counts as just started, not as ages ago
         * (unsigned wrap-around): never expire what hasn't begun. */
        if (now_ms >= slots[i].started_ms &&
            now_ms - slots[i].started_ms >= IP_REASSEMBLY_TIMEOUT) {
            COUNT(reassembly_failed);
            expired[i] = slot_clear(&slots[i]);
            continue;
        }
        uint64_t due = (now_ms >= slots[i].started_ms ? slots[i].started_ms : now_ms) +
                       IP_REASSEMBLY_TIMEOUT;
        if (due < next)
            next = due;
    }
    spin_unlock_irqrestore(&reassembly_lock, flags);
    for (size_t i = 0; i < IP_REASSEMBLY_SLOTS; i++)
        kfree(expired[i]);
    return next;
}

size_t ip_reassembly_pending(void)
{
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&reassembly_lock);
    for (size_t i = 0; i < IP_REASSEMBLY_SLOTS; i++)
        n += slots[i].used;
    spin_unlock_irqrestore(&reassembly_lock, flags);
    return n;
}

void ip_reassembly_flush(void)
{
    uint8_t *buffers[IP_REASSEMBLY_SLOTS] = { 0 };
    uint64_t flags = spin_lock_irqsave(&reassembly_lock);
    for (size_t i = 0; i < IP_REASSEMBLY_SLOTS; i++)
        if (slots[i].used)
            buffers[i] = slot_clear(&slots[i]);
    memset(refused, 0, sizeof refused);         /* (K405) */
    spin_unlock_irqrestore(&reassembly_lock, flags);
    for (size_t i = 0; i < IP_REASSEMBLY_SLOTS; i++)
        kfree(buffers[i]);
}
