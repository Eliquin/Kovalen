/*
 * arppin_test.c - pinned ARP entries per network (K807; net/arppin.h).
 *
 * On an adapter of the tests' own that is never registered (as
 * net_test.c's ARP tests; its frames go nowhere): a pinned gateway's MAC
 * is used at once and kept against every other MAC, early or late,
 * fresh or stale - where K30's rules alone would have handed it over -
 * and the refusals are counted; a pin holds only on its own network
 * (gateway address, wired or Wi-Fi). Then the call's rules: what makes no
 * sense is refused, a pin changes only in two steps, the table is
 * bounded, root changes it and never an agent, only root and the person
 * see it and only root the MACs; CURRENT pins what ARP learned on the
 * test machine's e1000; firewall.conf keeps the pins (version 6) and a
 * damaged entry is a problem whose pin the last good copy gives back,
 * and a pin made by the call is saved and read back at boot. Every test
 * puts back the pins it found.
 */
#include "test/ktest.h"
#include "net/arppin.h"
#include "net/net.h"
#include "net/netk_ktest.h"
#include "net/firewall.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "proc/cred.h"
#include "proc/process.h"
#include "proc/accounts.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define PIN_ME      NET_IPV4(10, 97, 0, 1)
#define PIN_GATEWAY NET_IPV4(10, 97, 0, 254)
#define PIN_OTHER   NET_IPV4(10, 97, 0, 20)

static int pin_discard(struct netdev *dev, const void *frame, size_t length)
{
    (void)dev;
    (void)frame;
    (void)length;
    return 0;
}

static const struct netdev_ops pin_ops = { .transmit = pin_discard };
static struct netdev pin_dev = {
    .name = "ARP pin test adapter", .driver = "pintest", .ifname = "pint0",
    .mac = { 0x02, 0x00, 0x00, 0xA5, 0x00, 0x01 }, .ops = &pin_ops,
};

static const uint8_t real_mac[ETH_ALEN] = { 0x02, 0, 0, 0x11, 0x11, 0x11 };
static const uint8_t fake_mac[ETH_ALEN] = { 0x02, 0, 0, 0x66, 0x66, 0x66 };

/* An ARP reply to `dev` from `mac` saying it has `sender` - to a question
 * of ours (K1063: only such a reply makes a new entry; a pin's rules come
 * before that and are what these tests are about). */
static void reply_on(struct netdev *dev, const uint8_t *mac, uint32_t sender)
{
    net_test_arp_ask(dev, sender);
    uint8_t arp[28];
    put_be16(arp, 1);
    put_be16(arp + 2, ETHERTYPE_IPV4);
    arp[4] = ETH_ALEN;
    arp[5] = 4;
    put_be16(arp + 6, 2);
    memcpy(arp + 8, mac, ETH_ALEN);
    put_be32(arp + 14, sender);
    memcpy(arp + 18, dev->mac, ETH_ALEN);
    put_be32(arp + 24, dev->ip.address);
    net_test_arp_input(dev, arp, sizeof arp);
}

/* The same to the test adapter. */
static void reply_in(const uint8_t *mac, uint32_t sender)
{
    reply_on(&pin_dev, mac, sender);
}

static bool holds(uint32_t address, const uint8_t *mac)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    const uint8_t *now = net_arp_lookup(&pin_dev, address);
    bool same = mac == NULL ? now == NULL : now != NULL && memcmp(now, mac, ETH_ALEN) == 0;
    spin_unlock_irqrestore(&net_lock, flags);
    return same;
}

/* The pins found at the start, put back at the end. */
static struct net_arp_pin found[NET_ARP_PINS_MAX];
static size_t found_count;

static void pins_begin(void)
{
    found_count = arppin_saved(found, NET_ARP_PINS_MAX);
    arppin_test_clear();
    net_test_arp_forget(&pin_dev);
    pin_dev.wireless = false;
    pin_dev.ip = (struct netdev_ipv4){ .address = PIN_ME, .netmask = NET_IPV4(255, 255, 255, 0),
                                       .gateway = PIN_GATEWAY };
}

static void pins_end(void)
{
    net_test_arp_forget(&pin_dev);
    arppin_test_clear();
    arppin_replace(found, found_count);
}

static struct net_arp_pin wired_pin(uint32_t gateway, uint32_t address, const uint8_t *mac)
{
    struct net_arp_pin p;
    memset(&p, 0, sizeof p);
    p.gateway = gateway;
    p.address = address;
    if (mac != NULL)
        memcpy(p.mac, mac, ETH_ALEN);
    return p;
}

/* The refusals the pin for `address` counted (arppin_list). */
static uint64_t refusals_of(uint32_t address, uint8_t *last)
{
    static struct net_arp_pin list[NET_ARP_PINS_MAX];
    size_t n = arppin_list(list, NET_ARP_PINS_MAX);
    for (size_t i = 0; i < n && i < NET_ARP_PINS_MAX; i++)
        if (list[i].address == address) {
            if (last != NULL)
                memcpy(last, list[i].last_claimant, ETH_ALEN);
            return list[i].refused;
        }
    return UINT64_MAX;
}

KTEST(arp_pin_keeps_the_gateway_against_any_other_mac)
{
    pins_begin();
    /* The impostor answers first (what K30 can't tell): learned. */
    reply_in(fake_mac, PIN_GATEWAY);
    bool impostor_first = holds(PIN_GATEWAY, fake_mac);
    /* Root pins the real MAC: used at once, no question asked. */
    struct net_arp_pin p = wired_pin(PIN_GATEWAY, 0, real_mac);
    int set = arppin_set(&p, NULL);
    bool at_once = holds(PIN_GATEWAY, real_mac);
    /* The impostor again, fresh and stale; and past K30's challenge time,
     * when the ordinary rules would have handed the address over. */
    reply_in(fake_mac, PIN_GATEWAY);
    net_test_arp_age(&pin_dev, NET_ARP_FRESH_MS + 1000);
    reply_in(fake_mac, PIN_GATEWAY);
    net_test_arp_age(&pin_dev, 2000);
    reply_in(fake_mac, PIN_GATEWAY);
    bool kept = holds(PIN_GATEWAY, real_mac);
    uint8_t last[ETH_ALEN] = { 0 };
    uint64_t refused = refusals_of(PIN_GATEWAY, last);
    /* Never expiring: long past ARP's lifetime it is still there. */
    net_test_arp_age(&pin_dev, NET_ARP_LIFETIME_MS + 1000);
    bool lasting = holds(PIN_GATEWAY, real_mac);
    /* The real one's own answer is no refusal. */
    reply_in(real_mac, PIN_GATEWAY);
    bool real_ok = refusals_of(PIN_GATEWAY, NULL) == refused && holds(PIN_GATEWAY, real_mac);
    /* Unpinned: the ordinary rules again - the entry the real one just
     * confirmed is fresh, so the impostor is refused by them now. */
    struct net_arp_pin off = wired_pin(PIN_GATEWAY, 0, NULL);
    off.flags = NET_ARP_PIN_REMOVE;
    int removed = arppin_set(&off, NULL);
    reply_in(fake_mac, PIN_GATEWAY);
    bool ordinary = holds(PIN_GATEWAY, real_mac);
    pins_end();
    KCHECK(impostor_first);
    KCHECK_EQ(set, 0);
    KCHECK(at_once);
    KCHECK(kept);
    KCHECK_EQ(refused, 3u);
    KCHECK(memcmp(last, fake_mac, ETH_ALEN) == 0);
    KCHECK(lasting);
    KCHECK(real_ok);
    KCHECK_EQ(removed, 0);
    KCHECK(ordinary);
}

/* The impostor who answered first is not kept behind a pin: unpinned
 * again at once, the address is unknown (asked afresh), not the
 * impostor's (fresh review of K807). And ping finds the pinned MAC as
 * every other packet does (net_ping used the cache's entry). */
KTEST(arp_pin_forgets_what_was_learned_before_it)
{
    pins_begin();
    reply_in(fake_mac, PIN_GATEWAY);
    bool impostor_first = holds(PIN_GATEWAY, fake_mac);
    struct net_arp_pin p = wired_pin(PIN_GATEWAY, 0, real_mac);
    int set = arppin_set(&p, NULL);
    bool pinned = holds(PIN_GATEWAY, real_mac);
    struct net_arp_pin off = wired_pin(PIN_GATEWAY, 0, NULL);
    off.flags = NET_ARP_PIN_REMOVE;
    int removed = arppin_set(&off, NULL);
    bool forgotten = holds(PIN_GATEWAY, NULL);
    pins_end();
    KCHECK(impostor_first);
    KCHECK_EQ(set, 0);
    KCHECK(pinned);
    KCHECK_EQ(removed, 0);
    KCHECK(forgotten);
}

KTEST(arp_pin_holds_only_on_its_own_network)
{
    pins_begin();
    /* A pin for another network's gateway address: not here. */
    struct net_arp_pin elsewhere = wired_pin(NET_IPV4(10, 96, 0, 254), PIN_GATEWAY, real_mac);
    int set_elsewhere = arppin_set(&elsewhere, NULL);
    reply_in(fake_mac, PIN_GATEWAY);
    bool not_here = holds(PIN_GATEWAY, fake_mac);
    net_test_arp_forget(&pin_dev);
    /* A Wi-Fi network's pin with this gateway: not on a wired adapter. */
    struct net_arp_pin wifi = wired_pin(PIN_GATEWAY, 0, real_mac);
    wifi.flags = NET_ARP_PIN_WIRELESS;
    wifi.ssid_len = 4;
    memcpy(wifi.ssid, "cafe", 4);
    int set_wifi = arppin_set(&wifi, NULL);
    reply_in(fake_mac, PIN_GATEWAY);
    bool not_wired = holds(PIN_GATEWAY, fake_mac);
    net_test_arp_forget(&pin_dev);
    /* A static entry (not the gateway) on this network: held. */
    struct net_arp_pin printer = wired_pin(PIN_GATEWAY, PIN_OTHER, real_mac);
    int set_printer = arppin_set(&printer, NULL);
    reply_in(fake_mac, PIN_OTHER);
    bool static_entry = holds(PIN_OTHER, real_mac);
    /* The adapter as a Wi-Fi adapter, not connected (the test machine
     * has no Wi-Fi): neither the wired pin nor the Wi-Fi one holds. */
    pin_dev.wireless = true;
    bool none_on_wifi = holds(PIN_OTHER, NULL) && holds(PIN_GATEWAY, NULL);
    pin_dev.wireless = false;
    /* Another gateway on the adapter (another network): the printer's
     * pin no longer holds there. */
    pin_dev.ip.gateway = NET_IPV4(10, 97, 0, 253);
    bool moved = holds(PIN_OTHER, NULL);
    pins_end();
    KCHECK_EQ(set_elsewhere, 0);
    KCHECK(not_here);
    KCHECK_EQ(set_wifi, 0);
    KCHECK(not_wired);
    KCHECK_EQ(set_printer, 0);
    KCHECK(static_entry);
    KCHECK(none_on_wifi);
    KCHECK(moved);
}

KTEST(arp_pin_set_refuses_what_makes_no_sense)
{
    pins_begin();
    static const uint8_t multicast[ETH_ALEN] = { 0x01, 0, 0x5E, 0, 0, 1 };
    static const uint8_t zero[ETH_ALEN];
    struct net_arp_pin p;
    int results[16];
    size_t r = 0;
    p = wired_pin(0, 0, real_mac);                          /* no network */
    results[r++] = arppin_set(&p, NULL);
    p = wired_pin(NET_IPV4(127, 0, 0, 1), 0, real_mac);     /* loopback */
    results[r++] = arppin_set(&p, NULL);
    p = wired_pin(PIN_GATEWAY, NET_IPV4(224, 0, 0, 1), real_mac);   /* multicast */
    results[r++] = arppin_set(&p, NULL);
    p = wired_pin(PIN_GATEWAY, NET_IPV4(255, 255, 255, 255), real_mac);
    results[r++] = arppin_set(&p, NULL);
    p = wired_pin(PIN_GATEWAY, 0, multicast);
    results[r++] = arppin_set(&p, NULL);
    p = wired_pin(PIN_GATEWAY, 0, zero);
    results[r++] = arppin_set(&p, NULL);
    p = wired_pin(PIN_GATEWAY, 0, real_mac);                /* a name without WIRELESS */
    p.ssid_len = 3;
    memcpy(p.ssid, "abc", 3);
    results[r++] = arppin_set(&p, NULL);
    p = wired_pin(PIN_GATEWAY, 0, real_mac);                /* WIRELESS without a name */
    p.flags = NET_ARP_PIN_WIRELESS;
    results[r++] = arppin_set(&p, NULL);
    p = wired_pin(PIN_GATEWAY, 0, real_mac);                /* reserved, counters */
    p.reserved[1] = 1;
    results[r++] = arppin_set(&p, NULL);
    p = wired_pin(PIN_GATEWAY, 0, real_mac);
    p.refused = 5;
    results[r++] = arppin_set(&p, NULL);
    p = wired_pin(PIN_GATEWAY, 0, real_mac);
    p.flags = 1u << 9;
    results[r++] = arppin_set(&p, NULL);
    bool all_einval = true;
    for (size_t i = 0; i < r; i++)
        all_einval &= results[i] == -EINVAL;
    bool nothing_stored = arppin_list(NULL, 0) == 0;
    /* CURRENT on an adapter that isn't there, or with a network given. */
    p = wired_pin(0, 0, NULL);
    p.flags = NET_ARP_PIN_CURRENT;
    p.adapter = 99;
    int no_adapter = arppin_set(&p, NULL);
    p.gateway = PIN_GATEWAY;
    int current_and_network = arppin_set(&p, NULL);
    /* Twice: -EEXIST, even with another MAC (two explicit steps). */
    p = wired_pin(PIN_GATEWAY, 0, real_mac);
    int first = arppin_set(&p, NULL);
    int again = arppin_set(&p, NULL);
    p = wired_pin(PIN_GATEWAY, PIN_GATEWAY, fake_mac);
    int other_mac = arppin_set(&p, NULL);
    /* Full at NET_ARP_PINS_MAX; taking off one that isn't there. */
    int fill = 0;
    for (uint32_t i = 1; i < NET_ARP_PINS_MAX; i++) {
        p = wired_pin(PIN_GATEWAY, NET_IPV4(10, 97, 1, i), real_mac);
        fill |= arppin_set(&p, NULL);
    }
    p = wired_pin(PIN_GATEWAY, NET_IPV4(10, 97, 2, 1), real_mac);
    int full = arppin_set(&p, NULL);
    p = wired_pin(NET_IPV4(10, 95, 0, 1), 0, NULL);
    p.flags = NET_ARP_PIN_REMOVE;
    int not_there = arppin_set(&p, NULL);
    pins_end();
    KCHECK(all_einval);
    KCHECK(nothing_stored);
    KCHECK_EQ(no_adapter, -ENOENT);
    KCHECK_EQ(current_and_network, -EINVAL);
    KCHECK_EQ(first, 0);
    KCHECK_EQ(again, -EEXIST);
    KCHECK_EQ(other_mac, -EEXIST);
    KCHECK_EQ(fill, 0);
    KCHECK_EQ(full, -ENOSPC);
    KCHECK_EQ(not_there, -ENOENT);
}

/* Root's, never an agent's; seen by root and the person logged in, the
 * MACs by root only - checked before the pointer is touched (an -EFAULT
 * would mean it was read). */
KTEST(arp_pin_changes_are_roots_and_never_an_agents)
{
    pins_begin();
    struct net_arp_pin p = wired_pin(PIN_GATEWAY, 0, real_mac);
    KCHECK_EQ(arppin_set(&p, NULL), 0);
    struct cred old = cred_set_current(CRED_USER);
    int64_t as_user = firewall_syscall(NET_FW_ARP_PIN_SET, 0, 0, 0);
    cred_set_current(old);
    struct cred agent = CRED_ROOT;
    agent.agent = 7;
    old = cred_set_current(agent);
    int64_t as_agent = firewall_syscall(NET_FW_ARP_PIN_SET, 0, 0, 0);
    cred_set_current(old);
    int64_t as_root = firewall_syscall(NET_FW_ARP_PIN_SET, 0, 0, 0);
    /* Someone who is neither root nor the person logged in sees nothing. */
    struct cred stranger = { 4242, 4242, 0 };
    old = cred_set_current(stranger);
    int64_t stranger_list = firewall_syscall(NET_FW_ARP_PINS, 0, 0, 0);
    cred_set_current(old);
    int64_t root_count = firewall_syscall(NET_FW_ARP_PINS, 0, 0, 0);
    pins_end();
    KCHECK_EQ(as_user, -EPERM);
    KCHECK_EQ(as_agent, -EPERM);
    KCHECK_EQ(as_root, -EFAULT);
    KCHECK_EQ(stranger_list, -EPERM);
    KCHECK_EQ(root_count, 1);
}

/* CURRENT: the network on the test machine's e1000 now (QEMU's gateway
 * 10.0.2.2, from netk's DHCP), and the gateway's MAC as ARP learned it
 * there (a ping makes it ask). */
KTEST_WITH_NETK(arp_pin_current_pins_the_gateway_learned_now)
{
    struct netdev *dev = NULL;
    for (size_t i = 0; i < netdev_count() && dev == NULL; i++)
        if (strcmp(netdev_at(i)->driver, "e1000") == 0)
            dev = netdev_at(i);
    if (dev == NULL) {
        kprintf("      (skipped - no e1000 network card in this machine)\n");
        return;
    }
    pins_begin();
    for (int waited = 0; waited < 15000 && (dev->ip.address == 0 || dev->ip.gateway == 0);
         waited += 50)
        thread_sleep_ms(50);
    struct net_ping_result r;
    int pinged = dev->ip.gateway != 0 ? net_ping(dev->ip.gateway, 3000, &r) : -ENOENT;
    uint8_t learned[ETH_ALEN];
    uint64_t flags = spin_lock_irqsave(&net_lock);
    bool known = dev->ip.gateway != 0 && net_arp_confirmed_locked(dev, dev->ip.gateway, learned);
    spin_unlock_irqrestore(&net_lock, flags);
    struct net_arp_pin p;
    memset(&p, 0, sizeof p);
    p.flags = NET_ARP_PIN_CURRENT;
    p.adapter = dev->index;
    struct net_arp_pin done;
    int set = known ? arppin_set(&p, &done) : -1;
    static struct net_arp_pin list[NET_ARP_PINS_MAX];
    size_t n = arppin_list(list, NET_ARP_PINS_MAX);
    bool listed = n == 1 && (list[0].flags & NET_ARP_PIN_ACTIVE) && list[0].adapter == dev->index &&
                  list[0].gateway == dev->ip.gateway && list[0].address == dev->ip.gateway &&
                  memcmp(list[0].mac, learned, ETH_ALEN) == 0 && list[0].ssid_len == 0;
    /* Taken off the same way (no MAC needed). */
    memset(&p, 0, sizeof p);
    p.flags = NET_ARP_PIN_CURRENT | NET_ARP_PIN_REMOVE;
    p.adapter = dev->index;
    int removed = arppin_set(&p, NULL);
    /* Ping goes by the pin too (fresh review: it read the cache). Nobody
     * on QEMU's network answers ARP for 10.0.2.77, so without the pin a
     * ping stops there (-EHOSTUNREACH); pinned to the gateway's MAC, the
     * echo request goes out and the ping ends some other way. */
    memset(&p, 0, sizeof p);
    p.flags = NET_ARP_PIN_CURRENT;
    p.adapter = dev->index;
    p.address = NET_IPV4(10, 0, 2, 77);
    memcpy(p.mac, learned, ETH_ALEN);
    int set77 = known ? arppin_set(&p, NULL) : -1;
    int ping77 = net_ping(NET_IPV4(10, 0, 2, 77), 1500, &r);
    p.flags |= NET_ARP_PIN_REMOVE;
    memset(p.mac, 0, ETH_ALEN);
    int removed77 = arppin_set(&p, NULL);
    pins_end();
    KCHECK_EQ(set77, 0);
    KCHECK(ping77 != -EHOSTUNREACH);
    KCHECK_EQ(removed77, 0);
    KCHECK_EQ(pinged, 0);           /* the gateway answered: ARP knows it */
    KCHECK(known);
    KCHECK_EQ(set, 0);
    KCHECK(listed);
    KCHECK_EQ(removed, 0);
}

/* firewall.conf version 6: the pins written and read back; a damaged
 * entry or a wrong count is a problem; the last good copy gives a lost
 * pin back, never one the file pins otherwise. */
KTEST(arp_pins_are_kept_in_firewall_conf)
{
    struct firewall_conf *a = kzalloc(sizeof *a), *b = kzalloc(sizeof *b);
    char *text = kmalloc(FIREWALL_STORE_MAX);
    KCHECK(a != NULL && b != NULL && text != NULL);
    if (a == NULL || b == NULL || text == NULL) {
        kfree(a);
        kfree(b);
        kfree(text);
        return;
    }
    a->enabled = true;
    a->guard = true;
    a->pins[0] = wired_pin(NET_IPV4(192, 168, 1, 1), NET_IPV4(192, 168, 1, 1), real_mac);
    a->pins[1] = wired_pin(NET_IPV4(10, 0, 0, 1), NET_IPV4(10, 0, 0, 20), fake_mac);
    a->pins[1].flags = NET_ARP_PIN_WIRELESS;
    a->pins[1].ssid_len = 6;
    memcpy(a->pins[1].ssid, "my \"n\"", 6);                /* any bytes */
    a->pin_count = 2;
    size_t n = firewall_format(text, FIREWALL_STORE_MAX, a);
    struct firewall_parse_info info;
    size_t clean = firewall_parse(text, n, b, &info);
    bool same = b->pin_count == 2 && memcmp(b->pins, a->pins, 2 * sizeof a->pins[0]) == 0;
    bool wrote = strstr(text, "arp_pin = [\"wired 192.168.1.1 192.168.1.1 020000111111\", "
                              "\"wifi 6d7920226e22 10.0.0.1 10.0.0.20 020000666666\"]") != NULL;
    /* Damaged: a pin entry with zeros in front of a number; the count
     * then doesn't match either. (Without the checksum line, which a
     * changed byte also breaks.) */
    static const char damaged[] =
        "[firewall]\nversion = 6\nguard = true\ncaps = 0\nrules = 0\nrule = []\n"
        "arp_pins = 2\narp_pin = [\"wired 192.168.1.1 192.168.1.1 020000111111\", "
        "\"wired 10.0.0.01 10.0.0.1 020000666666\"]\n";
    size_t problems = firewall_parse(damaged, sizeof damaged - 1, b, &info);
    bool kept_valid = b->pin_count == 1 && b->pins[0].gateway == NET_IPV4(192, 168, 1, 1);
    /* The good copy gives back the lost Wi-Fi pin... */
    size_t back = firewall_restore_blocks(b, a, NULL);
    bool restored = b->pin_count == 2 && b->pins[1].ssid_len == 6;
    /* ...but not over a pin the file holds with another MAC. */
    a->pins[0].mac[5] ^= 1;
    size_t again = firewall_restore_blocks(b, a, NULL);
    bool file_wins = b->pin_count == 2 && memcmp(b->pins[0].mac, real_mac, ETH_ALEN) == 0;
    /* A version 6 file without its count: a problem. */
    static const char no_count[] =
        "[firewall]\nversion = 6\nguard = true\ncaps = 0\nrules = 0\nrule = []\n";
    size_t missing = firewall_parse(no_count, sizeof no_count - 1, b, &info);
    kfree(a);
    kfree(b);
    kfree(text);
    KCHECK_EQ(clean, 0);
    KCHECK(same);
    KCHECK(wrote);
    KCHECK(problems >= 2);              /* the entry and the count (and no checksum) */
    KCHECK(kept_valid);
    KCHECK_EQ(back, 1);
    KCHECK(restored);
    KCHECK_EQ(again, 0);
    KCHECK(file_wins);
    KCHECK(missing >= 1);
}

/* Root's pin as the call makes it: saved with the rules by the firewall
 * thread, and read back from firewall.conf at boot (the table emptied, as
 * after a restart, then the file read again). */
KTEST(arp_pins_are_kept_across_a_reload)
{
    /* The pins there now stay: the file holds them with ours. */
    found_count = arppin_saved(found, NET_ARP_PINS_MAX);
    firewall_test_settle(5000);
    struct net_arp_pin p = wired_pin(NET_IPV4(10, 93, 0, 1), NET_IPV4(10, 93, 0, 7), real_mac);
    int set = firewall_arp_pin_allowed() == 0 ? firewall_arp_pin(&p) : -1;
    firewall_test_settle(5000);
    arppin_test_clear();
    firewall_test_reload();
    static struct net_arp_pin list[NET_ARP_PINS_MAX];
    bool back = false;
    for (uint32_t waited = 0; waited < 5000 && !back; waited += 10) {
        size_t n = arppin_list(list, NET_ARP_PINS_MAX);
        for (size_t i = 0; i < n && i < NET_ARP_PINS_MAX && !back; i++)
            back = list[i].address == p.address && list[i].gateway == p.gateway &&
                   memcmp(list[i].mac, real_mac, ETH_ALEN) == 0;
        if (!back)
            thread_sleep_ms(10);
    }
    firewall_test_settle(5000);
    /* Taken off the same way: gone after another reload too. */
    struct net_arp_pin off = wired_pin(p.gateway, p.address, NULL);
    off.flags = NET_ARP_PIN_REMOVE;
    int removed = firewall_arp_pin(&off);
    firewall_test_settle(5000);
    firewall_test_reload();
    firewall_test_settle(5000);
    size_t after = arppin_list(NULL, 0);
    KCHECK_EQ(set, 0);
    KCHECK(back);
    KCHECK_EQ(removed, 0);
    KCHECK_EQ(after, found_count);
}

/* The `firewall` command's pins, pin and unpin (user/programs/firewall.c)
 * on the e1000's network: root pins a static entry and the gateway, the
 * list says so, a bad MAC and another account are refused, unpin takes
 * them off by their number. */
static int run_firewall(struct cred who, const char *const *argv, size_t argc)
{
    struct process *proc;
    int err = process_spawn_as(argv[0], argv, argc, NULL, "/", 0, &who, &proc);
    if (err < 0)
        return err;
    int code = -1;
    process_wait(proc, &code, false, timer_deadline_ms(20000));
    process_release(proc);
    return code;
}

#define FIREWALL(who, ...) ({                                               \
    const char *fw_argv_[] = { "firewall", __VA_ARGS__ };                   \
    run_firewall(who, fw_argv_, sizeof fw_argv_ / sizeof fw_argv_[0]);      \
})

KTEST_WITH_NETK(the_firewall_command_pins_and_unpins)
{
    struct netdev *dev = NULL;
    for (size_t i = 0; i < netdev_count() && dev == NULL; i++)
        if (strcmp(netdev_at(i)->driver, "e1000") == 0)
            dev = netdev_at(i);
    if (dev == NULL) {
        kprintf("      (skipped - no e1000 network card in this machine)\n");
        return;
    }
    pins_begin();
    for (int waited = 0; waited < 15000 && (dev->ip.address == 0 || dev->ip.gateway == 0);
         waited += 50)
        thread_sleep_ms(50);
    struct net_ping_result r;
    int pinged = net_ping(dev->ip.gateway, 3000, &r);     /* ARP learns it */
    const char *ifname = dev->ifname;
    int listed_empty = FIREWALL(CRED_ROOT, "pins");
    /* An impostor answered for 10.0.2.50 first; pinning it to another MAC
     * forgets his entry at once (fresh review: it stayed in the cache,
     * unused while pinned, and came back when the pin was taken off). */
    static const uint8_t impostor[ETH_ALEN] = { 0x02, 0, 0, 0x66, 0x66, 0x50 };
    uint8_t cached[ETH_ALEN];
    reply_on(dev, impostor, NET_IPV4(10, 0, 2, 50));
    uint64_t flags = spin_lock_irqsave(&net_lock);
    bool impostor_cached = net_arp_confirmed_locked(dev, NET_IPV4(10, 0, 2, 50), cached) &&
                           memcmp(cached, impostor, ETH_ALEN) == 0;
    spin_unlock_irqrestore(&net_lock, flags);
    int pin_static = FIREWALL(CRED_ROOT, "pin", "10.0.2.50", "02:00:00:12:34:56", ifname);
    flags = spin_lock_irqsave(&net_lock);
    bool impostor_kept = net_arp_confirmed_locked(dev, NET_IPV4(10, 0, 2, 50), cached);
    spin_unlock_irqrestore(&net_lock, flags);
    int bad_mac = FIREWALL(CRED_ROOT, "pin", "10.0.2.51", "01:00:5e:00:00:01", ifname);
    int as_user = FIREWALL(CRED_USER, "pin", "10.0.2.52", "02:00:00:12:34:57", ifname);
    int pin_gateway = FIREWALL(CRED_ROOT, "pin", "gateway", ifname);
    int twice = FIREWALL(CRED_ROOT, "pin", "gateway", ifname);
    static struct net_arp_pin list[NET_ARP_PINS_MAX];
    size_t n = arppin_list(list, NET_ARP_PINS_MAX);
    bool static_there = n == 2 && list[0].address == NET_IPV4(10, 0, 2, 50) &&
                        list[0].gateway == dev->ip.gateway && list[0].mac[5] == 0x56 &&
                        (list[0].flags & NET_ARP_PIN_ACTIVE);
    bool gateway_there = n == 2 && list[1].address == dev->ip.gateway;
    int listed = FIREWALL(CRED_ROOT, "pins");
    int unpin_user = FIREWALL(CRED_USER, "unpin", "1");
    int unpin_first = FIREWALL(CRED_ROOT, "unpin", "1");
    int unpin_again = FIREWALL(CRED_ROOT, "unpin", "1");
    int unpin_none = FIREWALL(CRED_ROOT, "unpin", "1");
    size_t left = arppin_list(NULL, 0);
    pins_end();
    KCHECK_EQ(pinged, 0);
    KCHECK_EQ(listed_empty, 0);
    KCHECK(impostor_cached);
    KCHECK_EQ(pin_static, 0);
    KCHECK(!impostor_kept);
    KCHECK(bad_mac != 0);
    KCHECK(as_user != 0);
    KCHECK_EQ(pin_gateway, 0);
    KCHECK(twice != 0);
    KCHECK(static_there);
    KCHECK(gateway_there);
    KCHECK_EQ(listed, 0);
    KCHECK(unpin_user != 0);
    KCHECK_EQ(unpin_first, 0);
    KCHECK_EQ(unpin_again, 0);
    KCHECK(unpin_none != 0);
    KCHECK_EQ(left, 0u);
}
