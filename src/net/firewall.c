/*
 * firewall.c - the firewall: its rules, the profile of each adapter's
 * network, the questions udp.c, tcp.c, net.c and socket.c ask, the
 * counters and the drop list, audit records, SYS_NET operations 48-61,
 * and keeping it all in root's firewall.conf (the text: firewall_conf.c).
 * firewall.h says what passes and why; this file is how.
 *
 * THE HOT PATH. A new connection or datagram from the network
 * (firewall_allows_in) costs a binary search in an index of the rules for
 * what comes in, kept per protocol and sorted by first port, and a walk
 * back over only the rules whose ports could hold the packet's port (a
 * running maximum of the last port stops the walk: rules that end before
 * the port are never looked at). So 256 rules on 256 different ports cost
 * about what 16 do; rules over wide port ranges are still walked
 * (benchmark: net.fw). The clock is not read unless a timed rule exists
 * or a rule is used for the first time in a while (hit_packet_locked). A reply (a segment of an established connection)
 * costs one load while there are no blocked addresses; with them, a
 * binary search per distinct prefix length in the sorted list of blocked
 * networks. An outgoing check (at connect, never per packet) is one load
 * for programs no rule is about; else, under the lock, the block rules
 * about any program (those for any protocol with a peer by a binary
 * search per prefix length, the rest in turn) and only the rules about
 * the caller's own app or agent, found by a binary search of an index by
 * subject (K421; before, a walk over every rule for what goes out). The
 * indexes are rebuilt (n log n, n <= 256) at every change of the rules -
 * rare - under the lock that the checks take.
 *
 * KEEPING THE RULES. Files can't be read or written with a spinlock held,
 * nor on the packet path, so a small kernel thread ("firewall") does it:
 *
 *   - LOADING: once /home is there, it reads firewall.conf (as root). The
 *     rules in the file replace the ones in memory - except the ones never
 *     saved (temporary ones, the tests'; timed ones) and changes root made
 *     before the file could be read, which are kept and written back. When
 *     /home moves (homes in memory at boot, then a disk is found:
 *     homes_where() changes), the file is read again from the new place.
 *   - SAVING: a change marks the rules "unsaved" and wakes the thread,
 *     which writes the file with vfs_save_atomic (docs/SAFE_SAVING.md):
 *     firewall.conf.new completely and synced, then renamed over
 *     firewall.conf in one step. A power cut at any moment leaves the old
 *     file or the new one; a .new left behind is deleted at the next load.
 *     A failed save - a full or read-only disk - is retried every
 *     FIREWALL_RETRY_MS; NET_FW_STATUS shows NET_FW_UNSAVED meanwhile. The
 *     rules in memory, the ones that filter, never depend on a save.
 *   - A G7 file is read (its allow rules become Home-only) and saved again
 *     in today's version at once, as is a version 2, 3 or 4 one (version
 *     4 carries a checksum, K404; version 5 the guard's settings, K413);
 *     a damaged one fails safe (firewall_conf.c), and its block rules
 *     come back from the last good copy (K419, firewall_conf.c).
 *   - THE GUARD'S SETTINGS (fwguard.h ROOT'S SETTINGS) are kept in the
 *     same file (K413): NET_GUARD_SET goes through firewall_guard_set,
 *     the load hands them to fwguard_config_replace, the save asks
 *     fwguard_config_get. Lock order: fw_lock, then the guard's lock.
 *   - THE NETWORK-OFF SWITCH (netaccess.h, K409) is kept in its own file
 *     in the same folder, network-switch, read and written by this
 *     thread at the same times (netaccess_store_load / _save).
 *   - EACH APP'S NETWORK CAP (netlog.h) is kept in the same file (K412):
 *     NET_APP_CAP goes through firewall_app_cap, the load hands the file's
 *     caps to netlog_caps_replace, the save asks netlog_caps_get. Lock
 *     order: fw_lock, then netlog's apps_lock.
 *
 * THE NETWORK (firewall.h, PROFILES): firewall_tick, on the net thread,
 * looks at every adapter with an address - its gateway, the gateway's MAC
 * from the ARP cache (asked for when not there), the Wi-Fi network's name
 * - whenever an adapter changed (netdev_generation), and again every
 * FIREWALL_NETWORK_RETRY_MS while a gateway's MAC is not known. Each
 * adapter gets its own profile from its own network (K422; "PER
 * ADAPTER" below says which adapter judges what).
 */
#include "net/firewall.h"
#include "net/netaccess.h"
#include "net/fwguard.h"
#include "net/arppin.h"
#include "net/inet.h"
#include "net/net.h"
#include "net/wifi/wifi.h"
#include "drivers/net/netdev.h"
#include "security/security.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "session/homes.h"
#include "proc/accounts.h"
#include "proc/cred.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"
#include "abi/security.h"
#include <stdarg.h>
#include "security/agents.h"

#define IPV4_ARGS(a) (a) >> 24, ((a) >> 16) & 0xFF, ((a) >> 8) & 0xFF, (a) & 0xFF
/* Escalating looks at a gateway whose MAC isn't known: every
 * FIREWALL_NETWORK_RETRY_MS for this many, then every 30 s. */
#define NETWORK_FAST_TRIES      10
#define NETWORK_SLOW_RETRY_MS   30000

/* A rule and what the hot path needs precomputed. */
struct fw_rule {
    struct net_fw_rule2 r;              /* id, counters and times included   */
    uint32_t mask;                      /* of r.prefix                       */
    uint64_t noted_hits;                /* hits whose time and audit are done */
    uint32_t last_peer;                 /* block rules: the last one stopped */
    uint32_t subject_hash;              /* of an app's name: a quick compare  */
};

/* The index for what comes in: one per protocol (TCP, UDP), sorted by
 * `first`; max_last[i] is the largest `last` of entries 0..i. Rules for
 * any protocol are in both, over every port. */
struct fw_span {
    uint16_t first, last;
    uint16_t rule;                      /* index into fw.rules               */
    uint16_t max_last;
};

/* A blocked address (firewall.h): a block rule in/both, any protocol,
 * with a peer. Sorted by (prefix, peer); prefixes[] the distinct lengths.
 * The same shape indexes the block rules OUT/both, any protocol and any
 * program, with a peer (K421: out_peer). */
struct fw_blocked {
    uint32_t peer;
    uint8_t  prefix;
    uint16_t rule;
};

/* The index for what goes out by whom (K421): every out/both rule about
 * an app or an agent, sorted by (kind, hash of the name, rule index), so
 * a connect looks only at the rules about its own app or agent. */
struct fw_subject {
    uint32_t hash;                      /* name_hash(r.subject)              */
    uint8_t  kind;                      /* NET_FW_SUBJECT_APP / _AGENT       */
    uint16_t rule;
};

/* The distinct prefix lengths of a sorted fw_blocked table, longest first. */
struct fw_prefixes {
    uint8_t len[33];
    size_t count;
};

static struct spinlock fw_lock = SPINLOCK_INIT("firewall");
static struct wait_queue fw_wake = WAIT_QUEUE_INIT(fw_wake, "firewall");

/* Read without the lock on the hot paths (atomics; written under it). */
uint32_t firewall_blocked_count;        /* fw.blocked entries (firewall.h)   */
static uint32_t out_count;              /* rules out/both                    */
static uint32_t out_block_count;        /* of them, block rules              */
/* firewall.h's inline fast path: nonzero while anything out is decided
 * (FIREWALL_OUT_RULES, FIREWALL_OUT_STRICT). */
uint32_t firewall_out_active;
static int64_t test_offset;             /* the tests' clock, minus uptime    */
/* The tests' app for the kernel's own threads (firewall_test_app). */
/* For the tests: the last good copy's read fails with this (0: read it). */
static int test_good_read_error;
static char test_app[NET_FW_SUBJECT_MAX];

/* Everything below: fw_lock. */
static struct {
    bool enabled, ping, strict, forced;
    bool restored;                      /* K419: blocks given back on load   */
    /* K419 review: the file was damaged and its last good copy could not
     * be read (an error, not "there is none"): the copy may still hold
     * block rules the damage cost, so no save writes over it - root's
     * changes included (a later damage then gives back an older copy's
     * blocks: only closes more). Cleared by a load that reads the copy.
     * K511: it outlives the boot - before a save writes the file whole
     * while it is set, the mark FIREWALL_KEEP_PATH goes on the disk, and
     * a load that finds the mark reads the copy even of a whole file
     * (store_load). */
    bool keep_good;
    struct fw_rule rules[NET_FW_RULES2_MAX];
    size_t count;
    uint32_t next_id;
    uint64_t generation;
    uint64_t next_end;                  /* the earliest end of a timed rule  */
    /* The indexes (rebuild_locked). */
    struct fw_span in_index[2][NET_FW_RULES2_MAX];
    size_t in_count[2];
    uint16_t in_any[NET_FW_RULES2_MAX]; /* in/both, any protocol: pings      */
    size_t in_any_count;
    struct fw_blocked blocked[NET_FW_RULES2_MAX];
    uint8_t blocked_prefixes[33];
    size_t blocked_prefix_count;
    /* What goes out (K421; decide_out_locked). Block rules out/both about
     * any program: those for any protocol with a peer by address
     * (out_peer, as `blocked`), the rest in rule order (out_any). Rules
     * about an app or an agent, block or allow: by subject. Allow rules
     * about any program decide nothing out (firewall.h, "out") and are in
     * none of them. */
    struct fw_blocked out_peer[NET_FW_RULES2_MAX];
    size_t out_peer_count;
    struct fw_prefixes out_peer_prefixes;
    uint16_t out_any[NET_FW_RULES2_MAX];
    size_t out_any_count;
    struct fw_subject out_subject[NET_FW_RULES2_MAX];
    size_t out_subject_count;
    /* Networks. */
    struct net_fw_network homes[NET_FW_NETWORKS_MAX];
    size_t home_count;
    struct net_fw_network up[NET_ADAPTERS_MAX];   /* the networks now      */
    uint8_t up_adapter[NET_ADAPTERS_MAX];           /* up[i] is on adapter.. */
    size_t up_count;
    bool pending;                       /* a gateway's MAC isn't known       */
    unsigned pending_tries;
    uint64_t next_look;                 /* look again (pending), fw clock    */
    uint64_t net_generation;            /* netdev_generation looked at       */
    bool looked;                        /* looked at least once              */
    bool test_network;                  /* a test set the network            */
    /* The strictest of the adapters' profiles: Home only when every
     * adapter with a network is Home (NET_FW_REPORT's `profile`; the
     * profile where the adapter can't be known). */
    uint32_t profile;
    uint64_t profile_since, profile_changes;
    /* K422: each adapter's own, by its index - Public without a network -
     * and its name for the log and the report ("" until it had one). */
    uint8_t adapter_profile[NET_ADAPTERS_MAX];
    uint64_t adapter_since[NET_ADAPTERS_MAX];
    char adapter_name[NET_ADAPTERS_MAX][8];
    /* Counters. */
    uint64_t dropped_tcp, dropped_udp, dropped_icmp, allowed;
    uint64_t blocked_in, blocked_out, app_refused, rules_ended;
    /* The drop list: a ring, drops[newest] the latest. */
    struct net_fw_drop drops[NET_FW_DROPS_MAX];
    size_t drop_newest, drop_count;
    /* What packets drive (firewall.h, AUDIT): rules' last use and block
     * summaries are noted when this comes (fw clock; 0: nothing waits). */
    uint64_t usage_due;
    uint64_t refusal_window;            /* start of the burst's window       */
    uint32_t refusals_in_window;
    uint64_t refusals_unsaid;           /* not audited (over the burst)      */
    /* Keeping the rules. */
    bool loaded;                        /* the file (where it is now) was read */
    bool unsaved;                       /* a change isn't in the file yet      */
    bool changed_before_load;           /* root changed something meanwhile    */
    bool kick;                          /* the thread has work                 */
    char store[64];                     /* NET_FW_STATUS: where, or why not    */
} fw = {
    .enabled = true,                    /* default deny, from the first packet */
    .ping = false,
    .next_id = 1,
    .next_end = UINT64_MAX,
    .profile = NET_FW_PROFILE_PUBLIC,   /* until a network is known: Public */
    .adapter_profile = { NET_FW_PROFILE_PUBLIC, NET_FW_PROFILE_PUBLIC, NET_FW_PROFILE_PUBLIC,
                         NET_FW_PROFILE_PUBLIC },
    .store = "not read yet",
};

/* ------------------------------------------------------------- clock -- */

uint64_t firewall_now(void)
{
    return (uint64_t)((int64_t)timer_uptime_ms() + __atomic_load_n(&test_offset,
                                                                    __ATOMIC_RELAXED));
}

/* A deadline of the firewall's clock as an uptime (netdev_stack_timer). */
static uint64_t to_uptime(uint64_t when)
{
    if (when == UINT64_MAX)
        return UINT64_MAX;
    int64_t real = (int64_t)when - __atomic_load_n(&test_offset, __ATOMIC_RELAXED);
    return real < 0 ? 0 : (uint64_t)real;
}

/* ----------------------------------------------------------- matching -- */

static uint32_t prefix_mask(uint8_t prefix)
{
    return prefix == 0 ? 0 : prefix >= 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> prefix);
}

static bool ended(const struct fw_rule *f, uint64_t now)
{
    return f->r.expires_ms != 0 && now >= f->r.expires_ms;
}

/* FNV-1a over an app's name: rules compare it before the name. */
static uint32_t name_hash(const char *name)
{
    uint32_t h = 2166136261u;
    for (; *name != '\0'; name++)
        h = (h ^ (uint8_t)*name) * 16777619u;
    return h;
}

static bool subject_fits(const struct fw_rule *f, const char *app)
{
    if (f->r.subject_kind == NET_FW_SUBJECT_ANY)
        return true;
    /* A rule about an agent holds only for that agent's connections
     * (decide_out_locked's second pass; G8). */
    return f->r.subject_kind == NET_FW_SUBJECT_APP && app != NULL && app[0] != '\0' &&
           strcmp(f->r.subject, app) == 0;
}

/* The app a call of the current thread speaks for: its process's (G7b),
 * or for the kernel's own threads the tests' (firewall_test_app). NULL:
 * a system program, or no app. */
static const char *calling_app(void)
{
    struct process *p = process_current();
    return p != NULL ? (p->net_app[0] != '\0' ? p->net_app : NULL)
                     : test_app[0] != '\0' ? test_app : NULL;
}

/* Does rule `f` hold for this peer and port, now, in this profile - its
 * subject and direction aside (the caller checked them, or its index
 * chose them)? port 0: ICMP (only rules for any protocol). */
static bool target_fits(const struct fw_rule *f, uint8_t protocol, uint32_t peer,
                        uint16_t port, uint32_t profile, uint64_t now)
{
    if (!(f->r.profiles & profile) || ended(f, now))
        return false;
    if (f->r.protocol != NET_FW_PROTO_ANY &&
        (f->r.protocol != protocol || port < f->r.port_first || port > f->r.port_last))
        return false;
    return (peer & f->mask) == f->r.peer;
}

/* Does rule `f` hold for this, apart from its direction (the caller's
 * index chose that)? */
static bool fits(const struct fw_rule *f, uint8_t protocol, uint32_t peer, uint16_t port,
                 const char *app, uint32_t profile, uint64_t now)
{
    return target_fits(f, protocol, peer, port, profile, now) && subject_fits(f, app);
}

_Static_assert(NET_ADAPTERS_MAX == 4, "fw.adapter_profile's initializer has one per adapter");
_Static_assert(NET_ADAPTERS_MAX <= FIREWALL_ADAPTER_UNKNOWN, "an adapter's index fits a byte");

/* The profile now for what comes in on, or goes out on, `adapter` (lock
 * held; K422): that adapter's own - Public without a network on it. Where
 * the adapter can't be known (FIREWALL_ADAPTER_UNKNOWN: loopback, a
 * question with no route), the strictest of the adapters' (fails
 * closed). Public while the network changed and the net thread has not
 * looked at it yet. */
static uint32_t profile_locked(uint32_t adapter)
{
    uint32_t profile = adapter < NET_ADAPTERS_MAX ? fw.adapter_profile[adapter] : fw.profile;
    /* Public is the floor: nothing to check (the common case on the
     * packet path of a machine away from home, and of the tests). */
    if (profile == NET_FW_PROFILE_PUBLIC || fw.test_network)
        return profile;
    if (!fw.looked || netdev_generation() != fw.net_generation)
        return NET_FW_PROFILE_PUBLIC;
    return profile;
}

/* What comes in, new (lock held): the block rule that stops it (index) or
 * -1, and in *allow the oldest allow rule that lets it in, or -1. */
static int decide_in_locked(uint8_t protocol, uint32_t source, uint16_t port, const char *app,
                            uint32_t profile, uint64_t now, int *allow)
{
    *allow = -1;
    if (protocol == NET_FW_PROTO_ICMP) {
        for (size_t i = 0; i < fw.in_any_count; i++) {
            const struct fw_rule *f = &fw.rules[fw.in_any[i]];
            if (fits(f, protocol, source, 0, app, profile, now)) {
                if (f->r.action == NET_FW_BLOCK)
                    return fw.in_any[i];
                if (*allow < 0 || fw.in_any[i] < *allow)
                    *allow = fw.in_any[i];
            }
        }
        return -1;
    }
    int which = protocol == NET_FW_PROTO_TCP ? 0 : protocol == NET_FW_PROTO_UDP ? 1 : -1;
    if (which < 0)
        return -1;
    const struct fw_span *spans = fw.in_index[which];
    size_t n = fw.in_count[which];
    /* The last span with first <= port, then back while one could reach. */
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (spans[mid].first <= port)
            lo = mid + 1;
        else
            hi = mid;
    }
    for (size_t i = lo; i-- > 0 && spans[i].max_last >= port;) {
        if (spans[i].last < port)
            continue;
        const struct fw_rule *f = &fw.rules[spans[i].rule];
        if (!fits(f, protocol, source, port, app, profile, now))
            continue;
        if (f->r.action == NET_FW_BLOCK)
            return spans[i].rule;
        if (*allow < 0 || spans[i].rule < *allow)
            *allow = spans[i].rule;
    }
    return -1;
}

/* Is `peer` blocked (lock held)? The rule's index or -1. */
static int blocked_locked(uint32_t peer, uint32_t profile, uint64_t now)
{
    for (size_t k = 0; k < fw.blocked_prefix_count; k++) {
        uint8_t prefix = fw.blocked_prefixes[k];
        uint32_t key = peer & prefix_mask(prefix);
        /* The first entry of this prefix with peer >= key. */
        size_t total = __atomic_load_n(&firewall_blocked_count, __ATOMIC_RELAXED);
        size_t lo = 0, hi = total;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            const struct fw_blocked *b = &fw.blocked[mid];
            if (b->prefix < prefix || (b->prefix == prefix && b->peer < key))
                lo = mid + 1;
            else
                hi = mid;
        }
        for (size_t i = lo; i < total && fw.blocked[i].prefix == prefix &&
                            fw.blocked[i].peer == key; i++) {
            const struct fw_rule *f = &fw.rules[fw.blocked[i].rule];
            if ((f->r.profiles & profile) && !ended(f, now))
                return fw.blocked[i].rule;
        }
    }
    return -1;
}

enum out_reason {
    OUT_BLOCKED = NET_FW_REASON_BLOCK_RULE,
    OUT_ALLOWED = NET_FW_REASON_ALLOW_RULE,
    OUT_SYSTEM = NET_FW_REASON_SYSTEM,
    OUT_NO_RULES = NET_FW_REASON_APP_NO_RULES,
    OUT_NOT_LISTED = NET_FW_REASON_APP_NOT_LISTED,
    OUT_STRICT = NET_FW_REASON_STRICT,
    OUT_AGENT = NET_FW_REASON_AGENT,    /* no rule of root's for the agent:
                                           its own grants decide (G8)     */
};

/* The lowest index of a block rule in out_peer that holds for
 * `destination` now (lock held), or -1: a binary search per distinct
 * prefix length, as blocked_locked. */
static int out_peer_blocked_locked(uint32_t destination, uint32_t profile, uint64_t now)
{
    int found = -1;
    for (size_t k = 0; k < fw.out_peer_prefixes.count; k++) {
        uint8_t prefix = fw.out_peer_prefixes.len[k];
        uint32_t key = destination & prefix_mask(prefix);
        size_t lo = 0, hi = fw.out_peer_count;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            const struct fw_blocked *b = &fw.out_peer[mid];
            if (b->prefix < prefix || (b->prefix == prefix && b->peer < key))
                lo = mid + 1;
            else
                hi = mid;
        }
        for (size_t i = lo; i < fw.out_peer_count && fw.out_peer[i].prefix == prefix &&
                            fw.out_peer[i].peer == key; i++) {
            const struct fw_rule *f = &fw.rules[fw.out_peer[i].rule];
            if ((f->r.profiles & profile) && !ended(f, now) &&
                (found < 0 || fw.out_peer[i].rule < found))
                found = fw.out_peer[i].rule;
        }
    }
    return found;
}

/* The first entry of out_subject about (kind, hash) (lock held); the
 * group runs while kind and hash stay the same. */
static size_t out_subject_first(uint8_t kind, uint32_t hash)
{
    size_t lo = 0, hi = fw.out_subject_count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        const struct fw_subject *e = &fw.out_subject[mid];
        if (e->kind < kind || (e->kind == kind && e->hash < hash))
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* What goes out (lock held): the reason (firewall.h, "out") and in *rule
 * the deciding rule's index, or -1.
 *
 * K421: before, this walked every out/both rule for each connect (11.6 us
 * at 256 rules under QEMU). Now it looks only at what can matter: the
 * block rules about any program (by destination for those with a peer
 * and any protocol - the common "block both with ADDRESS" - the others
 * in turn), and the rules about the caller's own app or agent (one group
 * of out_subject). The answer is the same as the walk's: a block wins and
 * names the oldest matching block rule (the lowest index, as the walk in
 * rule order found first); otherwise the oldest matching allow rule. */
static enum out_reason decide_out_locked(uint8_t protocol, uint32_t destination, uint16_t port,
                                         const char *app, const char *agent, bool first,
                                         uint32_t profile, uint64_t now, int *rule)
{
    *rule = -1;
    if (app != NULL && app[0] == '\0')
        app = NULL;
    /* 1. Block rules, any program's (the lowest index wins). */
    int block = out_peer_blocked_locked(destination, profile, now);
    for (size_t i = 0; i < fw.out_any_count; i++) {
        if (block >= 0 && fw.out_any[i] > block)
            break;                              /* (in rule order: none older) */
        if (fits(&fw.rules[fw.out_any[i]], protocol, destination, port, NULL, profile, now)) {
            block = fw.out_any[i];
            break;
        }
    }
    /* 2. The rules about its app, and about its agent (block or allow). */
    bool listed = false;
    int allow = -1;
    for (int pass = 0; pass < 2; pass++) {
        const char *name = pass == 0 ? app : agent;
        uint8_t kind = pass == 0 ? NET_FW_SUBJECT_APP : NET_FW_SUBJECT_AGENT;
        if (name == NULL)
            continue;
        uint32_t hash = name_hash(name);
        for (size_t i = out_subject_first(kind, hash);
             i < fw.out_subject_count && fw.out_subject[i].kind == kind &&
             fw.out_subject[i].hash == hash; i++) {
            int index = fw.out_subject[i].rule;
            const struct fw_rule *f = &fw.rules[index];
            if (strcmp(f->r.subject, name) != 0)
                continue;                       /* (another name, same hash) */
            /* The subject is checked (the kind by the index, the name
             * here): only the target is left. */
            bool holds = target_fits(f, protocol, destination, port, profile, now);
            if (f->r.action == NET_FW_BLOCK) {
                if (holds && (block < 0 || index < block))
                    block = index;
                continue;
            }
            /* An agent (G8): only root's allow rules about it count; an
             * app's list is not an agent's (it is stricter: nothing
             * without a rule or a grant). */
            if (!first || (pass == 0 && agent != NULL))
                continue;
            if (pass == 0 && !ended(f, now))
                listed = true;                  /* in any profile: a list */
            if (holds && (allow < 0 || index < allow))
                allow = index;
        }
    }
    if (block >= 0) {
        *rule = block;
        return OUT_BLOCKED;
    }
    if (!first)
        return OUT_ALLOWED;
    if (agent != NULL) {
        *rule = allow;
        return allow >= 0 ? OUT_ALLOWED : OUT_AGENT;
    }
    if (app == NULL)
        return OUT_SYSTEM;
    if (listed) {
        *rule = allow;
        return allow >= 0 ? OUT_ALLOWED : OUT_NOT_LISTED;
    }
    return fw.strict ? OUT_STRICT : OUT_NO_RULES;
}

/* A hit from a system call (a connection being made): the exact time. */
static void hit_locked(int index, uint64_t now)
{
    if (index < 0)
        return;
    struct fw_rule *f = &fw.rules[index];
    f->r.hits++;
    f->noted_hits = f->r.hits;
    f->r.last_used_ms = now;
}

/* A hit from a packet. Reading the clock costs more than the rest of the
 * check together (under emulation ten times more), and a flood would pay
 * it for every packet: so the time is read only for a rule's first use
 * and the first hit of a FIREWALL_AUDIT_MS window; the net thread notes
 * the rest at the window's end (note_usage): a rule's last use is then
 * at most FIREWALL_AUDIT_MS late, its hits always exact. *now: the time
 * if already read (0: not yet). True: the caller must ask the net thread
 * for the window's end (netdev_stack_timer(fw.usage_due)). */
static bool hit_packet_locked(int index, uint64_t *now)
{
    struct fw_rule *f = &fw.rules[index];
    f->r.hits++;
    bool window = fw.usage_due == 0;
    if (!window && f->r.last_used_ms != 0)
        return false;
    if (*now == 0)
        *now = firewall_now();
    f->r.last_used_ms = *now;
    if (!window)
        return false;
    fw.usage_due = *now + FIREWALL_AUDIT_MS;
    return true;
}

/* The time when a timed rule is there to end (lock held), else 0: what
 * the packet path needs, without a clock read in the common case. */
static uint64_t clock_if_timed_locked(void)
{
    return fw.next_end != UINT64_MAX ? firewall_now() : 0;
}

/* ---------------------------------------------------------- the index -- */

static int span_order(const struct fw_span *a, const struct fw_span *b)
{
    return a->first != b->first ? (a->first < b->first ? -1 : 1) : 0;
}

/* Rebuild the indexes after any change of fw.rules (lock held). */
static void rebuild_locked(void)
{
    size_t in_n[2] = { 0, 0 }, any_n = 0, blocked_n = 0, out_n = 0, out_blocks = 0;
    size_t peer_n = 0, any_out_n = 0, subject_n = 0;
    uint64_t next_end = UINT64_MAX;
    for (size_t i = 0; i < fw.count; i++) {
        struct fw_rule *f = &fw.rules[i];
        f->mask = prefix_mask(f->r.prefix);
        f->subject_hash = f->r.subject_kind != NET_FW_SUBJECT_ANY ? name_hash(f->r.subject) : 0;
        if (f->r.expires_ms != 0 && f->r.expires_ms < next_end)
            next_end = f->r.expires_ms;
        if (f->r.direction == NET_FW_OUT || f->r.direction == NET_FW_BOTH) {
            out_n++;
            out_blocks += f->r.action == NET_FW_BLOCK;
            if (f->r.subject_kind != NET_FW_SUBJECT_ANY) {
                /* Insertion sort by (kind, hash, index): n <= 256, at a
                 * change of the rules; i grows, so equal keys stay in
                 * rule order. */
                struct fw_subject e = { .hash = f->subject_hash, .kind = f->r.subject_kind,
                                        .rule = (uint16_t)i };
                size_t at = subject_n++;
                while (at > 0 && (fw.out_subject[at - 1].kind > e.kind ||
                                  (fw.out_subject[at - 1].kind == e.kind &&
                                   fw.out_subject[at - 1].hash > e.hash))) {
                    fw.out_subject[at] = fw.out_subject[at - 1];
                    at--;
                }
                fw.out_subject[at] = e;
            } else if (f->r.action == NET_FW_BLOCK && f->r.protocol == NET_FW_PROTO_ANY &&
                       f->r.prefix > 0) {
                struct fw_blocked b = { .peer = f->r.peer, .prefix = f->r.prefix,
                                        .rule = (uint16_t)i };
                size_t at = peer_n++;
                while (at > 0 && (fw.out_peer[at - 1].prefix > b.prefix ||
                                  (fw.out_peer[at - 1].prefix == b.prefix &&
                                   fw.out_peer[at - 1].peer > b.peer))) {
                    fw.out_peer[at] = fw.out_peer[at - 1];
                    at--;
                }
                fw.out_peer[at] = b;
            } else if (f->r.action == NET_FW_BLOCK) {
                fw.out_any[any_out_n++] = (uint16_t)i;
            }
        }
        if (f->r.direction == NET_FW_OUT)
            continue;
        for (int which = 0; which < 2; which++) {
            uint8_t protocol = which == 0 ? NET_FW_PROTO_TCP : NET_FW_PROTO_UDP;
            if (f->r.protocol != NET_FW_PROTO_ANY && f->r.protocol != protocol)
                continue;
            struct fw_span s = {
                .first = f->r.protocol == NET_FW_PROTO_ANY ? 1 : f->r.port_first,
                .last = f->r.protocol == NET_FW_PROTO_ANY ? 65535 : f->r.port_last,
                .rule = (uint16_t)i,
            };
            /* Insertion sort: n <= 256, at a change of the rules. */
            size_t at = in_n[which]++;
            struct fw_span *spans = fw.in_index[which];
            while (at > 0 && span_order(&spans[at - 1], &s) > 0) {
                spans[at] = spans[at - 1];
                at--;
            }
            spans[at] = s;
        }
        if (f->r.protocol == NET_FW_PROTO_ANY) {
            fw.in_any[any_n++] = (uint16_t)i;
            if (f->r.action == NET_FW_BLOCK && f->r.prefix > 0) {
                struct fw_blocked b = { .peer = f->r.peer, .prefix = f->r.prefix,
                                        .rule = (uint16_t)i };
                size_t at = blocked_n++;
                while (at > 0 && (fw.blocked[at - 1].prefix > b.prefix ||
                                  (fw.blocked[at - 1].prefix == b.prefix &&
                                   fw.blocked[at - 1].peer > b.peer))) {
                    fw.blocked[at] = fw.blocked[at - 1];
                    at--;
                }
                fw.blocked[at] = b;
            }
        }
    }
    for (int which = 0; which < 2; which++) {
        uint16_t max = 0;
        for (size_t i = 0; i < in_n[which]; i++) {
            struct fw_span *s = &fw.in_index[which][i];
            if (s->last > max)
                max = s->last;
            s->max_last = max;
        }
        fw.in_count[which] = in_n[which];
    }
    fw.in_any_count = any_n;
    /* The distinct prefix lengths of the blocked networks, longest first. */
    fw.blocked_prefix_count = 0;
    for (size_t i = blocked_n; i-- > 0;)
        if (fw.blocked_prefix_count == 0 ||
            fw.blocked_prefixes[fw.blocked_prefix_count - 1] != fw.blocked[i].prefix)
            fw.blocked_prefixes[fw.blocked_prefix_count++] = fw.blocked[i].prefix;
    fw.out_peer_count = peer_n;
    fw.out_peer_prefixes.count = 0;
    for (size_t i = peer_n; i-- > 0;)
        if (fw.out_peer_prefixes.count == 0 ||
            fw.out_peer_prefixes.len[fw.out_peer_prefixes.count - 1] != fw.out_peer[i].prefix)
            fw.out_peer_prefixes.len[fw.out_peer_prefixes.count++] = fw.out_peer[i].prefix;
    fw.out_any_count = any_out_n;
    fw.out_subject_count = subject_n;
    fw.next_end = next_end;
    __atomic_store_n(&firewall_blocked_count, (uint32_t)blocked_n, __ATOMIC_RELEASE);
    __atomic_store_n(&out_count, (uint32_t)out_n, __ATOMIC_RELEASE);
    __atomic_store_n(&out_block_count, (uint32_t)out_blocks, __ATOMIC_RELEASE);
    __atomic_store_n(&firewall_out_active, (out_n > 0 ? FIREWALL_OUT_RULES : 0u) |
                                           (fw.strict ? FIREWALL_OUT_STRICT : 0u),
                     __ATOMIC_RELEASE);
}

/* ------------------------------------------------------- audit and log -- */

/* Who is asking, for the log and the audit records. */
struct who {
    uint32_t uid;
    int64_t pid;
    char name[32];
    char text[64];                      /* "uid 0 (pid 12, firewall)"        */
};

static void who_is_calling(struct who *w)
{
    struct cred me = cred_current();
    struct process *p = process_current();
    w->uid = me.uid;
    w->pid = p != NULL ? process_pid(p) : 0;
    strlcpy(w->name, p != NULL ? p->name : "kernel", sizeof w->name);
    if (p != NULL)
        ksnprintf(w->text, sizeof w->text, "uid %u (pid %ld, %s)", me.uid, (long)w->pid,
                  w->name);
    else
        strlcpy(w->text, "the kernel", sizeof w->text);
}

static void audit_change(const struct who *w, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
static void audit_change(const struct who *w, const char *format, ...)
{
    char detail[96];
    va_list args;
    va_start(args, format);
    kvsnprintf(detail, sizeof detail, format, args);
    va_end(args);
    security_event(SECURITY_EVENT_FIREWALL, w->uid, w->pid, w->name, "%s", detail);
}

/* A refusal (an app's connection, a change by someone not root): audited
 * at most FIREWALL_AUDIT_BURST per FIREWALL_AUDIT_MS; the rest counted and
 * said in the next one. */
static void audit_refusal(const struct who *w, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
static void audit_refusal(const struct who *w, const char *format, ...)
{
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    if (now - fw.refusal_window >= FIREWALL_AUDIT_MS || fw.refusal_window == 0) {
        fw.refusal_window = now | 1;
        fw.refusals_in_window = 0;
    }
    bool say = fw.refusals_in_window < FIREWALL_AUDIT_BURST;
    uint64_t unsaid = 0;
    if (say) {
        fw.refusals_in_window++;
        unsaid = fw.refusals_unsaid;
        fw.refusals_unsaid = 0;
    } else {
        fw.refusals_unsaid++;
    }
    spin_unlock_irqrestore(&fw_lock, flags);
    if (!say)
        return;
    char detail[96];
    va_list args;
    va_start(args, format);
    kvsnprintf(detail, sizeof detail, format, args);
    va_end(args);
    if (unsaid > 0)                             /* first: the detail may be cut */
        security_event(SECURITY_EVENT_FIREWALL_REFUSED, w->uid, w->pid, w->name,
                       "[+%lu not recorded] %s", (unsigned long)unsaid, detail);
    else
        security_event(SECURITY_EVENT_FIREWALL_REFUSED, w->uid, w->pid, w->name, "%s", detail);
}

static const char *profile_name(uint32_t profile)
{
    return profile == NET_FW_PROFILE_HOME ? "Home" : "Public";
}

/* ---------------------------------------------------------- the checks -- */

bool firewall_allows_in(uint32_t adapter, uint8_t protocol, uint32_t source, uint16_t port,
                        const char *app)
{
    bool timer = false;
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    if (fw.count == 0) {                        /* no rules: as the switch says */
        bool open = !fw.enabled;
        spin_unlock_irqrestore(&fw_lock, flags);
        return open;
    }
    uint64_t now = clock_if_timed_locked();
    int allow;
    int block = decide_in_locked(protocol, source, port, app, profile_locked(adapter), now,
                                 &allow);
    bool allowed;
    if (block >= 0) {
        timer = hit_packet_locked(block, &now);
        fw.rules[block].last_peer = source;
        fw.blocked_in++;
        allowed = false;
    } else if (!fw.enabled) {
        allowed = true;
    } else {
        allowed = allow >= 0;
        if (allowed) {
            timer = hit_packet_locked(allow, &now);
            fw.allowed++;
        }
    }
    uint64_t due = fw.usage_due;
    spin_unlock_irqrestore(&fw_lock, flags);
    if (timer)
        netdev_stack_timer(to_uptime(due));
    return allowed;
}

bool firewall_allows(uint32_t adapter, uint8_t protocol, uint32_t source, uint16_t port)
{
    return firewall_allows_in(adapter, protocol, source, port, NULL);
}

bool firewall_peer_blocked_check(uint32_t adapter, uint32_t peer)
{
    bool timer = false;
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    uint64_t now = clock_if_timed_locked();
    int rule = blocked_locked(peer, profile_locked(adapter), now);
    if (rule >= 0) {
        timer = hit_packet_locked(rule, &now);
        fw.rules[rule].last_peer = peer;
        fw.blocked_in++;
    }
    uint64_t due = fw.usage_due;
    spin_unlock_irqrestore(&fw_lock, flags);
    if (timer)
        netdev_stack_timer(to_uptime(due));
    return rule >= 0;
}

bool firewall_allows_ping(uint32_t adapter, uint32_t source)
{
    if (firewall_peer_blocked(adapter, source))
        return false;
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    uint64_t now = clock_if_timed_locked();
    uint32_t profile = profile_locked(adapter);
    int allow;
    int block = decide_in_locked(NET_FW_PROTO_ICMP, source, 0, NULL, profile, now, &allow);
    /* Off: answered. Home: as root said. Public: never - unless a rule
     * for any protocol from that peer allows it. */
    bool allowed = block < 0 && (!fw.enabled || allow >= 0 ||
                                 (profile == NET_FW_PROFILE_HOME && fw.ping));
    bool timer = false;
    if (block >= 0)
        timer = hit_packet_locked(block, &now);
    else if (allowed && fw.enabled && allow >= 0)
        timer = hit_packet_locked(allow, &now);
    uint64_t due = fw.usage_due;
    spin_unlock_irqrestore(&fw_lock, flags);
    if (timer)
        netdev_stack_timer(to_uptime(due));
    return allowed;
}

bool firewall_outgoing_allowed(uint32_t adapter, uint8_t protocol, uint32_t destination,
                               uint16_t port, const char *app)
{
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    int rule;
    enum out_reason why = decide_out_locked(protocol, destination, port, app, NULL, true,
                                            profile_locked(adapter), now, &rule);
    spin_unlock_irqrestore(&fw_lock, flags);
    return why == OUT_ALLOWED || why == OUT_SYSTEM || why == OUT_NO_RULES;
}

uint64_t firewall_generation(void)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    uint64_t generation = fw.generation;
    spin_unlock_irqrestore(&fw_lock, flags);
    return generation;
}

bool firewall_outgoing_still_allowed(uint32_t adapter, uint8_t protocol, uint32_t destination,
                                     uint16_t port)
{
    return firewall_outgoing_allowed(adapter, protocol, destination, port, calling_app());
}

bool firewall_agent_allowed(uint32_t adapter, const char *agent, uint8_t protocol,
                            uint32_t destination, uint16_t port)
{
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    int rule;
    enum out_reason why = decide_out_locked(protocol, destination, port, NULL, agent, true,
                                            profile_locked(adapter), now, &rule);
    spin_unlock_irqrestore(&fw_lock, flags);
    return why == OUT_ALLOWED;
}

bool firewall_agent_blocked(uint32_t adapter, const char *agent, uint8_t protocol,
                            uint32_t destination, uint16_t port)
{
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    int rule;
    /* (The caller's app too: a block rule about its app holds as well.) */
    enum out_reason why = decide_out_locked(protocol, destination, port, calling_app(), agent,
                                            true, profile_locked(adapter), now, &rule);
    spin_unlock_irqrestore(&fw_lock, flags);
    return why == OUT_BLOCKED;
}

bool firewall_agent_has_rules(const char *agent)
{
    uint64_t now = firewall_now();
    bool found = false;
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    for (size_t i = 0; i < fw.count && !found; i++) {
        const struct fw_rule *f = &fw.rules[i];
        found = f->r.action == NET_FW_ALLOW && f->r.subject_kind == NET_FW_SUBJECT_AGENT &&
                !ended(f, now) && strcmp(f->r.subject, agent) == 0;
    }
    spin_unlock_irqrestore(&fw_lock, flags);
    return found;
}

int firewall_outgoing_check(uint8_t protocol, uint32_t destination, uint16_t port, bool first)
{
    /* (firewall.h's inline part saw something to decide.) A datagram on a
     * connected socket: only a block rule can stop it - none, no lock. */
    uint32_t active = __atomic_load_n(&firewall_out_active, __ATOMIC_ACQUIRE);
    bool rules = (active & FIREWALL_OUT_RULES) != 0;
    if (!first && __atomic_load_n(&out_block_count, __ATOMIC_ACQUIRE) == 0)
        return 0;
    const char *app = calling_app();
    /* An agent's program (G8): its name from the kernel's registry. One
     * removed meanwhile has none, matches no rule and holds no grant. */
    uint32_t agent_id = agent_current();
    char agent_name[AGENT_NAME_MAX];
    const char *agent = NULL;
    if (agent_id != 0)
        agent = agent_name_of(agent_id, agent_name) ? agent_name : "";
    if (!rules && app == NULL && agent == NULL)
        return 0;
    /* K422: judged in the profile of the adapter the route goes out on
     * (looked up before fw_lock, which is a leaf: the route takes
     * net_lock). No route: the strictest - it can't be sent anyway. */
    uint32_t adapter = ip_route_adapter(destination);
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    uint32_t profile = profile_locked(adapter);
    int rule;
    enum out_reason why = decide_out_locked(protocol, destination, port, app, agent, first,
                                            profile, now, &rule);
    bool allowed = why == OUT_ALLOWED || why == OUT_SYSTEM || why == OUT_NO_RULES;
    hit_locked(rule, now);
    if (why == OUT_BLOCKED)
        fw.blocked_out++;
    uint32_t id = rule >= 0 ? fw.rules[rule].r.id : 0;
    spin_unlock_irqrestore(&fw_lock, flags);
    /* No rule of root's for the agent: its own network grants decide
     * (security/agents.c; outside fw_lock, which is a leaf). */
    if (why == OUT_AGENT)
        allowed = agent_net_granted(agent_id, protocol, destination, port);
    if (!allowed) {
        flags = spin_lock_irqsave(&fw_lock);
        if (why != OUT_BLOCKED)
            fw.app_refused++;
        spin_unlock_irqrestore(&fw_lock, flags);
    }
    if (allowed)
        return 0;
    /* The record says which rule, and whose: an agent or a person can
     * then explain it (`firewall explain`). */
    struct who w;
    who_is_calling(&w);
    const char *proto = protocol == NET_FW_PROTO_TCP ? "tcp" :
                        protocol == NET_FW_PROTO_UDP ? "udp" : "icmp";
    /* Short and in one shape (the detail holds 92 bytes): what, whose,
     * why, where. */
    if (agent != NULL) {
        /* The agent's own record says it too (its log, docs/AGENTS.md). */
        char why_text[64];
        if (why == OUT_BLOCKED)
            ksnprintf(why_text, sizeof why_text, "refused: block rule #%u", id);
        else
            ksnprintf(why_text, sizeof why_text, "refused: no grant or rule for it");
        agent_net_refused(agent_id, protocol, destination, port,
                          why == OUT_BLOCKED ? AGENT_RULE_NET_BLOCK_RULE
                                             : AGENT_RULE_NET_NOT_COVERED, why_text);
    }
    if (why == OUT_BLOCKED)
        audit_refusal(&w, "out %s %u.%u.%u.%u:%u%s%s: refused by rule #%u (%s)", proto,
                      IPV4_ARGS(destination), port,
                      agent ? " agent " : app ? " app " : "", agent ? agent : app ? app : "",
                      id, profile_name(profile));
    else if (why == OUT_AGENT)
        audit_refusal(&w, "out %s %u.%u.%u.%u:%u agent %s: refused, no grant or rule", proto,
                      IPV4_ARGS(destination), port, agent);
    else if (why == OUT_STRICT)
        audit_refusal(&w, "out %s %u.%u.%u.%u:%u app %s: refused, strict and no rule", proto,
                      IPV4_ARGS(destination), port, app);
    else
        audit_refusal(&w, "out %s %u.%u.%u.%u:%u app %s: refused, not in its rules (%s)",
                      proto, IPV4_ARGS(destination), port, app, profile_name(profile));
    return -EACCES;
}

int firewall_check_caller(uint8_t protocol, uint16_t port)
{
    return firewall_check(protocol, port, calling_app());
}

/* K423: judged for one app's socket - the rules decide_in_locked would
 * look at for a packet to it. A rule about ANOTHER app never lets anyone
 * in to this socket (or blocks anyone), so it doesn't count; one about
 * this app counts as a rule for everyone does. Rules about an agent are
 * never inbound rules (they are about what agents send). */
static int check_in_profile_locked(uint8_t protocol, uint16_t port, const char *app,
                                   uint32_t profile, uint64_t now)
{
    int answer = NET_FW_CHECK_BLOCKED;
    bool everyone = !fw.enabled, some = false, any_block = false, blocked_all = false;
    for (size_t i = 0; i < fw.count; i++) {
        const struct fw_rule *f = &fw.rules[i];
        if (f->r.direction == NET_FW_OUT || !(f->r.profiles & profile) || ended(f, now) ||
            (f->r.protocol != NET_FW_PROTO_ANY &&
             (f->r.protocol != protocol || port < f->r.port_first || port > f->r.port_last)) ||
            !subject_fits(f, app))
            continue;
        if (f->r.action == NET_FW_BLOCK) {
            /* A block for every peer on this port wins; one that narrows
             * it to some peers leaves "some" at best. */
            any_block = true;
            blocked_all |= f->r.prefix == 0;
            continue;
        }
        if (f->r.prefix == 0)
            everyone = true;
        else
            some = true;
    }
    if (blocked_all)
        answer = NET_FW_CHECK_BLOCKED;
    else if (everyone && !any_block)
        answer = NET_FW_CHECK_ALLOWED;
    else if (everyone || some)
        answer = NET_FW_CHECK_SOME;
    return answer;
}

/* The profiles what comes in may be judged in now (lock held; K422): a
 * bit for each among the adapters with a network, and the strictest's
 * (no network at all: Public). */
static uint32_t profiles_now_locked(void)
{
    uint32_t mask = profile_locked(FIREWALL_ADAPTER_UNKNOWN);
    for (size_t i = 0; i < fw.up_count; i++)
        mask |= profile_locked(fw.up_adapter[i]);
    return mask;
}

int firewall_check(uint8_t protocol, uint16_t port, const char *app)
{
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    /* K422: each adapter judges by its own profile, so a port open on a
     * Home adapter only is open to "some" of the network. */
    uint32_t mask = profiles_now_locked();
    int answer = -1;
    for (uint32_t profile = NET_FW_PROFILE_HOME; profile <= NET_FW_PROFILE_PUBLIC; profile <<= 1) {
        if (!(mask & profile))
            continue;
        int here = check_in_profile_locked(protocol, port, app, profile, now);
        answer = answer < 0 || answer == here ? here : NET_FW_CHECK_SOME;
    }
    spin_unlock_irqrestore(&fw_lock, flags);
    return answer < 0 ? NET_FW_CHECK_BLOCKED : answer;
}

void firewall_dropped(uint8_t protocol, uint32_t source, uint16_t source_port,
                      uint32_t destination, uint16_t destination_port)
{
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    if (protocol == FIREWALL_TCP)
        fw.dropped_tcp++;
    else if (protocol == FIREWALL_UDP)
        fw.dropped_udp++;
    else
        fw.dropped_icmp++;
    /* The same knock again (a retransmitted SYN, a scan's next probe of
     * the same port) adds to the newest entry instead of pushing older
     * ones out. The source port is not compared: it changes with every
     * new attempt. */
    struct net_fw_drop *d = &fw.drops[fw.drop_newest];
    if (fw.drop_count > 0 && d->protocol == protocol && d->source == source &&
        d->destination == destination && d->destination_port == destination_port &&
        d->count < UINT32_MAX) {
        d->count++;
        d->uptime_ms = now;
        d->source_port = source_port;
    } else {
        if (fw.drop_count > 0)
            fw.drop_newest = (fw.drop_newest + 1) % NET_FW_DROPS_MAX;
        if (fw.drop_count < NET_FW_DROPS_MAX)
            fw.drop_count++;
        fw.drops[fw.drop_newest] = (struct net_fw_drop){
            .uptime_ms = now, .source = source, .destination = destination,
            .source_port = source_port, .destination_port = destination_port,
            .protocol = protocol, .count = 1,
        };
    }
    spin_unlock_irqrestore(&fw_lock, flags);
}

/* ------------------------------------------------------------ explain -- */

static void explain_rule_text(const struct fw_rule *f, char *out, size_t size)
{
    char text[NET_FW_RULE2_TEXT_MAX];
    net_fw_rule2_format(&f->r, text, sizeof text);
    ksnprintf(out, size, "rule #%u \"%s\"", f->r.id, text);
}

int firewall_explain(struct net_fw_explain *io)
{
    if ((io->direction != NET_FW_IN && io->direction != NET_FW_OUT) || io->reserved != 0 ||
        (io->flags & ~NET_FW_EXPLAIN_REPLY) ||
        (io->direction == NET_FW_OUT && (io->flags & NET_FW_EXPLAIN_REPLY)))
        return -EINVAL;
    if (io->protocol == NET_FW_PROTO_ICMP) {
        if (io->port != 0)
            return -EINVAL;
    } else if ((io->protocol != NET_FW_PROTO_TCP && io->protocol != NET_FW_PROTO_UDP) ||
               io->port == 0) {
        return -EINVAL;
    }
    size_t len = strnlen(io->app, sizeof io->app);
    if (len == sizeof io->app || (len > 0 && !net_fw_app_name_ok(io->app)))
        return -EINVAL;
    const char *app = len > 0 ? io->app : NULL;
    const char *proto = io->protocol == NET_FW_PROTO_TCP ? "tcp" :
                        io->protocol == NET_FW_PROTO_UDP ? "udp" : "ping";
    char what[64];
    if (io->protocol == NET_FW_PROTO_ICMP)
        ksnprintf(what, sizeof what, "a ping %s %u.%u.%u.%u",
                  io->direction == NET_FW_IN ? "from" : "to", IPV4_ARGS(io->peer));
    else
        ksnprintf(what, sizeof what, "%s %s %u.%u.%u.%u:%u", proto,
                  io->direction == NET_FW_IN ? "from" : "to", IPV4_ARGS(io->peer), io->port);
    char rule_text[160] = "";
    uint64_t now = firewall_now();
    /* The scan and flood guard decides before the rules, for what is new
     * (fwguard.h). Asked without fw_lock: it has its own. */
    uint64_t guard_until = 0;
    uint32_t guard_why = 0;
    bool guarded = io->direction == NET_FW_IN && !(io->flags & NET_FW_EXPLAIN_REPLY) &&
                   fwguard_blocked(io->peer, &guard_until, &guard_why);
    /* K422: in the profile of the adapter the peer is reached on - what
     * goes out leaves there, and what it sends comes in there (no route:
     * the strictest). Before fw_lock: the route takes net_lock. */
    uint32_t adapter = ip_route_adapter(io->peer);
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    uint32_t profile = profile_locked(adapter);
    char via[8] = "";                           /* the adapter's name, if known */
    if (adapter < NET_ADAPTERS_MAX)
        strlcpy(via, fw.adapter_name[adapter], sizeof via);
    int rule = -1;
    uint32_t verdict, reason;
    if (guarded) {
        verdict = NET_FW_VERDICT_BLOCK;
        reason = NET_FW_REASON_GUARD;
    } else if (io->direction == NET_FW_IN) {
        int allow;
        int blocked = blocked_locked(io->peer, profile, now);
        int block = blocked;
        if (block < 0 && !(io->flags & NET_FW_EXPLAIN_REPLY))
            block = decide_in_locked(io->protocol, io->peer, io->port, app, profile, now,
                                     &allow);
        else
            allow = -1;
        if (block >= 0) {
            rule = block;
            verdict = NET_FW_VERDICT_BLOCK;
            reason = NET_FW_REASON_BLOCK_RULE;
        } else if (io->flags & NET_FW_EXPLAIN_REPLY) {
            verdict = NET_FW_VERDICT_ALLOW;
            reason = NET_FW_REASON_REPLY;
        } else if (!fw.enabled) {
            verdict = NET_FW_VERDICT_ALLOW;
            reason = NET_FW_REASON_OFF;
        } else if (allow >= 0) {
            rule = allow;
            verdict = NET_FW_VERDICT_ALLOW;
            reason = NET_FW_REASON_ALLOW_RULE;
        } else if (io->protocol == NET_FW_PROTO_ICMP) {
            bool on = profile == NET_FW_PROFILE_HOME && fw.ping;
            verdict = on ? NET_FW_VERDICT_ALLOW : NET_FW_VERDICT_BLOCK;
            reason = on ? NET_FW_REASON_PING_ON : profile == NET_FW_PROFILE_PUBLIC
                        ? NET_FW_REASON_PING_PUBLIC : NET_FW_REASON_PING_OFF;
        } else {
            verdict = NET_FW_VERDICT_BLOCK;
            reason = NET_FW_REASON_DEFAULT_IN;
        }
    } else {
        reason = decide_out_locked(io->protocol, io->peer, io->port, app, NULL, true, profile, now,
                                   &rule);
        verdict = reason == OUT_ALLOWED || reason == OUT_SYSTEM || reason == OUT_NO_RULES
                ? NET_FW_VERDICT_ALLOW : NET_FW_VERDICT_BLOCK;
    }
    memset(&io->rule, 0, sizeof io->rule);
    io->rule_id = 0;
    if (rule >= 0) {
        io->rule = fw.rules[rule].r;
        io->rule_id = fw.rules[rule].r.id;
        explain_rule_text(&fw.rules[rule], rule_text, sizeof rule_text);
    }
    bool ping = fw.ping;
    spin_unlock_irqrestore(&fw_lock, flags);
    if (via[0] != '\0') {                       /* K422: whose profile it was */
        size_t used = strlen(what);
        ksnprintf(what + used, sizeof what - used, " %s %s",
                  io->direction == NET_FW_IN ? "on" : "via", via);
    }
    io->verdict = verdict;
    io->reason = reason;
    io->profile = profile;
    const char *v = verdict == NET_FW_VERDICT_ALLOW ? "allowed" : "blocked";
    const char *where = profile_name(profile);
    switch (reason) {
    case NET_FW_REASON_BLOCK_RULE:
        ksnprintf(io->text, sizeof io->text, "%s: %s - %s (block rules win; profile %s)", v,
                  what, rule_text, where);
        break;
    case NET_FW_REASON_ALLOW_RULE:
        ksnprintf(io->text, sizeof io->text, "%s: %s - %s (profile %s)", v, what, rule_text,
                  where);
        break;
    case NET_FW_REASON_GUARD: {
        uint64_t t = timer_uptime_ms();
        uint64_t left = guard_until > t ? (guard_until - t + 999) / 1000 : 0;
        ksnprintf(io->text, sizeof io->text, "%s: %s - the guard blocked this address (%s) "
                  "for %lu s more, before any rule; root: net unblock %u.%u.%u.%u", v, what,
                  guard_why == NET_GUARD_FLOOD ? "a flood" : "a port scan",
                  (unsigned long)left, IPV4_ARGS(io->peer));
        break;
    }
    case NET_FW_REASON_DEFAULT_IN:
        ksnprintf(io->text, sizeof io->text, "%s: %s - no rule lets it in on a %s network "
                  "(default deny); to allow: firewall allow in %s %u profile %s", v, what,
                  where, proto, io->port, where[0] == 'H' ? "home" : "public");
        break;
    case NET_FW_REASON_OFF:
        ksnprintf(io->text, sizeof io->text, "%s: %s - the firewall is off (no block rule "
                  "names it)", v, what);
        break;
    case NET_FW_REASON_REPLY:
        ksnprintf(io->text, sizeof io->text, "%s: %s - a reply to this machine's own "
                  "traffic, and its address is not blocked", v, what);
        break;
    case NET_FW_REASON_PING_PUBLIC:
        ksnprintf(io->text, sizeof io->text, "%s: %s - a Public network: pings are never "
                  "answered (mark it Home: firewall network home)", v, what);
        break;
    case NET_FW_REASON_PING_OFF:
    case NET_FW_REASON_PING_ON:
        ksnprintf(io->text, sizeof io->text, "%s: %s - pings are switched %s (Home; "
                  "firewall ping on|off)", v, what, ping ? "on" : "off");
        break;
    case NET_FW_REASON_SYSTEM:
        ksnprintf(io->text, sizeof io->text, "%s: %s - a system program; no block rule "
                  "names it (profile %s)", v, what, where);
        break;
    case NET_FW_REASON_APP_NO_RULES:
        ksnprintf(io->text, sizeof io->text, "%s: %s - app %s has no outgoing rules: its "
                  "app.conf `network` line decides (profile %s)", v, what, app, where);
        break;
    case NET_FW_REASON_APP_NOT_LISTED:
        ksnprintf(io->text, sizeof io->text, "%s: %s - app %s has outgoing rules and none "
                  "allows this on a %s network", v, what, app, where);
        break;
    default:
        ksnprintf(io->text, sizeof io->text, "%s: %s - strict is on and app %s has no "
                  "outgoing rule (firewall strict off, or allow it)", v, what, app);
        break;
    }
    return 0;
}

/* ------------------------------------------------------------ changes -- */

/* fw_lock held: something changed that should be in the file. */
static void changed_locked(bool persist)
{
    fw.generation++;
    if (!persist)
        return;
    fw.unsaved = true;
    fw.forced = false;                  /* root looked: what is saved is root's */
    fw.restored = false;
    if (!fw.loaded)
        fw.changed_before_load = true;
    fw.kick = true;
}

/* Wakes with fw_lock held: waking needs interrupts off (sched/wait.h),
 * and the thread waits on fw_wake under this lock, so no kick is lost.
 * (A G7 bug: the wake once ran after the unlock, with interrupts on, and
 * the first saved rule a program added panicked the kernel.) */
static void wake_thread(void)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    if (fw.kick)
        wait_queue_wake_all(&fw_wake);
    spin_unlock_irqrestore(&fw_lock, flags);
}

int firewall_app_cap(const char *app, uint64_t bytes)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    int err = netlog_app_cap(app, bytes);
    if (err == 0)
        changed_locked(true);
    spin_unlock_irqrestore(&fw_lock, flags);
    wake_thread();
    return err;
}

static bool caller_is_root(void);
static int64_t refuse_change(const char *what);

int firewall_guard_set_allowed(void)
{
    /* An agent's program never, root or not (fwguard.h ROOT'S SETTINGS):
     * what watches the network for attacks is the person's to change. */
    if (agent_current() != 0) {
        struct who w;
        who_is_calling(&w);
        audit_refusal(&w, "guard-set refused: an agent may never change the guard");
        return -EPERM;
    }
    return caller_is_root() ? 0 : (int)refuse_change("guard-set");
}

int firewall_guard_set(const struct net_guard_change *change)
{
    size_t lifted = 0;
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    int err = fwguard_change(change, &lifted);
    if (err == 0)
        changed_locked(true);
    spin_unlock_irqrestore(&fw_lock, flags);
    struct who w;
    who_is_calling(&w);
    const struct net_guard_allow *a = &change->allow;
    char what[48];
    if (change->op == NET_GUARD_SET_ON || change->op == NET_GUARD_SET_OFF)
        ksnprintf(what, sizeof what, "guard %s", change->op == NET_GUARD_SET_ON ? "on" : "off");
    else
        ksnprintf(what, sizeof what, "guard %s %u.%u.%u.%u/%u",
                  change->op == NET_GUARD_SET_ALLOW_ADD ? "allow" : "remove",
                  IPV4_ARGS(a->address), a->prefix);
    if (err < 0) {
        audit_change(&w, "%s failed (%s)", what, error_name(err));
        return err;
    }
    wake_thread();
    klog_info("Firewall: %s set %s%s", w.text, what,
              lifted > 0 ? " (lifted the guard's blocks in it)" : "");
    audit_change(&w, "%s ok, %lu block(s) lifted", what, (unsigned long)lifted);
    return 0;
}

/* A rule just added blocks something: end the TCP connections it would
 * have stopped (as the network-off switch does, netaccess.c), so that
 * "block" means now, not from the next connection. Only rules for any
 * protocol or TCP, in the profile now of the connection's adapter
 * (K422, sock.fw_adapter); loopback is left alone (the
 * firewall has nothing to say there). A rule about an agent ends the
 * connections that agent's programs started (K430: sock.out_agent, the
 * name its connect's check saw); a rule about an app, that app's. Takes
 * inet_lock; fw_lock not held. */
static size_t end_blocked_connections(const struct net_fw_rule2 *r)
{
    if (r->action != NET_FW_BLOCK ||
        (r->protocol != NET_FW_PROTO_ANY && r->protocol != NET_FW_PROTO_TCP))
        return 0;
    uint32_t mask = prefix_mask(r->prefix);
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    list_for_each_safe(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        if (s->type != SOCKET_STREAM || s->tcp.state == SOCKET_STATE_CLOSED ||
            s->tcp.state == SOCKET_STATE_LISTEN || s->remote_address == 0 ||
            ip_is_local(s->remote_address) || (s->remote_address & mask) != r->peer)
            continue;
        if (r->protocol == NET_FW_PROTO_TCP &&
            !(s->remote_port >= r->port_first && s->remote_port <= r->port_last) &&
            !(s->local_port >= r->port_first && s->local_port <= r->port_last))
            continue;
        if (r->subject_kind == NET_FW_SUBJECT_APP && strcmp(s->log.app, r->subject) != 0)
            continue;
        if (r->subject_kind == NET_FW_SUBJECT_AGENT &&
            (s->out_by != SOCK_OUT_AGENT || s->out_agent[0] == '\0' ||
             strcmp(s->out_agent, r->subject) != 0))
            continue;
        /* K422: in the profile of the adapter it runs on (fw_lock, a
         * leaf under inet_lock). */
        if (!(r->profiles & firewall_profile_on(s->fw_adapter)))
            continue;
        kobject_get(&s->object);
        tcp_abort(s, -EACCES);
        kobject_put(&s->object);
        n++;
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    return n;
}

/* Is `r` part of an app's outgoing list (an allow rule out/both about
 * an app)? Adding, removing or ending one changes the list (K420). */
static bool in_app_list(const struct net_fw_rule2 *r)
{
    return r->action == NET_FW_ALLOW && r->subject_kind == NET_FW_SUBJECT_APP &&
           (r->direction == NET_FW_OUT || r->direction == NET_FW_BOTH);
}

/* K420: app `app`'s outgoing list just changed - an allow rule about it
 * added (its first makes a list where everything was allowed), removed
 * or ended. End its TCP connections started here that the list as it is
 * now refuses, as a new block rule ends what it blocks
 * (end_blocked_connections): a list means now, not from the next
 * connect. Judged as at connect (decide_out_locked, the profile now of
 * its adapter, K422);
 * loopback is left alone, and so are an agent's connections (an app's
 * list is not about agents: root's block rules about the agent end
 * them, end_blocked_connections) and UDP (a connected UDP socket's datagrams are
 * checked against block rules only: PLAN.md K420). Takes inet_lock, and
 * fw_lock (a leaf) for each decision; fw_lock not held. */
static size_t end_unlisted_connections(const char *app)
{
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&inet_lock);
    list_for_each_safe(node, &sock_table) {
        struct sock *s = list_entry(node, struct sock, node);
        if (s->type != SOCKET_STREAM || s->out_by != SOCK_OUT_PROGRAM ||
            s->tcp.state == SOCKET_STATE_CLOSED || s->tcp.state == SOCKET_STATE_LISTEN ||
            s->tcp.state == SOCKET_STATE_TIME_WAIT || s->remote_address == 0 ||
            ip_is_local(s->remote_address) || strcmp(s->log.app, app) != 0)
            continue;
        uint64_t now = firewall_now();
        uint64_t fw_flags = spin_lock_irqsave(&fw_lock);
        int rule;
        enum out_reason why = decide_out_locked(NET_FW_PROTO_TCP, s->remote_address,
                                                s->remote_port, app, NULL, true,
                                                profile_locked(s->fw_adapter), now, &rule);
        spin_unlock_irqrestore(&fw_lock, fw_flags);
        if (why == OUT_ALLOWED || why == OUT_NO_RULES || why == OUT_SYSTEM)
            continue;
        kobject_get(&s->object);
        tcp_abort(s, -EACCES);
        kobject_put(&s->object);
        n++;
    }
    spin_unlock_irqrestore(&inet_lock, flags);
    return n;
}

int64_t firewall_rule_add(const struct net_fw_rule2 *in, bool persist)
{
    struct net_fw_rule2 r = *in;
    r.id = 0;
    r.flags = persist ? 0 : NET_FW_RULE_TEMPORARY;
    r.expires_ms = r.created_ms = r.hits = r.last_used_ms = 0;
    if (!net_fw_rule2_valid(&r, true))
        return -EINVAL;
    uint64_t now = firewall_now();
    r.created_ms = now;
    if (r.duration_s != 0) {
        r.flags |= NET_FW_RULE_TIMED;
        r.expires_ms = now + (uint64_t)r.duration_s * 1000;
    }
    bool saved = persist && r.duration_s == 0;
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    int64_t result = 0;
    for (size_t i = 0; i < fw.count && result == 0; i++)
        if (net_fw_rule2_same(&fw.rules[i].r, &r) && !ended(&fw.rules[i], now))
            result = -EEXIST;
    if (result == 0 && fw.count >= NET_FW_RULES2_MAX)
        result = -ENOSPC;
    if (result == 0) {
        r.id = fw.next_id++;
        if (fw.next_id == 0)
            fw.next_id = 1;                     /* (after 4 billion adds) */
        fw.rules[fw.count] = (struct fw_rule){ .r = r };
        fw.count++;
        rebuild_locked();
        changed_locked(saved);
        result = r.id;
        /* A timed rule: its end is the net thread's deadline - or, with
         * no adapter, the firewall thread's, which may be asleep with no
         * deadline at all (K425): it looks again now. */
        if (r.expires_ms != 0 && netdev_count() == 0) {
            fw.kick = true;
            wait_queue_wake_all(&fw_wake);
        }
    }
    spin_unlock_irqrestore(&fw_lock, flags);
    if (result > 0 && r.expires_ms != 0)
        netdev_stack_timer(to_uptime(r.expires_ms));
    size_t ended_now = result > 0 ? end_blocked_connections(&r) : 0;
    if (result > 0 && in_app_list(&r))
        ended_now += end_unlisted_connections(r.subject);
    /* Temporary rules are the kernel tests' own: not worth the log. */
    if (persist) {
        struct who w;
        who_is_calling(&w);
        char text[NET_FW_RULE2_TEXT_MAX];
        net_fw_rule2_format(&r, text, sizeof text);
        if (result > 0) {
            klog_info("Firewall: %s added rule #%u: %s%s", w.text, r.id, text,
                      ended_now > 0 ? (in_app_list(&r)
                                       ? " (the app's connections its list now refuses were "
                                         "ended)"
                                       : " (connections it blocks were ended)") : "");
            audit_change(&w, "rule-add #%u ok: %s", r.id, text);
            if (saved)
                wake_thread();
        } else {
            audit_change(&w, "rule-add failed (%s): %s", error_name((int)result), text);
        }
    }
    return result;
}

/* Take the rule at `index` out (lock held). */
static void remove_at_locked(size_t index)
{
    for (size_t j = index + 1; j < fw.count; j++)
        fw.rules[j - 1] = fw.rules[j];
    fw.count--;
    rebuild_locked();
}

int firewall_rule_remove(uint32_t id)
{
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    int err = -ENOENT;
    struct net_fw_rule2 gone;
    for (size_t i = 0; i < fw.count; i++) {
        if (fw.rules[i].r.id == id && !ended(&fw.rules[i], now)) {
            gone = fw.rules[i].r;
            remove_at_locked(i);
            changed_locked(!(gone.flags & (NET_FW_RULE_TEMPORARY | NET_FW_RULE_TIMED)));
            err = 0;
            break;
        }
    }
    spin_unlock_irqrestore(&fw_lock, flags);
    size_t ended_now = err == 0 && in_app_list(&gone) ? end_unlisted_connections(gone.subject)
                                                      : 0;
    if (err == 0 && !(gone.flags & NET_FW_RULE_TEMPORARY)) {
        struct who w;
        who_is_calling(&w);
        char text[NET_FW_RULE2_TEXT_MAX];
        net_fw_rule2_format(&gone, text, sizeof text);
        klog_info("Firewall: %s removed rule #%u: %s%s", w.text, id, text,
                  ended_now > 0 ? " (the app's connections its list now refuses were ended)"
                                : "");
        audit_change(&w, "rule-remove #%u ok: %s", id, text);
        wake_thread();
    }
    return err;
}

/* G7's view: allow in, any program, for good. */
static bool is_v1(const struct net_fw_rule2 *r)
{
    return r->action == NET_FW_ALLOW && r->direction == NET_FW_IN &&
           r->subject_kind == NET_FW_SUBJECT_ANY && r->duration_s == 0 &&
           r->protocol != NET_FW_PROTO_ANY;
}

static bool v1_valid(const struct net_fw_rule *r)
{
    return (r->protocol == FIREWALL_TCP || r->protocol == FIREWALL_UDP) && r->prefix <= 32 &&
           r->port_first != 0 && r->port_last >= r->port_first && r->reserved == 0 &&
           r->reserved2 == 0 && (r->source & ~prefix_mask(r->prefix)) == 0;
}

int firewall_add(const struct net_fw_rule *rule, bool persist)
{
    if (!v1_valid(rule))
        return -EINVAL;
    struct net_fw_rule2 r;
    net_fw_rule2_from_v1(rule, &r);
    if (!persist)
        r.profiles = NET_FW_PROFILE_ALL;        /* the tests': any network */
    int64_t result = firewall_rule_add(&r, persist);
    return result < 0 ? (int)result : 0;
}

int firewall_remove(const struct net_fw_rule *rule)
{
    struct net_fw_rule2 want;
    net_fw_rule2_from_v1(rule, &want);
    uint32_t id = 0;
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    for (size_t i = 0; i < fw.count && id == 0; i++) {
        const struct net_fw_rule2 *r = &fw.rules[i].r;
        if (is_v1(r) && r->protocol == want.protocol && r->prefix == want.prefix &&
            r->port_first == want.port_first && r->port_last == want.port_last &&
            r->peer == want.peer && !ended(&fw.rules[i], now))
            id = r->id;
    }
    spin_unlock_irqrestore(&fw_lock, flags);
    return id == 0 ? -ENOENT : firewall_rule_remove(id);
}

int firewall_allow_temporary(uint8_t protocol, uint16_t first, uint16_t last)
{
    struct net_fw_rule r = { .protocol = protocol, .port_first = first, .port_last = last };
    return firewall_add(&r, false);
}

int firewall_remove_temporary(uint8_t protocol, uint16_t first, uint16_t last)
{
    struct net_fw_rule r = { .protocol = protocol, .port_first = first, .port_last = last };
    return firewall_remove(&r);
}

int firewall_set(uint32_t option, bool on, bool persist)
{
    if (option != NET_FW_OPT_ENABLED && option != NET_FW_OPT_PING && option != NET_FW_OPT_STRICT)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    bool *field = option == NET_FW_OPT_ENABLED ? &fw.enabled
                : option == NET_FW_OPT_PING ? &fw.ping : &fw.strict;
    bool was = *field;
    *field = on;
    if (was != on) {
        rebuild_locked();                       /* firewall_out_active */
        changed_locked(persist);
    }
    spin_unlock_irqrestore(&fw_lock, flags);
    if (was != on && persist) {
        struct who w;
        who_is_calling(&w);
        const char *name = option == NET_FW_OPT_ENABLED ? "firewall"
                         : option == NET_FW_OPT_PING ? "ping" : "strict";
        if (option == NET_FW_OPT_ENABLED && !on)
            klog_warn("Firewall: %s switched the firewall OFF - every port is open "
                      "(block rules still hold)", w.text);
        else
            klog_info("Firewall: %s switched %s %s", w.text, name, on ? "on" : "off");
        audit_change(&w, "set %s %s ok", name, on ? "on" : "off");
        wake_thread();
    }
    return 0;
}

static uint32_t status_flags_locked(void)
{
    return (fw.enabled ? NET_FW_ENABLED : 0) | (fw.ping ? NET_FW_PING : 0) |
           (fw.loaded ? NET_FW_LOADED : 0) | (fw.unsaved ? NET_FW_UNSAVED : 0) |
           (fw.strict ? NET_FW_STRICT : 0) | (fw.forced ? NET_FW_FORCED : 0) |
           (fw.restored ? NET_FW_RESTORED : 0) |
           (fw.pending ? NET_FW_NETWORK_PENDING : 0);
}

void firewall_get_status(struct net_fw_status *out)
{
    memset(out, 0, sizeof *out);
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    /* (G7's structure: the flags it knows, and every rule counted - those
     * a timed rule's end already took away are not.) */
    out->flags = status_flags_locked();
    for (size_t i = 0; i < fw.count; i++)
        out->rules += !ended(&fw.rules[i], now);
    out->generation = fw.generation;
    out->dropped_tcp = fw.dropped_tcp;
    out->dropped_udp = fw.dropped_udp;
    out->dropped_icmp = fw.dropped_icmp;
    out->allowed = fw.allowed;
    strlcpy(out->store, fw.store, sizeof out->store);
    spin_unlock_irqrestore(&fw_lock, flags);
}

size_t firewall_get_rules(struct net_fw_rule *out, size_t max)
{
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    size_t n = 0;
    for (size_t i = 0; i < fw.count; i++) {
        const struct net_fw_rule2 *r = &fw.rules[i].r;
        if (!is_v1(r) || ended(&fw.rules[i], now))
            continue;
        if (n < max)
            out[n] = (struct net_fw_rule){ .protocol = r->protocol, .prefix = r->prefix,
                                           .port_first = r->port_first,
                                           .port_last = r->port_last, .source = r->peer };
        n++;
    }
    spin_unlock_irqrestore(&fw_lock, flags);
    return n;
}

size_t firewall_get_rules2(struct net_fw_rule2 *out, size_t max)
{
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    size_t n = 0;
    for (size_t i = 0; i < fw.count; i++) {
        if (ended(&fw.rules[i], now))
            continue;                           /* gone, as far as anyone can tell */
        if (n < max)
            out[n] = fw.rules[i].r;
        n++;
    }
    spin_unlock_irqrestore(&fw_lock, flags);
    return n;
}

size_t firewall_get_drops(struct net_fw_drop *out, size_t max)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    size_t count = fw.drop_count;
    for (size_t i = 0; i < count && i < max; i++)
        out[i] = fw.drops[(fw.drop_newest + NET_FW_DROPS_MAX - i) % NET_FW_DROPS_MAX];
    spin_unlock_irqrestore(&fw_lock, flags);
    return count;
}

void firewall_clear_counters(void)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    fw.dropped_tcp = fw.dropped_udp = fw.dropped_icmp = fw.allowed = 0;
    fw.blocked_in = fw.blocked_out = fw.app_refused = 0;
    fw.drop_count = 0;
    fw.drop_newest = 0;
    for (size_t i = 0; i < fw.count; i++) {
        fw.rules[i].r.hits = fw.rules[i].noted_hits = 0;
        fw.rules[i].r.last_used_ms = 0;
    }
    spin_unlock_irqrestore(&fw_lock, flags);
}

void firewall_get_report(struct net_fw_report *out)
{
    memset(out, 0, sizeof *out);
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    out->version = NET_FW_REPORT_VERSION;
    out->size = sizeof *out;
    out->flags = status_flags_locked();
    out->profile = profile_locked(FIREWALL_ADAPTER_UNKNOWN);   /* the strictest */
    size_t live = 0;
    for (size_t i = 0; i < fw.count; i++)
        live += !ended(&fw.rules[i], now);
    out->rule_count = (uint32_t)live;
    out->rule_size = sizeof(struct net_fw_rule2);
    out->rule_offset = sizeof *out;
    out->networks_known = (uint32_t)fw.home_count;
    out->networks_up = (uint32_t)fw.up_count;
    out->generation = fw.generation;
    out->profile_since_ms = fw.profile_since;
    out->profile_changes = fw.profile_changes;
    if (fw.up_count > 0)
        out->network = fw.up[0];
    /* Version 2 (K422): each adapter with a network, with its own
     * profile - as the packets on it are judged now. */
    out->adapter_count = (uint32_t)fw.up_count;
    for (size_t i = 0; i < fw.up_count; i++) {
        struct net_fw_adapter_profile *a = &out->adapters[i];
        uint32_t index = fw.up_adapter[i];
        strlcpy(a->ifname, fw.adapter_name[index], sizeof a->ifname);
        a->adapter = index;
        a->profile = profile_locked(index);
        a->profile_since_ms = fw.adapter_since[index];
        a->network = fw.up[i];
    }
    out->dropped_tcp = fw.dropped_tcp;
    out->dropped_udp = fw.dropped_udp;
    out->dropped_icmp = fw.dropped_icmp;
    out->allowed = fw.allowed;
    out->blocked_in = fw.blocked_in;
    out->blocked_out = fw.blocked_out;
    out->app_refused = fw.app_refused;
    out->rules_ended = fw.rules_ended;
    spin_unlock_irqrestore(&fw_lock, flags);
    out->uptime_ms = now;
}

/* ------------------------------------------------------------ networks -- */

/*
 * PER ADAPTER (K422). Each adapter is judged by the network on it: Home
 * only when that network is one root marked Home, Public otherwise - and
 * Public without a network (no link, no address) or while the network
 * changed and the net thread has not looked at it yet. What comes in is
 * judged in the profile of the adapter it came in on (ip.c hands the
 * transports the adapter); what goes out, in the profile of the adapter
 * its route leaves on (ip_route_on). Where the adapter can't be known -
 * loopback, a question about a peer with no route - the strictest of the
 * adapters' profiles holds (fw.profile: Home only when every adapter with
 * a network is Home), so nothing gets more than any adapter would give.
 *
 * "Another network" is per adapter too: the guard forgets the blocks of
 * the sources that came in on the adapter that moved, and no other
 * (fwguard_forget_adapter) - a laptop whose Wi-Fi moves to a café keeps
 * what its cable at home learned, and the other way round.
 */

static bool same_network(const struct net_fw_network *a, const struct net_fw_network *b)
{
    size_t len = a->ssid_len <= sizeof a->ssid ? a->ssid_len : sizeof a->ssid;
    return memcmp(a->gateway_mac, b->gateway_mac, 6) == 0 && a->ssid_len == b->ssid_len &&
           memcmp(a->ssid, b->ssid, len) == 0;
}

static bool is_home_locked(const struct net_fw_network *n)
{
    if (n->flags & NET_FW_NETWORK_UNKNOWN)
        return false;
    for (size_t i = 0; i < fw.home_count; i++)
        if (same_network(&fw.homes[i], n))
            return true;
    return false;
}

/* The network last seen on each adapter (fw_lock): what "another
 * network" is measured against, through any time with none there. While
 * a test sets the networks, the real record waits in real_seen and comes
 * back when it lets go: a test's networks are no move of the machine. */
struct seen {
    struct net_fw_network network[NET_ADAPTERS_MAX];
    bool valid[NET_ADAPTERS_MAX];
};
static struct seen last_seen, real_seen;

/* The same networks by identity (gateway MAC, Wi-Fi name), whatever
 * their flags say: a network whose name is learned a moment later is
 * still the same network. */
static bool same_networks(const struct net_fw_network *a, size_t na,
                          const struct net_fw_network *b, size_t nb)
{
    if (na != nb)
        return false;
    for (size_t i = 0; i < na; i++) {
        if (memcmp(a[i].gateway_mac, b[i].gateway_mac, sizeof a[i].gateway_mac) != 0)
            return false;
        bool a_named = !(a[i].flags & NET_FW_NETWORK_UNKNOWN);
        bool b_named = !(b[i].flags & NET_FW_NETWORK_UNKNOWN);
        if (a_named && b_named &&
            (a[i].ssid_len != b[i].ssid_len || memcmp(a[i].ssid, b[i].ssid, a[i].ssid_len) != 0))
            return false;
    }
    return true;
}

bool firewall_test_same_networks(const struct net_fw_network *a, size_t na,
                                 const struct net_fw_network *b, size_t nb)
{
    return same_networks(a, na, b, nb);
}

/* What changed in the profiles, for say_profile (taken with the lock,
 * said without it). */
struct profile_news {
    unsigned changed;                   /* adapters whose profile changed   */
    bool summary;                       /* the strictest changed            */
    uint32_t profile;                   /* the strictest, now               */
    size_t up_count;
    uint8_t adapter_profile[NET_ADAPTERS_MAX];
    char name[NET_ADAPTERS_MAX][8];
    bool up[NET_ADAPTERS_MAX];          /* a network on it now ...          */
    struct net_fw_network network[NET_ADAPTERS_MAX];    /* ... this one     */
};

/* The profiles from the networks now (lock held): each adapter's and the
 * strictest. Fills *news (NULL: not wanted); true if anything changed. */
static bool settle_profile_locked(uint64_t now, struct profile_news *news)
{
    uint8_t next[NET_ADAPTERS_MAX];
    for (size_t a = 0; a < NET_ADAPTERS_MAX; a++)
        next[a] = NET_FW_PROFILE_PUBLIC;
    uint32_t profile = fw.up_count > 0 ? NET_FW_PROFILE_HOME : NET_FW_PROFILE_PUBLIC;
    for (size_t i = 0; i < fw.up_count; i++) {
        bool home = is_home_locked(&fw.up[i]);
        fw.up[i].profile = home ? NET_FW_PROFILE_HOME : NET_FW_PROFILE_PUBLIC;
        next[fw.up_adapter[i]] = fw.up[i].profile;
        if (!home)
            profile = NET_FW_PROFILE_PUBLIC;
    }
    unsigned changed = 0;
    for (size_t a = 0; a < NET_ADAPTERS_MAX; a++) {
        if (next[a] == fw.adapter_profile[a])
            continue;
        fw.adapter_profile[a] = next[a];
        fw.adapter_since[a] = now;
        changed |= 1u << a;
    }
    bool summary = profile != fw.profile;
    if (summary) {
        fw.profile = profile;
        fw.profile_since = now;
        fw.profile_changes++;
    }
    if (changed != 0 || summary)
        fw.generation++;
    if (news != NULL) {
        memset(news, 0, sizeof *news);
        news->changed = changed;
        news->summary = summary;
        news->profile = profile;
        news->up_count = fw.up_count;
        memcpy(news->adapter_profile, fw.adapter_profile, sizeof news->adapter_profile);
        memcpy(news->name, fw.adapter_name, sizeof news->name);
        for (size_t i = 0; i < fw.up_count; i++) {
            news->up[fw.up_adapter[i]] = true;
            news->network[fw.up_adapter[i]] = fw.up[i];
        }
    }
    return changed != 0 || summary;
}

/* A network's name, printable, for the log (a name may hold any byte). */
static void printable_ssid(const struct net_fw_network *n, char *name, size_t size)
{
    size_t k = 0;
    name[0] = '\0';
    for (size_t i = 0; i < n->ssid_len && i < sizeof n->ssid && k + 5 < size; i++) {
        uint8_t c = n->ssid[i];
        if (c >= 0x20 && c < 0x7F && c != '"')
            name[k++] = (char)c;
        else
            k += (size_t)ksnprintf(name + k, size - k, "\\x%02x", c);
    }
    name[k] = '\0';
}

/* Log and audit the changes of profile (no lock held): one line for each
 * adapter whose profile changed, and the strictest when more than one
 * adapter has a network (or it changed alone: an adapter went away). */
static void say_profile(const struct profile_news *news)
{
    struct who w = { .uid = 0, .pid = 0, .name = "kernel" };
    for (size_t a = 0; a < NET_ADAPTERS_MAX; a++) {
        if (!(news->changed & (1u << a)))
            continue;
        char name[NET_WIFI_SSID_MAX * 4 + 1] = "";
        if (news->up[a])
            printable_ssid(&news->network[a], name, sizeof name);
        const char *kind = !news->up[a] ? "no network"
                         : news->network[a].ssid_len > 0 ? "Wi-Fi" : "wired";
        char adapter[16];
        if (news->name[a][0] != '\0')
            ksnprintf(adapter, sizeof adapter, "%s", news->name[a]);
        else
            ksnprintf(adapter, sizeof adapter, "adapter %lu", (unsigned long)a);
        const char *profile = profile_name(news->adapter_profile[a]);
        klog_info("Firewall: %s: profile %s (%s%s%s%s)", adapter, profile, kind,
                  name[0] ? " \"" : "", name, name[0] ? "\"" : "");
        audit_change(&w, "profile %s: %s %s%s%s", profile, adapter, kind, name[0] ? " " : "",
                     name);
    }
    if (news->summary && (news->changed == 0 || news->up_count > 1)) {
        klog_info("Firewall: profile %s where the adapter isn't known (the strictest of %lu "
                  "network(s))", profile_name(news->profile), (unsigned long)news->up_count);
        audit_change(&w, "profile %s: the strictest of %lu network(s)",
                     profile_name(news->profile), (unsigned long)news->up_count);
    }
}

/* Put the networks now in (lock held): up[i] on adapter adapter[i]
 * (ascending, each below NET_ADAPTERS_MAX), named name[i]. The adapters
 * now on another network than the one last seen there go in the result
 * (a bit each); an adapter with no network changes nothing there. */
static unsigned networks_locked(const struct net_fw_network *up, const uint8_t *adapter,
                                const char (*name)[8], size_t count)
{
    unsigned moved = 0;
    for (size_t i = 0; i < count; i++) {
        uint8_t a = adapter[i];
        if (last_seen.valid[a] && !same_networks(&last_seen.network[a], 1, &up[i], 1))
            moved |= 1u << a;
        last_seen.network[a] = up[i];
        last_seen.valid[a] = true;
        fw.up[i] = up[i];
        fw.up_adapter[i] = a;
        strlcpy(fw.adapter_name[a], name[i], sizeof fw.adapter_name[a]);
    }
    fw.up_count = count;
    return moved;
}

/* The guard forgets what came in on the adapters that moved (no lock
 * held): their old network's scan and flood blocks say nothing about the
 * new one, and a source blocked there may be this network's printer
 * (fwguard.h; G7b). The other adapters' blocks stay (K422). */
static void forget_moved(unsigned moved, const char (*name)[8])
{
    for (size_t a = 0; a < NET_ADAPTERS_MAX; a++) {
        if (!(moved & (1u << a)))
            continue;
        size_t lifted = fwguard_forget_adapter((uint32_t)a);
        klog_info("Firewall: %s is on another network - the guard forgot %lu source(s) "
                  "seen there", name[a][0] ? name[a] : "an adapter", (unsigned long)lifted);
    }
}

/* Look at the network (net thread, test clock; no lock held). Returns
 * when to look again (fw clock; UINT64_MAX: when it changes). */
static uint64_t look_at_network(uint64_t now)
{
    uint64_t generation = netdev_generation();
    struct net_fw_network up[NET_ADAPTERS_MAX];
    uint8_t adapter[NET_ADAPTERS_MAX];
    char name[NET_ADAPTERS_MAX][8];
    size_t count = 0;
    bool pending = false, wireless = false;
    memset(up, 0, sizeof up);
    memset(name, 0, sizeof name);
    uint64_t flags = spin_lock_irqsave(&net_lock);
    for (size_t i = 0; i < netdev_count() && count < NET_ADAPTERS_MAX; i++) {
        struct netdev *dev = netdev_at(i);
        if (!dev->link_up || dev->ip.address == 0 || dev->index >= NET_ADAPTERS_MAX)
            continue;
        adapter[count] = (uint8_t)dev->index;
        strlcpy(name[count], dev->ifname, sizeof name[count]);
        struct net_fw_network *n = &up[count++];
        n->gateway = dev->ip.gateway;
        if (dev->wireless) {
            n->flags |= NET_FW_NETWORK_WIRELESS;
            wireless = true;
        }
        const uint8_t *mac = dev->ip.gateway != 0 ? net_arp_lookup(dev, dev->ip.gateway) : NULL;
        if (mac != NULL) {
            memcpy(n->gateway_mac, mac, 6);
        } else {
            n->flags |= NET_FW_NETWORK_UNKNOWN;
            if (dev->ip.gateway != 0) {
                pending = true;
                net_arp_request(dev, dev->ip.gateway);  /* the answer comes soon */
            }
        }
    }
    spin_unlock_irqrestore(&net_lock, flags);
    if (wireless) {
        struct net_wifi_status *ws = kmalloc(sizeof *ws);
        if (ws != NULL)
            wifi_get_status(ws);
        for (size_t i = 0; i < count; i++) {
            if (!(up[i].flags & NET_FW_NETWORK_WIRELESS))
                continue;
            /* Without its name (no memory, not connected yet): unknown,
             * so Public - never a guess. */
            if (ws == NULL || ws->state != NET_WIFI_CONNECTED || ws->ssid_len == 0 ||
                ws->ssid_len > sizeof up[i].ssid) {
                up[i].flags |= NET_FW_NETWORK_UNKNOWN;
                continue;
            }
            up[i].ssid_len = ws->ssid_len;
            memcpy(up[i].ssid, ws->ssid, ws->ssid_len);
        }
        kfree(ws);
    }

    flags = spin_lock_irqsave(&fw_lock);
    if (fw.test_network) {
        spin_unlock_irqrestore(&fw_lock, flags);
        return UINT64_MAX;
    }
    /* Another network than the last one seen on an adapter (not the same
     * one coming back after it was off, or with its name learned):
     * forget_moved. "No network" in between changes nothing. */
    unsigned moved = networks_locked(up, adapter, (const char (*)[8])name, count);
    fw.pending = pending;
    fw.pending_tries = pending ? fw.pending_tries + 1 : 0;
    fw.net_generation = generation;
    fw.looked = true;
    struct profile_news news;
    bool changed = settle_profile_locked(now, &news);
    uint64_t next = !pending ? UINT64_MAX
                  : now + (fw.pending_tries < NETWORK_FAST_TRIES ? FIREWALL_NETWORK_RETRY_MS
                                                                 : NETWORK_SLOW_RETRY_MS);
    fw.next_look = next;
    spin_unlock_irqrestore(&fw_lock, flags);
    if (changed)
        say_profile(&news);
    forget_moved(moved, (const char (*)[8])name);
    return next;
}

uint32_t firewall_profile(void)
{
    return firewall_profile_on(FIREWALL_ADAPTER_UNKNOWN);
}

uint32_t firewall_profile_on(uint32_t adapter)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    uint32_t profile = profile_locked(adapter);
    spin_unlock_irqrestore(&fw_lock, flags);
    return profile;
}

int firewall_network_set(const struct net_fw_network *n, bool persist)
{
    if ((n->flags & ~(NET_FW_NETWORK_CURRENT | NET_FW_NETWORK_WIRELESS)) ||
        (n->profile != NET_FW_PROFILE_HOME && n->profile != NET_FW_PROFILE_PUBLIC) ||
        n->ssid_len > sizeof n->ssid)
        return -EINVAL;
    for (size_t i = 0; i < sizeof n->reserved; i++)
        if (n->reserved[i] != 0)
            return -EINVAL;
    struct net_fw_network which[NET_ADAPTERS_MAX];
    size_t count = 0;
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    int err = 0;
    if (n->flags & NET_FW_NETWORK_CURRENT) {
        /* Every network up now; each must be known (its gateway's MAC
         * learned, its name if Wi-Fi). */
        if (fw.up_count == 0 ||
            (!fw.test_network && (!fw.looked || netdev_generation() != fw.net_generation)))
            err = -ENOENT;                      /* none, or not looked at yet */
        for (size_t i = 0; i < fw.up_count && err == 0; i++) {
            if (fw.up[i].flags & NET_FW_NETWORK_UNKNOWN)
                err = -ENOENT;
            which[count] = fw.up[i];
            which[count].flags &= NET_FW_NETWORK_WIRELESS;
            which[count].gateway = 0;
            count++;
        }
    } else {
        bool any = false;
        for (int i = 0; i < 6; i++)
            any |= n->gateway_mac[i] != 0;
        if (!any)
            err = -EINVAL;
        which[0] = *n;
        which[0].flags = n->ssid_len > 0 ? NET_FW_NETWORK_WIRELESS : 0;
        which[0].gateway = 0;
        memset(which[0].ssid + n->ssid_len, 0, sizeof which[0].ssid - n->ssid_len);
        count = 1;
    }
    bool changed = false;
    for (size_t k = 0; k < count && err == 0; k++) {
        size_t at = fw.home_count;
        for (size_t i = 0; i < fw.home_count; i++)
            if (same_network(&fw.homes[i], &which[k]))
                at = i;
        if (n->profile == NET_FW_PROFILE_HOME && at == fw.home_count) {
            if (fw.home_count >= NET_FW_NETWORKS_MAX) {
                err = -ENOSPC;
                break;
            }
            which[k].profile = NET_FW_PROFILE_HOME;
            fw.homes[fw.home_count++] = which[k];
            changed = true;
        } else if (n->profile == NET_FW_PROFILE_PUBLIC && at < fw.home_count) {
            for (size_t i = at + 1; i < fw.home_count; i++)
                fw.homes[i - 1] = fw.homes[i];
            fw.home_count--;
            changed = true;
        }
    }
    bool profile_changed = false;
    struct profile_news news;
    if (changed) {
        changed_locked(persist);
        profile_changed = settle_profile_locked(now, &news);
    }
    spin_unlock_irqrestore(&fw_lock, flags);
    if (changed && persist) {
        struct who w;
        who_is_calling(&w);
        klog_info("Firewall: %s marked %lu network(s) %s", w.text, (unsigned long)count,
                  n->profile == NET_FW_PROFILE_HOME ? "Home" : "Public (forgotten)");
        audit_change(&w, "network %s ok: %lu network(s)%s",
                     n->profile == NET_FW_PROFILE_HOME ? "home" : "forget",
                     (unsigned long)count, (n->flags & NET_FW_NETWORK_CURRENT) ? ", current" : "");
        wake_thread();
    }
    if (profile_changed)
        say_profile(&news);
    if (err == 0 && !changed && count > 0)
        return n->profile == NET_FW_PROFILE_HOME ? -EEXIST : -ENOENT;
    return err;
}

size_t firewall_get_networks(struct net_fw_network *out, size_t max)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    size_t n = fw.home_count;
    for (size_t i = 0; i < n && i < max; i++)
        out[i] = fw.homes[i];
    spin_unlock_irqrestore(&fw_lock, flags);
    return n;
}

void firewall_test_networks(const struct net_fw_network *n, const uint8_t *adapters,
                            size_t count)
{
    if (count > NET_ADAPTERS_MAX)
        panic("firewall_test_networks: %lu networks", (unsigned long)count);
    char name[NET_ADAPTERS_MAX][8];
    memset(name, 0, sizeof name);
    for (size_t i = 0; i < count; i++) {
        /* Each adapter once, in order: as the net thread's look has them. */
        if (adapters[i] >= NET_ADAPTERS_MAX || (i > 0 && adapters[i] <= adapters[i - 1]))
            panic("firewall_test_networks: adapter %u", adapters[i]);
        ksnprintf(name[i], sizeof name[i], "test%u", adapters[i]);
    }
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    if (!fw.test_network) {
        /* The real record waits; the test's networks start one afresh. */
        real_seen = last_seen;
        memset(&last_seen, 0, sizeof last_seen);
        fw.test_network = true;
    }
    unsigned moved = networks_locked(n, adapters, (const char (*)[8])name, count);
    fw.pending = false;
    for (size_t i = 0; i < count; i++)
        fw.pending |= (n[i].flags & NET_FW_NETWORK_UNKNOWN) != 0;
    struct profile_news news;
    bool changed = settle_profile_locked(now, &news);
    spin_unlock_irqrestore(&fw_lock, flags);
    if (changed)
        say_profile(&news);
    forget_moved(moved, (const char (*)[8])name);
}

void firewall_test_network(const struct net_fw_network *n)
{
    if (n != NULL) {
        static const uint8_t first = 0;
        firewall_test_networks(n, &first, 1);
        return;
    }
    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    bool changed = false;
    struct profile_news news;
    if (fw.test_network) {
        /* Forget the test's networks: none until the next tick looks
         * (Public meanwhile, as for any change), measured against the
         * real ones seen before the test. */
        fw.test_network = false;
        fw.looked = false;
        fw.up_count = 0;
        fw.pending = false;
        last_seen = real_seen;
        changed = settle_profile_locked(now, &news);
    }
    bool look = !fw.looked;
    spin_unlock_irqrestore(&fw_lock, flags);
    if (changed)
        say_profile(&news);
    if (look)
        netdev_stack_timer(0);                  /* the net thread looks now */
}

/* ------------------------------------------------------- the net tick -- */

/* Take out timed rules that ended (audited); the earliest end left. */
static uint64_t end_rules(uint64_t now)
{
    struct net_fw_rule2 gone[8];
    size_t n_gone;
    uint64_t next;
    do {
        n_gone = 0;
        uint64_t flags = spin_lock_irqsave(&fw_lock);
        /* (Nothing due: no walk - this runs at every tick of the net
         * thread.) */
        for (size_t i = 0; fw.next_end <= now && i < fw.count &&
                           n_gone < sizeof gone / sizeof gone[0];) {
            if (ended(&fw.rules[i], now)) {
                gone[n_gone++] = fw.rules[i].r;
                remove_at_locked(i);
                fw.rules_ended++;
                fw.generation++;
            } else {
                i++;
            }
        }
        next = fw.next_end;
        spin_unlock_irqrestore(&fw_lock, flags);
        for (size_t i = 0; i < n_gone; i++) {
            char text[NET_FW_RULE2_TEXT_MAX];
            net_fw_rule2_format(&gone[i], text, sizeof text);
            struct who w = { .uid = 0, .pid = 0, .name = "kernel" };
            /* K420: a timed allow rule of an app's list ended - so does
             * what it alone allowed. */
            size_t cut = in_app_list(&gone[i]) ? end_unlisted_connections(gone[i].subject) : 0;
            if (cut > 0)
                klog_info("Firewall: rule #%u's end ended %lu connection(s) of app %s",
                          gone[i].id, (unsigned long)cut, gone[i].subject);
            if (!(gone[i].flags & NET_FW_RULE_TEMPORARY)) {
                klog_info("Firewall: rule #%u ended: %s", gone[i].id, text);
                audit_change(&w, "rule-end #%u: %s", gone[i].id, text);
            }
        }
    } while (n_gone == sizeof gone / sizeof gone[0]);
    return next;
}

/* The end of a usage window (hit_packet_locked): every rule with new hits
 * was last used about now; block rules' new hits are audited, one record
 * per rule (packets drove them: firewall.h, AUDIT). */
static void note_usage(uint64_t now)
{
    struct { uint32_t id; uint64_t hits; uint32_t peer; } said[8];
    size_t n = 0, more = 0;
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    if (fw.usage_due == 0 || now < fw.usage_due) {
        spin_unlock_irqrestore(&fw_lock, flags);
        return;
    }
    fw.usage_due = 0;
    for (size_t i = 0; i < fw.count; i++) {
        struct fw_rule *f = &fw.rules[i];
        if (f->r.hits == f->noted_hits)
            continue;
        f->r.last_used_ms = now;
        if (f->r.action == NET_FW_BLOCK) {
            if (n < sizeof said / sizeof said[0])
                said[n++] = (typeof(said[0])){ f->r.id, f->r.hits - f->noted_hits,
                                               f->last_peer };
            else
                more++;
        }
        f->noted_hits = f->r.hits;
    }
    spin_unlock_irqrestore(&fw_lock, flags);
    for (size_t i = 0; i < n; i++)
        security_event(SECURITY_EVENT_FIREWALL_REFUSED, 0, 0, "kernel",
                       "in blocked: rule #%u stopped %lu packet(s), the last from "
                       "%u.%u.%u.%u%s", said[i].id, (unsigned long)said[i].hits,
                       IPV4_ARGS(said[i].peer), i + 1 == n && more ? " (+ other rules)" : "");
}

uint64_t firewall_tick(uint64_t now_ms)
{
    (void)now_ms;                               /* the firewall's own clock */
    uint64_t now = firewall_now();
    uint64_t next = end_rules(now);
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    bool look = !fw.test_network &&
                (!fw.looked || netdev_generation() != fw.net_generation ||
                 (fw.pending && now >= fw.next_look));
    uint64_t look_next = fw.pending ? fw.next_look : UINT64_MAX;
    uint64_t audit = fw.usage_due != 0 ? fw.usage_due : UINT64_MAX;
    spin_unlock_irqrestore(&fw_lock, flags);
    if (look)
        look_next = look_at_network(now);
    if (audit <= now) {
        note_usage(now);
        audit = UINT64_MAX;
    }
    if (look_next < next)
        next = look_next;
    if (audit < next)
        next = audit;
    return to_uptime(next);
}

/* The tests' clock: uptime plus an offset that only advancing moves; the
 * offset goes back to 0 at stop (a test's rules are gone by then). */
bool firewall_test_network_seen(void)
{
    uint64_t generation = netdev_generation();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    bool seen = fw.looked && !fw.pending && fw.net_generation == generation;
    spin_unlock_irqrestore(&fw_lock, flags);
    return seen;
}

void firewall_test_good_read_error(int err)
{
    __atomic_store_n(&test_good_read_error, err, __ATOMIC_RELEASE);
}

void firewall_test_app(const char *app)
{
    strlcpy(test_app, app != NULL ? app : "", sizeof test_app);
}

void firewall_test_clock_start(void)
{
    __atomic_store_n(&test_offset, 0, __ATOMIC_RELEASE);
    /* The refusal audit's window was timed by an earlier test's clock
     * (perhaps far ahead): a test starting the clock starts with a fresh
     * window, so a test run twice in one boot sees what it saw once. */
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    fw.refusal_window = 0;
    fw.refusals_in_window = 0;
    fw.refusals_unsaid = 0;
    spin_unlock_irqrestore(&fw_lock, flags);
}

void firewall_test_clock_advance(uint64_t ms)
{
    __atomic_fetch_add(&test_offset, (int64_t)ms, __ATOMIC_RELEASE);
    (void)firewall_tick(timer_uptime_ms());
}

void firewall_test_clock_stop(void)
{
    __atomic_store_n(&test_offset, 0, __ATOMIC_RELEASE);
    (void)firewall_tick(timer_uptime_ms());
}

/* -------------------------------------------- the file, and the thread -- */

static void set_store_text(const char *text)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    strlcpy(fw.store, text, sizeof fw.store);
    spin_unlock_irqrestore(&fw_lock, flags);
}

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

/* The folder the file lives in exists (root's Settings may not yet: then
 * its parent, root's home, must, and the folder is made). */
static bool store_folder_ready(void)
{
    if (exists("/home/root/Settings"))
        return true;
    return exists("/home/root") && vfs_mkdir("/home/root/Settings") == 0;
}

/* Read the file (as root; firewall thread). 0, or an error: try later. */
static int store_load(void)
{
    /* The folder first, with nothing allocated: until root's home exists
     * (no login yet, or a test machine) this runs every FIREWALL_RETRY_MS,
     * and a multi-page buffer taken and given back each time is work for
     * nothing - and it moved the memory tests' system-wide counts under
     * them (two full runs, 16 December 2026). */
    struct cred saved = cred_begin_system_work();
    bool ready = store_folder_ready();
    cred_end_system_work(saved);
    if (!ready)
        return -ENOENT;
    struct firewall_saved *file = kmalloc(sizeof *file);
    if (file == NULL)
        return -ENOMEM;
    saved = cred_begin_system_work();
    int err = firewall_store_read(FIREWALL_STORE_PATH, file);
    cred_end_system_work(saved);
    bool had_file = err == 0;
    /* K419: a damaged file may have lost block rules; its last good copy
     * gives them back (firewall_conf.c FAILING SAFE) - read as root, with
     * no lock held, only then. A whole file: is there a copy yet? (Not
     * after an upgrade from before K419: the save below writes one.) */
    size_t restored = 0, no_room = 0;
    int good_err = 0;
    bool good_damaged = false, need_good = false;
    /* K511: the mark says an earlier boot could not read the copy after
     * a damage, and its later save wrote the file whole without the
     * blocks the damage cost: the copy is read now as for a damaged
     * file, and its block rules (never its allow rules or options) go
     * in. Read as root, like the copy. */
    bool keep_mark = false;
    if (had_file && file->problems == 0) {
        saved = cred_begin_system_work();
        keep_mark = exists(FIREWALL_KEEP_PATH);
        cred_end_system_work(saved);
    }
    if (had_file && (file->problems > 0 || keep_mark)) {
        struct firewall_saved *good = kmalloc(sizeof *good);
        if (good == NULL) {
            good_err = -ENOMEM;
        } else {
            saved = cred_begin_system_work();
            good_err = __atomic_load_n(&test_good_read_error, __ATOMIC_ACQUIRE) != 0
                           ? __atomic_load_n(&test_good_read_error, __ATOMIC_ACQUIRE)
                                                 : firewall_store_read(FIREWALL_GOOD_PATH, good);
            cred_end_system_work(saved);
            good_damaged = good_err == 0 && good->problems > 0;
            if (good_err == 0 && !good_damaged)
                restored = firewall_restore_blocks(&file->conf, &good->conf, &no_room);
            kfree(good);
        }
    } else if (had_file) {
        saved = cred_begin_system_work();
        need_good = !exists(FIREWALL_GOOD_PATH);
        cred_end_system_work(saved);
    }
    if (err == -ENOENT && exists("/home/root/Settings")) {
        err = 0;                                /* no file yet: nothing saved */
    } else if (err < 0) {
        kfree(file);                            /* the firewall stays as it is */
        return err;
    }

    uint64_t now = firewall_now();
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    size_t dropped = 0, caps_refused = 0, guard_refused = 0;
    bool guard_off = false, take_pins = false;
    if (had_file && !fw.changed_before_load) {
        take_pins = true;                       /* after the lock (below) */
        /* The file wins; what is never saved (temporary, timed) stays. */
        size_t kept = 0;
        for (size_t i = 0; i < fw.count; i++)
            if (fw.rules[i].r.flags & (NET_FW_RULE_TEMPORARY | NET_FW_RULE_TIMED))
                fw.rules[kept++] = fw.rules[i];
        fw.count = kept;
        for (size_t i = 0; i < file->conf.count; i++) {
            if (fw.count >= NET_FW_RULES2_MAX) {
                dropped++;
                continue;
            }
            struct net_fw_rule2 r = file->conf.rules[i];
            r.id = fw.next_id++;
            if (fw.next_id == 0)
                fw.next_id = 1;
            r.created_ms = now;
            fw.rules[fw.count++] = (struct fw_rule){ .r = r };
        }
        memcpy(fw.homes, file->conf.networks, sizeof fw.homes);
        fw.home_count = file->conf.network_count;
        fw.enabled = file->conf.enabled;
        fw.ping = file->conf.ping;
        fw.strict = file->conf.strict;
        fw.forced = file->forced;
        fw.restored = restored > 0;
        bool read_good = file->problems > 0 || keep_mark;
        if (read_good && good_err < 0 && good_err != -ENOENT)
            fw.keep_good = true;            /* (an -ENOMEM too: not looked at) */
        else if (read_good)
            fw.keep_good = false;           /* read (what it held is in force),
                                               or none left to keep */
        /* Each app's cap, as the file says (K412; lock order: fw_lock,
         * then apps_lock). */
        caps_refused = netlog_caps_replace(file->conf.caps, file->conf.cap_count);
        /* The guard's switch and allow-list (K413; order: fw_lock, then
         * the guard's lock). A damaged file: on (firewall_store_read). */
        struct fwguard_config guard = { .on = file->conf.guard,
                                        .allow_count = file->conf.guard_allow_count };
        memcpy(guard.allow, file->conf.guard_allow, sizeof guard.allow);
        guard_refused = fwguard_config_replace(&guard);
        guard_off = !guard.on;
        /* A G7 or an older version 2 file: written again in today's
         * version. */
        fw.unsaved = file->migrated || file->outdated || need_good ||
                     (keep_mark && !fw.keep_good);  /* K511: the blocks given
                                                       back saved, the mark
                                                       taken off */
        fw.kick |= fw.unsaved;
        fw.generation++;
        rebuild_locked();
        settle_profile_locked(now, NULL);
    } else if (fw.changed_before_load) {
        fw.unsaved = true;                      /* root's newer changes go in */
        restored = 0;                           /* (the file's rules, and so its
                                                   copy's, are not used) */
        if (keep_mark)
            fw.keep_good = true;                /* K511: the copy and its mark
                                                   kept for a later load */
    }
    fw.changed_before_load = false;
    fw.loaded = true;
    bool now_enabled = fw.enabled, now_strict = fw.strict;
    size_t now_count = fw.count, homes = fw.home_count;
    spin_unlock_irqrestore(&fw_lock, flags);
    /* The pinned ARP entries as the file says (K807), outside fw_lock
     * (arppin.h LOCKS). */
    size_t pins_refused = take_pins ? arppin_replace(file->conf.pins, file->conf.pin_count) : 0;
    if (pins_refused > 0)
        klog_warn("Firewall: %lu pinned ARP entr%s in %s not taken (twice, or not valid)",
                  (unsigned long)pins_refused, pins_refused == 1 ? "y" : "ies",
                  FIREWALL_STORE_PATH);

    if (had_file && file->problems > 0)
        klog_warn("Firewall: %s has %lu line(s) or entries that don't make sense; skipped "
                  "them%s", FIREWALL_STORE_PATH, (unsigned long)file->problems,
                  file->forced ? " - and kept the firewall on, pings blocked and apps "
                                 "strict as needed, whatever the damaged file says (check "
                                 "`firewall`)" : "");
    if (had_file && file->migrated)
        klog_info("Firewall: %s was a G7 file: its allow rules hold on Home networks now "
                  "(\"allow in ... profile home\"); saved again as version 2",
                  FIREWALL_STORE_PATH);
    if (dropped > 0)
        klog_warn("Firewall: %lu saved rule(s) did not fit next to the kernel's own",
                  (unsigned long)dropped);
    if (caps_refused > 0)
        klog_warn("Firewall: %lu saved app network cap(s) could not be set (no room for "
                  "another app); `net apps` shows the caps in force",
                  (unsigned long)caps_refused);
    if (guard_refused > 0)
        klog_warn("Firewall: %lu saved guard allow-list entr(y/ies) left out (not valid); "
                  "`firewall guard` shows the list in force", (unsigned long)guard_refused);
    if (guard_off)
        klog_warn("Firewall: the scan and flood guard is OFF (as saved): no machine is "
                  "blocked for scanning or flooding (`firewall guard on`)");
    if (keep_mark) {
        if (restored > 0)
            klog_warn("Firewall: gave back %lu block rule(s) from the last good copy, which "
                      "an earlier boot could not read after %s was damaged (K511)",
                      (unsigned long)restored, FIREWALL_STORE_PATH);
        else if (good_err < 0 && good_err != -ENOENT)
            klog_warn("Firewall: the last good copy (%s) still can't be read (%s): kept as it "
                      "is, not written over until it can be", FIREWALL_GOOD_PATH,
                      error_name(good_err));
        else if (good_damaged)
            klog_warn("Firewall: the last good copy (%s) is damaged: the block rules an "
                      "earlier damage cost can't be given back", FIREWALL_GOOD_PATH);
        if (no_room > 0)
            klog_warn("Firewall: %lu block rule(s) of the last good copy did not fit",
                      (unsigned long)no_room);
        struct who w = { .uid = 0, .pid = 0, .name = "kernel" };
        audit_change(&w, "load: the last good copy kept from an earlier damage read: %lu block "
                     "rule(s) given back%s", (unsigned long)restored,
                     good_damaged ? " (it is damaged)"
                     : good_err == -ENOENT ? " (there is none)"
                     : good_err < 0 ? " (unreadable: still kept)" : "");
    }
    if (had_file && file->problems > 0) {
        if (restored > 0)
            klog_warn("Firewall: gave back %lu block rule(s) the damaged %s had lost, from its "
                      "last good copy; the firewall stays in its safe mode until root's next "
                      "`firewall` change writes the file whole", (unsigned long)restored,
                      FIREWALL_STORE_PATH);
        else if (good_damaged)
            klog_warn("Firewall: the last good copy (%s) is damaged too: a block rule the "
                      "damage cost can't be given back", FIREWALL_GOOD_PATH);
        else if (good_err == -ENOENT)
            klog_warn("Firewall: no last good copy to give back block rules from (%s): one "
                      "the damage cost can't be given back", error_name(good_err));
        else if (good_err < 0)
            klog_warn("Firewall: the last good copy (%s) can't be read (%s): kept as it is, "
                      "not written over until a load can read it (this boot or a later one)",
                      FIREWALL_GOOD_PATH, error_name(good_err));
        if (no_room > 0)
            klog_warn("Firewall: %lu block rule(s) of the last good copy did not fit",
                      (unsigned long)no_room);
        struct who w = { .uid = 0, .pid = 0, .name = "kernel" };
        audit_change(&w, "load: firewall.conf damaged, %lu problem(s); failed safe%s; %lu "
                     "block rule(s) given back from the last good copy%s",
                     (unsigned long)file->problems, file->forced ? " (forced)" : "",
                     (unsigned long)restored,
                     good_damaged ? " (it is damaged too)" : good_err < 0 ? " (none)" : "");
    }
    kfree(file);
    if (!now_enabled)
        klog_warn("Firewall: OFF (as saved) - every port is open to the network "
                  "(block rules still hold)");
    else
        klog_info("Firewall: on, %lu rule(s), %lu Home network(s)%s%s", (unsigned long)now_count,
                  (unsigned long)homes, now_strict ? ", strict" : "",
                  had_file ? "" : " (nothing saved yet)");
    return 0;
}

/* Write the file (firewall thread). 0 or an error: try later. */
static int store_save(void)
{
    struct firewall_conf *conf = kmalloc(sizeof *conf);
    if (conf == NULL)
        return -ENOMEM;
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    conf->count = 0;
    for (size_t i = 0; i < fw.count; i++)
        if (!(fw.rules[i].r.flags & (NET_FW_RULE_TEMPORARY | NET_FW_RULE_TIMED)))
            conf->rules[conf->count++] = fw.rules[i].r;
    memcpy(conf->networks, fw.homes, sizeof conf->networks);
    conf->network_count = fw.home_count;
    conf->enabled = fw.enabled;
    conf->ping = fw.ping;
    conf->strict = fw.strict;
    uint64_t generation = fw.generation;
    bool keep_good = fw.keep_good;
    spin_unlock_irqrestore(&fw_lock, flags);
    /* The caps after the generation was read: a cap set from here on
     * changes the generation (firewall_app_cap), so the file is written
     * again rather than marked saved without it. */
    conf->cap_count = netlog_caps_get(conf->caps, NETLOG_CAPS_MAX);
    /* The guard's settings likewise (firewall_guard_set changes the
     * generation in the same step). */
    struct fwguard_config guard;
    fwguard_config_get(&guard);
    conf->guard = guard.on;
    conf->guard_allow_count = guard.allow_count;
    memcpy(conf->guard_allow, guard.allow, sizeof conf->guard_allow);
    /* The pinned ARP entries likewise (K807: arp_pin_set_syscall changes
     * the generation after the pins). Never with fw_lock held: net.c asks
     * the firewall with net_lock held (arppin.h LOCKS). */
    conf->pin_count = arppin_saved(conf->pins, NET_ARP_PINS_MAX);

    struct cred saved = cred_begin_system_work();
    int err = store_folder_ready() ? 0 : -ENOENT;
    /* K511: the copy is kept (keep_good): the mark goes on the disk
     * BEFORE the file is written whole, so a boot after this save still
     * knows the copy holds blocks the file lost. Not written, no save. */
    if (err == 0 && keep_good && !exists(FIREWALL_KEEP_PATH))
        err = vfs_save_atomic(FIREWALL_KEEP_PATH, FIREWALL_KEEP_TEXT,
                              sizeof FIREWALL_KEEP_TEXT - 1,
                              FILE_MODE_OWNER_R | FILE_MODE_OWNER_W);
    if (err == 0)
        err = firewall_store_write(FIREWALL_STORE_PATH, conf);
    /* K419: then the last good copy, the same text and as safely - only
     * ever from the rules in memory (root's), never from a damaged file.
     * If it can't be written, the save is tried again whole. */
    if (err == 0 && !keep_good)
        err = firewall_store_write(FIREWALL_GOOD_PATH, conf);
    /* K511: the copy written from root's rules again: the mark is
     * stale, and AFTER the copy (a power cut between leaves a mark that
     * merges blocks the file already has: nothing). */
    if (err == 0 && !keep_good && exists(FIREWALL_KEEP_PATH)) {
        err = vfs_unlink(FIREWALL_KEEP_PATH);
        if (err == -ENOENT)
            err = 0;
    }
    cred_end_system_work(saved);
    kfree(conf);
    if (err == 0) {
        flags = spin_lock_irqsave(&fw_lock);
        if (fw.generation == generation)
            fw.unsaved = false;                 /* (else a newer change waits) */
        spin_unlock_irqrestore(&fw_lock, flags);
    }
    return err;
}

/*
 * The firewall thread: loads the rules when /home is (newly) there, saves
 * them when they changed. It sleeps until there is work (K425; before, it
 * looked every FIREWALL_RETRY_MS, idle or not):
 *   - a change to save, a file migrated: changed_locked kicks it;
 *   - "/" mounted, /home moved (a disk mounted, unmounted, a folder bound
 *     at /home): every such change calls block_changed, whose hook
 *     (mounts_changed) kicks it;
 *   - a load or save that failed (no root's home yet, a full or read-only
 *     disk): it tries again after FIREWALL_RETRY_MS - work not done yet;
 *   - a timed rule's end on a machine with no adapter (the net thread,
 *     which ends them otherwise, has no tick then): its deadline.
 * Otherwise it sleeps with no deadline at all.
 */
/* The thread is writing firewall.conf (firewall_test_settle). */
static bool saving;
/* K1079: shutting down (firewall_shutdown): the thread starts no more file
 * work. file_work: it is reading or writing the files now (the whole
 * block of loads and saves; shutdown waits for it to end). Both under
 * fw_lock. switch_ready: the network switch's file was read where it is
 * now, so saving it can't write over one not read (the thread's own,
 * read by firewall_shutdown only once the thread is out of file work). */
static bool stopping, file_work, switch_ready;
/* The thread's wake-ups, and whether it sleeps now with no deadline
 * (firewall_test_thread). Under fw_lock. */
static uint64_t thread_wakes;
static bool thread_idle;

void firewall_test_settle(uint32_t timeout_ms)
{
    for (uint32_t waited = 0; waited < timeout_ms; waited += 10) {
        uint64_t flags = spin_lock_irqsave(&fw_lock);
        bool busy = fw.unsaved || fw.kick;
        spin_unlock_irqrestore(&fw_lock, flags);
        busy = busy || netaccess_store_unsaved();       /* K409 */
        if (!busy && !__atomic_load_n(&saving, __ATOMIC_ACQUIRE))
            return;
        thread_sleep_ms(10);
    }
}

void firewall_test_reload(void)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    fw.loaded = false;
    fw.kick = true;
    wait_queue_wake_all(&fw_wake);
    spin_unlock_irqrestore(&fw_lock, flags);
}

void firewall_test_reboot(void)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    fw.keep_good = false;               /* (a boot knows only the disk) */
    fw.loaded = false;
    fw.kick = true;
    wait_queue_wake_all(&fw_wake);
    spin_unlock_irqrestore(&fw_lock, flags);
}

void firewall_test_thread(uint64_t *wakes, bool *idle)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    *wakes = thread_wakes;
    *idle = thread_idle;
    spin_unlock_irqrestore(&fw_lock, flags);
}

/* block_changed's hook: something was mounted, unmounted or bound - /home
 * may have moved. Must not sleep (block.h); any context. */
static void mounts_changed(void)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    fw.kick = true;
    wait_queue_wake_all(&fw_wake);
    spin_unlock_irqrestore(&fw_lock, flags);
}

void firewall_kick(void)
{
    mounts_changed();                   /* (the same: wake the thread) */
}

static int firewall_thread(void *unused)
{
    (void)unused;
    char homes[FILE_PATH_MAX] = "", now_homes[FILE_PATH_MAX];
    bool warned = false;
    bool switch_loaded = false;         /* the network switch's file read */
    bool switch_warned = false;
    for (;;) {
        bool retry = false;
        /* K1079: no file is opened once shutdown has begun - the volumes
         * are being unmounted, and a save half done would keep /home's
         * disk busy (firewall_shutdown does the last save itself). */
        uint64_t work_flags = spin_lock_irqsave(&fw_lock);
        bool may_work = !stopping;
        file_work = may_work;
        spin_unlock_irqrestore(&fw_lock, work_flags);
        if (may_work && vfs_mounted_at("/") != NULL) {
            homes_where(now_homes, sizeof now_homes);
            uint64_t flags = spin_lock_irqsave(&fw_lock);
            if (strcmp(homes, now_homes) != 0) {
                fw.loaded = false;              /* /home moved: read it there */
                strlcpy(homes, now_homes, sizeof homes);
            }
            bool loaded = fw.loaded, unsaved = fw.unsaved;
            spin_unlock_irqrestore(&fw_lock, flags);
            int err = 0;
            if (!loaded)
                switch_loaded = false;          /* read it again there too */
            if (!loaded) {
                err = store_load();
                if (err == 0) {
                    flags = spin_lock_irqsave(&fw_lock);
                    unsaved = fw.unsaved;
                    spin_unlock_irqrestore(&fw_lock, flags);
                }
            }
            if (err == 0 && unsaved) {
                __atomic_store_n(&saving, true, __ATOMIC_RELEASE);
                err = store_save();
                __atomic_store_n(&saving, false, __ATOMIC_RELEASE);
            }
            if (err == 0) {
                set_store_text(homes[0] ? FIREWALL_STORE_PATH
                                        : FIREWALL_STORE_PATH " (in memory)");
                warned = false;
            } else {
                char why[64];
                ksnprintf(why, sizeof why, "can't use %s yet (%s)", "firewall.conf",
                          error_name(err));
                set_store_text(why);
                if (!warned && err != -ENOENT)
                    klog_warn("Firewall: %s; will retry", why);
                warned = true;
                retry = true;
            }
            /* The network-off switch, kept in the same folder at the same
             * times (K409, netaccess.h): read where the rules were read,
             * written after each switch. Its own errors, its own retry. */
            int sw = 0;
            if (err == 0 && !switch_loaded) {
                sw = netaccess_store_load();
                switch_loaded = sw == 0;
            }
            if (err == 0 && sw == 0 && netaccess_store_unsaved()) {
                __atomic_store_n(&saving, true, __ATOMIC_RELEASE);
                sw = netaccess_store_save();
                __atomic_store_n(&saving, false, __ATOMIC_RELEASE);
            }
            if (sw < 0) {
                if (!switch_warned)
                    klog_warn("Firewall: can't use %s yet (%s); will retry",
                              NETACCESS_STORE_PATH, error_name(sw));
                switch_warned = true;
                retry = true;
            } else {
                switch_warned = false;
            }
            __atomic_store_n(&switch_ready, switch_loaded, __ATOMIC_RELEASE);
        }
        if (may_work) {
            work_flags = spin_lock_irqsave(&fw_lock);
            file_work = false;
            spin_unlock_irqrestore(&fw_lock, work_flags);
        } else {
            retry = false;                      /* (nothing to try again) */
        }
        /* Timed rules end on the net thread's deadline; this only catches
         * a machine without an adapter, where that thread has no tick. */
        uint64_t deadline = retry ? timer_deadline_ms(FIREWALL_RETRY_MS) : WAIT_FOREVER;
        if (netdev_count() == 0) {
            uint64_t next_end = end_rules(firewall_now());
            if (next_end != UINT64_MAX) {
                uint64_t now = timer_uptime_ms(), at = to_uptime(next_end);
                uint64_t until = timer_deadline_ms(at > now ? at - now : 0);
                if (until < deadline)
                    deadline = until;
            }
        }
        uint64_t flags = spin_lock_irqsave(&fw_lock);
        if (!fw.kick) {
            thread_idle = deadline == WAIT_FOREVER;
            wait_queue_wait_idle(&fw_wake, &fw_lock, deadline);
            thread_idle = false;
        }
        thread_wakes++;
        fw.kick = false;
        spin_unlock_irqrestore(&fw_lock, flags);
    }
    return 0;
}

/*
 * K1079: shutdown (storage_shutdown, before the volumes are unmounted).
 * The thread saves in the background, so a change made moments before -
 * a rule added, a cap set - could be half written when the disks are
 * unmounted: the volume stayed in use ("could not be unmounted") and the
 * last change was lost. Now: the thread is told to start no more file
 * work, its current load or save is waited for (bounded), and then what
 * is still unsaved is written here, once, while every volume is still
 * mounted. After this the firewall still filters; nothing is written.
 */
void firewall_shutdown(uint32_t timeout_ms)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    stopping = true;
    bool busy = file_work;
    spin_unlock_irqrestore(&fw_lock, flags);
    for (uint32_t waited = 0; busy && waited < timeout_ms; waited += 5) {
        thread_sleep_ms(5);
        flags = spin_lock_irqsave(&fw_lock);
        busy = file_work;
        spin_unlock_irqrestore(&fw_lock, flags);
    }
    if (busy) {
        /* A save stuck on a dead disk: never two writers on one file. */
        klog_warn("Firewall: still writing %s after %u ms at shutdown; the last change may "
                  "not be kept", "firewall.conf", timeout_ms);
        return;
    }
    flags = spin_lock_irqsave(&fw_lock);
    /* Only over a file that was read (else the rules in memory are not
     * the person's: saving would write over theirs). */
    bool save = fw.loaded && fw.unsaved;
    spin_unlock_irqrestore(&fw_lock, flags);
    if (save && vfs_mounted_at("/") != NULL) {
        __atomic_store_n(&saving, true, __ATOMIC_RELEASE);
        int err = store_save();
        __atomic_store_n(&saving, false, __ATOMIC_RELEASE);
        /* (-ENOENT: no root's home to keep it in - as the thread, quiet) */
        if (err < 0 && err != -ENOENT)
            klog_warn("Firewall: the last change before shutdown was not saved (%s)",
                      error_name(err));
    }
    if (__atomic_load_n(&switch_ready, __ATOMIC_ACQUIRE) && netaccess_store_unsaved() &&
        vfs_mounted_at("/") != NULL) {
        int err = netaccess_store_save();
        if (err < 0 && err != -ENOENT)
            klog_warn("Firewall: the network switch's last change was not saved (%s)",
                      error_name(err));
    }
}

void firewall_test_resume(void)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    stopping = false;
    fw.kick = true;
    wait_queue_wake_all(&fw_wake);
    spin_unlock_irqrestore(&fw_lock, flags);
}

void firewall_test_file_work(bool *stopped, bool *working)
{
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    *stopped = stopping;
    *working = file_work;
    spin_unlock_irqrestore(&fw_lock, flags);
}

void firewall_init(void)
{
    /* Before the thread: a mount between the two would kick a thread not
     * there yet - harmless, it looks once when it starts anyway. */
    if (block_add_change_hook(mounts_changed) < 0)
        panic("firewall_init: no room for its block change hook");
    struct thread *t = thread_create("firewall", firewall_thread, NULL);
    if (t == NULL) {
        /* Filtering still works (deny, no rules); they just can't be kept. */
        klog_warn("Firewall: no memory for its thread; rules won't be loaded or saved");
        set_store_text("not kept: no firewall thread");
        return;
    }
    thread_detach(t);
}

/* ------------------------------------------------- SYS_NET 48-61 -- */

static bool caller_is_root(void)
{
    struct cred me = cred_current();
    return cred_is_root(&me);
}

/* Root and the person logged in (as NET_REPORT's Wi-Fi name). */
static bool caller_sees_names(void)
{
    struct cred c = cred_current();
    return c.uid == UID_ROOT || c.uid == account_session_uid();
}

/* A change by someone who may not: refused, and audited (an app or agent
 * trying to change the firewall is worth knowing about). */
static int64_t refuse_change(const char *what)
{
    struct who w;
    who_is_calling(&w);
    audit_refusal(&w, "%s refused: only root may change the firewall", what);
    return -EPERM;
}

static void hide_network(struct net_fw_network *n, bool mac, bool name)
{
    if (mac) {
        memset(n->gateway_mac, 0, sizeof n->gateway_mac);
        n->flags |= NET_FW_NETWORK_MAC_HIDDEN;
    }
    if (name && n->ssid_len > 0) {
        memset(n->ssid, 0, sizeof n->ssid);
        n->ssid_len = 0;
        n->flags |= NET_FW_NETWORK_SSID_HIDDEN;
    }
}

static int64_t report_syscall(uint64_t user, uint64_t size)
{
    if (size < NET_FW_REPORT_SIZE_V1)
        return -EINVAL;
    if (!user_range_ok(user, size))
        return -EFAULT;
    struct net_fw_report header;
    /* A caller built for version 1 passes less than version 2's header:
     * it gets version 1, the rules right after it (K422). */
    size_t header_size = size >= NET_FW_REPORT_SIZE_V2 ? NET_FW_REPORT_SIZE_V2
                                                        : NET_FW_REPORT_SIZE_V1;
    size_t room = (size - header_size) / sizeof(struct net_fw_rule2);
    if (room > NET_FW_RULES2_MAX)
        room = NET_FW_RULES2_MAX;
    struct net_fw_rule2 *rules = room > 0 ? kcalloc(room, sizeof *rules) : NULL;
    if (room > 0 && rules == NULL)
        return -ENOMEM;
    firewall_get_report(&header);
    if (header_size == NET_FW_REPORT_SIZE_V1) {
        header.version = 1;
        header.adapter_count = 0;               /* (never copied: past its end) */
        memset(header.adapters, 0, sizeof header.adapters);
    }
    header.rule_offset = (uint32_t)header_size;
    size_t total = firewall_get_rules2(rules, room);
    size_t written = total < room ? total : room;
    bool root = caller_is_root();
    bool redacted = false;
    if (!root) {
        bool hide_name = !caller_sees_names();
        if (header.networks_up > 0) {
            /* (A MAC not learned yet is all zeros anyway.) */
            redacted |= !(header.network.flags & NET_FW_NETWORK_UNKNOWN) ||
                        (hide_name && header.network.ssid_len > 0);
            hide_network(&header.network, true, hide_name);
        }
        for (size_t i = 0; i < header.adapter_count; i++) {
            struct net_fw_network *n = &header.adapters[i].network;
            redacted |= !(n->flags & NET_FW_NETWORK_UNKNOWN) || (hide_name && n->ssid_len > 0);
            hide_network(n, true, hide_name);
        }
        for (size_t i = 0; i < written; i++) {
            if (rules[i].subject_kind != NET_FW_SUBJECT_ANY) {
                rules[i].hits = 0;
                rules[i].last_used_ms = 0;
                redacted = true;
            }
        }
    }
    if (redacted)
        header.flags |= NET_FW_REPORT_REDACTED;
    header.rule_count = (uint32_t)total;
    header.rules_written = (uint32_t)written;
    header.size = (uint32_t)(header_size + written * sizeof *rules);
    int64_t result = 0;
    if (copy_to_user((void *)user, &header, header_size) < 0 ||
        (written > 0 && copy_to_user((void *)(user + header_size), rules,
                                     written * sizeof *rules) < 0))
        result = -EFAULT;
    kfree(rules);
    return result;
}

/* NET_FW_ARP_PIN_SET (K807, arppin.h): root's and never an agent's -
 * checked before the pointer is touched, refusals audited; a change is
 * logged, audited and saved in firewall.conf (marked unsaved after the
 * pins changed, as the caps are: store_save reads them after the
 * generation, so a save between the two is written again). */
int firewall_arp_pin_allowed(void)
{
    /* Never an agent's, root's or not: which MAC is trusted for the
     * gateway is the person's choice (as the guard's switch). */
    if (agent_current() != 0) {
        struct who w;
        who_is_calling(&w);
        audit_refusal(&w, "arp-pin refused: an agent may never pin or unpin a MAC");
        return -EPERM;
    }
    return caller_is_root() ? 0 : (int)refuse_change("arp-pin");
}

int firewall_arp_pin(const struct net_arp_pin *in)
{
    struct who w;
    who_is_calling(&w);
    struct net_arp_pin done;
    int err = arppin_set(in, &done);
    bool removing = in->flags & NET_ARP_PIN_REMOVE;
    if (err < 0) {
        audit_change(&w, "arp-pin %s failed (%s)", removing ? "remove" : "add",
                     error_name(err));
        return err;
    }
    uint64_t flags = spin_lock_irqsave(&fw_lock);
    changed_locked(true);
    spin_unlock_irqrestore(&fw_lock, flags);
    wake_thread();
    klog_info("Firewall: %s %s the MAC of %u.%u.%u.%u on the %s network of gateway "
              "%u.%u.%u.%u", w.text, removing ? "unpinned" : "pinned", IPV4_ARGS(done.address),
              done.ssid_len > 0 ? "Wi-Fi" : "wired", IPV4_ARGS(done.gateway));
    audit_change(&w, "arp-pin %s ok: %u.%u.%u.%u, gateway %u.%u.%u.%u (%s)",
                 removing ? "remove" : "add", IPV4_ARGS(done.address), IPV4_ARGS(done.gateway),
                 done.ssid_len > 0 ? "wifi" : "wired");
    return 0;
}

/* NET_FW_ARP_PIN_SET: who may, before the pointer is read. */
static int64_t arp_pin_set_syscall(uint64_t address)
{
    int err = firewall_arp_pin_allowed();
    if (err < 0)
        return err;
    struct net_arp_pin in;
    if (copy_from_user(&in, (const void *)address, sizeof in) < 0)
        return -EFAULT;
    return firewall_arp_pin(&in);
}

int64_t firewall_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3)
{
    (void)a3;
    switch (op) {
    case NET_FW_STATUS: {
        struct net_fw_status status;
        firewall_get_status(&status);
        return copy_to_user((void *)a1, &status, sizeof status) < 0 ? -EFAULT : 0;
    }
    case NET_FW_RULES: {
        uint64_t max = a2 > NET_FW_RULES_MAX ? NET_FW_RULES_MAX : a2;
        if (max > 0 && !user_range_ok(a1, max * sizeof(struct net_fw_rule)))
            return -EFAULT;
        struct net_fw_rule rules[NET_FW_RULES_MAX];
        size_t total = firewall_get_rules(rules, max);
        size_t n = total < max ? total : (size_t)max;
        if (n > 0 && copy_to_user((void *)a1, rules, n * sizeof rules[0]) < 0)
            return -EFAULT;
        return (int64_t)total;
    }
    case NET_FW_ADD:
    case NET_FW_REMOVE: {
        if (!caller_is_root())
            return refuse_change(op == NET_FW_ADD ? "rule-add" : "rule-remove");
        struct net_fw_rule rule;
        if (copy_from_user(&rule, (const void *)a1, sizeof rule) < 0)
            return -EFAULT;
        if (!v1_valid(&rule))
            return -EINVAL;
        return op == NET_FW_ADD ? firewall_add(&rule, true) : firewall_remove(&rule);
    }
    case NET_FW_SET:
        if (!caller_is_root())
            return refuse_change("set");
        if (a2 > 1 || (a1 != NET_FW_OPT_ENABLED && a1 != NET_FW_OPT_PING &&
                       a1 != NET_FW_OPT_STRICT))
            return -EINVAL;
        return firewall_set((uint32_t)a1, a2 == 1, true);
    case NET_FW_DROPS: {
        uint64_t max = a2 > NET_FW_DROPS_MAX ? NET_FW_DROPS_MAX : a2;
        if (max > 0 && !user_range_ok(a1, max * sizeof(struct net_fw_drop)))
            return -EFAULT;
        struct net_fw_drop drops[NET_FW_DROPS_MAX];
        size_t total = firewall_get_drops(drops, max);
        size_t n = total < max ? total : (size_t)max;
        if (n > 0 && copy_to_user((void *)a1, drops, n * sizeof drops[0]) < 0)
            return -EFAULT;
        return (int64_t)total;
    }
    case NET_FW_CHECK:
        if ((a1 != FIREWALL_TCP && a1 != FIREWALL_UDP) || a2 == 0 || a2 > 65535)
            return -EINVAL;
        return firewall_check_caller((uint8_t)a1, (uint16_t)a2);   /* its own app's */
    case NET_FW_CLEAR: {
        if (!caller_is_root())
            return refuse_change("clear");
        firewall_clear_counters();
        struct who w;
        who_is_calling(&w);
        klog_info("Firewall: %s cleared the counters", w.text);
        audit_change(&w, "clear ok");
        return 0;
    }
    case NET_FW_RULE_ADD: {
        if (!caller_is_root())
            return refuse_change("rule-add");
        struct net_fw_rule2 rule;
        if (copy_from_user(&rule, (const void *)a1, sizeof rule) < 0)
            return -EFAULT;
        if (rule.flags != 0)
            return -EINVAL;                     /* the kernel's (abi/net.h) */
        /* The kernel's counters and times are ignored; the rest must be
         * a valid rule. */
        rule.id = 0;
        rule.expires_ms = rule.created_ms = rule.hits = rule.last_used_ms = 0;
        return firewall_rule_add(&rule, true);
    }
    case NET_FW_RULE_REMOVE:
        if (!caller_is_root())
            return refuse_change("rule-remove");
        if (a1 == 0 || a1 > UINT32_MAX)
            return -ENOENT;
        return firewall_rule_remove((uint32_t)a1);
    case NET_FW_REPORT:
        return report_syscall(a1, a2);
    case NET_FW_EXPLAIN: {
        struct net_fw_explain *io = kmalloc(sizeof *io);
        if (io == NULL)
            return -ENOMEM;
        int64_t result = copy_from_user(io, (const void *)a1, sizeof *io) < 0 ? -EFAULT : 0;
        if (result == 0)
            result = firewall_explain(io);
        if (result == 0 && !caller_is_root() && io->rule.subject_kind != NET_FW_SUBJECT_ANY) {
            io->rule.hits = 0;                  /* (as NET_FW_REPORT) */
            io->rule.last_used_ms = 0;
        }
        if (result == 0 && copy_to_user((void *)a1, io, sizeof *io) < 0)
            result = -EFAULT;
        kfree(io);
        return result;
    }
    case NET_FW_NETWORK_SET: {
        if (!caller_is_root())
            return refuse_change("network");
        struct net_fw_network n;
        if (copy_from_user(&n, (const void *)a1, sizeof n) < 0)
            return -EFAULT;
        return firewall_network_set(&n, true);
    }
    case NET_FW_ARP_PIN_SET:
        return arp_pin_set_syscall(a1);
    case NET_FW_ARP_PINS: {
        /* Where this machine has been and which machines it trusts there
         * are private, as the Home networks are: root and the person
         * logged in; the MACs root's only. */
        if (!caller_sees_names())
            return -EPERM;
        uint64_t max = a2 > NET_ARP_PINS_MAX ? NET_ARP_PINS_MAX : a2;
        if (max > 0 && !user_range_ok(a1, max * sizeof(struct net_arp_pin)))
            return -EFAULT;
        struct net_arp_pin list[NET_ARP_PINS_MAX];
        size_t total = arppin_list(list, max);
        size_t n = total < max ? total : (size_t)max;
        if (!caller_is_root())
            for (size_t i = 0; i < n; i++) {
                memset(list[i].mac, 0, sizeof list[i].mac);
                memset(list[i].last_claimant, 0, sizeof list[i].last_claimant);
                list[i].flags |= NET_ARP_PIN_MAC_HIDDEN;
            }
        if (n > 0 && copy_to_user((void *)a1, list, n * sizeof list[0]) < 0)
            return -EFAULT;
        return (int64_t)total;
    }
    case NET_FW_NETWORKS: {
        if (!caller_sees_names())
            return -EPERM;
        uint64_t max = a2 > NET_FW_NETWORKS_MAX ? NET_FW_NETWORKS_MAX : a2;
        if (max > 0 && !user_range_ok(a1, max * sizeof(struct net_fw_network)))
            return -EFAULT;
        struct net_fw_network list[NET_FW_NETWORKS_MAX];
        size_t total = firewall_get_networks(list, max);
        size_t n = total < max ? total : (size_t)max;
        bool root = caller_is_root();
        for (size_t i = 0; i < n; i++)
            hide_network(&list[i], !root, false);
        if (n > 0 && copy_to_user((void *)a1, list, n * sizeof list[0]) < 0)
            return -EFAULT;
        return (int64_t)total;
    }
    default:
        return -EINVAL;
    }
}
