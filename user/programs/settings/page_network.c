/*
 * page_network.c - Network: is this computer connected, through what,
 * with which address - does the router answer, and which name servers
 * do your programs ask? The overview above Wi-Fi and Ethernet.
 *
 * WHERE IT COMES FROM (SYS_NET, abi/net.h)
 *   NET_STATUS   the one-line answer (connected / cable unplugged /
 *                getting an address / no adapter / Wi-Fi present but
 *                not supported) and a `generation` that changes whenever
 *                any of it does - the panel's network icon uses the same
 *   NET_INFO     each adapter: here only for the Wi-Fi and Ethernet
 *                summaries (page_ethernet.c shows each adapter in full)
 * Both are read once a second while the page is shown.
 *
 * TEST CONNECTION
 * Pings the router (the gateway DHCP gave): NET_PING sends an ICMP echo
 * and waits for the reply inside the kernel. One echo per step of the
 * event loop, each waiting at most PING_WAIT_MS, PING_GAP_MS apart - so
 * the window is never stuck for more than a tenth of a second, the
 * spinner turns, and the page can be left meanwhile. model.c decides
 * when to stop and what to say (ping_test_record, ping_test_summary).
 *
 * WI-FI AND ETHERNET have pages of their own (sub-pages): here a card
 * each says what it is doing, with the radio switch and a way there.
 * The FIREWALL is under Privacy & Security (page_firewall.c).
 *
 * DNS SERVERS (user/include/dns.h)
 * The name servers in use - DHCP's (NET_DNS), with the domain it named -
 * or your own: "Custom" and a list like "1.1.1.1, 9.9.9.9", kept as
 * [dns] mode and servers in the "network" settings, which the resolver
 * every program uses (user/lib/dns_client.c) reads before each lookup.
 * They are your settings (/config is each person's), so they change
 * where YOUR programs ask, nobody else's. model.c's dns_list_parse()
 * checks the list before it is saved.
 *
 * THE ROUTER'S MAC (K920; pinned ARP entries, K807, src/net/arppin.h)
 * For each adapter with a network (NET_FW_REPORT version 2: its gateway's
 * address, and to root its MAC) the page says whether the router's MAC is
 * trusted there - a pin (NET_FW_ARP_PINS: root and the person logged in
 * may read them; the MACs are root's): then ARP believes only that MAC
 * for the router on that network, and nobody on it can pose as the router
 * (ARP spoofing). "Trust..." asks once, in a dialog that shows the MAC,
 * and pins with NET_ARP_PIN_CURRENT - what ARP confirmed on the adapter,
 * never a MAC the kernel still doubts. Nothing is pinned or forgotten
 * without the person: the pin changes only by "Forget..." (two steps, as
 * the kernel wants). Claims by another MAC the pin refused are shown, the
 * last claimant to root, with what to do: a replaced router is forgotten
 * and trusted again; otherwise someone may be posing as it. Only root may
 * pin (the kernel: root, never an agent); anyone else is offered Settings
 * as administrator through the system's root dialog (rootwork.c). The
 * card is drawn by gateway_view_section from a struct gateway_view of
 * plain values, so the self-test hashes its picture (dark, light, high
 * contrast). `firewall pins` shows the same.
 *
 * The address can't be CHANGED: Kovalen takes it from DHCP and has no
 * way to set one by hand yet.
 */
#include "settingsapp.h"
#include "sockets.h"
#include "dns.h"


enum { ID_TEST = 1, ID_WIFI, ID_OPEN, ID_DNS_MODE, ID_DNS_FIELD, ID_DNS_SAVE, ID_TRUST,
       ID_FORGET, ID_SHEET_OK, ID_SHEET_CANCEL };
enum { OPEN_WIFI, OPEN_ETHERNET, OPEN_FIREWALL };

#define DNS_TEXT_MAX 128

/* DNS: what DHCP gave, and your own servers ([dns] of "network"). */
static struct net_dns_info dns_info;
static bool have_dns;
static bool dns_custom;                 /* [dns] mode = "custom" (or chosen) */
static char dns_text[DNS_TEXT_MAX];     /* the list being edited             */
static char dns_error[120];

static struct net_status status;
static bool have_status;
static struct net_adapter_info adapters[NET_ADAPTERS_MAX];
static int adapter_count;
static int read_error;

static struct net_wifi_status wifi;
static bool have_wifi;                  /* a Wi-Fi adapter exists          */
/* Outside text as shown (K778): the network's name (any bytes the access
 * point sends), the failure message quoting it, and DHCP's domain go
 * through gfx_text_safe before anything shows them. */
static char wifi_shown[GFX_TEXT_SAFE_SIZE(sizeof wifi.ssid)];
static char message_shown[GFX_TEXT_SAFE_SIZE(sizeof wifi.message)];
static char wifi_error[96];

/* The router's MAC (K920): the record's adapters, the pins, who we are. */
static struct net_fw_report fw_record;
static bool have_fw_record;
static struct net_arp_pin pins[NET_ARP_PINS_MAX];
static int pin_count, pins_error;
static bool is_root;
static struct gateway_view gateways;
static int gateway_pin[NET_ADAPTERS_MAX];   /* index into pins, or -1      */
/* The question asked once: trust or forget, for gateways.a[which]. */
static struct {
    bool open, forget;
    int  which;
    char error[160];
} sheet;

static struct ping_test test;
static uint64_t next_echo;
static char verdict[200];
static bool verdict_good;

/* Each adapter with a network, its router and whether its MAC is
 * trusted there (K920). */
static void read_gateways(void)
{
    memset(&gateways, 0, sizeof gateways);
    gateways.root = is_root;
    gateways.busy = root_work_busy();
    int n = arp_pins(pins, NET_ARP_PINS_MAX);
    pins_error = n < 0 ? n : 0;
    pin_count = n < 0 ? 0 : n > NET_ARP_PINS_MAX ? NET_ARP_PINS_MAX : n;
    gateways.can_read = n >= 0;
    have_fw_record = firewall_report(&fw_record, sizeof fw_record) == 0 &&
                     fw_record.version >= 2 && fw_record.size >= NET_FW_REPORT_SIZE_V2;
    if (!have_fw_record)
        return;
    uint64_t now = uptime_ms();
    for (uint32_t i = 0; i < fw_record.adapter_count && i < NET_ADAPTERS_MAX; i++) {
        const struct net_fw_adapter_profile *ap = &fw_record.adapters[i];
        if (ap->network.gateway == 0)
            continue;                   /* no router there (yet) */
        struct gateway_trust *g = &gateways.a[gateways.count];
        memcpy(g->ifname, ap->ifname, sizeof g->ifname);
        g->ifname[sizeof g->ifname - 1] = '\0';
        g->gateway = ap->network.gateway;
        g->mac_known = !(ap->network.flags & NET_FW_NETWORK_UNKNOWN);
        g->mac_hidden = (ap->network.flags & NET_FW_NETWORK_MAC_HIDDEN) != 0;
        if (!g->mac_hidden)
            memcpy(g->mac, ap->network.gateway_mac, sizeof g->mac);
        const struct net_arp_pin *p = gateway_pin_find(pins, pin_count, ap->adapter,
                                                       ap->network.gateway);
        gateway_pin[gateways.count] = p != NULL ? (int)(p - pins) : -1;
        if (p != NULL) {
            g->pinned = true;
            if (!(p->flags & NET_ARP_PIN_MAC_HIDDEN))
                memcpy(g->pinned_mac, p->mac, sizeof g->pinned_mac);
            g->refused = p->refused;
            g->refused_ago_ms = p->last_refused_ms != 0 && now > p->last_refused_ms
                                ? now - p->last_refused_ms : 0;
            static const uint8_t none[6];
            g->claimant_known = !(p->flags & NET_ARP_PIN_MAC_HIDDEN) && p->refused > 0 &&
                                memcmp(p->last_claimant, none, sizeof none) != 0;
            if (g->claimant_known)
                memcpy(g->claimant, p->last_claimant, sizeof g->claimant);
        }
        gateways.count++;
    }
}

static void read_all(void)
{
    have_status = net_status(&status) == 0;
    long n = net_info(adapters, NET_ADAPTERS_MAX);
    read_error = n < 0 ? (int)n : 0;
    adapter_count = n < 0 ? 0 : n > NET_ADAPTERS_MAX ? NET_ADAPTERS_MAX : (int)n;
    for (int i = 0; i < adapter_count; i++) {
        adapters[i].name[NET_NAME_MAX - 1] = '\0';
        adapters[i].driver[sizeof adapters[i].driver - 1] = '\0';
        adapters[i].ifname[sizeof adapters[i].ifname - 1] = '\0';
        adapters[i].location[sizeof adapters[i].location - 1] = '\0';
    }
    status.unsupported_name[NET_NAME_MAX - 1] = '\0';
    have_wifi = wifi_status(&wifi) == 0 && wifi.state != NET_WIFI_NO_DEVICE;
    if (have_wifi) {
        wifi.ssid[sizeof wifi.ssid - 1] = '\0';
        wifi.device[sizeof wifi.device - 1] = '\0';
        wifi.message[sizeof wifi.message - 1] = '\0';
        gfx_text_safe(wifi.ssid, sizeof wifi.ssid, wifi_shown, sizeof wifi_shown);
        gfx_text_safe(wifi.message, sizeof wifi.message, message_shown, sizeof message_shown);
    }
    have_dns = net_dns(&dns_info) == 0;
    if (have_dns)
        dns_info.domain[sizeof dns_info.domain - 1] = '\0';
    read_gateways();
}

/* Your own servers, from the settings, into the field (as text). */
static void load_dns_settings(void)
{
    struct settings *n = settings_open(DNS_SETTINGS_DOMAIN);
    dns_custom = strcmp(settings_get_string(n, "dns", "mode", "automatic"), "custom") == 0;
    const char *items[NET_DNS_SERVERS_MAX];
    size_t count = settings_get_list(n, "dns", "servers", items, NET_DNS_SERVERS_MAX);
    dns_text[0] = '\0';
    for (size_t i = 0; i < count; i++) {
        size_t used = strlen(dns_text);
        snprintf(dns_text + used, sizeof dns_text - used, "%s%s", i ? ", " : "", items[i]);
    }
    settings_close(n);
}

/* Save the mode and (custom) the list; false with dns_error set if the
 * list is not usable. */
static bool save_dns_settings(bool custom)
{
    uint32_t servers[NET_DNS_SERVERS_MAX];
    int count = dns_list_parse(dns_text, servers, NET_DNS_SERVERS_MAX);
    if (custom && count <= 0) {
        snprintf(dns_error, sizeof dns_error, count == 0
                 ? "Give at least one server address, like 1.1.1.1."
                 : "Give up to %d server addresses like 1.1.1.1, with commas between.",
                 NET_DNS_SERVERS_MAX);
        return false;
    }
    struct settings *n = settings_open(DNS_SETTINGS_DOMAIN);
    settings_set_string(n, "dns", "mode", custom ? "custom" : "automatic");
    if (count > 0) {
        char text[NET_DNS_SERVERS_MAX][16];
        const char *items[NET_DNS_SERVERS_MAX];
        for (int i = 0; i < count; i++) {
            format_ipv4(servers[i], text[i], sizeof text[i]);
            items[i] = text[i];
        }
        settings_set_list(n, "dns", "servers", items, (size_t)count);
    }
    int err = settings_save(n);
    settings_close(n);
    if (err < 0) {
        snprintf(dns_error, sizeof dns_error, "The setting could not be saved: %s.",
                 error_name(err));
        return false;
    }
    dns_custom = custom;
    dns_error[0] = '\0';
    load_dns_settings();                /* shown as saved: tidy */
    return true;
}

static void enter(void)
{
    struct account_entry me;
    is_root = identity(&me) == 0 && me.uid == 0;
    memset(&sheet, 0, sizeof sheet);
    read_all();
    load_dns_settings();
    dns_error[0] = '\0';
    wifi_error[0] = '\0';
}

static bool tick(void)
{
    read_all();
    return true;                        /* kui repaints only what changed */
}

/* The router to ask: the primary adapter's. */
static uint32_t router(void)
{
    return have_status && status.state == NET_STATE_ONLINE ? status.gateway : 0;
}

/* One step of the connection test. */
static uint64_t work(uint64_t now)
{
    if (!test.running)
        return UINT64_MAX;
    if (now < next_echo)
        return next_echo;
    struct net_ping_result result;
    int err = net_ping(test.target, PING_WAIT_MS, &result);
    if (ping_test_record(&test, err, err == 0 ? result.rtt_ms : 0)) {
        next_echo = uptime_ms() + PING_GAP_MS;
        return next_echo;
    }
    ping_test_summary(&test, verdict, sizeof verdict, &verdict_good);
    return UINT64_MAX;
}

static void start_test(void)
{
    uint32_t target = router();
    if (target == 0 || test.running)
        return;
    ping_test_start(&test, target);
    next_echo = 0;
    verdict[0] = '\0';
    app_work_soon();
}

static const char *wifi_state_words(void)
{
    switch (wifi.state) {
    case NET_WIFI_UNAVAILABLE:  return "Unavailable";
    case NET_WIFI_STARTING:     return "Starting...";
    case NET_WIFI_OFF:          return "Off";
    case NET_WIFI_DISCONNECTED: return "On, not connected";
    case NET_WIFI_CONNECTING:   return "Connecting to";
    case NET_WIFI_HANDSHAKE:    return "Checking the password for";
    case NET_WIFI_CONNECTED:    return "Connected to";
    default:                    return "";
    }
}

static const struct net_adapter_info *primary(void)
{
    for (int i = 0; i < adapter_count; i++)
        if (adapters[i].index == status.primary)
            return &adapters[i];
    return NULL;
}

static void view_hero(kui_ui *ui)
{
    bool good = false;
    const char *title = have_status ? net_state_title(status.state, status.flags, &good)
                                    : "The network can't be asked";
    char line[sizeof message_shown + 64];   /* never cut inside a character */
    const struct net_adapter_info *a = primary();
    if (!have_status) {
        snprintf(line, sizeof line, "SYS_NET answered %s", error_name(read_error));
    } else if (status.state == NET_STATE_ONLINE || status.state == NET_STATE_LINK_UP) {
        char address[24], link[40];
        format_ipv4(status.ipv4, address, sizeof address);
        format_link(status.speed_mbps, a != NULL && (a->flags & NET_ADAPTER_FULL_DUPLEX),
                    link, sizeof link);
        if (status.state == NET_STATE_ONLINE)
            snprintf(line, sizeof line, "%s, %s, %s", a != NULL ? a->ifname : "", address,
                     link);
        else
            snprintf(line, sizeof line, "%s, %s, waiting for a DHCP server",
                     a != NULL ? a->ifname : "", link);
    } else if (status.state == NET_STATE_UNPLUGGED && have_wifi) {
        snprintf(line, sizeof line, "Wi-Fi: %s%s%s", wifi_state_words(),
                 wifi.state >= NET_WIFI_CONNECTING ? " " : "",
                 wifi.state >= NET_WIFI_CONNECTING ? wifi_shown : "");
    } else if (status.state == NET_STATE_UNPLUGGED) {
        snprintf(line, sizeof line, "%u adapter%s, none has a link: check the cable",
                 status.adapters, status.adapters == 1 ? "" : "s");
    } else if (status.unsupported > 0) {
        snprintf(line, sizeof line, "%s has no Kovalen driver",
                 status.unsupported_name[0] != '\0' ? status.unsupported_name : "The adapter");
    } else {
        strlcpy(line, "Kovalen found no network adapter it can drive", sizeof line);
    }
    part_hero(ui, ICON_NETWORK, title, line,
              !have_status ? DOT_DANGER : good ? DOT_GOOD
              : status.state == NET_STATE_LINK_UP ? DOT_WARNING : DOT_GREY);
}

/* The connection test's row. */
static void view_test(kui_ui *ui)
{
    char detail[200];
    if (test.running) {
        char gw[24];
        format_ipv4(test.target, gw, sizeof gw);
        snprintf(detail, sizeof detail, "Asking the router (%s)... %d of %d", gw, test.sent,
                 PING_ECHOES);
    } else if (verdict[0] != '\0') {
        strlcpy(detail, verdict, sizeof detail);
    } else {
        strlcpy(detail, router() != 0 ? "Check that the router answers"
                                      : "Needs a connection with a router", sizeof detail);
    }
    part_row_open(ui, "Test Connection", detail);
    if (test.running)
        kui_spinner(ui, .key = kui_key("busy"), .name = "Testing");
    else if (verdict[0] != '\0')
        part_dot(ui, verdict_good ? DOT_GOOD : DOT_DANGER);
    kui_button(ui, "Test", .key = kui_key("ctl"), .msg = PM(ID_TEST),
               .flags = router() != 0 && !test.running ? 0 : KUI_DISABLED);
    part_close(ui);
}

/* How many wired adapters, and the first one with a link. */
static const struct net_adapter_info *wired(int *count)
{
    const struct net_adapter_info *best = NULL;
    *count = 0;
    for (int i = 0; i < adapter_count; i++) {
        if (adapters[i].flags & NET_ADAPTER_WIRELESS)
            continue;
        (*count)++;
        if (best == NULL || ((adapters[i].flags & NET_ADAPTER_LINK_UP) &&
                             !(best->flags & NET_ADAPTER_LINK_UP)))
            best = &adapters[i];
    }
    return best;
}

static void view_connections(kui_ui *ui)
{
    part_heading(ui, "Connections");
    part_card_open(ui, "connections");
    char detail[sizeof message_shown + 64];
    if (have_wifi) {
        if (wifi.state >= NET_WIFI_CONNECTING)
            snprintf(detail, sizeof detail, "%s %s", wifi_state_words(), wifi_shown);
        else if (wifi.message[0] && ((wifi.flags & NET_WIFI_FLAG_FAILED) ||
                                     wifi.state == NET_WIFI_UNAVAILABLE))
            snprintf(detail, sizeof detail, "%s: %s", wifi_state_words(), message_shown);
        else
            strlcpy(detail, wifi_state_words(), sizeof detail);
        part_row_open(ui, "Wi-Fi", detail);
        kui_switch(ui, "", .key = kui_key("ctl"), .name = "Wi-Fi",
                   .checked = wifi.state != NET_WIFI_OFF, .msg = PM(ID_WIFI),
                   .flags = wifi.state >= NET_WIFI_OFF ? 0 : KUI_DISABLED);
        kui_button(ui, "Open", .key = kui_key("open"), .msg = PMC(ID_OPEN, OPEN_WIFI),
                   .name = "Open Wi-Fi");
        part_close(ui);
    } else {
        part_action(ui, "Wi-Fi", (status.flags & NET_STATUS_WIFI_PRESENT)
                                     ? "This Wi-Fi card has no Kovalen driver"
                                     : "No Wi-Fi adapter", "Open", ID_OPEN, OPEN_WIFI,
                    PART_NORMAL, true);
    }
    part_line(ui);
    int count = 0;
    const struct net_adapter_info *e = wired(&count);
    if (e == NULL)
        strlcpy(detail, "No wired adapter", sizeof detail);
    else if (!(e->flags & NET_ADAPTER_LINK_UP))
        snprintf(detail, sizeof detail, "%s: no cable", e->ifname);
    else if (e->flags & NET_ADAPTER_IPV4) {
        char address[24], link[40];
        format_ipv4(e->ipv4, address, sizeof address);
        format_link(e->speed_mbps, (e->flags & NET_ADAPTER_FULL_DUPLEX) != 0, link,
                    sizeof link);
        snprintf(detail, sizeof detail, "%s: connected, %s, %s", e->ifname, address, link);
    } else {
        snprintf(detail, sizeof detail, "%s: getting an address...", e->ifname);
    }
    if (count > 1) {
        size_t n = strlen(detail);
        snprintf(detail + n, sizeof detail - n, " (%d adapters)", count);
    }
    part_action(ui, "Ethernet", detail, "Open", ID_OPEN, OPEN_ETHERNET, PART_NORMAL, true);
    part_close(ui);
    if (wifi_error[0])
        part_status(ui, wifi_error, DOT_DANGER);
}

/* The DNS card: the servers in use, and your own instead. */
static void view_dns(kui_ui *ui)
{
    part_heading(ui, "DNS servers");
    char from_dhcp[96] = "None (no address yet)";
    if (have_dns && dns_info.count > 0) {
        size_t used = 0;
        for (uint32_t i = 0; i < dns_info.count && i < NET_DNS_SERVERS_MAX; i++) {
            char one[24];
            format_ipv4(dns_info.servers[i], one, sizeof one);
            used += (size_t)snprintf(from_dhcp + used, sizeof from_dhcp - used, "%s%s",
                                     i ? ", " : "", one);
            if (used >= sizeof from_dhcp)
                break;
        }
    }
    part_card_open(ui, "dns");
    char domain_shown[GFX_TEXT_SAFE_SIZE(sizeof dns_info.domain)];
    gfx_text_safe(have_dns && dns_info.domain[0] ? dns_info.domain : "none",
                  sizeof dns_info.domain, domain_shown, sizeof domain_shown);
    char domain[sizeof domain_shown + 16];
    snprintf(domain, sizeof domain, "Domain: %s", domain_shown);
    part_value(ui, "From DHCP", domain, from_dhcp);
    part_line(ui);
    static const char *const modes[] = { "Automatic", "Custom" };
    part_choices(ui, "Servers your programs ask",
                 dns_custom ? "Your own, below" : "The ones DHCP gave", ID_DNS_MODE, modes, 2,
                 dns_custom ? 1 : 0, true);
    if (dns_custom) {
        part_line(ui);
        part_row_open(ui, "Your servers", "Up to 4, with commas between");
        kui_field(ui, dns_text, .key = kui_key("ctl"), .name = "Your DNS servers",
                  .placeholder = "e.g. 1.1.1.1, 9.9.9.9", .msg = PM(ID_DNS_FIELD),
                  .max_length = sizeof dns_text - 1, .width = KUI_FIXED(220));
        kui_button(ui, "Save", .key = kui_key("save"), .msg = PM(ID_DNS_SAVE),
                   .variant = KUI_BUTTON_PRIMARY);
        part_close(ui);
    }
    part_close(ui);
    if (dns_error[0])
        part_status(ui, dns_error, DOT_DANGER);
    part_note(ui, "Custom servers are used by the programs you run (Fetch, nslookup, ping by "
                  "name...) from the next name they look up; other accounts keep their own "
                  "choice. Names in /config/hosts are found before any server is asked.");
}

/* The router's MAC, per adapter with a network (K920). */
void gateway_view_section(kui_ui *ui, const struct gateway_view *v)
{
    part_heading(ui, "Router");
    part_card_open(ui, "router");
    if (v->count == 0)
        part_value(ui, "No router", "Its MAC can be trusted once this computer is on a "
                   "network with a router", NULL);
    bool warn = false;
    for (int i = 0; i < v->count && i < NET_ADAPTERS_MAX; i++) {
        const struct gateway_trust *g = &v->a[i];
        if (i > 0)
            part_line(ui);
        char ip[24], mac[24], detail[200];
        format_ipv4(g->gateway, ip, sizeof ip);
        if (!g->pinned) {
            format_mac(g->mac, mac, sizeof mac);
            if (!g->mac_known)
                snprintf(detail, sizeof detail, "%s: router %s, its MAC isn't learned yet",
                         g->ifname, ip);
            else if (g->mac_hidden)
                snprintf(detail, sizeof detail, "%s: router %s (its MAC is root's to see)",
                         g->ifname, ip);
            else
                snprintf(detail, sizeof detail, "%s: router %s, %s", g->ifname, ip, mac);
            part_action(ui, "Trust this router's MAC", detail, "Trust...", ID_TRUST, i,
                        PART_NORMAL, g->mac_known && v->can_read && !v->busy);
            continue;
        }
        if (g->mac_hidden) {
            snprintf(detail, sizeof detail, "%s: router %s, only the MAC root trusted is "
                     "believed", g->ifname, ip);
        } else {
            format_mac(g->pinned_mac, mac, sizeof mac);
            snprintf(detail, sizeof detail, "%s: router %s, only %s is believed", g->ifname,
                     ip, mac);
        }
        part_action(ui, "Router's MAC trusted", detail, "Forget...", ID_FORGET, i,
                    PART_NORMAL, !v->busy);
        if (g->refused > 0) {
            char count[32], ago[48], claim[200];
            format_count(g->refused, count, sizeof count);
            format_duration(g->refused_ago_ms, ago, sizeof ago);
            if (g->claimant_known) {
                format_mac(g->claimant, mac, sizeof mac);
                snprintf(claim, sizeof claim, "%s, the last %s ago, by %s", count, ago, mac);
            } else {
                snprintf(claim, sizeof claim, "%s, the last %s ago", count, ago);
            }
            part_line(ui);
            part_value(ui, "Other MACs refused", claim, NULL);
            warn = true;
        }
    }
    part_close(ui);
    if (warn)
        part_status(ui, "Something else answers as the router. If the router was replaced, "
                    "forget its trusted MAC and trust the new one; if not, someone on this "
                    "network may be posing as it.", DOT_WARNING);
    part_note(ui, v->can_read
              ? "A trusted MAC holds on this network only (its router's address and, on "
                "Wi-Fi, its name) and changes only when you forget it: no computer on the "
                "network can then pose as the router. Only root may trust or forget one."
              : "Which routers are trusted is root's and the person's logged in to see.");
}

static void view_sheet(kui_ui *ui)
{
    if (!sheet.open || sheet.which < 0 || sheet.which >= gateways.count)
        return;
    const struct gateway_trust *g = &gateways.a[sheet.which];
    char ip[24], mac[24], text[400];
    format_ipv4(g->gateway, ip, sizeof ip);
    const char *title = sheet.forget ? "Forget the Router's MAC?" : "Trust This Router's MAC?";
    kui_dialog_open(ui, KUI_P(.flags = PAGE_DIALOG_FLAGS, .key = kui_key("trust"),
                              .msg = PM(ID_SHEET_CANCEL), .width = KUI_FIXED(440), .gap = 10),
                    title);
    if (!is_root) {
        snprintf(text, sizeof text, "Only root may %s a router's MAC. Settings can open as "
                 "administrator: the system asks for root's password, and you choose there.",
                 sheet.forget ? "forget" : "trust");
    } else if (sheet.forget) {
        snprintf(text, sizeof text, "On the network on %s, ARP's ordinary rules hold for the "
                 "router %s again. Forget it when the router was replaced, then trust the new "
                 "one.", g->ifname, ip);
    } else {
        format_mac(g->mac, mac, sizeof mac);
        snprintf(text, sizeof text, "On the network on %s, only %s will be believed for the "
                 "router %s from now on, until you forget it. Trust it only on a network you "
                 "know: if someone already poses as the router, their MAC is shown here.",
                 g->ifname, mac, ip);
    }
    kui_text(ui, text, .key = kui_key("text"), .flags = KUI_WRAP, .width = KUI_GROW);
    if (sheet.error[0])
        part_status(ui, sheet.error, DOT_DANGER);
    kui_row(ui, .key = kui_key("buttons"), .width = KUI_GROW, .gap = 8, .align_x = KUI_END) {
        kui_button(ui, "Cancel", .key = kui_key("cancel"), .msg = PM(ID_SHEET_CANCEL));
        kui_button(ui, !is_root ? "Open as Administrator" : sheet.forget ? "Forget" : "Trust",
                   .key = kui_key("ok"), .msg = PM(ID_SHEET_OK),
                   .variant = KUI_BUTTON_PRIMARY);
    }
    kui_close(ui);
}

static void view(kui_ui *ui)
{
    view_hero(ui);
    part_card_open(ui, "test");
    view_test(ui);
    part_close(ui);
    view_connections(ui);
    gateway_view_section(ui, &gateways);
    view_dns(ui);

    part_heading(ui, "Firewall");
    part_card_open(ui, "firewall");
    part_action(ui, "Firewall", "What the network may reach on this computer", "Open",
                ID_OPEN, OPEN_FIREWALL, PART_NORMAL, true);
    part_close(ui);

    if (have_status && status.unsupported > 0) {
        char text[200];
        snprintf(text, sizeof text, "Also found: %s%s, which Kovalen has no driver for%s.",
                 status.unsupported_name[0] != '\0' ? status.unsupported_name
                                                    : "a network controller",
                 status.unsupported > 1 ? " (and others)" : "",
                 (status.flags & NET_STATUS_WIFI_PRESENT) && !have_wifi
                     ? ": only the Intel AX201 Wi-Fi card is supported" : "");
        part_note(ui, text);
    }
    part_note(ui, "Kovalen drives Intel (e1000, e1000e) and Realtek (RTL8168) wired adapters "
                  "and the Intel Wi-Fi 6 AX201 (open and WPA2-Personal networks), and gets "
                  "its address by DHCP: a fixed address can't be set by hand yet. In the "
                  "Terminal, 'net' shows the same, 'wifi' scans and connects, and 'ping' "
                  "asks any address.");
    view_sheet(ui);
}

static void wifi_result(int err)
{
    if (err == 0)
        wifi_error[0] = '\0';
    else if (err == -EPERM)
        strlcpy(wifi_error, "Only root or the person logged in may change Wi-Fi.",
                sizeof wifi_error);
    else
        snprintf(wifi_error, sizeof wifi_error, "That didn't work: %s.", error_name(err));
}

/* Settings as administrator: it opens on its own (WM_ROOT_RUN_PROGRAM). */
static void admin_done(int status)
{
    const char *text = root_work_text(status);
    if (text != NULL)
        app_toast(status != -ECANCELED, "%s", text);
}

static const char *pin_error(int err)
{
    switch (err) {
    case -EPERM:  return "Only root may trust or forget a router's MAC.";
    case -ENOENT: return "That network isn't there now, or its router's MAC isn't confirmed "
                         "yet: try again in a moment.";
    case -EEXIST: return "A MAC is trusted for this router already: forget it first.";
    case -ENOSPC: return "Kovalen keeps 16 trusted MACs at most: forget one first.";
    default:      return NULL;
    }
}

/* The dialog's button: as root, pin or unpin; anyone else, Settings as
 * administrator. */
static void sheet_ok(void)
{
    if (sheet.which < 0 || sheet.which >= gateways.count)
        return;
    if (!is_root) {
        if (root_work_ask(WM_ROOT_RUN_PROGRAM, "/bin/settings network", false, admin_done) < 0)
            strlcpy(sheet.error, "Root's dialog can't be asked now.", sizeof sheet.error);
        else
            sheet.open = false;
        return;
    }
    const struct gateway_trust g = gateways.a[sheet.which];
    struct net_arp_pin p;
    memset(&p, 0, sizeof p);
    if (sheet.forget) {
        int at = gateway_pin[sheet.which];
        if (at < 0 || at >= pin_count) {
            sheet.open = false;         /* forgotten meanwhile */
            return;
        }
        const struct net_arp_pin *which = &pins[at];
        p.flags = NET_ARP_PIN_REMOVE | (which->flags & NET_ARP_PIN_WIRELESS);
        p.gateway = which->gateway;
        p.address = which->address;
        p.ssid_len = which->ssid_len;
        memcpy(p.ssid, which->ssid, sizeof p.ssid);
    } else {
        /* What ARP confirmed on the adapter now: its number from the
         * record (the adapter by name). */
        p.flags = NET_ARP_PIN_CURRENT;
        bool found = false;
        for (uint32_t i = 0; i < fw_record.adapter_count && i < NET_ADAPTERS_MAX; i++)
            if (strncmp(fw_record.adapters[i].ifname, g.ifname, sizeof g.ifname) == 0) {
                p.adapter = fw_record.adapters[i].adapter;
                found = true;
            }
        if (!found) {
            strlcpy(sheet.error, pin_error(-ENOENT), sizeof sheet.error);
            return;
        }
    }
    int err = arp_pin_set(&p);
    if (err < 0) {
        const char *words = pin_error(err);
        if (words != NULL)
            strlcpy(sheet.error, words, sizeof sheet.error);
        else
            snprintf(sheet.error, sizeof sheet.error, "That didn't work: %s.", error_name(err));
        return;
    }
    sheet.open = false;
    read_gateways();
    if (sheet.forget) {
        app_toast(false, "The router's MAC is forgotten on this network.");
        return;
    }
    /* The pin is what ARP confirmed: say so if it isn't the MAC shown. */
    char mac[24];
    for (int i = 0; i < gateways.count; i++)
        if (strcmp(gateways.a[i].ifname, g.ifname) == 0 && gateways.a[i].pinned) {
            format_mac(gateways.a[i].pinned_mac, mac, sizeof mac);
            if (memcmp(gateways.a[i].pinned_mac, g.mac, sizeof g.mac) != 0)
                app_toast(true, "Trusted %s - not the MAC shown before: check it.", mac);
            else
                app_toast(false, "Trusted: only %s is believed for the router here.", mac);
        }
}

static void update(int id, int choice, const struct kui_msg *m)
{
    switch (id) {
    case ID_TEST:
        start_test();
        break;
    case ID_TRUST:
    case ID_FORGET:
        if (choice >= 0 && choice < gateways.count) {
            memset(&sheet, 0, sizeof sheet);
            sheet.open = true;
            sheet.forget = id == ID_FORGET;
            sheet.which = choice;
        }
        break;
    case ID_SHEET_OK:
        sheet_ok();
        break;
    case ID_SHEET_CANCEL:
        sheet.open = false;
        break;
    case ID_WIFI:
        if ((m->value != 0) != (wifi.state != NET_WIFI_OFF))
            wifi_result(wifi_enable(m->value != 0));
        break;
    case ID_OPEN:
        app_show_page(choice == OPEN_WIFI ? "network/wifi"
                      : choice == OPEN_ETHERNET ? "network/ethernet" : "security/firewall");
        return;
    case ID_DNS_MODE:
        if (choice == 1 && !dns_custom) {
            dns_custom = true;          /* the field appears; saved with Save */
            dns_error[0] = '\0';
        } else if (choice == 0 && dns_custom) {
            if (save_dns_settings(false))
                app_toast(false, "DNS: the servers DHCP gives again.");
        }
        break;
    case ID_DNS_FIELD:
        part_text(m, dns_text, sizeof dns_text);
        dns_error[0] = '\0';
        if (m->value != KUI_EDIT_SUBMIT)
            break;
        __attribute__((fallthrough));   /* Enter saves */
    case ID_DNS_SAVE:
        if (save_dns_settings(true))
            app_toast(false, "Your DNS servers are saved.");
        break;
    default:
        break;
    }
    read_all();
}

const struct page page_network = {
    .name = "Network",
    .key = "network",
    .aliases = "net|internet",
    .keywords = "Test Connection|Ping=Test Connection|Internet=Test Connection|"
                "Connections|Wi-Fi|Wireless=Wi-Fi|Ethernet|Cable=Ethernet|"
                "DNS servers|Custom DNS=DNS servers|Name servers=DNS servers|"
                "Servers your programs ask|From DHCP|Your servers=Servers your programs ask|Firewall|"
                "Router|Trust this router's MAC=Router|Router's MAC=Router|"
                "Pinned ARP=Router|ARP spoofing=Router",
    .icon = ICON_NETWORK,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
    .work = work,    .person_only = true,
};
