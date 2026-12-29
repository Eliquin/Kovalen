/*
 * abi/netservice.h - the channel between the kernel and the network
 * service, `netk` (docs/SERVICES.md section 12).
 *
 * The kernel keeps the mechanisms - drivers, the 802.11 station, CCMP,
 * addresses, sockets, the firewall. netk keeps the two protocols that
 * read what strangers send: DHCP and the WPA2 key handshakes. A malformed
 * answer from the network then crashes netk, which initk starts again,
 * not the kernel.
 *
 * These are SYS_NET operations (abi/net.h), allowed only to the process
 * started with PROCESS_SPAWN_NET_SERVICE (abi/process.h; only process 1
 * may give it) once it attached: -EPERM for everyone else, root too.
 *
 *   SYS_NET(NET_SVC_ATTACH)                                       -> 0
 *       Become the network service. -EBUSY while another one is
 *       attached and alive. Every adapter's state (and the Wi-Fi
 *       handshake, if one is going on) is then reported by WAIT, so a
 *       restarted netk picks up where the last one was.
 *
 *   SYS_NET(NET_SVC_WAIT, struct net_svc_event *out, uint64_t timeout_ms)
 *       -> 1 an event, 0 none in time, -EINTR
 *       Changed state first (adapters, then the handshake), then frames
 *       in the order they came. Frames that found the queue full are
 *       counted in the next event's `dropped`.
 *
 *   SYS_NET(NET_SVC_DHCP_SEND, uint32_t adapter, const void *message,
 *           size_t size, uint32_t from)                           -> 0
 *       Send a DHCP message (BOOTP, NET_SVC_DHCP_MIN..MAX bytes) to the
 *       broadcast address, UDP port 68 -> 67, from 0.0.0.0 or from the
 *       adapter's own address (`from`). Nothing else can be sent here.
 *       -ENODEV no such adapter, -ENETDOWN no link, -EINVAL otherwise.
 *
 *   SYS_NET(NET_SVC_ADDRESS, const struct net_svc_address *in)    -> 0
 *       Give an adapter an address from DHCP, or take it away
 *       (address 0). The kernel checks what any address must be: a host
 *       address, a netmask of ones then zeros no wider than /8, not the
 *       network's own or broadcast address, a gateway on the network.
 *       It drops the address itself when the lease ends or the link
 *       goes down, so an address never outlives its lease when netk is
 *       not there to renew it.
 *
 *   SYS_NET(NET_SVC_EAPOL_SEND, uint32_t handshake, const void *frame,
 *           size_t size)                                          -> 0
 *       Send an EAPOL frame to the access point of handshake number
 *       `handshake` (encrypted once pairwise keys are installed).
 *       -ESTALE the handshake is over, -EAGAIN the station is busy.
 *
 *   SYS_NET(NET_SVC_KEYS, const struct net_svc_keys *in)          -> 0
 *       Install keys the handshake made: the pairwise keys (the first
 *       time, the connection is up), a group key with its receive
 *       counter, or both. The same group key again keeps its counter
 *       (a repeated message can't reset it: KRACK, CVE-2017-13080).
 *
 *   SYS_NET(NET_SVC_HANDSHAKE_FAILED, uint32_t handshake, uint32_t reason,
 *           const char *message)                                  -> 0
 *       End the connection attempt: reason NET_WIFI_FAIL_PASSWORD or
 *       NET_WIFI_FAIL_AUTH, with a sentence for the person (at most
 *       NET_SVC_MESSAGE_MAX bytes with its NUL).
 */
#ifndef ABI_NETSERVICE_H
#define ABI_NETSERVICE_H

#include <stdint.h>
#include "abi/net.h"

#define NET_SVC_ATTACH              64u
#define NET_SVC_WAIT                65u
#define NET_SVC_DHCP_SEND           66u
#define NET_SVC_ADDRESS             67u
#define NET_SVC_EAPOL_SEND          68u
#define NET_SVC_KEYS                69u
#define NET_SVC_HANDSHAKE_FAILED    70u
#define NET_SVC_FIRST               NET_SVC_ATTACH
#define NET_SVC_LAST                NET_SVC_HANDSHAKE_FAILED

#define NET_SVC_FRAME_MAX       1472    /* a DHCP message or an EAPOL frame   */
#define NET_SVC_DHCP_MIN        240     /* BOOTP's fixed part and the cookie  */
#define NET_SVC_DHCP_MAX        576
#define NET_SVC_EAPOL_MAX       512
#define NET_SVC_RSN_MAX         64      /* an RSN element, whole              */
#define NET_SVC_MESSAGE_MAX     80
#define NET_SVC_PMK_LEN         32
#define NET_SVC_KEY_LEN         16      /* KCK, KEK, TK (CCMP)                */
#define NET_SVC_GTK_MAX         32

/* net_svc_event.type */
#define NET_SVC_EVENT_ADAPTER   1u      /* .adapter_state                     */
#define NET_SVC_EVENT_HANDSHAKE 2u      /* .handshake (begun, resumed, ended) */
#define NET_SVC_EVENT_DHCP      3u      /* .frame: a message from a server    */
#define NET_SVC_EVENT_EAPOL     4u      /* .frame, for event.handshake        */

/* net_svc_adapter.flags */
#define NET_SVC_ADAPTER_LINK        (1u << 0)
#define NET_SVC_ADAPTER_WIRELESS    (1u << 1)
#define NET_SVC_ADAPTER_FROM_DHCP   (1u << 2)   /* `address` is netk's   */

struct net_svc_adapter {
    uint8_t  mac[6];
    uint16_t reserved;
    uint32_t flags;                     /* NET_SVC_ADAPTER_*                  */
    uint32_t address, netmask, gateway; /* host order; 0 = none               */
    uint32_t lease_left_s;              /* 0xFFFFFFFF forever, 0 none         */
};

/* net_svc_handshake.flags */
#define NET_SVC_HANDSHAKE_ACTIVE    (1u << 0)   /* else: the handshake ended  */
#define NET_SVC_HANDSHAKE_RESUMED   (1u << 1)   /* keys already in use: kck,
                                                 * kek and replay are set     */

struct net_svc_handshake {
    uint32_t flags;
    uint8_t  pmk[NET_SVC_PMK_LEN];
    uint8_t  aa[6];                     /* the access point (BSSID)           */
    uint8_t  spa[6];                    /* us                                 */
    uint8_t  own_rsn[NET_SVC_RSN_MAX];  /* what we sent in the association    */
    uint8_t  ap_rsn[NET_SVC_RSN_MAX];   /* what the access point's beacon said */
    uint8_t  own_rsn_len, ap_rsn_len;
    uint16_t reserved;
    uint8_t  kck[NET_SVC_KEY_LEN];      /* RESUMED only                       */
    uint8_t  kek[NET_SVC_KEY_LEN];
    uint64_t replay;
};

struct net_svc_event {
    uint32_t type;                      /* NET_SVC_EVENT_*                    */
    uint32_t adapter;                   /* its index (NET_INFO's order)       */
    uint32_t handshake;                 /* HANDSHAKE, EAPOL: its number       */
    uint32_t length;                    /* DHCP, EAPOL: bytes in .frame       */
    uint64_t dropped;                   /* frames lost before this event      */
    union {
        struct net_svc_adapter   adapter_state;
        struct net_svc_handshake handshake_state;
        uint8_t                  frame[NET_SVC_FRAME_MAX];
    } u;
};

struct net_svc_address {
    uint32_t adapter;
    uint32_t address, netmask, gateway; /* address 0: release                 */
    uint32_t lease_s;                   /* 0xFFFFFFFF: forever                */
    uint32_t dns_count;                 /* <= NET_DNS_SERVERS_MAX             */
    uint32_t dns[NET_DNS_SERVERS_MAX];
    char     domain[NET_DOMAIN_MAX];    /* "" or a checked domain name        */
};

/* net_svc_keys.what */
#define NET_SVC_KEYS_PAIRWISE   (1u << 0)
#define NET_SVC_KEYS_GROUP      (1u << 1)

struct net_svc_keys {
    uint32_t handshake;
    uint32_t what;                      /* NET_SVC_KEYS_*                     */
    uint8_t  kck[NET_SVC_KEY_LEN], kek[NET_SVC_KEY_LEN], tk[NET_SVC_KEY_LEN];
    uint32_t gtk_id;                    /* 0..3                               */
    uint32_t gtk_len;                   /* 16 (CCMP)                          */
    uint8_t  gtk[NET_SVC_GTK_MAX];
    uint8_t  rsc[8];                    /* little-endian, as in the frame     */
    uint64_t replay;                    /* the last counter whose MIC checked
                                         * out: handed back on a resume       */
};

_Static_assert(sizeof(struct net_svc_adapter) == 28, "net_svc_adapter layout");
_Static_assert(sizeof(struct net_svc_event) == 24 + NET_SVC_FRAME_MAX, "net_svc_event layout");
_Static_assert(sizeof(struct net_svc_keys) == 8 + 48 + 8 + 32 + 8 + 8, "net_svc_keys layout");

/* Sizes fixed (K889: these had no size check; a field added or a
 * padding change must be a deliberate interface change). */
_Static_assert(sizeof(struct net_svc_address) == 100, "ABI");
_Static_assert(sizeof(struct net_svc_handshake) == 224, "ABI");

#endif
