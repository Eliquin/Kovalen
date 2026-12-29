/*
 * arppin.c - pinned ARP entries per network (K807). See arppin.h for what
 * a pin is, which network it holds on and who may set one; net.c asks
 * here from its ARP code, firewall.c from NET_FW_ARP_PIN_SET / NET_FW_ARP_PINS
 * and when it loads and saves firewall.conf.
 *
 * Everything is under net.c's net_lock (arppin.h LOCKS). The table is a
 * plain array of at most NET_ARP_PINS_MAX entries: a pin is looked for on
 * every ARP packet and every IPv4 packet sent, and with none set (the
 * usual case) the look is one compare.
 */
#include "net/arppin.h"
#include "net/net.h"
#include "net/firewall.h"
#include "net/wifi/wifi.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "security/security.h"
#include "sync/spinlock.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/errno.h"

/* The pins (net lock). Only the saved fields and the counters are used:
 * flags holds just NET_ARP_PIN_WIRELESS, adapter is unused. */
static struct net_arp_pin pins[NET_ARP_PINS_MAX];
static size_t pin_count;

#define IP_ARGS(a) (a) >> 24, ((a) >> 16) & 0xFF, ((a) >> 8) & 0xFF, (a) & 0xFF
#define MAC_FORMAT "%02x:%02x:%02x:%02x:%02x:%02x"
#define MAC_ARGS(m) (m)[0], (m)[1], (m)[2], (m)[3], (m)[4], (m)[5]

/* Same network and address (the MAC and counters aside). */
static bool same_key(const struct net_arp_pin *a, const struct net_arp_pin *b)
{
    return a->gateway == b->gateway && a->address == b->address &&
           a->ssid_len == b->ssid_len && memcmp(a->ssid, b->ssid, a->ssid_len) == 0;
}

/* Net lock held: is `dev` on the network `p` names, now? `name` and
 * `name_len`: the Wi-Fi network's name, fetched by the caller at most
 * once per look (*name_state 0 not yet, 1 got, -1 none). */
static bool holds_on(const struct net_arp_pin *p, struct netdev *dev, uint8_t *name,
                     uint8_t *name_len, int *name_state)
{
    if (dev->ip.address == 0 || dev->ip.gateway != p->gateway)
        return false;
    if (!dev->wireless)
        return p->ssid_len == 0;
    if (p->ssid_len == 0)
        return false;
    if (*name_state == 0)
        *name_state = wifi_connected_name(name, name_len) ? 1 : -1;
    return *name_state == 1 && *name_len == p->ssid_len &&
           memcmp(name, p->ssid, p->ssid_len) == 0;
}

/* Net lock held: the pin that holds for `address` on `dev`, or NULL. */
static struct net_arp_pin *pin_for(struct netdev *dev, uint32_t address)
{
    uint8_t name[NET_WIFI_SSID_MAX], name_len = 0;
    int name_state = 0;
    for (size_t i = 0; i < pin_count; i++) {
        struct net_arp_pin *p = &pins[i];
        if (p->address == address && holds_on(p, dev, name, &name_len, &name_state))
            return p;
    }
    return NULL;
}

const uint8_t *arppin_mac_locked(struct netdev *dev, uint32_t address)
{
    if (pin_count == 0)
        return NULL;
    struct net_arp_pin *p = pin_for(dev, address);
    return p != NULL ? p->mac : NULL;
}

void arppin_refused_locked(struct netdev *dev, uint32_t address, const uint8_t *mac)
{
    struct net_arp_pin *p = pin_for(dev, address);
    if (p == NULL)
        return;
    p->refused++;
    p->last_refused_ms = timer_uptime_ms();
    memcpy(p->last_claimant, mac, sizeof p->last_claimant);
    /* At the 1st, 2nd, 4th, 8th... refusal: an attack shows at once, a
     * flood of forged answers costs the logs a line per doubling. */
    if ((p->refused & (p->refused - 1)) != 0)
        return;
    klog_warn("%s: " MAC_FORMAT " claims %u.%u.%u.%u, pinned to " MAC_FORMAT " on this "
              "network; refused (%lu so far: someone pretending, or another network whose "
              "gateway has the same address)", dev->ifname, MAC_ARGS(mac), IP_ARGS(address),
              MAC_ARGS(p->mac), (unsigned long)p->refused);
    security_event(SECURITY_EVENT_FIREWALL_REFUSED, 0, 0, "arp",
                   "arp pin %u.%u.%u.%u on %s: " MAC_FORMAT " refused (%lu)", IP_ARGS(address),
                   dev->ifname, MAC_ARGS(mac), (unsigned long)p->refused);
}

/* Net lock held: on every adapter where `p` holds, the cache's entry for
 * its address with another MAC is dropped (net_arp_drop_other_locked). */
static void drop_others_locked(const struct net_arp_pin *p)
{
    uint8_t name[NET_WIFI_SSID_MAX], name_len = 0;
    int name_state = 0;
    for (size_t d = 0; d < netdev_count(); d++) {
        struct netdev *dev = netdev_at(d);
        if (holds_on(p, dev, name, &name_len, &name_state))
            net_arp_drop_other_locked(dev, p->address, p->mac);
    }
}

/* Net lock held: the adapter whose index is `index`, up with an address. */
static struct netdev *adapter_up(uint32_t index)
{
    for (size_t i = 0; i < netdev_count(); i++) {
        struct netdev *dev = netdev_at(i);
        if (dev->index == index)
            return dev->link_up && dev->ip.address != 0 ? dev : NULL;
    }
    return NULL;
}

int arppin_set(const struct net_arp_pin *in, struct net_arp_pin *done)
{
    if (in->flags & ~(NET_ARP_PIN_CURRENT | NET_ARP_PIN_REMOVE | NET_ARP_PIN_WIRELESS) ||
        in->reserved0 != 0 || in->ssid_len > sizeof in->ssid ||
        in->refused != 0 || in->last_refused_ms != 0)
        return -EINVAL;
    /* What only NET_FW_ARP_PINS fills in, and the reserved bytes: 0. */
    for (size_t i = 0; i < sizeof in->reserved; i++)
        if (in->reserved[i] != 0)
            return -EINVAL;
    for (size_t i = 0; i < sizeof in->last_claimant; i++)
        if (in->last_claimant[i] != 0)
            return -EINVAL;
    bool removing = in->flags & NET_ARP_PIN_REMOVE;
    static const uint8_t zero_mac[6];
    struct net_arp_pin p;
    memset(&p, 0, sizeof p);
    uint64_t flags = spin_lock_irqsave(&net_lock);
    int err = 0;
    if (in->flags & NET_ARP_PIN_CURRENT) {
        /* The network on that adapter now - its name too, on Wi-Fi; never
         * a guess (no adapter, no gateway, not connected: -ENOENT). */
        if (in->ssid_len != 0 || in->gateway != 0 || (in->flags & NET_ARP_PIN_WIRELESS)) {
            err = -EINVAL;
        } else {
            struct netdev *dev = adapter_up(in->adapter);
            if (dev == NULL || dev->ip.gateway == 0) {
                err = -ENOENT;
            } else {
                p.gateway = dev->ip.gateway;
                if (dev->wireless) {
                    if (!wifi_connected_name(p.ssid, &p.ssid_len) || p.ssid_len == 0)
                        err = -ENOENT;
                    else
                        p.flags = NET_ARP_PIN_WIRELESS;
                }
                p.address = in->address != 0 ? in->address : p.gateway;
                if (err == 0 && !removing) {
                    if (memcmp(in->mac, zero_mac, 6) != 0)
                        memcpy(p.mac, in->mac, 6);
                    else if (!net_arp_confirmed_locked(dev, p.address, p.mac))
                        err = -ENOENT;          /* not learned, or challenged (K30) */
                }
            }
        }
    } else {
        if (in->adapter != 0 ||
            ((in->flags & NET_ARP_PIN_WIRELESS) != 0) != (in->ssid_len != 0)) {
            err = -EINVAL;
        } else {
            p.flags = in->flags & NET_ARP_PIN_WIRELESS;
            p.gateway = in->gateway;
            p.address = in->address != 0 ? in->address : in->gateway;
            p.ssid_len = in->ssid_len;
            memcpy(p.ssid, in->ssid, in->ssid_len);
            memcpy(p.mac, in->mac, 6);
        }
    }
    /* What is stored must make sense whole (a removal names its pin by
     * network and address only). */
    if (err == 0) {
        static const uint8_t any_unicast[6] = { 0x02, 0, 0, 0, 0, 1 };
        struct net_arp_pin check = p;
        if (removing)
            memcpy(check.mac, any_unicast, 6);
        if (!firewall_arp_pin_valid(&check))
            err = -EINVAL;
    }
    size_t at = pin_count;
    for (size_t i = 0; err == 0 && i < pin_count; i++)
        if (same_key(&pins[i], &p))
            at = i;
    if (err == 0 && removing) {
        if (at == pin_count) {
            err = -ENOENT;
        } else {
            p = pins[at];
            for (size_t i = at + 1; i < pin_count; i++)
                pins[i - 1] = pins[i];
            pin_count--;
        }
    } else if (err == 0) {
        if (at < pin_count)
            err = -EEXIST;              /* off first: a pin changes in two steps */
        else if (pin_count >= NET_ARP_PINS_MAX)
            err = -ENOSPC;
        else
            pins[pin_count++] = p;
        /* What ARP learned for that address before, with another MAC (an
         * impostor who answered first), is forgotten where the pin holds:
         * unused while it holds, it must not come back when the pin is
         * taken off (fresh review). */
        if (err == 0)
            drop_others_locked(&pins[pin_count - 1]);
    }
    spin_unlock_irqrestore(&net_lock, flags);
    if (err == 0 && done != NULL) {
        *done = p;
        done->adapter = NET_NONE;
    }
    return err;
}

size_t arppin_list(struct net_arp_pin *out, size_t max)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    size_t n = pin_count;
    uint8_t name[NET_WIFI_SSID_MAX], name_len = 0;
    int name_state = 0;
    for (size_t i = 0; i < n && i < max; i++) {
        out[i] = pins[i];
        out[i].adapter = NET_NONE;
        for (size_t d = 0; d < netdev_count(); d++) {
            struct netdev *dev = netdev_at(d);
            if (holds_on(&pins[i], dev, name, &name_len, &name_state)) {
                out[i].flags |= NET_ARP_PIN_ACTIVE;
                out[i].adapter = dev->index;
                break;
            }
        }
    }
    spin_unlock_irqrestore(&net_lock, flags);
    return n;
}

size_t arppin_saved(struct net_arp_pin *out, size_t max)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    size_t n = pin_count < max ? pin_count : max;
    for (size_t i = 0; i < n; i++) {
        memset(&out[i], 0, sizeof out[i]);
        out[i].flags = pins[i].flags & NET_ARP_PIN_WIRELESS;
        out[i].gateway = pins[i].gateway;
        out[i].address = pins[i].address;
        out[i].ssid_len = pins[i].ssid_len;
        memcpy(out[i].ssid, pins[i].ssid, pins[i].ssid_len);
        memcpy(out[i].mac, pins[i].mac, 6);
    }
    spin_unlock_irqrestore(&net_lock, flags);
    return n;
}

size_t arppin_replace(const struct net_arp_pin *in, size_t count)
{
    size_t refused = 0;
    uint64_t flags = spin_lock_irqsave(&net_lock);
    pin_count = 0;
    for (size_t i = 0; i < count; i++) {
        bool twice = false;
        for (size_t k = 0; k < pin_count && !twice; k++)
            twice = same_key(&pins[k], &in[i]);
        if (twice || pin_count >= NET_ARP_PINS_MAX || !firewall_arp_pin_valid(&in[i])) {
            refused++;
            continue;
        }
        struct net_arp_pin *p = &pins[pin_count++];
        memset(p, 0, sizeof *p);
        p->flags = in[i].flags & NET_ARP_PIN_WIRELESS;
        p->gateway = in[i].gateway;
        p->address = in[i].address;
        p->ssid_len = in[i].ssid_len;
        memcpy(p->ssid, in[i].ssid, in[i].ssid_len);
        memcpy(p->mac, in[i].mac, 6);
    }
    spin_unlock_irqrestore(&net_lock, flags);
    return refused;
}

void arppin_test_clear(void)
{
    uint64_t flags = spin_lock_irqsave(&net_lock);
    pin_count = 0;
    memset(pins, 0, sizeof pins);
    spin_unlock_irqrestore(&net_lock, flags);
}
