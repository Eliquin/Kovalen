/*
 * nettest - checks the SYS_NET system call from user mode (run by the
 * kernel tests, src/net/net_test.c).
 *
 *   nettest            the argument checks only (any machine)
 *   nettest online     also: an adapter with MAC 52:54:00:12:34:56 is
 *                      online, and 10.0.2.2 (QEMU's gateway) answers a ping
 *
 * Exit code = the number of failed checks (0 = all passed).
 */
#include "learnos.h"

static int failures;

#define EXPECT(call, expected)                                                 \
    do {                                                                       \
        int64_t got_ = (int64_t)(call);                                        \
        if (got_ != (int64_t)(expected)) {                                     \
            printf("nettest: FAILED line %d: %s = %ld, expected %ld\n",        \
                   __LINE__, #call, (long)got_, (long)(expected));             \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define KERNEL_ADDRESS  0xffffffff80000000ull
#define UNMAPPED        0x0000000000001000ull
#define NONCANONICAL    0x0000900000000000ull
#define CODE            0x400000ull         /* our own code: read-only */

static void test_arguments(void)
{
    struct net_status status;
    struct net_adapter_info info[NET_ADAPTERS_MAX + 2];
    struct net_ping_result result;

    /* Unknown operations. */
    EXPECT(syscall2(SYS_NET, 3, &status), -EINVAL);
    EXPECT(syscall2(SYS_NET, 0x100000000ull, &status), -EINVAL);
    EXPECT(syscall2(SYS_NET, (uint64_t)-1, &status), -EINVAL);

    /* NET_STATUS: only a writable buffer of ours will do. */
    EXPECT(net_status(&status), 0);
    EXPECT(status.state <= NET_STATE_ONLINE, 1);
    EXPECT(status.generation != 0, 1);
    EXPECT(net_status(NULL), -EFAULT);
    EXPECT(net_status((struct net_status *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(net_status((struct net_status *)UNMAPPED), -EFAULT);
    EXPECT(net_status((struct net_status *)NONCANONICAL), -EFAULT);
    EXPECT(net_status((struct net_status *)CODE), -EFAULT);

    /* NET_INFO: the count, with or without room for the entries. */
    int count = net_info(NULL, 0);
    EXPECT(count >= 0 && count <= NET_ADAPTERS_MAX, 1);
    EXPECT(count, (int)status.adapters);
    EXPECT(net_info(info, NET_ADAPTERS_MAX + 2), count);    /* more room: capped */
    EXPECT(net_info((struct net_adapter_info *)KERNEL_ADDRESS, 1), -EFAULT);
    EXPECT(net_info((struct net_adapter_info *)NONCANONICAL, 1), -EFAULT);
    EXPECT(net_info((struct net_adapter_info *)(0x0000800000000000ull - 64), 1), -EFAULT);
    EXPECT(net_info((struct net_adapter_info *)KERNEL_ADDRESS, 0), count);  /* writes nothing */
    if (count > 0) {
        EXPECT(net_info((struct net_adapter_info *)CODE, 1), -EFAULT);
        EXPECT(net_info(NULL, 1), -EFAULT);
    }
    for (int i = 0; i < count; i++) {
        EXPECT(info[i].index, i);
        EXPECT(info[i].name[sizeof info[i].name - 1], 0);
        EXPECT(info[i].ifname[0], 'e');
    }

    /* NET_PING: bad addresses, bad buffers - checked before anything is sent. */
    EXPECT(net_ping(0, 0, &result), -EINVAL);
    EXPECT(net_ping(0xFFFFFFFFu, 0, &result), -EINVAL);
    EXPECT(net_ping(NET_IPV4(224, 0, 0, 1), 0, &result), -EINVAL);
    EXPECT(syscall4(SYS_NET, NET_PING, 0x10A000202ull, 0, &result), -EINVAL);
    EXPECT(net_ping(NET_IPV4(10, 0, 2, 2), 0, NULL), -EFAULT);
    EXPECT(net_ping(NET_IPV4(10, 0, 2, 2), 0, (struct net_ping_result *)KERNEL_ADDRESS),
           -EFAULT);
    EXPECT(net_ping(NET_IPV4(10, 0, 2, 2), 0, (struct net_ping_result *)NONCANONICAL),
           -EFAULT);
    EXPECT(net_ping(NET_IPV4(10, 0, 2, 2), 0, (struct net_ping_result *)CODE), -EFAULT);
    if (count == 0) {
        EXPECT(net_ping(NET_IPV4(10, 0, 2, 2), 100, &result), -ENODEV);
        EXPECT(status.state, NET_STATE_NO_ADAPTER);
    }

    /* The address parser the programs use. */
    uint32_t a = 0;
    EXPECT(net_parse_ipv4("10.0.2.15", &a), 1);
    EXPECT(a, NET_IPV4(10, 0, 2, 15));
    EXPECT(net_parse_ipv4("255.255.255.255", &a), 1);
    EXPECT(net_parse_ipv4("256.1.1.1", &a), 0);
    EXPECT(net_parse_ipv4("1.2.3", &a), 0);
    EXPECT(net_parse_ipv4("1.2.3.4.5", &a), 0);
    EXPECT(net_parse_ipv4("1..2.3", &a), 0);
    EXPECT(net_parse_ipv4("0001.2.3.4", &a), 0);
    EXPECT(net_parse_ipv4("", &a), 0);
    EXPECT(net_parse_ipv4("a.b.c.d", &a), 0);
}

static void test_online(void)
{
    struct net_status status;
    EXPECT(net_status(&status), 0);
    EXPECT(status.state, NET_STATE_ONLINE);
    EXPECT(status.ipv4, NET_IPV4(10, 0, 2, 15));
    EXPECT(status.gateway, NET_IPV4(10, 0, 2, 2));

    struct net_adapter_info info[NET_ADAPTERS_MAX];
    int count = net_info(info, NET_ADAPTERS_MAX);
    EXPECT(count >= 1, 1);
    if (count < 1)
        return;
    static const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    EXPECT(memcmp(info[0].mac, mac, 6), 0);
    EXPECT((info[0].flags & NET_ADAPTER_LINK_UP) != 0, 1);
    EXPECT((info[0].flags & NET_ADAPTER_DHCP) != 0, 1);

    struct net_ping_result r;
    memset(&r, 0xAA, sizeof r);
    EXPECT(net_ping(NET_IPV4(10, 0, 2, 2), 3000, &r), 0);
    EXPECT(r.address, NET_IPV4(10, 0, 2, 2));
    EXPECT(r.bytes, NET_PING_PAYLOAD);
    EXPECT(r.reserved[0], 0);
    /* Ourselves. */
    EXPECT(net_ping(NET_IPV4(10, 0, 2, 15), 0, &r), 0);
    EXPECT(net_ping(NET_IPV4(127, 0, 0, 1), 0, &r), 0);
}

int main(int argc, char **argv)
{
    test_arguments();
    if (argc > 1 && strcmp(argv[1], "online") == 0)
        test_online();
    if (failures == 0)
        printf("nettest: all checks passed\n");
    return failures;
}
