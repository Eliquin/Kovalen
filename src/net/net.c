/*
 * net.c - Ethernet, ARP, IPv4 and ICMP: enough to answer and send a ping.
 * See net.h for the layers; netk (user/programs/netk) gets the address
 * through service.c.
 *
 * RECEIVING runs on the "net" thread (netdev.c), one frame at a time:
 *   net_receive -> arp_input            learn MACs, answer "who has us?"
 *               -> ipv4_input -> icmp   answer pings, collect replies
 *                             -> udp    port 68: DHCP
 *
 * SENDING a ping (net_ping, on the calling program's thread):
 *   1. ROUTE: which adapter, and which machine gets the frame - the target
 *      itself if it is on our network (same address under the netmask),
 *      else the gateway (the router) passes it on.
 *   2. ARP: the MAC address of that machine. Asked by a broadcast, cached
 *      (16 entries, 5 minutes): "Who has 10.0.2.2? Tell 10.0.2.15."
 *      ARP has no proof of anything: whoever answers first is believed.
 *      So a pair confirmed in the last ARP_FRESH_MS is not overwritten by
 *      another MAC (someone answering for a machine that just answered
 *      for itself: spoofing, or two machines with one address). Once it
 *      is older, the old MAC is asked first (K30): a unicast "who has?"
 *      straight to it. If it answers within ARP_CHALLENGE_MS it is still
 *      there and the newcomer is refused; if it stays silent, the new MAC
 *      is taken - a replaced card, a router's failover - and a change of
 *      the gateway's MAC is logged each time it happens. What this can't
 *      tell: who was right first (a cache poisoned before the real
 *      machine ever answered keeps the impostor, who answers the check).
 *      So (K1063) a NEW pair is learned only from a reply to a question
 *      of ours (or a pin, below): a request or reply nobody asked for may
 *      refresh a pair we have, never make one. Before K1063 a request
 *      aimed at us made one - so after the cache was emptied (a link or
 *      address change, which a forged deauthentication can force) the
 *      first claim for the gateway won, was kept fresh by its sender's
 *      claims every second, and the real router's answer was refused as
 *      the impostor. Now the first packet to the gateway asks for it, and
 *      the answer to that question is what is learned (an attacker must
 *      win the race to answer each question, as on any ARP network).
 *      For that, root pins an address's MAC per network (K807,
 *      arppin.h): where a pin holds, its MAC is used at once and is the
 *      only one believed, before any of the rules above.
 *   3. The echo request; then wait until the receiving side marks our
 *      "ping slot" as answered, or the time is up.
 * The waits sleep on one wait queue, woken by every ARP answer and every
 * echo reply; each waiter looks whether it was its own.
 *
 * Nothing here allocates memory: frames are built in one buffer under the
 * lock, and the driver copies them into its ring before we let go.
 */
#include "net/net.h"
#include "net/wifi/wifi.h"
#include "net/wifi/wifi_log.h"
#include "net/inet.h"                 /* ip_init: the layers above */
#include "net/firewall.h"
#include "net/fwguard.h"
#include "net/service.h"
#include "net/netaccess.h"
#include "net/arppin.h"
#include "drivers/net/netdev.h"
#include "proc/accounts.h"
#include "proc/cred.h"
#include "proc/process.h"
#include "session/session.h"
#include "mm/kheap.h"
#include "lib/sha256.h"
#include "lib/random.h"
#include "drivers/timer.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "proc/uaccess.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define ARP_ENTRIES         NET_ARP_ENTRIES
#define ARP_LIFETIME_MS     NET_ARP_LIFETIME_MS
/* A pair confirmed this recently can't be changed to another MAC. Long
 * enough to outlast the race of a forged answer against the real one
 * (Linux's "locktime" is 1 s for that alone); short enough that a machine
 * that really changed its card is reachable again within half a minute. */
#define ARP_FRESH_MS        NET_ARP_FRESH_MS
#define ARP_RETRY_MS        1000
#define ARP_CHALLENGE_MS    1000    /* the old MAC's time to answer (K30)    */
#define PING_SLOTS          8
#define IP_TTL              64
#define ECHO_REPLIES_PER_S  100     /* pings answered, at most: no amplifier */
#define ARP_WARN_MS         60000   /* an ARP warning, at most this often   */

/* Not static: ip.c takes it to reach the ARP cache (net.h). */
struct spinlock net_lock = SPINLOCK_INIT("net");
static struct wait_queue net_events = WAIT_QUEUE_INIT(net_events, "net events");

/* Frames are built here (net lock held) and copied out by the driver. */
static uint8_t frame[ETH_FRAME_MAX];

static const uint8_t broadcast_mac[ETH_ALEN] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

/* An entry past ARP_LIFETIME_MS is not used for sending any more but is
 * kept (until its place is needed) so that the gateway's old MAC can be
 * compared with a new one: "the gateway moved" is said even after a
 * quiet five minutes. */
struct arp_entry {
    bool used;
    struct netdev *dev;
    uint32_t address;
    uint8_t mac[ETH_ALEN];
    int64_t updated_ms;                 /* last confirmed (uptime): an ARP packet
                                           said so. Signed: the tests age an
                                           entry to before the boot */
    /* K30: another MAC claimed the address; the old one was asked at
     * challenge_ms. Its answer (updated_ms moves) ends the challenge;
     * ARP_CHALLENGE_MS of silence hands the address to `challenger`. */
    bool challenged;
    uint8_t challenger[ETH_ALEN];
    int64_t challenge_ms;
};
static struct arp_entry arp_cache[ARP_ENTRIES];

/* K1063: the questions we asked ("who has X?") in the last ARP_ASKED_MS -
 * only a reply about one of them makes a new entry (arp_input). The
 * oldest is forgotten first; net lock. */
#define ARP_ASKED_SLOTS     16
#define ARP_ASKED_MS        3000        /* as long as ip.c waits for an answer */
static struct {
    struct netdev *dev;
    uint32_t address;
    int64_t asked_ms;                   /* 0: unused */
} arp_asked[ARP_ASKED_SLOTS];
static uint64_t arp_unasked;            /* replies nobody asked for, not learned */

struct ping_slot {
    bool used, answered;
    uint16_t id, sequence;
    uint32_t address;
    uint32_t ttl, bytes;
    uint64_t answered_ms;
};
static struct ping_slot pings[PING_SLOTS];
static uint16_t ping_sequence;
static uint64_t echo_window_start;      /* ECHO_REPLIES_PER_S (net lock)     */
static uint32_t echo_window_count;
static uint64_t arp_warned_ms;          /* ARP_WARN_MS (net lock)            */
static uint64_t arp_refused;            /* fresh entries kept (net lock)     */

/* ------------------------------------------------------------- helpers -- */

uint16_t net_checksum(const void *data, size_t length)
{
    const uint8_t *p = data;
    uint32_t sum = 0;
    for (; length > 1; p += 2, length -= 2)
        sum += (uint32_t)(p[0] << 8 | p[1]);
    if (length)
        sum += (uint32_t)p[0] << 8;
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

static int prefix_length(uint32_t netmask)
{
    int bits = 0;
    while (netmask & 0x80000000u) {
        bits++;
        netmask <<= 1;
    }
    return bits;
}

#define IP_ARGS(a) (a) >> 24, ((a) >> 16) & 0xFF, ((a) >> 8) & 0xFF, (a) & 0xFF

void net_set_address(struct netdev *dev, const struct netdev_ipv4 *in)
{
    static const struct netdev_ipv4 none;
    if (in == NULL || in->address == 0)
        in = &none;
    struct netdev_ipv4 *ip = &dev->ip;
    uint32_t address = in->address, netmask = in->netmask, gateway = in->gateway;
    bool from_dhcp = in->from_dhcp;
    uint32_t old_address = ip->address;
    bool changed = ip->address != address || ip->netmask != netmask || ip->gateway != gateway;
    bool names = ip->dns_count != in->dns_count ||
                 memcmp(ip->dns_servers, in->dns_servers, sizeof ip->dns_servers) != 0 ||
                 strcmp(ip->domain, in->domain) != 0;
    *ip = *in;
    /* A lease's end is the net thread's deadline (net_tick): it may be
     * asleep with nothing else to wake for. */
    if (address != 0 && from_dhcp && in->lease_end_ms != 0)
        netdev_stack_timer(in->lease_end_ms);
    if (!changed) {
        if (names)
            netdev_changed();
        return;
    }
    netdev_changed();
    /* K1071: connections on the old address can never hear from their
     * peers again - ended by the inet thread (ip.c, ADDRESSES THAT WENT):
     * "address not available" at once when the adapter has another one;
     * "network is down" when it has none now - after a grace, in which
     * the same address coming back (a short drop, the same lease) keeps
     * them. */
    if (old_address != 0 && old_address != address)
        ip_address_gone(old_address, address == 0 ? -ENETDOWN : -EADDRNOTAVAIL);
    ip_address_back(address);           /* (back within its grace: kept) */
    /* Cached MACs of the old network mean nothing on a new one. */
    for (size_t i = 0; i < ARP_ENTRIES; i++)
        if (arp_cache[i].dev == dev)
            arp_cache[i].used = false;
    if (address == 0) {
        klog_info("%s: IPv4 address released", dev->ifname);
        return;
    }
    klog_info("%s: IPv4 address %u.%u.%u.%u/%d%s, gateway %u.%u.%u.%u", dev->ifname,
              IP_ARGS(address), prefix_length(netmask), from_dhcp ? " (DHCP)" : "",
              IP_ARGS(gateway));
}

/* ------------------------------------------------------------- sending -- */

/* Send what is in `frame` after the Ethernet header (net lock held). */
static int send_ethernet(struct netdev *dev, const uint8_t *destination, uint16_t type,
                         size_t payload)
{
    memcpy(frame, destination, ETH_ALEN);
    memcpy(frame + 6, dev->mac, ETH_ALEN);
    put_be16(frame + 12, type);
    return netdev_transmit(dev, frame, ETH_HEADER + payload);
}

/* Put an IPv4 header in front of `payload` bytes at frame + 34 and send. */
static int send_ipv4(struct netdev *dev, const uint8_t *destination_mac, uint32_t source,
                     uint32_t destination, uint8_t protocol, size_t payload)
{
    uint8_t *ip = frame + ETH_HEADER;
    ip[0] = 0x45;                               /* version 4, 5 x 4 header bytes */
    ip[1] = 0;
    put_be16(ip + 2, (uint16_t)(20 + payload));
    put_be16(ip + 4, ip_next_id(source, destination, protocol));    /* K1062: ip.c */
    put_be16(ip + 6, 0);                        /* no fragments */
    ip[8] = IP_TTL;
    ip[9] = protocol;
    put_be16(ip + 10, 0);
    put_be32(ip + 12, source);
    put_be32(ip + 16, destination);
    put_be16(ip + 10, net_checksum(ip, 20));
    return send_ethernet(dev, destination_mac, ETHERTYPE_IPV4, 20 + payload);
}

/* K1063: we asked for `address` on `dev` (net lock held). */
static void arp_note_asked(struct netdev *dev, uint32_t address)
{
    int64_t now = (int64_t)timer_uptime_ms();
    size_t slot = 0;
    for (size_t i = 0; i < ARP_ASKED_SLOTS; i++) {
        if (arp_asked[i].asked_ms != 0 && arp_asked[i].dev == dev &&
            arp_asked[i].address == address) {
            slot = i;                           /* asked again: the newer time */
            break;
        }
        if (arp_asked[i].asked_ms < arp_asked[slot].asked_ms)
            slot = i;                           /* the oldest (or an unused one) */
    }
    arp_asked[slot].dev = dev;
    arp_asked[slot].address = address;
    arp_asked[slot].asked_ms = now != 0 ? now : 1;
}

/* K1063: did we ask for `address` on `dev` lately (net lock held)? */
static bool arp_was_asked(struct netdev *dev, uint32_t address)
{
    int64_t now = (int64_t)timer_uptime_ms();
    for (size_t i = 0; i < ARP_ASKED_SLOTS; i++)
        if (arp_asked[i].asked_ms != 0 && arp_asked[i].dev == dev &&
            arp_asked[i].address == address && now - arp_asked[i].asked_ms <= ARP_ASKED_MS)
            return true;
    return false;
}

static int send_arp(struct netdev *dev, uint16_t operation, const uint8_t *target_mac,
                    uint32_t target, const uint8_t *destination_mac)
{
    if (operation == 1)
        arp_note_asked(dev, target);            /* its answer may make an entry (K1063) */
    uint8_t *arp = frame + ETH_HEADER;
    put_be16(arp, 1);                           /* hardware: Ethernet */
    put_be16(arp + 2, ETHERTYPE_IPV4);          /* protocol: IPv4     */
    arp[4] = ETH_ALEN;
    arp[5] = 4;
    put_be16(arp + 6, operation);               /* 1 request, 2 reply */
    memcpy(arp + 8, dev->mac, ETH_ALEN);
    put_be32(arp + 14, dev->ip.address);
    memcpy(arp + 18, target_mac, ETH_ALEN);
    put_be32(arp + 24, target);
    return send_ethernet(dev, destination_mac, ETHERTYPE_ARP, 28);
}

int net_send_udp(struct netdev *dev, uint32_t source, uint32_t destination,
                 uint16_t source_port, uint16_t destination_port, const void *data,
                 size_t length)
{
    if (length > ETH_FRAME_MAX - ETH_HEADER - 20 - 8)
        return -EMSGSIZE;
    if (destination != IPV4_BROADCAST)
        return -EINVAL;                         /* (only DHCP uses UDP) */
    uint8_t *udp = frame + ETH_HEADER + 20;
    put_be16(udp, source_port);
    put_be16(udp + 2, destination_port);
    put_be16(udp + 4, (uint16_t)(8 + length));
    put_be16(udp + 6, 0);                       /* no checksum: allowed in IPv4 */
    memcpy(udp + 8, data, length);
    return send_ipv4(dev, broadcast_mac, source, destination, IP_PROTO_UDP, 8 + length);
}

/* ----------------------------------------------------------------- ARP -- */

/* Milliseconds since `e` was confirmed. */
static int64_t arp_age(const struct arp_entry *e, uint64_t now)
{
    return (int64_t)now - e->updated_ms;
}

static bool arp_expired(const struct arp_entry *e, uint64_t now)
{
    return arp_age(e, now) > ARP_LIFETIME_MS;
}

/* The entry for `address` on `dev`, expired or not (NULL: none). */
static struct arp_entry *arp_slot(struct netdev *dev, uint32_t address)
{
    for (size_t i = 0; i < ARP_ENTRIES; i++) {
        struct arp_entry *e = &arp_cache[i];
        if (e->used && e->dev == dev && e->address == address)
            return e;
    }
    return NULL;
}

/* The entry to send with: known and not expired. */
static struct arp_entry *arp_find(struct netdev *dev, uint32_t address)
{
    struct arp_entry *e = arp_slot(dev, address);
    return e != NULL && !arp_expired(e, timer_uptime_ms()) ? e : NULL;
}

/* An ARP warning, at most every ARP_WARN_MS (net lock held). */
static bool arp_may_warn(void)
{
    uint64_t now = timer_uptime_ms();
    if (arp_warned_ms != 0 && now - arp_warned_ms < ARP_WARN_MS)
        return false;
    arp_warned_ms = now;
    return true;
}

#define MAC_FORMAT "%02x:%02x:%02x:%02x:%02x:%02x"
#define MAC_ARGS(m) (m)[0], (m)[1], (m)[2], (m)[3], (m)[4], (m)[5]

/* A place for a new pair: a free entry, else an expired one, else the
 * oldest - but never a gateway's while there is another: a flood of ARP
 * requests from made-up addresses must not push out the entry every
 * packet to the Internet needs. The cache never grows: ARP_ENTRIES. */
static struct arp_entry *arp_victim(uint64_t now)
{
    struct arp_entry *e = NULL;
    for (size_t i = 0; i < ARP_ENTRIES; i++) {
        struct arp_entry *c = &arp_cache[i];
        if (!c->used)
            return c;
        if (c->address == c->dev->ip.gateway)
            continue;
        if (e == NULL || (arp_expired(c, now) && !arp_expired(e, now)) ||
            (arp_expired(c, now) == arp_expired(e, now) && c->updated_ms < e->updated_ms))
            e = c;
    }
    return e != NULL ? e : &arp_cache[0];       /* (all gateways: can't happen) */
}

/* K30: a challenge the old MAC let pass unanswered: the challenger has
 * the address now. Net lock held. */
static bool arp_challenge_lost(const struct arp_entry *e, uint64_t now)
{
    return e->challenged && (int64_t)now - e->challenge_ms >= ARP_CHALLENGE_MS &&
           e->updated_ms < e->challenge_ms;
}

static void arp_take(struct arp_entry *e, const uint8_t *mac, uint64_t now, bool release);

static void arp_learn(struct netdev *dev, uint32_t address, const uint8_t *mac, bool create)
{
    uint64_t now = timer_uptime_ms();
    struct arp_entry *e = arp_slot(dev, address);
    /* A pin on this network (K807, arppin.h) decides before K30's rules:
     * another MAC is refused whatever the entry's age; the pinned one is
     * simply confirmed (nothing to challenge). */
    const uint8_t *pinned = arppin_mac_locked(dev, address);
    if (pinned != NULL && memcmp(pinned, mac, ETH_ALEN) != 0) {
        arppin_refused_locked(dev, address, mac);
        return;
    }
    if (pinned != NULL) {
        if (e == NULL) {
            if (!create)
                return;
            e = arp_victim(now);
        }
        e->challenged = false;
    } else if (e == NULL) {
        if (!create)
            return;
        e = arp_victim(now);
        e->challenged = false;
    } else if (memcmp(e->mac, mac, ETH_ALEN) == 0) {
        if (e->challenged && arp_may_warn())
            klog_warn("%s: " MAC_FORMAT " still answers for %u.%u.%u.%u; " MAC_FORMAT
                      ", which claimed it, is not believed", dev->ifname, MAC_ARGS(mac),
                      IP_ARGS(address), MAC_ARGS(e->challenger));
        if (e->challenged)
            arp_refused++;
        e->challenged = false;          /* the old one answered: it stays */
    } else if (!arp_challenge_lost(e, now)) {
        if (arp_age(e, now) < ARP_FRESH_MS) {
            /* Another MAC for a machine that confirmed its own moments
             * ago: kept. RFC 826 would take the newer; that is exactly
             * what ARP spoofing relies on. */
            arp_refused++;
            if (arp_may_warn())
                klog_warn("%s: " MAC_FORMAT " claims %u.%u.%u.%u, which " MAC_FORMAT
                          " confirmed %ld ms ago; not believed (two machines with one "
                          "address, or someone pretending)", dev->ifname, MAC_ARGS(mac),
                          IP_ARGS(address), MAC_ARGS(e->mac), arp_age(e, now));
            return;
        }
        /* Not fresh: is the old one still there? Asked once, straight to
         * its MAC; until it answers or ARP_CHALLENGE_MS pass, the old
         * pair stays (K30). */
        if (!e->challenged) {
            e->challenged = true;
            e->challenge_ms = (int64_t)now;
            memcpy(e->challenger, mac, ETH_ALEN);
            send_arp(dev, 1, e->mac, address, e->mac);
        } else {
            memcpy(e->challenger, mac, ETH_ALEN);       /* the latest claim */
        }
        return;
    } else {
        memcpy(e->challenger, mac, ETH_ALEN);
    }
    if (e->used && e->dev == dev && e->address == address && e->challenged) {
        arp_take(e, e->challenger, now, true);
        return;
    }
    e->used = true;
    e->dev = dev;
    e->address = address;
    memcpy(e->mac, mac, ETH_ALEN);
    e->updated_ms = (int64_t)now;
    wait_queue_wake_all(&net_events);
    ip_arp_learned(dev, address, mac);          /* packets waiting for it go */
}

/* The old MAC stayed silent: the address goes to `mac`. The router's MAC
 * address changing happens (a new router, a failover) - and it is also
 * what ARP spoofing looks like: said every time, not rate limited (at
 * most once per challenge). `release`: send the packets waiting for it
 * (not from net_arp_lookup: its caller is building a frame of its own,
 * and nothing waits for an address that had a MAC). Net lock held. */
static void arp_take(struct arp_entry *e, const uint8_t *mac, uint64_t now, bool release)
{
    if (e->address == e->dev->ip.gateway)
        klog_warn("%s: the gateway %u.%u.%u.%u moved from " MAC_FORMAT " to " MAC_FORMAT
                  " (the old one didn't answer: a new router, or someone pretending to be "
                  "it)", e->dev->ifname, IP_ARGS(e->address), MAC_ARGS(e->mac), MAC_ARGS(mac));
    uint8_t taken[ETH_ALEN];
    memcpy(taken, mac, ETH_ALEN);
    memcpy(e->mac, taken, ETH_ALEN);
    e->challenged = false;
    e->updated_ms = (int64_t)now;
    wait_queue_wake_all(&net_events);
    if (release)
        ip_arp_learned(e->dev, e->address, taken);
}

/* One ARP packet (Ethernet header off; `length` what the frame held
 * after it - padding included, so at least 28 is all that is asked). */
static void arp_input(struct netdev *dev, const uint8_t *arp, size_t length)
{
    if (length < 28 || be16(arp) != 1 || be16(arp + 2) != ETHERTYPE_IPV4 ||
        arp[4] != ETH_ALEN || arp[5] != 4)
        return;
    uint16_t operation = be16(arp + 6);
    if (operation != 1 && operation != 2)
        return;                                 /* RARP and the rest: not ours */
    const uint8_t *sender_mac = arp + 8;
    uint32_t sender = be32(arp + 14);
    uint32_t target = be32(arp + 24);
    static const uint8_t zero_mac[ETH_ALEN];
    if (sender == 0 || (sender_mac[0] & 1) || memcmp(sender_mac, zero_mac, ETH_ALEN) == 0)
        return;                                 /* a probe, or nonsense */
    /* Nobody is 127.x, multicast or a broadcast address. */
    if ((sender >> 24) == 127 || (sender >> 28) >= 0xE || sender == IPV4_BROADCAST ||
        (dev->ip.address != 0 && dev->ip.netmask != 0 && dev->ip.netmask != 0xFFFFFFFFu &&
         sender == (dev->ip.address | ~dev->ip.netmask)))
        return;
    /* A machine claiming OUR address is a conflict, or an attack: never
     * learned (it would take the traffic meant for us), only reported. */
    if (dev->ip.address != 0 && sender == dev->ip.address) {
        if (memcmp(sender_mac, dev->mac, ETH_ALEN) != 0 && arp_may_warn())
            klog_warn("%s: another machine (" MAC_FORMAT ") says it has our address "
                      "%u.%u.%u.%u", dev->ifname, MAC_ARGS(sender_mac), IP_ARGS(sender));
        return;
    }
    bool for_us = dev->ip.address != 0 && target == dev->ip.address;
    /* RFC 826: refresh what we know (arp_learn, with K30's rules for a
     * pair we hold). A NEW pair only from a reply to us about an address
     * we asked for (K1063: never from a request, nor from a reply nobody
     * asked for - the first claim after the cache was emptied would stick)
     * - and so a busy network doesn't flush the cache either. A pin
     * (arp_learn) still makes its own pair from any packet. */
    bool answer = for_us && operation == 2 && arp_was_asked(dev, sender);
    if (for_us && !answer && arp_slot(dev, sender) == NULL &&
        arppin_mac_locked(dev, sender) == NULL)
        arp_unasked++;
    arp_learn(dev, sender, sender_mac,
              answer || (for_us && arppin_mac_locked(dev, sender) != NULL));
    if (for_us && operation == 1)
        send_arp(dev, 2, sender_mac, sender, sender_mac);
}

/* ---------------------------------------------------------- IPv4, ICMP -- */

static void icmp_input(struct netdev *dev, const uint8_t *eth, const uint8_t *ip,
                       const uint8_t *icmp, size_t length, uint32_t source, uint32_t destination)
{
    if (length < 8 || net_checksum(icmp, length) != 0)
        return;
    if (icmp[0] == 8 && icmp[1] == 0 && destination == dev->ip.address) {
        /* An echo request to us: send the same data back as a reply - if
         * the firewall lets pings in (firewall.h), and not more than
         * ECHO_REPLIES_PER_S a second (a flood gets no flood back). */
        size_t room = ETH_FRAME_MAX - ETH_HEADER - 20;
        if (length > room)
            return;
        if (fwguard_refuses(source))
            return;                             /* G7b: a blocked source (fwguard.h) */
        if (!firewall_allows_ping(dev->index, source)) {
            firewall_dropped(FIREWALL_ICMP, source, 0, destination, 0);
            return;
        }
        uint64_t now = timer_uptime_ms();
        if (echo_window_start == 0 || now - echo_window_start >= 1000) {
            echo_window_start = now;
            echo_window_count = 0;
        }
        if (++echo_window_count > ECHO_REPLIES_PER_S)
            return;
        uint8_t *reply = frame + ETH_HEADER + 20;
        memmove(reply, icmp, length);
        reply[0] = 0;
        put_be16(reply + 2, 0);
        put_be16(reply + 2, net_checksum(reply, length));
        send_ipv4(dev, eth + 6, dev->ip.address, source, IP_PROTO_ICMP, length);
        return;
    }
    if (icmp[0] == 0 && icmp[1] == 0) {
        uint16_t id = be16(icmp + 4), sequence = be16(icmp + 6);
        for (size_t i = 0; i < PING_SLOTS; i++) {
            struct ping_slot *p = &pings[i];
            if (p->used && !p->answered && p->id == id && p->sequence == sequence &&
                p->address == source) {
                p->answered = true;
                p->answered_ms = timer_uptime_ms();
                p->ttl = ip[8];
                p->bytes = (uint32_t)(length - 8);
                wait_queue_wake_all(&net_events);
            }
        }
    }
}

static void ipv4_input(struct netdev *dev, const uint8_t *eth, const uint8_t *ip, size_t length)
{
    if (length < 20 || (ip[0] >> 4) != 4)
        return;
    size_t header = (size_t)(ip[0] & 0xF) * 4;
    size_t total = be16(ip + 2);
    if (header < 20 || total < header || total > length || net_checksum(ip, header) != 0)
        return;
    if (be16(ip + 6) & 0x3FFF)
        return;                                 /* a fragment: not supported */
    uint32_t source = be32(ip + 12), destination = be32(ip + 16);
    const struct netdev_ipv4 *me = &dev->ip;
    bool to_us = me->address != 0 && destination == me->address;
    bool broadcast = destination == IPV4_BROADCAST ||
                     (me->address != 0 && me->netmask != 0 &&
                      destination == (me->address | ~me->netmask));
    const uint8_t *payload = ip + header;
    size_t payload_length = total - header;
    if (ip[9] == IP_PROTO_ICMP && to_us) {
        icmp_input(dev, eth, ip, payload, payload_length, source, destination);
    } else if (ip[9] == IP_PROTO_UDP && payload_length >= 8) {
        /* Before it has an address, an adapter takes DHCP answers sent
         * to the address being offered. */
        bool dhcp = be16(payload + 2) == 68 && be16(payload + 0) == 67;
        size_t udp_length = be16(payload + 4);
        if (udp_length < 8 || udp_length > payload_length)
            return;
        /* To netk, the network service (net/service.c), which reads it. */
        if (dhcp && (to_us || broadcast || me->address == 0))
            net_service_dhcp_received(dev->index, payload + 8, udp_length - 8);
    }
}

/* Every received frame (the "net" thread). IPv4 goes to ip.c first,
 * without the lock (inet.h explains the lock order); it hands ICMP echo
 * and DHCP back through net_ipv4_local(). */
static void net_receive(struct netdev *dev, const uint8_t *eth, size_t length)
{
    uint16_t type = be16(eth + 12);
    if (type == ETHERTYPE_IPV4) {
        ip_receive(dev, eth, length);
        return;
    }
    uint64_t flags = spin_lock_irqsave(&net_lock);
    if (type == ETHERTYPE_ARP)
        arp_input(dev, eth + ETH_HEADER, length - ETH_HEADER);
    else if (type == ETHERTYPE_IPV4)
        ipv4_input(dev, eth, eth + ETH_HEADER, length - ETH_HEADER);
    else
        __atomic_fetch_add(&dev->rx_dropped, 1, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&net_lock, flags);
}

void net_ipv4_local(struct netdev *dev, const uint8_t *eth, const uint8_t *ip, size_t length)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    ipv4_input(dev, eth, ip, length);
    spin_unlock_irqrestore(&net_lock, flags);
}

/* The stack's timers, on the "net" thread (netdev.c, THE NET THREAD'S
 * SLEEP): when the deadline this returned last comes, and whenever an
 * adapter changed. Addresses whose lease ended or whose link went down,
 * ARP waits, fragments. Renewing a lease is netk's; giving one up in
 * time is the kernel's, so it happens with netk gone too. Returns the
 * next deadline (uptime ms), UINT64_MAX for none. */
static uint64_t net_tick(uint64_t now_ms)
{
    uint64_t next = UINT64_MAX;
    uint64_t flags = spin_lock_irqsave(&net_lock);
    for (size_t i = 0; i < netdev_count(); i++) {
        struct netdev *dev = netdev_at(i);
        if (!dev->ip.from_dhcp || dev->ip.address == 0)
            continue;
        if (!dev->link_up) {
            net_set_address(dev, NULL);
        } else if (dev->ip.lease_end_ms != 0 && now_ms >= dev->ip.lease_end_ms) {
            klog_info("%s: the DHCP lease ran out", dev->ifname);
            net_set_address(dev, NULL);
        } else if (dev->ip.lease_end_ms != 0 && dev->ip.lease_end_ms < next) {
            next = dev->ip.lease_end_ms;
        }
    }
    uint64_t ip_next = ip_tick(now_ms);
    spin_unlock_irqrestore(&net_lock, flags);
    /* Outside net_lock: it takes its own lock and frees expired 64 KiB
     * reassembly buffers with interrupts on (G7). */
    uint64_t fragments = ip_reassembly_expire(now_ms);
    if (fragments < ip_next)
        ip_next = fragments;
    /* The firewall (G7b): timed rules that ended, the network's profile
     * when an adapter changed, audit summaries. Outside the locks. */
    uint64_t firewall_next = firewall_tick(now_ms);
    if (firewall_next < ip_next)
        ip_next = firewall_next;
    return ip_next < next ? ip_next : next;
}

void net_init(void)
{
    ip_init();                                  /* UDP, TCP, loopback (ip.c) */
    firewall_init();                            /* keeps the rules (firewall.c) */
    netdev_set_receiver(net_receive, net_tick);
}

/* ---------------------------------------------------------------- ping -- */

/* Which adapter, and which machine next, for `destination`? 0 or an error
 * (net lock held). */
static int route(uint32_t destination, struct netdev **dev_out, uint32_t *next_hop)
{
    size_t n = netdev_count();
    if (n == 0)
        return -ENODEV;
    /* The network-off switch (netaccess.h, P5): no way out but loopback,
     * which never comes here (ip.c, ip_is_local). */
    if (netaccess_is_off())
        return -ENETDOWN;
    bool any_link = false;
    for (size_t i = 0; i < n; i++) {
        struct netdev *dev = netdev_at(i);
        any_link |= dev->link_up;
        if (dev->link_up && dev->ip.address != 0 &&
            ((destination ^ dev->ip.address) & dev->ip.netmask) == 0) {
            *dev_out = dev;
            *next_hop = destination;
            return 0;
        }
    }
    for (size_t i = 0; i < n; i++) {
        struct netdev *dev = netdev_at(i);
        if (dev->link_up && dev->ip.address != 0 && dev->ip.gateway != 0) {
            *dev_out = dev;
            *next_hop = dev->ip.gateway;
            return 0;
        }
    }
    return any_link ? -ENETUNREACH : -ENETDOWN;
}

static bool is_own_address(uint32_t address)
{
    if ((address >> 24) == 127)
        return true;                            /* loopback: this machine */
    for (size_t i = 0; i < netdev_count(); i++)
        if (netdev_at(i)->ip.address == address)
            return true;
    return false;
}

static int send_echo(struct netdev *dev, const uint8_t *mac, uint32_t destination,
                     const struct ping_slot *p)
{
    uint8_t *icmp = frame + ETH_HEADER + 20;
    icmp[0] = 8;                                /* echo request */
    icmp[1] = 0;
    put_be16(icmp + 2, 0);
    put_be16(icmp + 4, p->id);
    put_be16(icmp + 6, p->sequence);
    for (int i = 0; i < NET_PING_PAYLOAD; i++)
        icmp[8 + i] = (uint8_t)(0x20 + i);      /* like other pings: " !\"#$%..." */
    put_be16(icmp + 2, net_checksum(icmp, 8 + NET_PING_PAYLOAD));
    return send_ipv4(dev, mac, dev->ip.address, destination, IP_PROTO_ICMP,
                     8 + NET_PING_PAYLOAD);
}

/* Sleep until woken or `deadline` (ticks); -EINTR if the program is being
 * killed. Net lock held (released while asleep). */
static int wait_event(uint64_t deadline)
{
    int err = wait_queue_wait_interruptible(&net_events, &net_lock, deadline);
    return err == -EINTR ? -EINTR : 0;
}

int net_ping(uint32_t address, uint64_t timeout_ms, struct net_ping_result *out)
{
    memset(out, 0, sizeof *out);
    if (address == 0 || address == IPV4_BROADCAST || (address >> 28) >= 0xE)
        return -EINVAL;                         /* nobody, everybody, multicast */
    if (timeout_ms > NET_PING_TIMEOUT_MAX)
        timeout_ms = NET_PING_TIMEOUT_MAX;
    /* The firewall's rules for what goes out (G7b): a block rule, or an
     * app's list, may refuse it (-EACCES). Before any lock. */
    int refused = firewall_outgoing(FIREWALL_ICMP, address, 0, true);
    if (refused < 0)
        return refused;
    uint64_t deadline = timer_deadline_ms(timeout_ms);

    uint64_t flags = spin_lock_irqsave(&net_lock);
    int err = 0;
    struct ping_slot *p = NULL;
    if (netdev_count() == 0) {
        err = -ENODEV;
        goto out;
    }
    uint16_t sequence = ++ping_sequence;
    if (is_own_address(address)) {
        /* Ourselves: no need to bother the network. */
        *out = (struct net_ping_result){ .address = address, .ttl = IP_TTL,
                                         .bytes = NET_PING_PAYLOAD, .sequence = sequence };
        goto out;
    }
    for (size_t i = 0; i < PING_SLOTS && p == NULL; i++)
        if (!pings[i].used)
            p = &pings[i];
    if (p == NULL) {
        err = -EAGAIN;                          /* many pings at once */
        goto out;
    }
    /* A random identifier: a machine that isn't on the path can't guess
     * it, so it can't fake the answer ("the host is up, 1 ms"). */
    uint16_t id;
    random_bytes(&id, sizeof id);
    *p = (struct ping_slot){ .used = true, .id = id, .sequence = sequence, .address = address };

    /* Find the next machine's MAC, asking by ARP every second - as every
     * other packet finds it (net_arp_lookup: a pin first, K807; a lost
     * K30 challenge), never the cache's raw entry. */
    struct netdev *dev;
    uint32_t next_hop;
    uint64_t next_ask = 0;
    uint8_t hop_mac[ETH_ALEN];
    for (;;) {
        if ((err = route(address, &dev, &next_hop)) < 0)
            goto out;
        const uint8_t *known = net_arp_lookup(dev, next_hop);
        if (known != NULL) {
            memcpy(hop_mac, known, ETH_ALEN);
            break;
        }
        if (timer_ticks() >= next_ask) {
            static const uint8_t unknown[ETH_ALEN];
            send_arp(dev, 1, unknown, next_hop, broadcast_mac);
            next_ask = timer_deadline_ms(ARP_RETRY_MS);
            if (timeout_ms == 0) {
                err = -ETIMEDOUT;               /* asked; not waiting */
                goto out;
            }
        }
        if (timer_ticks() >= deadline) {
            err = timeout_ms == 0 ? -ETIMEDOUT : -EHOSTUNREACH;
            goto out;
        }
        if ((err = wait_event(next_ask < deadline ? next_ask : deadline)) < 0)
            goto out;
    }

    /* Send the echo request and wait for its reply. */
    uint64_t sent_ms = timer_uptime_ms();
    if ((err = send_echo(dev, hop_mac, address, p)) < 0)
        goto out;
    if (timeout_ms == 0) {
        err = -ETIMEDOUT;                       /* sent; not waiting */
        goto out;
    }
    while (!p->answered) {
        if (timer_ticks() >= deadline) {
            err = -ETIMEDOUT;
            goto out;
        }
        if ((err = wait_event(deadline)) < 0)
            goto out;
    }
    *out = (struct net_ping_result){ .address = address, .ttl = p->ttl, .bytes = p->bytes,
                                     .sequence = sequence,
                                     .rtt_ms = (uint32_t)(p->answered_ms - sent_ms) };
out:
    if (p != NULL)
        p->used = false;
    spin_unlock_irqrestore(&net_lock, flags);
    return err;
}

/* For ip.c, net lock held: the way out for UDP and TCP. */
int net_route(uint32_t destination, struct netdev **dev, uint32_t *next_hop)
{
    return route(destination, dev, next_hop);
}

void net_arp_drop_other_locked(struct netdev *dev, uint32_t address,
                               const uint8_t mac[ETH_ALEN])
{
    struct arp_entry *e = arp_slot(dev, address);
    if (e != NULL && memcmp(e->mac, mac, ETH_ALEN) != 0)
        e->used = false;
}

bool net_arp_confirmed_locked(struct netdev *dev, uint32_t address, uint8_t mac[ETH_ALEN])
{
    struct arp_entry *e = arp_find(dev, address);
    if (e == NULL || e->challenged)
        return false;
    memcpy(mac, e->mac, ETH_ALEN);
    return true;
}

const uint8_t *net_arp_lookup(struct netdev *dev, uint32_t address)
{
    /* A pin on this network (K807): its MAC, at once and for good. */
    const uint8_t *pinned = arppin_mac_locked(dev, address);
    if (pinned != NULL) {
        /* An entry learned before the pin with another MAC goes now (the
         * pin also drops it when set, on the adapters registered then):
         * it must not come back when the pin is taken off. */
        net_arp_drop_other_locked(dev, address, pinned);
        return pinned;
    }
    /* A challenge the old MAC let pass: the challenger has it now (K30),
     * also when nobody says so again before the next packet goes. */
    struct arp_entry *slot = arp_slot(dev, address);
    uint64_t now = timer_uptime_ms();
    if (slot != NULL && arp_challenge_lost(slot, now))
        arp_take(slot, slot->challenger, now, false);
    struct arp_entry *e = arp_find(dev, address);
    return e != NULL ? e->mac : NULL;
}

void net_arp_request(struct netdev *dev, uint32_t address)
{
    static const uint8_t unknown[ETH_ALEN];
    send_arp(dev, 1, unknown, address, broadcast_mac);
}

void net_test_arp_input(struct netdev *dev, const uint8_t *arp, size_t length)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    arp_input(dev, arp, length);
    spin_unlock_irqrestore(&net_lock, flags);
}

void net_test_arp_age(struct netdev *dev, uint64_t ms)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    for (size_t i = 0; i < ARP_ENTRIES; i++)
        if (arp_cache[i].used && arp_cache[i].dev == dev) {
            arp_cache[i].updated_ms -= (int64_t)ms;
            arp_cache[i].challenge_ms -= (int64_t)ms;     /* K30: the same clock */
        }
    spin_unlock_irqrestore(&net_lock, flags);
}

void net_test_arp_ask(struct netdev *dev, uint32_t address)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    net_arp_request(dev, address);
    spin_unlock_irqrestore(&net_lock, flags);
}

uint64_t net_test_arp_unasked(void)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    uint64_t n = arp_unasked;
    spin_unlock_irqrestore(&net_lock, flags);
    return n;
}

uint64_t net_test_arp_refused(void)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    uint64_t n = arp_refused;
    spin_unlock_irqrestore(&net_lock, flags);
    return n;
}

void net_test_arp_forget(struct netdev *dev)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    for (size_t i = 0; i < ARP_ENTRIES; i++)
        if (arp_cache[i].dev == dev)
            arp_cache[i].used = false;
    for (size_t i = 0; i < ARP_ASKED_SLOTS; i++)
        if (arp_asked[i].dev == dev)
            arp_asked[i].asked_ms = 0;
    spin_unlock_irqrestore(&net_lock, flags);
}

/* -------------------------------------------------------------- status -- */

void net_get_status(struct net_status *out)
{
    memset(out, 0, sizeof *out);
    uint64_t flags = spin_lock_irqsave(&net_lock);
    out->generation = netdev_generation();
    size_t n = netdev_count();
    out->adapters = (uint32_t)n;
    out->unsupported = (uint32_t)netdev_unsupported_count();
    strlcpy(out->unsupported_name, netdev_unsupported_name(0), sizeof out->unsupported_name);
    if (netdev_wifi_present() || wifi_present())
        out->flags |= NET_STATUS_WIFI_PRESENT;
    out->primary = NET_NONE;
    int best = -1;                              /* 0 any, 1 link, 2 online */
    for (size_t i = 0; i < n; i++) {
        struct netdev *dev = netdev_at(i);
        int rank = !dev->link_up ? 0 : dev->ip.address == 0 ? 1 : 2;
        out->links_up += dev->link_up;
        if (rank > best) {
            best = rank;
            out->primary = (uint32_t)i;
            out->speed_mbps = dev->speed_mbps;
            out->ipv4 = dev->link_up ? dev->ip.address : 0;
            out->gateway = dev->link_up ? dev->ip.gateway : 0;
        }
    }
    if (out->primary != NET_NONE && netdev_at(out->primary)->wireless)
        out->flags |= NET_STATUS_WIFI_PRIMARY;
    static const uint32_t states[] = { NET_STATE_UNPLUGGED, NET_STATE_LINK_UP, NET_STATE_ONLINE };
    out->state = best < 0 ? NET_STATE_NO_ADAPTER : states[best];
    spin_unlock_irqrestore(&net_lock, flags);
}

bool net_get_adapter(size_t index, struct net_adapter_info *out)
{
    struct netdev *dev = netdev_at(index);
    if (dev == NULL)
        return false;
    memset(out, 0, sizeof *out);
    uint64_t flags = spin_lock_irqsave(&net_lock);
    out->index = dev->index;
    out->flags = (dev->link_up ? NET_ADAPTER_LINK_UP : 0) |
                 (dev->full_duplex ? NET_ADAPTER_FULL_DUPLEX : 0) |
                 (dev->ip.address ? NET_ADAPTER_IPV4 : 0) |
                 (dev->ip.from_dhcp ? NET_ADAPTER_DHCP : 0) |
                 /* wlan0 is told of every frame (netdev.h, event_driven): not
                  * polled, as a card with interrupts isn't. */
                 ((dev->has_irq && dev->interrupts) || dev->event_driven
                      ? NET_ADAPTER_INTERRUPTS : 0) |
                 (dev->wireless ? NET_ADAPTER_WIRELESS : 0);
    out->speed_mbps = dev->speed_mbps;
    out->ipv4 = dev->ip.address;
    out->netmask = dev->ip.netmask;
    out->gateway = dev->ip.gateway;
    out->dns = dev->ip.dns;
    uint64_t now = timer_uptime_ms();
    if (dev->ip.lease_end_ms > now)
        out->lease_seconds = (uint32_t)((dev->ip.lease_end_ms - now) / 1000);
    spin_unlock_irqrestore(&net_lock, flags);
    memcpy(out->mac, dev->mac, ETH_ALEN);
    strlcpy(out->ifname, dev->ifname, sizeof out->ifname);
    strlcpy(out->name, dev->name, sizeof out->name);
    strlcpy(out->driver, dev->driver, sizeof out->driver);
    strlcpy(out->location, dev->location, sizeof out->location);
#define READ(field) __atomic_load_n(&dev->field, __ATOMIC_RELAXED)
    out->rx_packets = READ(rx_packets);
    out->rx_bytes = READ(rx_bytes);
    out->tx_packets = READ(tx_packets);
    out->tx_bytes = READ(tx_bytes);
    out->rx_dropped = READ(rx_dropped);
    out->tx_dropped = READ(tx_dropped);
    out->rx_errors = READ(rx_errors);
    out->link_changes = READ(link_changes);
#undef READ
    return true;
}

/* ---------------------------------------------------------- SYS_NET (62) -- */

/*
 * The system call. As everywhere (proc/syscall.c), every argument is
 * hostile: the operation is checked, pointers are only used through
 * copy_to_user (a ping's result buffer is written BEFORE the ping goes out,
 * so a bad pointer costs nothing), the timeout is capped. Nothing is copied in: the program
 * passes numbers only.
 */
/* Changing the Wi-Fi connection is for root and for the person logged
 * in (at the desktop or console) - not for every program of any account. */
static bool may_change_wifi(void)
{
    struct cred c = cred_current();
    return c.uid == UID_ROOT || c.uid == account_session_uid();
}

/*
 * K1064: who may SEE the Wi-Fi - the networks heard (their BSSIDs and
 * signals locate the machine to within metres through the public Wi-Fi
 * maps), the saved networks (where the person has been), the joined
 * network's name and access point, and starting a scan. The code's own
 * K109 rule, as NET_WIFI_LOG and NET_REPORT's network name already have
 * it: root and the person logged in. Not another account's programs (a
 * second user, a service account); agents never reach these calls at
 * all (security/agents.c allows them NET_STATUS, NET_DNS and NET_PING
 * only). The calls refuse others with -EPERM (abi/net.h names this
 * rule); NET_WIFI_STATUS still says how the Wi-Fi is - its state,
 * signal and failure reason - but without the names
 * (NET_WIFI_FLAG_NAMES_HIDDEN), as NET_REPORT does.
 *
 * One more may read the status whole: the session's login screen while
 * nobody is logged in (it runs as `nobody` and shows the network like
 * the panel does: whoever sits at the machine sees it on the screen
 * anyway). As K770's layout rule: only the process sessionk started as
 * the login screen, as `nobody`, never an agent.
 */
bool net_wifi_visible_to(const struct cred *c, bool login_screen)
{
    if (c->agent != 0)
        return false;               /* (refused at the edge already; no grant covers it) */
    if (c->uid == UID_ROOT || c->uid == account_session_uid())
        return true;
    return login_screen && c->uid == UID_NOBODY && c->agent == 0;
}

bool net_may_see_wifi(void)
{
    struct cred c = cred_current();
    struct process *p = process_current();
    return net_wifi_visible_to(&c, p != NULL && session_is_login_screen(process_pid(p)));
}

/* SCAN, RESULTS and KNOWN: root and the person logged in. */
static bool may_see_wifi_names(void)
{
    struct cred c = cred_current();
    return net_wifi_visible_to(&c, false);
}

/* The state's own words, without a network's name (net_wifi_status_hide). */
static const char *wifi_state_words(uint32_t state)
{
    switch (state) {
    case NET_WIFI_DISCONNECTED: return "Not connected";
    case NET_WIFI_CONNECTING:   return "Connecting";
    case NET_WIFI_HANDSHAKE:    return "Checking the password";
    case NET_WIFI_CONNECTED:    return "Connected";
    default:                    return NULL;    /* (those messages name no network) */
    }
}

void net_wifi_status_hide(struct net_wifi_status *s)
{
    memset(s->bssid, 0, sizeof s->bssid);
    s->ssid_len = 0;
    memset(s->ssid, 0, sizeof s->ssid);
    /* The message may name the network ("Connected to Home", or the last
     * failure's "Home did not accept the password"): the state's words,
     * or the failure's kind, instead. */
    const char *words = wifi_state_words(s->state);
    if (s->flags & NET_WIFI_FLAG_FAILED)
        words = "The last attempt to connect failed";
    if (words != NULL) {
        memset(s->message, 0, sizeof s->message);
        strlcpy(s->message, words, sizeof s->message);
    }
    /* Said, so a program can tell "hidden from you" from "no network". */
    s->flags |= NET_WIFI_FLAG_NAMES_HIDDEN;
}

static int64_t wifi_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3)
{
    /* The network-off switch (netaccess.h): nothing joined, looked for or
     * switched on until the network is on again. */
    if (netaccess_is_off() &&
        (op == NET_WIFI_SCAN || op == NET_WIFI_CONNECT || (op == NET_WIFI_ENABLE && a1 == 1)))
        return -ENETDOWN;
    switch (op) {
    case NET_WIFI_STATUS: {
        struct net_wifi_status status;
        wifi_get_status(&status);
        if (!net_may_see_wifi())
            net_wifi_status_hide(&status);      /* K1064: the state, not the names */
        return copy_to_user((void *)a1, &status, sizeof status) < 0 ? -EFAULT : 0;
    }
    case NET_WIFI_SCAN:
        /* K1064: a scan is the way to the networks heard, and costs the
         * radio's power: as RESULTS. */
        return may_see_wifi_names() ? wifi_scan() : -EPERM;
    case NET_WIFI_RESULTS: {
        if (!may_see_wifi_names())
            return -EPERM;                      /* K1064: they locate the machine */
        uint64_t max = a2 > NET_WIFI_RESULTS_MAX ? NET_WIFI_RESULTS_MAX : a2;
        if (max > 0 && !user_range_ok(a1, max * sizeof(struct net_wifi_bss)))
            return -EFAULT;
        struct net_wifi_bss *list = kcalloc(NET_WIFI_RESULTS_MAX, sizeof *list);
        if (list == NULL)
            return -ENOMEM;
        size_t total = wifi_results(list, max);
        size_t n = total < max ? total : max;
        int64_t result = (int64_t)total;
        if (n > 0 && copy_to_user((void *)a1, list, n * sizeof *list) < 0)
            result = -EFAULT;
        kfree(list);
        return result;
    }
    case NET_WIFI_CONNECT: {
        if (!may_change_wifi())
            return -EPERM;
        struct net_wifi_connect request;
        if (copy_from_user(&request, (const void *)a1, sizeof request) < 0)
            return -EFAULT;
        int64_t result;
        request.passphrase[sizeof request.passphrase - 1] = '\0';
        /* Reserved bytes must be 0 (APPS-SDK.md, "Reserved fields"; G4b:
         * they were not looked at). */
        bool reserved_clear = true;
        for (size_t i = 0; i < sizeof request.reserved; i++)
            reserved_clear &= request.reserved[i] == 0;
        if (request.ssid_len == 0 || request.ssid_len > NET_WIFI_SSID_MAX ||
            (request.flags & ~NET_WIFI_CONNECT_SAVE) != 0 || !reserved_clear)
            result = -EINVAL;
        else
            result = wifi_connect((const uint8_t *)request.ssid, request.ssid_len,
                                  request.passphrase, request.flags & NET_WIFI_CONNECT_SAVE);
        secure_zero(&request, sizeof request);      /* the passphrase goes no further */
        return result;
    }
    case NET_WIFI_DISCONNECT:
        return may_change_wifi() ? wifi_disconnect() : -EPERM;
    case NET_WIFI_FORGET: {
        if (!may_change_wifi())
            return -EPERM;
        if (a2 == 0 || a2 > NET_WIFI_SSID_MAX)
            return -EINVAL;
        uint8_t ssid[NET_WIFI_SSID_MAX];
        if (copy_from_user(ssid, (const void *)a1, a2) < 0)
            return -EFAULT;
        return wifi_forget(ssid, a2);
    }
    case NET_WIFI_KNOWN: {
        if (!may_see_wifi_names())
            return -EPERM;                      /* K1064: where the person has been */
        uint64_t max = a2 > NET_WIFI_KNOWN_MAX ? NET_WIFI_KNOWN_MAX : a2;
        if (max > 0 && !user_range_ok(a1, max * sizeof(struct net_wifi_known)))
            return -EFAULT;
        struct net_wifi_known list[NET_WIFI_KNOWN_MAX];
        size_t total = wifi_known(list, max);
        size_t n = total < max ? total : max;
        if (n > 0 && copy_to_user((void *)a1, list, n * sizeof list[0]) < 0)
            return -EFAULT;
        return (int64_t)total;
    }
    case NET_WIFI_KNOWN_SET: {
        if (!may_change_wifi())
            return -EPERM;
        struct net_wifi_known in;
        if (copy_from_user(&in, (const void *)a1, sizeof in) < 0)
            return -EFAULT;
        if (in.ssid_len == 0 || in.ssid_len > NET_WIFI_SSID_MAX)
            return -EINVAL;
        return wifi_known_set((const uint8_t *)in.ssid, in.ssid_len,
                              in.flags & ~NET_WIFI_KNOWN_OPEN);
    }
    case NET_WIFI_ENABLE:
        if (!may_change_wifi())
            return -EPERM;
        if (a1 > 1)
            return -EINVAL;
        return wifi_enable(a1 == 1);
    case NET_WIFI_POWER_SAVE:
        if (!may_change_wifi())
            return -EPERM;
        if (a1 > 1)
            return -EINVAL;
        return wifi_set_power_save(a1 == 1);
    case NET_WIFI_LOG: {
        /* a3 = NET_WIFI_LOG_WITH_KERNEL: the kernel log follows (for a
         * bug report saved to a file by `wifi log save`). */
        if (a3 & ~(uint64_t)NET_WIFI_LOG_WITH_KERNEL)
            return -EINVAL;
        /* The whole kernel log tells a lot about the machine (accounts,
         * disks, addresses): root only, as HWINFO_LOG and `log`. */
        struct cred me = cred_current();
        if (a3 && !cred_is_root(&me))
            return -EPERM;
        /* The Wi-Fi log alone names this machine's MAC address and the
         * networks it joined and saw, which NET_INFO hides from others
         * (K109): the same rule (audit 2). */
        if (!may_change_wifi())
            return -EPERM;
        size_t max = WIFI_LOG_SIZE + 1 + (a3 ? NET_WIFI_LOG_KERNEL_MAX : 0);
        size_t size = a2 > max ? max : a2;
        if (size == 0)
            return 0;
        if (!user_range_ok(a1, size))
            return -EFAULT;
        char *text = kmalloc(size);
        if (text == NULL)
            return -ENOMEM;
        size_t n = wifi_log_text(text, size);
        if (a3 && n + 1 < size) {
            n += (size_t)ksnprintf(text + n, size - n, "\nThe kernel log\n==============\n");
            if (n + 1 < size)
                n += klog_history_text(text + n, size - n);
            if (n > size - 1)
                n = size - 1;
        }
        size_t copy = n + 1 <= size ? n + 1 : size;
        int64_t result = copy_to_user((void *)a1, text, copy) < 0 ? -EFAULT : (int64_t)n;
        kfree(text);
        return result;
    }
    default:
        return -EINVAL;
    }
}

/* The name servers and domain of the first adapter whose address came
 * with them (net lock held). */
static void net_get_dns(struct net_dns_info *out)
{
    memset(out, 0, sizeof *out);
    out->adapter = NET_NONE;
    for (size_t i = 0; i < netdev_count(); i++) {
        struct netdev *dev = netdev_at(i);
        if (!dev->link_up || dev->ip.address == 0 || dev->ip.dns_count == 0)
            continue;
        out->adapter = dev->index;
        out->count = dev->ip.dns_count;
        memcpy(out->servers, dev->ip.dns_servers, sizeof dev->ip.dns_servers);
        memcpy(out->domain, dev->ip.domain, sizeof dev->ip.domain);
        return;
    }
}

void net_get_dns_info(struct net_dns_info *out)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    net_get_dns(out);
    spin_unlock_irqrestore(&net_lock, flags);
}

int64_t net_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
    if (op >= NET_SVC_FIRST && op <= NET_SVC_LAST)
        return net_service_syscall(op, a1, a2, a3, a4);
    if (op >= NET_WIFI_STATUS && op <= NET_WIFI_POWER_SAVE)
        return wifi_syscall(op, a1, a2, a3);
    if (op >= NET_FW_STATUS && op <= 63)
        return firewall_syscall(op, a1, a2, a3);
    if (op >= NET_REPORT && op <= NET_CONN_LOG2)
        return netaccess_syscall(op, a1, a2, a3);
    if (op >= NET_GUARD_FIRST && op <= NET_GUARD_LAST)     /* G7b (fwguard.h) */
        return fwguard_syscall(op, a1, a2);
    if (op >= NET_APP_FIRST && op <= NET_APP_LAST)         /* G7b (netlog.h) */
        return netaccess_syscall(op, a1, a2, a3);
    switch (op) {
    case NET_STATUS: {
        struct net_status status;
        net_get_status(&status);
        return copy_to_user((void *)a1, &status, sizeof status) < 0 ? -EFAULT : 0;
    }
    case NET_INFO: {
        uint64_t max = a2;
        if (max > NET_ADAPTERS_MAX)
            max = NET_ADAPTERS_MAX;
        if (max > 0 && !user_range_ok(a1, max * sizeof(struct net_adapter_info)))
            return -EFAULT;
        size_t n = netdev_count();
        struct cred me = cred_current();
        for (size_t i = 0; i < n && i < max; i++) {
            struct net_adapter_info info;
            if (!net_get_adapter(i, &info))
                break;
            /* The MAC address names this machine on every network it
             * joins: root's only, as SYS_HWINFO's serial numbers (K109). */
            if (!cred_is_root(&me)) {
                memset(info.mac, 0, sizeof info.mac);
                info.flags |= NET_ADAPTER_MAC_HIDDEN;
            }
            if (copy_to_user((struct net_adapter_info *)a1 + i, &info, sizeof info) < 0)
                return -EFAULT;
        }
        return (int64_t)n;
    }
    case NET_DNS: {
        struct net_dns_info dns;
        uint64_t flags = spin_lock_irqsave(&net_lock);
        net_get_dns(&dns);
        spin_unlock_irqrestore(&net_lock, flags);
        return copy_to_user((void *)a1, &dns, sizeof dns) < 0 ? -EFAULT : 0;
    }
    case NET_PING: {
        if (a1 > 0xFFFFFFFFu)
            return -EINVAL;
        int refused = netaccess_check("a ping");     /* FR-05 (netaccess.h) */
        if (refused < 0)
            return refused;
        /* Zeros first: proves `out` is writable before anything is sent. */
        struct net_ping_result result;
        memset(&result, 0, sizeof result);
        if (copy_to_user((void *)a3, &result, sizeof result) < 0)
            return -EFAULT;
        int err = net_ping((uint32_t)a1, a2, &result);
        if (err < 0)
            return err;
        return copy_to_user((void *)a3, &result, sizeof result) < 0 ? -EFAULT : 0;
    }
    default:
        return -EINVAL;
    }
}
