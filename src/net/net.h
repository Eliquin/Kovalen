/*
 * net.h - the network stack's lower half: what turns Ethernet frames into
 * "ping" and an address from the DHCP server. Ethernet, ARP, ICMP echo
 * (ping, both ways) and a DHCP client live here; IPv4's receive path,
 * fragments, UDP, TCP and the sockets in the files inet.h lists. No
 * routing between adapters.
 *
 * THE LAYERS, from the cable up (each wraps the next in its own header):
 *
 *   Ethernet  [dest MAC][source MAC][type]  type 0x0806 = ARP, 0x0800 = IPv4
 *   ARP       "who has 10.0.2.2? tell 10.0.2.15" - finds the MAC address
 *             that belongs to an IP address on the local network
 *   IPv4      [version, length, TTL, protocol, checksum, source IP, dest IP]
 *   ICMP      protocol 1: echo request / echo reply = ping
 *   UDP       protocol 17: [source port][dest port][length][checksum]
 *   DHCP      on UDP ports 67/68: "I'm new here, give me an address"
 *
 * Everything received runs on the "net" thread (drivers/net/netdev.c);
 * pings are sent from the program's thread. One spinlock (net.c) keeps
 * the ARP cache, the pending pings and the addresses consistent.
 *
 * Byte order: on the wire, numbers are big-endian ("network order"); here
 * IPv4 addresses are plain numbers (abi/net.h: 10.0.2.15 = 0x0A00020F) and
 * be16()/be32() read and write the wire's bytes.
 */
#ifndef NET_NET_H
#define NET_NET_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/net.h"
#include "drivers/net/netdev.h"

#define ETHERTYPE_IPV4  0x0800
#define ETHERTYPE_ARP   0x0806
#define IP_PROTO_ICMP   1
#define IP_PROTO_UDP    17
#define IPV4_BROADCAST  0xFFFFFFFFu

/* Start the stack (before the adapters, so it sees their first frames):
 * it receives from every adapter, and asks DHCP servers for addresses as
 * links come up. */
void net_init(void);

/* Ping `address`, waiting at most `timeout_ms`. 0 and *out filled in, or
 * the errors listed at NET_PING in abi/net.h. */
int net_ping(uint32_t address, uint64_t timeout_ms, struct net_ping_result *out);

/* The NET_STATUS / NET_INFO answers (abi/net.h). */
void net_get_status(struct net_status *out);
bool net_get_adapter(size_t index, struct net_adapter_info *out);

/* The system call (proc/syscall.c's table points here). */
/* K1064 (net.c): may the caller see the Wi-Fi's names - networks heard,
 * saved networks, the joined one's name and access point? Root, the
 * person logged in, and (the status only) the session's login screen.
 * net_wifi_status_hide takes the names out of a status for anyone else
 * and sets NET_WIFI_FLAG_NAMES_HIDDEN. */
bool net_may_see_wifi(void);
/* The rule itself: `c`, which is (true) or is not the session's login
 * screen - for the status only; the other calls take may_change_wifi's
 * rule (root, the person logged in). */
struct cred;
bool net_wifi_visible_to(const struct cred *c, bool login_screen);
void net_wifi_status_hide(struct net_wifi_status *s);
int64_t net_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4);

/* --- inside the stack (net.c, service.c) --- */

/* Wire byte order. */
static inline uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static inline void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* The Internet checksum (RFC 1071) over `length` bytes, folded and
 * inverted: put it into a header whose checksum field was 0. */
uint16_t net_checksum(const void *data, size_t length);

/* K1062 (ip.c): the Identification for the next IPv4 header from `source`
 * to `destination` with `protocol` - a counter per destination (a keyed
 * hash picks it), so the IDs one machine sees say nothing about what we
 * send to others. Every header we build takes it from here. Lock-free:
 * any lock may be held. */
uint16_t ip_next_id(uint32_t source, uint32_t destination, uint8_t protocol);
/* SipHash-2-4 of `data` under the 16-byte `key` (exposed for its test). */
uint64_t ip_siphash24(const uint8_t key[16], const void *data, size_t length);

/* Send a UDP datagram from `dev` (net lock held). `source` may be 0
 * (DHCP before there is an address); `destination` IPV4_BROADCAST goes to
 * every machine on the network. */
int net_send_udp(struct netdev *dev, uint32_t source, uint32_t destination,
                 uint16_t source_port, uint16_t destination_port,
                 const void *data, size_t length);

/* Set an adapter's address (from netk, net/service.c, checked there), or
 * clear it (NULL). Logs it, and NET_STATUS changes. Net lock held. */
void net_set_address(struct netdev *dev, const struct netdev_ipv4 *ip);

/* --- for the layers above (ip.c; inet.h explains the lock order) --- */
extern struct spinlock net_lock;
/* NET_DNS's answer (takes the net lock): the name servers and domain of
 * the first adapter online whose address came with them. */
struct net_dns_info;
void net_get_dns_info(struct net_dns_info *out);
/* Net lock held: which adapter and next machine for `destination`; the
 * MAC address ARP knows for `address` (NULL: not known); ask for it. */
int  net_route(uint32_t destination, struct netdev **dev, uint32_t *next_hop);
const uint8_t *net_arp_lookup(struct netdev *dev, uint32_t address);
void net_arp_request(struct netdev *dev, uint32_t address);
/* Net lock held: the MAC ARP learned for `address` on `dev`, when the
 * entry is in use (not expired) and not under a K30 challenge - what
 * NET_FW_ARP_PIN_SET's CURRENT may pin (arppin.c). */
bool net_arp_confirmed_locked(struct netdev *dev, uint32_t address, uint8_t mac[ETH_ALEN]);
/* Net lock held: forget the entry for `address` on `dev` if it holds
 * another MAC than `mac` - one learned before a pin (arppin.c), which
 * must not come back into use when the pin is taken off. */
void net_arp_drop_other_locked(struct netdev *dev, uint32_t address,
                               const uint8_t mac[ETH_ALEN]);
/* ip.c: every IPv4 frame (net lock NOT held); a MAC became known and the
 * stack's timers (net lock held; returns the next deadline, uptime ms,
 * UINT64_MAX for none - netdev.h, netdev_set_receiver). */
void ip_receive(struct netdev *dev, const uint8_t *eth, size_t length);
void ip_arp_learned(struct netdev *dev, uint32_t address, const uint8_t *mac);
uint64_t ip_tick(uint64_t now_ms);
/* What ip.c hands back to this file: ICMP echo and DHCP (takes the lock). */
void net_ipv4_local(struct netdev *dev, const uint8_t *eth, const uint8_t *ip, size_t length);

/* For the kernel's tests and benchmarks (net_test.c, ip_bench.c), on an
 * adapter of their own that was never registered: an ARP packet (`arp`,
 * without the Ethernet header) as if `dev` had received it, and every ARP
 * entry of `dev` (and every question asked on it, K1063) forgotten - the test's adapter must leave nothing behind
 * that points at it. Both take the net lock. */
void net_test_arp_input(struct netdev *dev, const uint8_t *arp, size_t length);
void net_test_arp_forget(struct netdev *dev);
/* How many times a fresh ARP entry was kept against another MAC. */
uint64_t net_test_arp_refused(void);
/* K1063: ARP packets to us about an address we hold no entry for and did
 * not ask for - not learned. */
uint64_t net_test_arp_unasked(void);
/* K1063: ask for `address` on `dev` as the stack does (a broadcast "who
 * has?"), so the reply a test then feeds in answers a question of ours.
 * Takes the net lock. */
void net_test_arp_ask(struct netdev *dev, uint32_t address);
/* Make `dev`'s ARP entries look `ms` older (confirmed that much earlier). */
void net_test_arp_age(struct netdev *dev, uint64_t ms);
/* ARP's limits (net.c): entries, how long one is used, and how long one
 * just confirmed can't be changed to another MAC. */
#define NET_ARP_ENTRIES       16
#define NET_ARP_LIFETIME_MS   (5 * 60 * 1000)
#define NET_ARP_FRESH_MS      30000

#endif
