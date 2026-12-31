/*
 * netdev_test.c - the network card drivers, without the network.
 *
 * QEMU has no RTL8168, so the Realtek driver is tested in its parts: the
 * chip table, the link bits, and - for every driver - what happens when
 * the "card" is a page of plain RAM: a chip that reads all ones (gone from
 * the bus) or never leaves its reset. The start must give up within its
 * time limits, and give back all the memory it took.
 *
 * netdev_names_follow_the_pci_address_not_the_start_order (K447): the
 * name rule alone - two cards of a kind registering in either order get
 * the same names, a failed card keeps its number free, a radio and a
 * cable are counted apart, a number taken (a test) or an adapter that is
 * no claimed card gets the first free one past the claimed cards - and
 * QEMU's e1000 claimed and named eth0.
 */
#include "test/ktest.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "mm/pmm.h"
#include "mm/dma.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "sched/thread.h"
#include "drivers/pci.h"

const char *rtl8168_family_name(uint32_t xid);
uint32_t rtl8168_link_speed(uint8_t phy_status);
uint32_t rtl8168_dma_flags(uint32_t xid, bool pcie);

static uint64_t free_pages(void)
{
    struct pmm_stats s;
    pmm_get_stats(&s);
    return s.free_pages;
}

#define FAKE_SIZE 0x6000
#define REG_TEST_INTRMASK 0x3C          /* rtl8168.c's REG_INTRMASK */                /* past the last register we touch */

KTEST(nic_drivers_give_up_on_cards_that_dont_answer)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    KCHECK(regs != NULL);
    uint64_t pages = free_pages();
    for (int fill = 0; fill < 2; fill++) {
        /* 0x00: the reset bit we set stays set ("never comes out of reset");
         * 0xFF: every register reads all ones ("not there"). */
        uint8_t value = fill ? 0xFF : 0x00;
        const char *problem;
        uint64_t start = timer_uptime_ms();

        memset(regs, value, FAKE_SIZE);
        problem = e1000_test_start(regs, false);
        KCHECK(problem != NULL);
        KCHECK(strstr(problem, fill ? "all ones" : "reset") != NULL);

        memset(regs, value, FAKE_SIZE);
        problem = e1000_test_start(regs, true);
        KCHECK(problem != NULL);

        memset(regs, value, FAKE_SIZE);
        problem = rtl8168_test_start(regs);
        KCHECK(problem != NULL);
        KCHECK(strstr(problem, fill ? "all ones" : "reset") != NULL);

        KCHECK(timer_uptime_ms() - start < 1500);     /* three short time limits */
    }
    /* No DMA memory left behind: a leak is whole rings, many pages; the
     * count is the machine's, which other work moves by a page or two. */
    KCHECK(free_pages() + 2 >= pages);
    kfree(regs);
}

/* K1050: a card whose DMA the IOMMU stopped is given up at its next poll
 * - link down, sends refused - instead of waiting for its send watchdog
 * (2 s) and restarting it in vain. */
KTEST(nic_drivers_give_up_a_card_the_iommu_stopped)
{
    const char *problem = e1000_test_iommu_stop();
    if (problem != NULL)
        kprintf("    e1000: %s\n", problem);
    KCHECK(problem == NULL);
    problem = rtl8168_test_iommu_stop();
    if (problem != NULL)
        kprintf("    rtl8168: %s\n", problem);
    KCHECK(problem == NULL);
}

KTEST(rtl8168_knows_its_chip_versions)
{
    /* The XID: bits 20-31 of TxConfig, as read by rtl_start(). */
    KCHECK_STR_EQ(rtl8168_family_name(0x541), "RTL8168H/8111H");
    KCHECK_STR_EQ(rtl8168_family_name(0x4c0), "RTL8168G/8111G");
    KCHECK_STR_EQ(rtl8168_family_name(0x2c8), "RTL8168E-VL/8111E-VL");
    KCHECK_STR_EQ(rtl8168_family_name(0x2cc), "RTL8168E-VL/8111E-VL");   /* mask 0x7c8 */
    KCHECK_STR_EQ(rtl8168_family_name(0x380), "RTL8168B/8111B");
    KCHECK_STR_EQ(rtl8168_family_name(0x000), "RTL8169");
    KCHECK(rtl8168_family_name(0x7cf) == NULL);     /* unknown: newer */
    /* K1057: memory above 4 GiB only for a PCI Express chip of a family
     * that does 64-bit DMA (Linux's r8169: RTL_GIGA_MAC_VER_18, the
     * 8168C, and later); the RTL8169s, the 8168B, the PCI ids and
     * unknown versions get 32-bit memory. */
    KCHECK_EQ(rtl8168_dma_flags(0x541, true), 0);               /* 8168H, the usual */
    KCHECK_EQ(rtl8168_dma_flags(0x2c8, true), 0);               /* 8168E-VL */
    KCHECK_EQ(rtl8168_dma_flags(0x280, true), 0);               /* 8168D */
    KCHECK_EQ(rtl8168_dma_flags(0x3c0, true), 0);               /* 8168C */
    KCHECK_EQ(rtl8168_dma_flags(0x380, true), DMA_32BIT);       /* 8168B */
    KCHECK_EQ(rtl8168_dma_flags(0x300, true), DMA_32BIT);       /* 8168B */
    KCHECK_EQ(rtl8168_dma_flags(0x000, true), DMA_32BIT);       /* RTL8169 */
    KCHECK_EQ(rtl8168_dma_flags(0x008, false), DMA_32BIT);      /* 8169S/8110S */
    KCHECK_EQ(rtl8168_dma_flags(0x980, false), DMA_32BIT);      /* 8169SC */
    KCHECK_EQ(rtl8168_dma_flags(0x541, false), DMA_32BIT);      /* a PCI id: 32 */
    KCHECK_EQ(rtl8168_dma_flags(0x7cf, true), DMA_32BIT);       /* unknown */
    /* PHYstatus: link, full duplex, 10 / 100 / 1000. */
    KCHECK_EQ(rtl8168_link_speed(0x00), 0);
    KCHECK_EQ(rtl8168_link_speed(0x10), 0);         /* speed bits without a link */
    KCHECK_EQ(rtl8168_link_speed(0x13), 1000);
    KCHECK_EQ(rtl8168_link_speed(0x0B), 100);
    KCHECK_EQ(rtl8168_link_speed(0x06), 10);
}

static int fake_transmit(struct netdev *dev, const void *frame, size_t length)
{
    (void)frame; (void)length;
    return dev->link_up ? 0 : -ENETDOWN;
}

static void fake_poll(struct netdev *dev)
{
    (void)dev;
}

KTEST(netdev_counts_link_changes_and_packets)
{
    static const struct netdev_ops ops = { fake_transmit, fake_poll };
    static struct netdev dev;           /* (its receive copy: not on the stack) */
    memset(&dev, 0, sizeof dev);
    dev.ops = &ops;
    strlcpy(dev.ifname, "test0", sizeof dev.ifname);

    uint64_t generation = netdev_generation();
    netdev_set_link(&dev, false, 0, false);         /* the first report: not a change */
    KCHECK_EQ(dev.link_changes, 0);
    KCHECK(netdev_generation() != generation);
    netdev_set_link(&dev, true, 1000, true);
    KCHECK_EQ(dev.link_changes, 1);
    KCHECK(dev.link_up && dev.full_duplex);
    KCHECK_EQ(dev.speed_mbps, 1000);
    generation = netdev_generation();
    netdev_set_link(&dev, true, 1000, true);        /* the same again: nothing */
    KCHECK_EQ(netdev_generation(), generation);
    netdev_set_link(&dev, false, 1000, true);       /* down: speed means nothing */
    KCHECK_EQ(dev.link_changes, 2);
    KCHECK_EQ(dev.speed_mbps, 0);
    KCHECK(!dev.full_duplex);

    static uint8_t frame[ETH_FRAME_MAX + 1];
    KCHECK_EQ(netdev_transmit(&dev, frame, 42), -ENETDOWN);
    KCHECK_EQ(dev.tx_dropped, 1);
    netdev_set_link(&dev, true, 100, false);
    KCHECK_EQ(netdev_transmit(&dev, frame, 42), 0);
    KCHECK_EQ(netdev_transmit(&dev, frame, ETH_FRAME_MAX + 1), -EMSGSIZE);
    KCHECK_EQ(netdev_transmit(&dev, frame, 10), -EMSGSIZE);
    KCHECK_EQ(dev.tx_packets, 1);
    KCHECK_EQ(dev.tx_bytes, 42);
    netdev_receive(&dev, frame, 5);                 /* shorter than a header */
    KCHECK_EQ(dev.rx_errors, 1);
    KCHECK_EQ(dev.rx_packets, 0);
}

/* ------------------------------------------------ stuck cards (RECOVERING) -- */

KTEST(netdev_restart_limit_and_tx_watchdog)
{
    struct netdev_restarts log;
    memset(&log, 0, sizeof log);
    uint64_t t = 1000000;
    for (unsigned i = 0; i < NETDEV_RESTART_MAX; i++)
        KCHECK(netdev_restart_allowed(&log, t + i * 1000));
    KCHECK(!netdev_restart_allowed(&log, t + 10000));          /* the 4th: given up */
    KCHECK(log.given_up);
    KCHECK(!netdev_restart_allowed(&log, t + 10 * NETDEV_RESTART_WINDOW_MS)); /* for good */
    memset(&log, 0, sizeof log);
    for (unsigned i = 0; i < 10; i++)                          /* spread out: always fine */
        KCHECK(netdev_restart_allowed(&log, t + i * (NETDEV_RESTART_WINDOW_MS / 2)));
    KCHECK_EQ(log.total, 10u);
    KCHECK(!log.given_up);

    struct netdev_tx_watch w = { .progress_ms = 0 };
    const uint64_t T = NETDEV_TX_TIMEOUT_MS;
    KCHECK(!netdev_tx_hung(&w, false, true, t));                /* nothing waits */
    /* The clock starts at the first look that sees frames waiting: the
     * looks are NETDEV_SAFETY_MS apart, and the frames may have been
     * queued just before it (G7: the net thread sleeps to its deadline). */
    KCHECK(!netdev_tx_hung(&w, true, true, t + NETDEV_SAFETY_MS));
    KCHECK(!netdev_tx_hung(&w, true, true, t + NETDEV_SAFETY_MS + T - 1));
    KCHECK(netdev_tx_hung(&w, true, true, t + NETDEV_SAFETY_MS + T));
    netdev_tx_progress(&w, t + NETDEV_SAFETY_MS + T);         /* a frame went */
    KCHECK(!netdev_tx_hung(&w, true, true, t + NETDEV_SAFETY_MS + 2 * T - 1));
    KCHECK(netdev_tx_hung(&w, true, true, t + NETDEV_SAFETY_MS + 2 * T));
    /* No link: a card can't send; the clock starts over when it comes. */
    KCHECK(!netdev_tx_hung(&w, true, false, t + 10 * T));
    KCHECK(!netdev_tx_hung(&w, true, true, t + 11 * T));       /* the first look */
    KCHECK(!netdev_tx_hung(&w, true, true, t + 12 * T - 1));
    KCHECK(netdev_tx_hung(&w, true, true, t + 12 * T));
}

KTEST(rtl8168_restart_gives_up_a_chip_stuck_in_reset)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    KCHECK(regs != NULL);
    if (regs == NULL)
        return;
    for (int fill = 0; fill < 2; fill++) {
        memset(regs, fill ? 0xFF : 0x00, FAKE_SIZE);
        const char *problem = rtl8168_test_restart_gives_up(regs);
        if (problem != NULL)
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s", problem);
    }
    kfree(regs);
}

/* K1070: a probe that fails after the rings were made (too many
 * adapters, for one) frees them only once the chip's DMA has stopped -
 * the chip reset and out of it again - and keeps them if it never comes
 * out. Before K1070 they were freed right after "receive and send off",
 * which a chip finishes in its own time. */
KTEST(rtl8168_frees_its_rings_only_once_the_chip_stopped)
{
    uint8_t *regs = kmalloc(FAKE_SIZE);
    KCHECK(regs != NULL);
    if (regs == NULL)
        return;
    uint64_t pages = free_pages();
    for (int resets = 0; resets < 2; resets++) {
        memset(regs, 0x00, FAKE_SIZE);
        regs[REG_TEST_INTRMASK] = 0xFF;             /* interrupts on, as a running chip's */
        const char *problem = rtl8168_test_cleanup(regs, resets != 0);
        if (problem != NULL)
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s (chip %s)", problem,
                       resets ? "resets" : "stuck in its reset");
    }
    KCHECK(free_pages() + 2 >= pages);              /* the test gave back what was kept */
    kfree(regs);
}

static struct netdev *the_e1000(void)
{
    for (size_t i = 0; i < netdev_count(); i++)
        if (strcmp(netdev_at(i)->driver, "e1000") == 0)
            return netdev_at(i);
    return NULL;
}

/* An ARP request for QEMU's gateway: it answers, so a received frame
 * proves the card both sends and receives. */
static bool e1000_talks(struct netdev *dev)
{
    static uint8_t frame[ETH_FRAME_MIN];
    memset(frame, 0, sizeof frame);
    memset(frame, 0xFF, 6);
    memcpy(frame + 6, dev->mac, 6);
    frame[12] = 0x08; frame[13] = 0x06;
    uint8_t *arp = frame + ETH_HEADER;
    arp[1] = 1; arp[2] = 0x08; arp[4] = 6; arp[5] = 4; arp[7] = 1;
    memcpy(arp + 8, dev->mac, 6);
    arp[14] = 10; arp[15] = 0; arp[16] = 2; arp[17] = 15;
    arp[24] = 10; arp[25] = 0; arp[26] = 2; arp[27] = 2;
    uint64_t deadline = timer_deadline_ms(3000);
    while (!dev->link_up && timer_ticks() < deadline)
        thread_sleep_ms(10);
    for (int tries = 0; tries < 20 && timer_ticks() < deadline; tries++) {
        uint64_t rx = __atomic_load_n(&dev->rx_packets, __ATOMIC_RELAXED);
        if (netdev_transmit(dev, frame, sizeof frame) == 0) {
            uint64_t wait = timer_deadline_ms(150);
            while (timer_ticks() < wait) {
                if (__atomic_load_n(&dev->rx_packets, __ATOMIC_RELAXED) != rx)
                    return true;
                thread_sleep_ms(2);
            }
        } else {
            thread_sleep_ms(20);
        }
    }
    return false;
}

/* The restart itself on QEMU's real e1000: reset, rings made again, and
 * the card sends and receives after it. */
KTEST(e1000_restart_brings_the_card_back)
{
    struct netdev *dev = the_e1000();
    if (dev == NULL) {
        klog_info("e1000 test: no e1000 in this machine; nothing to check");
        return;
    }
    KCHECK(e1000_talks(dev));
    uint32_t before = dev->restarts;
    KCHECK_EQ(e1000_test_restart(dev, "test"), 0);
    KCHECK_EQ(dev->restarts, before + 1);
    KCHECK(e1000_talks(dev));
}

/* A card that stops sending (its transmitter switched off behind the
 * driver's back) is found by the watchdog within about 2 s and reset;
 * the frames that waited are dropped and counted, and it works again. */
KTEST(e1000_tx_hang_is_found_and_reset)
{
    struct netdev *dev = the_e1000();
    if (dev == NULL) {
        klog_info("e1000 test: no e1000 in this machine; nothing to check");
        return;
    }
    KCHECK(e1000_talks(dev));
    uint32_t before = dev->restarts;
    uint64_t dropped = dev->tx_dropped;
    e1000_test_stop_sending(dev);
    static uint8_t frame[ETH_FRAME_MIN];
    memset(frame, 0xFF, 12);
    frame[12] = 0x88; frame[13] = 0xB5;             /* a local experimental type */
    for (int i = 0; i < 4; i++)
        netdev_transmit(dev, frame, sizeof frame);
    uint64_t start = timer_uptime_ms();
    uint64_t deadline = timer_deadline_ms(NETDEV_TX_TIMEOUT_MS + 3000);
    while (__atomic_load_n(&dev->restarts, __ATOMIC_ACQUIRE) == before &&
           timer_ticks() < deadline)
        thread_sleep_ms(20);
    uint64_t took = timer_uptime_ms() - start;
    KCHECK_EQ(dev->restarts, before + 1);
    KCHECK(took >= NETDEV_TX_TIMEOUT_MS - 200);     /* not before its time */
    /* What waited was dropped and counted. The driver counts the restart
     * only after the drops, so this read cannot fall between them. */
    KCHECK(__atomic_load_n(&dev->tx_dropped, __ATOMIC_RELAXED) >= dropped + 4);
    KCHECK(e1000_talks(dev));
}

/* A card without a working interrupt is polled every 10 ms while it has a
 * link, but only once a second without one: the Legion's RTL8168 (K114)
 * cost 91 wake-ups a second idle with no cable (15 December 2026). An
 * event-driven adapter (wlan0) is never looked at on a timer. */
KTEST(netdev_card_without_interrupts_is_polled_slowly_without_a_link)
{
    struct netdev *dev = kzalloc(sizeof *dev);
    KCHECK(dev != NULL);
    if (dev == NULL)
        return;
    const uint64_t now = 1000000;
    dev->has_irq = false;
    dev->link_up = false;
    KCHECK_EQ(netdev_test_adapter_deadline(dev, now), now + NETDEV_POLL_NO_IRQ_IDLE_MS);
    dev->link_up = true;
    KCHECK_EQ(netdev_test_adapter_deadline(dev, now), now + NETDEV_POLL_NO_IRQ_MS);
    dev->has_irq = true;
    KCHECK_EQ(netdev_test_adapter_deadline(dev, now), now + NETDEV_SAFETY_MS);
    dev->link_up = false;
    KCHECK_EQ(netdev_test_adapter_deadline(dev, now), now + NETDEV_SAFETY_IDLE_MS);
    dev->event_driven = true;
    KCHECK_EQ(netdev_test_adapter_deadline(dev, now), UINT64_MAX);
    kfree(dev);
}

/* ----------------------------------------------- the names (K447) -- */

/* Registers the cards `order` names (indexes into `cards`), as
 * netdev_register does, and writes the numbers they get to `out`. */
static void register_in_order(const struct netdev_place *cards, size_t count,
                              const size_t *order, size_t n, uint32_t *out)
{
    uint32_t taken[2][8];
    size_t taken_count[2] = { 0, 0 };
    for (size_t k = 0; k < n; k++) {
        const struct netdev_place *self = &cards[order[k]];
        int w = self->wireless;
        out[order[k]] = netdev_pick_number(cards, count, self, self->wireless, taken[w],
                                           taken_count[w]);
        taken[w][taken_count[w]++] = out[order[k]];
    }
}

KTEST(netdev_names_follow_the_pci_address_not_the_start_order)
{
    /* Two cables (04:00.0 and 03:00.0, listed out of order), a radio at
     * 00:14.3 between them in the bus order, and a third cable 05:00.1. */
    const struct netdev_place cards[] = {
        { 0x04, 0x00, 0, false }, { 0x00, 0x14, 3, true },
        { 0x03, 0x00, 0, false }, { 0x05, 0x00, 1, false },
    };
    const size_t forward[] = { 0, 1, 2, 3 }, backward[] = { 3, 2, 1, 0 };
    uint32_t a[4], b[4];
    register_in_order(cards, 4, forward, 4, a);
    register_in_order(cards, 4, backward, 4, b);
    /* By PCI address, in either order of the starts. */
    KCHECK_EQ(a[2], 0);                 /* 03:00.0  eth0 */
    KCHECK_EQ(a[0], 1);                 /* 04:00.0  eth1 */
    KCHECK_EQ(a[3], 2);                 /* 05:00.1  eth2 */
    KCHECK_EQ(a[1], 0);                 /* the radio: wlan0 */
    for (size_t i = 0; i < 4; i++)
        KCHECK_EQ(a[i], b[i]);
    /* 03:00.0 failed to start: 04:00.0 stays eth1, eth0 is left free. */
    const size_t without_first[] = { 3, 0 };
    uint32_t c[4] = { 99, 99, 99, 99 };
    register_in_order(cards, 4, without_first, 2, c);
    KCHECK_EQ(c[0], 1);
    KCHECK_EQ(c[3], 2);
    /* An adapter that is no claimed card: past the claimed cables. */
    uint32_t taken[] = { 1 };
    KCHECK_EQ(netdev_pick_number(cards, 4, NULL, false, taken, 1), 3);
    KCHECK_EQ(netdev_pick_number(cards, 4, NULL, true, NULL, 0), 1);
    KCHECK_EQ(netdev_pick_number(NULL, 0, NULL, false, NULL, 0), 0);
    /* Its number taken already (only a test can): the first free past. */
    uint32_t taken2[] = { 0, 3 };
    KCHECK_EQ(netdev_pick_number(cards, 4, &cards[2], false, taken2, 2), 4);

    /* QEMU's card: claimed (a cable), and its adapter is eth0. */
    size_t claimed = 0;
    for (size_t i = 0; i < pci_device_count(); i++)
        if (netdev_claims(pci_device_at(i)) == 1)
            claimed++;
    KCHECK(claimed >= 1);
    bool eth0 = false;
    for (size_t i = 0; i < netdev_count(); i++) {
        struct netdev *dev = netdev_at(i);
        if (dev != NULL && !dev->wireless && dev->number == 0 &&
            strcmp(dev->ifname, "eth0") == 0)
            eth0 = true;
    }
    KCHECK(eth0);
}

/* ------------------------------------------ a send that waits (K1070) -- */

/* A card whose send ring stays full (-EAGAIN) until `full_for` answers
 * have been given; 0 for ever. */
static volatile uint64_t full_answers, full_for;

static int full_transmit(struct netdev *dev, const void *frame, size_t length)
{
    (void)dev; (void)frame; (void)length;
    if (full_for == 0 || full_answers < full_for) {
        full_answers++;
        return -EAGAIN;
    }
    return 0;
}

struct waiting_send {
    struct netdev *dev;
    volatile int result;
    volatile bool done;
    uint64_t busy;
};

static int waiting_send_main(void *argument)
{
    struct waiting_send *w = argument;
    static uint8_t frame[64];
    w->result = netdev_transmit_waiting(w->dev, frame, sizeof frame, 300, &w->busy);
    __atomic_store_n(&w->done, true, __ATOMIC_RELEASE);
    return 0;
}

/*
 * K1070: the network benchmark's send waited for room in the ring with no
 * limit - a card that hung or was given up while the benchmark ran held
 * it (and `make bench`) for ever. netdev_transmit_waiting gives up after
 * its time limit with -ETIMEDOUT, and sends once room comes. The send
 * runs in a thread watched for 3 s, so a wait without a limit fails the
 * check instead of hanging the run.
 */
KTEST(netdev_send_waiting_for_room_gives_up_at_its_limit)
{
    static const struct netdev_ops ops = { full_transmit, fake_poll };
    static struct netdev dev;
    memset(&dev, 0, sizeof dev);
    dev.ops = &ops;
    strlcpy(dev.ifname, "full0", sizeof dev.ifname);

    /* Full for ever: -ETIMEDOUT after about 300 ms. */
    full_answers = 0;
    full_for = 0;
    static struct waiting_send w;
    memset(&w, 0, sizeof w);
    w.dev = &dev;
    uint64_t start = timer_uptime_ms();
    struct thread *t = thread_create("waiting send", waiting_send_main, &w);
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    while (!__atomic_load_n(&w.done, __ATOMIC_ACQUIRE) && timer_uptime_ms() - start < 3000)
        thread_sleep_ms(10);
    bool ended = __atomic_load_n(&w.done, __ATOMIC_ACQUIRE);
    full_for = 1;                       /* (a wait without a limit ends now) */
    thread_join(t);
    KCHECK(ended);
    KCHECK_EQ(w.result, -ETIMEDOUT);
    KCHECK(w.busy > 0);
    KCHECK(timer_uptime_ms() - start >= 290);

    /* Room after 5000 answers: sent. */
    full_answers = 0;
    full_for = 5000;
    static uint8_t frame[64];
    uint64_t busy = 0;
    KCHECK_EQ(netdev_transmit_waiting(&dev, frame, sizeof frame, 2000, &busy), 0);
    KCHECK_EQ(busy, 5000u);
}
