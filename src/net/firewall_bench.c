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
        (void)firewall_allows(FIREWALL_TCP, BENCH_PEER, 9);
}

static void udp_connect(void *arg, uint64_t n)
{
    struct sock *s = arg;
    for (uint64_t i = 0; i < n; i++)
        (void)sock_connect(s, INET_LOOPBACK, 9);
}

KBENCH(net_fw)
{
    if (firewall_allows(FIREWALL_TCP, BENCH_PEER, 9)) {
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
