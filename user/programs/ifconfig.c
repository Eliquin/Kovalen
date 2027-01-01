/*
 * ifconfig - show the network adapters: link, MAC and IPv4 addresses,
 * counters. (Also `net`: the same.)
 *
 *   ifconfig          every adapter, and network cards without a driver
 *   net status        the network as one record (NET_REPORT), one
 *                     `name=value` per line - for scripts and assistants
 *   net log           every program's connections (NET_CONN_LOG2): what
 *                     went where, how much, when. Root sees every
 *                     account's, others their own (G7, "no hidden network
 *                     transfers")
 *   net off / net on  the network-off switch (root): every adapter and
 *                     Wi-Fi down in one step; loopback keeps working
 *   net guard         the firewall's scan and flood guard (G7b): who is
 *                     blocked, why, for how long still; its counters
 *   net unblock ADDR  lift the guard's block on ADDR ("all": every
 *                     source) - root
 *   net apps          each app's network use since boot, and its cap
 *                     (root and the person logged in)
 *   net cap APP SIZE  cap APP at SIZE bytes an hour (1500000, 500k, 20m,
 *                     2g; "off" takes it away; APP "(system)" is the
 *                     system's own programs) - root. Over it the app's
 *                     sends fail; it gets what it already asked for
 *
 *   ifconfig --json   the adapter listing as one JSON object (K1790; the
 *                     keys: docs/JSON_OUTPUT.md). Only the listing: the
 *                     other words have their own forms (`net status` is
 *                     name=value lines) and refuse --json
 *
 * The addresses come from DHCP by themselves (src/net/). Everything comes
 * from one system call, SYS_NET (abi/net.h): NET_STATUS for the summary,
 * NET_INFO for each adapter, NET_REPORT, NET_CONN_LOG and NET_OFF, and
 * G7b's NET_GUARD_* and NET_APP_*. The JSON is built from the very same
 * answers as the text, so it shows a caller nothing the text doesn't: a
 * MAC the kernel hides from this account is null there too.
 */
#include "command.h"

static struct command c = {
    .name = "ifconfig",
    .usage = "ifconfig | net [status | log | off | on | guard | unblock ADDRESS|all | apps |\n"
             "                cap APP SIZE|off]",
    .about = "The network adapters: link, MAC and IPv4 addresses, counters. 'net' words:\n"
             "  status   the network as name=value lines\n"
             "  log      every program's connections (root: every account's)\n"
             "  off, on  the network switch (root)\n"
             "  guard    the firewall's scan and flood guard; unblock ADDRESS|all (root)\n"
             "  apps     each app's network use; cap APP SIZE|off (root)\n"
             "--json is for the adapter listing only.",
    .options = COMMAND_JSON,
};

static void print_ipv4(const char *label, uint32_t a)
{
    printf("%s%u.%u.%u.%u", label, a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF);
}

static int prefix(uint32_t netmask)
{
    int bits = 0;
    while (netmask & 0x80000000u) {
        bits++;
        netmask <<= 1;
    }
    return bits;
}

/* 1234567 -> "1.2 MB" */
static void print_bytes(uint64_t bytes)
{
    if (bytes < 10000)
        printf("%lu B", (unsigned long)bytes);
    else if (bytes < 10000000)
        printf("%lu.%lu KB", (unsigned long)(bytes / 1000), (unsigned long)(bytes % 1000 / 100));
    else
        printf("%lu.%lu MB", (unsigned long)(bytes / 1000000),
               (unsigned long)(bytes % 1000000 / 100000));
}

static void print_adapter(const struct net_adapter_info *a)
{
    printf("%s: %s  [PCI %s, driver %s]\n", a->ifname, a->name, a->location, a->driver);
    if (a->flags & NET_ADAPTER_LINK_UP)
        printf("    link   up, %u Mbit/s, %s duplex\n", a->speed_mbps,
               (a->flags & NET_ADAPTER_FULL_DUPLEX) ? "full" : "half");
    else
        printf("    link   down: no cable, or the other end is switched off\n");
    if (a->flags & NET_ADAPTER_MAC_HIDDEN)
        printf("    MAC    (root only)\n");
    else
        printf("    MAC    %02x:%02x:%02x:%02x:%02x:%02x\n", a->mac[0], a->mac[1], a->mac[2],
               a->mac[3], a->mac[4], a->mac[5]);
    if (a->flags & NET_ADAPTER_IPV4) {
        print_ipv4("    IPv4   ", a->ipv4);
        printf("/%d", prefix(a->netmask));
        if (a->gateway)
            print_ipv4("  gateway ", a->gateway);
        if (a->dns)
            print_ipv4("  DNS ", a->dns);
        if (a->flags & NET_ADAPTER_DHCP) {
            printf("  (DHCP");
            if (a->lease_seconds)
                printf(", lease %u h %u min left", a->lease_seconds / 3600,
                       a->lease_seconds % 3600 / 60);
            printf(")");
        }
        printf("\n");
    } else {
        printf("    IPv4   none%s\n", (a->flags & NET_ADAPTER_LINK_UP)
                                      ? " yet (asking a DHCP server)" : "");
    }
    printf("    RX     %lu packets, ", (unsigned long)a->rx_packets);
    print_bytes(a->rx_bytes);
    printf("; %lu dropped, %lu errors\n", (unsigned long)a->rx_dropped,
           (unsigned long)a->rx_errors);
    printf("    TX     %lu packets, ", (unsigned long)a->tx_packets);
    print_bytes(a->tx_bytes);
    printf("; %lu not sent\n", (unsigned long)a->tx_dropped);
    printf("    %s; link changes since boot: %lu\n",
           (a->flags & NET_ADAPTER_INTERRUPTS) ? "interrupts" : "polling (no interrupts seen)",
           (unsigned long)a->link_changes);
}

/* The DNS servers and domain name DHCP gave (what names are asked of). */
static void print_dns(void)
{
    struct net_dns_info dns;
    if (net_dns(&dns) < 0 || dns.count == 0)
        return;
    printf("\nDNS   ");
    for (uint32_t i = 0; i < dns.count && i < NET_DNS_SERVERS_MAX; i++)
        print_ipv4(" ", dns.servers[i]);
    if (dns.domain[0])
        printf("   domain %s", dns.domain);
    printf("\n");
}

static void ipv4_text(uint32_t a, char *out, size_t size)
{
    snprintf(out, size, "%u.%u.%u.%u", a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF);
}

/* `net status`: NET_REPORT, one `name=value` a line. The names are kept
 * from one version to the next (new ones are only added). */
static int show_report(void)
{
    struct net_report r;
    int err = net_report(&r);
    if (err < 0) {
        printf("net: no network record (%s)\n", error_name(-err));
        return 1;
    }
    static const char *const states[] = { "no-adapter", "unplugged", "link-up", "online" };
    char a[16], b[16], c[16];
    printf("version=%u\n", r.version);
    printf("network=%s\n", (r.flags & NET_REPORT_OFF) ? "off" : "on");
    if (r.flags & NET_REPORT_OFF)
        printf("off_for_s=%lu\n", (unsigned long)((r.uptime_ms - r.off_since_ms) / 1000));
    printf("state=%s\n", r.state <= NET_STATE_ONLINE ? states[r.state] : "?");
    printf("adapters=%u\n", r.adapter_count);
    for (uint32_t i = 0; i < r.adapter_count && i < NET_ADAPTERS_MAX; i++) {
        const struct net_report_adapter *d = &r.adapters[i];
        ipv4_text(d->ipv4, a, sizeof a);
        ipv4_text(d->gateway, b, sizeof b);
        printf("%s.link=%s\n", d->ifname, (d->flags & NET_ADAPTER_LINK_UP) ? "up" : "down");
        printf("%s.speed_mbps=%u\n", d->ifname, d->speed_mbps);
        printf("%s.ipv4=%s/%d\n", d->ifname, a, prefix(d->netmask));
        printf("%s.gateway=%s\n", d->ifname, b);
        printf("%s.dhcp=%s\n", d->ifname, (d->flags & NET_ADAPTER_DHCP) ? "yes" : "no");
        printf("%s.lease_s=%u\n", d->ifname, d->lease_seconds);
        printf("%s.rx_bytes=%lu\n%s.tx_bytes=%lu\n", d->ifname, (unsigned long)d->rx_bytes,
               d->ifname, (unsigned long)d->tx_bytes);
        printf("%s.rx_dropped=%lu\n%s.tx_dropped=%lu\n", d->ifname,
               (unsigned long)d->rx_dropped, d->ifname, (unsigned long)d->tx_dropped);
    }
    printf("primary=%s\n", r.primary < r.adapter_count ? r.adapters[r.primary].ifname : "none");
    printf("dns=");
    for (uint32_t i = 0; i < r.dns_count && i < NET_DNS_SERVERS_MAX; i++) {
        ipv4_text(r.dns_servers[i], c, sizeof c);
        printf("%s%s", i ? "," : "", c);
    }
    printf("\ndomain=%s\n", r.domain);
    static const char *const wifi[] = { "none", "unavailable", "starting", "off",
                                        "disconnected", "connecting", "handshake", "connected" };
    printf("wifi=%s\n", r.wifi_state <= NET_WIFI_CONNECTED ? wifi[r.wifi_state] : "?");
    if (r.wifi_state == NET_WIFI_CONNECTED) {
        printf("wifi.ssid=%s\n", (r.flags & NET_REPORT_SSID_HIDDEN) ? "(hidden: root or the "
               "person logged in)" : r.wifi_ssid);
        printf("wifi.signal_dbm=%d\nwifi.quality=%u\nwifi.channel=%u\n", r.wifi_signal_dbm,
               r.wifi_quality, r.wifi_channel);
    }
    printf("firewall=%s\nfirewall.rules=%u\n", (r.flags & NET_REPORT_FIREWALL_ON) ? "on" : "off",
           r.firewall_rules);
    printf("firewall.dropped_tcp=%lu\nfirewall.dropped_udp=%lu\nfirewall.dropped_icmp=%lu\n",
           (unsigned long)r.firewall_dropped_tcp, (unsigned long)r.firewall_dropped_udp,
           (unsigned long)r.firewall_dropped_icmp);
    printf("apps.sockets_refused=%lu\napps.undeclared=%lu\n", (unsigned long)r.sockets_refused,
           (unsigned long)r.apps_undeclared);
    /* Version 2 (K417): the scan and flood guard. An older kernel writes
     * version 1, and these lines are left out rather than shown as 0. */
    if (r.version >= 2) {
        printf("guard.blocked_now=%u\nguard.tracked=%u\n", r.guard_blocked_now, r.guard_tracked);
        printf("guard.blocks=%lu\nguard.scans=%lu\nguard.floods=%lu\n",
               (unsigned long)r.guard_blocks_started, (unsigned long)r.guard_scans,
               (unsigned long)r.guard_floods);
        printf("guard.dropped_blocked=%lu\nguard.dropped_limited=%lu\nguard.untracked=%lu\n",
               (unsigned long)r.guard_dropped_blocked, (unsigned long)r.guard_dropped_limited,
               (unsigned long)r.guard_untracked);
    }
    return 0;
}

static void print_duration(uint64_t ms)
{
    if (ms < 10000)
        printf("%lu.%lus", (unsigned long)(ms / 1000), (unsigned long)(ms % 1000 / 100));
    else if (ms < 3600000)
        printf("%lum%02lus", (unsigned long)(ms / 60000), (unsigned long)(ms % 60000 / 1000));
    else
        printf("%luh%02lum", (unsigned long)(ms / 3600000), (unsigned long)(ms % 3600000 / 60000));
}

/* `net log`: NET_CONN_LOG2, the ended ones first, then those open; an
 * unconnected UDP socket one line per peer (K409). */
static int show_log(void)
{
    enum { MAX = NET_CONN_LOG2_WRITE_MAX };
    struct net_conn_record_v2 *list = malloc(MAX * sizeof *list);
    if (list == NULL) {
        printf("net: out of memory\n");
        return 1;
    }
    int n = net_conn_log2(list, MAX);
    if (n < 0) {
        printf("net: no connection log (%s)\n", error_name(-n));
        free(list);
        return 1;
    }
    struct net_report r;
    uint64_t now = net_report(&r) == 0 ? r.uptime_ms : 0;
    printf("%-4s %-21s %-21s %9s %9s %8s %8s %6s  %s\n", "", "local", "remote", "in", "out",
           "started", "lasted", "pid", "program (app)");
    for (int i = 0; i < n && i < MAX; i++) {
        const struct net_conn_record *c = &list[i].c;
        char ip[16], local[24], remote[24];
        ipv4_text(c->local_address, ip, sizeof ip);
        snprintf(local, sizeof local, "%s:%u", c->local_address ? ip : "*", c->local_port);
        ipv4_text(c->remote_address, ip, sizeof ip);
        if (c->flags & NET_CONN_LISTEN)
            snprintf(remote, sizeof remote, "(listening)");
        else if (c->flags & NET_CONN_OTHER_PEERS)
            snprintf(remote, sizeof remote, "(other peers)");
        else if (c->remote_address == 0)
            snprintf(remote, sizeof remote, "-");
        else
            snprintf(remote, sizeof remote, "%s:%u%s", ip, c->remote_port,
                     (c->flags & NET_CONN_PEER) ? "~" : "");
        printf("%-4s %-21s %-21s %9lu %9lu ", c->protocol == NET_FW_PROTO_TCP ? "tcp" : "udp",
               local, remote, (unsigned long)c->bytes_in, (unsigned long)c->bytes_out);
        printf("%7lus ", (unsigned long)(c->start_ms / 1000));
        uint64_t end = c->end_ms ? c->end_ms : now;
        if (end >= c->start_ms) {
            print_duration(end - c->start_ms);
            printf("%s", (c->flags & NET_CONN_LIVE) ? "+" : "");
        } else {
            printf("?");
        }
        printf(" %6ld  %s", (long)c->pid, c->program);
        if (c->app[0])
            printf(" (%s)", c->app);
        printf("\n");
    }
    printf("%d record(s): the last %d that ended, then those open ('+'). Times are since "
           "boot; '~' one peer of a UDP socket (its own counts; %d peers a socket, then "
           "the rest together).\n", n, NET_CONN_LOG_MAX, NET_CONN_PEERS_MAX);
    if (n > MAX)
        printf("(only the first %d shown)\n", MAX);
    free(list);
    return 0;
}

static int switch_network(bool off)
{
    int err = net_set_off(off);
    if (err == -EPERM) {
        printf("net: only root may switch the network %s\n", off ? "off" : "on");
        return 1;
    }
    if (err < 0) {
        printf("net: could not switch the network %s (%s)\n", off ? "off" : "on",
               error_name(-err));
        return 1;
    }
    printf(off ? "The network is off: every adapter and Wi-Fi are down. Programs on this "
                 "machine still reach each other (127.0.0.1). 'net on' turns it on.\n"
               : "The network is on again; addresses come from DHCP in a moment.\n");
    return 0;
}

/* ------------------------------------------------- the guard (G7b) -- */

/* "a.b.c.d" -> *out; false for anything else. */
static bool parse_ipv4(const char *text, uint32_t *out)
{
    uint32_t a = 0;
    for (int part = 0; part < 4; part++) {
        if (*text < '0' || *text > '9')
            return false;
        uint32_t v = 0;
        int digits = 0;
        while (*text >= '0' && *text <= '9' && digits < 4) {
            v = v * 10 + (uint32_t)(*text++ - '0');
            digits++;
        }
        if (v > 255 || (*text != (part < 3 ? '.' : '\0')))
            return false;
        if (part < 3)
            text++;
        a = a << 8 | v;
    }
    *out = a;
    return true;
}

static int show_guard(void)
{
    struct net_guard_status st;
    int err = net_guard_status(&st);
    if (err < 0) {
        printf("net: no guard status (%s)\n", error_name(-err));
        return 1;
    }
    enum { MAX = 512 };
    struct net_guard_entry *list = malloc(MAX * sizeof *list);
    if (list == NULL) {
        printf("net: out of memory\n");
        return 1;
    }
    int n = net_guard_list(list, MAX);
    if (n < 0) {
        printf("net: no guard list (%s)\n", error_name(-n));
        free(list);
        return 1;
    }
    printf("The firewall's guard blocks a machine that probes %u closed ports in %u s, or "
           "opens connections faster than %u a second (UDP: %u datagrams) - %u s at "
           "first, twice as long each time after, at most %u min.\n", st.scan_ports,
           st.scan_window_ms / 1000, st.tcp_per_s, st.udp_per_s, st.block_first_ms / 1000,
           st.block_max_ms / 60000);
    if (st.version >= 3 && (st.flags & NET_GUARD_STATUS_OFF))
        printf("Root switched the guard OFF: nothing is counted or blocked (firewall guard on).\n");
    else if (st.version >= 3 && st.allow_count > 0)
        printf("%u network(s) on its allow-list are never counted (firewall guard).\n",
               st.allow_count);
    if (n == 0)
        printf("Nobody is blocked now.\n");
    else
        printf("\n%-16s %-6s %8s %8s %6s %9s\n", "source", "why", "left", "since", "block",
               "dropped");
    for (int i = 0; i < n && i < MAX; i++) {
        const struct net_guard_entry *e = &list[i];
        char who[16];
        ipv4_text(e->address, who, sizeof who);
        printf("%-16s %-6s ", who, e->reason == NET_GUARD_SCAN ? "scan" : "flood");
        print_duration(e->left_ms);
        printf(" %7lus %6u %9lu\n", (unsigned long)(e->since_ms / 1000), e->strikes,
               (unsigned long)e->dropped);
    }
    printf("\nSince boot: %lu block(s) (%lu scan(s), %lu flood(s)); %lu packet(s) from "
           "blocked sources and %lu over a source's rate dropped. %u of %u sources "
           "remembered.\n", (unsigned long)st.blocks_started, (unsigned long)st.scans,
           (unsigned long)st.floods, (unsigned long)st.dropped_blocked,
           (unsigned long)st.dropped_limited, st.tracked, st.table_size);
    /* Version 2 (K497): late segments of connections this machine ended. */
    if (st.version >= 2 && st.stragglers > 0)
        printf("%lu late segment(s) of connections this machine ended were not counted as "
               "probes.\n", (unsigned long)st.stragglers);
    free(list);
    return 0;
}

static int unblock(const char *text)
{
    uint32_t address = 0;
    if (strcmp(text, "all") != 0 && (!parse_ipv4(text, &address) || address == 0)) {
        printf("net: '%s' is not an address (a.b.c.d, or all)\n", text);
        return 2;
    }
    int err = net_guard_unblock(address);
    if (err == -EPERM) {
        printf("net: only root may lift a block\n");
        return 1;
    }
    if (err == -ENOENT) {
        printf("net: %s is not blocked\n", text);
        return 1;
    }
    if (err < 0) {
        printf("net: could not lift the block (%s)\n", error_name(-err));
        return 1;
    }
    printf(address ? "The block on %s is lifted, and its earlier blocks forgotten.\n"
                   : "Every block is lifted%s.\n", address ? text : "");
    return 0;
}

/* ------------------------------------------- each app's use (G7b) -- */

static int show_apps(void)
{
    enum { MAX = 80 };
    struct net_app_usage list[MAX];
    int n = net_app_usage(list, MAX);
    if (n == -EPERM) {
        printf("net: only root and the person logged in see each app's network use\n");
        return 1;
    }
    if (n < 0) {
        printf("net: no app usage (%s)\n", error_name(-n));
        return 1;
    }
    printf("%-32s %10s %10s %10s %10s  %s\n", "app", "in", "out", "local in", "local out",
           "cap (this hour)");
    for (int i = 0; i < n && i < MAX; i++) {
        const struct net_app_usage *u = &list[i];
        printf("%-32s %10lu %10lu %10lu %10lu  ", u->app, (unsigned long)u->bytes_in,
               (unsigned long)u->bytes_out, (unsigned long)u->local_in,
               (unsigned long)u->local_out);
        if (u->flags & NET_APP_CAPPED) {
            print_bytes(u->hour_used);
            printf(" of ");
            print_bytes(u->cap_bytes);
            printf(", ");
            print_duration(u->hour_left_ms);
            printf(" left%s", (u->flags & NET_APP_OVER_CAP) ? ": OVER, sends fail" : "");
            if (u->sends_refused)
                printf(" (%lu refused)", (unsigned long)u->sends_refused);
        } else {
            printf("-");
        }
        printf("\n");
    }
    printf("Bytes since boot, every process of each app together; 'local' is loopback "
           "(never capped).\n");
    return 0;
}

/* "1500000", "500k", "20m", "2g" (powers of 1000) -> *out. */
static bool parse_size(const char *text, uint64_t *out)
{
    uint64_t v = 0;
    const char *p = text;
    if (*p < '0' || *p > '9')
        return false;
    while (*p >= '0' && *p <= '9') {
        if (v > (UINT64_MAX - 9) / 10)
            return false;
        v = v * 10 + (uint64_t)(*p++ - '0');
    }
    uint64_t unit = 1;
    if (*p == 'k' || *p == 'K')
        unit = 1000;
    else if (*p == 'm' || *p == 'M')
        unit = 1000000;
    else if (*p == 'g' || *p == 'G')
        unit = 1000000000;
    if (unit != 1)
        p++;
    if (*p != '\0' || v > UINT64_MAX / unit)
        return false;
    *out = v * unit;
    return true;
}

static int set_cap(const char *app, const char *size)
{
    uint64_t bytes = 0;
    if (strcmp(size, "off") != 0 && (!parse_size(size, &bytes) || bytes == 0)) {
        printf("net: '%s' is not a size (1500000, 500k, 20m, 2g, or off)\n", size);
        return 2;
    }
    int err = net_app_cap(app, bytes);
    if (err == -EPERM)
        printf("net: only root may cap an app\n");
    else if (err == -EINVAL)
        printf("net: '%s' can't be capped at that: an app's name, and at least %u bytes "
               "an hour\n", app, NET_APP_CAP_MIN);
    else if (err == -ENOSPC)
        printf("net: no room for another app's cap\n");
    else if (err == -ENOENT)
        printf("net: %s has no cap\n", app);
    else if (err < 0)
        printf("net: could not cap %s (%s)\n", app, error_name(-err));
    if (err < 0)
        return 1;
    if (bytes == 0) {
        printf("%s has no network cap now.\n", app);
    } else {
        printf("%s may now send and receive ", app);
        print_bytes(bytes);
        printf(" an hour to and from other machines; over it, its sends fail until the "
               "hour starts over. Kept across a restart.\n");
    }
    return 0;
}

/* ------------------------------------------------ --json (K1790) -- */

/* A fixed-size text from the kernel, read only up to its size (a field
 * that fills its buffer has no '\0'). */
static void json_field(const char *key, const char *text, size_t size)
{
    json_string_n(&c, key, text, strnlen(text, size));
}

static void json_ipv4(const char *key, uint32_t a)
{
    char text[16];
    ipv4_text(a, text, sizeof text);
    json_string(&c, key, text);
}

static void json_adapter(const struct net_adapter_info *a)
{
    bool up = (a->flags & NET_ADAPTER_LINK_UP) != 0;
    json_object(&c, NULL);
    json_field("name", a->ifname, sizeof a->ifname);
    json_field("description", a->name, sizeof a->name);
    json_field("pci", a->location, sizeof a->location);
    json_field("driver", a->driver, sizeof a->driver);
    json_bool(&c, "link_up", up);
    if (up) {
        json_uint(&c, "speed_mbps", a->speed_mbps);
        json_bool(&c, "full_duplex", (a->flags & NET_ADAPTER_FULL_DUPLEX) != 0);
    } else {
        json_null(&c, "speed_mbps");
        json_null(&c, "full_duplex");
    }
    bool hidden = (a->flags & NET_ADAPTER_MAC_HIDDEN) != 0;
    json_bool(&c, "mac_hidden", hidden);
    if (hidden) {
        json_null(&c, "mac");
    } else {
        char mac[18];
        snprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x", a->mac[0], a->mac[1],
                 a->mac[2], a->mac[3], a->mac[4], a->mac[5]);
        json_string(&c, "mac", mac);
    }
    if (a->flags & NET_ADAPTER_IPV4) {
        json_ipv4("ipv4", a->ipv4);
        json_uint(&c, "prefix_length", (uint64_t)prefix(a->netmask));
        if (a->gateway)
            json_ipv4("gateway", a->gateway);
        else
            json_null(&c, "gateway");
        if (a->dns)
            json_ipv4("dns_server", a->dns);
        else
            json_null(&c, "dns_server");
    } else {
        json_null(&c, "ipv4");
        json_null(&c, "prefix_length");
        json_null(&c, "gateway");
        json_null(&c, "dns_server");
    }
    bool dhcp = (a->flags & NET_ADAPTER_IPV4) && (a->flags & NET_ADAPTER_DHCP);
    json_bool(&c, "dhcp", dhcp);
    if (dhcp && a->lease_seconds)
        json_uint(&c, "lease_seconds", a->lease_seconds);
    else
        json_null(&c, "lease_seconds");
    json_uint(&c, "rx_packets", a->rx_packets);
    json_uint(&c, "rx_bytes", a->rx_bytes);
    json_uint(&c, "rx_dropped", a->rx_dropped);
    json_uint(&c, "rx_errors", a->rx_errors);
    json_uint(&c, "tx_packets", a->tx_packets);
    json_uint(&c, "tx_bytes", a->tx_bytes);
    json_uint(&c, "tx_dropped", a->tx_dropped);
    json_bool(&c, "interrupts", (a->flags & NET_ADAPTER_INTERRUPTS) != 0);
    json_uint(&c, "link_changes", a->link_changes);
    json_end_object(&c);
}

static int json_listing(void)
{
    struct net_status status;
    int err = net_status(&status);
    if (err < 0) {
        command_error(&c, err, "the kernel has no networking (%s)", error_name(-err));
        return command_end(&c);
    }
    static const char *const states[] = { "no_adapter", "unplugged", "link_up", "online" };
    json_string(&c, "state", status.state <= NET_STATE_ONLINE ? states[status.state]
                                                              : "unknown");
    struct net_report report;
    if (net_report(&report) == 0)
        json_bool(&c, "network_off", (report.flags & NET_REPORT_OFF) != 0);
    else
        json_null(&c, "network_off");           /* not known: never a guess */
    struct net_adapter_info adapters[NET_ADAPTERS_MAX];
    int count = net_info(adapters, NET_ADAPTERS_MAX);
    json_array(&c, "adapters");
    for (int i = 0; i < count && i < NET_ADAPTERS_MAX; i++)
        json_adapter(&adapters[i]);
    json_end_array(&c);
    if (count < 0)
        command_error(&c, count, "can't read the adapters: %s", error_name(-count));
    struct net_dns_info dns;
    if (net_dns(&dns) == 0) {
        json_object(&c, "dns");
        json_array(&c, "servers");
        for (uint32_t i = 0; i < dns.count && i < NET_DNS_SERVERS_MAX; i++) {
            char text[16];
            ipv4_text(dns.servers[i], text, sizeof text);
            json_string(&c, NULL, text);
        }
        json_end_array(&c);
        json_field("domain", dns.domain, sizeof dns.domain);
        json_end_object(&c);
    } else {
        json_null(&c, "dns");
    }
    json_uint(&c, "adapters_without_driver", status.unsupported);
    if (status.unsupported > 0)
        json_field("first_without_driver", status.unsupported_name,
                   sizeof status.unsupported_name);
    else
        json_null(&c, "first_without_driver");
    json_bool(&c, "wifi_without_driver",
              status.unsupported > 0 && (status.flags & NET_STATUS_WIFI_PRESENT));
    return command_end(&c);
}

static int selftest(void)
{
    int failures = 0;
    static char out[16384];
    const char *plain[] = { "ifconfig" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "Network: "),
                  "the listing");
    const char *json[] = { "ifconfig", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_json_whole(out) &&
                            command_contains(out, "{\"command\":\"ifconfig\",\"version\":1,") &&
                            command_contains(out, "\"state\":\"") &&
                            command_contains(out, "\"adapters\":[") &&
                            command_contains(out, "\"ok\":true}"),
                  "--json");
    const char *words[] = { "ifconfig", "--json", "status" };
    COMMAND_CHECK(failures, command_run_capture(words, 3, out, sizeof out) == 2 &&
                            !command_contains(out, "{\"command\""),
                  "--json on another word: exit 2 and no half object");
    printf("ifconfig selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (c.json) {
        if (argc > 1)
            return command_usage(&c, "--json is for the adapter listing only");
        return json_listing();
    }
    if (argc == 2 && strcmp(argv[1], "guard") == 0)
        return show_guard();
    if (argc == 3 && strcmp(argv[1], "unblock") == 0)
        return unblock(argv[2]);
    if (argc == 2 && strcmp(argv[1], "apps") == 0)
        return show_apps();
    if (argc == 4 && strcmp(argv[1], "cap") == 0)
        return set_cap(argv[2], argv[3]);
    if (argc == 2 && strcmp(argv[1], "status") == 0)
        return show_report();
    if (argc == 2 && strcmp(argv[1], "log") == 0)
        return show_log();
    if (argc == 2 && (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "on") == 0))
        return switch_network(strcmp(argv[1], "off") == 0);
    if (argc > 1) {
        printf("usage: net [status | log | off | on | guard | unblock ADDRESS|all | apps |\n"
               "            cap APP SIZE|off]\n");
        return 2;
    }
    struct net_status status;
    if (net_status(&status) < 0) {
        printf("ifconfig: the kernel has no networking\n");
        return 1;
    }
    static const char *const states[] = {
        "no network adapter", "cable unplugged", "connected, no address yet", "online",
    };
    printf("Network: %s\n", status.state <= NET_STATE_ONLINE ? states[status.state] : "?");
    struct net_report report;
    if (net_report(&report) == 0 && (report.flags & NET_REPORT_OFF))
        printf("The network is switched off ('net on' as root turns it on).\n");

    struct net_adapter_info adapters[NET_ADAPTERS_MAX];
    int count = net_info(adapters, NET_ADAPTERS_MAX);
    for (int i = 0; i < count && i < NET_ADAPTERS_MAX; i++) {
        printf("\n");
        print_adapter(&adapters[i]);
    }
    print_dns();
    if (status.unsupported > 0) {
        printf("\n%u network adapter(s) without a driver: %s%s\n", status.unsupported,
               status.unsupported_name, status.unsupported > 1 ? ", ..." : "");
        if (status.flags & NET_STATUS_WIFI_PRESENT)
            printf("(Wi-Fi is not supported by Kovalen; use a network cable.)\n");
    }
    return 0;
}
