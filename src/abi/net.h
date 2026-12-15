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
 *   SYS_NET(NET_WIFI_SCAN)                                       -> 0
 *       Start looking for networks (a few seconds); the results come in
 *       as they are heard. -ENODEV no usable adapter, -EBUSY connecting.
 *   SYS_NET(NET_WIFI_RESULTS, struct net_wifi_bss *out, size_t max) -> n
 *       The networks heard recently, strongest first (up to `max`
 *       written; returns how many there are).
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
 *       The saved networks (names only - never the keys).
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
 *   SYS_NET(NET_FW_CLEAR)                                        -> 0
 *       Zero the counters and forget the drop list.
 *   ADD, REMOVE, SET and CLEAR are for root only (-EPERM). Every change is
 *   written to the kernel log and to root's /config/firewall.conf, which
 *   is read again at boot.
 *
 * THE NETWORK AS ONE RECORD, THE SWITCH, THE CONNECTION LOG (80-87; G7,
 * docs/AI.md FR-05, FR-08, P5 and "no hidden network transfers"; the
 * kernel side is src/net/netaccess.c and src/net/netlog.c):
 *
 *   SYS_NET(NET_REPORT, struct net_report *out, size_t size)     -> 0
 *       Everything about the network a program (System Monitor, an
 *       assistant) needs, in one record: each adapter's link and address,
 *       the gateway and DNS, Wi-Fi's network and signal, the firewall's
 *       drop counts, the network-off switch. `size` is the caller's
 *       sizeof(struct net_report): at least NET_REPORT_SIZE_V1 (else
 *       -EINVAL); the kernel writes min(size, its own) bytes, and
 *       `version`/`size` say what it wrote. Fields are only ever added at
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
 *       (-EPERM). Not kept across a restart: the network is on at boot.
 *   SYS_NET(NET_CONN_LOG, struct net_conn_record *out, size_t max) -> n
 *       Every program's connections, so nothing goes over the network
 *       unseen: the last NET_CONN_LOG_MAX that ended (oldest first), then
 *       those still open. Protocol, both ends, bytes each way, start and
 *       end, the program and its app. Root sees every account's; others
 *       only their own account's (as the power kit's per-program energy).
 *       Writes up to `max`; returns how many there are to see.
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
/* The firewall: 48-63 (48-55 used so far). */
#define NET_FW_STATUS       48u
#define NET_FW_RULES        49u
#define NET_FW_ADD          50u
#define NET_FW_REMOVE       51u
#define NET_FW_SET          52u
#define NET_FW_DROPS        53u
#define NET_FW_CHECK        54u
#define NET_FW_CLEAR        55u

/* (64-70 are the network service's, abi/netservice.h.) */
#define NET_REPORT          80u
#define NET_OFF             81u
#define NET_CONN_LOG        82u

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

/* ---- the network as one record (NET_REPORT) ----------------------------- */

#define NET_REPORT_VERSION      1u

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
};
#define NET_REPORT_SIZE_V1      560u
_Static_assert(sizeof(struct net_report) == NET_REPORT_SIZE_V1, "struct net_report is ABI");

/* ---- the connection log (NET_CONN_LOG) ---------------------------------- */

#define NET_CONN_LOG_MAX        256     /* ended connections kept             */
#define NET_CONN_LIVE           (1u << 0)   /* still open (end_ms is 0)        */
#define NET_CONN_LISTEN         (1u << 1)   /* a TCP server's listening socket */
#define NET_CONN_UNCONNECTED    (1u << 2)   /* UDP without a fixed peer: the
                                               remote end is the last it sent to */
#define NET_CONN_LOOPBACK       (1u << 3)   /* to this machine itself          */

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
 *       For this boot (kept with the firewall's settings later: PLAN.md).
 *       -EINVAL a bad name or a cap below NET_APP_CAP_MIN, -ENOSPC no room
 *       for another app, -ENOENT no cap to take away, -EPERM not root,
 *       -EFAULT.
 */
#define NET_GUARD_LIST          96u
#define NET_GUARD_STATUS        97u
#define NET_GUARD_UNBLOCK       98u
#define NET_GUARD_FIRST         NET_GUARD_LIST
#define NET_GUARD_LAST          99u     /* 99: free, for the guard        */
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

#define NET_GUARD_STATUS_VERSION 1u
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
    uint8_t  reserved2[8];      /* 0                                          */
};
#define NET_GUARD_STATUS_SIZE_V1 128u
_Static_assert(sizeof(struct net_guard_status) == NET_GUARD_STATUS_SIZE_V1,
               "struct net_guard_status is ABI");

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
