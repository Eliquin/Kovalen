/*
 * fuzz_frames.c - Ethernet, ARP, IPv4 (with fragments), ICMP and UDP, as
 * frames arriving on eth0 (tools/fuzz/net).
 *
 * The input is a list of records; each is a frame (or a pause):
 *
 *   kind (1 byte)  low 2 bits: 0 a whole Ethernet frame, as given
 *                              1 an IPv4 packet: the harness adds the
 *                                Ethernet header
 *                              2 an ARP packet: likewise
 *                              3 time passes: 0-255 x 100 ms, with the
 *                                stack's timers run (DHCP, ARP, TCP,
 *                                fragments given up)
 *                  bit 2: (kind 1) fill in the IP header checksum, so
 *                         the packet is not thrown away for it
 *                  bit 3: (kind 1) fill in the UDP/TCP/ICMP checksum too
 *   length (2)     then that many bytes
 *
 * Random bytes alone rarely have a right checksum, so bits 2 and 3 let
 * the fuzzer reach the parsing behind the checksums; kind 0 and 1 with
 * the bits clear test the checks themselves. A UDP socket bound to port
 * 5353 and a TCP listener on port 80 are there to be reached; what
 * arrives is read and thrown away after each input, and time is moved
 * on so half-built fragments and connections don't pile up from one
 * input to the next.
 */
#include <string.h>
#include "fuzz_net.h"
#include "net/net.h"
#include "net/inet.h"
#include "drivers/net/netdev.h"
#include "abi/socket.h"

const char *fuzz_target_name = "frames";

static struct sock *udp_sock, *tcp_listener;

static void sockets_up(void)
{
    if (udp_sock)
        return;
    fuzz_stack_up();
    if (sock_create(SOCKET_DATAGRAM, &udp_sock) != 0 ||
        sock_bind(udp_sock, 0, FUZZ_UDP_PORT) != 0 ||
        sock_create(SOCKET_STREAM, &tcp_listener) != 0 ||
        sock_bind(tcp_listener, 0, FUZZ_TCP_PORT) != 0 ||
        sock_listen(tcp_listener, 8) != 0)
        __builtin_trap();               /* the set-up itself must work */
    udp_sock->nonblock = true;
    tcp_listener->nonblock = true;
}

static void pass_time(uint64_t ms)
{
    for (uint64_t t = 0; t < ms; t += 100) {
        fuzz_now_ms += 100;
        fuzz_tick();
    }
    tcp_timers(fuzz_now_ms);
    ip_reassembly_expire(fuzz_now_ms);
}

/* What the input left behind: read it, close it, let it time out. */
static void clean_up(void)
{
    uint8_t buffer[2048];
    uint32_t address;
    uint16_t port;
    while (sock_recvfrom(udp_sock, buffer, sizeof buffer, &address, &port) >= 0)
        ;
    struct sock *child;
    while (sock_accept(tcp_listener, &child) == 0) {
        child->nonblock = true;
        while (sock_recv(child, buffer, sizeof buffer) > 0)
            ;
        sock_close(child);
    }
    pass_time(0);
    fuzz_now_ms += 10 * 60 * 1000;      /* past every TCP and ARP timer */
    tcp_timers(fuzz_now_ms);
    tcp_timers(fuzz_now_ms + 1);
    ip_reassembly_flush();
    tcp_reset_rate_limits();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    sockets_up();
    struct fuzz_input in = { data, size, 0 };
    static uint8_t body[ETH_FRAME_MAX], frame[ETH_FRAME_MAX];
    for (int records = 0; fuzz_left(&in) > 0 && records < 64; records++) {
        uint8_t kind = fuzz_u8(&in);
        size_t length = fuzz_u16(&in);
        if (length > sizeof body)
            length = sizeof body;
        length = fuzz_bytes(&in, body, length);
        switch (kind & 3) {
        case 0:
            fuzz_receive(body, length);
            break;
        case 1: {
            if (length > ETH_FRAME_MAX - ETH_HEADER)
                length = ETH_FRAME_MAX - ETH_HEADER;    /* what fits in a frame */
            if (length < 20)
                break;
            /* The given header, with the checksums made right if asked. */
            fuzz_eth(frame, ETHERTYPE_IPV4, body, length);
            uint8_t *ip = frame + ETH_HEADER;
            size_t header = (size_t)(ip[0] & 0xF) * 4;
            if ((kind & 4) && header >= 20 && header <= length) {
                put_be16(ip + 10, 0);
                put_be16(ip + 10, net_checksum(ip, header));
            }
            if ((kind & 8) && header >= 20 && header <= length && (be16(ip + 6) & 0x3FFF) == 0) {
                size_t total = be16(ip + 2);
                if (total > length || total < header)
                    total = length;
                uint8_t *l4 = ip + header;
                size_t l4_length = total - header;
                size_t at = ip[9] == IP_PROTO_TCP ? 16 : ip[9] == IP_PROTO_UDP ? 6 : 2;
                if (l4_length >= at + 2) {
                    put_be16(l4 + at, 0);
                    uint16_t sum = ip[9] == IP_PROTO_TCP || ip[9] == IP_PROTO_UDP
                                   ? inet_checksum(be32(ip + 12), be32(ip + 16), ip[9],
                                                   l4, l4_length)
                                   : net_checksum(l4, l4_length);
                    put_be16(l4 + at, sum);
                }
            }
            fuzz_receive(frame, ETH_HEADER + length);
            break;
        }
        case 2:
            fuzz_receive(frame, fuzz_eth(frame, ETHERTYPE_ARP, body, length));
            break;
        case 3:
            pass_time((uint64_t)(length & 0xFF) * 100);
            break;
        }
    }
    clean_up();
    return 0;
}
