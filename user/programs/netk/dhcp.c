/*
 * dhcp.c - asking the network for an address (DHCP, RFC 2131). Moved out
 * of the kernel (it was src/net/dhcp.c) with the same rules.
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
 * again to extend it. If the lease runs out without an answer, the kernel
 * drops the address itself (so it does even while netk is not running),
 * and we start over. When the link goes down the kernel drops it too (the
 * next network may be a different one); we ask again when the link is
 * back.
 *
 * Messages that go unanswered are sent again after 2, 4, 8, 16, 16, ...
 * seconds. The kernel sends and receives for us (NET_SVC_DHCP_SEND, the
 * DHCP events) and checks every address we give it once more.
 */
#include "netk.h"

#define MESSAGE_SIZE    300             /* BOOTP's minimum; some servers insist */
#define MAGIC_COOKIE    0x63825363u
#define RENEW_RETRY_MS  10000
#define MAX_BACKOFF_MS  16000
#define RENEWAL_MIN_S   (LEASE_MIN_S / 2)  /* the soonest renewal: half the least */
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
    bool     known;                     /* the kernel told us about it   */
    uint8_t  mac[6];
    uint32_t address;                   /* the kernel's, when ours        */
    uint32_t xid;
    uint32_t offered, server;           /* from the OFFER                 */
    uint32_t attempts;
    uint64_t started_ms;                /* of this exchange ("secs" field) */
    uint64_t retry_ms;                  /* send again then                */
    uint64_t renew_ms, lease_end_ms;    /* lease_end 0: forever           */
};
static struct client clients[NET_ADAPTERS_MAX];

static uint64_t backoff_ms(uint32_t attempts)
{
    uint64_t ms = 2000ull << (attempts < 4 ? attempts : 4);
    return ms < MAX_BACKOFF_MS ? ms : MAX_BACKOFF_MS;
}

static void ip_text(uint32_t a, char out[16])
{
    snprintf(out, 16, "%u.%u.%u.%u", a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF);
}

static void send_message(uint32_t index, struct client *c, uint8_t type, uint64_t now_ms)
{
    uint8_t m[MESSAGE_SIZE];
    memset(m, 0, sizeof m);
    m[0] = 1;                                   /* a request (BOOTP's "op")    */
    m[1] = 1;                                   /* Ethernet                    */
    m[2] = 6;
    netk_put_be32(m + 4, c->xid);
    uint64_t seconds = (now_ms - c->started_ms) / 1000;
    netk_put_be16(m + 8, (uint16_t)(seconds > 0xFFFF ? 0xFFFF : seconds));
    netk_put_be16(m + 10, 0x8000);              /* "broadcast your answer": the
                                                 * kernel takes unicast before
                                                 * there is an address, but
                                                 * not every server sends it */
    bool renewing = c->state == RENEWING && c->address != 0;
    if (renewing)
        netk_put_be32(m + 12, c->address);      /* ciaddr: the address we have */
    memcpy(m + 28, c->mac, 6);                  /* chaddr */
    netk_put_be32(m + 236, MAGIC_COOKIE);
    uint8_t *o = m + 240;
    *o++ = OPT_TYPE; *o++ = 1; *o++ = type;
    if (type == DHCP_REQUEST && c->state == REQUESTING) {
        *o++ = OPT_REQUESTED; *o++ = 4; netk_put_be32(o, c->offered); o += 4;
        *o++ = OPT_SERVER; *o++ = 4; netk_put_be32(o, c->server); o += 4;
    }
    *o++ = OPT_PARAMETERS; *o++ = 5;
    *o++ = OPT_NETMASK; *o++ = OPT_ROUTER; *o++ = OPT_DNS; *o++ = OPT_DOMAIN; *o++ = OPT_LEASE;
    *o++ = OPT_HOSTNAME; *o++ = 7;
    memcpy(o, "kovalen", 7);
    o += 7;
    *o++ = OPT_END;
    int err = netk_io->dhcp_send(index, m, sizeof m, renewing ? c->address : 0);
    if (err < 0)
        netk_log("adapter %u: a DHCP message could not be sent (%s)", index,
                 error_name(-err));
}

static void start_discover(uint32_t index, struct client *c, uint64_t now_ms)
{
    c->state = SELECTING;
    netk_io->random(&c->xid, sizeof c->xid);
    c->attempts = 0;
    c->started_ms = now_ms;
    c->retry_ms = now_ms + backoff_ms(0);
    send_message(index, c, DHCP_DISCOVER, now_ms);
}

/* Give the kernel's address back (a NAK, or an answer it refused). */
static void release(uint32_t index, struct client *c)
{
    if (c->address == 0)
        return;
    struct net_svc_address a;
    memset(&a, 0, sizeof a);
    a.adapter = index;
    netk_io->address(&a);
    c->address = 0;
}

void dhcp_adapter(uint32_t index, const struct net_svc_adapter *s, uint64_t now_ms)
{
    if (index >= NET_ADAPTERS_MAX)
        return;
    struct client *c = &clients[index];
    bool mac_changed = c->known && memcmp(c->mac, s->mac, 6) != 0;
    c->known = true;
    memcpy(c->mac, s->mac, 6);
    c->address = (s->flags & NET_SVC_ADAPTER_FROM_DHCP) ? s->address : 0;
    if (!(s->flags & NET_SVC_ADAPTER_LINK)) {
        if (c->state != OFF)
            netk_log("adapter %u: link down; asking for an address when it is back", index);
        c->state = OFF;
        return;
    }
    if (c->state == OFF || mac_changed) {
        start_discover(index, c, now_ms);
        return;
    }
    /* The kernel dropped our address (its lease ran out): start over. */
    if ((c->state == BOUND || c->state == RENEWING) && c->address == 0) {
        netk_log("adapter %u: the address is gone; asking for a new one", index);
        start_discover(index, c, now_ms);
    }
}

uint64_t dhcp_tick(uint64_t now_ms)
{
    uint64_t next = UINT64_MAX;
    for (uint32_t i = 0; i < NET_ADAPTERS_MAX; i++) {
        struct client *c = &clients[i];
        switch (c->state) {
        case OFF:
            break;
        case SELECTING:
        case REQUESTING:
            if (now_ms >= c->retry_ms) {
                if (++c->attempts > 4 && c->state == REQUESTING) {
                    start_discover(i, c, now_ms);       /* the server went quiet */
                } else {
                    c->retry_ms = now_ms + backoff_ms(c->attempts);
                    send_message(i, c, c->state == SELECTING ? DHCP_DISCOVER : DHCP_REQUEST,
                                 now_ms);
                }
            }
            next = c->retry_ms < next ? c->retry_ms : next;
            break;
        case BOUND:
            if (now_ms >= c->renew_ms) {
                c->state = RENEWING;
                netk_io->random(&c->xid, sizeof c->xid);
                c->started_ms = now_ms;
                c->retry_ms = now_ms + RENEW_RETRY_MS;
                send_message(i, c, DHCP_REQUEST, now_ms);
                next = c->retry_ms < next ? c->retry_ms : next;
            } else {
                next = c->renew_ms < next ? c->renew_ms : next;
            }
            break;
        case RENEWING:
            if (c->lease_end_ms != 0 && now_ms >= c->lease_end_ms) {
                netk_log("adapter %u: the DHCP lease ran out", i);
                release(i, c);
                start_discover(i, c, now_ms);
            } else if (now_ms >= c->retry_ms) {
                c->retry_ms = now_ms + RENEW_RETRY_MS;
                send_message(i, c, DHCP_REQUEST, now_ms);
            }
            next = c->retry_ms < next ? c->retry_ms : next;
            if (c->lease_end_ms != 0 && c->lease_end_ms < next)
                next = c->lease_end_ms;
            break;
        }
    }
    return next;
}

/* Could `a` be a machine's own address? Not nobody (0.x), not loopback,
 * multicast or the broadcast address. */
static bool host_address(uint32_t a)
{
    return (a >> 24) != 0 && (a >> 24) != 127 && (a >> 28) < 0xE && a != NETK_BROADCAST;
}

/* A domain name from option 15, if it is one: letters, digits, '-' and
 * '.', no empty labels; trailing dots and NULs (some servers add one)
 * dropped. Anything else is ignored rather than passed on. */
static void take_domain(char out[NET_DOMAIN_MAX], const uint8_t *v, size_t size)
{
    out[0] = '\0';
    while (size > 0 && (v[size - 1] == 0 || v[size - 1] == '.'))
        size--;
    if (size == 0 || size >= NET_DOMAIN_MAX || v[0] == '.')
        return;
    for (size_t i = 0; i < size; i++) {
        char ch = (char)v[i];
        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '-' || (ch == '.' && v[i - 1] != '.');
        if (!ok)
            return;
    }
    memcpy(out, v, size);
    out[size] = '\0';
}

/* Up to NET_DNS_SERVERS_MAX servers from option 6 (4 bytes each). */
static uint32_t take_dns(uint32_t out[NET_DNS_SERVERS_MAX], const uint8_t *v, size_t size)
{
    uint32_t count = 0;
    for (size_t i = 0; i + 4 <= size && count < NET_DNS_SERVERS_MAX; i += 4) {
        uint32_t a = netk_be32(v + i);
        if (host_address(a))
            out[count++] = a;
    }
    return count;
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
 * a forged NAK. What it can no longer do at all is crash the kernel with
 * a malformed one: the worst is that netk crashes and starts again. */
void dhcp_receive(uint32_t index, const uint8_t *m, size_t length, uint64_t now_ms)
{
    if (index >= NET_ADAPTERS_MAX)
        return;
    struct client *c = &clients[index];
    if (length < 240 || m[0] != 2 || m[1] != 1 || m[2] != 6 ||
        netk_be32(m + 4) != c->xid || memcmp(m + 28, c->mac, 6) != 0 ||
        netk_be32(m + 236) != MAGIC_COOKIE || c->state == OFF || c->state == BOUND)
        return;
    uint8_t type = 0;
    uint32_t server = 0, netmask = 0, router = 0, lease = 0, renewal = 0;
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
        case OPT_SERVER:  if (size == 4) server = netk_be32(v); break;
        case OPT_NETMASK: if (size == 4) netmask = netk_be32(v); break;
        case OPT_ROUTER:  if (size >= 4) router = netk_be32(v); break;
        case OPT_DNS:     if (size >= 4) { dns_option = v; dns_size = size; } break;
        case OPT_DOMAIN:  domain_option = v; domain_size = size; break;
        case OPT_LEASE:   if (size == 4) lease = netk_be32(v); break;
        case OPT_RENEWAL: if (size == 4) renewal = netk_be32(v); break;
        default: break;
        }
    }
    uint32_t yours = netk_be32(m + 16);         /* yiaddr */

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
        send_message(index, c, DHCP_REQUEST, now_ms);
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
        if (lease == 0)
            lease = 24 * 3600;
        if (lease < LEASE_MIN_S)
            lease = LEASE_MIN_S;
        uint64_t lease_end = lease == 0xFFFFFFFFu ? 0 : now_ms + (uint64_t)lease * 1000;
        if (renewal == 0 || renewal >= lease)
            renewal = lease / 2;
        /* ...and never sooner than RENEWAL_MIN_S: a server's T1 of 1 s
         * would have netk wake and send a REQUEST every second for the
         * whole lease, re-armed by each ACK (audit 16, L15). */
        if (renewal < RENEWAL_MIN_S)
            renewal = RENEWAL_MIN_S;
        struct net_svc_address a;
        memset(&a, 0, sizeof a);
        a.adapter = index;
        a.address = yours;
        a.netmask = netmask;
        a.gateway = router;
        a.lease_s = lease;
        a.dns_count = take_dns(a.dns, dns_option, dns_size);
        take_domain(a.domain, domain_option, domain_size);
        int err = netk_io->address(&a);
        if (err < 0) {
            char text[16];
            ip_text(yours, text);
            netk_log("adapter %u: the kernel refused the address %s (%s); asking again",
                     index, text, error_name(-err));
            start_discover(index, c, now_ms);
            return;
        }
        c->address = yours;
        c->renew_ms = lease_end ? now_ms + (uint64_t)renewal * 1000 : UINT64_MAX;
        c->lease_end_ms = lease_end;
        c->state = BOUND;
    } else if (type == DHCP_NAK && (c->state == REQUESTING || c->state == RENEWING)) {
        netk_log("adapter %u: the DHCP server refused the address; asking again", index);
        release(index, c);
        start_discover(index, c, now_ms);
    }
}

void dhcp_reset(void)
{
    memset(clients, 0, sizeof clients);
}
