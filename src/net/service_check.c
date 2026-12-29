/*
 * service_check.c - does an address netk hands the kernel make sense?
 * (NET_SVC_ADDRESS, net/service.c).
 *
 * Kept apart from service.c, which needs processes and wait queues, so
 * the host fuzzer (tools/fuzz/net, target "netsvc") can feed it anything
 * a broken or hostile netk could send, and then give what passes to
 * net_set_address as the kernel does.
 */
#include "net/service.h"
#include "net/net.h"
#include "drivers/net/netdev.h"
#include "lib/string.h"

/* Could `a` be a machine's own address? Not nobody (0.x), not loopback,
 * multicast or the broadcast address. */
static bool host_address(uint32_t a)
{
    return (a >> 24) != 0 && (a >> 24) != 127 && (a >> 28) < 0xE && a != IPV4_BROADCAST;
}

/* Letters, digits, '-' and '.', no empty labels, NUL-terminated. */
static bool domain_ok(const char *d, size_t size)
{
    size_t n = strnlen(d, size);
    if (n == size)
        return false;
    if (n == 0)
        return true;
    if (d[0] == '.' || d[n - 1] == '.')
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = d[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '-' || (c == '.' && d[i - 1] != '.');
        if (!ok)
            return false;
    }
    return true;
}

bool net_service_check_address(const struct net_svc_address *a, uint64_t now_ms,
                               struct netdev_ipv4 *out)
{
    memset(out, 0, sizeof *out);
    if (a->address == 0)
        return true;                    /* a release                          */
    uint32_t m = a->netmask;
    if (!host_address(a->address) || m == 0 || (~m & (~m + 1)) != 0 || (m >> 24) != 0xFF)
        return false;
    if (m < 0xFFFFFFFEu && ((a->address & ~m) == 0 || (a->address | m) == ~0u))
        return false;
    if (a->gateway != 0 && (((a->gateway ^ a->address) & m) != 0 || a->gateway == a->address ||
                            !host_address(a->gateway) || (a->gateway | m) == ~0u))
        return false;
    if (a->dns_count > NET_DNS_SERVERS_MAX || !domain_ok(a->domain, sizeof a->domain))
        return false;
    for (uint32_t i = 0; i < a->dns_count; i++)
        if (!host_address(a->dns[i]))
            return false;
    if (a->lease_s < 1)
        return false;
    out->address = a->address;
    out->netmask = m;
    out->gateway = a->gateway;
    out->dns_count = a->dns_count;
    memcpy(out->dns_servers, a->dns, a->dns_count * sizeof a->dns[0]);
    out->dns = a->dns_count > 0 ? a->dns[0] : 0;
    /* The name only: bytes after its '\0' stay 0 (K889; out was cleared). */
    memcpy(out->domain, a->domain, strnlen(a->domain, sizeof a->domain));
    out->from_dhcp = true;
    /* 0xFFFFFFFF is "forever" (RFC 2131 3.3), kept as 0. Otherwise the
     * end saturates: lease_s * 1000 fits (< 2^42), but now_ms is the
     * caller's and a sum past 2^64 would wrap to a lease that ended long
     * ago - or to 0, "forever". UINT64_MAX - 1 is "never, in practice"
     * without meaning "forever". */
    if (a->lease_s == 0xFFFFFFFFu) {
        out->lease_end_ms = 0;
    } else {
        uint64_t length_ms = (uint64_t)a->lease_s * 1000;
        out->lease_end_ms = now_ms > UINT64_MAX - 1 - length_ms ? UINT64_MAX - 1
                                                                 : now_ms + length_ms;
    }
    return true;
}
