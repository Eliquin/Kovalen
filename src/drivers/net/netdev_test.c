/*
 * netdev_test.c - the network card drivers, without the network.
 *
 * QEMU has no RTL8168, so the Realtek driver is tested in its parts: the
 * chip table, the link bits, and - for every driver - what happens when
 * the "card" is a page of plain RAM: a chip that reads all ones (gone from
 * the bus) or never leaves its reset. The start must give up within its
 * time limits, and give back all the memory it took.
 */
#include "test/ktest.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

const char *rtl8168_family_name(uint32_t xid);
uint32_t rtl8168_link_speed(uint8_t phy_status);

static uint64_t free_pages(void)
{
    struct pmm_stats s;
    pmm_get_stats(&s);
    return s.free_pages;
}

#define FAKE_SIZE 0x6000                /* past the last register we touch */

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
    struct netdev dev;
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
