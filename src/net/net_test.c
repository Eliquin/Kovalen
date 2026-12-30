/*
 * net_test.c - the network stack and the system call, on the test
 * machine's network card.
 *
 * `make test` gives the machine an Intel e1000 on QEMU's "user mode"
 * network (tests/run-tests.sh): a pretend LAN with a DHCP server and a
 * gateway at 10.0.2.2 that answers pings, all inside QEMU. On a machine
 * without that card the hardware tests say "skipped" and pass; the
 * argument checks run everywhere.
 *
 * ARP's rules (G7) are tested on an adapter of the tests' own that is
 * never registered (its frames go nowhere), fed ARP packets through
 * net_test_arp_input: a fresh entry is not overwritten by another MAC,
 * a stale one is, the gateway's change is logged, odd packets are
 * ignored and the cache stays bounded with the gateway kept; a new entry
 * comes only from the answer to a question of ours (K1063).
 */
#include "test/ktest.h"
#include "net/netk_ktest.h"
#include "net/net.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/accounts.h"
#include "sched/thread.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define TEST_MAC { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 }    /* run-tests.sh */

/* The test machine's e1000, or NULL (then the test is skipped). */
static struct netdev *test_adapter(const char *test)
{
    for (size_t i = 0; i < netdev_count(); i++) {
        struct netdev *dev = netdev_at(i);
        if (strcmp(dev->driver, "e1000") == 0)
            return dev;
    }
    kprintf("      (%s: skipped - no e1000 network card in this machine)\n", test);
    return NULL;
}

/* Wait up to `ms` for `condition` (re-evaluated every 10 ms). */
#define WAIT_UNTIL(condition, ms) ({                                         \
    uint64_t wait_end_ = timer_uptime_ms() + (ms);                           \
    while (!(condition) && timer_uptime_ms() < wait_end_)                    \
        thread_sleep_ms(10);                                                 \
    (condition);                                                             \
})

KTEST(internet_checksum_is_rfc1071)
{
    /* A real IPv4 header (from RFC 1071's examples' usual companion):
     * its checksum is 0xB861; with the checksum filled in, the sum over
     * the whole header checks out as 0. */
    uint8_t header[20] = { 0x45, 0x00, 0x00, 0x73, 0x00, 0x00, 0x40, 0x00, 0x40, 0x11,
                           0x00, 0x00, 0xC0, 0xA8, 0x00, 0x01, 0xC0, 0xA8, 0x00, 0xC7 };
    KCHECK_EQ(net_checksum(header, 20), 0xB861);
    put_be16(header + 10, 0xB861);
    KCHECK_EQ(net_checksum(header, 20), 0);
    uint8_t odd[3] = { 0x01, 0x02, 0x03 };          /* an odd length: padded with 0 */
    KCHECK_EQ(net_checksum(odd, 3), (uint16_t)~(0x0102 + 0x0300));
}

KTEST(net_ping_rejects_impossible_addresses)
{
    struct net_ping_result r;
    KCHECK_EQ(net_ping(0, 100, &r), -EINVAL);
    KCHECK_EQ(net_ping(IPV4_BROADCAST, 100, &r), -EINVAL);
    KCHECK_EQ(net_ping(NET_IPV4(239, 1, 2, 3), 100, &r), -EINVAL);
    if (netdev_count() == 0)
        KCHECK_EQ(net_ping(NET_IPV4(10, 0, 2, 2), 100, &r), -ENODEV);
    /* Our own machine needs no network at all - if there is an adapter. */
    if (netdev_count() > 0) {
        KCHECK_EQ(net_ping(NET_IPV4(127, 0, 0, 1), 0, &r), 0);
        KCHECK_EQ(r.address, NET_IPV4(127, 0, 0, 1));
    }
}

KTEST(net_syscall_checks_its_arguments)
{
    /* The argument checks from user mode, as an ordinary user. */
    const char *argv[] = { "nettest" };
    struct cred user = CRED_USER;
    struct process *p;
    KCHECK_EQ(process_spawn_as("nettest", argv, 1, NULL, "/", 0, &user, &p), 0);
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    KCHECK_EQ(code, 0);
}

/* K1064: the Wi-Fi's names - the networks heard (they locate the
 * machine), the saved ones, the joined one's name and access point - and
 * starting a scan follow the K109 rule NET_WIFI_LOG and NET_REPORT keep:
 * root and the person logged in; the status, without the names, is
 * anyone's; the session's login screen (`nobody`) may read it whole. */
KTEST(wifi_names_and_scans_are_for_root_and_the_person_logged_in)
{
    struct cred root = CRED_ROOT, person = CRED_USER, nobody = CRED_NOBODY;
    struct cred other = { 4243, 4243, 0 };
    struct cred agent = CRED_USER;
    agent.agent = 1;
    uint32_t was = account_session_uid();
    account_session_set(UID_USER);
    KCHECK(net_wifi_visible_to(&root, false));
    KCHECK(net_wifi_visible_to(&person, false));
    KCHECK(!net_wifi_visible_to(&other, false));
    KCHECK(!net_wifi_visible_to(&other, true));     /* not `nobody`: no login screen */
    KCHECK(!net_wifi_visible_to(&nobody, false));
    KCHECK(net_wifi_visible_to(&nobody, true));
    KCHECK(!net_wifi_visible_to(&agent, false));    /* an agent: never, even the person's */
    KCHECK(!net_wifi_visible_to(&agent, true));

    /* Through the system call: another account is refused the list, the
     * saved networks and a scan; root is not (the counts, max 0). */
    struct cred old = cred_set_current(other);
    int64_t results = net_syscall(NET_WIFI_RESULTS, 0, 0, 0, 0);
    int64_t known = net_syscall(NET_WIFI_KNOWN, 0, 0, 0, 0);
    int64_t scan = net_syscall(NET_WIFI_SCAN, 0, 0, 0, 0);
    cred_set_current(root);
    int64_t root_results = net_syscall(NET_WIFI_RESULTS, 0, 0, 0, 0);
    int64_t root_known = net_syscall(NET_WIFI_KNOWN, 0, 0, 0, 0);
    cred_set_current(old);
    account_session_set(was);
    KCHECK_EQ(results, -EPERM);
    KCHECK_EQ(known, -EPERM);
    KCHECK(scan == -EPERM || scan == -ENETDOWN);    /* (the network-off switch first) */
    KCHECK(root_results >= 0);
    KCHECK(root_known >= 0);

    /* The status for others: the state stays, the names go, and it says so. */
    struct net_wifi_status s;
    memset(&s, 0, sizeof s);
    s.state = NET_WIFI_CONNECTED;
    s.signal_dbm = -50;
    s.quality = 80;
    s.ssid_len = 4;
    strlcpy(s.ssid, "Home", sizeof s.ssid);
    for (int i = 0; i < 6; i++)
        s.bssid[i] = (uint8_t)(0x10 + i);
    strlcpy(s.message, "Connected to Home", sizeof s.message);
    net_wifi_status_hide(&s);
    KCHECK_EQ(s.state, NET_WIFI_CONNECTED);
    KCHECK_EQ(s.signal_dbm, -50);
    KCHECK_EQ(s.quality, 80);
    KCHECK_EQ(s.ssid_len, 0);
    KCHECK_EQ(s.ssid[0], 0);
    for (int i = 0; i < 6; i++)
        KCHECK_EQ(s.bssid[i], 0);
    KCHECK(strstr(s.message, "Home") == NULL);
    KCHECK_EQ(strcmp(s.message, "Connected"), 0);
    KCHECK(s.flags & NET_WIFI_FLAG_NAMES_HIDDEN);
    /* A failure's words may name the network too. */
    memset(&s, 0, sizeof s);
    s.state = NET_WIFI_DISCONNECTED;
    s.flags = NET_WIFI_FLAG_FAILED;
    s.reason = NET_WIFI_FAIL_PASSWORD;
    strlcpy(s.message, "Home did not accept the password", sizeof s.message);
    net_wifi_status_hide(&s);
    KCHECK(strstr(s.message, "Home") == NULL);
    KCHECK_EQ(s.reason, NET_WIFI_FAIL_PASSWORD);
    KCHECK(s.flags & NET_WIFI_FLAG_FAILED);
}

KTEST(e1000_is_found_with_qemus_mac_and_a_link)
{
    struct netdev *dev = test_adapter("e1000");
    if (dev == NULL)
        return;
    static const uint8_t mac[ETH_ALEN] = TEST_MAC;
    KCHECK_EQ(memcmp(dev->mac, mac, ETH_ALEN), 0);
    KCHECK_STR_EQ(dev->name, "Intel 82540EM (e1000)");
    KCHECK(WAIT_UNTIL(dev->link_up, 3000));
    KCHECK_EQ(dev->speed_mbps, 1000);

    struct net_status status;
    net_get_status(&status);
    KCHECK(status.adapters >= 1);
    KCHECK(status.state == NET_STATE_LINK_UP || status.state == NET_STATE_ONLINE);
    KCHECK(status.links_up >= 1);
    struct net_adapter_info info;
    KCHECK(net_get_adapter(dev->index, &info));
    KCHECK_EQ(memcmp(info.mac, mac, ETH_ALEN), 0);
    KCHECK(info.flags & NET_ADAPTER_LINK_UP);
    KCHECK_STR_EQ(info.driver, "e1000");
}

KTEST(e1000_sends_a_frame_and_counts_it)
{
    struct netdev *dev = test_adapter("e1000");
    if (dev == NULL)
        return;
    KCHECK(WAIT_UNTIL(dev->link_up, 3000));
    /* A broadcast ARP request for the gateway - harmless on any network. */
    uint8_t frame[42];
    memset(frame, 0xFF, 6);
    memcpy(frame + 6, dev->mac, 6);
    put_be16(frame + 12, ETHERTYPE_ARP);
    put_be16(frame + 14, 1);
    put_be16(frame + 16, ETHERTYPE_IPV4);
    frame[18] = 6;
    frame[19] = 4;
    put_be16(frame + 20, 1);
    memcpy(frame + 22, dev->mac, 6);
    put_be32(frame + 28, 0);                        /* (a probe: no address of ours) */
    memset(frame + 32, 0, 6);
    put_be32(frame + 38, NET_IPV4(10, 0, 2, 2));
    uint64_t packets = dev->tx_packets, bytes = dev->tx_bytes;
    uint64_t received = dev->rx_packets;
    KCHECK_EQ(netdev_transmit(dev, frame, sizeof frame), 0);
    KCHECK_EQ(dev->tx_packets, packets + 1);
    KCHECK_EQ(dev->tx_bytes, bytes + sizeof frame);
    /* QEMU's gateway answers it: the receive side works too. */
    KCHECK(WAIT_UNTIL(dev->rx_packets > received, 2000));
}

KTEST_WITH_NETK(dhcp_gives_an_address_and_the_gateway_answers_ping)
{
    struct netdev *dev = test_adapter("dhcp/ping");
    if (dev == NULL)
        return;
    /* DHCP: netk asks as soon as it hears the adapter's link is up. */
    KCHECK(WAIT_UNTIL(dev->ip.address != 0, 15000));
    KCHECK_EQ(dev->ip.address, NET_IPV4(10, 0, 2, 15));
    KCHECK_EQ(dev->ip.netmask, NET_IPV4(255, 255, 255, 0));
    KCHECK_EQ(dev->ip.gateway, NET_IPV4(10, 0, 2, 2));
    KCHECK_EQ(dev->ip.dns, NET_IPV4(10, 0, 2, 3));
    KCHECK(dev->ip.from_dhcp);

    struct net_ping_result r;
    uint64_t received = dev->rx_packets;
    KCHECK_EQ(net_ping(NET_IPV4(10, 0, 2, 2), 3000, &r), 0);
    KCHECK_EQ(r.address, NET_IPV4(10, 0, 2, 2));
    KCHECK_EQ(r.bytes, NET_PING_PAYLOAD);
    KCHECK(r.ttl > 0);
    KCHECK(dev->rx_packets > received);
    /* Nobody has 10.0.2.77: ARP gets no answer. */
    KCHECK_EQ(net_ping(NET_IPV4(10, 0, 2, 77), 1200, &r), -EHOSTUNREACH);

    struct net_status status;
    net_get_status(&status);
    KCHECK_EQ(status.state, NET_STATE_ONLINE);
    KCHECK_EQ(status.ipv4, NET_IPV4(10, 0, 2, 15));

    /* And the same from user mode, as an ordinary user. */
    const char *argv[] = { "nettest", "online" };
    struct cred user = CRED_USER;
    struct process *p;
    KCHECK_EQ(process_spawn_as("nettest", argv, 2, NULL, "/", 0, &user, &p), 0);
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    KCHECK_EQ(code, 0);
    /* And as root, who sees the MAC address (K109). */
    const char *root_argv[] = { "nettest", "online", "as-root" };
    KCHECK_EQ(process_spawn("nettest", root_argv, 3, NULL, &p), 0);
    code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    KCHECK_EQ(code, 0);
}

/* ------------------------------------------------- ARP's rules (G7) -- */

#define ARP_ME      NET_IPV4(10, 98, 0, 1)
#define ARP_GATEWAY NET_IPV4(10, 98, 0, 254)

/* What the adapter sent last (K30: the check of the old MAC). */
static uint8_t arp_sent[64];
static size_t arp_sent_count;

static int arp_discard(struct netdev *dev, const void *frame, size_t length)
{
    (void)dev;
    memcpy(arp_sent, frame, length < sizeof arp_sent ? length : sizeof arp_sent);
    arp_sent_count++;
    return 0;
}

static const struct netdev_ops arp_ops = { .transmit = arp_discard };
static struct netdev arp_dev = {
    .name = "ARP test adapter", .driver = "arptest", .ifname = "arpt0",
    .mac = { 0x02, 0x00, 0x00, 0xA4, 0x00, 0x01 }, .ops = &arp_ops,
};

static const uint8_t mac_a[ETH_ALEN] = { 0x02, 0, 0, 0xAA, 0xAA, 0xAA };
static const uint8_t mac_b[ETH_ALEN] = { 0x02, 0, 0, 0xBB, 0xBB, 0xBB };

/* An ARP packet: `operation` 1 or 2, from sender/mac about target. */
static void arp_send_in(uint16_t operation, const uint8_t *mac, uint32_t sender, uint32_t target)
{
    uint8_t arp[28];
    put_be16(arp, 1);
    put_be16(arp + 2, ETHERTYPE_IPV4);
    arp[4] = ETH_ALEN;
    arp[5] = 4;
    put_be16(arp + 6, operation);
    memcpy(arp + 8, mac, ETH_ALEN);
    put_be32(arp + 14, sender);
    memcpy(arp + 18, operation == 2 ? arp_dev.mac : (const uint8_t[ETH_ALEN]){ 0 }, ETH_ALEN);
    put_be32(arp + 24, target);
    net_test_arp_input(&arp_dev, arp, sizeof arp);
}

/* The same as the answer to a question of ours (K1063: only such an
 * answer makes a new entry). */
static void arp_answer_in(const uint8_t *mac, uint32_t sender)
{
    net_test_arp_ask(&arp_dev, sender);
    arp_send_in(2, mac, sender, ARP_ME);
}

/* The MAC ARP holds for `address` on the test adapter, or NULL. */
static bool arp_holds(uint32_t address, const uint8_t *mac)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    const uint8_t *now = net_arp_lookup(&arp_dev, address);
    bool same = mac == NULL ? now == NULL : now != NULL && memcmp(now, mac, ETH_ALEN) == 0;
    spin_unlock_irqrestore(&net_lock, flags);
    return same;
}

static void arp_setup(void)
{
    net_test_arp_forget(&arp_dev);
    arp_dev.ip = (struct netdev_ipv4){ .address = ARP_ME, .netmask = NET_IPV4(255, 255, 255, 0),
                                       .gateway = ARP_GATEWAY };
}

KTEST(arp_keeps_a_fresh_entry_against_another_mac)
{
    arp_setup();
    /* The gateway answers us: learned. */
    arp_answer_in(mac_a, ARP_GATEWAY);
    KCHECK(arp_holds(ARP_GATEWAY, mac_a));
    uint64_t refused = net_test_arp_refused();
    /* Someone else answers for it, unasked, a moment later: kept. */
    arp_send_in(2, mac_b, ARP_GATEWAY, ARP_ME);
    bool after_reply = arp_holds(ARP_GATEWAY, mac_a);
    /* A "gratuitous" request (sender = target) for it: kept too. */
    arp_send_in(1, mac_b, ARP_GATEWAY, ARP_GATEWAY);
    bool after_gratuitous = arp_holds(ARP_GATEWAY, mac_a);
    /* The real one again: still a, and confirmed. */
    arp_send_in(2, mac_a, ARP_GATEWAY, ARP_ME);
    bool still = arp_holds(ARP_GATEWAY, mac_a);
    uint64_t refusals = net_test_arp_refused() - refused;
    net_test_arp_forget(&arp_dev);
    KCHECK(after_reply);
    KCHECK(after_gratuitous);
    KCHECK(still);
    KCHECK_EQ(refusals, 2);
}

KTEST(arp_takes_a_new_mac_once_the_entry_is_not_fresh)
{
    /* Entries are made older by moving the time they were confirmed
     * back (net_test_arp_age), even to before the boot. */
    arp_setup();
    arp_answer_in(mac_a, ARP_GATEWAY);
    KCHECK(arp_holds(ARP_GATEWAY, mac_a));
    /* Confirmed just under the limit ago: still fresh, still kept. */
    net_test_arp_age(&arp_dev, NET_ARP_FRESH_MS - 1000);
    arp_send_in(2, mac_b, ARP_GATEWAY, ARP_ME);
    bool kept = arp_holds(ARP_GATEWAY, mac_a);
    /* Past it: the old MAC is asked first, straight (K30) - a "who has"
     * to mac_a's own address, about the gateway - and kept meanwhile. */
    net_test_arp_age(&arp_dev, 2000);
    uint64_t refused = net_test_arp_refused();
    size_t sent = arp_sent_count;
    arp_send_in(2, mac_b, ARP_GATEWAY, ARP_ME);
    bool asked = arp_sent_count == sent + 1 && memcmp(arp_sent, mac_a, ETH_ALEN) == 0 &&
                 be16(arp_sent + 12) == ETHERTYPE_ARP && be16(arp_sent + 14 + 6) == 1 &&
                 be32(arp_sent + 14 + 24) == ARP_GATEWAY;
    bool held = arp_holds(ARP_GATEWAY, mac_a);
    arp_send_in(2, mac_b, ARP_GATEWAY, ARP_ME);     /* again: no second question */
    bool once = arp_sent_count == sent + 1 && arp_holds(ARP_GATEWAY, mac_a);
    /* It stays silent past ARP_CHALLENGE_MS: a router's failover, a
     * replaced card - taken at the next packet sent (and the log says the
     * gateway moved). */
    net_test_arp_age(&arp_dev, 1100);
    bool moved = arp_holds(ARP_GATEWAY, mac_b);
    bool not_refused = net_test_arp_refused() == refused;
    /* Past its lifetime it isn't used to send - but a machine's packet
     * still brings it back, without being asked. */
    net_test_arp_age(&arp_dev, NET_ARP_LIFETIME_MS + 1000);
    bool expired = arp_holds(ARP_GATEWAY, NULL);
    arp_send_in(1, mac_a, ARP_GATEWAY, NET_IPV4(10, 98, 0, 77));     /* not asking us */
    net_test_arp_age(&arp_dev, 1100);               /* b, asked, stays silent */
    bool back = arp_holds(ARP_GATEWAY, mac_a);
    net_test_arp_forget(&arp_dev);
    KCHECK(kept);
    KCHECK(asked);
    KCHECK(held);
    KCHECK(once);
    KCHECK(moved);
    KCHECK(not_refused);
    KCHECK(expired);
    KCHECK(back);
}

/* K30: someone claims an address whose machine is still there. The old
 * MAC is asked; it answers; the claim is refused, however often it comes
 * and however long it waits - the old one answers each new question. */
KTEST(arp_keeps_a_machine_that_still_answers_against_a_claim)
{
    arp_setup();
    arp_answer_in(mac_a, ARP_GATEWAY);
    net_test_arp_age(&arp_dev, NET_ARP_FRESH_MS + 1000);
    uint64_t refused = net_test_arp_refused();
    size_t sent = arp_sent_count;
    arp_send_in(2, mac_b, ARP_GATEWAY, ARP_ME);     /* the claim: a is asked */
    bool asked = arp_sent_count == sent + 1 && memcmp(arp_sent, mac_a, ETH_ALEN) == 0;
    arp_send_in(2, mac_a, ARP_GATEWAY, ARP_ME);     /* a answers */
    net_test_arp_age(&arp_dev, 5000);               /* long past the question */
    bool kept = arp_holds(ARP_GATEWAY, mac_a);
    arp_send_in(2, mac_b, ARP_GATEWAY, ARP_ME);     /* fresh again: refused flat */
    bool still = arp_holds(ARP_GATEWAY, mac_a);
    /* Once a is no longer fresh, b's next claim asks again; a answers. */
    net_test_arp_age(&arp_dev, NET_ARP_FRESH_MS + 1000);
    sent = arp_sent_count;
    arp_send_in(1, mac_b, ARP_GATEWAY, ARP_GATEWAY);
    bool asked_again = arp_sent_count == sent + 1;
    arp_send_in(2, mac_a, ARP_GATEWAY, ARP_ME);
    net_test_arp_age(&arp_dev, 2000);
    bool kept_again = arp_holds(ARP_GATEWAY, mac_a);
    uint64_t refusals = net_test_arp_refused() - refused;
    net_test_arp_forget(&arp_dev);
    KCHECK(asked);
    KCHECK(kept);
    KCHECK(still);
    KCHECK(asked_again);
    KCHECK(kept_again);
    KCHECK_EQ(refusals, 3);             /* two answered questions, one fresh refusal */
}

KTEST(arp_ignores_odd_packets)
{
    arp_setup();
    static const uint8_t zero[ETH_ALEN], multicast[ETH_ALEN] = { 0x01, 0, 0x5E, 0, 0, 1 };
    uint32_t peer = NET_IPV4(10, 98, 0, 5);
    /* Asked for: only the packets' own faults keep them out (K1063). */
    net_test_arp_ask(&arp_dev, peer);
    uint8_t arp[28];
    put_be16(arp, 1);
    put_be16(arp + 2, ETHERTYPE_IPV4);
    arp[4] = ETH_ALEN;
    arp[5] = 4;
    put_be16(arp + 6, 2);
    memcpy(arp + 8, mac_a, ETH_ALEN);
    put_be32(arp + 14, peer);
    memcpy(arp + 18, arp_dev.mac, ETH_ALEN);
    put_be32(arp + 24, ARP_ME);
    /* Every byte short of a whole packet: nothing learned. */
    for (size_t length = 0; length < sizeof arp; length++)
        net_test_arp_input(&arp_dev, arp, length);
    bool short_ok = arp_holds(peer, NULL);
    /* Not Ethernet/IPv4, odd lengths, an operation that isn't ARP's. */
    arp[4] = 8;
    net_test_arp_input(&arp_dev, arp, sizeof arp);
    arp[4] = ETH_ALEN;
    arp[5] = 16;
    net_test_arp_input(&arp_dev, arp, sizeof arp);
    arp[5] = 4;
    put_be16(arp + 6, 3);                               /* RARP request */
    net_test_arp_input(&arp_dev, arp, sizeof arp);
    put_be16(arp + 2, 0x86DD);
    put_be16(arp + 6, 2);
    net_test_arp_input(&arp_dev, arp, sizeof arp);
    bool odd_ok = arp_holds(peer, NULL);
    /* Senders nobody can be. */
    arp_send_in(2, zero, peer, ARP_ME);
    arp_send_in(2, multicast, peer, ARP_ME);
    arp_send_in(2, mac_a, 0, ARP_ME);
    arp_send_in(2, mac_a, NET_IPV4(10, 98, 0, 255), ARP_ME);       /* the broadcast */
    arp_send_in(2, mac_a, NET_IPV4(224, 0, 0, 1), ARP_ME);
    arp_send_in(2, mac_a, NET_IPV4(127, 0, 0, 1), ARP_ME);
    arp_send_in(2, mac_b, ARP_ME, ARP_ME);                         /* "I am you" */
    bool senders_ok = arp_holds(peer, NULL) && arp_holds(0, NULL) &&
                      arp_holds(NET_IPV4(10, 98, 0, 255), NULL) &&
                      arp_holds(NET_IPV4(224, 0, 0, 1), NULL) &&
                      arp_holds(NET_IPV4(127, 0, 0, 1), NULL) && arp_holds(ARP_ME, NULL);
    /* Not about us: not learned (a busy network doesn't fill the cache). */
    arp_send_in(2, mac_a, peer, NET_IPV4(10, 98, 0, 6));
    bool others_ok = arp_holds(peer, NULL);
    /* And the same packet, whole and right, is learned. */
    arp_send_in(2, mac_a, peer, ARP_ME);
    bool good_ok = arp_holds(peer, mac_a);
    net_test_arp_forget(&arp_dev);
    KCHECK(short_ok);
    KCHECK(odd_ok);
    KCHECK(senders_ok);
    KCHECK(others_ok);
    KCHECK(good_ok);
}

KTEST(arp_cache_is_bounded_and_keeps_the_gateway)
{
    arp_setup();
    arp_answer_in(mac_a, ARP_GATEWAY);
    /* A flood of requests to us from made-up machines: answered, never
     * learned (K1063: we did not ask about them). */
    uint64_t unasked = net_test_arp_unasked();
    for (size_t i = 0; i < NET_ARP_ENTRIES; i++) {
        uint8_t mac[ETH_ALEN] = { 0x02, 0, 0, 0x22, 0, (uint8_t)i };
        arp_send_in(1, mac, NET_IPV4(10, 98, 1, 10 + i), ARP_ME);
    }
    size_t from_requests = 0;
    for (size_t i = 0; i < NET_ARP_ENTRIES; i++) {
        uint64_t flags = spin_lock_irqsave(&net_lock);
        from_requests += net_arp_lookup(&arp_dev, NET_IPV4(10, 98, 1, 10 + i)) != NULL;
        spin_unlock_irqrestore(&net_lock, flags);
    }
    KCHECK_EQ(from_requests, 0);
    KCHECK_EQ(net_test_arp_unasked() - unasked, NET_ARP_ENTRIES);
    /* Answers to our own questions about three times what the cache
     * holds: each is learned, the oldest go, the gateway stays. */
    size_t flood = 3 * NET_ARP_ENTRIES;
    for (size_t i = 0; i < flood; i++) {
        uint8_t mac[ETH_ALEN] = { 0x02, 0, 0, 0x11, 0, (uint8_t)i };
        arp_answer_in(mac, NET_IPV4(10, 98, 0, 10 + i));
    }
    size_t known = 0;
    for (size_t i = 0; i < flood; i++) {
        uint64_t flags = spin_lock_irqsave(&net_lock);
        known += net_arp_lookup(&arp_dev, NET_IPV4(10, 98, 0, 10 + i)) != NULL;
        spin_unlock_irqrestore(&net_lock, flags);
    }
    /* The newest ones are there, never more than fit. */
    uint8_t last_mac[ETH_ALEN] = { 0x02, 0, 0, 0x11, 0, (uint8_t)(flood - 1) };
    bool newest = arp_holds(NET_IPV4(10, 98, 0, 10 + flood - 1), last_mac);
    bool gateway = arp_holds(ARP_GATEWAY, mac_a);
    net_test_arp_forget(&arp_dev);
    KCHECK(known < NET_ARP_ENTRIES);            /* (the gateway has one) */
    KCHECK(known >= 1);
    KCHECK(newest);
    KCHECK(gateway);
}

/* K1063: after the cache is emptied (a link or address change - which a
 * forged deauthentication can force), an attacker's request "who has us?
 * tell <gateway> at <attacker's MAC>", sent before and after, must not
 * make the gateway's entry: the first packet to the gateway asks for it,
 * and the real router's answer is learned. Before K1063 the claim made
 * the entry, its sender kept it fresh, and the real answer was refused
 * as the impostor. K30's rules still guard the entry once it is learned. */
KTEST(arp_after_a_clear_the_real_gateway_wins_over_an_early_claim)
{
    arp_setup();
    static const uint8_t attacker[ETH_ALEN] = { 0x02, 0, 0, 0x66, 0x66, 0x66 };
    static const uint8_t router[ETH_ALEN] = { 0x02, 0, 0, 0x77, 0x77, 0x77 };
    /* The claim, unasked, twice (its sender repeats it every second). */
    arp_send_in(1, attacker, ARP_GATEWAY, ARP_ME);
    bool not_made = arp_holds(ARP_GATEWAY, NULL);
    arp_send_in(1, attacker, ARP_GATEWAY, ARP_ME);
    /* An unasked REPLY makes nothing either. */
    arp_send_in(2, attacker, ARP_GATEWAY, ARP_ME);
    bool still_not = arp_holds(ARP_GATEWAY, NULL);
    /* We ask (the first packet to the gateway does); the router answers. */
    arp_answer_in(router, ARP_GATEWAY);
    bool router_won = arp_holds(ARP_GATEWAY, router);
    /* The attacker's next claims: the router's pair is fresh - refused. */
    uint64_t refused = net_test_arp_refused();
    arp_send_in(1, attacker, ARP_GATEWAY, ARP_ME);
    arp_send_in(2, attacker, ARP_GATEWAY, ARP_ME);
    bool kept = arp_holds(ARP_GATEWAY, router);
    uint64_t refusals = net_test_arp_refused() - refused;
    /* Later, not fresh: K30 asks the router, it answers, it stays. */
    net_test_arp_age(&arp_dev, NET_ARP_FRESH_MS + 1000);
    size_t sent = arp_sent_count;
    arp_send_in(1, attacker, ARP_GATEWAY, ARP_GATEWAY);    /* a "gratuitous" claim */
    bool challenged = arp_sent_count == sent + 1 && memcmp(arp_sent, router, ETH_ALEN) == 0;
    arp_send_in(2, router, ARP_GATEWAY, ARP_ME);
    net_test_arp_age(&arp_dev, 2000);
    bool kept_again = arp_holds(ARP_GATEWAY, router);
    net_test_arp_forget(&arp_dev);
    KCHECK(not_made);
    KCHECK(still_not);
    KCHECK(router_won);
    KCHECK(kept);
    KCHECK_EQ(refusals, 2);
    KCHECK(challenged);
    KCHECK(kept_again);
}
