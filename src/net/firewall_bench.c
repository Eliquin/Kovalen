/*
 * firewall_bench.c - what the firewall's rules cost (suite net.fw; G7b,
 * PLAN.md, docs/BENCHMARKS.md). Written before the rule model changed,
 * so the same labels measure the old code and the new.
 *
 *   allows_N_rules       firewall_allows for a new connection no rule
 *                        lets in, with 0, 16, 64 and 256 rules of the
 *                        benchmark's own (allow-in TCP rules on ports no
 *                        packet asks for): the whole table walked, the
 *                        worst case for a scan or a flood. 256 only where
 *                        the table holds that many
 *   udp_connect          connecting a UDP socket to 127.0.0.1:9, again
 *                        and again: the route and, with G7b, the
 *                        outgoing check a program pays once per
 *                        connection (a kernel socket: no app)
 *   (G7b only:)
 *   peer_blocked_none    the check every segment of an established flow
 *                        pays: no blocked address (one load)
 *   peer_blocked_64      the same with 64 blocked addresses (/32s)
 *   outgoing_app_256_rules  the outgoing check for an app with a list,
 *                        256 rules in all, to a place none allows (the
 *                        whole walk: a refusal)
 *   profile_settle       the profile worked out again for a network
 *                        (as when an adapter changes; no change logged)
 *   explain_256_rules    `firewall explain` for a packet nothing allows
 *
 * The rules are temporary (never saved) and all taken away before the
 * suite returns.
 */
#include "test/kbench.h"
#include "net/inet.h"
#include "net/firewall.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define BENCH_PEER      NET_IPV4(10, 99, 1, 2)
#define RULE_PORT       40000           /* the benchmark's rules: 40000 and up */

static void allows(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++)
        (void)firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, BENCH_PEER, 9);
}

static void udp_connect(void *arg, uint64_t n)
{
    struct sock *s = arg;
    for (uint64_t i = 0; i < n; i++)
        (void)sock_connect(s, INET_LOOPBACK, 9);
}

static void peer_blocked(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++)
        (void)firewall_peer_blocked(FIREWALL_ADAPTER_UNKNOWN, BENCH_PEER);
}

static void outgoing_app(void *arg, uint64_t n)
{
    (void)arg;
    for (uint64_t i = 0; i < n; i++)
        (void)firewall_outgoing_allowed(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, BENCH_PEER, 81, "benchapp");
}

static void settle(void *arg, uint64_t n)
{
    const struct net_fw_network *networks = arg;
    for (uint64_t i = 0; i < n; i++)
        firewall_test_network(&networks[i % 2]);
}

static void explain(void *arg, uint64_t n)
{
    struct net_fw_explain *e = arg;
    for (uint64_t i = 0; i < n; i++)
        (void)firewall_explain(e);
}

/* Add a rule from its text (temporary): its id, or 0 (said). */
static uint32_t add_rule(struct kbench_context *kb, const char *text)
{
    struct net_fw_rule2 r;
    int64_t id = net_fw_rule2_parse(text, &r) ? firewall_rule_add(&r, false) : -EINVAL;
    if (id <= 0) {
        kbench_fail(kb, "adding \"%s\": %s", text, error_name((int)id));
        return 0;
    }
    return (uint32_t)id;
}

/* The rule model's own costs (G7b). */
static void bench_g7b(struct kbench_context *kb)
{
    static uint32_t ids[NET_FW_RULES2_MAX];
    size_t count = 0;
    char text[96];
    kbench_time(kb, "peer_blocked_none", peer_blocked, NULL);
    for (unsigned i = 0; i < 64; i++) {
        ksnprintf(text, sizeof text, "block both with 10.98.%u.%u", i / 8, i % 8 + 1);
        if ((ids[count] = add_rule(kb, text)) != 0)
            count++;
    }
    kbench_time(kb, "peer_blocked_64", peer_blocked, NULL);
    /* An app with a list among 256 rules: its own, then others'. */
    for (unsigned i = 0; count < NET_FW_RULES2_MAX - 1 && i < 4096; i++) {
        if (i < 64)
            ksnprintf(text, sizeof text, "allow out tcp %u to 10.97.0.0/16 app benchapp",
                      2000 + i);
        else
            ksnprintf(text, sizeof text, "allow out tcp %u app other%u", 2000 + i, i % 16);
        if ((ids[count] = add_rule(kb, text)) != 0)
            count++;
    }
    kbench_time(kb, "outgoing_app_256_rules", outgoing_app, NULL);
    static struct net_fw_explain e;
    memset(&e, 0, sizeof e);
    e.direction = NET_FW_IN;
    e.protocol = NET_FW_PROTO_TCP;
    e.port = 9;
    e.peer = BENCH_PEER;
    kbench_time(kb, "explain_256_rules", explain, &e);
    for (size_t i = 0; i < count; i++)
        firewall_rule_remove(ids[i]);
    /* Two networks, neither Home: worked out again, never a change. */
    static struct net_fw_network networks[2];
    memset(networks, 0, sizeof networks);
    networks[0].gateway_mac[5] = 1;
    networks[1].gateway_mac[5] = 2;
    networks[1].ssid_len = 4;
    memcpy(networks[1].ssid, "cafe", 4);
    firewall_test_network(&networks[0]);
    kbench_time(kb, "profile_settle", settle, networks);
    firewall_test_network(NULL);
}

KBENCH(net_fw)
{
    if (firewall_allows(FIREWALL_ADAPTER_UNKNOWN, FIREWALL_TCP, BENCH_PEER, 9)) {
        kbench_fail(kb, "the firewall lets TCP port 9 in: the walk can't be measured");
        return;
    }
    struct net_fw_status status;
    firewall_get_status(&status);
    kbench_value(kb, "rules_present", "rules", status.rules);

    static const size_t marks[] = { 0, 16, 64, 256 };
    size_t added = 0;
    int err = 0;
    for (size_t m = 0; m < sizeof marks / sizeof marks[0] && err == 0; m++) {
        while (err == 0 && status.rules + added < marks[m]) {
            err = firewall_allow_temporary(FIREWALL_TCP, (uint16_t)(RULE_PORT + added),
                                           (uint16_t)(RULE_PORT + added));
            if (err == 0)
                added++;
        }
        if (err == 0) {
            char label[32];
            ksnprintf(label, sizeof label, "allows_%lu_rules", (unsigned long)marks[m]);
            kbench_time(kb, label, allows, NULL);
        }
    }
    if (err != 0 && err != -ENOSPC)
        kbench_fail(kb, "adding a rule: %s", error_name(err));
    for (size_t i = 0; i < added; i++)
        firewall_remove_temporary(FIREWALL_TCP, (uint16_t)(RULE_PORT + i),
                                  (uint16_t)(RULE_PORT + i));

    bench_g7b(kb);

    struct sock *s;
    err = sock_create(SOCKET_DATAGRAM, &s);
    if (err < 0) {
        kbench_fail(kb, "a UDP socket: %s", error_name(err));
        return;
    }
    err = sock_connect(s, INET_LOOPBACK, 9);
    if (err < 0)
        kbench_fail(kb, "connecting a UDP socket to 127.0.0.1:9: %s", error_name(err));
    else
        kbench_time(kb, "udp_connect", udp_connect, s);
    sock_close(s);
}
