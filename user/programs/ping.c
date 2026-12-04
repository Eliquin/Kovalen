/*
 * ping - is that machine there? Sends ICMP echo requests, one a second,
 * and shows each answer and how long it took.
 *
 *   ping ADDRESS [COUNT]      e.g. ping 10.0.2.2, ping 10.0.2.2 10
 *   ping gateway [COUNT]      the router the DHCP server named
 *
 * Default 4 pings; Ctrl+C stops it. Exit code 0 if any answer came, 1 if
 * none, 2 for a wrong command line. There is no DNS: names don't work,
 * only numbers. The work is the kernel's (SYS_NET's NET_PING, src/net/).
 */
#include "learnos.h"

#define TIMEOUT_MS 2000

static void print_ipv4(uint32_t a)
{
    printf("%u.%u.%u.%u", a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF);
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 3) {
        printf("usage: ping ADDRESS [COUNT]   e.g. ping 10.0.2.2, ping gateway\n");
        return 2;
    }
    uint32_t address;
    if (strcmp(argv[1], "gateway") == 0) {
        struct net_status status;
        if (net_status(&status) < 0 || status.gateway == 0) {
            printf("ping: no gateway known (no network address yet?)\n");
            return 1;
        }
        address = status.gateway;
    } else if (!net_parse_ipv4(argv[1], &address)) {
        printf("ping: '%s' is not an IPv4 address like 10.0.2.2 (names need DNS, "
               "which LearnOS doesn't have)\n", argv[1]);
        return 2;
    }
    int64_t count = 4;
    if (argc == 3 && (!parse_int(argv[2], &count) || count < 1 || count > 1000)) {
        printf("ping: COUNT must be 1 to 1000\n");
        return 2;
    }

    printf("PING ");
    print_ipv4(address);
    printf(": %d data bytes\n", NET_PING_PAYLOAD);
    int64_t received = 0;
    uint32_t fastest = UINT32_MAX, slowest = 0;
    uint64_t total = 0;
    for (int64_t i = 0; i < count; i++) {
        uint64_t start = uptime_ms();
        struct net_ping_result r;
        int err = net_ping(address, TIMEOUT_MS, &r);
        if (err == 0) {
            received++;
            printf("%u bytes from ", r.bytes + 8);
            print_ipv4(r.address);
            printf(": seq=%u ttl=%u time%s%u ms\n", r.sequence, r.ttl,
                   r.rtt_ms == 0 ? "<" : "=", r.rtt_ms == 0 ? 1 : r.rtt_ms);
            fastest = r.rtt_ms < fastest ? r.rtt_ms : fastest;
            slowest = r.rtt_ms > slowest ? r.rtt_ms : slowest;
            total += r.rtt_ms;
        } else {
            printf("no answer: %s\n", error_name(-err));
            /* Without an adapter, cable or address, trying again won't help. */
            if (err == -ENODEV || err == -ENETDOWN || err == -ENETUNREACH)
                return 1;
        }
        uint64_t spent = uptime_ms() - start;
        if (i + 1 < count && spent < 1000)
            sleep_ms(1000 - spent);
    }
    printf("--- ");
    print_ipv4(address);
    printf(": %ld sent, %ld received, %ld%% lost", (long)count, (long)received,
           (long)((count - received) * 100 / count));
    if (received > 0)
        printf("; time min/avg/max %u/%lu/%u ms", fastest, (unsigned long)(total / received),
               slowest);
    printf("\n");
    return received > 0 ? 0 : 1;
}
