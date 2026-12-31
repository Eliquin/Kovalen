/*
 * netdev.h - network adapters: what every network card driver provides,
 * and the small layer that holds them together.
 *
 * WHAT A NETWORK CARD DOES
 * Much less than one might think. It sends and receives ETHERNET FRAMES:
 * up to 1514 bytes, starting with the receiver's and the sender's MAC
 * address (6 bytes each, burnt into each card) and a type ("IPv4",
 * "ARP"). Everything else - IP addresses, ping, DHCP - is software, the
 * "network stack" (src/net/). The card also tells whether a cable is
 * plugged in and a partner answers at the other end: the LINK, with its
 * speed (10, 100 or 1000 Mbit/s).
 *
 * Like a disk controller, a network card moves the data by DMA: the driver
 * gives it RINGS of "descriptors" in RAM, each pointing at a buffer. For
 * receiving, empty buffers the card fills as frames arrive; for sending,
 * full buffers it reads and sends. See e1000.c - the simplest real one.
 *
 * THIS LAYER
 *   - drivers register their adapters (netdev_register): a name, the MAC
 *     address, and two functions - transmit a frame, and poll (collect
 *     received frames, notice link changes);
 *   - one kernel thread, "net", calls every adapter's poll: woken by the
 *     adapters' interrupts and by the stack's next deadline, never by a
 *     fixed tick (G7: it woke 91 times a second on an idle Legion). Each
 *     adapter adds what it needs (netdev.c, THE NET THREAD'S SLEEP):
 *     nothing for one whose producer kicks for every event (Wi-Fi's
 *     wlan0), a safety look every NETDEV_SAFETY_MS (link up) or
 *     NETDEV_SAFETY_IDLE_MS (no link) for one with working interrupts,
 *     and every 10 ms for one whose interrupts were never seen;
 *   - received frames go to ONE receiver (the network stack), on that
 *     thread; counters (packets, bytes, drops) are kept here for all.
 *
 * Nothing on the receive or send path allocates memory: the rings are
 * made once, when the adapter starts.
 *
 * The stack never reads a frame where the card put it: netdev_receive
 * copies it out of the DMA buffer first (into the adapter's rx_bounce),
 * so a card - broken, or hostile - that writes into the buffer again
 * while the stack checks a length and then uses it can't change the
 * frame between the two. The copy costs about 0.4 us for a full frame
 * on QEMU (drivers.net/rx_copy_1514_bytes), a fraction of the stack's
 * own work per frame.
 */
#ifndef DRIVERS_NET_NETDEV_H
#define DRIVERS_NET_NETDEV_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/net.h"

#define ETH_ALEN        6           /* bytes in a MAC address                 */
#define ETH_HEADER      14          /* destination, source, type              */
#define ETH_FRAME_MAX   1514        /* header + 1500 bytes of data (no CRC)   */
#define ETH_FRAME_MIN   60          /* shorter frames are padded with zeros   */

struct netdev;
struct pci_device;

struct netdev_ops {
    /* Queue one frame (ETH_HEADER..ETH_FRAME_MAX bytes) for sending; it is
     * copied, so the caller may reuse its buffer at once. 0, -EAGAIN (the
     * ring is full), -ENETDOWN (no link) or -EIO (the card is gone). Any
     * thread; must not sleep. */
    int  (*transmit)(struct netdev *dev, const void *frame, size_t length);
    /* Called on the "net" thread only: hand every received frame to
     * netdev_receive(), and report the link with netdev_set_link(). */
    void (*poll)(struct netdev *dev);
};

/* IPv4 settings of an adapter: owned by the network stack (src/net/),
 * kept here so one place describes an adapter completely. */
struct netdev_ipv4 {
    uint32_t address, netmask, gateway, dns;    /* 0 = none; dns: the first */
    bool     from_dhcp;                         /* given by netk (DHCP)     */
    uint64_t lease_end_ms;                      /* uptime; 0 = forever / none */
    uint32_t dns_servers[NET_DNS_SERVERS_MAX];  /* where to ask for names   */
    uint32_t dns_count;
    char     domain[NET_DOMAIN_MAX];            /* "" or a checked name     */
};

struct netdev {
    /* --- filled in by the driver before netdev_register --- */
    char     name[NET_NAME_MAX];        /* "Intel 82540EM (e1000)"            */
    char     driver[16];                /* "e1000"                            */
    char     location[16];              /* "00:03.0"                          */
    uint8_t  mac[ETH_ALEN];
    bool     has_irq;                   /* an interrupt handler is installed  */
    bool     wireless;                  /* Wi-Fi: named "wlanN", not "ethN"   */
    /* A software adapter whose producer calls netdev_kick for every frame
     * it queues and every link change (wlan0: the wifi thread): it is
     * never polled on a timer, as nothing can arrive unannounced. */
    bool     event_driven;
    const struct netdev_ops *ops;
    void    *driver_data;

    /* --- filled in by this layer --- */
    uint32_t index;                     /* 0, 1, ... (in the order registered) */
    uint32_t number;                    /* N of ifname (NAMES, K447)          */
    char     ifname[8];                 /* "eth0"                             */
    bool     link_up, full_duplex;      /* netdev_set_link() changes these   */
    uint32_t speed_mbps;
    bool     link_known;                /* set_link was called at least once  */
    uint64_t interrupts;                /* the driver counts its interrupts  */

    /* Counters: only ever grow; updated with atomic adds. */
    uint64_t rx_packets, rx_bytes, tx_packets, tx_bytes;
    uint64_t rx_dropped, tx_dropped, rx_errors, link_changes;
    uint32_t restarts;                  /* the driver reset a stuck card (RECOVERING) */

    struct netdev_ipv4 ip;              /* the stack's, under its lock        */

    /* netdev_receive's copy of the frame being handed to the stack: one
     * per adapter, as each adapter receives on one thread at a time. */
    uint8_t  rx_bounce[ETH_FRAME_MAX + 4];
};

/* Find the adapters on the PCI bus and start their drivers, and the "net"
 * thread. Logs what it found (also cards without a driver). Never waits
 * long: a card that doesn't answer is given up after a short time. One
 * adapter after the other: netdev_start_adapter for each, then
 * netdev_start_finish. */
void netdev_init(void);

/* The same in parts, for the boot (kernel.c, step_network), which starts
 * each adapter in a contained worker of its own, side by side
 * (boot/boot_stage.h): a card whose start hangs then holds up neither the
 * boot nor the other cards.
 *   netdev_is_adapter     a PCI function to start (a network controller,
 *                         not kept from every driver)
 *   netdev_start_adapter  its drivers' probes, in order, on any thread,
 *                         several at once: >0 started, 0 no driver for
 *                         it (logged, remembered), <0 its driver failed
 *   netdev_start_finish   after the starts (from one thread): the net
 *                         thread, or "no adapter"; `all_finished` false:
 *                         some start was given up on and may register its
 *                         adapter later (netdev_register then starts the
 *                         thread)
 * NAMES (K447): cables are "ethN", radios "wlanN", and N is the adapter's
 * place, by PCI address (bus, slot, function), among the cards of its
 * kind that a driver claims (netdev_claims: the driver's ID check, before
 * any start) - not the order the starts finish, which changes from boot
 * to boot now that adapters start side by side. So eth0 and eth1 keep
 * their names across boots; a claimed card whose start failed keeps its
 * number free rather than handing it to the next one (a failed card
 * moving eth1 to eth0 would move its firewall profile and settings with
 * it). An adapter that is not a claimed PCI card (none today; a test's)
 * gets the first number past the claimed ones that is free. */
bool netdev_is_adapter(const struct pci_device *pci);
int  netdev_start_adapter(const struct pci_device *pci);
void netdev_start_finish(bool all_finished);

/* For drivers. register: 0, or -ENOSPC (NET_ADAPTERS_MAX already); from
 * any thread (the boot starts adapters side by side), may sleep. */
int  netdev_register(struct netdev *dev);
void netdev_set_link(struct netdev *dev, bool up, uint32_t speed_mbps, bool full_duplex);
void netdev_receive(struct netdev *dev, const void *frame, size_t length);
void netdev_count_rx_error(struct netdev *dev);
/* From an interrupt handler (or anywhere): "something happened, poll". */
void netdev_kick(void);
/* From a driver's poll that stopped at its budget with frames still
 * waiting (a full ring): the net thread polls again at once, after the
 * other adapters, instead of sleeping until the next interrupt or tick. */
void netdev_poll_again(void);

/*
 * RECOVERING A STUCK CARD (e1000.c, rtl8168.c)
 * A card that reports a system error (a PCI bus error on the Realtek), or
 * that has frames to send and sends none for NETDEV_TX_TIMEOUT_MS while
 * its link is up, is reset and started again by its driver - at most
 * NETDEV_RESTART_MAX times within NETDEV_RESTART_WINDOW_MS (the same rule
 * as the Wi-Fi firmware's, iwl.h). One more, and the card is given up
 * until the next boot, its link down, said in the log.
 */
#define NETDEV_TX_TIMEOUT_MS     2000
#define NETDEV_RESTART_MAX       3
#define NETDEV_RESTART_WINDOW_MS (5u * 60u * 1000u)

struct netdev_restarts {
    uint64_t at[NETDEV_RESTART_MAX];    /* uptime (ms), oldest first        */
    unsigned count;                     /* in the window                    */
    unsigned total;                     /* since boot (the log)             */
    bool     given_up;                  /* sticky                           */
};

/* May the card be restarted at `now_ms`? True records the restart. */
bool netdev_restart_allowed(struct netdev_restarts *log, uint64_t now_ms);

/* The transmit watchdog: when the card last made progress (a frame
 * sent), or when frames were first seen waiting. */
struct netdev_tx_watch {
    uint64_t progress_ms;
    bool     waiting;               /* frames were waiting at the last look */
};

/* Note progress (a descriptor done) at `now_ms`. */
void netdev_tx_progress(struct netdev_tx_watch *w, uint64_t now_ms);
/* Is the transmitter hung: frames `pending`, the link up, and no progress
 * for NETDEV_TX_TIMEOUT_MS since the first look that saw them waiting?
 * Without pending frames or without a link the clock starts over (a card
 * can't send without a link). Counting from the first look, not from the
 * last idle one, keeps a card from being reset early when the looks are
 * NETDEV_SAFETY_MS apart: it is found 2-3 s after it stopped. */
bool netdev_tx_hung(struct netdev_tx_watch *w, bool pending, bool link_up, uint64_t now_ms);

/* For everyone: send a frame (counts it), and look at the adapters. */
int  netdev_transmit(struct netdev *dev, const void *frame, size_t length);
/* The same, waiting while the card's send ring is full (-EAGAIN) - at
 * most `timeout_ms` in all, then -ETIMEDOUT: a card that stopped sending
 * (hung, being restarted, given up) never holds its caller for ever
 * (K1070: the network benchmark spun without a limit). It spins: for the
 * benchmarks and tests, which measure the ring; *busy counts the -EAGAIN
 * answers (may be NULL). */
int  netdev_transmit_waiting(struct netdev *dev, const void *frame, size_t length,
                             uint64_t timeout_ms, uint64_t *busy);
size_t         netdev_count(void);
struct netdev *netdev_at(size_t index);

/* The network stack: who gets the received frames, and its timers (a
 * DHCP lease's end, ARP's questions, fragments), run on the "net" thread
 * when the deadline the last run returned comes, when an adapter changed
 * (netdev_generation), or sooner when netdev_stack_timer asks. The tick
 * returns its next deadline (uptime ms; UINT64_MAX: none). */
typedef void (*netdev_receiver_t)(struct netdev *dev, const uint8_t *frame, size_t length);
typedef uint64_t (*netdev_tick_t)(uint64_t now_ms);
void netdev_set_receiver(netdev_receiver_t receiver, netdev_tick_t tick);
/* Any thread, any lock but the kick lock: the stack has a deadline at
 * `when_ms` (uptime) - a frame waiting for ARP, a fragment, a lease. The
 * net thread runs the tick then at the latest, waking for it if it was
 * asleep past it. Earlier deadlines win; nothing is ever cancelled (a
 * tick with nothing to do costs only the look). */
void netdev_stack_timer(uint64_t when_ms);

/* The safety looks at an adapter with working interrupts: a lost
 * interrupt, or a transmitter that hangs (NETDEV_TX_TIMEOUT_MS), is
 * found within this long. Without a link nothing is sent or received, so
 * the look is rarer: a cable plugged in announces itself by interrupt. */
#define NETDEV_SAFETY_MS        1000
#define NETDEV_SAFETY_IDLE_MS   5000
/* Polling only (no interrupt seen yet): how often. */
#define NETDEV_POLL_NO_IRQ_MS   10
/* The same card with no link (no cable): a cable plugged in is noticed
 * within a second, and nothing can arrive meanwhile. On the Legion the
 * RTL8168, whose interrupts don't arrive (K114), cost 91 wake-ups a
 * second idle at 10 ms (power report, 15 December 2026). */
#define NETDEV_POLL_NO_IRQ_IDLE_MS 1000

/* The network-off switch (net/netaccess.h, docs/AI.md P5): while on,
 * nothing is sent (-ENETDOWN) and what arrives is dropped (rx_dropped),
 * on every adapter. Set by netaccess.c only. */
void netdev_set_offline(bool offline);
bool netdev_offline(void);

/* Tests and the benchmark: how many laps the net thread has made, and
 * how many ran the stack's timers. */
void netdev_thread_stats(uint64_t *laps, uint64_t *stack_ticks);
/* Tests: when the net thread must next look at `dev` after a lap at
 * `now` (no frames, no interrupts in that lap). */
uint64_t netdev_test_adapter_deadline(struct netdev *dev, uint64_t now);

/* Grows whenever an adapter's link or address changes (NET_STATUS). */
uint64_t netdev_generation(void);
void     netdev_changed(void);

/* Network controllers that were found but have no driver. */
size_t      netdev_unsupported_count(void);
const char *netdev_unsupported_name(size_t index);
bool        netdev_wifi_present(void);

/* Driver probes (e1000.c, rtl8168.c): 1 = an adapter of theirs, started;
 * 0 = not theirs; -1 = theirs, but it failed to start (logged). The
 * claims functions are the probes' first step: is the card theirs, by
 * its IDs alone (no register touched)? */
struct pci_device;
int e1000_probe(const struct pci_device *pci);
int rtl8168_probe(const struct pci_device *pci);
int iwl_probe(const struct pci_device *pci);       /* drivers/net/iwl/ (Wi-Fi) */
bool e1000_claims(const struct pci_device *pci);
bool rtl8168_claims(const struct pci_device *pci);
bool iwl_claims(const struct pci_device *pci);

/* NAMES (K447). A card some driver claims: its PCI address and its kind.
 * netdev_claims: 0 not claimed, 1 a cable (eth), 2 a radio (wlan). */
struct netdev_place {
    uint8_t bus, slot, function;
    bool    wireless;
};
int netdev_claims(const struct pci_device *pci);
/* The N of ethN / wlanN for an adapter of kind `wireless` at `self`
 * (NULL: not a claimed PCI card), given the claimed cards (any order) and
 * the numbers adapters of that kind already have: `self`'s place by PCI
 * address among the claimed cards of its kind - unless that number is
 * taken (only a test can make it so), then, as for an adapter that is no
 * claimed card, the first number from the count of claimed cards of its
 * kind up that is free. Pure: netdev_register's rule, tested alone. */
uint32_t netdev_pick_number(const struct netdev_place *claimed, size_t count,
                            const struct netdev_place *self, bool wireless,
                            const uint32_t *taken, size_t taken_count);

/* Intel's Wi-Fi 6 AX201 family (CNVi): its PCI device ids. */
bool netdev_is_ax201(uint16_t device_id);

/* For the tests: run a driver's start-up on registers that are plain RAM
 * (a card that never answers properly). Returns what went wrong, or NULL.
 * Must never hang, whatever the RAM holds. */
const char *e1000_test_start(volatile uint8_t *regs, bool e1000e);
const char *rtl8168_test_start(volatile uint8_t *regs);
/* Tests: reset and restart a running e1000 adapter now, as its watchdog
 * would (0, or -ENODEV: not an e1000; -EIO: it was given up). */
int         e1000_test_restart(struct netdev *dev, const char *why);
/* Tests: stop an e1000's transmitter (TCTL.EN off) behind the driver's
 * back - a card that hangs - so its watchdog has something to find. */
void        e1000_test_stop_sending(struct netdev *dev);
/* Tests: the Realtek's restart on registers that are plain RAM (a chip
 * that never leaves its reset): it must be given up within its time
 * limits, its link down. Returns NULL or what went wrong. */
const char *rtl8168_test_restart_gives_up(volatile uint8_t *regs);
/* Tests (K1070): the Realtek's clean-up with rings allocated, on
 * registers that are plain zeroed RAM. `chip_resets`: a thread plays the
 * chip leaving its reset - the rings must be freed; else the reset bit
 * stays set - the rings must be kept (the chip may still write them).
 * NULL, or what went wrong. */
const char *rtl8168_test_cleanup(volatile uint8_t *regs, bool chip_resets);
/* Tests (K1050): a pretend card (registers in RAM, link up) whose DMA the
 * IOMMU stops: sends must be refused at once and its next poll must give
 * it up, link down. NULL, or what went wrong. */
const char *e1000_test_iommu_stop(void);
const char *rtl8168_test_iommu_stop(void);
const char *iwl_test_start(volatile uint8_t *regs);

/* Wait for a 32-bit register to show `value` under `mask`, up to
 * `timeout_ms`. False on a timeout, or when the register reads all ones
 * (the device is gone - from the bus, or it never was a real one). */
bool netdev_wait_reg32(volatile void *reg, uint32_t mask, uint32_t value, uint32_t timeout_ms);

#endif
