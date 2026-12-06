/*
 * ifconfig - show the network adapters: link, MAC and IPv4 addresses,
 * counters. (Also `net`: the same.)
 *
 *   ifconfig          every adapter, and network cards without a driver
 *
 * It only looks: the addresses come from DHCP by themselves (src/net/).
 * Everything comes from one system call, SYS_NET (abi/net.h):
 * NET_STATUS for the summary, NET_INFO for each adapter.
 */
#include "kovalen.h"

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

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    struct net_status status;
    if (net_status(&status) < 0) {
        printf("ifconfig: the kernel has no networking\n");
        return 1;
    }
    static const char *const states[] = {
        "no network adapter", "cable unplugged", "connected, no address yet", "online",
    };
    printf("Network: %s\n", status.state <= NET_STATE_ONLINE ? states[status.state] : "?");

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
