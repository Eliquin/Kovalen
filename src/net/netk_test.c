/*
 * netk_test.c - the network service, netk (docs/SERVICES.md section 12):
 * its own self-test, who may be the service, and what happens when it
 * goes away. The tests run before process 1, so the ones that need netk
 * start it themselves (net_service_test_begin) and stop it after.
 */
#include "test/ktest.h"
#include "net/net.h"
#include "net/service.h"
#include "net/netk_ktest.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

static int run(const char *const *argv, size_t argc, unsigned flags)
{
    struct process *p;
    int err = process_spawn_flags(argv[0], argv, argc, NULL, "/", flags, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

#define WAIT_UNTIL(condition, ms) ({                                         \
    uint64_t wait_end_ = timer_uptime_ms() + (ms);                           \
    while (!(condition) && timer_uptime_ms() < wait_end_)                    \
        thread_sleep_ms(10);                                                 \
    (condition);                                                             \
})

KTEST(netk_passes_its_selftest)
{
    const char *selftest[] = { "netk", "--selftest" };
    KCHECK_EQ(run(selftest, 2, 0), 0);
    const char *bad[] = { "netk", "--no-such-option" };
    KCHECK_EQ(run(bad, 2, 0), 2);
}

KTEST_WITH_NETK(only_the_process_started_as_the_network_service_may_attach)
{
    /* Started by hand (no SPAWN_NET_SERVICE): refused, exit 2. */
    const char *plain[] = { "netk" };
    KCHECK_EQ(run(plain, 1, 0), 2);
    /* Started as the service while another is attached: refused, exit 3. */
    KCHECK(net_service_attached());
    KCHECK_EQ(run(plain, 1, SPAWN_NET_SERVICE), 3);
    KCHECK(net_service_attached());
}

/* The test machine's e1000 with its address, or NULL (skipped). */
static struct netdev *online_e1000(void)
{
    for (size_t i = 0; i < netdev_count(); i++) {
        struct netdev *dev = netdev_at(i);
        if (strcmp(dev->driver, "e1000") == 0 && dev->link_up)
            return dev;
    }
    kprintf("      (skipped - no e1000 network card with a link in this machine)\n");
    return NULL;
}

KTEST_WITH_NETK(killing_netk_keeps_the_address_and_a_new_netk_takes_over)
{
    struct netdev *dev = online_e1000();
    if (dev == NULL)
        return;
    KCHECK(WAIT_UNTIL(dev->ip.address != 0, 15000));
    uint32_t address = dev->ip.address;
    uint64_t lease_end = dev->ip.lease_end_ms;

    /* Kill it, as a crash from a malformed frame would end it. */
    struct process *netk = net_service_process();
    KCHECK(netk != NULL);
    if (netk == NULL)
        return;
    KCHECK_EQ(process_kill(netk), 0);
    process_put(netk);
    KCHECK(WAIT_UNTIL(!net_service_attached(), 2000));

    /* The address stays, with its lease, and still works. */
    thread_sleep_ms(300);
    KCHECK_EQ(dev->ip.address, address);
    KCHECK_EQ(dev->ip.lease_end_ms, lease_end);
    struct net_ping_result r;
    KCHECK_EQ(net_ping(NET_IPV4(10, 0, 2, 2), 3000, &r), 0);

    /* A new netk attaches, hears the adapter and asks again: the server
     * gives the same address, with a new lease. */
    KCHECK_EQ(net_service_test_begin(), 0);
    KCHECK(WAIT_UNTIL(dev->ip.lease_end_ms != lease_end, 15000));
    KCHECK_EQ(dev->ip.address, address);
    KCHECK(dev->ip.from_dhcp);
    KCHECK_EQ(dev->ip.dns_count, 1u);
    KCHECK_EQ(dev->ip.dns_servers[0], NET_IPV4(10, 0, 2, 3));
    KCHECK_EQ(net_ping(NET_IPV4(10, 0, 2, 2), 3000, &r), 0);
}

/* NET_SVC_ADDRESS's lease arithmetic (service_check.c) saturates: a lease
 * added to a clock near its end never wraps to a time long past - which
 * would drop the address at once - nor to 0, which means "forever". */
KTEST(net_service_address_lease_end_saturates)
{
    struct net_svc_address a;
    memset(&a, 0, sizeof a);
    a.address = NET_IPV4(10, 0, 2, 15);
    a.netmask = NET_IPV4(255, 255, 255, 0);
    a.gateway = NET_IPV4(10, 0, 2, 2);
    a.lease_s = 3600;
    /* A domain with bytes after its '\0': they are not passed on (K889). */
    strlcpy(a.domain, "home.lan", sizeof a.domain);
    a.domain[sizeof a.domain - 2] = 'Q';
    struct netdev_ipv4 out;
    KCHECK(net_service_check_address(&a, 1000, &out));
    KCHECK_EQ(out.lease_end_ms, 1000 + 3600000ull);
    KCHECK(strcmp(out.domain, "home.lan") == 0);
    for (size_t i = strlen("home.lan"); i < sizeof out.domain; i++)
        KCHECK_EQ(out.domain[i], 0);
    /* Near the end of the clock: the end saturates, never wraps. */
    KCHECK(net_service_check_address(&a, UINT64_MAX - 1000, &out));
    KCHECK_EQ(out.lease_end_ms, UINT64_MAX - 1);
    KCHECK(net_service_check_address(&a, UINT64_MAX, &out));
    KCHECK_EQ(out.lease_end_ms, UINT64_MAX - 1);
    KCHECK(net_service_check_address(&a, UINT64_MAX - 1 - 3600000ull, &out));
    KCHECK_EQ(out.lease_end_ms, UINT64_MAX - 1);            /* exactly at the line */
    KCHECK(net_service_check_address(&a, UINT64_MAX - 2 - 3600000ull, &out));
    KCHECK_EQ(out.lease_end_ms, UINT64_MAX - 2);
    /* The longest finite lease (0xFFFFFFFE s) at a late clock. */
    a.lease_s = 0xFFFFFFFEu;
    KCHECK(net_service_check_address(&a, UINT64_MAX / 2, &out));
    KCHECK_EQ(out.lease_end_ms, UINT64_MAX / 2 + 0xFFFFFFFEull * 1000);
    /* "Forever" stays 0; a lease under a second is refused. */
    a.lease_s = 0xFFFFFFFFu;
    KCHECK(net_service_check_address(&a, UINT64_MAX, &out));
    KCHECK_EQ(out.lease_end_ms, 0u);
    a.lease_s = 0;
    KCHECK(!net_service_check_address(&a, 1000, &out));
}

/*
 * K1071 (audit 11, net-correctness): netk's frame queue was one ring of 16
 * for DHCP and EAPOL alike, oldest out - so anyone on the network sending
 * DHCP broadcasts pushed a Wi-Fi handshake's EAPOL frames out before netk
 * read them. DHCP now fills at most 12; EAPOL frames stay through a DHCP
 * flood; a full queue gives up DHCP first.
 */
KTEST(netk_frame_queue_keeps_eapol_through_a_dhcp_flood)
{
    uint32_t types[16];
    uint8_t marks[16];
    uint64_t dropped;
    net_service_test_queued(types, marks, 16, &dropped);    /* start empty */
    KCHECK_EQ(net_service_test_queue(NET_SVC_EVENT_EAPOL, 1, 0xE1), 0);
    KCHECK_EQ(net_service_test_queue(NET_SVC_EVENT_EAPOL, 1, 0xE2), 0);
    for (int i = 0; i < 40; i++)
        KCHECK_EQ(net_service_test_queue(NET_SVC_EVENT_DHCP, 0, (uint8_t)i), 0);
    KCHECK_EQ(net_service_test_queue(NET_SVC_EVENT_EAPOL, 1, 0xE3), 0);
    size_t n = net_service_test_queued(types, marks, 16, &dropped);
    KCHECK_EQ(n, 15u);                                      /* 3 EAPOL + 12 DHCP */
    KCHECK_EQ(dropped, 28u);                                /* 40 - 12 DHCP */
    size_t eapol = 0, dhcp = 0;
    for (size_t i = 0; i < n; i++) {
        if (types[i] == NET_SVC_EVENT_EAPOL)
            eapol++;
        else
            dhcp++;
    }
    KCHECK_EQ(eapol, 3u);
    KCHECK_EQ(dhcp, 12u);
    KCHECK_EQ(marks[0], 0xE1);                              /* order kept */
    KCHECK_EQ(marks[1], 0xE2);
    KCHECK_EQ(marks[2], 28);                                /* the newest 12 DHCP */
    KCHECK_EQ(marks[13], 39);
    KCHECK_EQ(marks[14], 0xE3);
    /* A queue full of EAPOL (a handshake can't send that many, but a
     * forger can): the oldest gives way, nothing else is refused. */
    for (int i = 0; i < 18; i++)
        KCHECK_EQ(net_service_test_queue(NET_SVC_EVENT_EAPOL, 1, (uint8_t)i), 0);
    n = net_service_test_queued(types, marks, 16, &dropped);
    KCHECK_EQ(n, 16u);
    KCHECK_EQ(dropped, 2u);
    KCHECK_EQ(marks[0], 2);
}
