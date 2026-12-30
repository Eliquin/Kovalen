/*
 * nettest - checks the SYS_NET system call from user mode (run by the
 * kernel tests, src/net/net_test.c).
 *
 *   nettest            the argument checks only (any machine)
 *   nettest online     also: an adapter with MAC 52:54:00:12:34:56 is
 *                      online, and 10.0.2.2 (QEMU's gateway) answers a ping
 *   nettest wifi       the Wi-Fi operations, against the simulated access
 *                      point of the kernel tests (src/net/wifi/simap_test.c),
 *                      as an ordinary user who is NOT the one logged in
 *
 * Exit code = the number of failed checks (0 = all passed).
 */
#include "kovalen.h"
#include "sockets.h"

static int failures;

#define EXPECT(call, expected)                                                 \
    do {                                                                       \
        int64_t got_ = (int64_t)(call);                                        \
        if (got_ != (int64_t)(expected)) {                                     \
            printf("nettest: FAILED line %d: %s = %ld, expected %ld\n",        \
                   __LINE__, #call, (long)got_, (long)(expected));             \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define KERNEL_ADDRESS  0xffffffff80000000ull
#define UNMAPPED        0x0000000000001000ull
#define NONCANONICAL    0x0000900000000000ull
#define CODE            0x400000ull         /* our own code: read-only */

static void test_arguments(void)
{
    struct net_status status;
    struct net_adapter_info info[NET_ADAPTERS_MAX + 2];
    struct net_ping_result result;

    /* Unknown operations. */
    EXPECT(syscall2(SYS_NET, 3, &status), -EINVAL);
    EXPECT(syscall2(SYS_NET, 0x100000000ull, &status), -EINVAL);
    EXPECT(syscall2(SYS_NET, (uint64_t)-1, &status), -EINVAL);

    /* NET_STATUS: only a writable buffer of ours will do. */
    EXPECT(net_status(&status), 0);
    EXPECT(status.state <= NET_STATE_ONLINE, 1);
    EXPECT(status.generation != 0, 1);
    EXPECT(net_status(NULL), -EFAULT);
    EXPECT(net_status((struct net_status *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(net_status((struct net_status *)UNMAPPED), -EFAULT);
    EXPECT(net_status((struct net_status *)NONCANONICAL), -EFAULT);
    EXPECT(net_status((struct net_status *)CODE), -EFAULT);

    /* NET_INFO: the count, with or without room for the entries. */
    int count = net_info(NULL, 0);
    EXPECT(count >= 0 && count <= NET_ADAPTERS_MAX, 1);
    EXPECT(count, (int)status.adapters);
    EXPECT(net_info(info, NET_ADAPTERS_MAX + 2), count);    /* more room: capped */
    EXPECT(net_info((struct net_adapter_info *)KERNEL_ADDRESS, 1), -EFAULT);
    EXPECT(net_info((struct net_adapter_info *)NONCANONICAL, 1), -EFAULT);
    EXPECT(net_info((struct net_adapter_info *)(0x0000800000000000ull - 64), 1), -EFAULT);
    EXPECT(net_info((struct net_adapter_info *)KERNEL_ADDRESS, 0), count);  /* writes nothing */
    if (count > 0) {
        EXPECT(net_info((struct net_adapter_info *)CODE, 1), -EFAULT);
        EXPECT(net_info(NULL, 1), -EFAULT);
    }
    for (int i = 0; i < count; i++) {
        EXPECT(info[i].index, i);
        EXPECT(info[i].name[sizeof info[i].name - 1], 0);
        EXPECT(info[i].ifname[0] == 'e' || info[i].ifname[0] == 'w', 1);
        EXPECT((info[i].flags & NET_ADAPTER_WIRELESS) != 0, info[i].ifname[0] == 'w');
    }

    /* NET_PING: bad addresses, bad buffers - checked before anything is sent. */
    EXPECT(net_ping(0, 0, &result), -EINVAL);
    EXPECT(net_ping(0xFFFFFFFFu, 0, &result), -EINVAL);
    EXPECT(net_ping(NET_IPV4(224, 0, 0, 1), 0, &result), -EINVAL);
    EXPECT(syscall4(SYS_NET, NET_PING, 0x10A000202ull, 0, &result), -EINVAL);
    EXPECT(net_ping(NET_IPV4(10, 0, 2, 2), 0, NULL), -EFAULT);
    EXPECT(net_ping(NET_IPV4(10, 0, 2, 2), 0, (struct net_ping_result *)KERNEL_ADDRESS),
           -EFAULT);
    EXPECT(net_ping(NET_IPV4(10, 0, 2, 2), 0, (struct net_ping_result *)NONCANONICAL),
           -EFAULT);
    EXPECT(net_ping(NET_IPV4(10, 0, 2, 2), 0, (struct net_ping_result *)CODE), -EFAULT);
    if (count == 0) {
        EXPECT(net_ping(NET_IPV4(10, 0, 2, 2), 100, &result), -ENODEV);
        EXPECT(status.state, NET_STATE_NO_ADAPTER);
    }

    /* The address parser the programs use. */
    uint32_t a = 0;
    EXPECT(net_parse_ipv4("10.0.2.15", &a), 1);
    EXPECT(a, NET_IPV4(10, 0, 2, 15));
    EXPECT(net_parse_ipv4("255.255.255.255", &a), 1);
    EXPECT(net_parse_ipv4("256.1.1.1", &a), 0);
    EXPECT(net_parse_ipv4("1.2.3", &a), 0);
    EXPECT(net_parse_ipv4("1.2.3.4.5", &a), 0);
    EXPECT(net_parse_ipv4("1..2.3", &a), 0);
    EXPECT(net_parse_ipv4("0001.2.3.4", &a), 0);
    EXPECT(net_parse_ipv4("", &a), 0);
    EXPECT(net_parse_ipv4("a.b.c.d", &a), 0);
}

static void test_online(bool as_user)
{
    struct net_status status;
    EXPECT(net_status(&status), 0);
    EXPECT(status.state, NET_STATE_ONLINE);
    EXPECT(status.ipv4, NET_IPV4(10, 0, 2, 15));
    EXPECT(status.gateway, NET_IPV4(10, 0, 2, 2));

    struct net_adapter_info info[NET_ADAPTERS_MAX];
    int count = net_info(info, NET_ADAPTERS_MAX);
    EXPECT(count >= 1, 1);
    if (count < 1)
        return;
    static const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    /* K109: the MAC address is root's only; an ordinary user gets zeros
     * and the flag that says so. */
    static const uint8_t zero[6];
    EXPECT((info[0].flags & NET_ADAPTER_MAC_HIDDEN) != 0, as_user);
    EXPECT(memcmp(info[0].mac, as_user ? zero : mac, 6), 0);
    EXPECT((info[0].flags & NET_ADAPTER_LINK_UP) != 0, 1);
    EXPECT((info[0].flags & NET_ADAPTER_DHCP) != 0, 1);

    struct net_ping_result r;
    memset(&r, 0xAA, sizeof r);
    EXPECT(net_ping(NET_IPV4(10, 0, 2, 2), 3000, &r), 0);
    EXPECT(r.address, NET_IPV4(10, 0, 2, 2));
    EXPECT(r.bytes, NET_PING_PAYLOAD);
    EXPECT(r.reserved[0], 0);
    /* Ourselves. */
    EXPECT(net_ping(NET_IPV4(10, 0, 2, 15), 0, &r), 0);
    EXPECT(net_ping(NET_IPV4(127, 0, 0, 1), 0, &r), 0);
}

static void test_wifi(void)
{
    struct net_wifi_status s;
    EXPECT(wifi_status(&s), 0);
    EXPECT(s.state, NET_WIFI_DISCONNECTED);
    EXPECT(strcmp(s.device, "Simulated Wi-Fi (tests)"), 0);
    EXPECT(s.adapter != NET_NONE, 1);
    EXPECT(wifi_status(NULL), -EFAULT);
    EXPECT(wifi_status((struct net_wifi_status *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(wifi_status((struct net_wifi_status *)CODE), -EFAULT);

    /* The state is anyone's, the names are not (K1064, the K109 rule:
     * root and the person logged in - this test runs as another account):
     * the status says the names are hidden, and the networks heard (they
     * locate the machine), a scan and the saved networks are refused. */
    EXPECT((s.flags & NET_WIFI_FLAG_NAMES_HIDDEN) != 0, 1);
    EXPECT(s.ssid_len, 0);
    EXPECT(s.ssid[0], 0);
    EXPECT(s.bssid[0] | s.bssid[1] | s.bssid[2] | s.bssid[3] | s.bssid[4] | s.bssid[5], 0);
    static struct net_wifi_bss list[NET_WIFI_RESULTS_MAX + 2];
    EXPECT(wifi_results(list, NET_WIFI_RESULTS_MAX + 2), -EPERM);
    EXPECT(wifi_results(NULL, 0), -EPERM);
    EXPECT(wifi_results((struct net_wifi_bss *)KERNEL_ADDRESS, 1), -EPERM);
    EXPECT(wifi_scan(), -EPERM);
    struct net_wifi_known known[4];
    EXPECT(wifi_known(known, 4), -EPERM);
    EXPECT(wifi_known((struct net_wifi_known *)KERNEL_ADDRESS, 1), -EPERM);
    /* The Wi-Fi log names this machine's MAC address and the networks it
     * joined: only for root and the person logged in, as changes are
     * (audit 2) - this test runs as some other account. (Its contents are
     * checked by the kernel's test, simap_test.c.) */
    static char text[64];
    EXPECT(wifi_log(text, sizeof text), -EPERM);
    EXPECT(wifi_log((char *)KERNEL_ADDRESS, 16), -EPERM);
    EXPECT(wifi_log(NULL, 0), -EPERM);

    /* Changing the connection is for root and the person logged in. */
    struct net_wifi_connect request;
    memset(&request, 0, sizeof request);
    memcpy(request.ssid, "Kovalen-Open", 12);
    request.ssid_len = 12;
    EXPECT(wifi_connect(&request), -EPERM);
    EXPECT(wifi_disconnect(), -EPERM);
    EXPECT(wifi_forget("Kovalen-Open", 12), -EPERM);
    EXPECT(wifi_enable(0), -EPERM);
    EXPECT(wifi_power_save(0), -EPERM);
    EXPECT((int)syscall2(SYS_NET, NET_WIFI_POWER_SAVE, 2), -EPERM);
    EXPECT(wifi_connect(NULL), -EPERM);
    struct net_wifi_known change;
    memset(&change, 0, sizeof change);
    memcpy(change.ssid, "Kovalen-Open", 12);
    change.ssid_len = 12;
    change.flags = NET_WIFI_KNOWN_NO_AUTO;
    EXPECT(wifi_known_set(&change), -EPERM);
    EXPECT(wifi_status(&s), 0);
    EXPECT(s.state, NET_WIFI_DISCONNECTED);

    /* Unknown operations around the Wi-Fi ones. */
    EXPECT(syscall2(SYS_NET, 31, &s), -EINVAL);
    EXPECT(syscall2(SYS_NET, 43, &s), -EINVAL);
}

/* The firewall's operations (48-63), as an ordinary user: may look,
 * may not change anything; every pointer and number checked. */
static void test_firewall(void)
{
    struct net_fw_status st;
    EXPECT(firewall_status(&st), 0);
    EXPECT(st.rules <= NET_FW_RULES_MAX, 1);
    EXPECT(firewall_status((struct net_fw_status *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(firewall_status((struct net_fw_status *)CODE), -EFAULT);
    static struct net_fw_rule rules[NET_FW_RULES_MAX + 2];
    EXPECT(firewall_rules(rules, NET_FW_RULES_MAX + 2) >= 0, 1);
    EXPECT(firewall_rules((struct net_fw_rule *)KERNEL_ADDRESS, 4), -EFAULT);
    EXPECT(firewall_rules(NULL, 0) >= 0, 1);
    static struct net_fw_drop drops[NET_FW_DROPS_MAX + 2];
    EXPECT(firewall_drops(drops, NET_FW_DROPS_MAX + 2) >= 0, 1);
    EXPECT(firewall_drops((struct net_fw_drop *)NONCANONICAL, 2), -EFAULT);

    /* Changing it is root's - checked before the pointer is even read. */
    struct net_fw_rule rule;
    EXPECT(net_fw_rule_parse("tcp 8080", &rule), 1);
    EXPECT(firewall_add(&rule), -EPERM);
    EXPECT(firewall_remove(&rule), -EPERM);
    EXPECT(firewall_add((struct net_fw_rule *)KERNEL_ADDRESS), -EPERM);
    EXPECT(firewall_set(NET_FW_OPT_ENABLED, 0), -EPERM);
    EXPECT(firewall_set(NET_FW_OPT_PING, 1), -EPERM);
    EXPECT(firewall_clear(), -EPERM);
    EXPECT(firewall_status(&st), 0);
    EXPECT((st.flags & NET_FW_ENABLED) != 0, 1);    /* still on */

    /* Questions anyone may ask, with their numbers checked. */
    int answer = firewall_check(NET_FW_PROTO_TCP, 8080);
    EXPECT(answer >= NET_FW_CHECK_BLOCKED && answer <= NET_FW_CHECK_SOME, 1);
    EXPECT(firewall_check(NET_FW_PROTO_TCP, 0), -EINVAL);
    EXPECT(firewall_check(NET_FW_PROTO_ICMP, 80), -EINVAL);
    EXPECT(syscall3(SYS_NET, NET_FW_CHECK, NET_FW_PROTO_UDP, 65536), -EINVAL);
    EXPECT(syscall3(SYS_NET, NET_FW_CHECK, NET_FW_PROTO_UDP | 0x100000000ull, 53), -EINVAL);
    /* The rule model (G7b): changes are root's, checked before the
     * pointer is read; the record and `explain` are anyone's. */
    struct net_fw_rule2 rule2;
    EXPECT(net_fw_rule2_parse("block both with 10.0.0.5", &rule2), 1);
    EXPECT(firewall_rule_add(&rule2), -EPERM);
    EXPECT(firewall_rule_add((struct net_fw_rule2 *)KERNEL_ADDRESS), -EPERM);
    EXPECT(firewall_rule_remove(1), -EPERM);
    EXPECT(firewall_set(NET_FW_OPT_STRICT, 1), -EPERM);
    struct net_fw_network home = { .flags = NET_FW_NETWORK_CURRENT,
                                   .profile = NET_FW_PROFILE_HOME };
    EXPECT(firewall_network_set(&home), -EPERM);
    static uint8_t record[sizeof(struct net_fw_report) + 4 * sizeof(struct net_fw_rule2)];
    const struct net_fw_report *r = (const struct net_fw_report *)record;
    EXPECT(firewall_report(record, sizeof record), 0);
    EXPECT(r->version, NET_FW_REPORT_VERSION);
    EXPECT(r->rule_size, sizeof(struct net_fw_rule2));
    EXPECT(r->rule_offset, sizeof(struct net_fw_report));
    EXPECT(r->rules_written <= 4 && r->rules_written <= r->rule_count, 1);
    EXPECT(r->size, r->rule_offset + r->rules_written * r->rule_size);
    /* Not root: the gateway's MAC address is never in it. */
    EXPECT(r->network.gateway_mac[0] | r->network.gateway_mac[1] | r->network.gateway_mac[2] |
           r->network.gateway_mac[3] | r->network.gateway_mac[4] | r->network.gateway_mac[5], 0);
    EXPECT(firewall_report(record, NET_FW_REPORT_SIZE_V1 - 1), -EINVAL);
    EXPECT(firewall_report((void *)KERNEL_ADDRESS, sizeof record), -EFAULT);
    EXPECT(firewall_report((void *)CODE, NET_FW_REPORT_SIZE_V1), -EFAULT);
    EXPECT(r->reserved2, 0);
    for (uint32_t i = 0; i < r->adapter_count && i < NET_ADAPTERS_MAX; i++)   /* K422 */
        EXPECT(r->adapters[i].network.gateway_mac[0] | r->adapters[i].network.gateway_mac[5] |
               (r->adapters[i].profile != NET_FW_PROFILE_HOME &&
                r->adapters[i].profile != NET_FW_PROFILE_PUBLIC), 0);
    EXPECT(r->adapter_count <= NET_ADAPTERS_MAX, 1);
    EXPECT(firewall_report(record, NET_FW_REPORT_SIZE_V1), 0);
    EXPECT(r->rules_written, 0);
    /* A caller built for version 1 (K422): version 1, its rules after
     * version 1's header. */
    EXPECT(r->version, 1);
    EXPECT(r->rule_offset, NET_FW_REPORT_SIZE_V1);
    EXPECT(firewall_report(record, NET_FW_REPORT_SIZE_V1 + sizeof(struct net_fw_rule2)), 0);
    EXPECT(r->version, 1);
    EXPECT(r->rules_written == (r->rule_count > 0 ? 1u : 0u), 1);
    EXPECT(r->size, NET_FW_REPORT_SIZE_V1 + r->rules_written * sizeof(struct net_fw_rule2));
    static struct net_fw_explain e;
    memset(&e, 0, sizeof e);
    e.direction = NET_FW_IN;
    e.protocol = NET_FW_PROTO_TCP;
    e.port = 8080;
    e.peer = NET_IPV4(192, 0, 2, 7);
    EXPECT(firewall_explain(&e), 0);
    EXPECT(e.verdict == NET_FW_VERDICT_ALLOW || e.verdict == NET_FW_VERDICT_BLOCK, 1);
    EXPECT(e.text[0] != '\0', 1);
    e.port = 0;
    EXPECT(firewall_explain(&e), -EINVAL);
    EXPECT(firewall_explain((struct net_fw_explain *)KERNEL_ADDRESS), -EFAULT);
    /* Read-only memory: read (code is no question: -EINVAL), never
     * written. */
    int code = firewall_explain((struct net_fw_explain *)CODE);
    EXPECT(code == -EFAULT || code == -EINVAL, 1);
    static struct net_fw_network homes[NET_FW_NETWORKS_MAX];
    int known = firewall_networks(homes, NET_FW_NETWORKS_MAX);
    EXPECT(known == -EPERM || known >= 0, 1);
    if (known >= 0)
        EXPECT(firewall_networks((struct net_fw_network *)KERNEL_ADDRESS, 2), -EFAULT);
    /* Unused numbers around the firewall's range (48-63, all used since
     * K807's ARP pins took 62 and 63): 43-47 below it, 71-79 between the
     * network service's numbers and the network record's. */
    EXPECT(syscall2(SYS_NET, 43, &st), -EINVAL);
    EXPECT(syscall2(SYS_NET, 47, &st), -EINVAL);
    EXPECT(syscall2(SYS_NET, 71, &st), -EINVAL);
    EXPECT(syscall2(SYS_NET, 79, &st), -EINVAL);

    /* A socket asks whether the network can reach it. */
    int s = socket_create(SOCKET_STREAM, 0);
    EXPECT(s >= 0, 1);
    EXPECT(socket_getopt(s, SOCKET_OPT_FIREWALL), -ENOTCONN);   /* not bound */
    EXPECT(socket_bind(s, 0, 0), 0);
    int64_t got = socket_getopt(s, SOCKET_OPT_FIREWALL);
    EXPECT(got >= NET_FW_CHECK_BLOCKED && got <= NET_FW_CHECK_SOME, 1);
    EXPECT(socket_getopt(s, SOCKET_OPT_FIREWALL_DROPS), 0);
    handle_close(s);

    /* The rule text, both ways (the same code as the kernel's). */
    char text[NET_FW_RULE_TEXT_MAX];
    EXPECT(net_fw_rule_parse("tcp 22 from 10.1.2.3/8", &rule), 1);
    net_fw_rule_format(&rule, text, sizeof text);
    EXPECT(strcmp(text, "tcp 22 from 10.0.0.0/8"), 0);
    EXPECT(net_fw_rule_parse("udp 0", &rule), 0);
    EXPECT(net_fw_rule_parse("udp 10-9", &rule), 0);
    EXPECT(net_fw_rule_parse("icmp 1", &rule), 0);
    EXPECT(net_fw_rule_parse("tcp 70000", &rule), 0);
    EXPECT(net_fw_rule_parse("tcp 80 from 1.2.3.4/33", &rule), 0);
}

int main(int argc, char **argv)
{
    /* "online as-root": only the online checks, as root sees them (the
     * others check what an ordinary user is refused - root is not). */
    bool as_root = argc > 2 && strcmp(argv[2], "as-root") == 0;
    if (!as_root) {
        test_arguments();
        test_firewall();
    }
    if (argc > 1 && strcmp(argv[1], "online") == 0)
        test_online(!as_root);
    if (argc > 1 && strcmp(argv[1], "wifi") == 0)
        test_wifi();
    if (failures == 0)
        printf("nettest: all checks passed\n");
    return failures;
}
