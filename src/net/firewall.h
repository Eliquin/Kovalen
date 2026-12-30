/*
 * firewall.h - what may reach this machine from the network, and what
 * its apps may reach (G7; the rule model, profiles and the AI parts G7b).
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
 *     answer). These "replies" pass - the firewall never breaks what the
 *     machine itself asked for - unless root BLOCKED their peer;
 *   - a new TCP connection or a UDP datagram an ALLOW rule lets in, and no
 *     BLOCK rule stops.
 *
 * Always allowed, whatever the rules: loopback (this machine talking to
 * itself), DHCP answers (net.c checks those against its own request) and
 * ICMP errors about our own packets (ip.c matches them to a socket).
 * Pings (ICMP echo requests) are answered only on a Home network, when
 * root switched that on, and never from a blocked peer. What is dropped
 * gets no answer at all - no TCP reset, no ICMP "port unreachable" - so a
 * scan learns nothing, not even that we are here.
 *
 * THE RULES (struct net_fw_rule2, abi/net.h; at most NET_FW_RULES2_MAX):
 * allow or block; in, out or both; a protocol and ports; a peer network;
 * a SUBJECT - any program, or one installed app, named by the identity
 * the hash rule checked (security/apps.h; process->net_app) and so not
 * something a program can claim, or (G8, what goes out only) one AGENT,
 * by its name in the kernel's registry (security/agents.h); a PROFILE (Home, Public or both); and
 * perhaps an end ("for 30 minutes"). Each counts its hits and remembers
 * its last use.
 *
 * HOW A PACKET IS DECIDED (firewall_explain says the same in words):
 *   in, new   1. a block rule (in/both) that matches: dropped;
 *             2. the firewall off: let in;
 *             3. an allow rule (in) that matches: let in;
 *             4. nothing: dropped (default deny).
 *   in, reply passes, unless a block rule (in/both, any protocol) names
 *             its peer's address ("a blocked address").
 *   out       at connect, at a UDP datagram to an address given with it,
 *             at a ping - never per packet of an established flow:
 *             1. a block rule (out/both) that matches: refused (-EACCES);
 *             2. a system program (not an installed app): allowed;
 *             3. an app with outgoing allow rules (in any profile): only
 *                what one of them allows in the profile now - its list;
 *             4. an app without: allowed (its `network` line decided at
 *                the socket, G7) - unless STRICT is on: refused.
 *             An AGENT's program (G8, security/agents.h) instead: after
 *             the block rules (any program's, its app's, its own), only
 *             root's allow rules about it ("agent NAME") and then its own
 *             network grants; nothing else - with rules or none, strict
 *             or not.
 *             A change ends what it now refuses: a new block rule ends
 *             the TCP connections it blocks; an app's list changing (an
 *             allow rule about it added - its first makes a list -,
 *             removed or ended) ends that app's TCP connections started
 *             here that the list as it is now refuses (K420), judged as
 *             at connect. Loopback, agents' connections and connected
 *             UDP sockets are left to the next check.
 * "Matches" means: the rule holds in the profile now, has not ended, and
 * its protocol, ports, peer and subject fit (a rule about an app matches
 * only that app's socket - for what comes in, the listening socket's).
 * Block rules win over allow rules. The firewall switched off stops only
 * the default deny for what comes in: blocks and the apps' lists stay.
 *
 * PROFILES. A network is known by its gateway's MAC address and, on
 * Wi-Fi, its name (both must match: a stranger's access point with the
 * same name has another gateway). Root marks the network the machine is
 * on Home (`firewall network home`); every other network is Public:
 * nothing in but what a rule for Public allows, and no pings. EACH
 * ADAPTER HAS ITS OWN PROFILE (K422): Home only while the network on it
 * is a Home network; Public with none, while its network changes, or
 * while its gateway's MAC isn't learned yet. What comes in is judged in
 * the profile of the adapter it came in on; what goes out, in that of the
 * adapter its route leaves on. Where the adapter can't be known
 * (FIREWALL_ADAPTER_UNKNOWN: loopback, a peer with no route), the
 * strictest of the adapters' holds - Home only while every adapter with
 * an address is on a Home network - so it fails closed. A change is
 * logged and audited, per adapter. The net thread finds it
 * (firewall_tick, from net.c's tick, which runs whenever an adapter
 * changes); until it has looked, a packet sees the network has changed
 * (netdev_generation) and gets Public. An adapter on another network than
 * the one last seen there makes the guard forget the sources that came in
 * on it - only on it (fwguard_forget_adapter).
 *
 * PINNED ARP ENTRIES (K807, net/arppin.h): root (never an agent) pins
 * the gateway's MAC - or any address's, a static entry - on a network it
 * knows, named by the gateway's IPv4 address and, on Wi-Fi, the name.
 * Where a pin holds, ARP believes no other MAC for that address. The
 * pins are kept in firewall.conf (version 6) with the rules, changes are
 * audited as firewall changes, refused claims as firewall refusals.
 *
 * TIMED RULES end by themselves: a packet never matches an ended rule (the
 * check compares the time), and firewall_tick - on the net thread's
 * deadline, netdev_stack_timer, no thread of its own - takes them out and
 * audits it. A timed rule is never saved: it lasts until its end or the
 * next start, whichever comes first.
 *
 * AUDIT (docs/AI.md FR-12, FR-18): every rule change, profile change,
 * option change and refusal of an app goes to the security log
 * (security/events.c) as a structured record - who (uid, pid, program),
 * what (the operation and the rule's id and text), the result. Records
 * driven by packets are summed up: block rules' new hits at most every
 * FIREWALL_AUDIT_MS, refusals of apps at most FIREWALL_AUDIT_BURST per
 * FIREWALL_AUDIT_MS (the rest counted in the next record). For the same
 * reason a rule's hits are exact but its last use, when packets drive it,
 * is read from the clock only at its first use and the first hit of such
 * a window - the rest are noted at the window's end, at most
 * FIREWALL_AUDIT_MS late (firewall.c, hit_packet_locked: a clock read
 * costs more than the whole check).
 *
 * WHO MAY DO WHAT. Changing anything is root's only (-EPERM), checked
 * before a pointer is touched; no app or agent has a way to change a rule.
 * Reading: anyone may read the rules and ask `explain` - a refusal must be
 * explainable to whoever got it. What is private is left out for those
 * who may not see it (NET_FW_REPORT_REDACTED): the gateway's MAC address
 * (root only, as NET_INFO's), the Wi-Fi network's name (root and the
 * person logged in, as NET_REPORT's), the list of Home networks (the
 * same), and the counters of rules about an app - when an app last
 * connected says when someone used it (root only, as the connection log
 * shows only one's own). Rules are root's for the whole machine (apps are
 * installed for everyone), so there are no "other accounts' rules" to
 * hide.
 *
 * Who calls what:
 *   udp.c    datagrams that are not replies -> firewall_allows_in();
 *            replies -> firewall_peer_blocked()
 *   tcp.c    segments to a listener or to no socket -> firewall_allows_in();
 *            segments of an existing connection -> firewall_peer_blocked()
 *   net.c    echo requests -> firewall_allows_ping(); its tick ->
 *            firewall_tick(); NET_PING -> firewall_outgoing()
 *   socket.c connect and sendto -> firewall_outgoing()
 * and each of them calls firewall_dropped() for what it drops: counters
 * plus a list of the last NET_FW_DROPS_MAX drops (repeats folded into one
 * entry), so `firewall drops` shows who knocked.
 *
 * KEEPING THE RULES: root's settings, /home/root/Settings/firewall.conf,
 * which the "firewall" thread reads at boot and again whenever /home moves
 * to a disk (firewall.c, KEEPING THE RULES and FAILING SAFE). Until the
 * file has been read the firewall denies (no rules yet).
 *
 * LOCKING. One spinlock, a leaf: nothing is called with it held, so it can
 * be taken under inet_lock and net_lock alike. firewall_tick and the
 * changes take net_lock / inet_lock themselves, never with it held; so do
 * firewall_outgoing (when it has something to decide) and
 * firewall_explain, which look up the route's adapter (net_lock, K422) -
 * never call them with net_lock held.
 */
#ifndef NET_FIREWALL_H
#define NET_FIREWALL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/net.h"
#include "net/netlog.h"

#define FIREWALL_ICMP   NET_FW_PROTO_ICMP
#define FIREWALL_TCP    NET_FW_PROTO_TCP
#define FIREWALL_UDP    NET_FW_PROTO_UDP

/* The adapter something came in or goes out on is its netdev index
 * (below NET_ADAPTERS_MAX); this where none can be known - loopback, a
 * test's packet, no route: the strictest profile (PROFILES above). */
#define FIREWALL_ADAPTER_UNKNOWN 0xFFu

/* Where the rules are kept, and the settings "domain" they belong to. */
#define FIREWALL_STORE_PATH "/home/root/Settings/firewall.conf"
/* The last good copy (K419): the same text, written after every save of
 * the file; read only when the file is damaged, to give back its block
 * rules (firewall.c, FAILING SAFE). */
#define FIREWALL_GOOD_PATH  "/home/root/Settings/firewall.conf.last-good"
/* K511: on the disk while the copy must not be written over (an earlier
 * load could not read it after a damage); its words are for a person
 * looking - only whether it exists counts. */
#define FIREWALL_KEEP_PATH  "/home/root/Settings/firewall.conf.keep-good"
#define FIREWALL_KEEP_TEXT  "firewall.conf.last-good could not be read after firewall.conf " \
                            "was damaged: it is kept, and its block rules go back in once " \
                            "it reads.\n"
#define FIREWALL_RETRY_MS   5000        /* a failed load or save, tried again */
#define FIREWALL_STORE_MAX  (64u * 1024)    /* firewall.conf is never bigger  */
/* Audit records driven by packets (the header, AUDIT). */
#define FIREWALL_AUDIT_MS     10000
#define FIREWALL_AUDIT_BURST  5
/* While a network's gateway MAC is not known: look again this often
 * (asking ARP each time). */
#define FIREWALL_NETWORK_RETRY_MS 1000

/* Start the firewall thread (net_init). The filtering itself works from
 * the first packet, with no rules: it denies. */
void firewall_init(void);
/* Wake the firewall thread: something it keeps waits to be written (the
 * network switch, netaccess.h K409). Any context. */
void firewall_kick(void);
/* K1079: shutdown, before the volumes are unmounted (storage_shutdown):
 * the thread starts no more file work, the load or save it is doing is
 * waited for (up to timeout_ms), and a change still unsaved - the rules,
 * the network switch - is written now, so the disk is free to unmount and
 * the last change is kept. Filtering goes on; nothing more is written.
 * Thread context (it sleeps). */
void firewall_shutdown(uint32_t timeout_ms);
#define FIREWALL_SHUTDOWN_MS 3000

/* May a new connection / datagram of `protocol` from `source`, come in on
 * `adapter`, reach `port`, whose socket belongs to `app` (its installed
 * app's name; NULL or "" for a system program or no socket)? Counts the
 * deciding rule's hit. firewall_allows is the same for no app. (Every
 * check below that takes an `adapter` judges in that adapter's profile.) */
bool firewall_allows_in(uint32_t adapter, uint8_t protocol, uint32_t source, uint16_t port,
                        const char *app);
bool firewall_allows(uint32_t adapter, uint8_t protocol, uint32_t source, uint16_t port);
/* Is `peer` a blocked address (the header: replies from it are dropped)?
 * One load, inline, while there are no such rules: the cost per packet of
 * an established flow is unchanged then. */
extern uint32_t firewall_blocked_count; /* firewall.c's, read-only here */
bool firewall_peer_blocked_check(uint32_t adapter, uint32_t peer);
static inline bool firewall_peer_blocked(uint32_t adapter, uint32_t peer)
{
    if (__atomic_load_n(&firewall_blocked_count, __ATOMIC_ACQUIRE) == 0)
        return false;
    return firewall_peer_blocked_check(adapter, peer);
}
/* Is a ping from `source`, come in on `adapter`, answered? */
bool firewall_allows_ping(uint32_t adapter, uint32_t source);
/* May the calling program start this (the header, "out")? `first`: a new
 * connection or a datagram to an address given with it; false for a
 * datagram on a connected socket, which only block rules can stop now
 * (its connect was checked). 0, or -EACCES (counted, audited). While no
 * rule is about what goes out and strict is off: one load, inline, no
 * call - so a datagram's cost is unchanged. Judged in the profile of the
 * adapter the route to `destination` leaves on (K422: looked up here,
 * net_lock; no route: the strictest). */
#define FIREWALL_OUT_RULES   (1u << 0)
#define FIREWALL_OUT_STRICT  (1u << 1)
extern uint32_t firewall_out_active;    /* firewall.c's, read-only here */
int  firewall_outgoing_check(uint8_t protocol, uint32_t destination, uint16_t port, bool first);
/* A program running as an AGENT (security/agents.h, G8) is always
 * checked at a new connection: it may reach only what root's rules about
 * it ("allow out ... agent NAME") or its own network grants allow, rules
 * or none. */
uint32_t agent_current(void);
static inline int firewall_outgoing(uint8_t protocol, uint32_t destination, uint16_t port,
                                    bool first)
{
    if (__atomic_load_n(&firewall_out_active, __ATOMIC_ACQUIRE) == 0 &&
        (!first || agent_current() == 0))
        return 0;
    return firewall_outgoing_check(protocol, destination, port, first);
}
/* G8, for security/agents.c: would root's rules let agent `agent` reach
 * this (an allow rule about it, no block)? Nothing counted. Does any
 * allow rule name it (then it has a network, as with a grant)? */
bool firewall_agent_allowed(uint32_t adapter, const char *agent, uint8_t protocol,
                            uint32_t destination, uint16_t port);
bool firewall_agent_has_rules(const char *agent);
/* The same for the app named (NULL: a system program), without counting or
 * auditing - the outgoing check's core, for the tests and the benchmark. */
bool firewall_outgoing_allowed(uint32_t adapter, uint8_t protocol, uint32_t destination,
                               uint16_t port, const char *app);
/* K420 review, for socket.c's connect: the rules' change count (any
 * rule added, removed, ended or the profile changed bumps it), and the
 * calling program's outgoing check made again without counting or
 * auditing - a connect whose check raced a change of the rules judges
 * itself again once the change scans can see it (sock_connect). */
uint64_t firewall_generation(void);
bool firewall_outgoing_still_allowed(uint32_t adapter, uint8_t protocol, uint32_t destination,
                                     uint16_t port);
/* K430, the same for an agent's connect: does a block rule (about the
 * agent, the calling program's app, or everyone) refuse it now? Only block rules: what its
 * grants allowed is the agents' own business (security/agents.c).
 * Nothing counted or audited; fw_lock, a leaf - inet_lock may be held. */
bool firewall_agent_blocked(uint32_t adapter, const char *agent, uint8_t protocol,
                            uint32_t destination, uint16_t port);
/* Count a dropped packet and remember it in the drop list. */
void firewall_dropped(uint8_t protocol, uint32_t source, uint16_t source_port,
                      uint32_t destination, uint16_t destination_port);
/* SOCKET_OPT_FIREWALL: would anyone on the network reach `port` of a
 * socket of `app` (NULL or "": a system program's), now? Only the rules
 * that hold for that app's socket count (K423). */
int  firewall_check(uint8_t protocol, uint16_t port, const char *app);
/* NET_FW_CHECK: the same for the calling program's own app. */
int  firewall_check_caller(uint8_t protocol, uint16_t port);
/* NET_FW_EXPLAIN: answer the question in `io` (abi/net.h). 0 or -EINVAL. */
int  firewall_explain(struct net_fw_explain *io);

/* The net thread (net.c's tick, no lock held): timed rules that ended,
 * the network and its profile, audit summaries. Returns the next deadline
 * (uptime ms, UINT64_MAX none). */
uint64_t firewall_tick(uint64_t now_ms);

/* SYS_NET operations 48-63 (net.c passes them on). */
int64_t firewall_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3);

/* Rules. The kernel's own changes (tests, the shell) make the same checks
 * and log and audit as the system call, without asking who the caller is;
 * `persist` false: never saved (the tests'; NET_FW_RULE_TEMPORARY).
 * add: the new id (> 0) or the errors of NET_FW_RULE_ADD. */
int64_t firewall_rule_add(const struct net_fw_rule2 *rule, bool persist);
int  firewall_rule_remove(uint32_t id);
/* G7's allow-in rules (struct net_fw_rule): a rule added with persist
 * holds on Home networks (as NET_FW_ADD's), a temporary one on both. */
int  firewall_add(const struct net_fw_rule *rule, bool persist);
int  firewall_remove(const struct net_fw_rule *rule);
int  firewall_allow_temporary(uint8_t protocol, uint16_t first, uint16_t last);
int  firewall_remove_temporary(uint8_t protocol, uint16_t first, uint16_t last);
int  firewall_set(uint32_t option, bool on, bool persist);
void firewall_get_status(struct net_fw_status *out);
size_t firewall_get_rules(struct net_fw_rule *out, size_t max);     /* G7's view */
size_t firewall_get_rules2(struct net_fw_rule2 *out, size_t max);   /* all */
size_t firewall_get_drops(struct net_fw_drop *out, size_t max);
void firewall_clear_counters(void);
/* The record (NET_FW_REPORT) as root sees it, header only. */
void firewall_get_report(struct net_fw_report *out);

/* Networks. Mark `n` (or with NET_FW_NETWORK_CURRENT the network now)
 * Home, or forget it (profile PUBLIC); the errors of NET_FW_NETWORK_SET. */
int  firewall_network_set(const struct net_fw_network *n, bool persist);
size_t firewall_get_networks(struct net_fw_network *out, size_t max);
/* The profile now (NET_FW_PROFILE_HOME / _PUBLIC): firewall_profile_on,
 * `adapter`'s (K422); firewall_profile, the strictest of the adapters'
 * (where the adapter isn't known). */
uint32_t firewall_profile(void);
uint32_t firewall_profile_on(uint32_t adapter);

/* The firewall's clock: uptime - plus, for the tests, an offset. A test
 * starts it (offset 0), advances it (the offset grows, and firewall_tick
 * runs at the new time, so timed rules end as they would), and stops it
 * (offset 0 again). And the network as if it were `n` (NULL: as it is -
 * the next tick looks again). */
uint64_t firewall_now(void);
void firewall_test_clock_start(void);
void firewall_test_clock_advance(uint64_t ms);
void firewall_test_clock_stop(void);
void firewall_test_network(const struct net_fw_network *n);
/* K422: the networks as if they were n[0..count), n[i] on adapter
 * adapters[i] (ascending, each below NET_ADAPTERS_MAX; named "testN").
 * As the net thread's look: each adapter's profile from its network, and
 * one that moved to another network makes the guard forget what came in
 * on it. firewall_test_network(n) is n on adapter 0; (NULL) lets go of
 * them all, and the real networks are measured against what was seen
 * before the test. */
void firewall_test_networks(const struct net_fw_network *n, const uint8_t *adapters,
                            size_t count);
/* Tests: wait (up to timeout_ms) until the firewall thread has nothing
 * left to save - a rule a test added or removed is written in the
 * background, which a test measuring the whole system's memory must not
 * see half done. */
void firewall_test_settle(uint32_t timeout_ms);
/* Tests (K1079): undo firewall_shutdown (the thread may write again, and
 * is woken), and read its state: shut down, and in file work now. */
void firewall_test_resume(void);
void firewall_test_file_work(bool *stopped, bool *working);
/* Tests: read firewall.conf again, as at boot or when /home moves (the
 * thread does it; firewall_test_settle waits for it). */
void firewall_test_reload(void);
/* Tests (K511): the same, as a boot would - forgetting what only memory
 * held (that the last good copy is to be kept). */
void firewall_test_reboot(void);
/* Tests (K425): how often the firewall thread has woken since boot, and
 * whether it sleeps now with no deadline (nothing to do until kicked). */
void firewall_test_thread(uint64_t *wakes, bool *idle);
/* Tests: are two sets of networks the same by identity (gateway MAC, and
 * the Wi-Fi name where both know it)? What "another network" means for
 * forgetting the guard's blocks. */
bool firewall_test_same_networks(const struct net_fw_network *a, size_t na,
                                 const struct net_fw_network *b, size_t nb);
/* Tests: the kernel's own threads (no process) count as the app `app`
 * for firewall_outgoing (NULL: as system programs again) - so a kernel
 * test can drive sock_connect, sock_sendto and NET_PING as an app would.
 * An app's real identity is the one its process carries (apps_test.c
 * runs an installed app). */
void firewall_test_app(const char *app);
/* The last good copy's read at the next loads fails with `err` (K419
 * review); 0: read as normal. */
void firewall_test_good_read_error(int err);
/* Tests: has the firewall looked at the adapters as they are now (nothing
 * pending)? A test that blocks with the guard waits for it first: a
 * network change seen later forgets the guard's blocks mid-test. */
bool firewall_test_network_seen(void);

/* NET_GUARD_SET (K413; fwguard.c's syscall asks): may the caller change
 * the guard's settings? 0, or -EPERM - not root, or an agent's program
 * (never, even as root) - audited. Then firewall_guard_set: the change
 * (fwguard_change) and firewall.conf marked unsaved in one step under
 * the firewall's lock, logged and audited; fwguard_change's results. */
int firewall_guard_set_allowed(void);
int firewall_guard_set(const struct net_guard_change *change);

/* NET_APP_CAP (the caller checked root): netlog_app_cap, and firewall.conf
 * marked unsaved in the same step under the firewall's lock, so the cap is
 * kept across a restart (K412) and a load can't come between the two.
 * netlog_app_cap's results. */
int firewall_app_cap(const char *app, uint64_t bytes);

/* K807, pinned ARP entries (arppin.h): is `p` one that may be stored and
 * saved - its network (a gateway address; a name exactly when WIRELESS),
 * its address and its MAC all ones a machine can have, nothing else set?
 * The kernel's NET_FW_ARP_PIN_SET and firewall.conf's reader both ask
 * (firewall_conf.c: no locks, built for the fuzzer too). */
bool firewall_arp_pin_valid(const struct net_arp_pin *p);
/* NET_FW_ARP_PIN_SET's rule: 0 for root, -EPERM for anyone else and for any
 * agent (refusals recorded). */
int firewall_arp_pin_allowed(void);
/* NET_FW_ARP_PIN_SET once allowed: arppin_set, then logged, audited and
 * saved with the rules by the firewall thread. 0 or arppin_set's error. */
int firewall_arp_pin(const struct net_arp_pin *in);

/*
 * firewall.conf as text, and back (firewall_conf.c; exposed for the tests
 * and the fuzzer: no locks, no files).
 */
struct firewall_conf {
    bool enabled, ping, strict;
    /* The scan and flood guard's switch and allow-list (version 5, K413;
     * fwguard.h ROOT'S SETTINGS). An older file: on, none. */
    bool guard;
    size_t guard_allow_count;
    struct net_guard_allow guard_allow[NET_GUARD_ALLOW_MAX];
    size_t count;                       /* rules                             */
    struct net_fw_rule2 rules[NET_FW_RULES2_MAX];
    size_t network_count;               /* Home networks                     */
    struct net_fw_network networks[NET_FW_NETWORKS_MAX];
    size_t cap_count;                   /* each app's network cap (K412)     */
    struct netlog_cap caps[NETLOG_CAPS_MAX];
    size_t pin_count;                   /* pinned ARP entries (version 6, K807) */
    struct net_arp_pin pins[NET_ARP_PINS_MAX];
};
/* format: the bytes wanted (>= size: cut off; always '\0'-terminated). Only
 * rules that may be saved (not timed, not temporary) - the caller's job. */
size_t firewall_format(char *out, size_t size, const struct firewall_conf *conf);
/* parse: how many lines (or list entries) it could not understand. The
 * rules and networks are replaced; enabled / ping / strict keep their
 * value unless the text sets them. `info` (may be NULL): `migrated`, a G7
 * file ("allow" lines) - its rules became "allow in ... profile home";
 * `rule_problems`, how many of the problems may have cost a rule
 * (firewall_conf.c FAILING SAFE). */
struct firewall_parse_info {
    bool migrated;
    bool outdated;                      /* a whole version 2, 3 or 4 file:
                                           written again in today's version */
    size_t rule_problems;
};
size_t firewall_parse(const char *text, size_t length, struct firewall_conf *conf,
                      struct firewall_parse_info *info);
/* The rules as firewall.conf at `path`, saved safely (vfs_save_atomic:
 * the whole old file or the whole new one after a power cut; owner-only)
 * - what the firewall thread saves with, and what the power-cut tests
 * drive. As the caller (the thread works as root). */
int firewall_store_write(const char *path, const struct firewall_conf *conf);

/* What reading firewall.conf at `path` gave (firewall_store_read). */
struct firewall_saved {
    struct firewall_conf conf;          /* as the file says - or, when it has
                                           problems, on, no pings, strict
                                           (fail safe)                       */
    bool forced;                        /* a damaged file said otherwise     */
    bool migrated;                      /* a G7 file                         */
    bool outdated;                      /* a version 2, 3 or 4 file          */
    size_t problems;                    /* lines not understood              */
};
/* K419: add to `conf` every block rule of `good` (a whole, undamaged
 * copy) that `conf` does not hold, while there is room; how many were
 * added (*no_room: how many did not fit; may be NULL). Only BLOCK rules -
 * and (K807) pinned ARP entries the damaged file lost, which likewise
 * only close more (a MAC not believed): the damaged file's allow rules,
 * options and lists stay as failing safe left them. A pin of the copy
 * whose network and address the file pins to another MAC is not added
 * (the file's stays: root's newer choice, damaged or not). */
size_t firewall_restore_blocks(struct firewall_conf *conf, const struct firewall_conf *good,
                               size_t *no_room);

/* Read the rules from firewall.conf at `path` - what the firewall thread
 * loads at boot, and what the fault-injection tests check after every
 * cut (firewall_test.c): a save a crash left half done is finished or
 * undone first (best effort: a read-only disk is read as it is), then the
 * file is read and parsed, failing safe (firewall_conf.c FAILING SAFE). 0
 * and *out filled in; -ENOENT no file; or the error reading it (then the
 * firewall must stay as it is). As the caller. */
int firewall_store_read(const char *path, struct firewall_saved *out);

#endif
