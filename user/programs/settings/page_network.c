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
 * The address can't be CHANGED: Kovalen takes it from DHCP and has no
 * way to set one by hand yet.
 */
#include "settingsapp.h"
#include "sockets.h"
#include "dns.h"


enum { ID_TEST = 1, ID_WIFI, ID_OPEN, ID_DNS_MODE, ID_DNS_FIELD, ID_DNS_SAVE };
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

static struct ping_test test;
static uint64_t next_echo;
static char verdict[200];
static bool verdict_good;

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

static void view(kui_ui *ui)
{
    view_hero(ui);
    part_card_open(ui, "test");
    view_test(ui);
    part_close(ui);
    view_connections(ui);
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

static void update(int id, int choice, const struct kui_msg *m)
{
    switch (id) {
    case ID_TEST:
        start_test();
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
                "Servers your programs ask|From DHCP|Your servers=Servers your programs ask|Firewall",
    .icon = ICON_NETWORK,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
    .work = work,    .person_only = true,
};
