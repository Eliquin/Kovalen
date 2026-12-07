/*
 * fuzz_netsvc.c - what a broken or hostile netk could tell the kernel
 * about addresses (NET_SVC_ADDRESS) (tools/fuzz/net).
 *
 * netk reads what strangers send, so it is the service most likely to be
 * taken over; the kernel must not trust it more than any program. Each
 * record is an address request exactly as netk would pass it:
 *
 *   wait (1)     whole seconds that pass first (net.c's tick: a lease
 *                running out, the link going down drops the address)
 *   flags (1)    bit 0: the cable comes out first; bit 1: and goes back
 *   request      sizeof (struct net_svc_address) bytes, as in memory
 *
 * It goes through net_service_check_address as NET_SVC_ADDRESS does;
 * what passes is given to net_set_address. Promises checked: what passed
 * is a host address with a contiguous mask of /8 or longer, its gateway
 * on its network, a NUL-terminated domain; then a ping to the new
 * address and a route lookup run with it, as the next frames would.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "net/net.h"
#include "net/service.h"
#include "drivers/net/netdev.h"

const char *fuzz_target_name = "netsvc";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "netsvc: broken promise: %s\n", #c); abort(); } } while (0)

static bool host(uint32_t a)
{
    return (a >> 24) != 0 && (a >> 24) != 127 && (a >> 28) < 0xE && a != 0xFFFFFFFFu;
}

static void apply(struct netdev *dev, const struct net_svc_address *a)
{
    struct netdev_ipv4 ip;
    if (!net_service_check_address(a, fuzz_now_ms, &ip))
        return;
    if (a->address == 0) {
        if (dev->ip.from_dhcp)
            net_set_address(dev, NULL);
        return;
    }
    uint32_t m = ip.netmask;
    CHECK(host(ip.address));
    CHECK((m >> 24) == 0xFF && (~m & (~m + 1)) == 0);
    CHECK(ip.gateway == 0 || ((ip.gateway ^ ip.address) & m) == 0);
    CHECK(ip.dns_count <= NET_DNS_SERVERS_MAX);
    CHECK(memchr(ip.domain, 0, sizeof ip.domain) != NULL);
    if (!dev->link_up)
        return;                         /* -ENETDOWN                        */
    net_set_address(dev, &ip);
    CHECK(dev->ip.address == ip.address && dev->ip.from_dhcp);

    /* Use it: a ping from the gateway to it, and a route somewhere. */
    uint8_t echo[16] = { 8, 0, 0, 0, 0, 1, 0, 1, 'f', 'u', 'z', 'z' };
    uint8_t frame[ETH_FRAME_MAX];
    fuzz_receive(frame, fuzz_ipv4(frame, ip.gateway ? ip.gateway : FUZZ_PEER, ip.address,
                                  IP_PROTO_ICMP, echo, sizeof echo, true));
    struct netdev *out;
    uint32_t hop;
    net_route(0x08080808u, &out, &hop);
    net_route(ip.address ^ 1, &out, &hop);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static bool up;
    if (!up) {
        net_init();
        up = true;
    }
    struct netdev *dev = fuzz_eth0();
    dev->link_up = false;
    fuzz_tick();
    net_set_address(dev, NULL);
    dev->link_up = true;
    fuzz_now_ms += 1000;
    fuzz_tick();

    struct fuzz_input in = { data, size, 0 };
    for (int records = 0; fuzz_left(&in) > 0 && records < 8; records++) {
        unsigned wait = fuzz_u8(&in);
        for (unsigned i = 0; i < wait * 10; i++) {
            fuzz_now_ms += 100;
            fuzz_tick();
        }
        uint8_t flags = fuzz_u8(&in);
        if (flags & 1) {
            dev->link_up = false;
            fuzz_tick();
            CHECK(!dev->ip.from_dhcp || dev->ip.address == 0);
        }
        if (flags & 2)
            dev->link_up = true;
        struct net_svc_address a;
        memset(&a, 0, sizeof a);
        fuzz_bytes(&in, (uint8_t *)&a, sizeof a);
        apply(dev, &a);
    }
    return 0;
}
