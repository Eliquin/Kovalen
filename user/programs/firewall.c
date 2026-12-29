/*
 * firewall - what may reach this machine from the network, and what its
 * apps may reach (src/net/firewall.h; the rule model G7b).
 *
 *   firewall                     on or off, the profile, the network, the
 *                                rules, the counters (= firewall status)
 *   firewall allow RULE          add a rule (root):
 *   firewall block RULE
 *       firewall allow tcp 80                       in, Home networks
 *       firewall allow in tcp 22 from 192.168.1.0/24 profile all
 *       firewall allow out tcp 443 to 1.2.3.0/24 app mail
 *       firewall block both with 10.0.0.5
 *       firewall allow in tcp 8080 app httpd for 30m
 *   firewall remove ID | RULE    take a rule away (also: deny)
 *   firewall rules               every rule: id, hits, last use, end
 *   firewall explain PROTO ADDRESS[:PORT] [in|out] [app NAME] [reply]
 *                                which rule decides, and why
 *   firewall network             each adapter's network and profile, the
 *                                Home ones
 *   firewall network home|public [ADAPTER]   mark the networks now (or
 *                                only the one on ADAPTER, "wlan0") Home,
 *                                or forget them
 *   firewall ping on | off       answer pings on Home networks, or not
 *   firewall strict on | off     every app needs an outgoing allow rule
 *   firewall on | off            filter what comes in, or let it all in
 *   firewall report              the record, as key=value lines (agents)
 *   firewall drops               the last packets it dropped, newest first
 *   firewall check tcp|udp PORT  could another machine reach that port?
 *   firewall clear               zero the counters, forget the drops
 *   firewall guard               the scan and flood guard: on or off, its
 *                                allow-list (who it blocks now: net guard)
 *   firewall guard on | off      switch it on or off (root; off lifts
 *                                every block)
 *   firewall guard allow ADDRESS[/BITS]   never count or block that
 *                                network - a monitoring host (root)
 *   firewall guard remove ADDRESS[/BITS]  take it off the list (root)
 *   firewall pins                the pinned ARP entries: where each holds
 *                                now, the claims it refused (K807)
 *   firewall pin gateway ADAPTER     pin the MAC of the gateway of the
 *                                network on ADAPTER now, as ARP learned it
 *                                (root): only that MAC is believed for it
 *                                on that network from now on
 *   firewall pin ADDRESS MAC ADAPTER pin ADDRESS to MAC on the network on
 *                                ADAPTER now - a static entry (root)
 *   firewall unpin N             take pin N (firewall pins) off (root)
 *
 * Anyone may look and ask; changing it is root's. The kernel logs and
 * audits every change and keeps the rules in root's settings
 * (/home/root/Settings/firewall.conf), read at boot.
 */
#include "kovalen.h"
#include "sockets.h"

/* The record and every rule (NET_FW_REPORT). */
static uint8_t record[sizeof(struct net_fw_report) +
                      NET_FW_RULES2_MAX * sizeof(struct net_fw_rule2)];

static void print_address(uint32_t a)
{
    printf("%u.%u.%u.%u", a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF);
}

/* "12s", "5m", "3h", "2d": a duration in ms, roughly. */
static void print_span(uint64_t ms)
{
    uint64_t s = ms / 1000;
    if (s < 120)
        printf("%lus", (unsigned long)s);
    else if (s < 2 * 3600)
        printf("%lum", (unsigned long)(s / 60));
    else if (s < 2 * 86400)
        printf("%luh", (unsigned long)(s / 3600));
    else
        printf("%lud", (unsigned long)(s / 86400));
}

static int complain(int err, const char *what)
{
    if (err == -EPERM)
        printf("firewall: only root may change the firewall (try: sudo firewall %s)\n", what);
    else if (err == -EEXIST)
        printf("firewall: that is there already\n");
    else if (err == -ENOENT)
        printf("firewall: there is no such rule or network (see: firewall rules, "
               "firewall network)\n");
    else if (err == -ENOSPC)
        printf("firewall: too many (at most %d rules, %d Home networks)\n", NET_FW_RULES2_MAX,
               NET_FW_NETWORKS_MAX);
    else if (err == -ENOSYS)
        printf("firewall: agents can't be named in rules yet\n");
    else
        printf("firewall: %s\n", error_name(-err));
    return 1;
}

static const struct net_fw_report *read_record(int *err)
{
    *err = firewall_report(record, sizeof record);
    return *err < 0 ? NULL : (const struct net_fw_report *)record;
}

static const struct net_fw_rule2 *record_rule(const struct net_fw_report *r, uint32_t i)
{
    return (const struct net_fw_rule2 *)(record + r->rule_offset + (size_t)i * r->rule_size);
}

static void print_ssid(const struct net_fw_network *n)
{
    putchar('"');
    for (size_t i = 0; i < n->ssid_len && i < sizeof n->ssid; i++) {
        uint8_t c = n->ssid[i];
        if (c >= 0x20 && c < 0x7F && c != '"' && c != '\\')
            putchar(c);
        else
            printf("\\x%02x", c);
    }
    putchar('"');
}

static void print_network(const struct net_fw_network *n)
{
    if (n->flags & NET_FW_NETWORK_WIRELESS) {
        printf("Wi-Fi ");
        if (n->flags & NET_FW_NETWORK_SSID_HIDDEN)
            printf("(name hidden)");
        else
            print_ssid(n);
    } else {
        printf("wired");
    }
    if (n->gateway != 0) {
        printf(", gateway ");
        print_address(n->gateway);
    }
    if (n->flags & NET_FW_NETWORK_UNKNOWN)
        printf(" (its MAC address isn't known yet)");
    else if (!(n->flags & NET_FW_NETWORK_MAC_HIDDEN))
        printf(" (%02x:%02x:%02x:%02x:%02x:%02x)", n->gateway_mac[0], n->gateway_mac[1],
               n->gateway_mac[2], n->gateway_mac[3], n->gateway_mac[4], n->gateway_mac[5]);
}

static void print_rule(const struct net_fw_rule2 *r, uint64_t now, bool counters_hidden)
{
    char text[NET_FW_RULE2_TEXT_MAX];
    struct net_fw_rule2 shown = *r;
    shown.duration_s = 0;                       /* the end is said below */
    net_fw_rule2_format(&shown, text, sizeof text);
    printf("  #%-4u %s", r->id, text);
    if (r->expires_ms != 0) {
        printf("  (ends in ");
        print_span(r->expires_ms > now ? r->expires_ms - now : 0);
        printf(")");
    }
    if (r->flags & NET_FW_RULE_TEMPORARY)
        printf("  (the kernel's, not saved)");
    if (counters_hidden && r->subject_kind != NET_FW_SUBJECT_ANY) {
        printf("  [counters: root only]\n");
        return;
    }
    printf("  [%lu hit%s", (unsigned long)r->hits, r->hits == 1 ? "" : "s");
    if (r->last_used_ms != 0 && r->last_used_ms <= now) {
        printf(", last ");
        print_span(now - r->last_used_ms);
        printf(" ago");
    }
    printf("]\n");
}

static int rules(void)
{
    int err;
    const struct net_fw_report *r = read_record(&err);
    if (r == NULL)
        return complain(err, "rules");
    uint64_t now = uptime_ms();
    if (r->rules_written == 0) {
        printf("No rules. Replies to this machine's own traffic always come in; nothing "
               "else does.\n");
        return 0;
    }
    printf("Rules (block rules win; firewall explain says which one decides):\n");
    for (uint32_t i = 0; i < r->rules_written; i++)
        print_rule(record_rule(r, i), now, (r->flags & NET_FW_REPORT_REDACTED) != 0);
    if (r->rule_count > r->rules_written)
        printf("  ... and %u more\n", r->rule_count - r->rules_written);
    return 0;
}

/* K422: each adapter with a network, with its own profile ("  eth0:
 * Home - wired, gateway ..."). Version 1 of the record (an older kernel)
 * has only the first network: said as before. */
static bool has_adapters(const struct net_fw_report *r)
{
    return r->version >= 2 && r->size >= NET_FW_REPORT_SIZE_V2;
}

static void print_adapters(const struct net_fw_report *r)
{
    for (uint32_t i = 0; i < r->adapter_count && i < NET_ADAPTERS_MAX; i++) {
        const struct net_fw_adapter_profile *a = &r->adapters[i];
        printf("  %.8s: %s - ", a->ifname[0] ? a->ifname : "?",
               a->profile == NET_FW_PROFILE_HOME ? "Home" : "Public");
        print_network(&a->network);
        printf("\n");
    }
}

static int status(void)
{
    int err;
    const struct net_fw_report *r = read_record(&err);
    if (r == NULL)
        return complain(err, "status");
    bool home = r->profile == NET_FW_PROFILE_HOME;
    if (r->flags & NET_FW_ENABLED)
        printf("The firewall is ON: other machines reach only what the rules allow.\n");
    else
        printf("The firewall is OFF: every port is open (block rules still hold).\n");
    if (has_adapters(r) && r->adapter_count > 0) {
        /* Each adapter is judged by its own network (K422). */
        printf("Profile, each adapter by its own network:\n");
        print_adapters(r);
        if (r->adapter_count > 1)
            printf("  (where the adapter can't be known: %s, the strictest)\n",
                   home ? "Home" : "Public");
    } else {
        printf("Profile: %s", home ? "Home" : "Public");
        if (r->networks_up == 0)
            printf(" (no network)");
        else {
            printf(" - ");
            print_network(&r->network);
            if (r->networks_up > 1)
                printf(" and %u more", r->networks_up - 1);
        }
        printf("\n");
    }
    if (!home)
        printf("  A Public network gets nothing in but what a rule for Public allows, and no "
               "pings.\n  At home? As root: firewall network home\n");
    printf("Pings from other machines: %s\n",
           !(r->flags & NET_FW_ENABLED) ? "answered (the firewall is off)"
           : !home ? "not answered (Public)"
           : (r->flags & NET_FW_PING) ? "answered" : "not answered");
    if (r->flags & NET_FW_STRICT)
        printf("Strict: every app needs an outgoing allow rule.\n");
    if ((r->flags & NET_FW_FORCED) && (r->flags & NET_FW_RESTORED))
        printf("NOTE: firewall.conf was damaged (or edited by hand); the firewall failed safe "
               "(on, no pings, strict as needed) and gave back the block rules it had lost "
               "from its last good copy. Check the rules; your next `firewall` change writes "
               "the file whole again.\n");
    else if (r->flags & NET_FW_FORCED)
        printf("NOTE: firewall.conf was damaged (or edited by hand); the firewall failed safe "
               "(on, no pings, strict as needed). Check the rules: no last good copy could "
               "give back a block rule the damage cost.\n");
    rules();
    printf("Dropped: %lu TCP, %lu UDP, %lu ping(s); let in by a rule: %lu; stopped by block "
           "rules: %lu in, %lu out; apps refused: %lu\n",
           (unsigned long)r->dropped_tcp, (unsigned long)r->dropped_udp,
           (unsigned long)r->dropped_icmp, (unsigned long)r->allowed,
           (unsigned long)r->blocked_in, (unsigned long)r->blocked_out,
           (unsigned long)r->app_refused);
    struct net_fw_status st;
    if (firewall_status(&st) == 0)
        printf("Rules kept in: %s%s%s\n", st.store,
               (st.flags & NET_FW_LOADED) ? "" : " (not read yet)",
               (st.flags & NET_FW_UNSAVED) ? " (a change is not saved yet)" : "");
    return 0;
}

/* The words from argv[first] on, as one line of text. */
static bool join(int argc, char **argv, int first, char *text, size_t size)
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
    return true;
}

static int add_rule(int argc, char **argv)
{
    char text[256];
    struct net_fw_rule2 rule;
    /* argv[1] is "allow" or "block": the rule's own first word. */
    if (argc < 3 || !join(argc, argv, 1, text, sizeof text) ||
        !net_fw_rule2_parse(text, &rule)) {
        printf("firewall: a rule is\n"
               "  allow|block [in|out|both] [tcp|udp|any [PORT[-LAST]]]\n"
               "        [from|to|with ADDRESS[/BITS]] [app NAME] [profile home|public|all]\n"
               "        [for N(s|m|h|d)]\n"
               "e.g. firewall allow tcp 8080, firewall block both with 10.0.0.5,\n"
               "     firewall allow out tcp 443 app mail (an app with outgoing rules gets\n"
               "     only those: remember its DNS, e.g. allow out udp 53 app mail)\n");
        return 1;
    }
    int64_t id = firewall_rule_add(&rule);
    if (id < 0)
        return complain((int)id, argv[1]);
    net_fw_rule2_format(&rule, text, sizeof text);
    printf("Rule #%ld: %s\n", (long)id, text);
    return 0;
}

static int remove_rule(int argc, char **argv)
{
    uint32_t id = 0;
    const char *p = argc == 3 ? argv[2] : "";
    if (argc == 3 && net_fw_number(&p, 0xFFFFFFFu, &id) && *p == '\0' && id != 0) {
        int err = firewall_rule_remove(id);
        if (err < 0)
            return complain(err, "remove ID");
        printf("Rule #%u is gone.\n", id);
        return 0;
    }
    /* A rule's text: the one rule that says exactly that. "tcp 80" is
     * G7's way to say "allow in tcp 80". */
    char text[256];
    struct net_fw_rule2 want;
    if (argc < 3 || !join(argc, argv, 2, text, sizeof text)) {
        printf("usage: firewall remove ID | RULE (see: firewall rules)\n");
        return 1;
    }
    if (!net_fw_rule2_parse(text, &want)) {
        char longer[264];
        snprintf(longer, sizeof longer, "allow %s", text);
        if (!net_fw_rule2_parse(longer, &want)) {
            printf("firewall: not a rule: %s (see: firewall rules)\n", text);
            return 1;
        }
    }
    int err;
    const struct net_fw_report *r = read_record(&err);
    if (r == NULL)
        return complain(err, "remove");
    for (uint32_t i = 0; i < r->rules_written; i++) {
        const struct net_fw_rule2 *have = record_rule(r, i);
        if (net_fw_rule2_same(have, &want)) {
            err = firewall_rule_remove(have->id);
            if (err < 0)
                return complain(err, "remove RULE");
            net_fw_rule2_format(&want, text, sizeof text);
            printf("Rule #%u is gone: %s\n", have->id, text);
            return 0;
        }
    }
    return complain(-ENOENT, "remove");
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
        "allowed from some networks or for some programs only (see: firewall rules)",
    };
    printf("%s port %u: %s\n", argv[2], port, answer <= 2 ? words[answer] : "?");
    return 0;
}

static int explain(int argc, char **argv)
{
    static struct net_fw_explain e;
    memset(&e, 0, sizeof e);
    e.direction = NET_FW_IN;
    int i = 2;
    const char *proto = argc > i ? argv[i++] : "";
    if (strcmp(proto, "tcp") == 0)
        e.protocol = NET_FW_PROTO_TCP;
    else if (strcmp(proto, "udp") == 0)
        e.protocol = NET_FW_PROTO_UDP;
    else if (strcmp(proto, "ping") == 0 || strcmp(proto, "icmp") == 0)
        e.protocol = NET_FW_PROTO_ICMP;
    /* ADDRESS[:PORT] */
    char address[32];
    const char *where = argc > i ? argv[i++] : "";
    size_t len = 0;
    while (where[len] != '\0' && where[len] != ':' && len + 1 < sizeof address) {
        address[len] = where[len];
        len++;
    }
    address[len] = '\0';
    bool ok = e.protocol != 0 && net_parse_ipv4(address, &e.peer);
    uint32_t port = 0;
    if (ok && where[len] == ':') {
        const char *p = where + len + 1;
        ok = net_fw_number(&p, 65535, &port) && *p == '\0' && port != 0 &&
             e.protocol != NET_FW_PROTO_ICMP;
    } else if (ok) {
        ok = where[len] == '\0' && e.protocol == NET_FW_PROTO_ICMP;
    }
    e.port = (uint16_t)port;
    for (; ok && i < argc; i++) {
        if (strcmp(argv[i], "in") == 0)
            e.direction = NET_FW_IN;
        else if (strcmp(argv[i], "out") == 0)
            e.direction = NET_FW_OUT;
        else if (strcmp(argv[i], "reply") == 0)
            e.flags |= NET_FW_EXPLAIN_REPLY;
        else if (strcmp(argv[i], "app") == 0 && i + 1 < argc &&
                 strlen(argv[i + 1]) < sizeof e.app)
            strlcpy(e.app, argv[++i], sizeof e.app);
        else
            ok = false;
    }
    if (!ok) {
        printf("usage: firewall explain tcp|udp ADDRESS:PORT [in|out] [app NAME] [reply]\n"
               "       firewall explain ping ADDRESS [in|out]\n"
               "  in (the default): ADDRESS is the other machine, PORT ours;\n"
               "  out: ADDRESS:PORT is where a program here connects to.\n");
        return 1;
    }
    int err = firewall_explain(&e);
    if (err < 0)
        return complain(err, "explain");
    printf("%s\n", e.text);
    return 0;
}

/* The network on adapter `name` now, as the record has it (root sees
 * the gateway's MAC and the name): what NET_FW_NETWORK_SET marks without
 * NET_FW_NETWORK_CURRENT. 0, or an error said here. */
static int network_on(const char *name, struct net_fw_network *out)
{
    int err;
    const struct net_fw_report *r = read_record(&err);
    if (r == NULL)
        return complain(err, "network");
    if (!has_adapters(r)) {
        printf("firewall: this kernel has one profile for every adapter (no ADAPTER)\n");
        return 1;
    }
    for (uint32_t i = 0; i < r->adapter_count && i < NET_ADAPTERS_MAX; i++) {
        const struct net_fw_adapter_profile *a = &r->adapters[i];
        if (strncmp(a->ifname, name, sizeof a->ifname) != 0 || strlen(name) >= sizeof a->ifname)
            continue;
        if (a->network.flags & NET_FW_NETWORK_MAC_HIDDEN)
            return complain(-EPERM, "network home|public");
        if (a->network.flags & NET_FW_NETWORK_UNKNOWN) {
            printf("firewall: the network on %s can't be known yet (no gateway, or its MAC "
                   "address isn't learned yet: try again in a moment)\n", name);
            return 1;
        }
        memset(out, 0, sizeof *out);
        memcpy(out->gateway_mac, a->network.gateway_mac, sizeof out->gateway_mac);
        out->ssid_len = a->network.ssid_len;
        memcpy(out->ssid, a->network.ssid, sizeof out->ssid);
        return 0;
    }
    printf("firewall: %s has no network now (see: firewall network)\n", name);
    return 1;
}

static int network(int argc, char **argv)
{
    if (argc == 3 || argc == 4) {
        struct net_fw_network n;
        memset(&n, 0, sizeof n);
        n.flags = NET_FW_NETWORK_CURRENT;
        if (argc == 4) {
            int bad = network_on(argv[3], &n);  /* that adapter's only (K422) */
            if (bad != 0)
                return bad;
        }
        if (strcmp(argv[2], "home") == 0)
            n.profile = NET_FW_PROFILE_HOME;
        else if (strcmp(argv[2], "public") == 0 || strcmp(argv[2], "forget") == 0)
            n.profile = NET_FW_PROFILE_PUBLIC;
        else {
            printf("usage: firewall network [home | public [ADAPTER]]\n");
            return 1;
        }
        int err = firewall_network_set(&n);
        if (err == -ENOENT && n.profile == NET_FW_PROFILE_HOME) {
            printf("firewall: no network that can be known yet (no gateway, or its MAC "
                   "address isn't learned yet: try again in a moment)\n");
            return 1;
        }
        if (err < 0)
            return complain(err, "network home|public");
        printf(n.profile == NET_FW_PROFILE_HOME
               ? "This network is Home now: Home rules hold on the adapter on it, pings as "
                 "`firewall ping` says.\n"
               : "This network is forgotten: Public (nothing in, no pings).\n");
        return 0;
    }
    if (argc != 2) {
        printf("usage: firewall network [home | public [ADAPTER]]\n");
        return 1;
    }
    int err;
    const struct net_fw_report *r = read_record(&err);
    if (r == NULL)
        return complain(err, "network");
    if (has_adapters(r) && r->adapter_count > 0) {
        printf("Each adapter's network and profile:\n");
        print_adapters(r);
    } else if (r->networks_up == 0) {
        printf("Profile: Public\nNo network.\n");
    } else {
        printf("Profile: %s\n", r->profile == NET_FW_PROFILE_HOME ? "Home" : "Public");
        printf("The network now: ");
        print_network(&r->network);
        printf("\n");
    }
    static struct net_fw_network homes[NET_FW_NETWORKS_MAX];
    int n = firewall_networks(homes, NET_FW_NETWORKS_MAX);
    if (n == -EPERM) {
        printf("Home networks: %u (their names: root and the person logged in)\n",
               r->networks_known);
        return 0;
    }
    if (n < 0)
        return complain(n, "network");
    printf("Home networks: %d\n", n);
    for (int i = 0; i < n && i < NET_FW_NETWORKS_MAX; i++) {
        printf("  ");
        print_network(&homes[i]);
        printf("\n");
    }
    return 0;
}

/* The record as key=value lines: one fact per line, stable names, for
 * scripts and agents (the binary record is NET_FW_REPORT). */
static int report(void)
{
    int err;
    const struct net_fw_report *r = read_record(&err);
    if (r == NULL)
        return complain(err, "report");
    printf("version=%u\n", r->version);
    printf("enabled=%d\nping=%d\nstrict=%d\nforced=%d\nloaded=%d\nunsaved=%d\nredacted=%d\n",
           !!(r->flags & NET_FW_ENABLED), !!(r->flags & NET_FW_PING),
           !!(r->flags & NET_FW_STRICT), !!(r->flags & NET_FW_FORCED),
           !!(r->flags & NET_FW_LOADED), !!(r->flags & NET_FW_UNSAVED),
           !!(r->flags & NET_FW_REPORT_REDACTED));
    printf("restored=%d\n", !!(r->flags & NET_FW_RESTORED));     /* K419 */
    printf("profile=%s\nprofile_since_ms=%lu\nprofile_changes=%lu\n",
           r->profile == NET_FW_PROFILE_HOME ? "home" : "public",
           (unsigned long)r->profile_since_ms, (unsigned long)r->profile_changes);
    printf("networks_up=%u\nnetworks_known=%u\nnetwork_pending=%d\n", r->networks_up,
           r->networks_known, !!(r->flags & NET_FW_NETWORK_PENDING));
    /* K422: each adapter's own profile (version 2). */
    if (has_adapters(r)) {
        printf("adapters=%u\n", r->adapter_count);
        for (uint32_t i = 0; i < r->adapter_count && i < NET_ADAPTERS_MAX; i++) {
            const struct net_fw_adapter_profile *a = &r->adapters[i];
            printf("adapter.%u.name=%.8s\nadapter.%u.index=%u\nadapter.%u.profile=%s\n"
                   "adapter.%u.profile_since_ms=%lu\nadapter.%u.wireless=%d\n", i, a->ifname,
                   i, a->adapter, i, a->profile == NET_FW_PROFILE_HOME ? "home" : "public", i,
                   (unsigned long)a->profile_since_ms, i,
                   !!(a->network.flags & NET_FW_NETWORK_WIRELESS));
        }
    }
    if (r->networks_up > 0) {
        printf("network.wireless=%d\nnetwork.gateway=",
               !!(r->network.flags & NET_FW_NETWORK_WIRELESS));
        print_address(r->network.gateway);
        printf("\n");
        if (!(r->network.flags & (NET_FW_NETWORK_MAC_HIDDEN | NET_FW_NETWORK_UNKNOWN)))
            printf("network.gateway_mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
                   r->network.gateway_mac[0], r->network.gateway_mac[1],
                   r->network.gateway_mac[2], r->network.gateway_mac[3],
                   r->network.gateway_mac[4], r->network.gateway_mac[5]);
        if (r->network.ssid_len > 0) {
            printf("network.ssid=");
            print_ssid(&r->network);
            printf("\n");
        }
    }
    printf("dropped_tcp=%lu\ndropped_udp=%lu\ndropped_icmp=%lu\nallowed=%lu\n",
           (unsigned long)r->dropped_tcp, (unsigned long)r->dropped_udp,
           (unsigned long)r->dropped_icmp, (unsigned long)r->allowed);
    printf("blocked_in=%lu\nblocked_out=%lu\napp_refused=%lu\nrules_ended=%lu\n",
           (unsigned long)r->blocked_in, (unsigned long)r->blocked_out,
           (unsigned long)r->app_refused, (unsigned long)r->rules_ended);
    printf("uptime_ms=%lu\nrules=%u\n", (unsigned long)r->uptime_ms, r->rule_count);
    for (uint32_t i = 0; i < r->rules_written; i++) {
        const struct net_fw_rule2 *rule = record_rule(r, i);
        char text[NET_FW_RULE2_TEXT_MAX];
        struct net_fw_rule2 shown = *rule;
        shown.duration_s = 0;
        net_fw_rule2_format(&shown, text, sizeof text);
        printf("rule.%u=id=%u hits=%lu last_used_ms=%lu expires_ms=%lu temporary=%d text=\"%s\"\n",
               i, rule->id, (unsigned long)rule->hits, (unsigned long)rule->last_used_ms,
               (unsigned long)rule->expires_ms, !!(rule->flags & NET_FW_RULE_TEMPORARY), text);
    }
    return 0;
}

/* The scan and flood guard's settings (K413; src/net/fwguard.h). */
static int guard(int argc, char **argv)
{
    if (argc == 2) {
        struct net_guard_status st;
        int err = net_guard_status(&st);
        if (err < 0)
            return complain(err, "guard");
        if (st.version < 3) {
            printf("firewall: this kernel's guard has no switch or allow-list\n");
            return 1;
        }
        printf("The scan and flood guard is %s.\n", (st.flags & NET_GUARD_STATUS_OFF)
               ? "OFF: no machine is blocked for scanning or flooding"
               : "on: a machine that scans or floods this one is blocked for a while");
        if (st.allow_count == 0) {
            printf("Allow-list: empty (every machine is counted).\n");
        } else {
            printf("Allow-list (never counted, never blocked):\n");
            for (uint32_t i = 0; i < st.allow_count && i < NET_GUARD_ALLOW_MAX; i++) {
                printf("  ");
                print_address(st.allow[i].address);
                printf("/%u\n", st.allow[i].prefix);
            }
            printf("%lu packet(s) from them not counted since boot.\n",
                   (unsigned long)st.allowed);
        }
        printf("Who is blocked now: net guard. Root changes this: firewall guard on|off, "
               "firewall guard allow|remove ADDRESS[/BITS].\n");
        return 0;
    }
    struct net_guard_change change;
    memset(&change, 0, sizeof change);
    const char *what = argv[2];
    int on;
    if (argc == 3 && on_off(what, &on) == 0) {
        change.op = on ? NET_GUARD_SET_ON : NET_GUARD_SET_OFF;
    } else if (argc == 4 && (strcmp(what, "allow") == 0 || strcmp(what, "remove") == 0)) {
        change.op = what[0] == 'a' ? NET_GUARD_SET_ALLOW_ADD : NET_GUARD_SET_ALLOW_REMOVE;
        const char *p = argv[3];
        if (!net_fw_take_network(&p, &change.allow.address, &change.allow.prefix) ||
            *p != '\0') {
            printf("firewall: '%s' is not an address or a network (a.b.c.d or a.b.c.d/BITS)\n",
                   argv[3]);
            return 2;
        }
        if (!net_guard_allow_valid(&change.allow)) {
            printf("firewall: '%s' can't be on the allow-list (no /0 - that is `firewall "
                   "guard off` - no loopback)\n", argv[3]);
            return 2;
        }
    } else {
        printf("usage: firewall guard [on | off | allow ADDRESS[/BITS] | remove ADDRESS[/BITS]]\n");
        return 1;
    }
    int err = net_guard_set(&change);
    if (err == -EPERM) {
        printf("firewall: only root may change the guard, and never an agent (try: sudo "
               "firewall guard ...)\n");
        return 1;
    }
    if (err == -EEXIST) {
        printf("firewall: that network is on the allow-list already\n");
        return 1;
    }
    if (err == -ENOENT) {
        printf("firewall: that network is not on the allow-list (see: firewall guard)\n");
        return 1;
    }
    if (err == -ENOSPC) {
        printf("firewall: the allow-list is full (%d networks)\n", NET_GUARD_ALLOW_MAX);
        return 1;
    }
    if (err < 0)
        return complain(err, "guard");
    if (change.op == NET_GUARD_SET_ON)
        printf("The guard is on.\n");
    else if (change.op == NET_GUARD_SET_OFF)
        printf("The guard is OFF: every block is lifted, and nothing is counted until "
               "`firewall guard on`.\n");
    else {
        /* The network as the kernel keeps it (bits past the prefix off). */
        printf(change.op == NET_GUARD_SET_ALLOW_ADD ? "The guard never counts or blocks "
                                                    : "The guard counts ");
        print_address(change.allow.address);
        printf(change.op == NET_GUARD_SET_ALLOW_ADD
               ? "/%u now (its blocks there are lifted).\n" : "/%u again.\n",
               change.allow.prefix);
    }
    return 0;
}

static int usage(void)
{
    printf("usage: firewall [status | rules | allow RULE | block RULE | remove ID|RULE |\n"
           "                 explain PROTO ADDRESS[:PORT] [in|out] [app NAME] [reply] |\n"
           "                 network [home|public] | ping on|off | strict on|off | on | off |\n"
           "                 report | drops | check tcp|udp PORT | clear |\n"
           "                 guard [on|off | allow ADDRESS[/BITS] | remove ADDRESS[/BITS]] |\n"
           "                 pins | pin gateway ADAPTER | pin ADDRESS MAC ADAPTER | unpin N]\n"
           "  RULE: allow|block [in|out|both] [tcp|udp|any [PORT[-LAST]]]\n"
           "        [from|to|with ADDRESS[/BITS]] [app NAME] [profile home|public|all]\n"
           "        [for N(s|m|h|d)]\n");
    return 1;
}

/* ------------------------------------------------------ ARP pins (K807) -- */

static void print_mac(const uint8_t *m)
{
    printf("%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

/* "aa:bb:cc:dd:ee:ff" (or with '-'), hex digits either case. */
static bool parse_mac(const char *text, uint8_t out[6])
{
    for (int i = 0; i < 6; i++) {
        unsigned value = 0;
        for (int d = 0; d < 2; d++) {
            char c = *text++;
            int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                  : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (v < 0)
                return false;
            value = value * 16 + (unsigned)v;
        }
        out[i] = (uint8_t)value;
        if (i < 5 && *text != ':' && *text != '-')
            return false;
        if (i < 5)
            text++;
    }
    return *text == '\0';
}

/* The number of adapter `name` ("eth0"), from the record; -1 said here. */
static int adapter_number(const char *name, uint32_t *out)
{
    int err;
    const struct net_fw_report *r = read_record(&err);
    if (r == NULL)
        return complain(err, "pin");
    for (uint32_t i = 0; has_adapters(r) && i < r->adapter_count && i < NET_ADAPTERS_MAX; i++) {
        const struct net_fw_adapter_profile *a = &r->adapters[i];
        if (strlen(name) < sizeof a->ifname && strncmp(a->ifname, name, sizeof a->ifname) == 0) {
            *out = a->adapter;
            return 0;
        }
    }
    printf("firewall: %s has no network now (see: firewall network)\n", name);
    return 1;
}

static int pin_complain(int err)
{
    if (err == -EPERM)
        printf("firewall: only root may pin or unpin a MAC, and never an agent (try: sudo "
               "firewall pin ...)\n");
    else if (err == -ENOENT)
        printf("firewall: nothing to pin there yet - no such adapter on a network, no "
               "gateway, Wi-Fi not connected, or the MAC not learned yet or being checked "
               "(try again in a moment)\n");
    else if (err == -EEXIST)
        printf("firewall: that address is pinned on that network already (unpin it first: "
               "a pin changes only in two steps)\n");
    else if (err == -ENOSPC)
        printf("firewall: too many pins (at most %d)\n", NET_ARP_PINS_MAX);
    else if (err == -EINVAL)
        printf("firewall: not an address or MAC a machine can have (no broadcast, "
               "multicast, loopback or zero)\n");
    else
        return complain(err, "pin");
    return 1;
}

static int pins_list(void)
{
    static struct net_arp_pin list[NET_ARP_PINS_MAX];
    int n = arp_pins(list, NET_ARP_PINS_MAX);
    if (n == -EPERM) {
        printf("firewall: the pins are root's and the person's logged in to see\n");
        return 1;
    }
    if (n < 0)
        return complain(n, "pins");
    if (n == 0) {
        printf("No pinned ARP entries. Root pins the gateway of a network it knows with "
               "`firewall pin gateway ADAPTER`.\n");
        return 0;
    }
    printf("Pinned ARP entries (only the pinned MAC is believed for the address on its "
           "network):\n");
    for (int i = 0; i < n && i < NET_ARP_PINS_MAX; i++) {
        const struct net_arp_pin *p = &list[i];
        printf("  %d. ", i + 1);
        print_address(p->address);
        printf(p->address == p->gateway ? " (the gateway) " : " ");
        if (p->flags & NET_ARP_PIN_MAC_HIDDEN)
            printf("= (MAC: root only)");
        else {
            printf("= ");
            print_mac(p->mac);
        }
        printf(" on the %s network of gateway ", p->ssid_len > 0 ? "Wi-Fi" : "wired");
        print_address(p->gateway);
        if (p->ssid_len > 0)
            printf(" \"%.*s\"", (int)p->ssid_len, (const char *)p->ssid);
        printf(p->flags & NET_ARP_PIN_ACTIVE ? ", holds now (adapter %u)" : ", not here now",
               p->adapter);
        printf("\n");
        if (p->refused > 0) {
            printf("     %lu claim(s) by another MAC refused", (unsigned long)p->refused);
            if (!(p->flags & NET_ARP_PIN_MAC_HIDDEN)) {
                printf(", the last by ");
                print_mac(p->last_claimant);
            }
            printf(" - someone pretending, or another network whose gateway has the same "
                   "address\n");
        }
    }
    return 0;
}

static int pin(int argc, char **argv)
{
    struct net_arp_pin p;
    memset(&p, 0, sizeof p);
    p.flags = NET_ARP_PIN_CURRENT;
    if (argc == 4 && strcmp(argv[2], "gateway") == 0) {
        int bad = adapter_number(argv[3], &p.adapter);
        if (bad != 0)
            return bad;
    } else if (argc == 5) {
        if (!net_parse_ipv4(argv[2], &p.address) || !parse_mac(argv[3], p.mac)) {
            printf("usage: firewall pin gateway ADAPTER | firewall pin ADDRESS MAC ADAPTER\n");
            return 1;
        }
        int bad = adapter_number(argv[4], &p.adapter);
        if (bad != 0)
            return bad;
    } else {
        printf("usage: firewall pin gateway ADAPTER | firewall pin ADDRESS MAC ADAPTER\n");
        return 1;
    }
    int err = arp_pin_set(&p);
    if (err < 0)
        return pin_complain(err);
    printf("Pinned. On this network only that MAC is believed for the address from now on; "
           "see `firewall pins`.\n");
    return 0;
}

static int unpin(int argc, char **argv)
{
    int64_t number = 0;
    if (argc != 3 || !parse_int(argv[2], &number) || number < 1 || number > NET_ARP_PINS_MAX) {
        printf("usage: firewall unpin N   (N from `firewall pins`)\n");
        return 1;
    }
    static struct net_arp_pin list[NET_ARP_PINS_MAX];
    int n = arp_pins(list, NET_ARP_PINS_MAX);
    if (n < 0)
        return pin_complain(n);
    if (number > n) {
        printf("firewall: there is no pin %ld (see: firewall pins)\n", (long)number);
        return 1;
    }
    struct net_arp_pin p;
    memset(&p, 0, sizeof p);
    const struct net_arp_pin *which = &list[number - 1];
    p.flags = NET_ARP_PIN_REMOVE | (which->flags & NET_ARP_PIN_WIRELESS);
    p.gateway = which->gateway;
    p.address = which->address;
    p.ssid_len = which->ssid_len;
    memcpy(p.ssid, which->ssid, sizeof p.ssid);
    int err = arp_pin_set(&p);
    if (err < 0)
        return pin_complain(err);
    printf("Unpinned: ARP's ordinary rules hold for that address again.\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0)
        return status();
    const char *cmd = argv[1];
    if (strcmp(cmd, "allow") == 0 || strcmp(cmd, "block") == 0)
        return add_rule(argc, argv);
    if (strcmp(cmd, "remove") == 0 || strcmp(cmd, "deny") == 0)
        return remove_rule(argc, argv);
    if (strcmp(cmd, "rules") == 0)
        return rules();
    if (strcmp(cmd, "explain") == 0)
        return explain(argc, argv);
    if (strcmp(cmd, "network") == 0)
        return network(argc, argv);
    if (strcmp(cmd, "report") == 0)
        return report();
    if (strcmp(cmd, "drops") == 0)
        return drops();
    if (strcmp(cmd, "check") == 0)
        return check(argc, argv);
    if (strcmp(cmd, "guard") == 0)
        return guard(argc, argv);
    if (strcmp(cmd, "pins") == 0 && argc == 2)
        return pins_list();
    if (strcmp(cmd, "pin") == 0)
        return pin(argc, argv);
    if (strcmp(cmd, "unpin") == 0)
        return unpin(argc, argv);
    if (strcmp(cmd, "clear") == 0) {
        int err = firewall_clear();
        if (err < 0)
            return complain(err, "clear");
        printf("The counters are zero and the list of dropped packets is empty now.\n");
        return 0;
    }
    int on;
    if (strcmp(cmd, "ping") == 0 || strcmp(cmd, "strict") == 0) {
        if (argc != 3 || on_off(argv[2], &on) < 0)
            return usage();
        bool ping = cmd[0] == 'p';
        int err = firewall_set(ping ? NET_FW_OPT_PING : NET_FW_OPT_STRICT, on);
        if (err < 0)
            return complain(err, ping ? "ping on|off" : "strict on|off");
        if (ping)
            printf(on ? "Pings are answered now on Home networks (never on Public ones).\n"
                      : "Pings are not answered now.\n");
        else
            printf(on ? "Strict: every app needs an outgoing allow rule now.\n"
                      : "Not strict: an app without outgoing rules may connect (as its "
                        "app.conf says).\n");
        return 0;
    }
    if (argc == 2 && on_off(cmd, &on) == 0) {
        int err = firewall_set(NET_FW_OPT_ENABLED, on);
        if (err < 0)
            return complain(err, cmd);
        printf(on ? "The firewall is on.\n"
                  : "The firewall is OFF: every port is open to the network (block rules "
                    "still hold).\n");
        return 0;
    }
    return usage();
}
