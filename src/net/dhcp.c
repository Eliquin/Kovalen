/*
 * dhcp.c - asking the network for an address (DHCP, RFC 2131).
 *
 * A new machine on a network knows nothing - not even its own IPv4
 * address. So it shouts (UDP broadcast, from address 0.0.0.0, port 68 to
 * port 67), and a DHCP server - the home router, or QEMU's built-in one -
 * answers. Four messages, all carrying a random transaction id (`xid`)
 * so answers can be matched to questions:
 *
 *   DISCOVER  client -> everyone   "I'm 52:54:00:12:34:56, any address?"
 *   OFFER     server -> client     "you could have 10.0.2.15"
 *   REQUEST   client -> everyone   "I take 10.0.2.15 from server 10.0.2.2"
 *                                  (broadcast: other servers see it too)
 *   ACK       server -> client     "it's yours for 24 hours; your router
 *                                  is 10.0.2.2, the name server 10.0.2.3"
 *
 * The address is LEASED: halfway through the lease (T1) we ask the server
 * again to extend it; if the lease runs out without an answer, the address
 * is given up and we start over. When the cable is pulled the address is
 * given up at once (the next network may be a different one) and asked
 * for again when the link comes back.
 *
 * Messages that go unanswered are sent again after 2, 4, 8, 16, 16, ...
 * seconds (a few seconds of randomness would be kinder to a big network;
 * ours are small). Everything here runs with the net lock held, on the
 * "net" thread.
 */
#include "net/net.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/klog.h"

#define PORT_SERVER     67
#define PORT_CLIENT     68
#define MAGIC_COOKIE    0x63825363u
#define MESSAGE_SIZE    300             /* BOOTP's minimum; some servers insist */
#define RENEW_RETRY_MS  10000
#define MAX_BACKOFF_MS  16000
#define LEASE_MIN_S     60              /* shorter leases are taken as this:
                                         * a 1-second lease would have us
                                         * asking again all the time      */

#define DHCP_DISCOVER   1
#define DHCP_OFFER      2
#define DHCP_REQUEST    3
#define DHCP_ACK        5
#define DHCP_NAK        6

#define OPT_PAD         0
#define OPT_NETMASK     1
#define OPT_ROUTER      3
#define OPT_DNS         6
#define OPT_HOSTNAME    12
#define OPT_DOMAIN      15
#define OPT_REQUESTED   50
#define OPT_LEASE       51
#define OPT_TYPE        53
#define OPT_SERVER      54
#define OPT_PARAMETERS  55
#define OPT_RENEWAL     58
#define OPT_END         255

enum state { OFF, SELECTING, REQUESTING, BOUND, RENEWING };

struct client {
    enum state state;
    uint32_t xid;
    uint32_t offered, server;           /* from the OFFER                     */
    uint32_t attempts;
    uint64_t started_ms;                /* of this exchange ("secs" field)    */
    uint64_t retry_ms;                  /* send again then                    */
    uint64_t renew_ms, lease_end_ms;
    /* From the ACK: where to ask for names (abi/net.h, NET_DNS). */
    uint32_t dns[NET_DNS_SERVERS_MAX];
    uint32_t dns_count;
    char     domain[NET_DOMAIN_MAX];
};
static struct client clients[NET_ADAPTERS_MAX];

static uint64_t backoff_ms(uint32_t attempts)
{
    uint64_t ms = 2000ull << (attempts < 4 ? attempts : 4);
    return ms < MAX_BACKOFF_MS ? ms : MAX_BACKOFF_MS;
}

static void send_message(struct netdev *dev, struct client *c, uint8_t type, uint64_t now_ms)
{
    uint8_t m[MESSAGE_SIZE];
    memset(m, 0, sizeof m);
    m[0] = 1;                                   /* a request (BOOTP's "op")    */
    m[1] = 1;                                   /* Ethernet                    */
    m[2] = ETH_ALEN;
    put_be32(m + 4, c->xid);
    uint64_t seconds = (now_ms - c->started_ms) / 1000;
    put_be16(m + 8, (uint16_t)(seconds > 0xFFFF ? 0xFFFF : seconds));
    put_be16(m + 10, 0x8000);                   /* "broadcast your answer": we
                                                 * can't receive unicast yet */
    if (c->state == RENEWING)
        put_be32(m + 12, dev->ip.address);      /* ciaddr: the address we have */
    memcpy(m + 28, dev->mac, ETH_ALEN);         /* chaddr */
    put_be32(m + 236, MAGIC_COOKIE);
    uint8_t *o = m + 240;
    *o++ = OPT_TYPE; *o++ = 1; *o++ = type;
    if (type == DHCP_REQUEST && c->state == REQUESTING) {
        *o++ = OPT_REQUESTED; *o++ = 4; put_be32(o, c->offered); o += 4;
        *o++ = OPT_SERVER; *o++ = 4; put_be32(o, c->server); o += 4;
    }
    *o++ = OPT_PARAMETERS; *o++ = 5;
    *o++ = OPT_NETMASK; *o++ = OPT_ROUTER; *o++ = OPT_DNS; *o++ = OPT_DOMAIN; *o++ = OPT_LEASE;
    *o++ = OPT_HOSTNAME; *o++ = 7;
    memcpy(o, "learnos", 7);
    o += 7;
    *o++ = OPT_END;
    net_send_udp(dev, c->state == RENEWING ? dev->ip.address : 0, IPV4_BROADCAST,
                 PORT_CLIENT, PORT_SERVER, m, sizeof m);
}

static void start_discover(struct netdev *dev, struct client *c, uint64_t now_ms)
{
    c->state = SELECTING;
    random_bytes(&c->xid, sizeof c->xid);
    c->attempts = 0;
    c->started_ms = now_ms;
    c->retry_ms = now_ms + backoff_ms(0);
    send_message(dev, c, DHCP_DISCOVER, now_ms);
}

/* A domain name from option 15, if it is one: letters, digits, '-' and
 * '.', no empty labels; trailing dots and NULs (some servers add one)
 * dropped. Anything else is ignored rather than passed on. */
static void take_domain(struct client *c, const uint8_t *v, size_t size)
{
    while (size > 0 && (v[size - 1] == 0 || v[size - 1] == '.'))
        size--;
    c->domain[0] = '\0';
    if (size == 0 || size >= NET_DOMAIN_MAX || v[0] == '.')
        return;
    for (size_t i = 0; i < size; i++) {
        char ch = (char)v[i];
        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '-' || (ch == '.' && v[i - 1] != '.');
        if (!ok)
            return;
    }
    memcpy(c->domain, v, size);
    c->domain[size] = '\0';
}

/* Up to NET_DNS_SERVERS_MAX servers from option 6 (4 bytes each). */
static void take_dns(struct client *c, const uint8_t *v, size_t size)
{
    c->dns_count = 0;
    for (size_t i = 0; i + 4 <= size && c->dns_count < NET_DNS_SERVERS_MAX; i += 4) {
        uint32_t a = be32(v + i);
        if (a != 0 && a != IPV4_BROADCAST && (a >> 28) < 0xE && (a >> 24) != 127)
            c->dns[c->dns_count++] = a;
    }
}

void dhcp_get_dns(struct net_dns_info *out)
{
    memset(out, 0, sizeof *out);
    out->adapter = NET_NONE;
    for (size_t i = 0; i < netdev_count(); i++) {
        struct netdev *dev = netdev_at(i);
        struct client *c = &clients[dev->index];
        if (!dev->link_up || dev->ip.address == 0 || !dev->ip.from_dhcp ||
            c->state == OFF || c->dns_count == 0)
            continue;
        out->adapter = dev->index;
        out->count = c->dns_count;
        memcpy(out->servers, c->dns, sizeof c->dns);
        memcpy(out->domain, c->domain, sizeof c->domain);
        return;
    }
}

void dhcp_tick(struct netdev *dev, uint64_t now_ms)
{
    struct client *c = &clients[dev->index];
    if (!dev->link_up) {
        if (c->state != OFF) {
            c->state = OFF;
            if (dev->ip.from_dhcp)
                net_set_address(dev, 0, 0, 0, 0, 0, false);
        }
        return;
    }
    switch (c->state) {
    case OFF:
        start_discover(dev, c, now_ms);
        break;
    case SELECTING:
    case REQUESTING:
        if (now_ms < c->retry_ms)
            break;
        if (++c->attempts > 4 && c->state == REQUESTING) {
            start_discover(dev, c, now_ms);    /* the server went quiet */
            break;
        }
        c->retry_ms = now_ms + backoff_ms(c->attempts);
        send_message(dev, c, c->state == SELECTING ? DHCP_DISCOVER : DHCP_REQUEST, now_ms);
        break;
    case BOUND:
        if (now_ms < c->renew_ms)
            break;
        c->state = RENEWING;
        random_bytes(&c->xid, sizeof c->xid);
        c->started_ms = now_ms;
        c->retry_ms = now_ms + RENEW_RETRY_MS;
        send_message(dev, c, DHCP_REQUEST, now_ms);
        break;
    case RENEWING:
        if (c->lease_end_ms != 0 && now_ms >= c->lease_end_ms) {
            klog_info("%s: the DHCP lease ran out", dev->ifname);
            net_set_address(dev, 0, 0, 0, 0, 0, false);
            start_discover(dev, c, now_ms);
        } else if (now_ms >= c->retry_ms) {
            c->retry_ms = now_ms + RENEW_RETRY_MS;
            send_message(dev, c, DHCP_REQUEST, now_ms);
        }
        break;
    }
}

/* Could `a` be a machine's own address? Not nobody (0.x), not loopback,
 * multicast or the broadcast address. */
static bool host_address(uint32_t a)
{
    return (a >> 24) != 0 && (a >> 24) != 127 && (a >> 28) < 0xE && a != IPV4_BROADCAST;
}

/* An answer from a server (port 67 -> 68). Trust nothing in it.
 *
 * What a hostile machine on the network can do here, and what not: one
 * that sees our broadcasts (anyone on the same network) can answer
 * faster than the real server - DHCP has no authentication, so that is
 * a residual risk (PLAN.md K31). What it can't do is make us take
 * nonsense: addresses must be real host addresses, the netmask a real
 * one no wider than a /8, the gateway on our network, the lease at least
 * LEASE_MIN_S; and once we chose a server (its OFFER), only that server
 * can ACK or NAK - so a third machine can't knock our address away with
 * a forged NAK. */
void dhcp_receive(struct netdev *dev, const uint8_t *m, size_t length, uint64_t now_ms)
{
    struct client *c = &clients[dev->index];
    if (length < 240 || m[0] != 2 || m[1] != 1 || m[2] != ETH_ALEN ||
        be32(m + 4) != c->xid || memcmp(m + 28, dev->mac, ETH_ALEN) != 0 ||
        be32(m + 236) != MAGIC_COOKIE || c->state == OFF || c->state == BOUND)
        return;
    uint8_t type = 0;
    uint32_t server = 0, netmask = 0, router = 0, dns = 0, lease = 0, renewal = 0;
    const uint8_t *dns_option = NULL, *domain_option = NULL;
    size_t dns_size = 0, domain_size = 0;
    for (size_t i = 240; i < length;) {
        uint8_t option = m[i++];
        if (option == OPT_END)
            break;
        if (option == OPT_PAD)
            continue;
        if (i >= length || i + 1 + m[i] > length)
            return;                             /* runs off the end: drop it all */
        uint8_t size = m[i++];
        const uint8_t *v = m + i;
        i += size;
        switch (option) {
        case OPT_TYPE:    if (size == 1) type = v[0]; break;
        case OPT_SERVER:  if (size == 4) server = be32(v); break;
        case OPT_NETMASK: if (size == 4) netmask = be32(v); break;
        case OPT_ROUTER:  if (size >= 4) router = be32(v); break;
        case OPT_DNS:     if (size >= 4) { dns = be32(v); dns_option = v; dns_size = size; } break;
        case OPT_DOMAIN:  domain_option = v; domain_size = size; break;
        case OPT_LEASE:   if (size == 4) lease = be32(v); break;
        case OPT_RENEWAL: if (size == 4) renewal = be32(v); break;
        default: break;
        }
    }
    uint32_t yours = be32(m + 16);              /* yiaddr */

    /* After the OFFER we only listen to the server we chose. */
    if ((type == DHCP_ACK || type == DHCP_NAK) && server != c->server)
        return;
    if (type == DHCP_OFFER && c->state == SELECTING) {
        if (!host_address(yours) || !host_address(server))
            return;
        c->offered = yours;
        c->server = server;
        c->state = REQUESTING;
        c->attempts = 0;
        c->retry_ms = now_ms + backoff_ms(0);
        send_message(dev, c, DHCP_REQUEST, now_ms);
    } else if (type == DHCP_ACK && (c->state == REQUESTING || c->state == RENEWING)) {
        if (!host_address(yours))
            return;
        /* A netmask must be ones then zeros; without one, assume a /24.
         * Wider than a /8 is nonsense too (it would put half the Internet
         * "on our network", to be asked for by ARP): also a /24. */
        if (netmask == 0 || (~netmask & (~netmask + 1)) != 0 || (netmask >> 24) != 0xFF)
            netmask = 0xFFFFFF00u;
        /* Our address can't be the network's own or its broadcast address. */
        if (netmask < 0xFFFFFFFEu && ((yours & ~netmask) == 0 || (yours | netmask) == ~0u))
            return;
        if (router != 0 && (((router ^ yours) & netmask) != 0 || router == yours ||
                            !host_address(router) || (router | netmask) == ~0u))
            router = 0;                         /* a gateway we can't (or mustn't) use */
        uint64_t lease_end = 0;                 /* 0xFFFFFFFF: forever */
        if (lease == 0)
            lease = 24 * 3600;
        if (lease < LEASE_MIN_S)
            lease = LEASE_MIN_S;
        if (lease != 0xFFFFFFFFu)
            lease_end = now_ms + (uint64_t)lease * 1000;
        if (renewal == 0 || renewal >= lease)
            renewal = lease / 2;
        c->renew_ms = lease_end ? now_ms + (uint64_t)renewal * 1000 : UINT64_MAX;
        c->lease_end_ms = lease_end;
        c->state = BOUND;
        take_dns(c, dns_option, dns_size);
        take_domain(c, domain_option, domain_size);
        (void)dns;                              /* (take_dns checked them) */
        net_set_address(dev, yours, netmask, router, c->dns_count > 0 ? c->dns[0] : 0,
                        lease_end, true);
    } else if (type == DHCP_NAK && (c->state == REQUESTING || c->state == RENEWING)) {
        klog_info("%s: the DHCP server refused the address; asking again", dev->ifname);
        if (dev->ip.from_dhcp)
            net_set_address(dev, 0, 0, 0, 0, 0, false);
        start_discover(dev, c, now_ms);
    }
}
