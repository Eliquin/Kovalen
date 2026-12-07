/*
 * fuzz_net.h - what the harnesses share with shim.c (tools/fuzz/net).
 */
#ifndef FUZZ_NET_H
#define FUZZ_NET_H

#include <stdint.h>
#include <stddef.h>

struct netdev;

extern uint64_t fuzz_now_ms;            /* the pretend clock                */
extern uint64_t fuzz_frames_sent;       /* what the stack transmitted       */

void fuzz_random_reset(void);           /* the same "random" numbers again  */
struct netdev *fuzz_eth0(void);         /* the one adapter                  */
void fuzz_receive(const uint8_t *frame, size_t length);    /* as from the wire */
void fuzz_tick(void);                   /* net.c's 100 ms tick (DHCP, ARP)  */

/* Called with every frame the stack transmits (NULL: nobody listens). */
extern void (*fuzz_on_transmit)(const uint8_t *frame, size_t length);

/* Called with every DHCP message net.c hands the network service (UDP
 * 67 -> 68 for an adapter; NULL: dropped, as when netk isn't running). */
extern void (*fuzz_on_dhcp)(uint32_t index, const uint8_t *message, size_t size);

/* The machine at 10.0.2.2 (the gateway) and its MAC. */
#define FUZZ_ME     0x0A00020Fu         /* 10.0.2.15 */
#define FUZZ_PEER   0x0A000202u         /* 10.0.2.2  */
extern const uint8_t fuzz_peer_mac[6];

/* An Ethernet frame from the peer to us around `payload`; its length.
 * `out` holds ETH_FRAME_MAX bytes; longer payloads are cut short. */
size_t fuzz_eth(uint8_t *out, uint16_t type, const uint8_t *payload, size_t length);
/* The same with an IPv4 header (no options, not a fragment, header
 * checksum right). With fix_checksum, the TCP/UDP/ICMP checksum is
 * filled in too, so the packet gets past it to the code behind. */
size_t fuzz_ipv4(uint8_t *out, uint32_t source, uint32_t destination, uint8_t protocol,
                 const uint8_t *payload, size_t length, _Bool fix_checksum);

/* Reads bytes off the fuzzer's input, a little at a time; past the end
 * every read gives zeros. */
struct fuzz_input {
    const uint8_t *data;
    size_t size, at;
};
static inline uint8_t fuzz_u8(struct fuzz_input *in)
{
    return in->at < in->size ? in->data[in->at++] : 0;
}
static inline uint16_t fuzz_u16(struct fuzz_input *in)
{
    uint16_t hi = fuzz_u8(in);
    return (uint16_t)(hi << 8 | fuzz_u8(in));
}
static inline uint32_t fuzz_u32(struct fuzz_input *in)
{
    uint32_t hi = fuzz_u16(in);
    return hi << 16 | fuzz_u16(in);
}
static inline size_t fuzz_left(const struct fuzz_input *in)
{
    return in->at < in->size ? in->size - in->at : 0;
}
/* Up to `max` bytes (fewer if the input ends). */
static inline size_t fuzz_bytes(struct fuzz_input *in, uint8_t *out, size_t max)
{
    size_t n = fuzz_left(in) < max ? fuzz_left(in) : max;
    for (size_t i = 0; i < n; i++)
        out[i] = in->data[in->at++];
    return n;
}

/* The stack as it runs on a booted machine (shim.c says what is set up):
 * a socket listens on TCP FUZZ_TCP_PORT and one is bound to UDP
 * FUZZ_UDP_PORT by the harnesses that want them; the firewall lets both
 * in, and pings. */
#define FUZZ_TCP_PORT   80
#define FUZZ_UDP_PORT   5353
void fuzz_stack_up(void);

#endif
