/*
 * page_ethernet.c - Ethernet (under Network): each wired adapter in full,
 * and part_adapter(), the adapter's table the Wi-Fi page shows too.
 *
 * WHERE IT COMES FROM: NET_INFO (SYS_NET, abi/net.h) - each adapter's
 * name and driver, MAC address, link speed and duplex, IPv4 address,
 * mask, router, DNS server, how long the DHCP lease has left, and the
 * packet counters. Read once a second while the page is shown; kui
 * repaints only the values that changed (the counters while there is
 * traffic).
 *
 * Nothing here can be changed: Kovalen takes the address from DHCP and
 * has no way to set one by hand yet; the page says so instead of showing
 * fields that would do nothing.
 */
#include "settingsapp.h"

static struct net_adapter_info adapters[NET_ADAPTERS_MAX];
static int adapter_count;
static int read_error;

static void read_all(void)
{
    long n = net_info(adapters, NET_ADAPTERS_MAX);
    read_error = n < 0 ? (int)n : 0;
    adapter_count = n < 0 ? 0 : n > NET_ADAPTERS_MAX ? NET_ADAPTERS_MAX : (int)n;
    for (int i = 0; i < adapter_count; i++) {
        adapters[i].name[NET_NAME_MAX - 1] = '\0';
        adapters[i].driver[sizeof adapters[i].driver - 1] = '\0';
        adapters[i].ifname[sizeof adapters[i].ifname - 1] = '\0';
        adapters[i].location[sizeof adapters[i].location - 1] = '\0';
    }
}

static void enter(void)
{
    read_all();
}

static bool tick(void)
{
    read_all();
    return true;
}

/* "1 day, 2 hours left" for a DHCP lease. */
static void lease_text(const struct net_adapter_info *a, char *out, size_t size)
{
    if (!(a->flags & NET_ADAPTER_IPV4)) {
        strlcpy(out, "None yet", size);
        return;
    }
    if (!(a->flags & NET_ADAPTER_DHCP)) {
        strlcpy(out, "Set in the kernel", size);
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

void part_adapter(kui_ui *ui, const struct net_adapter_info *a)
{
    char heading[96];
    snprintf(heading, sizeof heading, "%s: %s", a->ifname, a->name);
    part_heading(ui, heading);
    bool up = (a->flags & NET_ADAPTER_LINK_UP) != 0;
    bool ip = (a->flags & NET_ADAPTER_IPV4) != 0;
    bool wireless = (a->flags & NET_ADAPTER_WIRELESS) != 0;
    char state[48], mac[24], link[40], address[40], mask[24], gateway[24], dns[24], lease[80],
         driver[64], rx[64], tx[64], problems[96], changes[24];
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
    const char *const labels[] = {
        "Status", "Hardware address", "Link speed", "IPv4 address", "Subnet mask", "Router",
        "DNS server", "Address from", "Driver", "Received", "Sent", "Problems",
        wireless ? "Connections made or lost" : "Cable plugged in or out",
    };
    const char *const values[] = {
        state, mac, link, address, mask, gateway, dns, lease, driver, rx, tx, problems,
        changes,
    };
    part_table(ui, a->ifname, labels, values, 13);
}

static void view(kui_ui *ui)
{
    int wired = 0, linked = 0;
    for (int i = 0; i < adapter_count; i++)
        if (!(adapters[i].flags & NET_ADAPTER_WIRELESS)) {
            wired++;
            linked += (adapters[i].flags & NET_ADAPTER_LINK_UP) != 0;
        }
    char line[96];
    if (read_error < 0)
        snprintf(line, sizeof line, "The adapters can't be read: %s", error_name(read_error));
    else if (wired == 0)
        strlcpy(line, "No wired adapter Kovalen can drive", sizeof line);
    else
        snprintf(line, sizeof line, "%d adapter%s, %d with a cable", wired,
                 wired == 1 ? "" : "s", linked);
    part_hero(ui, ICON_ETHERNET, "Ethernet", line,
              read_error < 0 ? DOT_DANGER : linked > 0 ? DOT_GOOD : DOT_GREY);
    for (int i = 0; i < adapter_count; i++)
        if (!(adapters[i].flags & NET_ADAPTER_WIRELESS))
            part_adapter(ui, &adapters[i]);
    part_note(ui, "Kovalen drives Intel (e1000, e1000e) and Realtek (RTL8168) wired adapters "
                  "and gets the address by DHCP; a fixed address can't be set by hand yet. "
                  "In the Terminal, 'net' shows the same.");
}

const struct page page_ethernet = {
    .name = "Ethernet",
    .key = "network/ethernet",
    .aliases = "ethernet|wired|lan",
    .keywords = "IPv4 address|IP address=IPv4 address|Router|Gateway=Router|DNS server|"
                "Hardware address|MAC=Hardware address|Cable=Status|Status|Link speed|"
                "DHCP=Address from|Address from|Subnet mask|Driver|Received|Sent|Problems",
    .icon = ICON_ETHERNET,
    .enter = enter,
    .view = view,
    .tick = tick,
};
