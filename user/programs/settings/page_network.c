/*
 * page_network.c - Network: is this computer connected, through what,
 * with which address - and does the router answer?
 *
 * WHERE IT COMES FROM (SYS_NET, abi/net.h)
 *   NET_STATUS   the one-line answer (connected / cable unplugged /
 *                getting an address / no adapter / Wi-Fi present but
 *                not supported) and a `generation` that changes whenever
 *                any of it does - the panel's network icon uses the same
 *   NET_INFO     each adapter the kernel drives: its name and driver,
 *                MAC address, link speed and duplex, IPv4 address, mask,
 *                router, DNS server, how long the DHCP lease has left,
 *                and the packet counters
 * Both are read once a second while the page is shown; it is redrawn
 * only when something in them changed (the counters do while there is
 * traffic).
 *
 * TEST CONNECTION
 * Pings the router (the gateway DHCP gave): NET_PING sends an ICMP echo
 * and waits for the reply inside the kernel. One echo per step of the
 * event loop, each waiting at most PING_WAIT_MS, PING_GAP_MS apart - so
 * the window is never stuck for more than a tenth of a second, the
 * spinner turns, and the page can be left meanwhile. model.c decides
 * when to stop and what to say (ping_test_record, ping_test_summary).
 *
 * WI-FI (NET_WIFI_* of SYS_NET)
 * With a Wi-Fi adapter the page has a Wi-Fi card: what the adapter is
 * doing (or why it can't - firmware missing, the radio key), a switch
 * that turns the radio on and off (NET_WIFI_ENABLE), and the saved
 * networks (NET_WIFI_KNOWN) with a Forget button each. The kernel keeps
 * them in /config, readable only by root, as the key derived from the
 * password - this page never sees a password. Connecting is done from
 * the network icon on the panel (or 'wifi connect' in the Terminal).
 *
 * FIREWALL (NET_FW_* of SYS_NET, src/net/firewall.c)
 * A card with the firewall's two switches - on/off, and whether pings
 * are answered - the ports it lets in (each with a Remove button), and
 * what it has dropped. Everyone may look; only root may change it (the
 * kernel checks: NET_FW_SET and NET_FW_REMOVE answer -EPERM to anyone
 * else), so for others the switches and buttons are greyed out. Root
 * adds a rule with "Add Port..." (a sheet: TCP or UDP, a port or range,
 * and optionally the one network it may come from); the sheet builds the
 * same text as "firewall allow tcp 22" and checks it with
 * net_fw_rule_parse, so both accept exactly the same rules.
 *
 * The address can't be CHANGED: Kovalen takes it from DHCP and has no
 * way to set one by hand yet.
 */
#include "settingsapp.h"
#include "sockets.h"

enum { ID_TEST = 1, ID_WIFI, ID_FORGET, ID_FW_ENABLE, ID_FW_PING, ID_FW_REMOVE, ID_FW_ADD,
       ID_SHEET_PROTO, ID_SHEET_PORT, ID_SHEET_FROM, ID_SHEET_OK, ID_SHEET_CANCEL };

/* The "Add Port" sheet. */
static struct {
    bool              open;
    int               protocol;         /* 0 TCP, 1 UDP */
    struct text_field port, from;
    char              error[120];
} add;

static struct net_status status;
static bool have_status;
static struct net_adapter_info adapters[NET_ADAPTERS_MAX];
static int adapter_count;
static int read_error;

static struct net_wifi_status wifi;
static bool have_wifi;                  /* a Wi-Fi adapter exists          */
static struct net_wifi_known known[NET_WIFI_KNOWN_MAX];
static int known_count;
static char wifi_error[96];

static struct net_fw_status fw;
static bool have_fw;
static struct net_fw_rule fw_rules[NET_FW_RULES_MAX];
static int fw_rule_count;
static bool fw_root;                    /* may change it (the kernel decides) */
static char fw_error[120];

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
    }
}

static void read_known(void)
{
    int n = have_wifi ? wifi_known(known, NET_WIFI_KNOWN_MAX) : 0;
    known_count = n < 0 ? 0 : n > NET_WIFI_KNOWN_MAX ? NET_WIFI_KNOWN_MAX : n;
    for (int i = 0; i < known_count; i++)
        known[i].ssid[sizeof known[i].ssid - 1] = '\0';
}

static void read_firewall(void)
{
    have_fw = firewall_status(&fw) == 0;
    fw.store[sizeof fw.store - 1] = '\0';
    int n = have_fw ? firewall_rules(fw_rules, NET_FW_RULES_MAX) : 0;
    fw_rule_count = n < 0 ? 0 : n > NET_FW_RULES_MAX ? NET_FW_RULES_MAX : n;
}

static void enter(void)
{
    read_all();
    read_known();
    read_firewall();
    struct account_entry me;
    fw_root = identity(&me) == 0 && me.uid == 0;
    wifi_error[0] = '\0';
    fw_error[0] = '\0';
}

static bool tick(void)
{
    struct net_status before = status;
    uint64_t wifi_before = wifi.generation;
    struct net_adapter_info old[NET_ADAPTERS_MAX];
    int old_count = adapter_count;
    memcpy(old, adapters, sizeof old);
    read_all();
    struct net_fw_status fw_before = fw;
    read_firewall();
    if (have_fw && (fw.generation != fw_before.generation || fw.flags != fw_before.flags ||
                    fw.dropped_tcp + fw.dropped_udp + fw.dropped_icmp !=
                        fw_before.dropped_tcp + fw_before.dropped_udp + fw_before.dropped_icmp))
        return true;
    if (have_wifi && wifi.generation != wifi_before) {
        read_known();                   /* a connection may have saved one */
        return true;
    }
    if (before.generation != status.generation || old_count != adapter_count)
        return true;
    /* Same picture; did traffic move the counters (or the lease tick)? */
    return memcmp(old, adapters, (size_t)adapter_count * sizeof adapters[0]) != 0;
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
    if (now < next_echo) {
        app_animate();
        return next_echo;
    }
    struct net_ping_result result;
    int err = net_ping(test.target, PING_WAIT_MS, &result);
    if (ping_test_record(&test, err, err == 0 ? result.rtt_ms : 0)) {
        next_echo = uptime_ms() + PING_GAP_MS;
        app_animate();
        return next_echo;
    }
    ping_test_summary(&test, verdict, sizeof verdict, &verdict_good);
    app_redraw();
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

/* "1 day, 2 hours left" for a DHCP lease. */
static void lease_text(const struct net_adapter_info *a, char *out, size_t size)
{
    if (!(a->flags & NET_ADAPTER_IPV4)) {
        strlcpy(out, "none yet", size);
        return;
    }
    if (!(a->flags & NET_ADAPTER_DHCP)) {
        strlcpy(out, "set in the kernel", size);
        return;
    }
    char left[48];
    format_duration((uint64_t)a->lease_seconds * 1000, left, sizeof left);
    snprintf(out, size, "DHCP, %s left", left);
}

static void traffic_text(uint64_t packets, uint64_t bytes, char *out, size_t size)
{
    char count[32], amount[32];
    format_count(packets, count, sizeof count);
    format_size(bytes, amount, sizeof amount);
    snprintf(out, size, "%s packets, %s", count, amount);
}

static int32_t draw_adapter(struct gfx_surface *s, int32_t x, int32_t y, int32_t w,
                            const struct net_adapter_info *a)
{
    char heading[96];
    snprintf(heading, sizeof heading, "%s \xE2\x80\x94 %s", a->ifname, a->name);
    y = draw_heading(s, x, y, w, heading);
    bool up = (a->flags & NET_ADAPTER_LINK_UP) != 0;
    bool ip = (a->flags & NET_ADAPTER_IPV4) != 0;
    char state[48], mac[24], link[40], address[40], mask[24], gateway[24], dns[24], lease[80],
         driver[64], rx[64], tx[64], problems[96], changes[24];
    bool wireless = (a->flags & NET_ADAPTER_WIRELESS) != 0;
    strlcpy(state, !up ? (wireless ? "Not connected to a network" : "No cable (no link)")
                   : ip ? "Connected" : "Getting an address...",
            sizeof state);
    if (a->flags & NET_ADAPTER_MAC_HIDDEN)
        strlcpy(mac, "(root only)", sizeof mac);
    else
        format_mac(a->mac, mac, sizeof mac);
    format_link(up ? a->speed_mbps : 0, (a->flags & NET_ADAPTER_FULL_DUPLEX) != 0, link,
                sizeof link);
    format_ipv4(ip ? a->ipv4 : 0, address, sizeof address);
    if (ip) {
        int bits = netmask_bits(a->netmask);
        size_t n = strlen(address);
        if (bits >= 0)
            snprintf(address + n, sizeof address - n, " /%d", bits);
    }
    format_ipv4(ip ? a->netmask : 0, mask, sizeof mask);
    format_ipv4(ip ? a->gateway : 0, gateway, sizeof gateway);
    format_ipv4(ip ? a->dns : 0, dns, sizeof dns);
    lease_text(a, lease, sizeof lease);
    snprintf(driver, sizeof driver, "%s at PCI %s%s", a->driver, a->location,
             (a->flags & NET_ADAPTER_INTERRUPTS) ? "" : " (polled)");
    traffic_text(a->rx_packets, a->rx_bytes, rx, sizeof rx);
    traffic_text(a->tx_packets, a->tx_bytes, tx, sizeof tx);
    char dropped[32], errors[32], sent_dropped[32];
    format_count(a->rx_dropped, dropped, sizeof dropped);
    format_count(a->rx_errors, errors, sizeof errors);
    format_count(a->tx_dropped, sent_dropped, sizeof sent_dropped);
    snprintf(problems, sizeof problems, "%s dropped, %s bad in; %s not sent", dropped, errors,
             sent_dropped);
    format_count(a->link_changes, changes, sizeof changes);
    const char *labels[] = {
        "Status", "Hardware address", "Link speed", "IPv4 address", "Subnet mask", "Router",
        "DNS server", "Address from", "Driver", "Received", "Sent", "Problems",
        wireless ? "Connections made or lost" : "Cable plugged in or out",
    };
    const char *values[] = {
        state, mac, link, address, mask, gateway, dns, lease, driver, rx, tx, problems,
        changes,
    };
    return draw_table(s, x, y, w, labels, values, 13);
}

static const char *wifi_state_words(void)
{
    switch (wifi.state) {
    case NET_WIFI_UNAVAILABLE:  return "Unavailable";
    case NET_WIFI_STARTING:     return "Starting...";
    case NET_WIFI_OFF:          return "Off";
    case NET_WIFI_DISCONNECTED: return "On, not connected";
    case NET_WIFI_CONNECTING:   return "Connecting";
    case NET_WIFI_HANDSHAKE:    return "Checking the password for";
    case NET_WIFI_CONNECTED:    return "Connected to";
    default:                    return "";
    }
}

/* The Wi-Fi card: the switch, then the saved networks. */
static int32_t draw_wifi(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    y = draw_heading(s, x, y, w, "Wi-Fi");
    char detail[160];
    if (wifi.state >= NET_WIFI_CONNECTING)
        snprintf(detail, sizeof detail, "%s %s", wifi_state_words(), wifi.ssid);
    else if (wifi.message[0] && ((wifi.flags & NET_WIFI_FLAG_FAILED) ||
                                 wifi.state == NET_WIFI_UNAVAILABLE))
        snprintf(detail, sizeof detail, "%s: %s", wifi_state_words(), wifi.message);
    else
        strlcpy(detail, wifi_state_words(), sizeof detail);
    int rows = 2 + (known_count > 0 ? known_count : 1);
    struct gfx_rect card = gfx_rect_make(x, y, w, 56 + 40 + (rows - 2) * ROW_H);
    draw_card(s, card);
    anchor_add("Wi-Fi", card);
    struct gfx_rect r = gfx_rect_make(x, y, w - 60, 56);
    draw_row(s, r, wifi.device[0] ? wifi.device : "Wi-Fi", detail, NULL);
    ui_switch(s, x + w - CARD_PAD, y + 28, ID_WIFI, wifi.state != NET_WIFI_OFF, true);
    y += 56;
    draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
    struct gfx_rect head = gfx_rect_make(x + CARD_PAD, y, w - 2 * CARD_PAD, 40);
    gfx_draw_text_in(s, fonts.bold, head, "Known networks", GFX_ALIGN_LEFT, COLOR_TEXT);
    anchor_add("Known networks", gfx_rect_make(x, y, w, 40));
    y += 40;
    if (known_count == 0) {
        draw_row(s, gfx_rect_make(x, y, w, ROW_H), "None saved",
                 NULL, "Connect from the network icon on the panel");
        y += ROW_H;
    }
    for (int i = 0; i < known_count; i++) {
        draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
        int32_t bw = button_width("Forget");
        bool current = wifi.state >= NET_WIFI_CONNECTING && strcmp(wifi.ssid, known[i].ssid) == 0;
        const char *what = (known[i].flags & NET_WIFI_KNOWN_OPEN) ? "Open network"
                                                                  : "WPA2, password saved";
        char detail2[64];
        snprintf(detail2, sizeof detail2, "%s%s", what, current ? " \xC2\xB7 in use" : "");
        draw_row(s, gfx_rect_make(x, y, w - bw - 20, ROW_H), known[i].ssid, detail2, NULL);
        ui_button(s, gfx_rect_make(x + w - CARD_PAD - bw, y + (ROW_H - LOOK_BUTTON_H) / 2, bw,
                                   LOOK_BUTTON_H),
                  ID_FORGET, i, "Forget", BUTTON_NORMAL, true);
        y += ROW_H;
    }
    y = card.y + card.h + GAP_AFTER_CARD;
    if (wifi_error[0])
        y = draw_note(s, x, y, w, wifi_error) + 8;
    if (wifi.flags & NET_WIFI_FLAG_FIRMWARE_MISSING)
        y = draw_note(s, x, y, w,
                      "The Wi-Fi firmware is not on the boot medium. On the computer that "
                      "builds Kovalen, run tools/fetch_firmware.sh and build the ISO again.") + 8;
    return y + GAP_SECTION - GAP_AFTER_CARD;
}

/* The firewall card: the two switches, the allowed ports, the drops. */
static int32_t draw_firewall(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    y = draw_heading(s, x, y, w, "Firewall");
    bool on = (fw.flags & NET_FW_ENABLED) != 0, ping = (fw.flags & NET_FW_PING) != 0;
    int rows = fw_rule_count > 0 ? fw_rule_count : 1;
    struct gfx_rect card = gfx_rect_make(x, y, w, 2 * 56 + 40 + rows * ROW_H);
    draw_card(s, card);
    anchor_add("Firewall", card);
    draw_row(s, gfx_rect_make(x, y, w - 60, 56), "Firewall",
             on ? "On: the network reaches only the ports allowed below"
                : "Off: the network reaches every program that listens", NULL);
    ui_switch(s, x + w - CARD_PAD, y + 28, ID_FW_ENABLE, on, fw_root);
    y += 56;
    draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
    draw_row(s, gfx_rect_make(x, y, w - 60, 56), "Answer pings",
             ping ? "Other computers can see this one is there"
                  : "Pings from the network get no answer", NULL);
    anchor_add("Answer pings", gfx_rect_make(x, y, w, 56));
    ui_switch(s, x + w - CARD_PAD, y + 28, ID_FW_PING, ping, fw_root && on);
    y += 56;
    draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
    struct gfx_rect head = gfx_rect_make(x + CARD_PAD, y, w - 2 * CARD_PAD, 40);
    gfx_draw_text_in(s, fonts.bold, head, "Allowed in", GFX_ALIGN_LEFT, COLOR_TEXT);
    anchor_add("Allowed ports", gfx_rect_make(x, y, w, 40));
    y += 40;
    if (fw_rule_count == 0) {
        draw_row(s, gfx_rect_make(x, y, w, ROW_H), "Nothing",
                 "Replies to this computer's own connections still come in", NULL);
        y += ROW_H;
    }
    for (int i = 0; i < fw_rule_count; i++) {
        draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
        char text[NET_FW_RULE_TEXT_MAX];
        net_fw_rule_format(&fw_rules[i], text, sizeof text);
        int32_t bw = button_width("Remove");
        draw_row(s, gfx_rect_make(x, y, w - bw - 20, ROW_H), text,
                 fw_rules[i].prefix ? "Only from that network" : "From anywhere", NULL);
        ui_button(s, gfx_rect_make(x + w - CARD_PAD - bw, y + (ROW_H - LOOK_BUTTON_H) / 2, bw,
                                   LOOK_BUTTON_H),
                  ID_FW_REMOVE, i, "Remove", BUTTON_NORMAL, fw_root);
        y += ROW_H;
    }
    y = card.y + card.h + GAP_AFTER_CARD;
    /* For root a button; for others greyed out (the anchor is there for
     * search either way). */
    int32_t aw = button_width("Add Port...") + 8;
    ui_button(s, gfx_rect_make(x + w - aw, y, aw, LOOK_BUTTON_H), ID_FW_ADD, 0, "Add Port...",
              BUTTON_NORMAL, fw_root);
    anchor_add("Add Port", gfx_rect_make(x, y, w, LOOK_BUTTON_H));
    y += LOOK_BUTTON_H + 10;
    if (fw_error[0])
        y = draw_note(s, x, y, w, fw_error) + 8;
    char counts[3][32], text[400];
    format_count(fw.dropped_tcp, counts[0], sizeof counts[0]);
    format_count(fw.dropped_udp, counts[1], sizeof counts[1]);
    format_count(fw.dropped_icmp, counts[2], sizeof counts[2]);
    snprintf(text, sizeof text,
             "Dropped since startup: %s connection attempts, %s datagrams, %s pings. "
             "The rules are kept in %s.%s%s",
             counts[0], counts[1], counts[2], fw.store[0] ? fw.store : "memory only",
             (fw.flags & NET_FW_UNSAVED) ? " (Not saved yet.)" : "",
             fw_root ? ""
                     : " Only root can change the firewall (log in as root, or in the "
                       "Terminal, as root: 'firewall allow tcp 22').");
    y = draw_note(s, x, y, w, text) + 8;
    return y + GAP_SECTION - GAP_AFTER_CARD;
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    bool good = false;
    const char *title = have_status ? net_state_title(status.state, status.flags, &good)
                                    : "The network can't be asked";
    char line[160];
    if (!have_status) {
        snprintf(line, sizeof line, "SYS_NET answered %s", error_name(read_error));
    } else if (status.state == NET_STATE_ONLINE || status.state == NET_STATE_LINK_UP) {
        const struct net_adapter_info *a = NULL;
        for (int i = 0; i < adapter_count; i++)
            if (adapters[i].index == status.primary)
                a = &adapters[i];
        char address[24], link[40];
        format_ipv4(status.ipv4, address, sizeof address);
        format_link(status.speed_mbps, a != NULL && (a->flags & NET_ADAPTER_FULL_DUPLEX),
                    link, sizeof link);
        if (status.state == NET_STATE_ONLINE)
            snprintf(line, sizeof line, "%s \xC2\xB7 %s \xC2\xB7 %s", a != NULL ? a->ifname : "",
                     address, link);
        else
            snprintf(line, sizeof line, "%s \xC2\xB7 %s \xC2\xB7 waiting for a DHCP server",
                     a != NULL ? a->ifname : "", link);
    } else if (status.state == NET_STATE_UNPLUGGED && have_wifi) {
        snprintf(line, sizeof line, "Wi-Fi: %s%s%s", wifi_state_words(),
                 wifi.state >= NET_WIFI_CONNECTING ? " " : "",
                 wifi.state >= NET_WIFI_CONNECTING ? wifi.ssid : "");
    } else if (status.state == NET_STATE_UNPLUGGED) {
        snprintf(line, sizeof line, "%u adapter%s, none has a link: check the cable",
                 status.adapters, status.adapters == 1 ? "" : "s");
    } else if (status.unsupported > 0) {
        snprintf(line, sizeof line, "%s has no Kovalen driver",
                 status.unsupported_name[0] != '\0' ? status.unsupported_name : "The adapter");
    } else {
        strlcpy(line, "Kovalen found no network adapter it can drive", sizeof line);
    }
    uint32_t dot = !have_status ? COLOR_DANGER
                 : good ? COLOR_GOOD
                 : status.state == NET_STATE_LINK_UP ? COLOR_WARNING : COLOR_TEXT_3;
    struct gfx_rect hero_card = gfx_rect_make(x, y, w, 0);
    y = draw_hero(s, x, y, w, ICON_NETWORK, title, line, dot);
    hero_card.h = y - GAP_AFTER_CARD - hero_card.y;
    anchor_add("Status", hero_card);
    if (adapter_count == 0) {
        /* No adapter, so no table: a search for its rows lands on the
         * card that says why. */
        static const char *const rows[] = { "IPv4 address", "Router", "DNS server",
                                            "Hardware address", "Link speed", "Address from",
                                            "Subnet mask", "Driver", "Received", "Sent" };
        for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++)
            anchor_add(rows[i], hero_card);
    }
    if (!have_wifi) {
        /* No Wi-Fi adapter: a search for Wi-Fi lands on the card that
         * says what there is. */
        anchor_add("Wi-Fi", hero_card);
        anchor_add("Known networks", hero_card);
    }

    /* The connection test. */
    struct gfx_rect card = gfx_rect_make(x, y, w, 60);
    draw_card(s, card);
    anchor_add("Test Connection", card);
    int32_t bw = button_width("Test Connection");
    struct gfx_rect button = gfx_rect_make(x + w - CARD_PAD - bw, y + 15, bw, LOOK_BUTTON_H);
    ui_button(s, button, ID_TEST, 0, "Test Connection", BUTTON_NORMAL,
              router() != 0 && !test.running);
    int32_t tx = x + CARD_PAD, tw = button.x - 12 - tx;
    if (test.running) {
        draw_spinner(s, (float)tx + 9.0f, (float)y + 30.0f, 8.0f);
        char gw[24], text[80];
        format_ipv4(test.target, gw, sizeof gw);
        snprintf(text, sizeof text, "Asking the router (%s)... %d of %d", gw, test.sent,
                 PING_ECHOES);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(tx + 26, y, tw - 26, 60), text,
                         GFX_ALIGN_LEFT, COLOR_TEXT_2);
        app_animate();
    } else if (verdict[0] != '\0') {
        draw_status_dot(s, (float)tx + 5.0f, (float)y + 30.0f,
                        verdict_good ? COLOR_GOOD : COLOR_DANGER);
        gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(tx + 18, y + 12, tw - 18, 40),
                              verdict, GFX_ALIGN_LEFT, COLOR_TEXT);
    } else {
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(tx, y, tw, 60),
                         router() != 0 ? "Check that the router answers"
                                       : "Needs a connection with a router",
                         GFX_ALIGN_LEFT, COLOR_TEXT_2);
    }
    y += card.h + GAP_AFTER_CARD + GAP_SECTION - GAP_AFTER_CARD;

    if (have_wifi)
        y = draw_wifi(s, x, y, w);
    if (have_fw)
        y = draw_firewall(s, x, y, w);
    else {
        /* The firewall can't be asked (an older kernel?): its keywords
         * land on the status card. */
        anchor_add("Firewall", hero_card);
        anchor_add("Answer pings", hero_card);
        anchor_add("Allowed ports", hero_card);
    }

    for (int i = 0; i < adapter_count; i++)
        y = draw_adapter(s, x, y, w, &adapters[i]) + GAP_SECTION - GAP_AFTER_CARD;

    if (have_status && status.unsupported > 0) {
        char text[160];
        snprintf(text, sizeof text, "Also found: %s%s, which Kovalen has no driver for%s.",
                 status.unsupported_name[0] != '\0' ? status.unsupported_name
                                                    : "a network controller",
                 status.unsupported > 1 ? " (and others)" : "",
                 (status.flags & NET_STATUS_WIFI_PRESENT) && !have_wifi
                     ? " - only the Intel AX201 Wi-Fi card is supported" : "");
        y = draw_note(s, x, y, w, text) + 8;
    }
    y = draw_note(s, x, y, w,
                  "Kovalen drives Intel (e1000, e1000e) and Realtek (RTL8168) wired adapters "
                  "and the Intel Wi-Fi 6 AX201 (open and WPA2-Personal networks), and gets "
                  "its address by DHCP; it can't be set by hand yet. In the Terminal, 'net' "
                  "shows the same, 'wifi' scans and connects, and 'ping' asks any address.");
    return y - area.y;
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

static void firewall_result(int err)
{
    if (err == 0)
        fw_error[0] = '\0';
    else if (err == -EPERM)
        strlcpy(fw_error, "Only root may change the firewall.", sizeof fw_error);
    else
        snprintf(fw_error, sizeof fw_error, "That didn't work: %s.", error_name(err));
}

/* ---- the Add Port sheet ---- */

static void open_add(void)
{
    memset(&add, 0, sizeof add);
    add.open = true;
    control_focus(ID_SHEET_PORT, 0);
}

static bool sheet_open(void)
{
    return add.open;
}

static void close_sheet(void)
{
    add.open = false;
    app_redraw();
}

static void submit_add(void)
{
    char text[FIELD_MAX * 2 + 16];
    snprintf(text, sizeof text, "%s %s%s%s", add.protocol ? "udp" : "tcp", add.port.text,
             add.from.length ? " from " : "", add.from.text);
    struct net_fw_rule rule;
    if (add.port.length == 0 || !net_fw_rule_parse(text, &rule)) {
        strlcpy(add.error, "Give a port (1-65535) or a range like 5000-5010, and, if you "
                "like, a network like 192.168.1.0/24 or one address.", sizeof add.error);
        app_redraw();
        return;
    }
    int err = firewall_add(&rule);
    if (err == 0) {
        add.open = false;
        fw_error[0] = '\0';
        char shown[NET_FW_RULE_TEXT_MAX];
        net_fw_rule_format(&rule, shown, sizeof shown);
        app_toast(false, "Allowed in: %s.", shown);
    } else if (err == -EEXIST) {
        strlcpy(add.error, "That port is already allowed.", sizeof add.error);
    } else if (err == -ENOSPC) {
        snprintf(add.error, sizeof add.error, "The firewall holds %d rules at most; remove "
                 "one first.", NET_FW_RULES_MAX);
    } else if (err == -EPERM) {
        strlcpy(add.error, "Only root may change the firewall.", sizeof add.error);
    } else {
        snprintf(add.error, sizeof add.error, "That didn't work: %s.", error_name(err));
    }
    read_firewall();
    app_redraw();
}

static void draw_sheet(struct gfx_surface *s, struct gfx_rect panel)
{
    int32_t height = 330 + (add.error[0] ? 44 : 0);
    struct gfx_rect box = draw_sheet_box(s, panel, 420, height, "Allow a Port In");
    int32_t x = box.x + 22, w = box.w - 44, y = box.y + 54;
    static const char *const protocols[] = { "TCP", "UDP" };
    gfx_draw_text(s, fonts.normal, x, y + 6, "Kind", COLOR_TEXT_2);
    ui_segmented(s, x + w, y + 14, ID_SHEET_PROTO, protocols, 2, add.protocol, true);
    y += 40;
    gfx_draw_text(s, fonts.normal, x, y, "Port or range", COLOR_TEXT_2);
    y += fonts.normal->line_height + 4;
    ui_field(s, gfx_rect_make(x, y, w, 32), ID_SHEET_PORT, &add.port, "e.g. 22 or 5000-5010",
             true);
    y += 44;
    gfx_draw_text(s, fonts.normal, x, y, "Only from (leave empty: from anywhere)", COLOR_TEXT_2);
    y += fonts.normal->line_height + 4;
    ui_field(s, gfx_rect_make(x, y, w, 32), ID_SHEET_FROM, &add.from, "e.g. 192.168.1.0/24",
             true);
    y += 44;
    if (add.error[0]) {
        y += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x, y, w, 40), add.error,
                                   GFX_ALIGN_LEFT, COLOR_DANGER) + 6;
    }
    y = draw_note(s, x - 2, y, w + 4, "Programs listening on that port can then be reached "
                  "from the network. The rule is saved for the next start.") + 8;
    int32_t ok_w = button_width("Allow") + 8, cancel_w = button_width("Cancel") + 8;
    int32_t right = x + w;
    ui_button(s, gfx_rect_make(right - ok_w, y, ok_w, 32), ID_SHEET_OK, 0, "Allow",
              BUTTON_PRIMARY, true);
    ui_button(s, gfx_rect_make(right - ok_w - 10 - cancel_w, y, cancel_w, 32), ID_SHEET_CANCEL,
              0, "Cancel", BUTTON_NORMAL, true);
}

static bool key(const struct input_event *e)
{
    if (!add.open || e->action == KEY_ACTION_RELEASE)
        return false;
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
        if (controls.focus_id == ID_SHEET_PORT) {
            control_focus(ID_SHEET_FROM, 0);
            return true;
        }
        if (controls.focus_id == ID_SHEET_FROM) {
            submit_add();
            return true;
        }
        return false;
    }
    if (controls.focus_id == ID_SHEET_PORT)
        return field_key(&add.port, e);
    if (controls.focus_id == ID_SHEET_FROM)
        return field_key(&add.from, e);
    return false;
}

static void activate(int id, int value)
{
    switch (id) {
    case ID_FW_ADD:
        open_add();
        break;
    case ID_SHEET_PROTO:
        add.protocol = value == 1;
        break;
    case ID_SHEET_OK:
        submit_add();
        break;
    case ID_SHEET_CANCEL:
        add.open = false;
        break;
    case ID_TEST:
        start_test();
        break;
    case ID_WIFI:
        wifi_result(wifi_enable(wifi.state == NET_WIFI_OFF));
        break;
    case ID_FORGET:
        if (value >= 0 && value < known_count)
            wifi_result(wifi_forget(known[value].ssid, strlen(known[value].ssid)));
        break;
    case ID_FW_ENABLE:
        firewall_result(firewall_set(NET_FW_OPT_ENABLED, !(fw.flags & NET_FW_ENABLED)));
        break;
    case ID_FW_PING:
        firewall_result(firewall_set(NET_FW_OPT_PING, !(fw.flags & NET_FW_PING)));
        break;
    case ID_FW_REMOVE:
        if (value >= 0 && value < fw_rule_count)
            firewall_result(firewall_remove(&fw_rules[value]));
        break;
    default:
        break;
    }
    read_all();
    read_known();
    read_firewall();
    app_redraw();
}

const struct page page_network = {
    .name = "Network",
    .key = "network",
    .keywords = "Test Connection|Ping=Test Connection|Internet=Test Connection|"
                "IPv4 address|IP address=IPv4 address|Router|Gateway=Router|DNS server|"
                "Hardware address|MAC=Hardware address|Ethernet=Status|Cable=Status|"
                "Wi-Fi|Wireless=Wi-Fi|Known networks|Saved networks=Known networks|"
                "Forget=Known networks|SSID=Known networks|Link speed|DHCP=Address from|Subnet mask|Driver|Received|Sent|"
                "Firewall|Ports=Allowed ports|Allowed ports|Open port=Allowed ports|"
                "Answer pings|Security=Firewall|Add Port|Allow a port=Add Port",
    .icon = ICON_NETWORK,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .key_press = key,
    .sheet_open = sheet_open,
    .draw_sheet = draw_sheet,
    .close_sheet = close_sheet,
    .tick = tick,
    .work = work,
};
