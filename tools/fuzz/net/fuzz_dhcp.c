/*
 * fuzz_dhcp.c - the DHCP client, answered by a server that says anything
 * (tools/fuzz/net).
 *
 * Every input starts with the adapter's cable plugged in afresh, so the
 * client is looking for a server. The input is then a list of messages
 * "from the server", each sent as a UDP broadcast from port 67 to 68:
 *
 *   wait (1)     whole seconds that pass first (the client's timers run:
 *                retries, renewing, the lease running out)
 *   kind (1)     bit 0: the BOOTP header is made right - a reply, the
 *                       transaction id the client used last, its MAC
 *                       and the magic cookie - so the options get read;
 *                       otherwise the bytes go as they are
 *                bit 1: a message from another machine (10.0.2.3)
 *   yiaddr (4)   the address offered (with bit 0)
 *   length (2)   then that many bytes: the options (bit 0) or the
 *                whole message
 *
 * What the client does with the answers - the address, netmask, router
 * and DNS server it takes - goes to net_set_address() as on the real
 * machine, so that is fuzzed too.
 */
#include <string.h>
#include "fuzz_net.h"
#include "net/net.h"
#include "drivers/net/netdev.h"

const char *fuzz_target_name = "dhcp";

static uint32_t client_xid;

static void on_transmit(const uint8_t *frame, size_t length)
{
    if (length < ETH_HEADER + 28 + 240 || be16(frame + 12) != ETHERTYPE_IPV4)
        return;
    const uint8_t *ip = frame + ETH_HEADER;
    const uint8_t *udp = ip + (ip[0] & 0xF) * 4;
    if (ip[9] == IP_PROTO_UDP && be16(udp) == 68 && be16(udp + 2) == 67)
        client_xid = be32(udp + 8 + 4);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static bool up;
    if (!up) {
        net_init();
        fuzz_on_transmit = on_transmit;
        up = true;
    }
    struct netdev *dev = fuzz_eth0();
    /* The cable out and in again: the client starts over. */
    dev->link_up = false;
    fuzz_tick();
    net_set_address(dev, 0, 0, 0, 0, 0, false);
    dev->link_up = true;
    fuzz_random_reset();
    client_xid = 0;
    fuzz_now_ms += 1000;
    fuzz_tick();

    struct fuzz_input in = { data, size, 0 };
    static uint8_t message[ETH_FRAME_MAX], udp[ETH_FRAME_MAX], frame[ETH_FRAME_MAX];
    for (int records = 0; fuzz_left(&in) > 0 && records < 16; records++) {
        unsigned wait = fuzz_u8(&in);
        for (unsigned i = 0; i < wait * 10; i++) {
            fuzz_now_ms += 100;
            fuzz_tick();
        }
        uint8_t kind = fuzz_u8(&in);
        uint32_t yiaddr = fuzz_u32(&in);
        size_t length = fuzz_u16(&in);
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
        uint32_t from = (kind & 2) ? 0x0A000203u : FUZZ_PEER;
        fuzz_receive(frame, fuzz_ipv4(frame, from, 0xFFFFFFFFu, IP_PROTO_UDP, udp, 8 + n, false));
    }
    return 0;
}
