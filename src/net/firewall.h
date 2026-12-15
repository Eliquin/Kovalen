/*
 * firewall.h - what may reach this machine from the network.
 *
 * THE RULE: DEFAULT DENY FOR WHAT COMES IN.
 * A machine on the same network (PLAN.md threat 1) must not be able to
 * talk to a program here just because that program listens on a port.
 * So a packet from the network reaches a socket only when it is
 *
 *   - part of something this machine started: a segment of an existing
 *     TCP connection (one we opened, or one a rule let in), a datagram to
 *     a connected UDP socket from its peer, or a datagram from someone an
 *     unconnected UDP socket sent to in the last UDP_PEER_MS (a DNS
 *     answer). These "replies" always pass - the firewall never breaks
 *     what the machine itself asked for;
 *   - a new TCP connection or a UDP datagram to a port root ALLOWED with
 *     a rule ("tcp 80", "udp 5000-5010", "tcp 22 from 192.168.1.0/24").
 *
 * Always allowed, whatever the rules: loopback (this machine talking to
 * itself), DHCP answers (net.c checks those against its own request) and
 * ICMP errors about our own packets (ip.c matches them to a socket).
 * Pings (ICMP echo requests) are answered only when root switched that
 * on. What is dropped gets no answer at all - no TCP reset, no ICMP "port
 * unreachable" - so a scan learns nothing, not even that we are here.
 *
 * Who does what:
 *   udp.c    datagrams that are not replies -> firewall_allows()
 *   tcp.c    segments to a listener or to no socket -> firewall_allows();
 *            segments of an existing connection pass
 *   net.c    echo requests -> firewall_allows_ping()
 * and each of them calls firewall_dropped() for what it drops: counters
 * plus a list of the last NET_FW_DROPS_MAX drops (repeats folded into one
 * entry), so `firewall drops` shows who knocked.
 *
 * THE RULES are root's: SYS_NET operations 48-55 (abi/net.h) read them
 * for anyone and change them for root only. Every change goes to the
 * kernel log (who, what) and to root's settings, /home/root/Settings/
 * firewall.conf (root's /config/firewall.conf, the settings format of
 * user/include/settings.h), which the "firewall" thread reads at boot and
 * again whenever /home moves to a disk. Until the file has been read the
 * firewall denies (no rules yet) - fail safe: an unreadable file leaves
 * new connections blocked, and a damaged one keeps only its valid rules,
 * the firewall on and pings off (firewall.c FAILING SAFE), never open.
 *
 * LOCKING. One spinlock, a leaf: nothing is called with it held, so it can
 * be taken under inet_lock and net_lock alike.
 */
#ifndef NET_FIREWALL_H
#define NET_FIREWALL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/net.h"

#define FIREWALL_ICMP   NET_FW_PROTO_ICMP
#define FIREWALL_TCP    NET_FW_PROTO_TCP
#define FIREWALL_UDP    NET_FW_PROTO_UDP

/* Where the rules are kept, and the settings "domain" they belong to. */
#define FIREWALL_STORE_PATH "/home/root/Settings/firewall.conf"
#define FIREWALL_RETRY_MS   5000        /* how often the thread looks at /home */

/* Start the firewall thread (net_init). The filtering itself works from
 * the first packet, with no rules: it denies. */
void firewall_init(void);

/* May a new connection / datagram of `protocol` from `source` reach
 * `port`? True when the firewall is off or a rule allows it. */
bool firewall_allows(uint8_t protocol, uint32_t source, uint16_t port);
/* Are pings answered? */
bool firewall_allows_ping(void);
/* Count a dropped packet and remember it in the drop list. */
void firewall_dropped(uint8_t protocol, uint32_t source, uint16_t source_port,
                      uint32_t destination, uint16_t destination_port);
/* NET_FW_CHECK: would anyone on the network reach `port`? */
int  firewall_check(uint8_t protocol, uint16_t port);

/* SYS_NET operations 48-63 (net.c passes them on). */
int64_t firewall_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3);

/* For the kernel's tests: allow / stop allowing a port without saving it
 * (a temporary rule is never written to firewall.conf), and switch the
 * filtering itself. 0 or the errors of NET_FW_ADD / NET_FW_REMOVE. */
int  firewall_allow_temporary(uint8_t protocol, uint16_t first, uint16_t last);
int  firewall_remove_temporary(uint8_t protocol, uint16_t first, uint16_t last);
/* The kernel's own changes (tests, the shell): the same checks and log as
 * the system call, without asking who the caller is. */
int  firewall_add(const struct net_fw_rule *rule, bool persist);
int  firewall_remove(const struct net_fw_rule *rule);
int  firewall_set(uint32_t option, bool on, bool persist);
void firewall_get_status(struct net_fw_status *out);
size_t firewall_get_rules(struct net_fw_rule *out, size_t max);
size_t firewall_get_drops(struct net_fw_drop *out, size_t max);
void firewall_clear_counters(void);

/* The rules as firewall.conf text, and back (exposed for the tests and
 * the fuzzer; no locks, no files). parse: how many lines it could not
 * understand; *enabled / *ping keep their value unless the text sets them. */
size_t firewall_format(char *out, size_t size, bool enabled, bool ping,
                       const struct net_fw_rule *rules, size_t count);
size_t firewall_parse(const char *text, size_t length, bool *enabled, bool *ping,
                      struct net_fw_rule *rules, size_t max, size_t *count);
/* The rules as firewall.conf at `path`, saved safely (vfs_save_atomic: the
 * whole old file or the whole new one after a power cut; owner-only) -
 * what the firewall thread saves with, and what the power-cut test
 * drives. As the caller (the thread works as root). */
int firewall_store_write(const char *path, bool enabled, bool ping,
                         const struct net_fw_rule *rules, size_t count);

/* What reading firewall.conf at `path` gave (firewall_store_read). */
struct firewall_saved {
    bool enabled, ping;                 /* as the file says - or, when it has
                                           problems, on and off (fail safe) */
    bool forced_on;                     /* a damaged file said otherwise     */
    size_t count, problems;             /* valid rules; lines not understood */
    struct net_fw_rule rules[NET_FW_RULES_MAX];
};
/* Read the rules from firewall.conf at `path` - what the firewall thread
 * loads at boot, and what the fault-injection tests check after every
 * cut (firewall_test.c): a save a crash left half done is finished or
 * undone first (best effort: a read-only disk is read as it is), then the
 * file is read and parsed, failing safe (firewall.c FAILING SAFE). 0 and
 * *out filled in; -ENOENT no file; or the error reading it (then the
 * firewall must stay as it is). As the caller. */
int firewall_store_read(const char *path, struct firewall_saved *out);

#endif
