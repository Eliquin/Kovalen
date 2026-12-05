/*
 * abi/net.h - networking, as programs see it: the one system call SYS_NET
 * (number 62, abi/syscall.h) and the structures it fills in. Shared by the
 * kernel and the programs: only fixed-size types, layouts checked below.
 *
 *   SYS_NET(NET_STATUS, struct net_status *out)                  -> 0
 *       The whole picture in one small structure - what a panel icon
 *       needs: is there an adapter, is a cable plugged in, is there an
 *       address. `generation` changes whenever any of it changes, so a
 *       program can ask often and redraw only when it moved.
 *
 *   SYS_NET(NET_INFO, struct net_adapter_info *out, size_t max)  -> adapters
 *       One entry per network adapter LearnOS drives (up to `max` are
 *       written; max 0 just counts). Returns how many adapters there are,
 *       so 0 means "no adapter". Adapters without a driver (Wi-Fi, ...)
 *       are not listed; NET_STATUS counts them.
 *
 *   SYS_NET(NET_PING, uint32_t address, uint64_t timeout_ms,
 *           struct net_ping_result *out)                         -> 0
 *       Send one ICMP echo request ("ping") and wait for the answer, at
 *       most `timeout_ms` (capped at NET_PING_TIMEOUT_MAX; 0 = send and
 *       don't wait). Errors: -ENODEV no adapter, -ENETDOWN no cable,
 *       -ENETUNREACH no address yet (or no route), -EHOSTUNREACH nobody
 *       has that address (ARP got no answer), -ETIMEDOUT no reply in
 *       time, -EINVAL a bad address, -EFAULT a bad `out`, -EINTR killed.
 *
 *   SYS_NET(NET_DNS, struct net_dns_info *out)                   -> 0
 *       The name servers (up to NET_DNS_SERVERS_MAX) and the domain the
 *       DHCP server named, for a resolver (user/lib/dns_client.c). No
 *       servers when there is no address. (Number 16, leaving room for
 *       other operations to be added in order.)
 *
 * Errors common to all: -EINVAL for an unknown operation.
 *
 * IPv4 ADDRESSES are plain numbers in the usual reading order: 10.0.2.15
 * is 0x0A00020F (NET_IPV4(10, 0, 2, 15)). 0 means "none".
 */
#ifndef ABI_NET_H
#define ABI_NET_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* SYS_NET operations. */
#define NET_STATUS      0u
#define NET_INFO        1u
#define NET_PING        2u
#define NET_DNS         16u

#define NET_ADAPTERS_MAX        4       /* adapters the kernel drives, at most */
#define NET_NAME_MAX            48      /* "Intel 82540EM (e1000)" + '\0'     */
#define NET_PING_TIMEOUT_MAX    10000   /* ms                                 */
#define NET_PING_PAYLOAD        56      /* bytes of data in each echo request */
#define NET_NONE                0xFFFFFFFFu     /* "no adapter" as an index   */

#define NET_IPV4(a, b, c, d) \
    ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

/*
 * NET_STATUS. `state` is the one thing to look at for an icon:
 *
 *   NET_STATE_NO_ADAPTER   no network adapter LearnOS can use (there may
 *                          be unsupported ones: `unsupported`, and the
 *                          NET_STATUS_WIFI_PRESENT flag for Wi-Fi)
 *   NET_STATE_UNPLUGGED    adapters, but no cable / no link on any of them
 *   NET_STATE_LINK_UP      a cable is plugged in (link up), no IPv4
 *                          address yet (DHCP is asking, or nobody answers)
 *   NET_STATE_ONLINE       link up and an IPv4 address
 *
 * The other fields describe the `primary` adapter: the first one online,
 * else the first with a link, else the first one (NET_NONE if none).
 */
#define NET_STATE_NO_ADAPTER    0u
#define NET_STATE_UNPLUGGED     1u
#define NET_STATE_LINK_UP       2u
#define NET_STATE_ONLINE        3u

#define NET_STATUS_WIFI_PRESENT (1u << 0)   /* a Wi-Fi adapter, not supported */

struct net_status {
    uint32_t state;             /* NET_STATE_*                                */
    uint32_t flags;             /* NET_STATUS_*                               */
    uint32_t adapters;          /* adapters with a driver (NET_INFO lists them) */
    uint32_t links_up;          /* of those, how many have a link             */
    uint32_t unsupported;       /* network controllers without a driver       */
    uint32_t primary;           /* index of the adapter described, or NET_NONE */
    uint32_t speed_mbps;        /* its link speed (0 = no link)               */
    uint32_t ipv4;              /* its address (0 = none)                     */
    uint32_t gateway;           /* its router (0 = none)                      */
    uint32_t reserved;          /* 0                                          */
    uint64_t generation;        /* changes whenever anything here changes     */
    char     unsupported_name[NET_NAME_MAX];  /* the first one, "" if none     */
};
_Static_assert(sizeof(struct net_status) == 96, "struct net_status is ABI");

/* NET_INFO: one adapter. */
#define NET_ADAPTER_LINK_UP     (1u << 0)
#define NET_ADAPTER_FULL_DUPLEX (1u << 1)
#define NET_ADAPTER_IPV4        (1u << 2)   /* it has an IPv4 address          */
#define NET_ADAPTER_DHCP        (1u << 3)   /* ...given by a DHCP server       */
#define NET_ADAPTER_INTERRUPTS  (1u << 4)   /* the driver gets interrupts (else it polls) */

struct net_adapter_info {
    uint32_t index;             /* 0, 1, ... (the N of "ethN")                 */
    uint32_t flags;             /* NET_ADAPTER_*                              */
    uint32_t speed_mbps;        /* 10, 100, 1000; 0 without a link           */
    uint32_t ipv4;              /* 0 = no address                             */
    uint32_t netmask;
    uint32_t gateway;
    uint32_t dns;
    uint32_t lease_seconds;     /* DHCP lease left (0 = none)                 */
    uint8_t  mac[6];
    uint8_t  reserved[2];       /* 0                                          */
    char     ifname[8];         /* "eth0"                                     */
    char     name[NET_NAME_MAX];        /* "Intel 82540EM (e1000)"            */
    char     driver[16];        /* "e1000", "e1000e", "rtl8168"               */
    char     location[16];      /* PCI address, "00:03.0"                     */
    uint64_t rx_packets, rx_bytes;      /* received (good frames)             */
    uint64_t tx_packets, tx_bytes;      /* sent (handed to the hardware)      */
    uint64_t rx_dropped;        /* good frames nobody wanted, or no room       */
    uint64_t tx_dropped;        /* not sent: no link, or the queue was full   */
    uint64_t rx_errors;         /* bad frames the hardware reported            */
    uint64_t link_changes;      /* cable plugged in / pulled out, since boot   */
};
_Static_assert(sizeof(struct net_adapter_info) == 192, "struct net_adapter_info is ABI");

/* NET_PING: the answer. */
struct net_ping_result {
    uint32_t address;           /* who answered                               */
    uint32_t rtt_ms;            /* round trip, in milliseconds (0 = under 1)  */
    uint32_t ttl;               /* the reply's time-to-live                   */
    uint32_t bytes;             /* data bytes in the reply                    */
    uint32_t sequence;          /* the echo's sequence number                 */
    uint32_t reserved[3];       /* 0                                          */
};
_Static_assert(sizeof(struct net_ping_result) == 32, "struct net_ping_result is ABI");

/* NET_DNS: where to ask for names. */
#define NET_DNS_SERVERS_MAX     3
#define NET_DOMAIN_MAX          64
struct net_dns_info {
    uint32_t count;             /* servers[0..count) are valid                */
    uint32_t servers[NET_DNS_SERVERS_MAX];  /* in the DHCP server's order     */
    uint32_t adapter;           /* whose (NET_NONE: none)                     */
    uint32_t reserved;          /* 0                                          */
    char     domain[NET_DOMAIN_MAX];        /* "example.org", "" if none      */
};
_Static_assert(sizeof(struct net_dns_info) == 88, "struct net_dns_info is ABI");

/* "10.0.2.15" -> 0x0A00020F. False if it isn't four numbers 0-255. */
static inline bool net_parse_ipv4(const char *text, uint32_t *out)
{
    uint32_t value = 0;
    for (int part = 0; part < 4; part++) {
        if (part > 0 && *text++ != '.')
            return false;
        if (*text < '0' || *text > '9')
            return false;
        uint32_t number = 0;
        int digits = 0;
        while (*text >= '0' && *text <= '9') {
            number = number * 10 + (uint32_t)(*text++ - '0');
            if (++digits > 3 || number > 255)
                return false;
        }
        value = value << 8 | number;
    }
    if (*text != '\0')
        return false;
    *out = value;
    return true;
}

#endif
