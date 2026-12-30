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
 *       One entry per network adapter Kovalen drives (up to `max` are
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
 * WI-FI (numbers 32-40; one Wi-Fi adapter at most):
 *
 *   SYS_NET(NET_WIFI_STATUS, struct net_wifi_status *out)        -> 0
 *       Is there a Wi-Fi adapter, is it working (firmware, radio), what
 *       is it doing: scanning, connecting, connected to which network,
 *       how strong the signal is, and why the last attempt failed.
 *       Works without an adapter too (state NET_WIFI_NO_DEVICE).
 *       The network's name and access point only for root, the person
 *       logged in and the session's login screen (K1064, the K109 rule):
 *       for anyone else they are zero, the message says only the state,
 *       and NET_WIFI_FLAG_NAMES_HIDDEN is set.
 *   SYS_NET(NET_WIFI_SCAN)                                       -> 0
 *       Start looking for networks (a few seconds); the results come in
 *       as they are heard. -ENODEV no usable adapter, -EBUSY connecting.
 *       Root or the person logged in (-EPERM, K1064: the networks heard
 *       locate the machine, and a scan costs the radio's power).
 *   SYS_NET(NET_WIFI_RESULTS, struct net_wifi_bss *out, size_t max) -> n
 *       The networks heard recently, strongest first (up to `max`
 *       written; returns how many there are). -EPERM as NET_WIFI_SCAN.
 *   SYS_NET(NET_WIFI_CONNECT, const struct net_wifi_connect *request) -> 0
 *       Connect to a network by name, with its passphrase (or none for an
 *       open network or one already saved). Returns at once; the status
 *       shows the progress. The passphrase is turned into the key and
 *       forgotten: never logged, never stored. Only root or the person
 *       logged in may connect (-EPERM).
 *   SYS_NET(NET_WIFI_DISCONNECT)                                 -> 0
 *       Leave the network (and don't reconnect by itself). -EPERM as above.
 *   SYS_NET(NET_WIFI_FORGET, const char *ssid, size_t length)    -> 0
 *       Delete a saved network. -ENOENT if not saved; -EPERM as above.
 *   SYS_NET(NET_WIFI_KNOWN, struct net_wifi_known *out, size_t max) -> n
 *       The saved networks (names only - never the keys). -EPERM as
 *       NET_WIFI_SCAN (K1064: they tell where the person has been).
 *   SYS_NET(NET_WIFI_ENABLE, uint64_t on)                        -> 0
 *       Switch the Wi-Fi radio on or off. -EPERM as above. A system-wide
 *       setting: kept in the saved-networks file (root only), so a radio
 *       left off stays off from the next start on, and joins nothing.
 *   SYS_NET(NET_WIFI_LOG, char *buffer, size_t size, flags)      -> bytes
 *       The Wi-Fi driver's detailed log, as text ('\0'-terminated if it
 *       fits). With flags NET_WIFI_LOG_WITH_KERNEL the kernel log follows:
 *       `wifi log save FILE` writes that to a file, for bug reports.
 *   SYS_NET(NET_WIFI_KNOWN_SET, const struct net_wifi_known *in) -> 0
 *       Change how a saved network is used: NET_WIFI_KNOWN_NO_AUTO (never
 *       joined by itself, only when asked to) and its priority (bits 8-11
 *       of `flags`, NET_WIFI_KNOWN_PRIORITY: of the saved networks in
 *       range, the highest priority is joined by itself, the strongest
 *       signal among equals). Other flag bits must be 0 (the OPEN bit is
 *       ignored: it is a fact, not a choice). Kept in the saved-networks
 *       file. -ENOENT not saved, -EINVAL bad flags; -EPERM as above.
 *
 * THE FIREWALL (numbers 48-63, src/net/firewall.h): what may reach this
 * machine from the network. Replies to this machine's own traffic and
 * loopback always pass; new connections (TCP) and datagrams (UDP) only
 * to ports root allowed; ICMP echo ("ping") only when allowed.
 *
 *   SYS_NET(NET_FW_STATUS, struct net_fw_status *out)            -> 0
 *       On or off, ping allowed, how many rules, what was dropped.
 *   SYS_NET(NET_FW_RULES, struct net_fw_rule *out, size_t max)   -> n
 *       The allow rules (up to `max` written; returns how many there are).
 *   SYS_NET(NET_FW_ADD, const struct net_fw_rule *rule)          -> 0
 *   SYS_NET(NET_FW_REMOVE, const struct net_fw_rule *rule)       -> 0
 *       Allow a port (or a range, perhaps only from one network), or take
 *       that exact rule away again. -EEXIST already there, -ENOENT not
 *       there, -ENOSPC NET_FW_RULES_MAX reached, -EINVAL a bad rule.
 *   SYS_NET(NET_FW_SET, NET_FW_OPT_*, value)                     -> 0
 *       Switch the firewall (NET_FW_OPT_ENABLED) or answering pings
 *       (NET_FW_OPT_PING) on (1) or off (0).
 *   SYS_NET(NET_FW_DROPS, struct net_fw_drop *out, size_t max)   -> n
 *       The last packets the firewall dropped, newest first.
 *   SYS_NET(NET_FW_CHECK, protocol, port)                        -> NET_FW_CHECK_*
 *       Would a connection to this port from the network get through?
 *       What a server asks after it starts listening, to warn its user.
 *       Answered for a socket of the CALLER's app: rules about another
 *       app don't count (SOCKET_OPT_FIREWALL answers for the socket's).
 *   SYS_NET(NET_FW_CLEAR)                                        -> 0
 *       Zero the counters and forget the drop list.
 *   ADD, REMOVE, SET and CLEAR are for root only (-EPERM). Every change is
 *   written to the kernel log and to root's /config/firewall.conf, which
 *   is read again at boot.
 *
 *   The operations above are G7's: they see and change "allow in" rules
 *   for any program (struct net_fw_rule). A rule NET_FW_ADD makes holds
 *   on Home networks only (G7b: an unknown network is Public, nothing
 *   in); NET_FW_RULES lists the rules that are of that kind, NET_FW_STATUS
 *   counts every rule.
 *
 * THE RULE MODEL (G7b, 56-61; src/net/firewall.h says how a packet is
 * decided): rules that allow or block, in, out or both, for any program
 * or for one installed app, on Home networks, Public ones or both, for
 * good or for a while - each with a hit counter and its last use.
 *
 *   SYS_NET(NET_FW_RULE_ADD, const struct net_fw_rule2 *rule)    -> id
 *       Add a rule (net_fw_rule2_valid; `id`, counters and times are
 *       the kernel's and ignored). Returns its id (1, 2, ...; never
 *       reused in one boot). -EEXIST the same rule is there (same
 *       definition), -ENOSPC NET_FW_RULES2_MAX reached, -EINVAL not a
 *       valid rule. An agent as the subject (G8): rules about what goes
 *       out only (-EINVAL otherwise); see abi/agent.h.
 *       A rule with `duration_s` ends by itself then, and is never
 *       saved: it lasts until then or the next start, whichever is first.
 *   SYS_NET(NET_FW_RULE_REMOVE, uint32_t id)                     -> 0
 *       -ENOENT no such rule (or it has ended).
 *   SYS_NET(NET_FW_REPORT, void *out, size_t size)               -> 0
 *       The firewall as one versioned record: a struct net_fw_report,
 *       then as many struct net_fw_rule2 (with their counters) as fit
 *       in `size`, from `rule_offset` on, each `rule_size` bytes. `size`
 *       at least NET_FW_REPORT_SIZE_V1 (else -EINVAL). Fields are only
 *       ever added at the end. Version 2 (K422) adds each adapter's own
 *       profile and network after version 1's fields; a `size` below
 *       NET_FW_REPORT_SIZE_V2 gets version 1 (its header, then the rules
 *       that fit after it), so a caller built for version 1 keeps
 *       working. Read the rules from `rule_offset`, never from a fixed
 *       place. Anyone may read it; what is private is
 *       left out for those who may not see it (NET_FW_REPORT_REDACTED):
 *       the gateway's MAC address for anyone but root, the Wi-Fi name for
 *       anyone but root and the person logged in, and the counters of
 *       rules about an app (when it was last used) for anyone but root.
 *   SYS_NET(NET_FW_EXPLAIN, struct net_fw_explain *io)           -> 0
 *       Which rule decides a packet or a connection, and why, in which
 *       profile (docs/AI.md 3.1, P6): the question in the first fields,
 *       the answer written to the rest. Only asks: nothing is counted.
 *       The profile is that of the adapter the peer is reached on (its
 *       route; K422), named in `text`; no route: the strictest.
 *   SYS_NET(NET_FW_NETWORK_SET, const struct net_fw_network *n)  -> 0
 *       Root: mark a network Home (`profile` NET_FW_PROFILE_HOME) or
 *       forget it (NET_FW_PROFILE_PUBLIC: unknown networks are Public).
 *       With NET_FW_NETWORK_CURRENT in `flags` it is every network this
 *       machine is on now (-ENOENT none, or one that can't be known yet:
 *       no gateway, its MAC address not learned, Wi-Fi not connected);
 *       else the one named by `gateway_mac` and the Wi-Fi name. Saved in
 *       firewall.conf. -ENOSPC NET_FW_NETWORKS_MAX known already; -EEXIST
 *       already Home; -ENOENT (forgetting) not Home.
 *   SYS_NET(NET_FW_NETWORKS, struct net_fw_network *out, size_t max) -> n
 *       The networks marked Home. Root and the person logged in only
 *       (-EPERM): where this machine is at home is private; the MAC
 *       addresses for root only (zeros and NET_FW_NETWORK_MAC_HIDDEN).
 *   SYS_NET(NET_FW_ARP_PIN_SET, const struct net_arp_pin *pin)       -> 0
 *       Root, never an agent (-EPERM, audited; K807): pin an address's
 *       MAC on one network - the gateway's above all, so that an impostor
 *       who answers ARP first, or later, is never believed there. A
 *       network is named by its gateway's IPv4 address and, on Wi-Fi, its
 *       name (NET_ARP_PIN_WIRELESS, `ssid`). `address` 0 means the
 *       gateway itself. With NET_ARP_PIN_CURRENT the network is the one
 *       on adapter `adapter` now, and an all-zero `mac` takes the MAC ARP
 *       learned there (-ENOENT: no such adapter up, no gateway, Wi-Fi not
 *       connected, or the MAC not learned or under a K30 challenge); else
 *       `gateway`, `ssid` and `mac` say it all. NET_ARP_PIN_REMOVE takes
 *       a pin off (-ENOENT none). -EEXIST pinned already (take it off
 *       first: a pin changes only by two explicit steps); -ENOSPC
 *       NET_ARP_PINS_MAX pins; -EINVAL a broadcast, multicast, loopback
 *       or zero address or MAC, a name with WIRELESS missing or the other
 *       way round, reserved fields not 0. Saved in firewall.conf.
 *       While a pin holds on an adapter (its network is the pin's), the
 *       address's MAC is the pin's: used without asking, never expiring,
 *       and every claim by another MAC refused, counted and recorded in
 *       the security log (at the 1st, 2nd, 4th, 8th... refusal).
 *   SYS_NET(NET_FW_ARP_PINS, struct net_arp_pin *out, size_t max)    -> n
 *       Every pin, with where it holds now (NET_ARP_PIN_ACTIVE, `adapter`)
 *       and the claims it refused. Root and the person logged in only
 *       (-EPERM, as NET_FW_NETWORKS); the MACs for root only (zeros and
 *       NET_ARP_PIN_MAC_HIDDEN).
 *
 * THE NETWORK AS ONE RECORD, THE SWITCH, THE CONNECTION LOG (80-87; G7,
 * docs/AI.md FR-05, FR-08, P5 and "no hidden network transfers"; the
 * kernel side is src/net/netaccess.c and src/net/netlog.c):
 *
 *   SYS_NET(NET_REPORT, struct net_report *out, size_t size)     -> 0
 *       Everything about the network a program (System Monitor, an
 *       assistant) needs, in one record: each adapter's link and address,
 *       the gateway and DNS, Wi-Fi's network and signal, the firewall's
 *       drop counts and the guard's, the network-off switch. `size` is
 *       the caller's sizeof(struct net_report): at least
 *       NET_REPORT_SIZE_V1 (else -EINVAL); the kernel writes min(size,
 *       its own) bytes, and `version`/`size` say what it wrote (version
 *       2, with the scan and flood guard's counters, only when `size`
 *       holds all of it; else version 1). Fields are only ever added at
 *       the end (a newer version), so an old program keeps working. MAC
 *       addresses are never in it; the Wi-Fi network's name only for root
 *       and the person logged in (NET_REPORT_SSID_HIDDEN otherwise).
 *   SYS_NET(NET_OFF, on_off)                                     -> 0
 *       1: the network off (P5, offline first) - every adapter down in
 *       one step: nothing sent or received, DHCP addresses given up,
 *       Wi-Fi's radio off (its saved switch unchanged), connections to
 *       other machines reset (-ENETDOWN), new ones refused (-ENETDOWN);
 *       loopback (127.x, this machine's own addresses) keeps working.
 *       0: on again - Wi-Fi as it was, DHCP asked again. Root only
 *       (-EPERM). Kept across a restart (K409; src/net/netaccess.h):
 *       left off, it is switched off again when root's settings are read
 *       at boot (until then the network is on).
 *   SYS_NET(NET_CONN_LOG, struct net_conn_record *out, size_t max) -> n
 *       Every program's connections, so nothing goes over the network
 *       unseen: the last NET_CONN_LOG_MAX that ended (oldest first), then
 *       those still open. Protocol, both ends, bytes each way, start and
 *       end, the program and its app. Root sees every account's; others
 *       only their own account's (as the power kit's per-program energy).
 *       Writes up to `max`; returns how many there are to see. Version 1:
 *       one record a socket - an unconnected UDP socket names only the
 *       last peer it sent to (NET_CONN_UNCONNECTED); see NET_CONN_LOG2.
 *   SYS_NET(NET_CONN_LOG2, struct net_conn_record_v2 *out, size_t max) -> n
 *       The same, version 2 (K409): an unconnected UDP socket is one
 *       record per peer it exchanged datagrams with (NET_CONN_PEER: that
 *       peer's bytes and datagrams, its first and last datagram), at most
 *       NET_CONN_PEERS_MAX a socket, then one NET_CONN_OTHER_PEERS record
 *       counting every further peer together. Every record also has its
 *       datagram counts and its last activity. The ring of ended ones
 *       holds NET_CONN_LOG_MAX records of either kind (a socket with many
 *       peers pushes older ones out), and the kernel writes at most
 *       NET_CONN_LOG2_WRITE_MAX of them in one call.
 *
 * THE GUARD AND EACH APP'S USE (96-103; G7b): the firewall's scan and
 * flood guard, each app's bytes and its cap - at the end of this file.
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
/* Wi-Fi: 32-42 (16 is NET_DNS, 17-31 left for the IP stack). */
#define NET_WIFI_STATUS     32u
#define NET_WIFI_SCAN       33u
#define NET_WIFI_RESULTS    34u
#define NET_WIFI_CONNECT    35u
#define NET_WIFI_DISCONNECT 36u
#define NET_WIFI_FORGET     37u
#define NET_WIFI_KNOWN      38u
#define NET_WIFI_ENABLE     39u
#define NET_WIFI_LOG        40u
#define NET_WIFI_KNOWN_SET  41u
/* Power saving while connected: a1 = 1 on (the default), 0 off. Kept
 * from one start to the next; the boot option wifips=off keeps it off
 * for the boot (on is then -EBUSY). Like NET_WIFI_ENABLE: root or the
 * person logged in. NET_WIFI_FLAG_POWER_SAVE(_OFF) in the status say
 * what is in effect. */
#define NET_WIFI_POWER_SAVE 42u
/* The firewall: 48-63 (all used since K807; 43-47 and 71-79 are free). */
#define NET_FW_STATUS       48u
#define NET_FW_RULES        49u
#define NET_FW_ADD          50u
#define NET_FW_REMOVE       51u
#define NET_FW_SET          52u
#define NET_FW_DROPS        53u
#define NET_FW_CHECK        54u
#define NET_FW_CLEAR        55u
#define NET_FW_RULE_ADD     56u
#define NET_FW_RULE_REMOVE  57u
#define NET_FW_REPORT       58u
#define NET_FW_EXPLAIN      59u
#define NET_FW_NETWORK_SET  60u
#define NET_FW_NETWORKS     61u
#define NET_FW_ARP_PIN_SET     62u     /* K807: pinned ARP entries per network */
#define NET_FW_ARP_PINS        63u

/* (64-70 are the network service's, abi/netservice.h.) */
#define NET_REPORT          80u
#define NET_OFF             81u
#define NET_CONN_LOG        82u
#define NET_CONN_LOG2       83u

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
 *   NET_STATE_NO_ADAPTER   no network adapter Kovalen can use (there may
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

#define NET_STATUS_WIFI_PRESENT (1u << 0)   /* a Wi-Fi adapter (driven or not) */
#define NET_STATUS_WIFI_PRIMARY (1u << 1)   /* `primary` is the Wi-Fi adapter  */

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
#define NET_ADAPTER_WIRELESS    (1u << 5)   /* Wi-Fi ("wlanN"); link = associated */
#define NET_ADAPTER_MAC_HIDDEN  (1u << 6)   /* not root: `mac` is all zero (it
                                               identifies the machine, as a serial does) */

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
/* ---- Wi-Fi ------------------------------------------------------------------ */

#define NET_WIFI_SSID_MAX       32      /* bytes in a network name (any bytes) */
#define NET_WIFI_PASSPHRASE_MAX 64      /* 8..63 characters, or 64 hex digits  */

/* NET_WIFI_STATUS `state`: what the Wi-Fi adapter is doing. */
#define NET_WIFI_NO_DEVICE      0u      /* no Wi-Fi adapter Kovalen drives     */
#define NET_WIFI_UNAVAILABLE    1u      /* there is one, but it can't be used: */
                                        /* `message` says why (firmware ...)   */
#define NET_WIFI_STARTING       2u      /* loading its firmware                */
#define NET_WIFI_OFF            3u      /* switched off (NET_WIFI_ENABLE)      */
#define NET_WIFI_DISCONNECTED   4u      /* ready, not connected                */
#define NET_WIFI_CONNECTING     5u      /* authenticating / associating        */
#define NET_WIFI_HANDSHAKE      6u      /* checking the password (WPA2)        */
#define NET_WIFI_CONNECTED      7u      /* connected: the link is up           */

#define NET_WIFI_FLAG_SCANNING  (1u << 0)
#define NET_WIFI_FLAG_FAILED    (1u << 1)   /* the last attempt failed: `message` */
#define NET_WIFI_FLAG_SAVED     (1u << 2)   /* the current network is saved     */
#define NET_WIFI_FLAG_ONLINE    (1u << 3)   /* connected and has an IPv4 address */
#define NET_WIFI_FLAG_FIRMWARE_MISSING (1u << 4)
#define NET_WIFI_FLAG_RFKILL    (1u << 5)   /* the radio is off by switch/key   */
#define NET_WIFI_FLAG_POWER_SAVE (1u << 6)  /* connected, the radio may doze    */
#define NET_WIFI_FLAG_POWER_SAVE_OFF (1u << 7) /* power saving switched off
                                             * (NET_WIFI_POWER_SAVE, wifips=off) */
#define NET_WIFI_FLAG_NAMES_HIDDEN (1u << 8) /* K1064: the caller may not see
                                             * the network's name and access
                                             * point (bssid, ssid zero; the
                                             * message in plain words) */

/* Why the last attempt failed (`reason`), for programs; `message` says
 * it in words. */
#define NET_WIFI_FAIL_NONE          0u
#define NET_WIFI_FAIL_NOT_FOUND     1u      /* the network isn't there         */
#define NET_WIFI_FAIL_UNSUPPORTED   2u      /* WPA3, enterprise, WEP ...       */
#define NET_WIFI_FAIL_AUTH          3u      /* the AP refused us               */
#define NET_WIFI_FAIL_ASSOC         4u
#define NET_WIFI_FAIL_PASSWORD      5u      /* the handshake failed: wrong password */
#define NET_WIFI_FAIL_TIMEOUT       6u      /* the AP stopped answering        */
#define NET_WIFI_FAIL_DEVICE        7u      /* the adapter failed              */
#define NET_WIFI_FAIL_LOST          8u      /* connected, then the AP was gone */
#define NET_WIFI_FAIL_KICKED        9u      /* the AP disconnected us          */
#define NET_WIFI_FAIL_HANDSHAKE     10u     /* the key handshake did not finish:
                                             * no proof of a wrong password (a
                                             * forged frame, interference, an
                                             * impostor AP); tried again (K1065) */

/* Security of a network. */
#define NET_WIFI_SEC_OPEN           0u
#define NET_WIFI_SEC_WPA2_PSK       1u      /* WPA2-Personal (CCMP): supported */
#define NET_WIFI_SEC_WPA3_SAE       2u      /* WPA3-Personal: not supported    */
#define NET_WIFI_SEC_ENTERPRISE     3u      /* 802.1X: not supported           */
#define NET_WIFI_SEC_WEP            4u      /* not supported (broken)          */
#define NET_WIFI_SEC_WPA1           5u      /* the old WPA/TKIP: not supported */
#define NET_WIFI_SEC_OTHER          6u      /* anything else: not supported    */

struct net_wifi_status {
    uint32_t state;             /* NET_WIFI_*                                 */
    uint32_t flags;             /* NET_WIFI_FLAG_*                            */
    uint32_t reason;            /* NET_WIFI_FAIL_* of the last failure        */
    uint32_t adapter;           /* its index in NET_INFO, NET_NONE if none    */
    uint32_t channel;           /* connected (or connecting): the channel     */
    uint32_t security;          /* ... and its NET_WIFI_SEC_*                 */
    int32_t  signal_dbm;        /* ... the signal (-30 great, -90 hopeless)   */
    uint32_t results;           /* networks in the scan list                  */
    uint64_t generation;        /* changes whenever anything here changes     */
    uint8_t  bssid[6];          /* the access point                           */
    uint8_t  ssid_len;
    uint8_t  quality;           /* 0..100, from the signal                    */
    char     ssid[48];          /* the network's name, '\0'-terminated        */
    char     device[48];        /* "Intel Wi-Fi 6 AX201"                       */
    char     message[80];       /* the state or the failure, in words         */
    uint8_t  reserved[32];      /* 0                                          */
};
_Static_assert(sizeof(struct net_wifi_status) == 256, "struct net_wifi_status is ABI");

#define NET_WIFI_BSS_SUPPORTED  (1u << 0)   /* Kovalen can connect to it       */
#define NET_WIFI_BSS_SAVED      (1u << 1)   /* a saved network                 */
#define NET_WIFI_BSS_CURRENT    (1u << 2)   /* the one we are connected to     */

struct net_wifi_bss {
    uint8_t  bssid[6];
    uint8_t  ssid_len;          /* 0: a hidden network                        */
    uint8_t  flags;             /* NET_WIFI_BSS_*                             */
    int16_t  signal_dbm;
    uint16_t channel;
    uint32_t security;          /* NET_WIFI_SEC_*                             */
    uint32_t frequency_mhz;     /* 2412 ... 5825                              */
    uint32_t age_ms;            /* since it was last heard                    */
    char     ssid[40];          /* '\0'-terminated                            */
};
_Static_assert(sizeof(struct net_wifi_bss) == 64, "struct net_wifi_bss is ABI");

#define NET_WIFI_CONNECT_SAVE   (1u << 0)   /* remember it (and connect at boot) */

struct net_wifi_connect {
    char     ssid[40];          /* the name (ssid_len bytes; need not end in '\0') */
    uint32_t ssid_len;          /* 1..32                                      */
    uint32_t flags;             /* NET_WIFI_CONNECT_*                         */
    char     passphrase[72];    /* '\0'-terminated; "" = open or saved        */
    uint8_t  reserved[8];       /* 0                                          */
};
_Static_assert(sizeof(struct net_wifi_connect) == 128, "struct net_wifi_connect is ABI");

#define NET_WIFI_KNOWN_OPEN     (1u << 0)   /* no password                     */
#define NET_WIFI_KNOWN_NO_AUTO  (1u << 1)   /* not joined by itself            */
/* The priority, 0-15, in bits 8-11 of `flags` (NET_WIFI_KNOWN_SET). A
 * network saved without one has NET_WIFI_PRIORITY_DEFAULT. */
#define NET_WIFI_KNOWN_PRIORITY_SHIFT 8
#define NET_WIFI_KNOWN_PRIORITY_MASK  (15u << NET_WIFI_KNOWN_PRIORITY_SHIFT)
#define NET_WIFI_PRIORITY_MAX         15u
#define NET_WIFI_PRIORITY_DEFAULT     8u
#define NET_WIFI_KNOWN_PRIORITY(flags) \
    (((flags) & NET_WIFI_KNOWN_PRIORITY_MASK) >> NET_WIFI_KNOWN_PRIORITY_SHIFT)
#define NET_WIFI_KNOWN_FLAGS (NET_WIFI_KNOWN_OPEN | NET_WIFI_KNOWN_NO_AUTO | \
                              NET_WIFI_KNOWN_PRIORITY_MASK)

struct net_wifi_known {
    char     ssid[40];          /* '\0'-terminated                            */
    uint32_t ssid_len;
    uint32_t flags;             /* NET_WIFI_KNOWN_*                           */
};
_Static_assert(sizeof(struct net_wifi_known) == 48, "struct net_wifi_known is ABI");

#define NET_WIFI_KNOWN_MAX      16      /* saved networks, at most            */
#define NET_WIFI_LOG_WITH_KERNEL 1u     /* NET_WIFI_LOG: the kernel log follows */
#define NET_WIFI_LOG_KERNEL_MAX (160 * 1024)
#define NET_WIFI_RESULTS_MAX    48      /* networks in the scan list, at most */

/* ---- the firewall ------------------------------------------------------- */

#define NET_FW_PROTO_ICMP       1u      /* only in the drop list (pings)      */
#define NET_FW_PROTO_TCP        6u
#define NET_FW_PROTO_UDP        17u
#define NET_FW_RULES_MAX        64      /* allow rules, at most               */
#define NET_FW_DROPS_MAX        32      /* the drop list remembers this many  */

/* One allow rule: `protocol` packets to ports port_first..port_last
 * (inclusive) from the network source/prefix (prefix 0: from anywhere;
 * else 1-32 bits, and `source` has no bits set below them). */
struct net_fw_rule {
    uint8_t  protocol;          /* NET_FW_PROTO_TCP / _UDP                    */
    uint8_t  prefix;            /* 0 = any source, else bits of `source`      */
    uint16_t port_first;        /* 1..65535                                   */
    uint16_t port_last;         /* port_first..65535                          */
    uint16_t reserved;          /* 0                                          */
    uint32_t source;            /* the network (prefix > 0), else 0           */
    uint32_t reserved2;         /* 0                                          */
};
_Static_assert(sizeof(struct net_fw_rule) == 16, "struct net_fw_rule is ABI");

/* NET_FW_STATUS `flags`. */
#define NET_FW_ENABLED          (1u << 0)   /* it is filtering                  */
#define NET_FW_PING             (1u << 1)   /* pings are answered               */
#define NET_FW_LOADED           (1u << 2)   /* the saved rules were read        */
#define NET_FW_UNSAVED          (1u << 3)   /* a change isn't on the disk yet   */

struct net_fw_status {
    uint32_t flags;             /* NET_FW_*                                   */
    uint32_t rules;             /* allow rules                                */
    uint64_t generation;        /* changes with every change of the rules     */
    uint64_t dropped_tcp;       /* connection attempts and segments dropped   */
    uint64_t dropped_udp;       /* datagrams dropped                          */
    uint64_t dropped_icmp;      /* pings not answered                         */
    uint64_t allowed;           /* new connections / datagrams a rule let in  */
    char     store[64];         /* where the rules are kept, or why not       */
};
_Static_assert(sizeof(struct net_fw_status) == 112, "struct net_fw_status is ABI");

/* NET_FW_DROPS: one dropped packet (or a burst of the same: `count`). */
struct net_fw_drop {
    uint64_t uptime_ms;         /* the latest of them                         */
    uint32_t source, destination;
    uint16_t source_port, destination_port;     /* 0 for ICMP                 */
    uint8_t  protocol;          /* NET_FW_PROTO_*                             */
    uint8_t  reserved[3];
    uint32_t count;             /* how many in a row from there to there      */
    uint32_t reserved2;         /* 0 (the padding, made explicit)             */
};
_Static_assert(sizeof(struct net_fw_drop) == 32, "struct net_fw_drop is ABI");

/* NET_FW_SET options. */
#define NET_FW_OPT_ENABLED      1u
#define NET_FW_OPT_PING         2u

/* NET_FW_CHECK answers. */
#define NET_FW_CHECK_BLOCKED    0       /* nobody on the network gets through  */
#define NET_FW_CHECK_ALLOWED    1       /* everyone does (or the firewall is off) */
#define NET_FW_CHECK_SOME       2       /* only some networks may              */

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

/*
 * Firewall rules as text, the same for the kernel (firewall.conf) and the
 * programs (`firewall allow ...`):
 *
 *   tcp 80                         TCP port 80, from anywhere
 *   udp 5000-5010                  a range of UDP ports
 *   tcp 22 from 192.168.1.0/24     only from that network
 *   tcp 22 from 192.168.1.5        only from that machine (a /32)
 *
 * net_fw_rule_parse: false if `text` isn't one. A network's host bits are
 * cleared: "10.1.2.3/8" means 10.0.0.0/8, and "/0" means from anywhere.
 * net_fw_rule_format writes at most `size` bytes, the '\0' included;
 * NET_FW_RULE_TEXT_MAX is always enough.
 */
#define NET_FW_RULE_TEXT_MAX    48

static inline const char *net_fw_skip_spaces(const char *p)
{
    while (*p == ' ' || *p == '\t')
        p++;
    return p;
}

/* A decimal number no bigger than `max`; *p moves past it. */
static inline bool net_fw_number(const char **p, uint32_t max, uint32_t *out)
{
    const char *q = *p;
    uint32_t value = 0;
    int digits = 0;
    while (*q >= '0' && *q <= '9') {
        value = value * 10 + (uint32_t)(*q++ - '0');
        if (++digits > 5 || value > max)
            return false;
    }
    if (digits == 0)
        return false;
    *p = q;
    *out = value;
    return true;
}

static inline bool net_fw_rule_parse(const char *text, struct net_fw_rule *out)
{
    struct net_fw_rule r = { 0, 0, 0, 0, 0, 0, 0 };
    const char *p = net_fw_skip_spaces(text);
    if (p[0] == 't' && p[1] == 'c' && p[2] == 'p')
        r.protocol = NET_FW_PROTO_TCP;
    else if (p[0] == 'u' && p[1] == 'd' && p[2] == 'p')
        r.protocol = NET_FW_PROTO_UDP;
    else
        return false;
    p += 3;
    if (*p != ' ' && *p != '\t')
        return false;
    p = net_fw_skip_spaces(p);
    uint32_t first, last;
    if (!net_fw_number(&p, 65535, &first) || first == 0)
        return false;
    last = first;
    if (*p == '-') {
        p++;
        if (!net_fw_number(&p, 65535, &last) || last < first)
            return false;
    }
    r.port_first = (uint16_t)first;
    r.port_last = (uint16_t)last;
    p = net_fw_skip_spaces(p);
    if (p[0] == 'f' && p[1] == 'r' && p[2] == 'o' && p[3] == 'm' &&
        (p[4] == ' ' || p[4] == '\t')) {
        p = net_fw_skip_spaces(p + 4);
        char address[16];
        int n = 0;
        while (((*p >= '0' && *p <= '9') || *p == '.') && n < 15)
            address[n++] = *p++;
        address[n] = '\0';
        uint32_t source, bits = 32;
        if (!net_parse_ipv4(address, &source))
            return false;
        if (*p == '/') {
            p++;
            if (!net_fw_number(&p, 32, &bits))
                return false;
        }
        if (bits > 0) {
            uint32_t mask = bits == 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> bits);
            r.source = source & mask;
            r.prefix = (uint8_t)bits;
        }
        p = net_fw_skip_spaces(p);
    }
    if (*p != '\0')
        return false;
    *out = r;
    return true;
}

static inline char *net_fw_put_number(char *p, char *end, uint32_t value)
{
    char digits[10];
    int n = 0;
    do {
        digits[n++] = (char)('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (n > 0 && p < end)
        *p++ = digits[--n];
    return p;
}

static inline char *net_fw_put_text(char *p, char *end, const char *text)
{
    while (*text && p < end)
        *p++ = *text++;
    return p;
}

static inline void net_fw_rule_format(const struct net_fw_rule *r, char *out, size_t size)
{
    if (size == 0)
        return;
    char *p = out, *end = out + size - 1;
    p = net_fw_put_text(p, end, r->protocol == NET_FW_PROTO_TCP ? "tcp " :
                                r->protocol == NET_FW_PROTO_UDP ? "udp " : "? ");
    p = net_fw_put_number(p, end, r->port_first);
    if (r->port_last != r->port_first) {
        p = net_fw_put_text(p, end, "-");
        p = net_fw_put_number(p, end, r->port_last);
    }
    if (r->prefix > 0) {
        p = net_fw_put_text(p, end, " from ");
        for (int i = 0; i < 4; i++) {
            if (i > 0)
                p = net_fw_put_text(p, end, ".");
            p = net_fw_put_number(p, end, (r->source >> (24 - 8 * i)) & 0xFF);
        }
        if (r->prefix != 32) {
            p = net_fw_put_text(p, end, "/");
            p = net_fw_put_number(p, end, r->prefix);
        }
    }
    *p = '\0';
}

/* ---- the firewall's rule model (G7b) ------------------------------------ */

#define NET_FW_RULES2_MAX       256     /* rules of every kind, at most       */
#define NET_FW_NETWORKS_MAX     16      /* networks marked Home, at most      */
#define NET_FW_SUBJECT_MAX      40      /* an app's name and its '\0' (32 + 1) */
#define NET_FW_APP_NAME_MAX     32      /* = APPS_NAME_MAX (security/apps.h)  */
#define NET_FW_DURATION_MAX     (7u * 24 * 3600)    /* a timed rule: a week at most */
#define NET_FW_RULE2_TEXT_MAX   128     /* net_fw_rule2_format: always enough */

/* `action` */
#define NET_FW_ALLOW            1u
#define NET_FW_BLOCK            2u
/* `direction`: what comes in (a new connection or datagram from the
 * network), what goes out (a connection or datagram a program here
 * starts), or both (a block rule only). */
#define NET_FW_IN               1u
#define NET_FW_OUT              2u
#define NET_FW_BOTH             3u
/* `protocol`: NET_FW_PROTO_TCP, NET_FW_PROTO_UDP, or any (pings too). */
#define NET_FW_PROTO_ANY        0u
/* `profiles`: on which networks the rule holds. A network root marked
 * Home is Home; every other one is Public (firewall.h, PROFILES). */
#define NET_FW_PROFILE_HOME     1u
#define NET_FW_PROFILE_PUBLIC   2u
#define NET_FW_PROFILE_ALL      3u
/* `subject_kind`: whose traffic. An app is named by its installed name,
 * which the kernel gives a program only after the app passed the hash
 * rule (security/apps.h) - so a rule about an app can't be claimed by a
 * program that merely calls itself that. Agents (docs/AI.md FR-04) will
 * be subjects of their own kind; refused until they exist. */
#define NET_FW_SUBJECT_ANY      0u
#define NET_FW_SUBJECT_APP      1u
#define NET_FW_SUBJECT_AGENT    2u      /* an agent (abi/agent.h), by its
                                           name; rules about what goes out
                                           only (G8)                       */
/* `flags` (the kernel's; 0 when adding) */
#define NET_FW_RULE_TEMPORARY   (1u << 0)   /* the kernel's own, never saved */
#define NET_FW_RULE_TIMED       (1u << 1)   /* ends at `expires_ms`          */

/* NET_FW_STATUS / NET_FW_REPORT flags added by G7b. */
#define NET_FW_STRICT           (1u << 4)   /* every app needs an outgoing
                                               allow rule (NET_FW_OPT_STRICT) */
#define NET_FW_FORCED           (1u << 5)   /* firewall.conf was damaged: on,
                                               no pings, strict - whatever it
                                               said (firewall.c FAILING SAFE) */
#define NET_FW_NETWORK_PENDING  (1u << 6)   /* a network is up whose gateway
                                               isn't known yet: Public       */
#define NET_FW_REPORT_REDACTED  (1u << 7)   /* NET_FW_REPORT: parts left out
                                               for this caller               */
#define NET_FW_RESTORED         (1u << 8)   /* K419: with NET_FW_FORCED -
                                               block rules the damaged file
                                               lost were given back from its
                                               last good copy; until root's
                                               next change                   */
/* NET_FW_SET: 1 makes every installed app need an outgoing allow rule
 * (apps without one get nothing out); 0, the default, lets an app without
 * outgoing rules use the network as its `network` line says (G7). */
#define NET_FW_OPT_STRICT       3u

/*
 * A rule. What decides a packet (firewall.h, HOW A PACKET IS DECIDED):
 * a matching block rule wins over every allow rule; replies to what this
 * machine started always pass in, unless a block rule names their peer.
 */
struct net_fw_rule2 {
    uint32_t id;                /* the kernel's (0 when adding)               */
    uint8_t  action;            /* NET_FW_ALLOW / NET_FW_BLOCK                */
    uint8_t  direction;         /* NET_FW_IN / _OUT / _BOTH                   */
    uint8_t  protocol;          /* NET_FW_PROTO_TCP / _UDP / _ANY             */
    uint8_t  prefix;            /* 0 = any peer, else bits of `peer` (1-32)   */
    uint16_t port_first;        /* TCP/UDP: 1..65535; ANY: 0                  */
    uint16_t port_last;         /* port_first..65535; ANY: 0                  */
    uint32_t peer;              /* the other end's network (prefix > 0)       */
    uint8_t  profiles;          /* NET_FW_PROFILE_*                           */
    uint8_t  subject_kind;      /* NET_FW_SUBJECT_*                           */
    uint16_t flags;             /* NET_FW_RULE_*                              */
    uint32_t duration_s;        /* 0 for good, else 1..NET_FW_DURATION_MAX    */
    uint64_t expires_ms;        /* uptime when it ends (0: never)             */
    uint64_t created_ms;        /* uptime when it was added (or read)         */
    uint64_t hits;              /* packets / connections it decided           */
    uint64_t last_used_ms;      /* uptime of the last (0: never)              */
    char     subject[NET_FW_SUBJECT_MAX];   /* the app; '\0'-padded           */
    uint8_t  reserved[16];      /* 0                                          */
};
_Static_assert(sizeof(struct net_fw_rule2) == 112, "struct net_fw_rule2 is ABI");

/* A network, as the firewall knows it: the gateway's MAC address and, on
 * Wi-Fi, the network's name. Both must match for a network to be one
 * root marked Home - a stranger's access point with the same name has
 * another gateway. Ethernet has no name (ssid_len 0). */
#define NET_FW_NETWORK_CURRENT  (1u << 0)   /* SET: the network now          */
#define NET_FW_NETWORK_WIRELESS (1u << 1)   /* it is a Wi-Fi network         */
#define NET_FW_NETWORK_MAC_HIDDEN (1u << 2) /* not root: gateway_mac zeros   */
#define NET_FW_NETWORK_SSID_HIDDEN (1u << 3) /* not root nor the person
                                               logged in: no name            */
#define NET_FW_NETWORK_UNKNOWN  (1u << 4)   /* the gateway's MAC isn't known
                                               yet (or there is no gateway)  */
struct net_fw_network {
    uint8_t  gateway_mac[6];
    uint8_t  ssid_len;          /* 0..NET_WIFI_SSID_MAX; 0 = wired            */
    uint8_t  profile;           /* NET_FW_PROFILE_HOME / _PUBLIC              */
    uint8_t  ssid[32];          /* the name's bytes (any bytes)               */
    uint32_t flags;             /* NET_FW_NETWORK_*                           */
    uint32_t gateway;           /* NET_FW_REPORT: its IPv4 address            */
    uint8_t  reserved[8];       /* 0                                          */
};
_Static_assert(sizeof(struct net_fw_network) == 56, "struct net_fw_network is ABI");

/* A pinned ARP entry (K807; NET_FW_ARP_PIN_SET above). The network is named
 * as a Home network is, but by its gateway's IPv4 address instead of its
 * MAC (the MAC is what is pinned): `gateway` and, on Wi-Fi, the name. */
#define NET_ARP_PINS_MAX        16      /* pins, at most                       */
#define NET_ARP_PIN_CURRENT     (1u << 0)   /* SET: the network on `adapter` now */
#define NET_ARP_PIN_REMOVE      (1u << 1)   /* SET: take the pin off            */
#define NET_ARP_PIN_WIRELESS    (1u << 2)   /* a Wi-Fi network, named by `ssid`  */
#define NET_ARP_PIN_ACTIVE      (1u << 3)   /* PINS: in force on `adapter` now  */
#define NET_ARP_PIN_MAC_HIDDEN  (1u << 4)   /* PINS, not root: MACs are zeros   */
struct net_arp_pin {
    uint32_t flags;             /* NET_ARP_PIN_*                              */
    uint32_t gateway;           /* the network: its gateway's IPv4 address    */
    uint32_t address;           /* the pinned address (SET: 0 = the gateway)  */
    uint32_t adapter;           /* SET with CURRENT: which; PINS: where it
                                   holds now, NET_NONE where it doesn't       */
    uint8_t  mac[6];            /* the only MAC believed for `address`        */
    uint8_t  ssid_len;          /* 0..32; 0 = a wired network                 */
    uint8_t  reserved0;         /* 0                                          */
    uint8_t  ssid[32];          /* the Wi-Fi network's name (any bytes)       */
    uint64_t refused;           /* PINS: claims by another MAC refused        */
    uint64_t last_refused_ms;   /* PINS: uptime of the last one (0: none)     */
    uint8_t  last_claimant[6];  /* PINS: the MAC it refused last (root only)  */
    uint8_t  reserved[2];       /* 0                                          */
};
_Static_assert(sizeof(struct net_arp_pin) == 80, "struct net_arp_pin is ABI");

/* NET_FW_REPORT version 2 (K422): one adapter's own profile. Each
 * adapter is judged by its own network (firewall.h, PROFILES): Home only
 * when the network on it is one root marked Home. An adapter that is not
 * listed has no network now (no link, no address): Public. */
struct net_fw_adapter_profile {
    char     ifname[8];         /* "eth0", "wlan0" ('\0'-padded)              */
    uint32_t adapter;           /* its number: NET_INFO's / NET_REPORT's index */
    uint32_t profile;           /* NET_FW_PROFILE_HOME / _PUBLIC, now         */
    uint64_t profile_since_ms;  /* uptime when its profile last changed       */
    struct net_fw_network network;  /* the network on it (hidden as `network`) */
};
_Static_assert(sizeof(struct net_fw_adapter_profile) == 80,
               "struct net_fw_adapter_profile is ABI");

/* NET_FW_REPORT: the header; the rules follow at `rule_offset`. */
#define NET_FW_REPORT_VERSION   2u  /* 1: up to reserved; 2: + the adapters */
struct net_fw_report {
    uint32_t version;           /* NET_FW_REPORT_VERSION of what was written  */
    uint32_t size;              /* bytes written, rules included              */
    uint32_t flags;             /* NET_FW_ENABLED, _PING, _LOADED, _UNSAVED,
                                   _STRICT, _FORCED, _NETWORK_PENDING,
                                   _REPORT_REDACTED                           */
    uint32_t profile;           /* NET_FW_PROFILE_HOME / _PUBLIC, now: the
                                   strictest of the adapters' (Home only when
                                   every adapter with a network is Home;
                                   version 2's `adapters` say each one's)     */
    uint32_t rule_count;        /* rules there are                            */
    uint32_t rules_written;     /* of them, after the header                  */
    uint32_t rule_size;         /* sizeof(struct net_fw_rule2) of the kernel  */
    uint32_t rule_offset;       /* where the first rule is                    */
    uint32_t networks_known;    /* networks marked Home                       */
    uint32_t networks_up;       /* networks this machine is on now            */
    uint64_t generation;        /* changes with every change of the rules     */
    uint64_t profile_since_ms;  /* uptime when the profile last changed       */
    uint64_t profile_changes;   /* since boot                                 */
    struct net_fw_network network;  /* the network now (the first if more)    */
    uint64_t dropped_tcp, dropped_udp, dropped_icmp;  /* as NET_FW_STATUS     */
    uint64_t allowed;           /* new connections / datagrams let in         */
    uint64_t blocked_in;        /* packets a block rule stopped coming in     */
    uint64_t blocked_out;       /* connections / datagrams a block rule
                                   stopped going out                          */
    uint64_t app_refused;       /* an app's outgoing rules (or strict) said no */
    uint64_t rules_ended;       /* timed rules that ran out, since boot       */
    uint64_t uptime_ms;         /* when this record was taken                 */
    uint8_t  reserved[64];      /* 0                                          */
    /* Version 2 (K422): the adapters with a network, each with its own
     * profile, in adapter order. A caller built for version 1 passes
     * less than NET_FW_REPORT_SIZE_V2 and gets version 1 without them. */
    uint32_t adapter_count;     /* adapters[0..adapter_count) are valid       */
    uint32_t reserved2;         /* 0                                          */
    struct net_fw_adapter_profile adapters[NET_ADAPTERS_MAX];
};
#define NET_FW_REPORT_SIZE_V1   256u
#define NET_FW_REPORT_SIZE_V2   584u
_Static_assert(sizeof(struct net_fw_report) == NET_FW_REPORT_SIZE_V2,
               "struct net_fw_report is ABI");
_Static_assert(__builtin_offsetof(struct net_fw_report, adapter_count) == NET_FW_REPORT_SIZE_V1,
               "version 2's fields start where version 1 ends");

/* NET_FW_EXPLAIN. The question: */
struct net_fw_explain {
    uint8_t  direction;         /* NET_FW_IN or NET_FW_OUT                    */
    uint8_t  protocol;          /* NET_FW_PROTO_TCP / _UDP / _ICMP (a ping)   */
    uint16_t port;              /* ours (in) or theirs (out); 0 for ICMP      */
    uint32_t peer;              /* the other machine                          */
    uint32_t flags;             /* NET_FW_EXPLAIN_REPLY: a reply to traffic
                                   this machine started (in)                  */
    uint32_t reserved;          /* 0                                          */
    char     app[NET_FW_SUBJECT_MAX];   /* the app ("": a system program; in:
                                   the listening program's app)               */
    /* The answer (written by the kernel): */
    uint32_t verdict;           /* NET_FW_VERDICT_*                           */
    uint32_t reason;            /* NET_FW_REASON_*                            */
    uint32_t profile;           /* the profile it was decided in              */
    uint32_t rule_id;           /* the rule that decided (0: no rule)         */
    struct net_fw_rule2 rule;   /* that rule (zeros: none)                    */
    char     text[192];         /* the answer in words, '\0'-terminated       */
};
_Static_assert(sizeof(struct net_fw_explain) == 376, "struct net_fw_explain is ABI");

#define NET_FW_EXPLAIN_REPLY    (1u << 0)

#define NET_FW_VERDICT_ALLOW    1u
#define NET_FW_VERDICT_BLOCK    2u

#define NET_FW_REASON_BLOCK_RULE    1u  /* a block rule names it              */
#define NET_FW_REASON_ALLOW_RULE    2u  /* an allow rule lets it              */
#define NET_FW_REASON_DEFAULT_IN    3u  /* nothing allows it in: default deny */
#define NET_FW_REASON_OFF           4u  /* the firewall is off                */
#define NET_FW_REASON_REPLY         5u  /* a reply to our own traffic         */
#define NET_FW_REASON_PING_PUBLIC   6u  /* a Public network: no pings         */
#define NET_FW_REASON_PING_OFF      7u  /* pings are switched off             */
#define NET_FW_REASON_PING_ON       8u  /* pings are switched on (Home)       */
#define NET_FW_REASON_SYSTEM        9u  /* out: a system program, no rule
                                           limits it                          */
#define NET_FW_REASON_APP_NO_RULES  10u /* out: the app has no outgoing rules:
                                           its `network` line decides (G7)    */
#define NET_FW_REASON_APP_NOT_LISTED 11u /* out: the app's outgoing rules
                                           don't name this                    */
#define NET_FW_REASON_STRICT        12u /* out: strict, and the app has no
                                           outgoing rule                      */
#define NET_FW_REASON_GUARD         13u /* in: the scan and flood guard blocked
                                           the address (fwguard.h), before any
                                           rule                               */
#define NET_FW_REASON_AGENT         14u /* out: an agent, no rule of root's
                                           about it: its own network grants
                                           decide (G8, abi/agent.h)           */

/*
 * Rules as text: the same for the kernel (firewall.conf), the `firewall`
 * program and the fuzzer. Words in this order, those in [] optional:
 *
 *   allow|block [in|out|both] [tcp|udp|any [PORT[-LAST]]]
 *         [from|to|with ADDRESS[/BITS]] [app NAME|agent NAME]
 *         [profile home|public|all] [for N(s|m|h|d)]
 *
 *   allow in tcp 22 from 192.168.1.0/24       ssh from the LAN, Home only
 *   allow tcp 80                              the same as "allow in tcp 80"
 *   allow out tcp 443 to 1.2.3.0/24 app mail  the app "mail" may reach that
 *   block both with 10.0.0.5                  nothing to or from 10.0.0.5
 *   allow in tcp 8080 app httpd for 30m       for half an hour
 *   allow out tcp 443 to 1.2.3.4 agent helper the agent "helper" may (G8)
 *
 * An allow rule names its protocol (`any` included), so that a word lost
 * or mistyped can't make one allow everything. Defaults: `in` for allow,
 * `both` for block; for a block rule, any protocol; every port;
 * any peer; any program; `profile home` for "allow in" (an unknown
 * network gets nothing in), `profile all` otherwise. The peer's word
 * goes with the direction: `from` (in), `to` (out), `with` (both).
 * "allow out" needs an app or an agent (a program's outgoing traffic is allowed
 * unless something limits it). net_fw_rule2_format writes the canonical
 * form (every word but a block rule's "any" and every port's range),
 * which parses back to the same rule.
 */
static inline bool net_fw_app_name_ok(const char *name)
{
    size_t n = 0;
    for (; name[n] != '\0'; n++) {
        char c = name[n];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if ((!alnum && !(n > 0 && (c == '-' || c == '_'))) || n == NET_FW_APP_NAME_MAX)
            return false;
    }
    return n > 0;
}

static inline uint8_t net_fw_default_profiles(uint8_t action, uint8_t direction)
{
    return action == NET_FW_ALLOW && direction == NET_FW_IN ? NET_FW_PROFILE_HOME
                                                            : NET_FW_PROFILE_ALL;
}

/* A rule as NET_FW_RULE_ADD takes it (kernel-only flags aside: `flags`
 * must be 0 or NET_FW_RULE_TEMPORARY when `kernel`). */
static inline bool net_fw_rule2_valid(const struct net_fw_rule2 *r, bool kernel)
{
    if (r->action != NET_FW_ALLOW && r->action != NET_FW_BLOCK)
        return false;
    if (r->direction < NET_FW_IN || r->direction > NET_FW_BOTH ||
        (r->action == NET_FW_ALLOW && r->direction == NET_FW_BOTH))
        return false;
    if (r->protocol == NET_FW_PROTO_ANY) {
        if (r->port_first != 0 || r->port_last != 0)
            return false;
    } else if (r->protocol == NET_FW_PROTO_TCP || r->protocol == NET_FW_PROTO_UDP) {
        if (r->port_first == 0 || r->port_last < r->port_first)
            return false;
    } else {
        return false;
    }
    if (r->prefix > 32)
        return false;
    uint32_t mask = r->prefix == 0 ? 0 : r->prefix == 32 ? 0xFFFFFFFFu
                                                         : ~(0xFFFFFFFFu >> r->prefix);
    if ((r->peer & ~mask) != 0)
        return false;
    if (r->profiles < NET_FW_PROFILE_HOME || r->profiles > NET_FW_PROFILE_ALL)
        return false;
    if (r->flags & ~(kernel ? NET_FW_RULE_TEMPORARY : 0u))
        return false;
    if (r->duration_s > NET_FW_DURATION_MAX)
        return false;
    /* The subject: '\0'-terminated, nothing after the end (so two rules
     * are the same rule exactly when their bytes say so). */
    size_t len = 0;
    while (len < NET_FW_SUBJECT_MAX && r->subject[len] != '\0')
        len++;
    if (len == NET_FW_SUBJECT_MAX)
        return false;
    for (size_t i = len; i < NET_FW_SUBJECT_MAX; i++)
        if (r->subject[i] != '\0')
            return false;
    if (r->subject_kind == NET_FW_SUBJECT_ANY) {
        if (len != 0)
            return false;
    } else if (r->subject_kind == NET_FW_SUBJECT_APP || r->subject_kind == NET_FW_SUBJECT_AGENT) {
        if (!net_fw_app_name_ok(r->subject))
            return false;
        /* An agent: rules about what goes out only (G8). */
        if (r->subject_kind == NET_FW_SUBJECT_AGENT && r->direction != NET_FW_OUT)
            return false;
    } else {
        return false;
    }
    /* "allow out" for every program says nothing (out is allowed unless
     * limited): only for an app, where it makes a list. */
    if (r->action == NET_FW_ALLOW && r->direction == NET_FW_OUT &&
        r->subject_kind == NET_FW_SUBJECT_ANY)
        return false;
    for (size_t i = 0; i < sizeof r->reserved; i++)
        if (r->reserved[i] != 0)
            return false;
    return true;
}

/* The same rule (what it says, not its id, counters or time)? */
static inline bool net_fw_rule2_same(const struct net_fw_rule2 *a, const struct net_fw_rule2 *b)
{
    if (a->action != b->action || a->direction != b->direction ||
        a->protocol != b->protocol || a->prefix != b->prefix ||
        a->port_first != b->port_first || a->port_last != b->port_last ||
        a->peer != b->peer || a->profiles != b->profiles ||
        a->subject_kind != b->subject_kind)
        return false;
    for (size_t i = 0; i < NET_FW_SUBJECT_MAX; i++) {
        if (a->subject[i] != b->subject[i])
            return false;
        if (a->subject[i] == '\0')
            break;
    }
    return true;
}

/* A G7 rule as a rule of the model: allow in, any program, Home. */
static inline void net_fw_rule2_from_v1(const struct net_fw_rule *v1, struct net_fw_rule2 *out)
{
    for (size_t i = 0; i < sizeof *out; i++)
        ((uint8_t *)out)[i] = 0;
    out->action = NET_FW_ALLOW;
    out->direction = NET_FW_IN;
    out->protocol = v1->protocol;
    out->prefix = v1->prefix;
    out->port_first = v1->port_first;
    out->port_last = v1->port_last;
    out->peer = v1->source;
    out->profiles = NET_FW_PROFILE_HOME;
}

/* `p` starts with `word`, then a blank or the end: past it and the blanks. */
static inline bool net_fw_take_word(const char **p, const char *word)
{
    const char *q = *p;
    while (*word != '\0') {
        if (*q != *word)
            return false;
        q++;
        word++;
    }
    if (*q != '\0' && *q != ' ' && *q != '\t')
        return false;
    *p = net_fw_skip_spaces(q);
    return true;
}

/* "ADDRESS[/BITS]" then a blank or the end: the network, host bits cleared. */
static inline bool net_fw_take_network(const char **p, uint32_t *peer, uint8_t *prefix)
{
    const char *q = *p;
    char address[16];
    int n = 0;
    while (((*q >= '0' && *q <= '9') || *q == '.') && n < 15)
        address[n++] = *q++;
    address[n] = '\0';
    uint32_t value, bits = 32;
    if (!net_parse_ipv4(address, &value))
        return false;
    if (*q == '/') {
        q++;
        if (!net_fw_number(&q, 32, &bits))
            return false;
    }
    if (*q != '\0' && *q != ' ' && *q != '\t')
        return false;
    uint32_t mask = bits == 0 ? 0 : bits == 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> bits);
    *peer = value & mask;
    *prefix = (uint8_t)bits;
    *p = net_fw_skip_spaces(q);
    return true;
}

static inline bool net_fw_rule2_parse(const char *text, struct net_fw_rule2 *out)
{
    struct net_fw_rule2 r;
    for (size_t i = 0; i < sizeof r; i++)
        ((uint8_t *)&r)[i] = 0;
    const char *p = net_fw_skip_spaces(text);
    if (net_fw_take_word(&p, "allow"))
        r.action = NET_FW_ALLOW;
    else if (net_fw_take_word(&p, "block"))
        r.action = NET_FW_BLOCK;
    else
        return false;
    if (net_fw_take_word(&p, "in"))
        r.direction = NET_FW_IN;
    else if (net_fw_take_word(&p, "out"))
        r.direction = NET_FW_OUT;
    else if (net_fw_take_word(&p, "both"))
        r.direction = NET_FW_BOTH;
    else
        r.direction = r.action == NET_FW_ALLOW ? NET_FW_IN : NET_FW_BOTH;
    bool ports = false;
    if (net_fw_take_word(&p, "tcp")) {
        r.protocol = NET_FW_PROTO_TCP;
        ports = true;
    } else if (net_fw_take_word(&p, "udp")) {
        r.protocol = NET_FW_PROTO_UDP;
        ports = true;
    } else if (!net_fw_take_word(&p, "any") && r.action == NET_FW_ALLOW) {
        return false;           /* an allow rule says what it allows */
    }
    if (ports) {
        uint32_t first = 1, last = 65535;
        if (*p >= '0' && *p <= '9') {
            if (!net_fw_number(&p, 65535, &first) || first == 0)
                return false;
            last = first;
            if (*p == '-') {
                p++;
                if (!net_fw_number(&p, 65535, &last) || last < first)
                    return false;
            }
            if (*p != '\0' && *p != ' ' && *p != '\t')
                return false;
            p = net_fw_skip_spaces(p);
        }
        r.port_first = (uint16_t)first;
        r.port_last = (uint16_t)last;
    }
    const char *peer_word = r.direction == NET_FW_IN ? "from"
                          : r.direction == NET_FW_OUT ? "to" : "with";
    if (net_fw_take_word(&p, peer_word) && !net_fw_take_network(&p, &r.peer, &r.prefix))
        return false;
    bool app_word = net_fw_take_word(&p, "app");
    if (app_word || net_fw_take_word(&p, "agent")) {
        size_t n = 0;
        while (p[n] != '\0' && p[n] != ' ' && p[n] != '\t') {
            if (n + 1 >= NET_FW_SUBJECT_MAX)
                return false;
            r.subject[n] = p[n];
            n++;
        }
        r.subject[n] = '\0';
        if (!net_fw_app_name_ok(r.subject))
            return false;
        r.subject_kind = app_word ? NET_FW_SUBJECT_APP : NET_FW_SUBJECT_AGENT;
        p = net_fw_skip_spaces(p + n);
    }
    r.profiles = net_fw_default_profiles(r.action, r.direction);
    if (net_fw_take_word(&p, "profile")) {
        if (net_fw_take_word(&p, "home"))
            r.profiles = NET_FW_PROFILE_HOME;
        else if (net_fw_take_word(&p, "public"))
            r.profiles = NET_FW_PROFILE_PUBLIC;
        else if (net_fw_take_word(&p, "all"))
            r.profiles = NET_FW_PROFILE_ALL;
        else
            return false;
    }
    if (net_fw_take_word(&p, "for")) {
        uint32_t amount, unit;
        if (!net_fw_number(&p, 999999, &amount) || amount == 0)
            return false;
        if (*p == 's')
            unit = 1;
        else if (*p == 'm')
            unit = 60;
        else if (*p == 'h')
            unit = 3600;
        else if (*p == 'd')
            unit = 86400;
        else
            return false;
        p++;
        if ((*p != '\0' && *p != ' ' && *p != '\t') ||
            (uint64_t)amount * unit > NET_FW_DURATION_MAX)
            return false;
        r.duration_s = amount * unit;
        p = net_fw_skip_spaces(p);
    }
    if (*p != '\0' || !net_fw_rule2_valid(&r, false))
        return false;
    *out = r;
    return true;
}

static inline void net_fw_rule2_format(const struct net_fw_rule2 *r, char *out, size_t size)
{
    if (size == 0)
        return;
    char *p = out, *end = out + size - 1;
    p = net_fw_put_text(p, end, r->action == NET_FW_ALLOW ? "allow" : "block");
    p = net_fw_put_text(p, end, r->direction == NET_FW_IN ? " in" :
                                r->direction == NET_FW_OUT ? " out" : " both");
    if (r->protocol == NET_FW_PROTO_TCP || r->protocol == NET_FW_PROTO_UDP) {
        p = net_fw_put_text(p, end, r->protocol == NET_FW_PROTO_TCP ? " tcp" : " udp");
        if (r->port_first != 1 || r->port_last != 65535) {
            p = net_fw_put_text(p, end, " ");
            p = net_fw_put_number(p, end, r->port_first);
            if (r->port_last != r->port_first) {
                p = net_fw_put_text(p, end, "-");
                p = net_fw_put_number(p, end, r->port_last);
            }
        }
    } else if (r->action == NET_FW_ALLOW) {
        p = net_fw_put_text(p, end, " any");
    }
    if (r->prefix > 0) {
        p = net_fw_put_text(p, end, r->direction == NET_FW_IN ? " from " :
                                    r->direction == NET_FW_OUT ? " to " : " with ");
        for (int i = 0; i < 4; i++) {
            if (i > 0)
                p = net_fw_put_text(p, end, ".");
            p = net_fw_put_number(p, end, (r->peer >> (24 - 8 * i)) & 0xFF);
        }
        if (r->prefix != 32) {
            p = net_fw_put_text(p, end, "/");
            p = net_fw_put_number(p, end, r->prefix);
        }
    }
    if (r->subject_kind == NET_FW_SUBJECT_APP || r->subject_kind == NET_FW_SUBJECT_AGENT) {
        char name[NET_FW_SUBJECT_MAX];
        size_t n = 0;
        for (; n + 1 < sizeof name && r->subject[n] != '\0'; n++)
            name[n] = r->subject[n];
        name[n] = '\0';
        p = net_fw_put_text(p, end, r->subject_kind == NET_FW_SUBJECT_APP ? " app " : " agent ");
        p = net_fw_put_text(p, end, name);
    }
    p = net_fw_put_text(p, end, r->profiles == NET_FW_PROFILE_HOME ? " profile home" :
                                r->profiles == NET_FW_PROFILE_PUBLIC ? " profile public"
                                                                     : " profile all");
    if (r->duration_s != 0) {
        uint32_t d = r->duration_s;
        const char *unit = "s";
        if (d % 86400 == 0) {
            d /= 86400;
            unit = "d";
        } else if (d % 3600 == 0) {
            d /= 3600;
            unit = "h";
        } else if (d % 60 == 0) {
            d /= 60;
            unit = "m";
        }
        p = net_fw_put_text(p, end, " for ");
        p = net_fw_put_number(p, end, d);
        p = net_fw_put_text(p, end, unit);
    }
    *p = '\0';
}

/* ---- the network as one record (NET_REPORT) ----------------------------- */

#define NET_REPORT_VERSION      2u  /* 1: up to reserved2; 2: + the guard */

#define NET_REPORT_OFF          (1u << 0)   /* the network-off switch is on    */
#define NET_REPORT_WIFI_PRESENT (1u << 1)   /* a Wi-Fi adapter (driven or not) */
#define NET_REPORT_SSID_HIDDEN  (1u << 2)   /* not root, not the person logged
                                               in: wifi_ssid left empty        */
#define NET_REPORT_FIREWALL_ON  (1u << 3)   /* the firewall is filtering       */

/* One adapter (NET_INFO has the rest: names, MAC for root, more counters). */
struct net_report_adapter {
    char     ifname[8];         /* "eth0", "wlan0"                            */
    uint32_t flags;             /* NET_ADAPTER_* (never MAC_HIDDEN: no MAC)   */
    uint32_t speed_mbps;        /* 0 without a link                           */
    uint32_t ipv4, netmask, gateway;        /* 0 = none                       */
    uint32_t lease_seconds;     /* DHCP lease left (0 = none or for ever)     */
    uint64_t rx_bytes, tx_bytes;
    uint64_t rx_dropped, tx_dropped;
};
_Static_assert(sizeof(struct net_report_adapter) == 64, "struct net_report_adapter is ABI");

struct net_report {
    uint32_t version;           /* NET_REPORT_VERSION of what was written     */
    uint32_t size;              /* bytes written                              */
    uint32_t flags;             /* NET_REPORT_*                               */
    uint32_t state;             /* NET_STATE_* (as NET_STATUS)                */
    uint32_t adapter_count;     /* adapters[0..adapter_count) are valid       */
    uint32_t primary;           /* index of the one in use, or NET_NONE       */
    struct net_report_adapter adapters[NET_ADAPTERS_MAX];
    uint32_t dns_count;
    uint32_t dns_servers[NET_DNS_SERVERS_MAX];
    char     domain[NET_DOMAIN_MAX];
    uint32_t wifi_state;        /* NET_WIFI_*                                 */
    int32_t  wifi_signal_dbm;   /* connected: the signal                      */
    uint32_t wifi_quality;      /* 0..100                                     */
    uint32_t wifi_channel;
    uint32_t wifi_ssid_len;
    char     wifi_ssid[44];     /* '\0'-terminated; "" if hidden or none      */
    uint32_t firewall_rules;
    uint32_t reserved;          /* 0                                          */
    uint64_t firewall_dropped_tcp, firewall_dropped_udp, firewall_dropped_icmp;
    uint64_t off_since_ms;      /* uptime when switched off; 0 = on           */
    uint64_t sockets_refused;   /* by an app's `network = no`, since boot     */
    uint64_t apps_undeclared;   /* apps that used the network without a
                                   `network` line, since boot                 */
    uint64_t generation;        /* changes when an adapter changes            */
    uint64_t uptime_ms;         /* when this record was taken                 */
    uint8_t  reserved2[64];     /* 0                                          */
    /* Version 2 (K417): the scan and flood guard's counters, the same
     * numbers as NET_GUARD_STATUS's, so one record answers "is this
     * machine being probed?" too. A caller built for version 1 passes
     * NET_REPORT_SIZE_V1 and gets version 1 without them. */
    uint32_t guard_blocked_now;     /* sources blocked at this moment         */
    uint32_t guard_tracked;         /* sources the guard remembers now        */
    uint64_t guard_blocks_started;  /* since boot, both kinds                 */
    uint64_t guard_scans, guard_floods;     /* ...of which scans, floods      */
    uint64_t guard_dropped_blocked; /* packets from blocked sources, dropped  */
    uint64_t guard_dropped_limited; /* over a source's rate, dropped          */
    uint64_t guard_untracked;       /* sources it had no room for             */
};
#define NET_REPORT_SIZE_V1      560u
#define NET_REPORT_SIZE_V2      616u
_Static_assert(sizeof(struct net_report) == NET_REPORT_SIZE_V2, "struct net_report is ABI");
_Static_assert(__builtin_offsetof(struct net_report, guard_blocked_now) == NET_REPORT_SIZE_V1,
               "version 2's fields start where version 1 ends");

/* ---- the connection log (NET_CONN_LOG) ---------------------------------- */

#define NET_CONN_LOG_MAX        256     /* ended connections kept             */
#define NET_CONN_LIVE           (1u << 0)   /* still open (end_ms is 0)        */
#define NET_CONN_LISTEN         (1u << 1)   /* a TCP server's listening socket */
#define NET_CONN_UNCONNECTED    (1u << 2)   /* UDP without a fixed peer: the
                                               remote end is the last it sent to */
#define NET_CONN_LOOPBACK       (1u << 3)   /* to this machine itself          */
/* Version 2 only (NET_CONN_LOG2, K409): */
#define NET_CONN_PEER           (1u << 4)   /* one peer of an unconnected UDP
                                               socket: the counts are its own */
#define NET_CONN_OTHER_PEERS    (1u << 5)   /* every peer past the first
                                               NET_CONN_PEERS_MAX, together
                                               (remote end 0)                 */
#define NET_CONN_PEERS_UNTRACKED (1u << 6)  /* its peers could not be kept
                                               apart (no memory): one record,
                                               the whole socket's counts      */
#define NET_CONN_PEERS_MAX      64      /* peers kept apart per socket        */
#define NET_CONN_LOG2_WRITE_MAX 2048    /* records written in one call        */

struct net_conn_record {
    int64_t  pid;               /* the program that had it                    */
    uint32_t uid;               /* its account                                */
    uint32_t flags;             /* NET_CONN_*                                 */
    uint32_t protocol;          /* NET_FW_PROTO_TCP / NET_FW_PROTO_UDP        */
    uint32_t local_address, remote_address;     /* 0 = any / none             */
    uint16_t local_port, remote_port;
    uint32_t reserved[2];       /* 0                                          */
    uint64_t bytes_in, bytes_out;               /* data, as the program saw it */
    uint64_t start_ms, end_ms;  /* uptime; end_ms 0 while open                */
    char     program[32];       /* its name, '\0'-terminated                  */
    char     app[40];           /* its installed app, "" for a system program */
};
_Static_assert(sizeof(struct net_conn_record) == 144, "struct net_conn_record is ABI");

/* Version 2 (NET_CONN_LOG2): version 1's record, then the datagrams (a
 * UDP socket's, or its peer's). A peer record's start_ms is its first
 * datagram and last_ms its last; last_ms is 0 on the other records. */
struct net_conn_record_v2 {
    struct net_conn_record c;
    uint64_t datagrams_in, datagrams_out;       /* UDP; 0 for TCP             */
    uint64_t last_ms;
    uint32_t reserved2[2];                      /* 0                          */
};
_Static_assert(sizeof(struct net_conn_record_v2) == 176, "struct net_conn_record_v2 is ABI");

/* ---- G7b: the scan and flood guard, and each app's network use ----------
 *
 * Numbers 96-103, a block of their own (src/net/fwguard.h, netlog.h,
 * netaccess.h), apart from the firewall's rules (48-63).
 *
 * THE GUARD (96-99; src/net/fwguard.h). A machine on the network that
 * probes many closed or firewalled ports in a short time (a port scan),
 * or sends new connections or datagrams faster than any client needs (a
 * flood), is blocked for a while: everything new it sends is dropped
 * without an answer. The block grows on each repeat (1 minute, then 2,
 * 4 ... at most 1 hour). Loopback is never blocked; nor, for floods,
 * the gateway and the DNS servers (fwguard.h says why, and why they are
 * when they scan).
 *
 *   SYS_NET(NET_GUARD_LIST, struct net_guard_entry *out, size_t max) -> n
 *       The sources blocked now, the newest block first: who, why, since
 *       when and for how long still. Writes up to `max`; returns how many
 *       there are. Anyone may read it, as the firewall's drop list.
 *   SYS_NET(NET_GUARD_STATUS, struct net_guard_status *out, size_t size) -> 0
 *       Its counters and thresholds. `size` is the caller's sizeof (at
 *       least NET_GUARD_STATUS_SIZE_V1); fields are only added at the end.
 *   SYS_NET(NET_GUARD_UNBLOCK, uint32_t address)                    -> 0
 *       Root: lift the block on `address` and forget its repeats (0: every
 *       source). -ENOENT it was not blocked; -EPERM not root. Logged, and
 *       a security event.
 *   SYS_NET(NET_GUARD_SET, const struct net_guard_change *change)   -> 0
 *       Root (K413): switch the guard off or on, or add or take away an
 *       entry of its ALLOW-LIST - networks the guard never counts and
 *       never blocks (a monitoring host that scans on purpose). Kept in
 *       firewall.conf with the firewall's settings (its version and
 *       checksum rules apply: a damaged file keeps the guard ON). Off
 *       lifts every block; an entry added lifts the blocks of the
 *       addresses in it. The firewall's rules are untouched either way.
 *       -EPERM not root, or an agent's program (never, even as root:
 *       what watches the network for attacks is the person's to change);
 *       -EINVAL a bad op, a prefix of 0 (use off) or over 32, reserved
 *       fields not 0; -EEXIST, -ENOENT, -ENOSPC (NET_GUARD_ALLOW_MAX) for
 *       the list. Logged, audited. `firewall guard ...` drives it.
 *
 * EACH APP'S NETWORK USE (100-103; src/net/netlog.h, FR-13, P8). Every
 * byte a program sends or receives through its sockets is counted for its
 * installed app ("" for the system's own programs), summed over all its
 * processes, for the whole boot. Root may cap an app: bytes per hour, to
 * and from other machines (loopback is never counted against a cap).
 * Over the cap the app's sends fail with -EDQUOT ("quota exceeded") until
 * the hour starts over; what it receives is never dropped (netlog.h says
 * why).
 *
 *   SYS_NET(NET_APP_USAGE, struct net_app_usage *out, size_t max)   -> n
 *       One record per app that used the network this boot (and each app
 *       with a cap). Writes up to `max`; returns how many there are. Root
 *       and the person logged in only (-EPERM): which apps an account runs
 *       is as private as NET_CONN_LOG.
 *   SYS_NET(NET_APP_CAP, const char *app, size_t length, uint64_t bytes) -> 0
 *       Root: cap `app` (its name, as in app.conf; NET_APP_SYSTEM_NAME for
 *       the system's programs) at `bytes` per hour; 0 takes the cap away.
 *       Kept across a restart in firewall.conf with the firewall's
 *       settings (K412). -EINVAL a bad name (an app's name is what the
 *       installer takes: a-z, 0-9, '-', '_') or a cap below
 *       NET_APP_CAP_MIN, -ENOSPC no room for another app, -ENOENT no cap
 *       to take away, -EPERM not root,
 *       -EFAULT.
 */
#define NET_GUARD_LIST          96u
#define NET_GUARD_STATUS        97u
#define NET_GUARD_UNBLOCK       98u
#define NET_GUARD_SET           99u     /* K413: root's switch, allow-list */
#define NET_GUARD_FIRST         NET_GUARD_LIST
#define NET_GUARD_LAST          99u
#define NET_APP_USAGE           100u
#define NET_APP_CAP             101u
#define NET_APP_FIRST           NET_APP_USAGE
#define NET_APP_LAST            103u    /* 102-103: free, for app use     */

#define NET_GUARD_SCAN          1u      /* probed many closed ports        */
#define NET_GUARD_FLOOD         2u      /* new connections or datagrams far
                                           over the rate allowed            */

struct net_guard_entry {
    uint32_t address;           /* the source (IPv4, as everywhere here)      */
    uint32_t reason;            /* NET_GUARD_*                                */
    uint32_t strikes;           /* its blocks, this one included (the time
                                   doubles with each)                         */
    uint32_t ports;             /* SCAN: the different closed ports it probed
                                   in the window that started it; FLOOD: 0    */
    uint64_t since_ms;          /* uptime the block began                     */
    uint64_t until_ms;          /* uptime it ends                             */
    uint64_t left_ms;           /* until_ms - now, when the list was taken    */
    uint64_t dropped;           /* its packets dropped since it began         */
};
_Static_assert(sizeof(struct net_guard_entry) == 48, "struct net_guard_entry is ABI");

#define NET_GUARD_STATUS_VERSION 3u  /* 2: stragglers (K497), in what was
                                        reserved2 - the size is unchanged;
                                        3: the switch and the allow-list
                                        (K413), NET_GUARD_STATUS_SIZE_V3 */
#define NET_GUARD_ALLOW_MAX     16      /* allow-list entries (K413)       */
#define NET_GUARD_STATUS_OFF    (1u << 0)   /* root switched the guard off */

/* An allow-list entry: a network the guard never counts (K413). */
struct net_guard_allow {
    uint32_t address;           /* the network (no bits past the prefix)      */
    uint8_t  prefix;            /* 1-32                                       */
    uint8_t  reserved[3];       /* 0                                          */
};
_Static_assert(sizeof(struct net_guard_allow) == 8, "struct net_guard_allow is ABI");

/* NET_GUARD_SET (K413). */
#define NET_GUARD_SET_ON            1u
#define NET_GUARD_SET_OFF           2u
#define NET_GUARD_SET_ALLOW_ADD     3u  /* `allow` added to the allow-list  */
#define NET_GUARD_SET_ALLOW_REMOVE  4u  /* `allow` taken off it             */
struct net_guard_change {
    uint32_t op;                /* NET_GUARD_SET_*                            */
    uint32_t reserved;          /* 0                                          */
    struct net_guard_allow allow;   /* ALLOW_ADD / _REMOVE; else all 0        */
};
_Static_assert(sizeof(struct net_guard_change) == 16, "struct net_guard_change is ABI");
struct net_guard_status {
    uint32_t version;           /* NET_GUARD_STATUS_VERSION of what was written */
    uint32_t size;              /* bytes written                              */
    uint32_t blocked_now;       /* sources blocked at this moment             */
    uint32_t tracked;           /* sources the guard remembers now            */
    uint32_t table_size;        /* how many it can remember                   */
    uint32_t reserved;          /* 0                                          */
    uint64_t blocks_started;    /* since boot, both kinds                     */
    uint64_t scans, floods;     /* ...of which scans, floods                  */
    uint64_t dropped_blocked;   /* packets from blocked sources, dropped      */
    uint64_t dropped_limited;   /* over a source's rate, dropped (no block yet) */
    uint64_t untracked;         /* sources it had no room for (all blocked)   */
    uint64_t audit_suppressed;  /* block records not written: over the rate   */
    /* The thresholds (fwguard.h explains each). */
    uint32_t scan_ports, scan_window_ms;
    uint32_t block_first_ms, block_max_ms;
    uint32_t tcp_per_s, tcp_burst;
    uint32_t udp_per_s, udp_burst;
    uint64_t uptime_ms;         /* when this was taken                        */
    /* Version 2 (K497; 0 from version 1): segments that found no socket
     * but belonged to a connection this machine had just ended (a reset,
     * a connect given up) - stragglers, not counted as probes. */
    uint64_t stragglers;
    /* Version 3 (K413): root's settings, as firewall.conf keeps them. A
     * caller whose size ends before here is told version 2. */
    uint32_t flags;             /* NET_GUARD_STATUS_OFF                       */
    uint32_t allow_count;       /* entries of allow[] in use                  */
    struct net_guard_allow allow[NET_GUARD_ALLOW_MAX];
    uint64_t allowed;           /* packets from allow-listed sources the
                                   guard did not count, since boot           */
};
#define NET_GUARD_STATUS_SIZE_V1 128u
#define NET_GUARD_STATUS_SIZE_V3 272u
_Static_assert(__builtin_offsetof(struct net_guard_status, flags) == NET_GUARD_STATUS_SIZE_V1,
               "struct net_guard_status: version 3 starts after version 1's");
_Static_assert(sizeof(struct net_guard_status) == NET_GUARD_STATUS_SIZE_V3,
               "struct net_guard_status is ABI");

/* An allow-list entry is valid as NET_GUARD_SET takes it (and as
 * firewall.conf keeps it): a prefix of 1-32, no bits past it, reserved
 * 0, not loopback (never counted anyway). */
static inline bool net_guard_allow_valid(const struct net_guard_allow *a)
{
    if (a->prefix == 0 || a->prefix > 32 || a->reserved[0] || a->reserved[1] ||
        a->reserved[2])
        return false;
    uint32_t mask = a->prefix == 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> a->prefix);
    return (a->address & ~mask) == 0 && (a->address >> 24) != 127 && a->address != 0;
}

#define NET_APP_NAME_MAX        40      /* with its '\0' (app names: 32)   */
#define NET_APP_SYSTEM_NAME     "(system)"  /* NET_APP_CAP: the system's own */
#define NET_APP_CAP_MIN         4096u   /* bytes per hour, at the least     */
#define NET_APP_HOUR_MS         3600000u

#define NET_APP_SYSTEM          (1u << 0)   /* the system's programs, not an app */
#define NET_APP_OTHERS          (1u << 1)   /* every app there was no room for */
#define NET_APP_CAPPED          (1u << 2)   /* root set a cap                  */
#define NET_APP_OVER_CAP        (1u << 3)   /* over it now: sends fail         */

struct net_app_usage {
    char     app[NET_APP_NAME_MAX];     /* its name; NET_APP_SYSTEM_NAME or
                                           "(others)" for those two          */
    uint32_t flags;             /* NET_APP_*                                  */
    uint32_t reserved;          /* 0                                          */
    uint64_t bytes_in, bytes_out;       /* to and from other machines         */
    uint64_t local_in, local_out;       /* over loopback (never capped)       */
    uint64_t cap_bytes;         /* per hour; 0 = no cap                       */
    uint64_t hour_used;         /* bytes to and from other machines this hour
                                   of its cap (0 without a cap)               */
    uint64_t hour_left_ms;      /* until that hour starts over                */
    uint64_t sends_refused;     /* sends that failed with -EDQUOT, this boot  */
};
_Static_assert(sizeof(struct net_app_usage) == 112, "struct net_app_usage is ABI");

#endif
