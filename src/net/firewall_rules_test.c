/*
 * firewall_rules_test.c - the firewall's rule model (G7b; firewall.h):
 * how a packet is decided, profiles, outgoing rules per app, block rules,
 * timed rules, `explain`, the record and the audit records. (The file:
 * firewall_test.c. Packets through TCP and UDP with a block rule:
 * tcp_test.c, firewall_blocked_address_*.)
 *
 *  firewall_block_rules_win_both_ways
 *      allow and block on one port; a blocked address in and out, for an
 *      app with an allow rule too; the firewall off keeps blocks
 *  firewall_index_agrees_with_every_rule
 *      256 random rules over random ports: the indexed check against a
 *      plain walk over every rule, for 4,000 random packets
 *  firewall_outgoing_index_agrees_with_every_rule
 *      K421: 256 random rules out, in and both - block and allow, about
 *      any program, five apps and three agents, peers and ports - and the
 *      outgoing check by index against a plain walk over every rule, for
 *      apps, agents and system programs, 6,000 random connects a profile
 *  firewall_profiles_follow_the_network
 *      unknown network: Public (nothing in, no pings); marked Home: Home
 *      rules and pings; a Wi-Fi network with the same name behind another
 *      gateway, or another name behind the same: Public; a gateway not
 *      known yet: Public; "the network now" marked and forgotten
 *  firewall_knows_the_real_network_by_its_gateway (with netk)
 *      QEMU's network found by the net thread (10.0.2.2 and its MAC),
 *      marked Home, back to Home after the adapter changed, forgotten
 *  firewall_outgoing_rules_per_app
 *      an app without rules, with a list, a list for Home only on a
 *      Public network, strict, a block over the list; system programs
 *      unchanged; through sock_connect, sock_sendto and NET_PING as the
 *      app (an installed app's real process: security/apps_test.c)
 *  firewall_timed_rules_end_on_the_test_clock
 *      allow and block rules for 30 minutes end at their time, counted,
 *      audited, never saved
 *  firewall_explain_says_which_rule_and_why
 *      every reason, with the deciding rule
 *  firewall_record_has_its_layout
 *      NET_FW_REPORT's header and rules: offsets, version, the counters
 *  firewall_changes_and_refusals_are_audited
 *      rule changes, options and networks as FIREWALL records; refusals
 *      of an app rate-limited; block hits summed up on the clock
 *  firewall_rule_model_limits
 *      256 rules, then -ENOSPC; agents not yet; invalid rules; the same
 *      rule twice
 */
#include "test/ktest.h"
#include "net/netk_ktest.h"
#include "net/firewall.h"
#include "net/inet.h"
#include "net/net.h"
#include "net/netlog.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "security/security.h"
#include "abi/security.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include <stddef.h>

#define WAIT_UNTIL(condition, ms) ({                                         \
    uint64_t wait_end_ = timer_uptime_ms() + (ms);                           \
    while (!(condition) && timer_uptime_ms() < wait_end_)                    \
        thread_sleep_ms(10);                                                 \
    (condition);                                                             \
})

#define X       NET_IPV4(10, 77, 0, 1)
#define Y       NET_IPV4(10, 77, 0, 2)
#define Z       NET_IPV4(10, 88, 0, 9)

/* A temporary rule from its text (never saved, no log): its id, or < 0. */
static int64_t add(const char *text)
{
    struct net_fw_rule2 r;
    if (!net_fw_rule2_parse(text, &r))
        return -EINVAL;
    return firewall_rule_add(&r, false);
}

static struct net_fw_network network(uint8_t last, const char *ssid)
{
    struct net_fw_network n;
    memset(&n, 0, sizeof n);
    n.gateway_mac[0] = 0x52;
    n.gateway_mac[1] = 0x54;
    n.gateway_mac[5] = last;
    if (ssid != NULL) {
        n.ssid_len = (uint8_t)strlen(ssid);
        memcpy(n.ssid, ssid, n.ssid_len);
        n.flags = NET_FW_NETWORK_WIRELESS;
    }
    return n;
}

static int mark(const struct net_fw_network *n, uint32_t profile)
{
    struct net_fw_network m = *n;
    m.profile = (uint8_t)profile;
    m.flags &= NET_FW_NETWORK_CURRENT;
    return firewall_network_set(&m, false);
}

/* --------------------------------------------------------- deciding -- */

KTEST(firewall_block_rules_win_both_ways)
{
    firewall_test_network(NULL);
    int64_t allow = add("allow in tcp 7400 profile all");
    KCHECK(allow > 0);
    KCHECK(firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, X, 7400));
    int64_t block = add("block in tcp 7400 from 10.77.0.1");
    KCHECK(block > 0);
    KCHECK(!firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, X, 7400));     /* block wins */
    KCHECK(firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, Y, 7400));
    KCHECK(!firewall_peer_blocked(FIREWALL_ADAPTER_UNKNOWN, X));          /* a port's block: replies pass */

    /* A blocked address: nothing in, nothing out, replies stopped - for
     * an app with a rule that allows it too. */
    int64_t list = add("allow out tcp 443 to 10.88.0.0/16 app fwtest");
    int64_t wall = add("block both with 10.88.0.9");
    KCHECK(list > 0 && wall > 0);
    int64_t in_z = add("allow in tcp 7401 from 10.88.0.0/16 profile all");
    KCHECK(in_z > 0);
    KCHECK(!firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, Z, 7401));
    KCHECK(firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, NET_IPV4(10, 88, 0, 10), 7401));
    KCHECK(firewall_peer_blocked(FIREWALL_ADAPTER_UNKNOWN, Z));
    KCHECK(!firewall_peer_blocked(FIREWALL_ADAPTER_UNKNOWN, NET_IPV4(10, 88, 0, 10)));
    KCHECK(!firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, Z, 443, "fwtest"));
    KCHECK(firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, NET_IPV4(10, 88, 1, 1), 443, "fwtest"));
    KCHECK(!firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, Z, 80, NULL));      /* system too */
    KCHECK(!firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_UDP, Z, 53, NULL));
    KCHECK(!firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_ICMP, Z, 0, NULL));
    KCHECK(!firewall_allows_ping(FIREWALL_ADAPTER_UNKNOWN, Z));

    /* Off: everything in but what a block rule names. */
    KCHECK_EQ(firewall_set(NET_FW_OPT_ENABLED, false, false), 0);
    KCHECK(firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_UDP, Y, 9));
    KCHECK(!firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, X, 7400));
    KCHECK(!firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_UDP, Z, 9));
    KCHECK(firewall_peer_blocked(FIREWALL_ADAPTER_UNKNOWN, Z));
    KCHECK_EQ(firewall_set(NET_FW_OPT_ENABLED, true, false), 0);

    /* The hits are counted on the deciding rules. */
    struct net_fw_rule2 *rules = kcalloc(NET_FW_RULES2_MAX, sizeof *rules);
    KCHECK(rules != NULL);
    size_t n = firewall_get_rules2(rules, NET_FW_RULES2_MAX);
    uint64_t block_hits = 0, wall_hits = 0, allow_hits = 0, last = 0;
    for (size_t i = 0; i < n && i < NET_FW_RULES2_MAX; i++) {
        if (rules[i].id == (uint32_t)block)
            block_hits = rules[i].hits;
        if (rules[i].id == (uint32_t)wall) {
            wall_hits = rules[i].hits;
            last = rules[i].last_used_ms;
        }
        if (rules[i].id == (uint32_t)allow)
            allow_hits = rules[i].hits;
    }
    kfree(rules);
    KCHECK_EQ(block_hits, 2);
    KCHECK(wall_hits >= 4);
    KCHECK(last != 0);
    KCHECK_EQ(allow_hits, 2);
    KCHECK_EQ(firewall_rule_remove((uint32_t)wall), 0);
    KCHECK(!firewall_peer_blocked(FIREWALL_ADAPTER_UNKNOWN, Z));
    KCHECK(firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, Z, 7401));
    KCHECK_EQ(firewall_rule_remove((uint32_t)in_z), 0);
    KCHECK_EQ(firewall_rule_remove((uint32_t)list), 0);
    KCHECK_EQ(firewall_rule_remove((uint32_t)block), 0);
    KCHECK_EQ(firewall_rule_remove((uint32_t)allow), 0);
    KCHECK_EQ(firewall_rule_remove((uint32_t)allow), -ENOENT);
}

/* A plain walk over every rule: what the index must agree with. */
static bool reference_allows(const struct net_fw_rule2 *rules, size_t n, uint8_t protocol,
                             uint32_t source, uint16_t port, uint32_t profile)
{
    bool allowed = false;
    for (size_t i = 0; i < n; i++) {
        const struct net_fw_rule2 *r = &rules[i];
        uint32_t mask = r->prefix == 0 ? 0 : r->prefix == 32 ? 0xFFFFFFFFu
                                                             : ~(0xFFFFFFFFu >> r->prefix);
        if (r->direction == NET_FW_OUT || !(r->profiles & profile) ||
            r->subject_kind != NET_FW_SUBJECT_ANY ||
            (r->protocol != NET_FW_PROTO_ANY &&
             (r->protocol != protocol || port < r->port_first || port > r->port_last)) ||
            (source & mask) != r->peer)
            continue;
        if (r->action == NET_FW_BLOCK)
            return false;
        allowed = true;
    }
    return allowed;
}

KTEST(firewall_index_agrees_with_every_rule)
{
    firewall_test_network(NULL);
    struct net_fw_rule2 *rules = kcalloc(NET_FW_RULES2_MAX, sizeof *rules);
    KCHECK(rules != NULL);
    KCHECK_EQ(firewall_get_rules2(rules, NET_FW_RULES2_MAX), 0);    /* none to start */
    uint64_t seed = 0x9E3779B97F4A7C15ull;
#define NEXT() (seed = seed * 6364136223846793005ull + 1442695040888963407ull, \
                (uint32_t)(seed >> 33))
    size_t added = 0;
    while (added < NET_FW_RULES2_MAX) {
        struct net_fw_rule2 r;
        memset(&r, 0, sizeof r);
        r.action = NEXT() % 4 == 0 ? NET_FW_BLOCK : NET_FW_ALLOW;
        r.direction = r.action == NET_FW_BLOCK && NEXT() % 2 ? NET_FW_BOTH : NET_FW_IN;
        uint32_t kind = NEXT() % 10;
        r.protocol = kind == 0 ? NET_FW_PROTO_ANY : kind % 2 ? NET_FW_PROTO_TCP
                                                             : NET_FW_PROTO_UDP;
        if (r.protocol != NET_FW_PROTO_ANY) {
            r.port_first = (uint16_t)(1 + NEXT() % 2000);
            r.port_last = (uint16_t)(r.port_first + (NEXT() % 5 == 0 ? NEXT() % 300 : 0));
        }
        r.prefix = (uint8_t)(NEXT() % 3 == 0 ? 0 : 24 + NEXT() % 9);
        r.peer = NET_IPV4(10, 66, NEXT() % 4, NEXT() % 256) &
                 (r.prefix == 0 ? 0 : r.prefix == 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> r.prefix));
        r.profiles = (uint8_t)(1 + NEXT() % 3);
        if (r.prefix == 0 && r.action == NET_FW_BLOCK && r.protocol == NET_FW_PROTO_ANY)
            continue;                           /* would block everything */
        if (firewall_rule_add(&r, false) > 0)
            rules[added++] = r;
    }
    bool same = true;
    for (uint32_t profile = NET_FW_PROFILE_HOME; profile <= NET_FW_PROFILE_PUBLIC; profile++) {
        struct net_fw_network n = network(0x10, NULL);
        firewall_test_network(&n);
        KCHECK_EQ(mark(&n, profile), profile == NET_FW_PROFILE_HOME ? 0 : -ENOENT);
        KCHECK_EQ(firewall_profile(), profile);
        for (int i = 0; i < 2000 && same; i++) {
            uint8_t protocol = NEXT() % 2 ? NET_FW_PROTO_TCP : NET_FW_PROTO_UDP;
            uint32_t source = NET_IPV4(10, 66, NEXT() % 4, NEXT() % 256);
            uint16_t port = (uint16_t)(1 + NEXT() % 2400);
            bool want = reference_allows(rules, added, protocol, source, port, profile);
            bool got = firewall_allows(FIREWALL_ADAPTER_UNKNOWN, protocol, source, port);
            if (want != got) {
                kprintf("\n      %s %u.%u.%u.%u port %u (profile %u): index %d, walk %d",
                        protocol == NET_FW_PROTO_TCP ? "tcp" : "udp", source >> 24,
                        (source >> 16) & 255, (source >> 8) & 255, source & 255, port, profile,
                        got, want);
                same = false;
            }
        }
        KCHECK_EQ(mark(&n, NET_FW_PROFILE_PUBLIC), profile == NET_FW_PROFILE_HOME ? 0 : -ENOENT);
    }
#undef NEXT
    firewall_test_network(NULL);
    size_t n = firewall_get_rules2(rules, NET_FW_RULES2_MAX);
    for (size_t i = 0; i < n && i < NET_FW_RULES2_MAX; i++)
        firewall_rule_remove(rules[i].id);
    kfree(rules);
    KCHECK(same);
    KCHECK_EQ(added, NET_FW_RULES2_MAX);
}

/* What goes out, by a plain walk over every rule (firewall.h, "out"):
 * what the outgoing index must agree with (K421). `app` or `agent` or
 * neither (a system program); strict off; no timed rules. */
static bool reference_out(const struct net_fw_rule2 *rules, size_t n, uint8_t protocol,
                          uint32_t destination, uint16_t port, const char *app,
                          const char *agent, uint32_t profile)
{
    bool listed = false, allowed = false;
    for (size_t i = 0; i < n; i++) {
        const struct net_fw_rule2 *r = &rules[i];
        if (r->direction == NET_FW_IN)
            continue;
        uint32_t mask = r->prefix == 0 ? 0 : r->prefix == 32 ? 0xFFFFFFFFu
                                                             : ~(0xFFFFFFFFu >> r->prefix);
        bool about_app = r->subject_kind == NET_FW_SUBJECT_APP && app != NULL &&
                         strcmp(r->subject, app) == 0;
        bool about_agent = r->subject_kind == NET_FW_SUBJECT_AGENT && agent != NULL &&
                           strcmp(r->subject, agent) == 0;
        bool holds = (r->profiles & profile) && (destination & mask) == r->peer &&
                     (r->protocol == NET_FW_PROTO_ANY ||
                      (r->protocol == protocol && port >= r->port_first &&
                       port <= r->port_last));
        if (r->action == NET_FW_BLOCK) {
            if (holds && (r->subject_kind == NET_FW_SUBJECT_ANY || about_app || about_agent))
                return false;
            continue;
        }
        if (agent != NULL) {
            allowed = allowed || (about_agent && holds);
        } else if (about_app) {
            listed = true;
            allowed = allowed || holds;
        }
    }
    if (agent != NULL)
        return allowed;                 /* only root's rules about it */
    if (app == NULL || !listed)
        return true;                    /* a system program; no list (not strict) */
    return allowed;
}

KTEST(firewall_outgoing_index_agrees_with_every_rule)
{
    static const char *const apps[] = { "ktix-a0", "ktix-a1", "ktix-a2", "ktix-a3", "ktix-a4" };
    static const char *const agents[] = { "ktix-g0", "ktix-g1", "ktix-g2" };
    firewall_test_network(NULL);
    struct net_fw_rule2 *rules = kcalloc(NET_FW_RULES2_MAX, sizeof *rules);
    KCHECK(rules != NULL);
    if (rules == NULL)
        return;
    KCHECK_EQ(firewall_get_rules2(rules, NET_FW_RULES2_MAX), 0);    /* none to start */
    uint64_t seed = 0xD1B54A32D192ED03ull;
#define NEXT() (seed = seed * 6364136223846793005ull + 1442695040888963407ull, \
                (uint32_t)(seed >> 33))
    size_t added = 0, refused = 0;
    while (added < NET_FW_RULES2_MAX && refused < 4 * NET_FW_RULES2_MAX) {
        struct net_fw_rule2 r;
        memset(&r, 0, sizeof r);
        r.action = NEXT() % 3 == 0 ? NET_FW_BLOCK : NET_FW_ALLOW;
        uint32_t who = NEXT() % 10;
        if (who < 4) {
            r.subject_kind = NET_FW_SUBJECT_ANY;
            uint32_t d = NEXT() % 3;
            r.direction = d == 0 ? NET_FW_IN : d == 1 ? NET_FW_OUT : NET_FW_BOTH;
        } else {
            r.subject_kind = who < 8 ? NET_FW_SUBJECT_APP : NET_FW_SUBJECT_AGENT;
            const char *name = who < 8 ? apps[NEXT() % 5] : agents[NEXT() % 3];
            memcpy(r.subject, name, strlen(name) + 1);
            r.direction = NET_FW_OUT;
        }
        uint32_t kind = NEXT() % 6;
        r.protocol = kind == 0 ? NET_FW_PROTO_ANY : kind % 2 ? NET_FW_PROTO_TCP
                                                             : NET_FW_PROTO_UDP;
        if (r.protocol != NET_FW_PROTO_ANY) {
            r.port_first = (uint16_t)(1 + NEXT() % 600);
            r.port_last = (uint16_t)(r.port_first + (NEXT() % 4 == 0 ? NEXT() % 100 : 0));
        }
        r.prefix = (uint8_t)(NEXT() % 3 == 0 ? 0 : 24 + NEXT() % 9);
        r.peer = NET_IPV4(10, 67, NEXT() % 4, NEXT() % 256) &
                 (r.prefix == 0 ? 0 : r.prefix == 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> r.prefix));
        r.profiles = (uint8_t)(1 + NEXT() % 3);
        if (r.prefix == 0 && r.action == NET_FW_BLOCK && r.protocol == NET_FW_PROTO_ANY) {
            refused++;
            continue;                           /* would block everything */
        }
        if (firewall_rule_add(&r, false) > 0)
            rules[added++] = r;
        else
            refused++;
    }
    bool same = true;
    size_t asked = 0, denied = 0;
    for (uint32_t profile = NET_FW_PROFILE_HOME; profile <= NET_FW_PROFILE_PUBLIC; profile++) {
        struct net_fw_network n = network(0x11, NULL);
        firewall_test_network(&n);
        KCHECK_EQ(mark(&n, profile), profile == NET_FW_PROFILE_HOME ? 0 : -ENOENT);
        KCHECK_EQ(firewall_profile(), profile);
        for (int i = 0; i < 6000 && same; i++) {
            uint8_t protocol = NEXT() % 2 ? NET_FW_PROTO_TCP : NET_FW_PROTO_UDP;
            uint32_t destination = NET_IPV4(10, 67, NEXT() % 4, NEXT() % 256);
            uint16_t port = (uint16_t)(1 + NEXT() % 720);
            uint32_t who = NEXT() % 9;
            const char *app = who < 5 ? apps[who] : NULL;
            const char *agent = who >= 5 && who < 8 ? agents[who - 5] : NULL;
            bool want = reference_out(rules, added, protocol, destination, port, app, agent,
                                      profile);
            bool got = agent != NULL
                     ? firewall_agent_allowed(FIREWALL_ADAPTER_UNKNOWN, agent, protocol, destination, port)
                     : firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, protocol, destination, port, app);
            asked++;
            denied += !got;
            if (want != got) {
                kprintf("\n      %s %u.%u.%u.%u port %u for %s (profile %u): index %d, walk %d",
                        protocol == NET_FW_PROTO_TCP ? "tcp" : "udp", destination >> 24,
                        (destination >> 16) & 255, (destination >> 8) & 255,
                        destination & 255, port,
                        app != NULL ? app : agent != NULL ? agent : "a system program",
                        profile, got, want);
                same = false;
            }
        }
        KCHECK_EQ(mark(&n, NET_FW_PROFILE_PUBLIC), profile == NET_FW_PROFILE_HOME ? 0 : -ENOENT);
    }
#undef NEXT
    firewall_test_network(NULL);
    size_t n = firewall_get_rules2(rules, NET_FW_RULES2_MAX);
    for (size_t i = 0; i < n && i < NET_FW_RULES2_MAX; i++)
        firewall_rule_remove(rules[i].id);
    kfree(rules);
    KCHECK(same);
    KCHECK_EQ(added, NET_FW_RULES2_MAX);
    /* Both answers were asked for, often (not a table that allows all). */
    KCHECK(denied > asked / 20 && denied < asked - asked / 20);
}

/* ---------------------------------------------------------- profiles -- */

KTEST(firewall_profiles_follow_the_network)
{
    struct net_fw_network home = network(1, NULL);
    firewall_test_network(&home);
    KCHECK_EQ(firewall_profile(), NET_FW_PROFILE_PUBLIC);         /* unknown */
    int64_t home_rule = add("allow in tcp 7410");                 /* Home only */
    int64_t public_rule = add("allow in tcp 7411 profile public");
    KCHECK(home_rule > 0 && public_rule > 0);
    KCHECK_EQ(firewall_set(NET_FW_OPT_PING, true, false), 0);
    KCHECK(!firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, X, 7410));
    KCHECK(firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, X, 7411));
    KCHECK(!firewall_allows_ping(FIREWALL_ADAPTER_UNKNOWN, X));           /* Public: never */

    KCHECK_EQ(mark(&home, NET_FW_PROFILE_HOME), 0);
    KCHECK_EQ(mark(&home, NET_FW_PROFILE_HOME), -EEXIST);
    KCHECK_EQ(firewall_profile(), NET_FW_PROFILE_HOME);
    KCHECK(firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, X, 7410));
    KCHECK(!firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, X, 7411));
    KCHECK(firewall_allows_ping(FIREWALL_ADAPTER_UNKNOWN, X));
    KCHECK_EQ(firewall_set(NET_FW_OPT_PING, false, false), 0);
    KCHECK(!firewall_allows_ping(FIREWALL_ADAPTER_UNKNOWN, X));
    struct net_fw_report report;
    firewall_get_report(&report);
    KCHECK_EQ(report.profile, NET_FW_PROFILE_HOME);
    KCHECK_EQ(report.networks_known, 1);
    KCHECK_EQ(memcmp(report.network.gateway_mac, home.gateway_mac, 6), 0);
    uint64_t changes = report.profile_changes;

    /* Another network: Public, whatever is Home elsewhere. */
    struct net_fw_network cafe = network(2, "Cafe");
    firewall_test_network(&cafe);
    KCHECK_EQ(firewall_profile(), NET_FW_PROFILE_PUBLIC);
    KCHECK_EQ(mark(&cafe, NET_FW_PROFILE_HOME), 0);
    KCHECK_EQ(firewall_profile(), NET_FW_PROFILE_HOME);
    /* The same name behind another gateway (someone's own access point
     * called "Cafe"), and another name behind the same gateway: Public. */
    struct net_fw_network twin = network(3, "Cafe");
    firewall_test_network(&twin);
    KCHECK_EQ(firewall_profile(), NET_FW_PROFILE_PUBLIC);
    struct net_fw_network renamed = network(2, "Cafe2");
    firewall_test_network(&renamed);
    KCHECK_EQ(firewall_profile(), NET_FW_PROFILE_PUBLIC);
    /* A gateway whose MAC isn't learned yet: Public, and "the network
     * now" can't be marked. */
    struct net_fw_network unknown = home;
    unknown.flags |= NET_FW_NETWORK_UNKNOWN;
    firewall_test_network(&unknown);
    KCHECK_EQ(firewall_profile(), NET_FW_PROFILE_PUBLIC);
    struct net_fw_network now = { .flags = NET_FW_NETWORK_CURRENT,
                                  .profile = NET_FW_PROFILE_HOME };
    KCHECK_EQ(firewall_network_set(&now, false), -ENOENT);
    /* "The network now", marked and forgotten. */
    struct net_fw_network other = network(4, NULL);
    firewall_test_network(&other);
    KCHECK_EQ(firewall_network_set(&now, false), 0);
    KCHECK_EQ(firewall_profile(), NET_FW_PROFILE_HOME);
    now.profile = NET_FW_PROFILE_PUBLIC;
    KCHECK_EQ(firewall_network_set(&now, false), 0);
    KCHECK_EQ(firewall_profile(), NET_FW_PROFILE_PUBLIC);
    KCHECK_EQ(firewall_network_set(&now, false), -ENOENT);
    firewall_get_report(&report);
    KCHECK(report.profile_changes >= changes + 4);
    /* Bad requests. */
    struct net_fw_network bad = network(5, NULL);
    bad.profile = 7;
    KCHECK_EQ(firewall_network_set(&bad, false), -EINVAL);
    struct net_fw_network zero = { .profile = NET_FW_PROFILE_HOME };
    KCHECK_EQ(firewall_network_set(&zero, false), -EINVAL);

    KCHECK_EQ(mark(&home, NET_FW_PROFILE_PUBLIC), 0);
    KCHECK_EQ(mark(&cafe, NET_FW_PROFILE_PUBLIC), 0);
    KCHECK_EQ(firewall_get_networks(NULL, 0), 0);
    firewall_test_network(NULL);
    KCHECK_EQ(firewall_rule_remove((uint32_t)home_rule), 0);
    KCHECK_EQ(firewall_rule_remove((uint32_t)public_rule), 0);
}

static struct netdev *e1000(void)
{
    for (size_t i = 0; i < netdev_count(); i++)
        if (strcmp(netdev_at(i)->driver, "e1000") == 0)
            return netdev_at(i);
    return NULL;
}

static bool network_known(struct net_fw_report *r)
{
    firewall_get_report(r);
    return r->networks_up > 0 && !(r->flags & NET_FW_NETWORK_PENDING) &&
           !(r->network.flags & NET_FW_NETWORK_UNKNOWN);
}

KTEST_WITH_NETK(firewall_knows_the_real_network_by_its_gateway)
{
    firewall_test_network(NULL);
    struct netdev *dev = e1000();
    if (dev == NULL) {
        kprintf("(skipped - no e1000) ");
        return;
    }
    KCHECK(WAIT_UNTIL(dev->ip.address != 0, 15000));
    /* The net thread looks, asks ARP for the gateway and looks again. */
    struct net_fw_report report;
    KCHECK(WAIT_UNTIL(network_known(&report), 5000));
    KCHECK_EQ(report.network.gateway, NET_IPV4(10, 0, 2, 2));
    KCHECK_EQ(report.network.ssid_len, 0);
    bool mac = false;
    for (int i = 0; i < 6; i++)
        mac |= report.network.gateway_mac[i] != 0;
    KCHECK(mac);
    KCHECK_EQ(report.profile, NET_FW_PROFILE_PUBLIC);
    struct net_fw_network now = { .flags = NET_FW_NETWORK_CURRENT,
                                  .profile = NET_FW_PROFILE_HOME };
    KCHECK_EQ(firewall_network_set(&now, false), 0);
    KCHECK_EQ(firewall_profile(), NET_FW_PROFILE_HOME);
    /* The adapter changes (as at a DHCP renewal or a new network): looked
     * at again, and still Home. */
    uint64_t looked = report.profile_changes;
    netdev_changed();
    KCHECK(WAIT_UNTIL(network_known(&report) && firewall_profile() == NET_FW_PROFILE_HOME,
                      5000));
    KCHECK(report.profile_changes >= looked);
    now.profile = NET_FW_PROFILE_PUBLIC;
    KCHECK_EQ(firewall_network_set(&now, false), 0);
    KCHECK_EQ(firewall_profile(), NET_FW_PROFILE_PUBLIC);
}

/* ---------------------------------------------------------- outgoing -- */

/* Make the test count as the app `app`: its process carries the name,
 * or - a kernel thread has none - the firewall's test hook does. NULL:
 * back to what it was. */
static char saved_app[33];
static void as_app(const char *app)
{
    struct process *p = process_current();
    if (p == NULL) {
        firewall_test_app(app);
    } else if (app != NULL) {
        strlcpy(saved_app, p->net_app, sizeof saved_app);
        strlcpy(p->net_app, app, sizeof p->net_app);
    } else {
        strlcpy(p->net_app, saved_app, sizeof p->net_app);
    }
}

KTEST(firewall_outgoing_rules_per_app)
{
    firewall_test_network(NULL);                /* Public */
    const uint32_t mail = NET_IPV4(10, 1, 2, 3), other_net = NET_IPV4(10, 2, 0, 1);
    /* No rules: as G7 - every app, every system program. */
    KCHECK(firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, mail, 443, "fwtest"));
    KCHECK(firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, mail, 443, NULL));
    /* A list for fwtest. */
    int64_t list = add("allow out tcp 443 to 10.1.0.0/16 app fwtest");
    int64_t home_only = add("allow out udp 53 app fwtest profile home");
    KCHECK(list > 0 && home_only > 0);
    KCHECK(firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, mail, 443, "fwtest"));
    KCHECK(!firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, mail, 80, "fwtest"));
    KCHECK(!firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, other_net, 443, "fwtest"));
    KCHECK(!firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_UDP, mail, 53, "fwtest"));  /* Home only */
    KCHECK(!firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_ICMP, mail, 0, "fwtest"));
    KCHECK(firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, other_net, 80, "other"));
    KCHECK(firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, other_net, 80, NULL));
    /* On a Home network its DNS rule holds too. */
    struct net_fw_network home = network(9, NULL);
    firewall_test_network(&home);
    KCHECK_EQ(mark(&home, NET_FW_PROFILE_HOME), 0);
    KCHECK(firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_UDP, mail, 53, "fwtest"));
    KCHECK_EQ(mark(&home, NET_FW_PROFILE_PUBLIC), 0);
    firewall_test_network(NULL);
    /* Strict: an app needs a rule; system programs don't. */
    KCHECK_EQ(firewall_set(NET_FW_OPT_STRICT, true, false), 0);
    KCHECK(!firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, other_net, 80, "other"));
    KCHECK(firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, other_net, 80, NULL));
    KCHECK(firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, mail, 443, "fwtest"));
    KCHECK_EQ(firewall_set(NET_FW_OPT_STRICT, false, false), 0);
    /* A block over the list. */
    int64_t block = add("block out tcp 443 to 10.1.2.3 app fwtest");
    KCHECK(block > 0);
    KCHECK(!firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, mail, 443, "fwtest"));
    KCHECK(firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, NET_IPV4(10, 1, 2, 4), 443, "fwtest"));
    KCHECK(firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, mail, 443, "other"));   /* fwtest's only */

    /* Through the socket calls, as a program of the app would. */
    as_app("fwtest");
    struct net_fw_report before, after;
    firewall_get_report(&before);
    uint64_t seq = security_events_last();
    struct sock *s;
    int err = sock_create(SOCKET_DATAGRAM, &s);
    int refused_connect = -1, loop_connect = -1;
    long refused_send = -1, refused_ping = 0;
    int64_t loop = -1;
    if (err == 0) {
        refused_connect = sock_connect(s, other_net, 9);
        refused_send = sock_sendto(s, "x", 1, mail, 53);
        loop = add("allow out udp 9 to 127.0.0.1 app fwtest");
        loop_connect = sock_connect(s, INET_LOOPBACK, 9);
        sock_close(s);
        struct net_ping_result pr;
        refused_ping = net_ping(other_net, 0, &pr);
    }
    as_app(NULL);
    firewall_get_report(&after);
    struct security_event *events = kcalloc(16, sizeof *events);
    size_t n = events != NULL ? security_events_copy(events, 16, seq) : 0;
    bool recorded = false;
    for (size_t i = 0; i < n; i++)
        recorded |= events[i].kind == SECURITY_EVENT_FIREWALL_REFUSED &&
                    strstr(events[i].detail, "app fwtest") != NULL;
    kfree(events);
    KCHECK_EQ(err, 0);
    KCHECK_EQ(refused_connect, -EACCES);
    KCHECK_EQ(refused_send, -EACCES);
    KCHECK(loop > 0);
    KCHECK_EQ(loop_connect, 0);
    KCHECK_EQ(refused_ping, -EACCES);
    KCHECK(after.app_refused >= before.app_refused + 3);
    KCHECK(recorded);
    if (loop > 0)
        KCHECK_EQ(firewall_rule_remove((uint32_t)loop), 0);
    KCHECK_EQ(firewall_rule_remove((uint32_t)block), 0);
    KCHECK_EQ(firewall_rule_remove((uint32_t)home_only), 0);
    KCHECK_EQ(firewall_rule_remove((uint32_t)list), 0);
    /* No rules left: no lock, no cost, everything allowed again. */
    KCHECK_EQ(firewall_outgoing(FIREWALL_TCP, other_net, 80, true), 0);
}

/* K423: "may the network reach this port?" is answered for the asking
 * socket's app (SOCKET_OPT_FIREWALL) or the calling program's
 * (NET_FW_CHECK): a rule about another app lets nobody in to it. */
KTEST(firewall_check_answers_for_the_asking_app)
{
    firewall_test_network(NULL);                /* Public */
    const uint16_t port = 47123;
    KCHECK_EQ(firewall_check(FIREWALL_TCP, port, "fwtest"), NET_FW_CHECK_BLOCKED);
    int64_t mine = add("allow in tcp 47123 app fwtest profile all");
    KCHECK(mine > 0);
    int fw_mine = firewall_check(FIREWALL_TCP, port, "fwtest");
    int fw_other = firewall_check(FIREWALL_TCP, port, "other");
    int fw_system = firewall_check(FIREWALL_TCP, port, NULL);
    int fw_empty = firewall_check(FIREWALL_TCP, port, "");
    int64_t others = add("allow in tcp 47123 from 10.77.0.0/16 app other profile all");
    int fw_other_some = others > 0 ? firewall_check(FIREWALL_TCP, port, "other") : -1;
    int fw_mine_still = firewall_check(FIREWALL_TCP, port, "fwtest");
    int64_t block = add("block in tcp 47123 app fwtest profile all");
    int fw_mine_blocked = block > 0 ? firewall_check(FIREWALL_TCP, port, "fwtest") : -1;
    int fw_other_after = firewall_check(FIREWALL_TCP, port, "other");
    /* The system call: the caller's own app. */
    as_app("other");
    int call_other = firewall_check_caller(FIREWALL_TCP, port);
    as_app(NULL);
    as_app("fwtest");
    int call_mine = firewall_check_caller(FIREWALL_TCP, port);
    as_app(NULL);
    /* The socket option: the socket's app, whoever asks. */
    struct sock *s = NULL;
    int64_t opt = -1;
    if (sock_create(SOCKET_STREAM, &s) == 0) {
        netlog_test_tag(s, "other");
        if (sock_bind(s, 0, port) == 0)
            opt = sock_getopt(s, SOCKET_OPT_FIREWALL);
        sock_close(s);
    }
    if (block > 0)
        KCHECK_EQ(firewall_rule_remove((uint32_t)block), 0);
    if (others > 0)
        KCHECK_EQ(firewall_rule_remove((uint32_t)others), 0);
    KCHECK_EQ(firewall_rule_remove((uint32_t)mine), 0);
    KCHECK_EQ(fw_mine, NET_FW_CHECK_ALLOWED);
    KCHECK_EQ(fw_other, NET_FW_CHECK_BLOCKED);         /* was SOME before K423 */
    KCHECK_EQ(fw_system, NET_FW_CHECK_BLOCKED);
    KCHECK_EQ(fw_empty, NET_FW_CHECK_BLOCKED);
    KCHECK(others > 0 && block > 0);
    KCHECK_EQ(fw_other_some, NET_FW_CHECK_SOME);
    KCHECK_EQ(fw_mine_still, NET_FW_CHECK_ALLOWED);    /* other's rule isn't fwtest's */
    KCHECK_EQ(fw_mine_blocked, NET_FW_CHECK_BLOCKED);
    KCHECK_EQ(fw_other_after, NET_FW_CHECK_SOME);      /* fwtest's block isn't other's */
    KCHECK_EQ(call_other, NET_FW_CHECK_SOME);
    KCHECK_EQ(call_mine, NET_FW_CHECK_BLOCKED);
    KCHECK_EQ(opt, NET_FW_CHECK_SOME);
    KCHECK_EQ(firewall_check(FIREWALL_TCP, port, "fwtest"), NET_FW_CHECK_BLOCKED);
}

/* ------------------------------------------------------------- timed -- */

KTEST(firewall_timed_rules_end_on_the_test_clock)
{
    firewall_test_network(NULL);
    firewall_test_clock_start();
    struct net_fw_report before;
    firewall_get_report(&before);
    struct net_fw_status status;
    firewall_get_status(&status);
    bool unsaved_before = (status.flags & NET_FW_UNSAVED) != 0;
    int64_t allow = add("allow in tcp 7420 profile all for 30m");
    int64_t block = add("block both with 10.77.0.2 for 1h");
    /* A timed rule root makes is never saved, but logged and audited. */
    struct net_fw_rule2 r;
    KCHECK(net_fw_rule2_parse("allow in udp 7421 profile all for 10m", &r));
    int64_t kept = firewall_rule_add(&r, true);
    KCHECK(allow > 0 && block > 0 && kept > 0);
    firewall_get_status(&status);
    KCHECK_EQ((status.flags & NET_FW_UNSAVED) != 0, unsaved_before);
    KCHECK(firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, X, 7420));
    KCHECK(firewall_peer_blocked(FIREWALL_ADAPTER_UNKNOWN, Y));
    KCHECK(firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_UDP, X, 7421));

    firewall_test_clock_advance(10 * 60 * 1000 + 1);
    KCHECK(!firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_UDP, X, 7421));
    KCHECK(firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, X, 7420));
    firewall_test_clock_advance(19 * 60 * 1000);
    KCHECK(firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, X, 7420));               /* 29 min */
    firewall_test_clock_advance(60 * 1000);
    KCHECK(!firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, X, 7420));              /* 30 min */
    KCHECK(firewall_peer_blocked(FIREWALL_ADAPTER_UNKNOWN, Y));
    firewall_test_clock_advance(30 * 60 * 1000);
    KCHECK(!firewall_peer_blocked(FIREWALL_ADAPTER_UNKNOWN, Y));                            /* the hour */
    struct net_fw_report after;
    firewall_get_report(&after);
    KCHECK_EQ(after.rules_ended, before.rules_ended + 3);
    KCHECK_EQ(after.rule_count, before.rule_count);
    KCHECK_EQ(firewall_rule_remove((uint32_t)allow), -ENOENT);    /* gone */
    KCHECK_EQ(firewall_rule_remove((uint32_t)kept), -ENOENT);
    firewall_test_clock_stop();
}

/* ----------------------------------------------------------- explain -- */

static void ask(struct net_fw_explain *e, uint8_t direction, uint8_t protocol, uint32_t peer,
                uint16_t port, const char *app, uint32_t flags)
{
    memset(e, 0, sizeof *e);
    e->direction = direction;
    e->protocol = protocol;
    e->peer = peer;
    e->port = port;
    e->flags = flags;
    if (app != NULL)
        strlcpy(e->app, app, sizeof e->app);
}

static bool says(const struct net_fw_explain *e, uint32_t verdict, uint32_t reason,
                 uint32_t rule)
{
    bool ok = e->verdict == verdict && e->reason == reason && e->rule_id == rule &&
              e->rule.id == rule && e->text[0] != '\0';
    if (rule != 0) {
        char want[16];
        ksnprintf(want, sizeof want, "rule #%u", rule);
        ok &= strstr(e->text, want) != NULL;
    }
    if (!ok)
        kprintf("\n      got %u/%u rule %u: %s", e->verdict, e->reason, e->rule_id, e->text);
    return ok;
}

KTEST(firewall_explain_says_which_rule_and_why)
{
    firewall_test_network(NULL);
    struct net_fw_explain *e = kmalloc(sizeof *e);
    KCHECK(e != NULL);
    int64_t allow = add("allow in tcp 7430 from 10.77.0.0/24 profile all");
    int64_t wall = add("block both with 10.88.0.9");
    int64_t list = add("allow out tcp 443 app fwtest");
    KCHECK(allow > 0 && wall > 0 && list > 0);
    ask(e, NET_FW_IN, NET_FW_PROTO_TCP, X, 7430, NULL, 0);
    KCHECK_EQ(firewall_explain(e), 0);
    KCHECK(says(e, NET_FW_VERDICT_ALLOW, NET_FW_REASON_ALLOW_RULE, (uint32_t)allow));
    KCHECK_EQ(e->profile, NET_FW_PROFILE_PUBLIC);
    ask(e, NET_FW_IN, NET_FW_PROTO_TCP, X, 7431, NULL, 0);
    KCHECK_EQ(firewall_explain(e), 0);
    KCHECK(says(e, NET_FW_VERDICT_BLOCK, NET_FW_REASON_DEFAULT_IN, 0));
    KCHECK(strstr(e->text, "firewall allow in tcp 7431 profile public") != NULL);
    ask(e, NET_FW_IN, NET_FW_PROTO_UDP, Z, 53, NULL, NET_FW_EXPLAIN_REPLY);
    KCHECK_EQ(firewall_explain(e), 0);
    KCHECK(says(e, NET_FW_VERDICT_BLOCK, NET_FW_REASON_BLOCK_RULE, (uint32_t)wall));
    ask(e, NET_FW_IN, NET_FW_PROTO_UDP, Y, 53, NULL, NET_FW_EXPLAIN_REPLY);
    KCHECK_EQ(firewall_explain(e), 0);
    KCHECK(says(e, NET_FW_VERDICT_ALLOW, NET_FW_REASON_REPLY, 0));
    ask(e, NET_FW_IN, NET_FW_PROTO_ICMP, Y, 0, NULL, 0);
    KCHECK_EQ(firewall_explain(e), 0);
    KCHECK(says(e, NET_FW_VERDICT_BLOCK, NET_FW_REASON_PING_PUBLIC, 0));
    struct net_fw_network home = network(11, NULL);
    firewall_test_network(&home);
    KCHECK_EQ(mark(&home, NET_FW_PROFILE_HOME), 0);
    KCHECK_EQ(firewall_explain(e), 0);
    KCHECK(says(e, NET_FW_VERDICT_BLOCK, NET_FW_REASON_PING_OFF, 0));
    KCHECK_EQ(e->profile, NET_FW_PROFILE_HOME);
    KCHECK_EQ(firewall_set(NET_FW_OPT_PING, true, false), 0);
    KCHECK_EQ(firewall_explain(e), 0);
    KCHECK(says(e, NET_FW_VERDICT_ALLOW, NET_FW_REASON_PING_ON, 0));
    KCHECK_EQ(firewall_set(NET_FW_OPT_PING, false, false), 0);
    KCHECK_EQ(mark(&home, NET_FW_PROFILE_PUBLIC), 0);
    firewall_test_network(NULL);
    KCHECK_EQ(firewall_set(NET_FW_OPT_ENABLED, false, false), 0);
    ask(e, NET_FW_IN, NET_FW_PROTO_TCP, Y, 9999, NULL, 0);
    KCHECK_EQ(firewall_explain(e), 0);
    KCHECK(says(e, NET_FW_VERDICT_ALLOW, NET_FW_REASON_OFF, 0));
    KCHECK_EQ(firewall_set(NET_FW_OPT_ENABLED, true, false), 0);
    /* Out. */
    ask(e, NET_FW_OUT, NET_FW_PROTO_TCP, Y, 80, NULL, 0);
    KCHECK_EQ(firewall_explain(e), 0);
    KCHECK(says(e, NET_FW_VERDICT_ALLOW, NET_FW_REASON_SYSTEM, 0));
    ask(e, NET_FW_OUT, NET_FW_PROTO_TCP, Y, 80, "other", 0);
    KCHECK_EQ(firewall_explain(e), 0);
    KCHECK(says(e, NET_FW_VERDICT_ALLOW, NET_FW_REASON_APP_NO_RULES, 0));
    ask(e, NET_FW_OUT, NET_FW_PROTO_TCP, Y, 443, "fwtest", 0);
    KCHECK_EQ(firewall_explain(e), 0);
    KCHECK(says(e, NET_FW_VERDICT_ALLOW, NET_FW_REASON_ALLOW_RULE, (uint32_t)list));
    ask(e, NET_FW_OUT, NET_FW_PROTO_TCP, Y, 80, "fwtest", 0);
    KCHECK_EQ(firewall_explain(e), 0);
    KCHECK(says(e, NET_FW_VERDICT_BLOCK, NET_FW_REASON_APP_NOT_LISTED, 0));
    ask(e, NET_FW_OUT, NET_FW_PROTO_TCP, Z, 443, "fwtest", 0);
    KCHECK_EQ(firewall_explain(e), 0);
    KCHECK(says(e, NET_FW_VERDICT_BLOCK, NET_FW_REASON_BLOCK_RULE, (uint32_t)wall));
    KCHECK_EQ(firewall_set(NET_FW_OPT_STRICT, true, false), 0);
    ask(e, NET_FW_OUT, NET_FW_PROTO_UDP, Y, 53, "other", 0);
    KCHECK_EQ(firewall_explain(e), 0);
    KCHECK(says(e, NET_FW_VERDICT_BLOCK, NET_FW_REASON_STRICT, 0));
    KCHECK_EQ(firewall_set(NET_FW_OPT_STRICT, false, false), 0);
    /* Questions that make no sense. */
    ask(e, 3, NET_FW_PROTO_TCP, Y, 80, NULL, 0);
    KCHECK_EQ(firewall_explain(e), -EINVAL);
    ask(e, NET_FW_IN, NET_FW_PROTO_TCP, Y, 0, NULL, 0);
    KCHECK_EQ(firewall_explain(e), -EINVAL);
    ask(e, NET_FW_IN, NET_FW_PROTO_ICMP, Y, 7, NULL, 0);
    KCHECK_EQ(firewall_explain(e), -EINVAL);
    ask(e, NET_FW_OUT, NET_FW_PROTO_TCP, Y, 80, "Bad App", 0);
    KCHECK_EQ(firewall_explain(e), -EINVAL);
    ask(e, NET_FW_OUT, NET_FW_PROTO_TCP, Y, 80, NULL, NET_FW_EXPLAIN_REPLY);
    KCHECK_EQ(firewall_explain(e), -EINVAL);
    memset(e->app, 'a', sizeof e->app);         /* not terminated */
    e->flags = 0;
    KCHECK_EQ(firewall_explain(e), -EINVAL);
    kfree(e);
    KCHECK_EQ(firewall_rule_remove((uint32_t)list), 0);
    KCHECK_EQ(firewall_rule_remove((uint32_t)wall), 0);
    KCHECK_EQ(firewall_rule_remove((uint32_t)allow), 0);
}

/* ------------------------------------------------------------ record -- */

KTEST(firewall_record_has_its_layout)
{
    /* The layout is ABI: an agent built against version 1 reads these
     * places (abi/net.h). */
    KCHECK_EQ(offsetof(struct net_fw_report, version), 0);
    KCHECK_EQ(offsetof(struct net_fw_report, size), 4);
    KCHECK_EQ(offsetof(struct net_fw_report, flags), 8);
    KCHECK_EQ(offsetof(struct net_fw_report, profile), 12);
    KCHECK_EQ(offsetof(struct net_fw_report, rule_count), 16);
    KCHECK_EQ(offsetof(struct net_fw_report, rules_written), 20);
    KCHECK_EQ(offsetof(struct net_fw_report, rule_size), 24);
    KCHECK_EQ(offsetof(struct net_fw_report, rule_offset), 28);
    KCHECK_EQ(offsetof(struct net_fw_report, networks_known), 32);
    KCHECK_EQ(offsetof(struct net_fw_report, networks_up), 36);
    KCHECK_EQ(offsetof(struct net_fw_report, generation), 40);
    KCHECK_EQ(offsetof(struct net_fw_report, profile_since_ms), 48);
    KCHECK_EQ(offsetof(struct net_fw_report, profile_changes), 56);
    KCHECK_EQ(offsetof(struct net_fw_report, network), 64);
    KCHECK_EQ(offsetof(struct net_fw_report, dropped_tcp), 120);
    KCHECK_EQ(offsetof(struct net_fw_report, allowed), 144);
    KCHECK_EQ(offsetof(struct net_fw_report, blocked_in), 152);
    KCHECK_EQ(offsetof(struct net_fw_report, blocked_out), 160);
    KCHECK_EQ(offsetof(struct net_fw_report, app_refused), 168);
    KCHECK_EQ(offsetof(struct net_fw_report, rules_ended), 176);
    KCHECK_EQ(offsetof(struct net_fw_report, uptime_ms), 184);
    KCHECK_EQ(offsetof(struct net_fw_report, adapter_count), NET_FW_REPORT_SIZE_V1);
    KCHECK_EQ(offsetof(struct net_fw_report, adapters), 264);
    KCHECK_EQ(offsetof(struct net_fw_adapter_profile, network), 24);
    KCHECK_EQ(sizeof(struct net_fw_report), NET_FW_REPORT_SIZE_V2);
    KCHECK_EQ(offsetof(struct net_fw_rule2, profiles), 16);
    KCHECK_EQ(offsetof(struct net_fw_rule2, duration_s), 20);
    KCHECK_EQ(offsetof(struct net_fw_rule2, expires_ms), 24);
    KCHECK_EQ(offsetof(struct net_fw_rule2, hits), 40);
    KCHECK_EQ(offsetof(struct net_fw_rule2, last_used_ms), 48);
    KCHECK_EQ(offsetof(struct net_fw_rule2, subject), 56);
    KCHECK_EQ(offsetof(struct net_fw_explain, app), 16);
    KCHECK_EQ(offsetof(struct net_fw_explain, verdict), 56);
    KCHECK_EQ(offsetof(struct net_fw_explain, rule), 72);
    KCHECK_EQ(offsetof(struct net_fw_explain, text), 184);
    KCHECK_EQ(offsetof(struct net_fw_network, flags), 40);

    firewall_test_network(NULL);
    int64_t a = add("allow in tcp 7440 profile all");
    int64_t b = add("block in udp 7441");
    KCHECK(a > 0 && b > 0);
    KCHECK(firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, X, 7440));
    KCHECK(!firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_UDP, X, 7441));
    struct net_fw_report r;
    firewall_get_report(&r);
    KCHECK_EQ(r.version, NET_FW_REPORT_VERSION);
    KCHECK_EQ(r.size, sizeof r);
    KCHECK_EQ(r.rule_size, sizeof(struct net_fw_rule2));
    KCHECK_EQ(r.rule_offset, sizeof r);
    KCHECK_EQ(r.rule_count, 2);
    KCHECK(r.flags & NET_FW_ENABLED);
    KCHECK(r.allowed >= 1);
    KCHECK(r.blocked_in >= 1);
    KCHECK(r.uptime_ms != 0);
    KCHECK(r.profile == NET_FW_PROFILE_PUBLIC || r.profile == NET_FW_PROFILE_HOME);
    struct net_fw_rule2 rules[4];
    KCHECK_EQ(firewall_get_rules2(rules, 4), 2);
    KCHECK_EQ(rules[0].id, (uint32_t)a);
    KCHECK_EQ(rules[0].hits, 1);
    KCHECK(rules[0].last_used_ms != 0 && rules[0].created_ms != 0);
    KCHECK_EQ(rules[0].flags, NET_FW_RULE_TEMPORARY);
    KCHECK_EQ(rules[1].hits, 1);
    /* G7's view lists only its kind of rule. */
    struct net_fw_rule v1[4];
    KCHECK_EQ(firewall_get_rules(v1, 4), 1);
    KCHECK_EQ(v1[0].port_first, 7440);
    KCHECK_EQ(firewall_rule_remove((uint32_t)a), 0);
    KCHECK_EQ(firewall_rule_remove((uint32_t)b), 0);
}

/* ------------------------------------------------------------- audit -- */

static size_t events_since(uint64_t seq, uint32_t kind, const char *text)
{
    struct security_event *events = kcalloc(64, sizeof *events);
    if (events == NULL)
        return 0;
    size_t n = security_events_copy(events, 64, seq), found = 0;
    for (size_t i = 0; i < n; i++)
        found += events[i].kind == kind && (text == NULL || strstr(events[i].detail, text));
    kfree(events);
    return found;
}

KTEST(firewall_changes_and_refusals_are_audited)
{
    firewall_test_network(NULL);
    uint64_t seq = security_events_last();
    /* Root's changes (as the kernel; saved, so logged and audited). */
    struct net_fw_rule2 r;
    KCHECK(net_fw_rule2_parse("block in udp 47124 profile all", &r));
    int64_t id = firewall_rule_add(&r, true);
    KCHECK(id > 0);
    char want[32];
    ksnprintf(want, sizeof want, "rule-add #%u ok", (uint32_t)id);
    KCHECK_EQ(events_since(seq, SECURITY_EVENT_FIREWALL, want), 1);
    KCHECK_EQ(firewall_rule_add(&r, true), -EEXIST);
    KCHECK_EQ(events_since(seq, SECURITY_EVENT_FIREWALL, "rule-add failed"), 1);

    /* Packets a block rule stops: summed up, on the clock. (First the
     * window earlier tests' hits may have opened is closed.) */
    firewall_test_clock_start();
    firewall_test_clock_advance(FIREWALL_AUDIT_MS + 1);
    for (int i = 0; i < 20; i++)
        KCHECK(!firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_UDP, X, 47124));
    ksnprintf(want, sizeof want, "rule #%u stopped", (uint32_t)id);
    KCHECK_EQ(events_since(seq, SECURITY_EVENT_FIREWALL_REFUSED, want), 0);
    firewall_test_clock_advance(FIREWALL_AUDIT_MS + 1);
    ksnprintf(want, sizeof want, "rule #%u stopped 20", (uint32_t)id);
    KCHECK_EQ(events_since(seq, SECURITY_EVENT_FIREWALL_REFUSED, want), 1);
    firewall_test_clock_stop();

    KCHECK_EQ(firewall_rule_remove((uint32_t)id), 0);
    ksnprintf(want, sizeof want, "rule-remove #%u ok", (uint32_t)id);
    KCHECK_EQ(events_since(seq, SECURITY_EVENT_FIREWALL, want), 1);
    KCHECK_EQ(firewall_set(NET_FW_OPT_STRICT, true, true), 0);
    KCHECK_EQ(firewall_set(NET_FW_OPT_STRICT, false, true), 0);
    KCHECK_EQ(events_since(seq, SECURITY_EVENT_FIREWALL, "set strict"), 2);

    /* An app's refusals: at most FIREWALL_AUDIT_BURST records a window,
     * the rest counted - a program that asks in a loop can't flood the
     * security log. */
    as_app("fwflood");
    int64_t list = add("allow out tcp 1 to 10.9.9.9 app fwflood");
    KCHECK(list > 0);
    firewall_test_clock_start();
    firewall_test_clock_advance(FIREWALL_AUDIT_MS + 1);  /* a fresh window */
    uint64_t start = security_events_last();
    int refused = 0;
    for (int i = 0; i < 40; i++)
        refused += firewall_outgoing(FIREWALL_TCP, Y, 80, true) == -EACCES;
    firewall_test_clock_advance(FIREWALL_AUDIT_MS + 1);
    int again = firewall_outgoing(FIREWALL_TCP, Y, 80, true);
    as_app(NULL);
    firewall_test_clock_stop();
    KCHECK_EQ(refused, 40);
    KCHECK_EQ(again, -EACCES);
    size_t records = events_since(start, SECURITY_EVENT_FIREWALL_REFUSED, "app fwflood");
    KCHECK_EQ(records, FIREWALL_AUDIT_BURST + 1);
    KCHECK_EQ(events_since(start, SECURITY_EVENT_FIREWALL_REFUSED, "not recorded"), 1);
    KCHECK_EQ(firewall_rule_remove((uint32_t)list), 0);
}

/* ------------------------------------------------------------ limits -- */

KTEST(firewall_rule_model_limits)
{
    struct net_fw_rule2 r;
    KCHECK(net_fw_rule2_parse("allow in tcp 80 app someone", &r));
    r.subject_kind = NET_FW_SUBJECT_AGENT;      /* G8: agents only go out */
    KCHECK_EQ(firewall_rule_add(&r, false), -EINVAL);
    KCHECK(net_fw_rule2_parse("allow in tcp 80", &r));
    r.reserved[3] = 1;
    KCHECK_EQ(firewall_rule_add(&r, false), -EINVAL);
    KCHECK(net_fw_rule2_parse("allow in tcp 80", &r));
    r.direction = NET_FW_BOTH;
    KCHECK_EQ(firewall_rule_add(&r, false), -EINVAL);
    KCHECK(net_fw_rule2_parse("allow in tcp 80", &r));
    r.subject[5] = 'x';                         /* after the terminator */
    KCHECK_EQ(firewall_rule_add(&r, false), -EINVAL);
    KCHECK(net_fw_rule2_parse("allow in tcp 80", &r));
    r.peer = 1;                                 /* host bits, no prefix */
    KCHECK_EQ(firewall_rule_add(&r, false), -EINVAL);
    /* Up to NET_FW_RULES2_MAX, then -ENOSPC; the same rule twice -EEXIST. */
    int64_t first = add("block in tcp 60000 profile all");
    KCHECK(first > 0);
    KCHECK_EQ(add("block in tcp 60000 profile all"), -EEXIST);
    KCHECK(add("block in tcp 60000 profile home") > 0);      /* another profile */
    size_t added = 2;
    int64_t result = 0;
    char text[64];
    for (unsigned port = 60001; result >= 0 && added <= NET_FW_RULES2_MAX; port++) {
        ksnprintf(text, sizeof text, "block in udp %u", port);
        result = add(text);
        if (result > 0)
            added++;
    }
    KCHECK_EQ(result, -ENOSPC);
    struct net_fw_rule2 *all = kcalloc(NET_FW_RULES2_MAX, sizeof *all);
    KCHECK(all != NULL);
    size_t n = firewall_get_rules2(all, NET_FW_RULES2_MAX);
    KCHECK_EQ(n, NET_FW_RULES2_MAX);
    for (size_t i = 0; i < n && i < NET_FW_RULES2_MAX; i++)
        if (all[i].flags & NET_FW_RULE_TEMPORARY)
            firewall_rule_remove(all[i].id);
    kfree(all);
    KCHECK_EQ(firewall_rule_remove((uint32_t)first), -ENOENT);
}
