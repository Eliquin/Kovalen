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
 * Nothing here can be CHANGED: LearnOS takes its address from DHCP and
 * has no way to set one by hand yet. The page says what is there.
 */
#include "settingsapp.h"

enum { ID_TEST = 1 };

static struct net_status status;
static bool have_status;
static struct net_adapter_info adapters[NET_ADAPTERS_MAX];
static int adapter_count;
static int read_error;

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
}

static void enter(void)
{
    read_all();
}

static bool tick(void)
{
    struct net_status before = status;
    struct net_adapter_info old[NET_ADAPTERS_MAX];
    int old_count = adapter_count;
    memcpy(old, adapters, sizeof old);
    read_all();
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
    strlcpy(state, !up ? "No cable (no link)" : ip ? "Connected" : "Getting an address...",
            sizeof state);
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
        "Cable plugged in or out",
    };
    const char *values[] = {
        state, mac, link, address, mask, gateway, dns, lease, driver, rx, tx, problems,
        changes,
    };
    return draw_table(s, x, y, w, labels, values, 13);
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
    } else if (status.state == NET_STATE_UNPLUGGED) {
        snprintf(line, sizeof line, "%u adapter%s, none has a link: check the cable",
                 status.adapters, status.adapters == 1 ? "" : "s");
    } else if (status.unsupported > 0) {
        snprintf(line, sizeof line, "%s has no LearnOS driver",
                 status.unsupported_name[0] != '\0' ? status.unsupported_name : "The adapter");
    } else {
        strlcpy(line, "LearnOS found no network adapter it can drive", sizeof line);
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

    for (int i = 0; i < adapter_count; i++)
        y = draw_adapter(s, x, y, w, &adapters[i]) + GAP_SECTION - GAP_AFTER_CARD;

    if (have_status && status.unsupported > 0) {
        char text[160];
        snprintf(text, sizeof text, "Also found: %s%s, which LearnOS has no driver for%s.",
                 status.unsupported_name[0] != '\0' ? status.unsupported_name
                                                    : "a network controller",
                 status.unsupported > 1 ? " (and others)" : "",
                 (status.flags & NET_STATUS_WIFI_PRESENT) ? " - Wi-Fi is not supported yet"
                                                          : "");
        y = draw_note(s, x, y, w, text) + 8;
    }
    y = draw_note(s, x, y, w,
                  "LearnOS drives Intel (e1000, e1000e) and Realtek (RTL8168) wired adapters "
                  "and gets its address by DHCP; it can't be set by hand yet. In the Terminal, "
                  "'net' shows the same and 'ping' asks any address.");
    return y - area.y;
}

static void activate(int id, int value)
{
    (void)value;
    if (id == ID_TEST)
        start_test();
    app_redraw();
}

const struct page page_network = {
    .name = "Network",
    .key = "network",
    .keywords = "Test Connection|Ping=Test Connection|Internet=Test Connection|"
                "IPv4 address|IP address=IPv4 address|Router|Gateway=Router|DNS server|"
                "Hardware address|MAC=Hardware address|Ethernet=Status|Cable=Status|"
                "Wi-Fi=|Link speed|DHCP=Address from|Subnet mask|Driver|Received|Sent",
    .icon = ICON_NETWORK,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .tick = tick,
    .work = work,
};
