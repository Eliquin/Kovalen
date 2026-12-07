/*
 * fuzz_dhcp.c - netk's DHCP client (user/programs/netk/dhcp.c), answered
 * by a server that says anything (tools/fuzz/net).
 *
 * The pieces are joined as on the machine: a message arrives as a frame
 * on eth0, goes through the kernel's IPv4 and UDP code to net.c, which
 * hands it to the network service (fuzz_on_dhcp here, the channel in
 * net/service.c there); netk's client judges it and asks for an address
 * (NET_SVC_ADDRESS), which goes through the kernel's own checks
 * (net_service_check_address) and, if they pass, to net_set_address. The
 * adapter's new state is then reported back to the client, as the
 * kernel's ADAPTER event would.
 *
 * Every input starts with the cable plugged in afresh and a client that
 * knows nothing. The input is a list of records:
 *
 *   wait (1)     whole seconds that pass first (the client's timers -
 *                retries, renewing, rebinding - and the kernel's: the
 *                lease running out)
 *   kind (1)     bit 0: the BOOTP header is made right - a reply, the
 *                       transaction id the client used last, its MAC
 *                       and the magic cookie - so the options get read;
 *                       otherwise the bytes go as they are
 *                bit 1: the cable comes out and goes in again first
 *   yiaddr (4)   the address offered (with bit 0)
 *   length (2)   then that many bytes: the options (bit 0) or the
 *                whole message
 *
 * Promises checked: every message the client sends is a size the kernel
 * accepts, and a client only ever sends on an adapter that exists.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "net/net.h"
#include "net/service.h"
#include "drivers/net/netdev.h"
#include "netk.h"

const char *fuzz_target_name = "dhcp";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "dhcp: broken promise: %s\n", #c); abort(); } } while (0)

static uint32_t client_xid;
static uint32_t random_state;
static struct net_svc_adapter reported;

/* ------------------------------------------------- the pretend kernel -- */

static int k_dhcp_send(uint32_t adapter, const void *message, size_t size, uint32_t from)
{
    CHECK(adapter == 0);
    CHECK(size >= NET_SVC_DHCP_MIN && size <= NET_SVC_DHCP_MAX);
    struct netdev *dev = fuzz_eth0();
    if (!dev->link_up)
        return -ENETDOWN;
    if (from != 0 && from != dev->ip.address)
        return -EINVAL;
    client_xid = netk_be32((const uint8_t *)message + 4);
    return 0;
}

static int k_address(const struct net_svc_address *a)
{
    CHECK(a->adapter == 0);
    struct netdev_ipv4 ip;
    if (!net_service_check_address(a, fuzz_now_ms, &ip))
        return -EINVAL;
    struct netdev *dev = fuzz_eth0();
    if (a->address != 0 && !dev->link_up)
        return -ENETDOWN;
    if (a->address == 0 && !dev->ip.from_dhcp)
        return 0;
    net_set_address(dev, a->address != 0 ? &ip : NULL);
    return 0;
}

static int k_eapol_send(uint32_t handshake, const void *frame, size_t size)
{
    CHECK(!"the DHCP client sent an EAPOL frame");
    return -EINVAL;
}

static int k_keys(const struct net_svc_keys *keys)
{
    CHECK(!"the DHCP client installed keys");
    return -EINVAL;
}

static int k_failed(uint32_t handshake, uint32_t reason, const char *message)
{
    CHECK(!"the DHCP client failed a handshake");
    return -EINVAL;
}

static void k_random(void *out, size_t size)
{
    uint8_t *p = out;
    for (size_t i = 0; i < size; i++) {
        random_state = random_state * 1103515245u + 12345u;
        p[i] = (uint8_t)(random_state >> 16);
    }
}

static const struct netk_io kernel = {
    k_dhcp_send, k_address, k_eapol_send, k_keys, k_failed, k_random,
};

/* The adapter as the kernel's ADAPTER event would describe it; told to
 * the client when it changed (the kernel's dirty bit). */
static void report_adapter(bool always)
{
    struct netdev *dev = fuzz_eth0();
    struct net_svc_adapter s;
    memset(&s, 0, sizeof s);
    memcpy(s.mac, dev->mac, 6);
    s.flags = (dev->link_up ? NET_SVC_ADAPTER_LINK : 0) |
              (dev->ip.from_dhcp ? NET_SVC_ADAPTER_FROM_DHCP : 0);
    s.address = dev->ip.address;
    s.netmask = dev->ip.netmask;
    s.gateway = dev->ip.gateway;
    if (dev->ip.address != 0)
        s.lease_left_s = dev->ip.lease_end_ms == 0 ? 0xFFFFFFFFu
                         : dev->ip.lease_end_ms > fuzz_now_ms
                         ? (uint32_t)((dev->ip.lease_end_ms - fuzz_now_ms) / 1000) : 0;
    if (always || memcmp(&s, &reported, sizeof s) != 0) {
        reported = s;
        dhcp_adapter(0, &s, fuzz_now_ms);
    }
}

static void on_dhcp(uint32_t index, const uint8_t *message, size_t size)
{
    CHECK(index == 0 && size <= NET_SVC_FRAME_MAX);
    dhcp_receive(index, message, size, fuzz_now_ms);
}

/* Time passes: the kernel's 100 ms tick and the client's timers. */
static void pass(unsigned seconds)
{
    for (unsigned s = 0; s < seconds; s++) {
        for (int i = 0; i < 10; i++) {
            fuzz_now_ms += 100;
            fuzz_tick();
        }
        report_adapter(false);
        dhcp_tick(fuzz_now_ms);
        report_adapter(false);
    }
}

static void cable(bool in)
{
    struct netdev *dev = fuzz_eth0();
    dev->link_up = in;
    fuzz_tick();                        /* the kernel drops a DHCP address */
    report_adapter(false);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static bool up;
    if (!up) {
        net_init();
        fuzz_on_dhcp = on_dhcp;
        netk_io = &kernel;
        up = true;
    }
    struct netdev *dev = fuzz_eth0();
    /* The cable out and in again, and a client that starts over. */
    dev->link_up = false;
    fuzz_tick();
    net_set_address(dev, NULL);
    dhcp_reset();
    random_state = 1;
    client_xid = 0;
    memset(&reported, 0, sizeof reported);
    dev->link_up = true;
    fuzz_now_ms += 1000;
    fuzz_tick();
    report_adapter(true);

    struct fuzz_input in = { data, size, 0 };
    static uint8_t message[ETH_FRAME_MAX], udp[ETH_FRAME_MAX], frame[ETH_FRAME_MAX];
    for (int records = 0; fuzz_left(&in) > 0 && records < 16; records++) {
        pass(fuzz_u8(&in));
        uint8_t kind = fuzz_u8(&in);
        uint32_t yiaddr = fuzz_u32(&in);
        size_t length = fuzz_u16(&in);
        if (kind & 2) {
            cable(false);
            cable(true);
        }
        size_t n;
        if (kind & 1) {
            memset(message, 0, 240);
            message[0] = 2;                     /* a reply */
            message[1] = 1;                     /* Ethernet */
            message[2] = 6;
            put_be32(message + 4, client_xid);
            put_be32(message + 16, yiaddr);
            memcpy(message + 28, dev->mac, 6);
            put_be32(message + 236, 0x63825363);
            n = 240 + fuzz_bytes(&in, message + 240, length % (sizeof message - 240 - 28 - 20 - ETH_HEADER));
        } else {
            n = fuzz_bytes(&in, message, length % (sizeof message - 28 - 20 - ETH_HEADER));
        }
        put_be16(udp, 67);
        put_be16(udp + 2, 68);
        put_be16(udp + 4, (uint16_t)(8 + n));
        put_be16(udp + 6, 0);                   /* no checksum: allowed */
        memcpy(udp + 8, message, n);
        fuzz_receive(frame, fuzz_ipv4(frame, FUZZ_PEER, 0xFFFFFFFFu, IP_PROTO_UDP, udp, 8 + n, false));
        report_adapter(false);
    }
    return 0;
}
