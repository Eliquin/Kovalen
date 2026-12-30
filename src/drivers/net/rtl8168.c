/*
 * rtl8168.c - Realtek's gigabit Ethernet chips: the RTL8111/8168 (PCI
 * Express) and the older RTL8169 (PCI). The RTL8111 is the wired port of
 * a great many laptops and mainboards - among them the Lenovo Legion 5
 * this driver was written for. (QEMU has no model of it: its
 * "-device rtl8139" is an older, different chip. So this driver has only
 * been tested in pieces - see net_test.c - and is written to give up
 * cleanly rather than guess: every wait has a time limit, and a chip that
 * reads all ones or never leaves its reset is left alone.)
 *
 * THE SAME IDEA AS THE e1000 (e1000.c), DIFFERENT DETAILS
 * Registers in memory (a BAR of 256 bytes or more). Two rings of 16-byte
 * descriptors - but instead of HEAD/TAIL registers each descriptor has an
 * OWN bit: set = it belongs to the chip. We set OWN on empty receive
 * buffers; the chip fills one, clears OWN and writes the length. To send,
 * we fill a buffer, set OWN, and knock on the TxPoll register; the chip
 * sends the frame and clears OWN. The last descriptor has EOR ("end of
 * ring") set, so the chip goes back to the first one.
 *
 *   opts1:  bit 31 OWN, 30 EOR, 29 first piece, 28 last piece,
 *           bits 0-13 the length (buffer size, or the frame received)
 *   opts2:  VLAN tags (not used)
 *   addr:   the buffer's physical address
 *
 * THE LINK is shown by the PHYstatus register. The chip's PHY negotiates
 * by itself; we only make sure it is powered up and negotiating (a
 * previous operating system may have switched it off).
 *
 * CHIP VERSIONS. Realtek made dozens of versions under the same PCI id;
 * bits of the TxConfig register (the "XID") say which. Linux's r8169
 * driver has a page of special settings for each, and loads PHY firmware
 * patches for some. We only do what all need, plus the two things the
 * newer ones (RTL8168G and later, 2012 on - the Legion's included) can't
 * receive without: the "RXDV gate" opened, and their own way of reaching
 * the PHY (through "OCP" registers).
 *
 * WHEN THE CHIP GETS STUCK (netdev.h, RECOVERING)
 *   - A SYSTEM ERROR (INT_SYSTEM_ERR: the chip saw a PCI bus error, its
 *     DMA is not to be trusted): the PCI status's error bits are cleared
 *     and the chip is reset and started again - as Linux's r8169 does
 *     (rtl8169_pcierr_interrupt, then a reset).
 *   - Frames waiting to be sent, the link up, and none sent for 2 s: the
 *     same reset.
 *   - RX FIFO overflow: frames were lost because the ring was full. Not
 *     an error of the chip (Linux resets only one old version for it):
 *     counted as dropped, and the receive ring is emptied at once.
 * At most 3 restarts in 5 minutes; then the chip is given up until the
 * next boot. The interrupt handler only remembers these causes for the
 * net thread (`causes`), which acts on them in its poll.
 */
#include "drivers/net/netdev.h"
#include "drivers/pci.h"
#include "drivers/pci_msi.h"
#include "drivers/iommu/iommu.h"
#include "drivers/driver_list.h"
#include "drivers/timer.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "mm/dma.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "mm/kheap.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

/* Registers. */
#define REG_IDR0        0x00            /* the MAC address, 6 bytes            */
#define REG_MAR0        0x08            /* multicast filter, 8 bytes           */
#define REG_TNPDS       0x20            /* transmit ring address (64-bit)      */
#define REG_CHIPCMD     0x37
#define REG_TXPOLL      0x38
#define REG_INTRMASK    0x3C            /* 16-bit                              */
#define REG_INTRSTATUS  0x3E            /* 16-bit; write 1s to clear           */
#define REG_TXCONFIG    0x40
#define REG_RXCONFIG    0x44
#define REG_CFG9346     0x50            /* unlocks the configuration registers */
#define REG_PHYAR       0x60            /* PHY access, older chips             */
#define REG_PHYSTATUS   0x6C
#define REG_GPHY_OCP    0xB8            /* PHY access, RTL8168G and later      */
#define REG_RXMAXSIZE   0xDA
#define REG_CPLUSCMD    0xE0
#define REG_INTRMITIGATE 0xE2
#define REG_RDSAR       0xE4            /* receive ring address (64-bit)       */
#define REG_MAXTXPACKET 0xEC
#define REG_MISC        0xF0

#define CMD_RESET       0x10
#define CMD_RX_ENABLE   0x08
#define CMD_TX_ENABLE   0x04
#define TXPOLL_NPQ      0x40            /* "normal priority queue: look"       */
#define CFG9346_UNLOCK  0xC0
#define CFG9346_LOCK    0x00
#define MISC_RXDV_GATED (1u << 19)

#define INT_RX_OK       0x0001
#define INT_RX_ERR      0x0002
#define INT_RX_NO_DESC  0x0010
#define INT_LINK_CHANGE 0x0020
#define INT_RX_FIFO     0x0040
#define INT_SOFTWARE    0x0100          /* set by TXPOLL_SOFTWARE: a test       */
#define INT_SYSTEM_ERR  0x8000
#define TXPOLL_SOFTWARE 0x01            /* "FSWInt": raise INT_SOFTWARE         */
#define INT_WANTED      (INT_RX_OK | INT_RX_ERR | INT_RX_NO_DESC | INT_LINK_CHANGE | \
                         INT_RX_FIFO | INT_SYSTEM_ERR)

#define RX_ACCEPT_MINE      0x02
#define RX_ACCEPT_MULTICAST 0x04
#define RX_ACCEPT_BROADCAST 0x08
#define RX_ACCEPT       (RX_ACCEPT_MINE | RX_ACCEPT_BROADCAST)

#define PHY_LINK        0x02
#define PHY_FULL_DUPLEX 0x01
#define PHY_10          0x04
#define PHY_100         0x08
#define PHY_1000        0x10

#define DESC_OWN        (1u << 31)
#define DESC_EOR        (1u << 30)
#define DESC_FIRST      (1u << 29)
#define DESC_LAST       (1u << 28)
#define RX_ERROR        (1u << 21)      /* RxRES: CRC, runt, too long, ...     */
#define DESC_LENGTH     0x3FFFu

#define RX_COUNT        64
#define TX_COUNT        32
#define BUFFER_SIZE     2048
#define RESET_TIMEOUT_MS 100

struct desc {
    uint32_t opts1, opts2;
    uint64_t address;
};
_Static_assert(sizeof(struct desc) == 16, "RTL8168 descriptors are 16 bytes");

/* The chip families, from the XID bits of TxConfig (as in Linux's r8169).
 * `generation`: 0 = RTL8169/8168B..D, 1 = 8168E/F, 2 = 8168G and later.
 * `dma64`: the family's DMA reaches above 4 GiB (K1057). Linux's r8169
 * (rtl_init_one) uses a 64-bit DMA mask only from RTL_GIGA_MAC_VER_18
 * (the 8168C/CP) on: the RTL8169 variants and the 8168B keep 32 bits, as
 * do we - a ring above 4 GiB on one of them would be written at its
 * truncated address, somewhere in the kernel's memory. */
struct family {
    uint16_t mask, xid;
    const char *name;
    uint8_t generation;
    bool dma64;
};

static const struct family families[] = {
    { 0x7cf, 0x502, "RTL8168EP", 2, true },
    { 0x7cf, 0x54a, "RTL8168FP", 2, true },
    { 0x7cf, 0x54b, "RTL8168FP", 2, true },
    { 0x7cf, 0x541, "RTL8168H/8111H", 2, true },
    { 0x7cf, 0x5c8, "RTL8168G/8111G", 2, true },
    { 0x7cf, 0x509, "RTL8168G/8111G", 2, true },
    { 0x7cf, 0x4c1, "RTL8168G/8111G", 2, true },
    { 0x7cf, 0x4c0, "RTL8168G/8111G", 2, true },
    { 0x7c8, 0x488, "RTL8168F/8411", 1, true },
    { 0x7cf, 0x481, "RTL8168F/8111F", 1, true },
    { 0x7cf, 0x480, "RTL8168F/8111F", 1, true },
    { 0x7c8, 0x2c8, "RTL8168E-VL/8111E-VL", 1, true },
    { 0x7cf, 0x2c1, "RTL8168E/8111E", 1, true },
    { 0x7c8, 0x2c0, "RTL8168E/8111E", 1, true },
    { 0x7c8, 0x280, "RTL8168D/8111D", 0, true },
    { 0x7c8, 0x3c0, "RTL8168C/8111C", 0, true },
    { 0x7c8, 0x380, "RTL8168B/8111B", 0, false },
    { 0x7c8, 0x300, "RTL8168B/8111B", 0, false },
    { 0xfc8, 0x980, "RTL8169SC/8110SC", 0, false },
    { 0xfc8, 0x180, "RTL8169SB/8110SB", 0, false },
    { 0xfc8, 0x100, "RTL8169SB/8110SB", 0, false },
    { 0xfc8, 0x040, "RTL8169SC", 0, false },
    { 0xfc8, 0x008, "RTL8169S/8110S", 0, false },
    { 0xfc8, 0x000, "RTL8169", 0, false },
};

struct rtl {
    struct netdev dev;
    volatile uint8_t *regs;
    size_t regs_size;
    const struct family *family;        /* NULL: a version we don't know       */
    uint32_t xid;
    bool dead;
    int  iommu_stop;                    /* 0, or the IOMMU's reason (atomic;
                                         * rtl_iommu_stopped)                 */
    struct desc *rx, *tx;
    uint8_t *rx_buffers, *tx_buffers;
    phys_addr_t rx_phys, tx_phys, rx_buffers_phys, tx_buffers_phys;
    const struct pci_device *pci;       /* whose DMA memory (NULL in the tests) */
    bool pcie;                          /* a PCI Express id (0x8168/0x8161)    */
    uint32_t rx_next, tx_next;
    uint32_t tx_clean;                  /* oldest frame not yet sent           */
    bool resetting;                     /* (tx_lock) the rings are being remade */
    struct spinlock tx_lock;
    uint16_t causes;                    /* (atomic) SYSERR / FIFO seen by the
                                         * interrupt, for the net thread       */
    struct netdev_tx_watch tx_watch;
    struct netdev_restarts restarts;
    int irq;
    struct pci_msi msi;                 /* MSI, if it proved itself            */
    const char *phy_note;               /* what phy_power_up did, or NULL      */
};

static inline uint8_t  r8(struct rtl *r, uint32_t reg)  { return *(volatile uint8_t *)(r->regs + reg); }
static inline uint16_t r16(struct rtl *r, uint32_t reg) { return *(volatile uint16_t *)(r->regs + reg); }
static inline uint32_t r32(struct rtl *r, uint32_t reg) { return *(volatile uint32_t *)(r->regs + reg); }
static inline void w8(struct rtl *r, uint32_t reg, uint8_t v)   { *(volatile uint8_t *)(r->regs + reg) = v; }
static inline void w16(struct rtl *r, uint32_t reg, uint16_t v) { *(volatile uint16_t *)(r->regs + reg) = v; }
static inline void w32(struct rtl *r, uint32_t reg, uint32_t v) { *(volatile uint32_t *)(r->regs + reg) = v; }

/* Exported for the tests: which family an XID belongs to (NULL: unknown). */
const char *rtl8168_family_name(uint32_t xid);
uint32_t rtl8168_link_speed(uint8_t phy_status);
uint32_t rtl8168_dma_flags(uint32_t xid, bool pcie);

static const struct family *find_family(uint32_t xid)
{
    for (size_t i = 0; i < sizeof families / sizeof families[0]; i++)
        if ((xid & families[i].mask) == families[i].xid)
            return &families[i];
    return NULL;
}

const char *rtl8168_family_name(uint32_t xid)
{
    const struct family *f = find_family(xid);
    return f != NULL ? f->name : NULL;
}

/* The DMA flags for the rings and buffers (K1057): any address only for a
 * PCI Express chip of a family known to do 64-bit DMA; DMA_32BIT for the
 * PCI chips (0x8169/0x8167: RTL8169/8110, whatever their XID says), the
 * families before the 8168C, and a version the table does not know -
 * 32-bit memory works on every one of them, 64-bit only on some. */
uint32_t rtl8168_dma_flags(uint32_t xid, bool pcie)
{
    const struct family *f = find_family(xid);
    return pcie && f != NULL && f->dma64 ? 0 : DMA_32BIT;
}

/* Unknown versions are newer than the table (it ends where Realtek's
 * 2.5-gigabit chips, with another PCI id, begin): treat them as such. */
static int generation(const struct rtl *r)
{
    return r->family != NULL ? r->family->generation : 2;
}

uint32_t rtl8168_link_speed(uint8_t phy_status)
{
    if (!(phy_status & PHY_LINK))
        return 0;
    if (phy_status & PHY_1000)
        return 1000;
    if (phy_status & PHY_100)
        return 100;
    return 10;
}

/* ------------------------------------------------------------- the PHY -- */

/* Wait (briefly, spinning) until `reg & flag` is set or clear. */
static bool wait_flag32(struct rtl *r, uint32_t reg, uint32_t flag, bool set)
{
    uint64_t deadline = timer_deadline_ms(3);
    for (;;) {
        uint32_t v = r32(r, reg);
        if (v == 0xFFFFFFFFu)
            return false;
        if (((v & flag) != 0) == set)
            return true;
        if (timer_ticks() >= deadline)
            return false;
        cpu_relax();
    }
}

/* PHY registers of page 0 (the standard ones: 0 = BMCR, 1 = BMSR, ...).
 * Older chips use PHYAR; the G family and later reach the PHY's registers
 * at OCP addresses 0xA400 + 2 * reg. Return -1 on a timeout. */
static int phy_read(struct rtl *r, uint32_t reg)
{
    if (generation(r) >= 2) {
        w32(r, REG_GPHY_OCP, (0xA400 + reg * 2) << 15);
        if (!wait_flag32(r, REG_GPHY_OCP, 1u << 31, true))
            return -1;
        return (int)(r32(r, REG_GPHY_OCP) & 0xFFFF);
    }
    w32(r, REG_PHYAR, (reg & 0x1F) << 16);
    if (!wait_flag32(r, REG_PHYAR, 1u << 31, true))
        return -1;
    return (int)(r32(r, REG_PHYAR) & 0xFFFF);
}

static bool phy_write(struct rtl *r, uint32_t reg, uint16_t value)
{
    if (generation(r) >= 2) {
        w32(r, REG_GPHY_OCP, 1u << 31 | (0xA400 + reg * 2) << 15 | value);
        return wait_flag32(r, REG_GPHY_OCP, 1u << 31, false);
    }
    w32(r, REG_PHYAR, 1u << 31 | (reg & 0x1F) << 16 | value);
    return wait_flag32(r, REG_PHYAR, 1u << 31, false);
}

#define BMCR_RESTART_AUTONEG (1u << 9)
#define BMCR_POWER_DOWN      (1u << 11)
#define BMCR_AUTONEG         (1u << 12)

/* Make sure the PHY is on and negotiating. Returns what it did, for the log. */
static const char *phy_power_up(struct rtl *r)
{
    if (generation(r) < 2 && !phy_write(r, 0x1F, 0))  /* page 0 */
        return "PHY not reachable";
    int bmcr = phy_read(r, 0);
    if (bmcr < 0)
        return "PHY not reachable";
    if (!(bmcr & BMCR_POWER_DOWN) && (bmcr & BMCR_AUTONEG))
        return NULL;
    if (!phy_write(r, 0, BMCR_AUTONEG | BMCR_RESTART_AUTONEG))
        return "PHY not reachable";
    return "PHY was switched off or fixed; now negotiating";
}

/* -------------------------------------------------------- send, receive -- */

static int rtl_transmit(struct netdev *dev, const void *frame, size_t length)
{
    struct rtl *r = dev->driver_data;
    if (r->dead || __atomic_load_n(&r->iommu_stop, __ATOMIC_ACQUIRE) != 0)
        return -EIO;
    if (!dev->link_up)
        return -ENETDOWN;
    uint64_t flags = spin_lock_irqsave(&r->tx_lock);
    if (r->resetting) {
        spin_unlock_irqrestore(&r->tx_lock, flags);
        return -EAGAIN;                         /* back in a moment */
    }
    uint32_t i = r->tx_next;
    volatile struct desc *d = &r->tx[i];
    if (d->opts1 & DESC_OWN) {
        spin_unlock_irqrestore(&r->tx_lock, flags);
        return -EAGAIN;
    }
    uint8_t *buffer = r->tx_buffers + (size_t)i * BUFFER_SIZE;
    memcpy(buffer, frame, length);
    if (length < ETH_FRAME_MIN) {               /* this chip doesn't pad */
        memset(buffer + length, 0, ETH_FRAME_MIN - length);
        length = ETH_FRAME_MIN;
    }
    d->address = r->tx_buffers_phys + (uint64_t)i * BUFFER_SIZE;
    d->opts2 = 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);    /* address before OWN */
    d->opts1 = DESC_OWN | DESC_FIRST | DESC_LAST | (i == TX_COUNT - 1 ? DESC_EOR : 0) |
               (uint32_t)length;
    r->tx_next = (i + 1) % TX_COUNT;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    w8(r, REG_TXPOLL, TXPOLL_NPQ);
    spin_unlock_irqrestore(&r->tx_lock, flags);
    return 0;
}

static void update_link(struct rtl *r)
{
    uint8_t phy = r8(r, REG_PHYSTATUS);
    if (phy == 0xFF && r32(r, REG_TXCONFIG) == 0xFFFFFFFFu) {
        if (!r->dead)
            klog_warn("%s: the network chip stopped answering", r->dev.ifname);
        r->dead = true;
        netdev_set_link(&r->dev, false, 0, false);
        return;
    }
    netdev_set_link(&r->dev, (phy & PHY_LINK) != 0, rtl8168_link_speed(phy),
                    (phy & PHY_FULL_DUPLEX) != 0);
}

static void give_rx(struct rtl *r, uint32_t i)
{
    r->rx[i].opts2 = 0;
    r->rx[i].address = r->rx_buffers_phys + (uint64_t)i * BUFFER_SIZE;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    r->rx[i].opts1 = DESC_OWN | (i == RX_COUNT - 1 ? DESC_EOR : 0) | BUFFER_SIZE;
}

/* Move tx_clean past every frame the chip has sent (OWN given back).
 * tx_lock held. Returns how many. */
static uint32_t tx_reclaim_locked(struct rtl *r)
{
    uint32_t done = 0;
    while (r->tx_clean != r->tx_next &&
           !(((volatile struct desc *)&r->tx[r->tx_clean])->opts1 & DESC_OWN)) {
        r->tx_clean = (r->tx_clean + 1) % TX_COUNT;
        done++;
    }
    return done;
}

static void rtl_restart(struct rtl *r, const char *why);

/* The causes the interrupt handler kept, or - without an interrupt - read
 * here; then what they and the send side's progress say (WHEN THE CHIP
 * GETS STUCK). False: the chip was reset or given up (nothing more now). */
static bool rtl_check(struct rtl *r)
{
    uint16_t causes = __atomic_exchange_n(&r->causes, 0, __ATOMIC_ACQ_REL);
    if (!r->dev.has_irq) {
        uint16_t status = r16(r, REG_INTRSTATUS);
        if (status != 0xFFFF && (status & (INT_SYSTEM_ERR | INT_RX_FIFO))) {
            w16(r, REG_INTRSTATUS, status & (INT_SYSTEM_ERR | INT_RX_FIFO));
            causes |= status;
        }
    }
    if (causes & INT_RX_FIFO)
        __atomic_fetch_add(&r->dev.rx_dropped, 1, __ATOMIC_RELAXED);
    if (causes & INT_SYSTEM_ERR) {
        if (r->pci != NULL) {
            /* The bus error's bits in the PCI status (write 1 to clear):
             * parity, system error, master/target aborts. */
            uint16_t pci_status = pci_read16(r->pci, 0x06);
            pci_write16(r->pci, 0x06, pci_status & 0xF900);
        }
        rtl_restart(r, "a PCI system error");
        return false;
    }
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&r->tx_lock);
    uint32_t done = tx_reclaim_locked(r);
    bool pending = r->tx_clean != r->tx_next;
    spin_unlock_irqrestore(&r->tx_lock, flags);
    if (done > 0)
        netdev_tx_progress(&r->tx_watch, now);
    if (netdev_tx_hung(&r->tx_watch, pending, r->dev.link_up, now)) {
        rtl_restart(r, "frames waiting and none sent for 2 s");
        return false;
    }
    return true;
}

static void rtl_poll(struct netdev *dev)
{
    struct rtl *r = dev->driver_data;
    if (r->dead)
        return;
    /* The IOMMU stopped its DMA (K1050): given up at once - link down,
     * no restart (bus mastering is forbidden for this boot). */
    if (__atomic_load_n(&r->iommu_stop, __ATOMIC_ACQUIRE) != 0) {
        r->dead = true;
        netdev_set_link(&r->dev, false, 0, false);
        return;
    }
    update_link(r);
    if (r->dead || !rtl_check(r) || r->dead)
        return;
    int n = 0;
    for (; n < RX_COUNT; n++) {
        uint32_t i = r->rx_next;
        uint32_t status = ((volatile struct desc *)&r->rx[i])->opts1;
        if (status & DESC_OWN)
            break;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t length = status & DESC_LENGTH;
        bool whole = (status & (DESC_FIRST | DESC_LAST)) == (DESC_FIRST | DESC_LAST);
        if ((status & RX_ERROR) || !whole || length < 4 || length > BUFFER_SIZE)
            netdev_count_rx_error(dev);
        else                                    /* the length includes the CRC */
            netdev_receive(dev, r->rx_buffers + (size_t)i * BUFFER_SIZE, length - 4);
        give_rx(r, i);
        r->rx_next = (i + 1) % RX_COUNT;
    }
    /* A full lap and more waiting: again at once, after the others. */
    if (n == RX_COUNT && !(((volatile struct desc *)&r->rx[r->rx_next])->opts1 & DESC_OWN))
        netdev_poll_again();
}

static const struct netdev_ops rtl_ops = {
    .transmit = rtl_transmit,
    .poll = rtl_poll,
};

static bool rtl_irq(void *context)
{
    struct rtl *r = context;
    uint16_t status = r16(r, REG_INTRSTATUS);
    if (status == 0xFFFF || !(status & INT_WANTED))
        return false;
    w16(r, REG_INTRSTATUS, status);             /* acknowledge */
    if (status & (INT_SYSTEM_ERR | INT_RX_FIFO))
        __atomic_fetch_or(&r->causes, status & (INT_SYSTEM_ERR | INT_RX_FIFO), __ATOMIC_RELEASE);
    __atomic_fetch_add(&r->dev.interrupts, 1, __ATOMIC_RELAXED);
    netdev_kick();
    return true;
}

/* By message: the vector is the chip's alone. */
static void rtl_msi_interrupt(void *context)
{
    struct rtl *r = context;
    uint16_t status = r16(r, REG_INTRSTATUS);
    if (status != 0xFFFF) {
        w16(r, REG_INTRSTATUS, status);         /* acknowledge: the next edge */
        if (status & (INT_SYSTEM_ERR | INT_RX_FIFO))
            __atomic_fetch_or(&r->causes, status & (INT_SYSTEM_ERR | INT_RX_FIFO),
                              __ATOMIC_RELEASE);
    }
    __atomic_fetch_add(&r->dev.interrupts, 1, __ATOMIC_RELAXED);
    netdev_kick();
}

/* The proof: the chip's own "software interrupt". */
static bool rtl_prove(void *context)
{
    struct rtl *r = context;
    w8(r, REG_TXPOLL, TXPOLL_SOFTWARE);
    return true;
}

/* MSI if the chip proves it (it has it since the RTL8168B). True: on. */
static bool rtl_msi_setup(struct rtl *r)
{
    char name[24];
    ksnprintf(name, sizeof name, "rtl8168 %02x:%02x.%u", r->pci->bus, r->pci->slot,
              r->pci->function);
    struct pci_msi_request req = {
        .name = name, .vectors = 1, .min_vectors = 1, .allow_msi = true,
        .handlers = { rtl_msi_interrupt }, .contexts = { r },
        .cpu = -1, .prove = rtl_prove, .prove_context = r,
    };
    w16(r, REG_INTRSTATUS, 0xFFFF);
    w16(r, REG_INTRMASK, INT_WANTED | INT_SOFTWARE);
    const char *why;
    int err = pci_msi_enable(&r->msi, r->pci, &req, &why);
    if (err < 0) {
        /* Did the chip raise its software interrupt at all (K114)? */
        uint16_t status = r16(r, REG_INTRSTATUS), mask = r16(r, REG_INTRMASK);
        w16(r, REG_INTRMASK, 0);
        w16(r, REG_INTRSTATUS, 0xFFFF);
        if (err != -ENODEV) {
            klog_warn("%s: no message interrupts (%s); its interrupt line as before", name,
                      why);
            klog_detail("%s: IntrStatus %04x (software interrupt %s), IntrMask %04x", name,
                        status, status & INT_SOFTWARE ? "raised" : "NOT raised", mask);
        }
        return false;
    }
    w16(r, REG_INTRMASK, INT_WANTED);
    return true;
}

/* ----------------------------------------------------------- starting -- */

static bool wait_reset(struct rtl *r)
{
    uint64_t deadline = timer_deadline_ms(RESET_TIMEOUT_MS);
    for (;;) {
        uint8_t cmd = r8(r, REG_CHIPCMD);
        if (cmd == 0xFF)
            return false;
        if (!(cmd & CMD_RESET))
            return true;
        if (timer_ticks() >= deadline)
            return false;
        thread_sleep_ms(1);
    }
}

static bool mac_valid(const uint8_t mac[6])
{
    static const uint8_t zero[6], ones[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    return memcmp(mac, zero, 6) != 0 && memcmp(mac, ones, 6) != 0 && !(mac[0] & 1);
}

static void rtl_hw_init(struct rtl *r);

/* Bring the chip up; NULL, or what went wrong. `r->regs` may be RAM in the
 * tests: this must return within its time limits whatever it reads. */
static const char *rtl_start(struct rtl *r)
{
    uint32_t txconfig = r32(r, REG_TXCONFIG);
    if (txconfig == 0xFFFFFFFFu)
        return "the chip does not answer (registers read all ones)";
    r->xid = (txconfig >> 20) & 0xFCF;
    r->family = find_family(r->xid);

    /* Quiet, then reset (the PHY keeps its settings). */
    w16(r, REG_INTRMASK, 0);
    w16(r, REG_INTRSTATUS, 0xFFFF);
    w8(r, REG_CHIPCMD, CMD_RESET);
    if (!wait_reset(r))
        return "the chip does not come out of reset";

    for (int i = 0; i < 6; i++)
        r->dev.mac[i] = r8(r, REG_IDR0 + i);
    if (!mac_valid(r->dev.mac))
        return "no valid MAC address";

    /* (The *_phys fields hold the addresses the CARD uses: mm/dma.h.)
     * Below 4 GiB unless the family is known to reach higher (K1057). */
    uint32_t dma_flags = rtl8168_dma_flags(r->xid, r->pcie);
    r->rx = dma_alloc_coherent(r->pci, PAGE_SIZE, dma_flags, &r->rx_phys);
    r->tx = dma_alloc_coherent(r->pci, PAGE_SIZE, dma_flags, &r->tx_phys);
    r->rx_buffers = dma_alloc_coherent(r->pci, RX_COUNT * BUFFER_SIZE, dma_flags,
                                       &r->rx_buffers_phys);
    r->tx_buffers = dma_alloc_coherent(r->pci, TX_COUNT * BUFFER_SIZE, dma_flags,
                                       &r->tx_buffers_phys);
    if (!r->rx || !r->tx || !r->rx_buffers || !r->tx_buffers)
        return "out of memory for the rings";
    rtl_hw_init(r);
    r->phy_note = phy_power_up(r);              /* logged by the caller */
    return NULL;
}

/* Both rings empty, the chip told where they are, receive and send on.
 * After a start, and after a reset of a stuck chip. */
static void rtl_hw_init(struct rtl *r)
{
    for (uint32_t i = 0; i < RX_COUNT; i++)
        give_rx(r, i);
    for (uint32_t i = 0; i < TX_COUNT; i++)     /* all ours, the last marked */
        r->tx[i].opts1 = i == TX_COUNT - 1 ? DESC_EOR : 0;
    r->rx_next = r->tx_next = r->tx_clean = 0;

    /* The order follows Linux's rtl_hw_start(): configuration while
     * unlocked, then switch on, then the receive and send settings. */
    w8(r, REG_CFG9346, CFG9346_UNLOCK);
    if (generation(r) >= 2)
        w32(r, REG_MISC, r32(r, REG_MISC) & ~MISC_RXDV_GATED);
    w8(r, REG_MAXTXPACKET, 0x3F);               /* (8064 >> 7): no early send */
    w16(r, REG_INTRMITIGATE, 0);
    w16(r, REG_RXMAXSIZE, ETH_FRAME_MAX + 4 + 4 + 1);   /* + CRC, + VLAN tag */
    w32(r, REG_TNPDS, (uint32_t)r->tx_phys);
    w32(r, REG_TNPDS + 4, (uint32_t)(r->tx_phys >> 32));
    w32(r, REG_RDSAR, (uint32_t)r->rx_phys);
    w32(r, REG_RDSAR + 4, (uint32_t)(r->rx_phys >> 32));
    w8(r, REG_CFG9346, CFG9346_LOCK);
    (void)r8(r, REG_CHIPCMD);                   /* make sure the writes arrived */
    w8(r, REG_CHIPCMD, CMD_RX_ENABLE | CMD_TX_ENABLE);

    /* Receive: DMA bursts unlimited; the newer chips' own bits. */
    static const uint32_t rx_base[3] = { 0xE700, 0xC700, 0xCF00 };
    w32(r, REG_RXCONFIG, rx_base[generation(r)] | RX_ACCEPT);
    w32(r, REG_MAR0, 0);
    w32(r, REG_MAR0 + 4, 0);
    /* Send: DMA bursts unlimited, the standard gap between frames (and
     * the newer chips' automatic FIFO). */
    w32(r, REG_TXCONFIG, 7u << 8 | 3u << 24 | (generation(r) >= 1 ? 1u << 7 : 0));
}

/* The chip can't be brought back: no more DMA, no interrupts, its link
 * down for good. Its rings stay allocated (it is not trusted to have
 * stopped reading them); bus mastering goes off. */
static void rtl_give_up(struct rtl *r)
{
    uint64_t flags = spin_lock_irqsave(&r->tx_lock);
    r->dead = true;
    r->resetting = false;
    spin_unlock_irqrestore(&r->tx_lock, flags);
    if (r32(r, REG_TXCONFIG) != 0xFFFFFFFFu) {
        w16(r, REG_INTRMASK, 0);
        w8(r, REG_CHIPCMD, 0);                  /* receive and send off */
    }
    if (r->pci != NULL)
        pci_stop_dma(r->pci);
    netdev_set_link(&r->dev, false, 0, false);
}

/*
 * A stuck chip (WHEN THE CHIP GETS STUCK above): reset it and make its
 * rings again, on the net thread; senders are held off with `resetting`.
 * The frames that were waiting are dropped and counted. Within the
 * restart limit, else given up.
 */
static void rtl_restart(struct rtl *r, const char *why)
{
    struct netdev *dev = &r->dev;
    if (!netdev_restart_allowed(&r->restarts, timer_uptime_ms())) {
        klog_warn("%s: %s - %u restarts within %u minutes is the limit; the chip is not used "
                  "until the next boot", dev->ifname, why, NETDEV_RESTART_MAX,
                  NETDEV_RESTART_WINDOW_MS / 60000);
        rtl_give_up(r);
        return;
    }
    klog_warn("%s: %s: resetting the chip (restart %u of %u allowed within %u minutes)",
              dev->ifname, why, r->restarts.count, NETDEV_RESTART_MAX,
              NETDEV_RESTART_WINDOW_MS / 60000);
    uint64_t flags = spin_lock_irqsave(&r->tx_lock);
    r->resetting = true;
    uint32_t dropped = (r->tx_next + TX_COUNT - r->tx_clean) % TX_COUNT;
    spin_unlock_irqrestore(&r->tx_lock, flags);

    w16(r, REG_INTRMASK, 0);
    w16(r, REG_INTRSTATUS, 0xFFFF);
    w8(r, REG_CHIPCMD, CMD_RESET);
    if (!wait_reset(r)) {
        klog_warn("%s: the chip does not come out of reset; it is not used until the next "
                  "boot", dev->ifname);
        rtl_give_up(r);
        return;
    }
    rtl_hw_init(r);
    __atomic_fetch_add(&dev->tx_dropped, dropped, __ATOMIC_RELAXED);
    __atomic_store_n(&r->causes, 0, __ATOMIC_RELEASE);
    flags = spin_lock_irqsave(&r->tx_lock);
    r->resetting = false;
    spin_unlock_irqrestore(&r->tx_lock, flags);
    /* Counted only now, once the reset is over and its dropped frames are
     * counted: a reader that sees the new count (acquire) also sees those. */
    __atomic_fetch_add(&dev->restarts, 1, __ATOMIC_RELEASE);
    netdev_tx_progress(&r->tx_watch, timer_uptime_ms());
    if (dev->has_irq) {
        w16(r, REG_INTRSTATUS, 0xFFFF);
        w16(r, REG_INTRMASK, INT_WANTED);
    }
    update_link(r);
}

/*
 * Stop the chip, then free its rings and buffers - only once its DMA is
 * known to have stopped (K1070). Writing "receive and send off" is a
 * request the chip carries out in its own time, and a frame it is
 * receiving at that moment is still written into the ring; freed memory
 * written by a card is someone else's memory corrupted (behind an IOMMU,
 * a stream of refused accesses at best). So: off, then a reset - which
 * stops both DMA engines; the chip says it is done by clearing the reset
 * bit, within RESET_TIMEOUT_MS (Linux's r8169 also ends with a reset,
 * rtl8169_cleanup) - then bus mastering off, read back. If the chip does
 * not confirm (it does not answer, never leaves its reset, or the command
 * register keeps bus mastering on), the memory is KEPT, never reused this
 * boot, and the log says so: a few pages lost beat memory a card may
 * still write. True if freed (or there was nothing to free).
 */
static bool rtl_cleanup(struct rtl *r)
{
    bool answers = r->regs != NULL && r32(r, REG_TXCONFIG) != 0xFFFFFFFFu;
    if (answers) {
        w16(r, REG_INTRMASK, 0);
        w8(r, REG_CHIPCMD, 0);                  /* receive and send off */
    }
    if (r->rx == NULL && r->tx == NULL && r->rx_buffers == NULL && r->tx_buffers == NULL)
        return true;                            /* nothing the chip could write */
    bool stopped = false;
    if (answers) {
        w8(r, REG_CHIPCMD, CMD_RESET);
        stopped = wait_reset(r);
    }
    if (r->pci != NULL) {
        pci_stop_dma(r->pci);
        stopped = stopped && !pci_bus_master(r->pci);
    }
    if (!stopped) {
        klog_warn("%s: the chip did not confirm that its DMA stopped (%s); its rings and "
                  "buffers (%u KiB) are kept, unused, until the next boot",
                  r->dev.ifname[0] != '\0' ? r->dev.ifname : "rtl8168",
                  !answers ? "it does not answer" : "it did not leave its reset, or kept "
                  "bus mastering on",
                  (unsigned)((2 * PAGE_SIZE + (RX_COUNT + TX_COUNT) * BUFFER_SIZE) / 1024));
        return false;
    }
    dma_free_coherent(r->rx, PAGE_SIZE);
    dma_free_coherent(r->tx, PAGE_SIZE);
    dma_free_coherent(r->rx_buffers, RX_COUNT * BUFFER_SIZE);
    dma_free_coherent(r->tx_buffers, TX_COUNT * BUFFER_SIZE);
    r->rx = NULL;
    r->tx = NULL;
    r->rx_buffers = r->tx_buffers = NULL;
    r->rx_phys = r->tx_phys = r->rx_buffers_phys = r->tx_buffers_phys = 0;
    return true;
}

/* The IOMMU stopped the chip's DMA (iommu.h STOPPED DEVICES): its
 * thread, no locks. Flag it and wake the net thread, whose next poll
 * gives the chip up; sends are refused from now on. */
static void rtl_iommu_stopped(const struct pci_device *pci, enum iommu_stop_reason why,
                              void *context)
{
    struct rtl *r = context;
    __atomic_store_n(&r->iommu_stop, (int)why, __ATOMIC_RELEASE);
    netdev_kick();
    iommu_report_stop(DRIVER_RTL8168, pci,
                      r->dev.ifname[0] != '\0' ? r->dev.ifname : "rtl8168", why);
}

const char *rtl8168_test_iommu_stop(void)
{
    struct rtl *r = kzalloc(sizeof *r);
    uint8_t *regs = kzalloc(0x100);
    /* A receive ring the card owns (nothing received), so that a poll
     * which missed the stop reads nothing instead of a NULL ring. */
    struct desc *rx = kzalloc(RX_COUNT * sizeof *rx);
    if (r == NULL || regs == NULL || rx == NULL) {
        kfree(r);
        kfree(regs);
        kfree(rx);
        return "no memory";
    }
    for (int i = 0; i < RX_COUNT; i++)
        rx[i].opts1 = DESC_OWN;
    r->rx = rx;
    /* Registers that are RAM saying "link up, 1000 Mbit/s, full duplex". */
    regs[REG_PHYSTATUS] = PHY_LINK | PHY_FULL_DUPLEX | 0x10;
    r->regs = regs;
    r->tx_lock = (struct spinlock)SPINLOCK_INIT("rtl8168 test");
    strlcpy(r->dev.ifname, "rtltest", sizeof r->dev.ifname);
    r->dev.ops = &rtl_ops;
    r->dev.driver_data = r;
    update_link(r);
    const char *problem = r->dev.link_up ? NULL : "the pretend link is not up";
    uint8_t frame[64] = { 0 };
    rtl_iommu_stopped(NULL, IOMMU_STOP_QUARANTINE, r);
    if (problem == NULL && rtl_transmit(&r->dev, frame, sizeof frame) != -EIO)
        problem = "a send after the stop was not refused";
    rtl_poll(&r->dev);
    if (problem == NULL && !r->dead)
        problem = "the chip was not given up";
    else if (problem == NULL && r->dev.link_up)
        problem = "the link stayed up";
    kfree(rx);
    kfree(regs);
    kfree(r);
    return problem;
}

const char *rtl8168_test_start(volatile uint8_t *regs)
{
    struct rtl r;
    memset(&r, 0, sizeof r);
    r.regs = regs;
    const char *problem = rtl_start(&r);
    rtl_cleanup(&r);
    return problem;
}

/* For the tests: a chip whose registers are RAM never leaves its reset
 * (the bit written stays): its restart must give it up, link down,
 * within the reset's time limit. */
const char *rtl8168_test_restart_gives_up(volatile uint8_t *regs)
{
    struct rtl *r = kzalloc(sizeof *r);
    if (r == NULL)
        return "no memory";
    r->regs = regs;
    r->tx_lock = (struct spinlock)SPINLOCK_INIT("rtl8168 test");
    strlcpy(r->dev.ifname, "rtltest", sizeof r->dev.ifname);
    const char *problem = NULL;
    uint64_t start = timer_uptime_ms();
    rtl_restart(r, "a test");
    if (!r->dead)
        problem = "the chip was not given up";
    else if (r->dev.link_up)
        problem = "the link stayed up";
    else if (timer_uptime_ms() - start > RESET_TIMEOUT_MS + 200)
        problem = "the restart took too long";
    else if (r->restarts.count != 1)
        problem = "the restart was not counted";
    rtl_cleanup(r);
    kfree(r);
    return problem;
}

/* For the tests (K1070): the chip, played by a thread - it clears the
 * reset bit once the driver sets it, as a chip leaving its reset does.
 * Gives up after a second (the driver's own limit is 100 ms). */
static int rtl_test_chip(void *argument)
{
    volatile uint8_t *regs = argument;
    uint64_t deadline = timer_uptime_ms() + 1000;
    while (timer_uptime_ms() < deadline) {
        uint8_t cmd = regs[REG_CHIPCMD];
        if (cmd & CMD_RESET) {
            regs[REG_CHIPCMD] = (uint8_t)(cmd & ~CMD_RESET);
            return 0;
        }
        thread_sleep_ms(1);
    }
    return -1;
}

const char *rtl8168_test_cleanup(volatile uint8_t *regs, bool chip_resets)
{
    struct rtl *r = kzalloc(sizeof *r);
    if (r == NULL)
        return "no memory";
    r->regs = regs;
    strlcpy(r->dev.ifname, "rtltest", sizeof r->dev.ifname);
    r->rx = dma_alloc_coherent(NULL, PAGE_SIZE, 0, &r->rx_phys);
    r->tx = dma_alloc_coherent(NULL, PAGE_SIZE, 0, &r->tx_phys);
    r->rx_buffers = dma_alloc_coherent(NULL, RX_COUNT * BUFFER_SIZE, 0, &r->rx_buffers_phys);
    r->tx_buffers = dma_alloc_coherent(NULL, TX_COUNT * BUFFER_SIZE, 0, &r->tx_buffers_phys);
    const char *problem = NULL;
    struct thread *chip = NULL;
    if (!r->rx || !r->tx || !r->rx_buffers || !r->tx_buffers)
        problem = "no memory for the rings";
    else if (chip_resets && (chip = thread_create("rtl test chip", rtl_test_chip,
                                                   (void *)regs)) == NULL)
        problem = "no thread to play the chip";
    if (problem == NULL) {
        bool freed = rtl_cleanup(r);
        int chip_result = chip != NULL ? thread_join(chip) : 0;
        if (chip_resets && chip_result != 0)
            problem = "the driver never asked the chip to reset";
        else if (chip_resets && !freed)
            problem = "the rings were kept though the chip left its reset";
        else if (chip_resets && r->rx != NULL)
            problem = "the rings were said freed but are still there";
        else if (!chip_resets && freed)
            problem = "the rings were freed while the chip was still in its reset";
        else if (!chip_resets && !(regs[REG_CHIPCMD] & CMD_RESET))
            problem = "the driver did not ask the chip to reset";
        else if (regs[REG_INTRMASK] != 0 || regs[REG_INTRMASK + 1] != 0)
            problem = "its interrupts were left on";
    }
    /* Kept by the driver (or never handed to it): the test owns them. */
    dma_free_coherent(r->rx, PAGE_SIZE);
    dma_free_coherent(r->tx, PAGE_SIZE);
    dma_free_coherent(r->rx_buffers, RX_COUNT * BUFFER_SIZE);
    dma_free_coherent(r->tx_buffers, TX_COUNT * BUFFER_SIZE);
    kfree(r);
    return problem;
}

/* Ours by the IDs alone (netdev.h: the names, K447); `pcie` is set for
 * the PCI Express chips. */
static bool rtl_ids(const struct pci_device *pci, bool *pcie)
{
    if (pci->vendor_id != 0x10EC)
        return false;
    switch (pci->device_id) {
    case 0x8168: case 0x8161: *pcie = true; return true;      /* RTL8111/8168 */
    case 0x8169: case 0x8167: *pcie = false; return true;     /* RTL8169, 8110 */
    default: return false;
    }
}

bool rtl8168_claims(const struct pci_device *pci)
{
    bool pcie;
    return rtl_ids(pci, &pcie);
}

int rtl8168_probe(const struct pci_device *pci)
{
    bool pcie;
    if (!rtl_ids(pci, &pcie))
        return 0;
    /* The registers: the first memory BAR (BAR 2 on the 8168, BAR 1 on
     * the 8169; BAR 0 is the same registers as I/O ports). */
    const struct pci_bar *bar = NULL;
    for (int i = 0; i < 6 && bar == NULL; i++)
        if (!pci->bars[i].is_io && pci->bars[i].address != 0 && pci->bars[i].size >= 0x100)
            bar = &pci->bars[i];
    if (bar == NULL) {
        klog_warn("Realtek network chip at %02x:%02x.%u: no register window", pci->bus,
                  pci->slot, pci->function);
        return -1;
    }
    struct rtl *r = kzalloc(sizeof *r);
    if (r == NULL)
        return -1;
    r->tx_lock = (struct spinlock)SPINLOCK_INIT("rtl8168 tx");
    r->irq = -1;
    r->pci = pci;
    r->pcie = pcie;
    r->regs_size = bar->size;
    r->regs = vmm_map_physical(bar->address, bar->size, VMM_WRITE | VMM_UNCACHED);
    if (r->regs == NULL) {
        kfree(r);
        return -1;
    }
    pci_enable(pci, true);

    const char *problem = rtl_start(r);
    struct netdev *dev = &r->dev;
    if (problem == NULL) {
        ksnprintf(dev->name, sizeof dev->name, "Realtek %s (rtl8168)",
                  pcie ? "RTL8111/8168" : "RTL8169");
        strlcpy(dev->driver, "rtl8168", sizeof dev->driver);
        ksnprintf(dev->location, sizeof dev->location, "%02x:%02x.%u", pci->bus, pci->slot,
                  pci->function);
        dev->ops = &rtl_ops;
        dev->driver_data = r;
        if (netdev_register(dev) < 0)
            problem = "too many network adapters";
        else    /* r lives for good: told at once if the IOMMU stops it (K1050) */
            (void)iommu_on_stop(pci, rtl_iommu_stopped, r);
    }
    if (problem != NULL) {
        klog_warn("Realtek network chip at %02x:%02x.%u: %s; not used", pci->bus, pci->slot,
                  pci->function, problem);
        rtl_cleanup(r);
        vmm_unmap_physical((void *)r->regs, r->regs_size);
        kfree(r);
        return -1;
    }

    if (rtl_msi_setup(r)) {
        dev->has_irq = true;
    } else if (pci->irq_line < 16 && irq_register_shared(pci->irq_line, rtl_irq, r) == 0) {
        r->irq = pci->irq_line;
        dev->has_irq = true;
        pci_intx(pci, true);            /* a handler is there now (K66) */
        w16(r, REG_INTRSTATUS, 0xFFFF);
        w16(r, REG_INTRMASK, INT_WANTED);
    }
    const uint8_t *m = dev->mac;
    klog_ok("Network: %s at %s, %s, MAC %02x:%02x:%02x:%02x:%02x:%02x", dev->name,
            dev->location, dev->ifname, m[0], m[1], m[2], m[3], m[4], m[5]);
    klog_detail("Chip %s (XID %03x)%s", r->family ? r->family->name : "version unknown",
                r->xid, r->family ? "" : ": treated as a recent one");
    if (r->phy_note != NULL)
        klog_detail("%s", r->phy_note);
    char how[80];
    if (r->msi.mode != PCI_MSI_OFF) {
        pci_msi_describe(&r->msi, how, sizeof how);
        klog_detail("Interrupts by %s", how);
    } else if (r->irq >= 0)
        klog_detail("Interrupts on IRQ %d", r->irq);
    else
        klog_detail("No interrupt line: the driver polls");
    update_link(r);
    if (!dev->link_up)
        klog_info("%s: no link yet (cable unplugged, or still negotiating)", dev->ifname);
    return 1;
}
