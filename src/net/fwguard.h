/*
 * fwguard.h - the firewall's scan and flood guard (G7b; PLAN.md "G7b",
 * docs/AI.md FR-12 and FR-18 for its audit records; abi/net.h 96-99).
 *
 * WHAT IT DOES
 * The firewall (firewall.h) decides port by port. The guard looks at WHO
 * knocks: a machine that probes many closed or firewalled ports in a short
 * time is scanning us, and one that opens new connections or sends new
 * datagrams far faster than any client needs is flooding us. Either is
 * BLOCKED for a while: everything new it sends is dropped without an
 * answer, before the firewall's rules are even looked at. Each new block
 * of the same source lasts twice as long, up to an hour.
 *
 * WHAT COUNTS (only packets from the network: loopback never reaches it)
 *   a PROBE    a TCP segment (any but a reset) to a port with no listener
 *              or one the firewall drops; a unicast UDP datagram nobody
 *              asked for to such a port. Broadcasts are not probes: they
 *              are not aimed at us (a LAN's NetBIOS, SSDP ...), and a reset
 *              may be the back-scatter of someone else's spoofed traffic.
 *   NEW        a SYN to a port root allowed with a listener there; a UDP
 *              datagram nobody asked for to an allowed port with a socket.
 * Replies - segments of an existing connection, datagrams from someone a
 * socket sent to (udp.c) - never meet the guard: it can't break what this
 * machine asked for, and an established flow pays nothing for it.
 *
 * STRAGGLERS (K497). When this machine ENDS a connection itself - a reset
 * (a program closed with unread data, a listener closed with children
 * waiting, a time-out) or a connect it gave up on - the peer does not
 * know at once: what it had in flight, its FIN, a late SYN-ACK, still
 * arrive, and find no socket. Those are not probes, and a client that
 * talks a lot to one server (a package manager on one mirror, the network
 * test's rounds) would otherwise get that server blocked as a scanner -
 * each ended connection used another local port. So tcp.c tells the
 * guard each connection it ends (fwguard_tcp_ended), and a segment that
 * arrives for exactly that connection (both addresses, both ports) within
 * FWGUARD_ENDED_MS is not counted (fwguard_tcp_after_end). The memory is
 * a fixed ring of FWGUARD_ENDED_SLOTS: more ends than that in the time
 * forget the oldest, whose stragglers then count as before. Only this
 * machine's own ends fill it - nothing a sender on the network does can
 * make the guard overlook a probe, except to the exact four-tuple of a
 * connection we just ended with it.
 *
 * SCANS (the thresholds, from what real scanners do; nmap's timing
 * templates: -T5/-T4/-T3 probe as fast as answers come, hundreds to
 * thousands of ports a second; -T2 "polite" waits 0.4 s between probes;
 * -T1 "sneaky" 15 s; -T0 "paranoid" 5 minutes; masscan's default is 100
 * packets a second):
 *   FAST   FWGUARD_SCAN_PORTS different closed ports within
 *          FWGUARD_SCAN_WINDOW_MS (20 in 10 s): -T2 is caught after 8 s,
 *          anything faster at once;
 *   SLOW   FWGUARD_SLOW_PORTS within FWGUARD_SLOW_WINDOW_MS (30 in 15
 *          minutes): -T1 is caught after about 7.5 minutes.
 * -T0 (one probe every 5 minutes; 1000 ports take three and a half days)
 * is not: catching it would mean remembering every source for hours, and
 * the default deny already tells it nothing. (K415, reconsidered 30
 * December 2026 and kept: an exact long window needs an entry per source
 * held for 2.5 hours or more, which the fixed table gives up first to any
 * churn - a spoofer's included; a bounded sketch shared by sources would
 * let the internet's background scanning, or a spoofer, start a block
 * against an address that probed one port, which this guard never allows
 * (SPOOFED SOURCES below); and blocking -T0 after hours protects nothing
 * the silent default deny doesn't. Each of its probes is still a drop the
 * firewall counts and lists - Settings' "Recently blocked", `firewall
 * drops` - which is where a person sees it.) The windows are fixed (they
 * start at a source's first probe and start over when they run out), and
 * the ports in each are counted exactly - a short list per source, which
 * is full exactly when the block starts. A port probed again adds
 * nothing: a normal client trying a closed port again and again probes
 * ONE port.
 *
 * FLOODS. Each source has a token bucket per protocol for NEW packets:
 * FWGUARD_TCP_PER_S new connections a second (bursts of FWGUARD_TCP_BURST)
 * and FWGUARD_UDP_PER_S datagrams (bursts of FWGUARD_UDP_BURST). Over it,
 * the packet is dropped (counted); a source whose drops reach a burst's
 * worth before its bucket has filled up again is BLOCKED as a flood. This
 * adds to the SYN cookies in tcp.c: they keep a flood of fake SYNs from
 * using up the listeners' queues (and need no state for spoofed sources);
 * the bucket stops ONE real source from opening connections as fast as it
 * can, which cookies do not.
 *
 * WHO IS NEVER BLOCKED
 *   - loopback and this machine's own addresses: never seen here (tcp.c
 *     and udp.c only ask for packets from the network), and refused again
 *     in start_block, so no path can block them;
 *   - the gateway and the DNS servers (the adapters' settings from DHCP)
 *     are never rate-limited or blocked as a FLOOD: they are the machines
 *     we depend on, a router may well send bursts (SSDP, mDNS answers),
 *     and a flood "from" them is more likely spoofed than real;
 *   - but they ARE blocked when they SCAN. A router probing twenty closed
 *     ports of ours has been taken over, or someone on the LAN uses its
 *     address. A block only drops what is NEW from that address: our own
 *     traffic through the router, DNS answers and DHCP are replies (or
 *     handled before the firewall, net.c), so the block can't cut us off;
 *     and exempting it would give a spoofer on the LAN a free address.
 *     The DHCP server's address is not kept by the kernel; its answers go
 *     to net.c before any of this, and at home it is the gateway.
 *
 * SPOOFED SOURCES. A probe needs no handshake, so a scan can be "from"
 * any address, and blocking it is what a scan-blocker does: the harm is
 * bounded (only NEW traffic from that address, for at most an hour, root
 * can lift it, NET_GUARD_UNBLOCK). What a spoofer must NOT be able to do
 * is to un-block a real scanner by filling the table. So (the design of
 * accountk's throttle.c, which faced the same problem):
 *   - the table is fixed (FWGUARD_SETS x FWGUARD_WAYS), found by a keyed
 *     hash of the address (a key chosen at boot: which sources share a set
 *     can't be planned);
 *   - an entry whose block is running is NEVER given up for another;
 *   - otherwise the one given up has the fewest past blocks, then the
 *     least scan progress, then is the longest quiet - so a flood of
 *     one-packet sources gives up its own entries, not a scan in
 *     progress; and its past blocks are kept in a keyed bucket (the larger
 *     count wins), which a new entry for that address starts from, so a
 *     scanner pushed out comes back with its growing block time;
 *   - when every entry of a set is blocked, a new source of that set is
 *     not tracked (NET_GUARD_STATUS counts it): never an eviction of a
 *     block. The firewall's default deny still applies to it.
 * Sharing a bucket can only make a future block longer, never start one.
 *
 * COST. fwguard_refuses is one atomic load while nothing is blocked; else
 * a hash and a look at one set's 8 addresses (one cache line). The probe
 * and bucket work is the same lookup plus a look through at most 50 ports
 * (two short lists) or a few words. Both run only on
 * the "new" path above, never for an established connection's segments
 * (measured: suite net.guard, fwguard_bench.c).
 *
 * ROOT'S SETTINGS (K413). Root may switch the guard off (it then counts
 * nothing and blocks nothing, and every block is lifted) and keep an
 * ALLOW-LIST of up to NET_GUARD_ALLOW_MAX networks it never counts - a
 * monitoring host that scans this machine on purpose. Both are kept in
 * firewall.conf (firewall_conf.c; a damaged file keeps the guard ON and
 * its allow-list's valid entries) and changed only by NET_GUARD_SET:
 * root's, never an agent's (an agent's program is refused even as root,
 * and SYS_NET's agent filter, security/agents.c, never lets it call 99).
 * An allow-listed source costs a look through at most 16 entries on the
 * new path only. The thresholds stay fixed at build time (PLAN.md K502).
 *
 * KEPT ACROSS: the guard lives in the kernel, so killing or restarting
 * netk changes nothing, nor does the network-off switch (netaccess.h):
 * a scanner blocked before is blocked after, and switching the network
 * off and on, or crashing netk with a bad frame, is no way to clear it.
 * Times are uptime. A restart of the machine forgets everything - it
 * takes longer than the first block lasts. When an adapter is on another
 * network (the rules' part of G7b), the firewall forgets the sources that
 * came in on that adapter, and no other's (K422: fwguard_forget_adapter;
 * each entry remembers the adapter of its last packet). A source pushed
 * out of the table keeps its past blocks in a bucket shared by others:
 * those stay - they only lengthen a next block, and fade in
 * FWGUARD_FORGET_MS.
 *
 * LOCKING. One spinlock, taken under inet_lock (tcp.c, udp.c) or nothing.
 * Inside it nothing else is taken except the random generator's, once, for
 * the key. The audit records (security/events.c) are written by
 * fwguard_flush_audit on the inet thread, with no lock held: a block is
 * queued, and the thread kicked.
 */
#ifndef NET_FWGUARD_H
#define NET_FWGUARD_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/net.h"

/* Scans. */
#define FWGUARD_SCAN_PORTS          20
#define FWGUARD_SCAN_WINDOW_MS      10000u
#define FWGUARD_SLOW_PORTS          30
#define FWGUARD_SLOW_WINDOW_MS      (15u * 60 * 1000)
/* Blocks: the first, doubled for each repeat, at most; and how long after
 * a block's end its count is forgotten. */
#define FWGUARD_BLOCK_FIRST_MS      60000u
#define FWGUARD_BLOCK_MAX_MS        3600000u
#define FWGUARD_FORGET_MS           (6u * 3600 * 1000)
/* Floods: new things per second, and bursts, per source. */
#define FWGUARD_TCP_PER_S           20u
#define FWGUARD_TCP_BURST           50u
#define FWGUARD_UDP_PER_S           500u
#define FWGUARD_UDP_BURST           1000u
/* Stragglers (K497): connections this machine ended, remembered this
 * long (a peer's retransmissions of a SYN-ACK last about a minute) in a
 * ring this big. */
#define FWGUARD_ENDED_SLOTS         64
#define FWGUARD_ENDED_MS            120000u
/* The table. */
#define FWGUARD_SETS                64
#define FWGUARD_WAYS                8
#define FWGUARD_BUCKETS             64
/* Audit records of blocks: at most this many a minute (the rest counted,
 * and the next record says how many were not written). */
#define FWGUARD_AUDIT_PER_MINUTE    10

/* ---- on the packet path (caller: inet_lock held, packet from the network) */

/* Is `source` blocked? Then the caller drops the packet without a word.
 * Called first on the NEW path (tcp.c, udp.c; net.c for pings): before the
 * firewall's rules, so a blocked source costs one lookup. */
bool fwguard_refuses(uint32_t source);

/* `adapter` (fwguard_tcp, fwguard_udp): the one the packet came in on
 * (netdev index; FIREWALL_ADAPTER_UNKNOWN for loopback and tests).
 * A TCP segment that is not part of a connection: to a listener (`open`:
 * the firewall allowed it and a listener is there) or to a closed or
 * firewalled port. `flags`: its TCP flags. True: drop it silently - a SYN
 * over its source's rate, or a probe that has just got its source blocked. */
bool fwguard_tcp(uint32_t adapter, uint32_t source, uint16_t port, uint8_t flags, bool open);
/* K497: tcp.c ended the connection local:local_port <-> peer:peer_port
 * itself (a reset, or a connect given up); the peer's stragglers are not
 * probes (STRAGGLERS above). Only for a peer on the network. */
void fwguard_tcp_ended(uint32_t local, uint16_t local_port, uint32_t peer, uint16_t peer_port);
/* Is a segment from source:source_port to destination:port, which found
 * no socket, a straggler of a connection we ended in the last
 * FWGUARD_ENDED_MS? Then tcp.c does not show it to fwguard_tcp (counted
 * in net_guard_status.stragglers). The firewall still decides it. */
bool fwguard_tcp_after_end(uint32_t source, uint16_t source_port, uint32_t destination,
                           uint16_t port);
/* The same for a UDP datagram that is not a reply. `destination` tells a
 * broadcast (never a probe, never limited) from one to us. */
bool fwguard_udp(uint32_t adapter, uint32_t source, uint32_t destination, uint16_t port,
                 bool open);

/* The inet thread, each round, with no lock held: write the queued
 * audit records of blocks (security/events.c). */
void fwguard_flush_audit(void);

/* ---- for the firewall (`firewall explain`) and the tools -------------- */

/* Is `address` blocked now? If so *until_ms (uptime it ends) and *reason
 * (NET_GUARD_SCAN / NET_GUARD_FLOOD) say how; either may be NULL. */
bool fwguard_blocked(uint32_t address, uint64_t *until_ms, uint32_t *reason);
/* The sources blocked now, the newest block first, into `out` (kernel
 * memory; up to `max`). Returns how many there are, or -ENOMEM. */
long fwguard_list(struct net_guard_entry *out, size_t max);
/* Counters and thresholds (NET_GUARD_STATUS). */
void fwguard_get_status(struct net_guard_status *out);
/* Lift the block on `address` and forget its repeats; 0: every source,
 * and the buckets too. 0, or -ENOENT (`address` was not blocked). No
 * permission check (the system call checks): the kernel's own use. */
int  fwguard_unblock(uint32_t address);
/* K422: forget every source whose last packet came in on `adapter` (its
 * block and past blocks), as fwguard_unblock does for one; the others
 * stay. How many were blocked. FIREWALL_ADAPTER_UNKNOWN: none. */
size_t fwguard_forget_adapter(uint32_t adapter);

/* ---- root's settings (K413) ------------------------------------------- */

struct fwguard_config {
    bool on;
    size_t allow_count;
    struct net_guard_allow allow[NET_GUARD_ALLOW_MAX];
};
/* The settings now. */
void fwguard_config_get(struct fwguard_config *out);
/* Replace them (firewall.c's load of firewall.conf): entries that are not
 * valid (net_guard_allow_valid) or twice are left out, and counted in the
 * result. Switching off lifts every block. Any lock but guard_lock may be
 * held (firewall.c holds fw_lock: order fw_lock, then guard_lock). */
size_t fwguard_config_replace(const struct fwguard_config *config);
/* One change (NET_GUARD_SET's op, validated here): 0, -EINVAL, -EEXIST,
 * -ENOENT, -ENOSPC; *lifted: how many blocks it lifted. No permission
 * check, no audit: firewall_guard_set does both, and keeps it in the
 * file. Order as fwguard_config_replace. */
int fwguard_change(const struct net_guard_change *change, size_t *lifted);

/* SYS_NET 96-99 (net.c passes them on; 99, NET_GUARD_SET, goes on to
 * firewall_guard_set, which keeps the settings in firewall.conf). */
int64_t fwguard_syscall(uint64_t op, uint64_t a1, uint64_t a2);

/* ---- for the tests and benchmarks -------------------------------------- */

/* Forget every source and bucket and zero the counters (the key stays);
 * the settings back to on with an empty allow-list (as no file says). */
void fwguard_test_reset(void);
/* The guard's clock: `ms` from now on (0: uptime again). */
void fwguard_test_clock(uint64_t ms);
/* How many audit records are queued and not written yet. */
size_t fwguard_test_audit_queued(void);
/* Which set `address` falls in (the table's hash; the key made if need
 * be): for tests that fill one set on purpose. */
unsigned fwguard_test_set_of(uint32_t address);

#endif
