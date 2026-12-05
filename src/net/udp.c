/*
 * udp.c - UDP (RFC 768): single datagrams, no connection, no promises.
 *
 *   [source port][destination port][length][checksum] then the data
 *
 * Receiving: find the socket for the destination port (a connected one
 * for exactly this sender first) and queue a copy of the data with who
 * sent it; nobody there -> an ICMP "port unreachable" goes back, which is
 * how the other side learns there is no such service. The queue is
 * bounded per socket (its receive buffer): when it is full, datagrams
 * are dropped - as the network itself may.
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
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

void udp_input(uint32_t source, uint32_t destination, const uint8_t *ip, size_t ip_length,
               const uint8_t *udp, size_t length)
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

    uint64_t flags = spin_lock_irqsave(&inet_lock);
    struct sock *s = sock_lookup_udp(destination, destination_port, source, source_port);
    if (s == NULL || s->shut_read) {
        spin_unlock_irqrestore(&inet_lock, flags);
        if (s == NULL && destination != IPV4_BROADCAST)
            icmp_send_unreachable(ip, ip_length, 3);
        return;
    }
    if (s->udp_queued + data_length > s->rcvbuf_size) {
        spin_unlock_irqrestore(&inet_lock, flags);
        return;                                 /* full: dropped */
    }
    struct udp_datagram *d = kmalloc(sizeof *d + data_length);
    if (d != NULL) {
        d->source = source;
        d->port = source_port;
        d->length = (uint32_t)data_length;
        memcpy(d->data, udp + UDP_HEADER, data_length);
        list_push_back(&s->udp_queue, &d->node);
        s->udp_queued += (uint32_t)data_length;
        s->bytes_received += data_length;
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
    err = ip_send(source, address, IP_PROTO_UDP, packet, UDP_HEADER + size);
    kfree(packet);
    if (err < 0)
        return err;
    s->bytes_sent += size;
    return (long)size;
}

void udp_release(struct sock *s)
{
    struct list_node *node;
    while ((node = list_pop_front(&s->udp_queue)) != NULL)
        kfree(list_entry(node, struct udp_datagram, node));
    s->udp_queued = 0;
}
