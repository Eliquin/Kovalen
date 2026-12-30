/*
 * udp.c - UDP (RFC 768): single datagrams, no connection, no promises.
 *
 *   [source port][destination port][length][checksum] then the data
 *
 * Receiving: find the socket for the destination port (a connected one
 * for exactly this sender first) and queue a copy of the data with who
 * sent it; nobody there -> an ICMP "port unreachable" goes back, which is
 * how the other side learns there is no such service.
 *
 * THE FIREWALL (firewall.h) looks at every datagram from the network
 * before a socket sees it. It passes replies - datagrams to a connected
 * socket from its peer, or to a socket from someone it sent to in the
 * last UDP_PEER_MS (a DNS answer) - and datagrams to ports root allowed.
 * Everything else is dropped without an answer: no "port unreachable"
 * either, so a port scan learns nothing.
 *
 * LIMITS. A socket's queue holds at most its receive buffer in bytes AND
 * UDP_QUEUE_DATAGRAMS datagrams, and every queued datagram is charged -
 * header included - to the system's socket memory (socket.c). Without the
 * count and the header cost, a flood of EMPTY datagrams would cost the
 * queue nothing and the kernel heap everything. When full, datagrams are
 * dropped - as the network itself may.
 *
 * Sending builds the header and leaves the rest to ip.c. A datagram
 * that doesn't fit the route's MTU is refused (-EMSGSIZE) rather than
 * fragmented: DNS and friends keep their messages small anyway.
 *
 * An ICMP error about a datagram we sent (the far side's "port
 * unreachable") becomes the socket's pending error - but only for a
 * connected socket, where it is clear whose it is (as BSD does).
 */
#include "net/inet.h"
#include "net/net.h"
#include "net/firewall.h"
#include "net/fwguard.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

/* Did `s` send to address:port lately (so this datagram is an answer)? */
static bool sent_to_lately(const struct sock *s, uint32_t address, uint16_t port, uint64_t now)
{
    for (int i = 0; i < UDP_PEERS; i++) {
        const struct udp_peer *p = &s->udp_peers[i];
        if (p->sent_ms != 0 && p->address == address && p->port == port &&
            now - p->sent_ms <= UDP_PEER_MS)
            return true;
    }
    return false;
}

/* Remember that `s` sent to address:port (inet_lock held). */
static void remember_peer(struct sock *s, uint32_t address, uint16_t port)
{
    uint64_t now = timer_uptime_ms();
    struct udp_peer *slot = &s->udp_peers[0];
    for (int i = 0; i < UDP_PEERS; i++) {
        struct udp_peer *p = &s->udp_peers[i];
        if (p->sent_ms != 0 && p->address == address && p->port == port) {
            slot = p;
            break;
        }
        if (p->sent_ms < slot->sent_ms)
            slot = p;                           /* the oldest (or an unused one) */
    }
    slot->address = address;
    slot->port = port;
    slot->sent_ms = now != 0 ? now : 1;
}

void udp_input(uint32_t adapter, uint32_t source, uint32_t destination, const uint8_t *ip,
               size_t ip_length, const uint8_t *udp, size_t length)
{
    if (length < UDP_HEADER)
        return;
    size_t udp_length = be16(udp + 4);
    if (udp_length < UDP_HEADER || udp_length > length)
        return;
    /* A checksum of 0 means "none" (allowed in IPv4). */
    if (be16(udp + 6) != 0 &&
        inet_checksum(source, destination, IP_PROTO_UDP, udp, udp_length) != 0)
        return;
    uint16_t source_port = be16(udp), destination_port = be16(udp + 2);
    if (source_port == 0 || destination_port == 0)
        return;
    size_t data_length = udp_length - UDP_HEADER;
    /* From this machine (loopback) the firewall has nothing to say. */
    bool from_network = !ip_is_local(source);

    uint64_t flags = spin_lock_irqsave(&inet_lock);
    struct sock *s = sock_lookup_udp(destination, destination_port, source, source_port);
    if (from_network) {
        bool reply = s != NULL &&
                     ((s->connected && s->remote_address == source &&
                       s->remote_port == source_port) ||
                      sent_to_lately(s, source, source_port, timer_uptime_ms()));
        /* G7b: the scan and flood guard (fwguard.h), for what is not a
         * reply: a blocked source first, then probes and new datagrams. A
         * reply passes unless root blocked its peer; anything else only
         * as the rules say - perhaps for this socket's app - in the
         * profile of the adapter it came in on (K422). */
        if (!reply && fwguard_refuses(source)) {
            spin_unlock_irqrestore(&inet_lock, flags);
            return;
        }
        bool allowed = reply ? !firewall_peer_blocked(adapter, source)
                             : firewall_allows_in(adapter, FIREWALL_UDP, source,
                                                  destination_port,
                                                  s != NULL ? s->log.app : NULL);
        if (!reply && fwguard_udp(adapter, source, destination, destination_port,
                                  allowed && s != NULL && !s->shut_read)) {
            spin_unlock_irqrestore(&inet_lock, flags);
            return;
        }
        if (!allowed) {
            if (s != NULL)
                s->firewall_drops++;
            spin_unlock_irqrestore(&inet_lock, flags);
            firewall_dropped(FIREWALL_UDP, source, source_port, destination, destination_port);
            return;                             /* silently: no ICMP answer */
        }
    }
    if (s == NULL || s->shut_read) {
        spin_unlock_irqrestore(&inet_lock, flags);
        if (s == NULL && !ip_is_broadcast(destination))
            icmp_send_unreachable(ip, ip_length, 3);
        return;
    }
    uint32_t cost = UDP_DATAGRAM_COST(data_length);
    if (s->udp_queued + data_length > s->rcvbuf_size || s->udp_count >= UDP_QUEUE_DATAGRAMS ||
        !sock_charge_for(s, cost)) {            /* (K1061: the account's share too) */
        spin_unlock_irqrestore(&inet_lock, flags);
        return;                                 /* full: dropped */
    }
    struct udp_datagram *d = kmalloc(sizeof *d + data_length);
    if (d == NULL) {
        sock_uncharge_for(s, cost);
    } else {
        d->source = source;
        d->port = source_port;
        d->length = (uint32_t)data_length;
        memcpy(d->data, udp + UDP_HEADER, data_length);
        list_push_back(&s->udp_queue, &d->node);
        s->udp_queued += (uint32_t)data_length;
        s->udp_count++;
        s->udp_charged += cost;
        s->bytes_received += data_length;
        netlog_count_in(s, data_length, source);        /* G7b: per app (netlog.h) */
        netlog_udp_datagram(s, source, source_port, data_length, true);     /* K409 */
        sock_wake(s);
    }
    spin_unlock_irqrestore(&inet_lock, flags);
}

void udp_icmp_error(uint32_t source, uint32_t destination, uint16_t source_port,
                    uint16_t destination_port, int error)
{
    if (error == -EMSGSIZE)
        return;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    struct sock *s = sock_lookup_udp(source, source_port, destination, destination_port);
    if (s != NULL && s->connected && s->remote_address == destination &&
        s->remote_port == destination_port) {
        s->error = error;
        sock_wake(s);
    }
    spin_unlock_irqrestore(&inet_lock, flags);
}

/* inet_lock held (the datagram is copied into a packet at once). */
long udp_send(struct sock *s, const void *data, size_t size, uint32_t address, uint16_t port)
{
    uint32_t source, mtu;
    int err = ip_route(address, &source, &mtu);
    if (err < 0)
        return err;
    if (s->local_address != 0)
        source = s->local_address;
    if (IP_HEADER + UDP_HEADER + size > mtu)
        return -EMSGSIZE;
    uint8_t *packet = kmalloc(UDP_HEADER + size);
    if (packet == NULL)
        return -ENOBUFS;
    put_be16(packet, s->local_port);
    put_be16(packet + 2, port);
    put_be16(packet + 4, (uint16_t)(UDP_HEADER + size));
    put_be16(packet + 6, 0);
    memcpy(packet + UDP_HEADER, data, size);
    uint16_t sum = inet_checksum(source, address, IP_PROTO_UDP, packet, UDP_HEADER + size);
    put_be16(packet + 6, sum == 0 ? 0xFFFF : sum);  /* 0 would mean "no checksum" */
    /* Before sending: the answer may come back before ip_send returns. */
    if (!s->connected)
        remember_peer(s, address, port);
    err = ip_send(source, address, IP_PROTO_UDP, packet, UDP_HEADER + size);
    kfree(packet);
    if (err < 0)
        return err;
    s->bytes_sent += size;
    netlog_count_out(s, size, address);                 /* G7b: per app (netlog.h) */
    netlog_udp_datagram(s, address, port, size, false); /* K409: per peer (netlog.h) */
    return (long)size;
}

/* A datagram leaves the queue (read, or dropped with the socket). */
void udp_datagram_free(struct sock *s, struct udp_datagram *d)
{
    uint32_t cost = UDP_DATAGRAM_COST(d->length);
    s->udp_queued -= d->length;
    s->udp_count--;
    s->udp_charged -= cost;
    sock_uncharge_for(s, cost);
    kfree(d);
}

void udp_release(struct sock *s)
{
    struct list_node *node;
    while ((node = list_pop_front(&s->udp_queue)) != NULL)
        udp_datagram_free(s, list_entry(node, struct udp_datagram, node));
}
