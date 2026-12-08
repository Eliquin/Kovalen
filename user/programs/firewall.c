/*
 * firewall - what may reach this machine from the network.
 *
 *   firewall                     on or off, pings, the rules, the counters
 *                                (= firewall status)
 *   firewall allow RULE          let new connections / datagrams in:
 *       firewall allow tcp 80
 *       firewall allow udp 5000-5010
 *       firewall allow tcp 22 from 192.168.1.0/24
 *   firewall remove RULE         take that rule away again (also: deny)
 *   firewall ping on | off       answer pings from other machines, or not
 *   firewall on | off            filter, or let everything in (not wise)
 *   firewall drops               the last packets it dropped, newest first
 *   firewall check tcp|udp PORT  could another machine reach that port?
 *   firewall clear               zero the counters, forget the drops
 *
 * How it decides (src/net/firewall.h): replies to this machine's own
 * traffic always come in; new connections and datagrams only to ports
 * allowed here; everything else is dropped without an answer. Anyone may
 * look; changing it is for root. The kernel logs every change and keeps
 * the rules in root's settings (/config/firewall.conf), read at boot.
 */
#include "kovalen.h"
#include "sockets.h"

static void print_address(uint32_t a)
{
    printf("%u.%u.%u.%u", a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF);
}

static int status(void)
{
    struct net_fw_status st;
    int err = firewall_status(&st);
    if (err < 0) {
        printf("firewall: %s\n", error_name(-err));
        return 1;
    }
    if (st.flags & NET_FW_ENABLED)
        printf("The firewall is ON: other machines reach only the ports allowed below.\n");
    else
        printf("The firewall is OFF: every port is open to the network.\n");
    printf("Pings from other machines: %s\n",
           (st.flags & NET_FW_PING) || !(st.flags & NET_FW_ENABLED) ? "answered" : "not answered");
    static struct net_fw_rule rules[NET_FW_RULES_MAX];
    int n = firewall_rules(rules, NET_FW_RULES_MAX);
    if (n <= 0) {
        printf("Allowed: nothing (replies to this machine's own traffic always come in)\n");
    } else {
        printf("Allowed:\n");
        for (int i = 0; i < n && i < NET_FW_RULES_MAX; i++) {
            char text[NET_FW_RULE_TEXT_MAX];
            net_fw_rule_format(&rules[i], text, sizeof text);
            printf("  %s\n", text);
        }
    }
    printf("Dropped: %lu TCP, %lu UDP, %lu ping(s); let in by a rule: %lu\n",
           (unsigned long)st.dropped_tcp, (unsigned long)st.dropped_udp,
           (unsigned long)st.dropped_icmp, (unsigned long)st.allowed);
    printf("Rules kept in: %s%s%s\n", st.store,
           (st.flags & NET_FW_LOADED) ? "" : " (not read yet)",
           (st.flags & NET_FW_UNSAVED) ? " (a change is not saved yet)" : "");
    return 0;
}

static int complain(int err, const char *what)
{
    if (err == -EPERM)
        printf("firewall: only root may change the firewall (try: sudo firewall %s)\n", what);
    else if (err == -EEXIST)
        printf("firewall: that rule is there already\n");
    else if (err == -ENOENT)
        printf("firewall: there is no such rule (see: firewall status)\n");
    else if (err == -ENOSPC)
        printf("firewall: too many rules (at most %d)\n", NET_FW_RULES_MAX);
    else
        printf("firewall: %s\n", error_name(-err));
    return 1;
}

/* The words from argv[first] on, as one rule. */
static bool rule_from(int argc, char **argv, int first, struct net_fw_rule *out, char *text,
                      size_t size)
{
    size_t n = 0;
    text[0] = '\0';
    for (int i = first; i < argc; i++) {
        size_t len = strlen(argv[i]);
        if (n + len + 2 > size)
            return false;
        if (n > 0)
            text[n++] = ' ';
        memcpy(text + n, argv[i], len + 1);
        n += len;
    }
    return net_fw_rule_parse(text, out);
}

static int change_rule(int argc, char **argv, bool add)
{
    struct net_fw_rule rule;
    char text[128];
    if (argc < 3 || !rule_from(argc, argv, 2, &rule, text, sizeof text)) {
        printf("firewall: a rule is \"tcp PORT\", \"udp FIRST-LAST\" or "
               "\"tcp PORT from NETWORK/BITS\", e.g. firewall %s tcp 8080\n", argv[1]);
        return 1;
    }
    int err = add ? firewall_add(&rule) : firewall_remove(&rule);
    if (err < 0)
        return complain(err, add ? "allow ..." : "remove ...");
    net_fw_rule_format(&rule, text, sizeof text);
    printf(add ? "Allowed: %s\n" : "No longer allowed: %s\n", text);
    return 0;
}

static int on_off(const char *word, int *out)
{
    if (strcmp(word, "on") == 0 || strcmp(word, "yes") == 0)
        *out = 1;
    else if (strcmp(word, "off") == 0 || strcmp(word, "no") == 0)
        *out = 0;
    else
        return -1;
    return 0;
}

static int drops(void)
{
    static struct net_fw_drop list[NET_FW_DROPS_MAX];
    int n = firewall_drops(list, NET_FW_DROPS_MAX);
    if (n < 0)
        return complain(n, "drops");
    if (n == 0) {
        printf("Nothing dropped (since the start, or the last `firewall clear`).\n");
        return 0;
    }
    uint64_t now = uptime_ms();
    printf("The last packets the firewall dropped, newest first:\n");
    for (int i = 0; i < n && i < NET_FW_DROPS_MAX; i++) {
        const struct net_fw_drop *d = &list[i];
        uint64_t ago = now > d->uptime_ms ? (now - d->uptime_ms) / 1000 : 0;
        printf("  %5lus ago  ", (unsigned long)ago);
        if (d->protocol == NET_FW_PROTO_ICMP) {
            printf("ping from ");
            print_address(d->source);
        } else {
            printf("%s from ", d->protocol == NET_FW_PROTO_TCP ? "TCP" : "UDP");
            print_address(d->source);
            printf(":%u to port %u", d->source_port, d->destination_port);
        }
        if (d->count > 1)
            printf("  (%u times)", d->count);
        printf("\n");
    }
    return 0;
}

static int check(int argc, char **argv)
{
    uint32_t port = 0;
    const char *p = argc >= 4 ? argv[3] : "";
    uint32_t protocol = argc >= 3 && strcmp(argv[2], "tcp") == 0 ? NET_FW_PROTO_TCP
                      : argc >= 3 && strcmp(argv[2], "udp") == 0 ? NET_FW_PROTO_UDP : 0;
    if (protocol == 0 || !net_fw_number(&p, 65535, &port) || *p != '\0' || port == 0) {
        printf("usage: firewall check tcp|udp PORT\n");
        return 1;
    }
    int answer = firewall_check(protocol, (uint16_t)port);
    if (answer < 0)
        return complain(answer, "check");
    static const char *const words[] = {
        "blocked: other machines can't reach it",
        "allowed: any machine on the network can reach it",
        "allowed from some networks only (see: firewall status)",
    };
    printf("%s port %u: %s\n", argv[2], port, answer <= 2 ? words[answer] : "?");
    return 0;
}

static int usage(void)
{
    printf("usage: firewall [status | allow RULE | remove RULE | ping on|off | on | off |\n"
           "                 drops | check tcp|udp PORT | clear]\n"
           "  RULE: tcp 80 | udp 5000-5010 | tcp 22 from 192.168.1.0/24\n");
    return 1;
}

int main(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0)
        return status();
    const char *cmd = argv[1];
    if (strcmp(cmd, "allow") == 0)
        return change_rule(argc, argv, true);
    if (strcmp(cmd, "remove") == 0 || strcmp(cmd, "deny") == 0)
        return change_rule(argc, argv, false);
    if (strcmp(cmd, "drops") == 0)
        return drops();
    if (strcmp(cmd, "check") == 0)
        return check(argc, argv);
    if (strcmp(cmd, "clear") == 0) {
        int err = firewall_clear();
        if (err < 0)
            return complain(err, "clear");
        printf("The counters are zero and the list of dropped packets is empty now.\n");
        return 0;
    }
    int on;
    if (strcmp(cmd, "ping") == 0) {
        if (argc != 3 || on_off(argv[2], &on) < 0)
            return usage();
        int err = firewall_set(NET_FW_OPT_PING, on);
        if (err < 0)
            return complain(err, "ping on|off");
        printf(on ? "Pings are answered now.\n" : "Pings are not answered now.\n");
        return 0;
    }
    if (argc == 2 && on_off(cmd, &on) == 0) {
        int err = firewall_set(NET_FW_OPT_ENABLED, on);
        if (err < 0)
            return complain(err, cmd);
        printf(on ? "The firewall is on.\n"
                  : "The firewall is OFF: every port is open to the network.\n");
        return 0;
    }
    return usage();
}
