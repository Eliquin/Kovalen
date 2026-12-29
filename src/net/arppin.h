/*
 * arppin.h - pinned ARP entries per network (K807; abi/net.h
 * NET_FW_ARP_PIN_SET).
 *
 * WHY. ARP believes whoever answers. net.c already keeps a fresh entry
 * against another MAC and asks the old MAC before handing an address on
 * (K30), but that can't tell who was right FIRST: an impostor who answers
 * before the real gateway - at the moment the machine joins a network -
 * keeps the gateway's address, and every packet to the Internet passes
 * through him. Root (the person, never an agent) can pin the gateway's
 * MAC on a network they know (and any other address's: a static entry);
 * on that network the pinned MAC is the only one ever believed.
 *
 * WHICH NETWORK. A pin names its network as a Home network is named
 * (firewall.h, PROFILES), but by the gateway's IPv4 address instead of
 * its MAC - the MAC is what is pinned: a wired network by its gateway's
 * address, a Wi-Fi network by its gateway's address AND its name. A pin
 * holds on an adapter while the adapter has an address, its gateway is
 * the pin's and (Wi-Fi) the network it is connected to has the pin's
 * name; a wired pin never holds on Wi-Fi, nor the other way round.
 *
 * WHAT A PIN DOES while it holds: net_arp_lookup gives the pinned MAC at
 * once (no question asked, never expiring), and a claim by any other MAC
 * is refused before K30's rules see it - counted, the claimant noted,
 * and recorded in the security log and the kernel log at the 1st, 2nd,
 * 4th, 8th... refusal (a flood can't flood the log). The pinned MAC's
 * own answers refresh the cache as usual. A wired pin is honest about
 * what it can't know: another wired network whose gateway has the same
 * address (192.168.1.1 is everywhere) looks like an impostor, and is
 * refused - the refusals and NET_FW_ARP_PINS show it, and root takes the
 * pin off (or never pins a wired network the machine leaves).
 *
 * WHAT A PIN CAN'T DO (a limit of the design, K921): the network is told
 * apart by the gateway's address the DHCP answer gives. A rogue DHCP
 * server that answers first with another gateway address (its own) makes
 * it another network to the pin, which then simply doesn't hold - the
 * impostor needs no ARP lie at all. Pinning the DHCP server, or keeping
 * the address the pin saw, is K921.
 *
 * WHO. Changes are root's and never an agent's (firewall.c checks before
 * calling here, audits them and saves the pins in firewall.conf; a pin
 * changes only by being taken off and set again). Reading: root and the
 * person logged in, the MACs root's only (firewall.c hides them).
 *
 * LOCKS. The pins live under net.c's net_lock, which ARP holds already:
 * the per-packet look costs a loop over at most NET_ARP_PINS_MAX entries
 * (none at all with no pins) and, only for a Wi-Fi pin whose gateway and
 * address match, the Wi-Fi name (wifi.c's own lock, which nests inside
 * net_lock as sending does). Nothing here takes fw_lock: net.c holds
 * net_lock while it asks the firewall, so the firewall never calls in
 * here with fw_lock held.
 */
#ifndef NET_ARPPIN_H
#define NET_ARPPIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "abi/net.h"

struct netdev;

/* Net lock held: the pinned MAC for `address` on `dev` now, or NULL (no
 * pin holds there). */
const uint8_t *arppin_mac_locked(struct netdev *dev, uint32_t address);

/* Net lock held: `mac` claimed `address` on `dev`, and a pin there says
 * another MAC. Counted, noted, logged at powers of two. */
void arppin_refused_locked(struct netdev *dev, uint32_t address, const uint8_t *mac);

/* NET_FW_ARP_PIN_SET's work (the caller checked who asks): add or take off
 * a pin. `done` (may be NULL): the pin as stored or taken off, with its
 * network filled in. Takes the net lock. */
int arppin_set(const struct net_arp_pin *in, struct net_arp_pin *done);

/* NET_FW_ARP_PINS: every pin with where it holds now and its counters (up to
 * `max`); returns how many there are. Takes the net lock. */
size_t arppin_list(struct net_arp_pin *out, size_t max);

/* For firewall.conf: the pins as saved (network, address, MAC; no
 * counters), and all of them replaced by `in` at load. Entries that are
 * not valid (firewall_arp_pin_valid) or twice are not taken: returns how
 * many were refused. Both take the net lock. */
size_t arppin_saved(struct net_arp_pin *out, size_t max);
size_t arppin_replace(const struct net_arp_pin *in, size_t count);

/* Tests: forget every pin (they put back what they found, arppin_saved
 * and arppin_replace). */
void arppin_test_clear(void);

#endif
