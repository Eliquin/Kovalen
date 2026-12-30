/*
 * e1000.c - Intel's gigabit Ethernet cards: the 8254x family ("e1000") and
 * the 82574L ("e1000e"). The 82540EM is what QEMU (and VirtualBox, and
 * VMware's "e1000" setting) emulates by default on a PC; the 82574L is
 * QEMU's default on the newer q35 machine. Both are programmed the same
 * way, in the way of the original 8254x (Intel's "PCI/PCI-X Family of
 * Gigabit Ethernet Controllers Software Developer's Manual"):
 *
 * REGISTERS sit in memory (BAR 0, 128 KiB). The ones we use:
 *   CTRL    reset the card; "set link up"
 *   STATUS  link up? speed? full duplex?
 *   ICR/IMS what happened (reading ICR clears it) / which of it interrupts
 *   RCTL    receive on/off, which frames to accept, buffer size
 *   TCTL    transmit on/off
 *   RAL/RAH the card's own MAC address (filled in from its EEPROM)
 *
 * DESCRIPTOR RINGS. For each direction, an array of 16-byte descriptors
 * in RAM, used round and round. A descriptor holds a buffer's physical
 * address, a length and a status byte. Two registers say who owns what:
 *
 *        HEAD (the card moves it)          TAIL (we move it)
 *   receive: next buffer the card fills     last buffer we gave it
 *   send:    next frame the card sends      after the last frame we queued
 *
 * When the card is done with a descriptor it sets the DD ("descriptor
 * done") bit in its status - so we never need to read HEAD: we look at
 * the status bytes in RAM. Received: DD set = a frame is in that buffer;
 * we pass it on, clear the status and give the descriptor back (TAIL).
 * Sending: we copy the frame into the next buffer, set its length and
 * "end of packet, add the CRC, report status", and move TAIL; the card
 * sends it and sets DD - from then on that slot may be used again.
 *
 * THE LINK is negotiated by the card's PHY (the part that talks to the
 * cable) by itself, once CTRL.SLU ("set link up") is set. STATUS.LU says
 * whether it is up; a change raises the LSC interrupt - and the net thread
 * also reads STATUS on every poll.
 *
 * One descriptor of each ring always stays empty: TAIL == HEAD means
 * "nothing there", so a send ring filled to the last slot would look
 * empty to the card and stop it (the frames never sent, the ring full
 * for good). The driver keeps `tx_clean`, the oldest frame not yet sent,
 * and refuses a frame that would make tail meet it.
 *
 * A STUCK CARD (netdev.h, RECOVERING): frames waiting, the link up, and
 * none sent for 2 s - the card is reset and its rings made again (what
 * was waiting is dropped and counted), at most 3 times in 5 minutes.
 *
 * RECEIVING is bounded per poll (one lap of the ring); when the lap ends
 * with frames still waiting the net thread is asked to poll again at once
 * (netdev_poll_again) rather than at the next interrupt or tick. The
 * receive tail register is written once per poll, not once per frame
 * (every register write is a trip across the bus).
 *
 * MSI (the 82574 has it): used when its test interrupt arrives; else the
 * legacy line as before (pci_msi.h). Not used: MSI-X, checksum
 * offloading, interrupt moderation, VLANs,
 * jumbo frames, the 82574L's extended descriptors and several queues.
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
#define REG_CTRL        0x0000
#define REG_STATUS      0x0008
#define REG_EECD        0x0010
#define REG_EERD        0x0014
#define REG_ICR         0x00C0
#define REG_IMS         0x00D0
#define REG_IMC         0x00D8
#define REG_ICS         0x00C8          /* interrupt cause set: a test cause    */
#define REG_RCTL        0x0100
#define REG_TCTL        0x0400
#define REG_TIPG        0x0410
#define REG_RDBAL       0x2800
#define REG_RDBAH       0x2804
#define REG_RDLEN       0x2808
#define REG_RDH         0x2810
#define REG_RDT         0x2818
#define REG_TDBAL       0x3800
#define REG_TDBAH       0x3804
#define REG_TDLEN       0x3808
#define REG_TDH         0x3810
#define REG_TDT         0x3818
#define REG_MTA         0x5200          /* 128 registers: the multicast filter */
#define REG_RAL0        0x5400
#define REG_RAH0        0x5404

#define CTRL_FD         (1u << 0)
#define CTRL_LRST       (1u << 3)
#define CTRL_ASDE       (1u << 5)       /* detect the speed by itself          */
#define CTRL_SLU        (1u << 6)       /* set link up                         */
#define CTRL_ILOS       (1u << 7)
#define CTRL_RST        (1u << 26)
#define CTRL_VME        (1u << 30)
#define CTRL_PHY_RST    (1u << 31)

#define STATUS_FD       (1u << 0)
#define STATUS_LU       (1u << 1)
#define STATUS_SPEED(s) (((s) >> 6) & 3)    /* 0: 10, 1: 100, 2 or 3: 1000    */

#define INT_TXDW        (1u << 0)
#define INT_LSC         (1u << 2)       /* link status change                  */
#define INT_RXDMT0      (1u << 4)       /* receive ring getting empty          */
#define INT_RXO         (1u << 6)       /* receive overrun                     */
#define INT_RXT0        (1u << 7)       /* a frame was received                */
#define INT_WANTED      (INT_LSC | INT_RXDMT0 | INT_RXO | INT_RXT0)

#define RCTL_EN         (1u << 1)
#define RCTL_BAM        (1u << 15)      /* accept broadcast frames             */
#define RCTL_BSIZE_2048 (0u << 16)
#define RCTL_SECRC      (1u << 26)      /* strip the CRC                       */

#define TCTL_EN         (1u << 1)
#define TCTL_PSP        (1u << 3)       /* pad short frames                    */
#define TCTL_CT         (0x10u << 4)    /* collision threshold (half duplex)   */
#define TCTL_COLD       (0x40u << 12)   /* collision distance                  */

#define TX_CMD_EOP      0x01            /* end of packet                       */
#define TX_CMD_IFCS     0x02            /* insert the CRC                      */
#define TX_CMD_RS       0x08            /* report status (set DD)              */
#define DESC_DD         0x01            /* descriptor done                     */
#define RX_EOP          0x02

#define RX_COUNT        64
#define TX_COUNT        32
#define BUFFER_SIZE     2048
#define RESET_TIMEOUT_MS 100

struct rx_desc {
    uint64_t address;
    uint16_t length;
    uint16_t checksum;
    uint8_t  status, errors;
    uint16_t special;
};

struct tx_desc {
    uint64_t address;
    uint16_t length;
    uint8_t  cso, cmd, status, css;
    uint16_t special;
};
_Static_assert(sizeof(struct rx_desc) == 16 && sizeof(struct tx_desc) == 16,
               "e1000 descriptors are 16 bytes");

struct model {
    uint16_t device_id;
    const char *chip;
    bool e1000e;                        /* 82574: the newer EEPROM interface   */
};

static const struct model models[] = {
    { 0x100E, "82540EM", false },       /* QEMU's -device e1000, VirtualBox, VMware */
    { 0x100F, "82545EM", false },       /* VMware's e1000 on 64-bit guests     */
    { 0x1011, "82545EM", false },       /* (fiber)                             */
    { 0x100C, "82544GC", false },
    { 0x1026, "82545GM", false },
    { 0x10D3, "82574L",  true },        /* QEMU's -device e1000e (q35 default) */
    { 0x10F6, "82574L",  true },
};

struct e1000 {
    struct netdev dev;
    const struct pci_device *pci;
    volatile uint8_t *regs;
    size_t regs_size;
    bool e1000e;
    bool dead;                          /* the card stopped answering          */
    int  iommu_stop;                    /* 0, or the IOMMU's reason (atomic;
                                         * e1000_iommu_stopped)               */
    struct rx_desc *rx;
    struct tx_desc *tx;
    uint8_t *rx_buffers, *tx_buffers;
    phys_addr_t rx_phys, tx_phys, rx_buffers_phys, tx_buffers_phys;
    uint32_t rx_next;                   /* next descriptor to look at          */
    uint32_t tx_tail;                   /* next free descriptor                */
    uint32_t tx_clean;                  /* oldest frame not yet sent           */
    bool resetting;                     /* (tx_lock) the rings are being remade */
    struct spinlock tx_lock;
    struct netdev_tx_watch tx_watch;    /* (net thread) the watchdog          */
    struct netdev_restarts restarts;
    bool test_restart;                  /* e1000_test_restart asks the poll    */
    int irq;
    struct pci_msi msi;                 /* MSI, if it proved itself            */
};

static inline uint32_t rd(struct e1000 *e, uint32_t reg)
{
    return *(volatile uint32_t *)(e->regs + reg);
}

static inline void wr(struct e1000 *e, uint32_t reg, uint32_t value)
{
    *(volatile uint32_t *)(e->regs + reg) = value;
}

/* ----------------------------------------------------------- the EEPROM -- */

/*
 * Read one 16-bit word of the EEPROM, which holds the MAC address (words
 * 0-2). Two layouts of the EERD register exist: the 8254x's ("start" bit
 * 0, "done" bit 4, address from bit 8) and the 82574's (done bit 1,
 * address from bit 2). Only needed if the card didn't load the address
 * into RAL/RAH by itself, as it normally does after a reset.
 */
static bool eeprom_read(struct e1000 *e, uint32_t word, uint16_t *out)
{
    uint32_t done = e->e1000e ? 1u << 1 : 1u << 4;
    uint32_t shift = e->e1000e ? 2 : 8;
    wr(e, REG_EERD, 1u | word << shift);
    uint64_t deadline = timer_deadline_ms(10);
    for (;;) {
        uint32_t value = rd(e, REG_EERD);
        if (value != 0xFFFFFFFFu && (value & done)) {
            *out = (uint16_t)(value >> 16);
            return true;
        }
        if (value == 0xFFFFFFFFu || timer_ticks() >= deadline)
            return false;
        cpu_relax();
    }
}

static bool mac_valid(const uint8_t mac[6])
{
    static const uint8_t zero[6], ones[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    return memcmp(mac, zero, 6) != 0 && memcmp(mac, ones, 6) != 0 && !(mac[0] & 1);
}

static bool read_mac(struct e1000 *e)
{
    uint32_t ral = rd(e, REG_RAL0), rah = rd(e, REG_RAH0);
    uint8_t *mac = e->dev.mac;
    for (int i = 0; i < 4; i++)
        mac[i] = (uint8_t)(ral >> (8 * i));
    mac[4] = (uint8_t)rah;
    mac[5] = (uint8_t)(rah >> 8);
    if ((rah & (1u << 31)) && mac_valid(mac))
        return true;
    for (uint32_t word = 0; word < 3; word++) {
        uint16_t value;
        if (!eeprom_read(e, word, &value))
            return false;
        mac[2 * word] = (uint8_t)value;
        mac[2 * word + 1] = (uint8_t)(value >> 8);
    }
    if (!mac_valid(mac))
        return false;
    /* Tell the receive filter our address (AV: "address valid"). */
    wr(e, REG_RAL0, (uint32_t)mac[0] | (uint32_t)mac[1] << 8 | (uint32_t)mac[2] << 16 |
                    (uint32_t)mac[3] << 24);
    wr(e, REG_RAH0, (uint32_t)mac[4] | (uint32_t)mac[5] << 8 | 1u << 31);
    return true;
}

/* -------------------------------------------------------- send, receive -- */

/* Move tx_clean past every frame the card has sent. tx_lock held.
 * Returns how many it passed. */
static uint32_t tx_reclaim_locked(struct e1000 *e)
{
    uint32_t done = 0;
    while (e->tx_clean != e->tx_tail &&
           (((volatile struct tx_desc *)&e->tx[e->tx_clean])->status & DESC_DD)) {
        e->tx_clean = (e->tx_clean + 1) % TX_COUNT;
        done++;
    }
    return done;
}

static int e1000_transmit(struct netdev *dev, const void *frame, size_t length)
{
    struct e1000 *e = dev->driver_data;
    if (e->dead || __atomic_load_n(&e->iommu_stop, __ATOMIC_ACQUIRE) != 0)
        return -EIO;
    if (!dev->link_up)
        return -ENETDOWN;
    uint64_t flags = spin_lock_irqsave(&e->tx_lock);
    if (e->resetting) {
        spin_unlock_irqrestore(&e->tx_lock, flags);
        return -EAGAIN;                         /* back in a moment */
    }
    tx_reclaim_locked(e);
    uint32_t i = e->tx_tail;
    if ((i + 1) % TX_COUNT == e->tx_clean) {
        spin_unlock_irqrestore(&e->tx_lock, flags);
        return -EAGAIN;                         /* all slots still being sent */
    }
    volatile struct tx_desc *d = &e->tx[i];
    uint8_t *buffer = e->tx_buffers + (size_t)i * BUFFER_SIZE;
    memcpy(buffer, frame, length);
    if (length < ETH_FRAME_MIN) {
        memset(buffer + length, 0, ETH_FRAME_MIN - length);
        length = ETH_FRAME_MIN;
    }
    d->address = e->tx_buffers_phys + (uint64_t)i * BUFFER_SIZE;
    d->length = (uint16_t)length;
    d->cso = 0;
    d->css = 0;
    d->special = 0;
    d->cmd = TX_CMD_EOP | TX_CMD_IFCS | TX_CMD_RS;
    d->status = 0;
    e->tx_tail = (i + 1) % TX_COUNT;
    /* The descriptor must be complete in RAM before the card hears of it. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    wr(e, REG_TDT, e->tx_tail);
    spin_unlock_irqrestore(&e->tx_lock, flags);
    return 0;
}

static void update_link(struct e1000 *e)
{
    uint32_t status = rd(e, REG_STATUS);
    if (status == 0xFFFFFFFFu) {
        if (!e->dead)
            klog_warn("%s: the network card stopped answering", e->dev.ifname);
        e->dead = true;
        netdev_set_link(&e->dev, false, 0, false);
        return;
    }
    static const uint32_t speeds[4] = { 10, 100, 1000, 1000 };
    netdev_set_link(&e->dev, (status & STATUS_LU) != 0, speeds[STATUS_SPEED(status)],
                    (status & STATUS_FD) != 0);
}

static void e1000_restart(struct e1000 *e, const char *why);

/* The send side's health (A STUCK CARD above): what was sent since the
 * last look, and whether frames wait with none sent for too long. */
static bool tx_check(struct e1000 *e)
{
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&e->tx_lock);
    uint32_t done = tx_reclaim_locked(e);
    bool pending = e->tx_clean != e->tx_tail;
    spin_unlock_irqrestore(&e->tx_lock, flags);
    if (done > 0)
        netdev_tx_progress(&e->tx_watch, now);
    if (__atomic_exchange_n(&e->test_restart, false, __ATOMIC_ACQ_REL)) {
        e1000_restart(e, "asked to by a test");
        return false;
    }
    if (netdev_tx_hung(&e->tx_watch, pending, e->dev.link_up, now)) {
        e1000_restart(e, "frames waiting and none sent for 2 s");
        return false;
    }
    return true;
}

static void e1000_poll(struct netdev *dev)
{
    struct e1000 *e = dev->driver_data;
    if (e->dead)
        return;
    /* The IOMMU stopped its DMA (K1050): given up at once - link down,
     * no restart (bus mastering is forbidden for this boot). */
    if (__atomic_load_n(&e->iommu_stop, __ATOMIC_ACQUIRE) != 0) {
        e->dead = true;
        netdev_set_link(&e->dev, false, 0, false);
        return;
    }
    update_link(e);
    if (e->dead || !tx_check(e) || e->dead)
        return;
    /* At most one lap of the ring per poll, so a flood can't keep the
     * thread here forever; then the other adapters, and this one again
     * at once if frames still wait. */
    uint32_t last = RX_COUNT;                   /* none given back yet */
    int n = 0;
    for (; n < RX_COUNT; n++) {
        uint32_t i = e->rx_next;
        volatile struct rx_desc *d = &e->rx[i];
        uint8_t status = d->status;
        if (!(status & DESC_DD))
            break;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);    /* status before the data */
        uint16_t length = d->length;
        if (d->errors != 0 || !(status & RX_EOP) || length > BUFFER_SIZE)
            netdev_count_rx_error(dev);         /* bad CRC, or a frame in pieces */
        else
            netdev_receive(dev, e->rx_buffers + (size_t)i * BUFFER_SIZE, length);
        d->status = 0;
        d->errors = 0;
        e->rx_next = (i + 1) % RX_COUNT;
        last = i;
    }
    if (last != RX_COUNT) {
        /* Give the buffers back, all at once: the card owns everything up
         * to (not including) the last one taken. */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        wr(e, REG_RDT, last);
    }
    if (n == RX_COUNT && (((volatile struct rx_desc *)&e->rx[e->rx_next])->status & DESC_DD))
        netdev_poll_again();
}

static const struct netdev_ops e1000_ops = {
    .transmit = e1000_transmit,
    .poll = e1000_poll,
};

/* The interrupt: reading ICR tells what happened AND quietens the card.
 * The net thread does the rest. */
static bool e1000_irq(void *context)
{
    struct e1000 *e = context;
    uint32_t cause = rd(e, REG_ICR);
    if (cause == 0 || cause == 0xFFFFFFFFu || !(cause & INT_WANTED))
        return false;                           /* not us (a shared line) */
    __atomic_fetch_add(&e->dev.interrupts, 1, __ATOMIC_RELAXED);
    netdev_kick();
    return true;
}

/* By message: the vector is the card's alone, so whatever it says counts. */
static void e1000_msi_interrupt(void *context)
{
    struct e1000 *e = context;
    (void)rd(e, REG_ICR);
    __atomic_fetch_add(&e->dev.interrupts, 1, __ATOMIC_RELAXED);
    netdev_kick();
}

/* The proof: a "link changed" cause set by hand. */
static bool e1000_prove(void *context)
{
    struct e1000 *e = context;
    wr(e, REG_ICS, INT_LSC);
    return true;
}

/* MSI if the card has it and it proves itself. True: on. */
static bool e1000_msi_setup(struct e1000 *e)
{
    char name[24];
    ksnprintf(name, sizeof name, "e1000 %02x:%02x.%u", e->pci->bus, e->pci->slot,
              e->pci->function);
    struct pci_msi_request r = {
        .name = name, .vectors = 1, .min_vectors = 1, .allow_msi = true,
        .handlers = { e1000_msi_interrupt }, .contexts = { e },
        .cpu = -1, .prove = e1000_prove, .prove_context = e,
    };
    (void)rd(e, REG_ICR);
    wr(e, REG_IMS, INT_WANTED);
    const char *why;
    int err = pci_msi_enable(&e->msi, e->pci, &r, &why);
    if (err < 0) {
        wr(e, REG_IMC, 0xFFFFFFFFu);
        (void)rd(e, REG_ICR);
        if (err != -ENODEV)
            klog_warn("%s: no message interrupts (%s); its interrupt line as before", name,
                      why);
        return false;
    }
    return true;
}

/* ----------------------------------------------------------- starting -- */

/*
 * Reset the card: link, MAC address, no multicast. `e->regs` may be a
 * fake page of RAM in the tests: whatever the "card" does, this returns
 * within the time limits. Returns NULL, or what went wrong.
 */
static const char *e1000_reset_hw(struct e1000 *e)
{
    if (rd(e, REG_STATUS) == 0xFFFFFFFFu)
        return "the card does not answer (registers read all ones)";
    /* No interrupts during the reset; then the reset itself. Intel: wait
     * at least a microsecond before touching the card again. */
    wr(e, REG_IMC, 0xFFFFFFFFu);
    wr(e, REG_CTRL, rd(e, REG_CTRL) | CTRL_RST);
    thread_sleep_ms(2);
    if (!netdev_wait_reg32(e->regs + REG_CTRL, CTRL_RST, 0, RESET_TIMEOUT_MS))
        return "the card does not come out of reset";
    wr(e, REG_IMC, 0xFFFFFFFFu);
    (void)rd(e, REG_ICR);

    /* Link: let the PHY negotiate the speed by itself. */
    uint32_t ctrl = rd(e, REG_CTRL);
    ctrl |= CTRL_SLU | CTRL_ASDE;
    ctrl &= ~(CTRL_LRST | CTRL_PHY_RST | CTRL_ILOS | CTRL_VME);
    wr(e, REG_CTRL, ctrl);

    if (!read_mac(e))
        return "no valid MAC address (EEPROM unreadable)";
    for (int i = 0; i < 128; i++)
        wr(e, REG_MTA + 4 * i, 0);              /* no multicast */
    return NULL;
}

/* Both rings empty and the card told where they are; receive and send on.
 * After a start, or after a reset of a stuck card. */
static void e1000_rings_init(struct e1000 *e)
{
    /* Receive: every buffer to the card (HEAD 0, TAIL at the last one -
     * one slot always stays empty, so "full" and "empty" differ). */
    for (uint32_t i = 0; i < RX_COUNT; i++) {
        e->rx[i].address = e->rx_buffers_phys + (uint64_t)i * BUFFER_SIZE;
        e->rx[i].status = 0;
        e->rx[i].errors = 0;
    }
    wr(e, REG_RDBAL, (uint32_t)e->rx_phys);
    wr(e, REG_RDBAH, (uint32_t)(e->rx_phys >> 32));
    wr(e, REG_RDLEN, RX_COUNT * sizeof(struct rx_desc));
    wr(e, REG_RDH, 0);
    wr(e, REG_RDT, RX_COUNT - 1);
    e->rx_next = 0;
    wr(e, REG_RCTL, RCTL_EN | RCTL_BAM | RCTL_BSIZE_2048 | RCTL_SECRC);

    /* Send: every slot free (DD set, as if already sent). */
    for (uint32_t i = 0; i < TX_COUNT; i++)
        e->tx[i].status = DESC_DD;
    wr(e, REG_TDBAL, (uint32_t)e->tx_phys);
    wr(e, REG_TDBAH, (uint32_t)(e->tx_phys >> 32));
    wr(e, REG_TDLEN, TX_COUNT * sizeof(struct tx_desc));
    wr(e, REG_TDH, 0);
    wr(e, REG_TDT, 0);
    e->tx_tail = e->tx_clean = 0;
    wr(e, REG_TIPG, 0x0060200A);                /* Intel's gaps between frames */
    wr(e, REG_TCTL, TCTL_EN | TCTL_PSP | TCTL_CT | TCTL_COLD);
}

/* Reset the card and bring it up; NULL, or what went wrong (see
 * e1000_reset_hw about the time limits). */
static const char *e1000_start(struct e1000 *e)
{
    const char *problem = e1000_reset_hw(e);
    if (problem != NULL)
        return problem;
    /* DMA memory: the two rings (one page each) and their buffers. */
    /* (The *_phys fields hold the addresses the CARD uses: mm/dma.h.) */
    e->rx = dma_alloc_coherent(e->pci, PAGE_SIZE, 0, &e->rx_phys);
    e->tx = dma_alloc_coherent(e->pci, PAGE_SIZE, 0, &e->tx_phys);
    e->rx_buffers = dma_alloc_coherent(e->pci, RX_COUNT * BUFFER_SIZE, 0,
                                       &e->rx_buffers_phys);
    e->tx_buffers = dma_alloc_coherent(e->pci, TX_COUNT * BUFFER_SIZE, 0,
                                       &e->tx_buffers_phys);
    if (!e->rx || !e->tx || !e->rx_buffers || !e->tx_buffers)
        return "out of memory for the rings";
    e1000_rings_init(e);
    return NULL;
}

/* The card can't be brought back: no more DMA, no more interrupts, its
 * link down for good. Its rings stay allocated (the card is not trusted to
 * have stopped reading them); bus mastering goes off. Net thread. */
static void e1000_give_up(struct e1000 *e)
{
    uint64_t flags = spin_lock_irqsave(&e->tx_lock);
    e->dead = true;
    e->resetting = false;
    spin_unlock_irqrestore(&e->tx_lock, flags);
    if (rd(e, REG_STATUS) != 0xFFFFFFFFu) {
        wr(e, REG_IMC, 0xFFFFFFFFu);
        wr(e, REG_RCTL, 0);
        wr(e, REG_TCTL, 0);
    }
    if (e->pci != NULL)
        pci_stop_dma(e->pci);
    netdev_set_link(&e->dev, false, 0, false);
}

/*
 * A stuck card (A STUCK CARD above): reset it and make its rings again,
 * on the net thread (the poll is the only other user of the receive ring;
 * senders are held off with `resetting`). The frames that were waiting
 * are dropped and counted. Within the restart limit, else given up.
 */
static void e1000_restart(struct e1000 *e, const char *why)
{
    struct netdev *dev = &e->dev;
    if (!netdev_restart_allowed(&e->restarts, timer_uptime_ms())) {
        klog_warn("%s: %s - %u restarts within %u minutes is the limit; the card is not used "
                  "until the next boot", dev->ifname, why, NETDEV_RESTART_MAX,
                  NETDEV_RESTART_WINDOW_MS / 60000);
        e1000_give_up(e);
        return;
    }
    klog_warn("%s: %s: resetting the card (restart %u of %u allowed within %u minutes)",
              dev->ifname, why, e->restarts.count, NETDEV_RESTART_MAX,
              NETDEV_RESTART_WINDOW_MS / 60000);
    uint64_t flags = spin_lock_irqsave(&e->tx_lock);
    e->resetting = true;
    uint32_t dropped = (e->tx_tail + TX_COUNT - e->tx_clean) % TX_COUNT;
    spin_unlock_irqrestore(&e->tx_lock, flags);

    const char *problem = e1000_reset_hw(e);
    if (problem != NULL) {
        klog_warn("%s: %s after a reset; the card is not used until the next boot",
                  dev->ifname, problem);
        e1000_give_up(e);
        return;
    }
    e1000_rings_init(e);
    __atomic_fetch_add(&dev->tx_dropped, dropped, __ATOMIC_RELAXED);
    flags = spin_lock_irqsave(&e->tx_lock);
    e->resetting = false;
    spin_unlock_irqrestore(&e->tx_lock, flags);
    /* Counted only now, once the reset is over and its dropped frames are
     * counted: a reader that sees the new count (acquire) also sees those. */
    __atomic_fetch_add(&dev->restarts, 1, __ATOMIC_RELEASE);
    netdev_tx_progress(&e->tx_watch, timer_uptime_ms());
    if (dev->has_irq) {
        (void)rd(e, REG_ICR);
        wr(e, REG_IMS, INT_WANTED);
    }
    update_link(e);
}

/* Give the memory back after a failed start (the card is reset first, so
 * it no longer reads or writes it). */
static void e1000_cleanup(struct e1000 *e)
{
    if (e->regs != NULL && rd(e, REG_STATUS) != 0xFFFFFFFFu) {
        wr(e, REG_IMC, 0xFFFFFFFFu);
        wr(e, REG_RCTL, 0);
        wr(e, REG_TCTL, 0);
    }
    dma_free_coherent(e->rx, PAGE_SIZE);
    dma_free_coherent(e->tx, PAGE_SIZE);
    dma_free_coherent(e->rx_buffers, RX_COUNT * BUFFER_SIZE);
    dma_free_coherent(e->tx_buffers, TX_COUNT * BUFFER_SIZE);
    e->rx = NULL;
    e->tx = NULL;
    e->rx_buffers = e->tx_buffers = NULL;
    e->rx_phys = e->tx_phys = e->rx_buffers_phys = e->tx_buffers_phys = 0;
}

int e1000_test_restart(struct netdev *dev, const char *why)
{
    if (dev->ops != &e1000_ops)
        return -ENODEV;
    struct e1000 *e = dev->driver_data;
    (void)why;
    memset(&e->restarts, 0, sizeof e->restarts);    /* tests repeat: a fresh allowance */
    uint32_t before = __atomic_load_n(&dev->restarts, __ATOMIC_ACQUIRE);
    __atomic_store_n(&e->test_restart, true, __ATOMIC_RELEASE);
    netdev_kick();                              /* done by its poll (net thread) */
    uint64_t deadline = timer_deadline_ms(2000);
    while (__atomic_load_n(&dev->restarts, __ATOMIC_ACQUIRE) == before && !e->dead &&
           timer_ticks() < deadline)
        thread_sleep_ms(1);
    return e->dead ? -EIO : __atomic_load_n(&dev->restarts, __ATOMIC_ACQUIRE) != before
                            ? 0 : -ETIMEDOUT;
}

void e1000_test_stop_sending(struct netdev *dev)
{
    if (dev->ops != &e1000_ops)
        return;
    struct e1000 *e = dev->driver_data;
    memset(&e->restarts, 0, sizeof e->restarts);    /* tests repeat: a fresh allowance */
    wr(e, REG_TCTL, 0);
}

/* The IOMMU stopped the card's DMA (iommu.h STOPPED DEVICES): its
 * thread, no locks. Flag it and wake the net thread, whose next poll
 * gives the card up; sends are refused from now on. */
static void e1000_iommu_stopped(const struct pci_device *pci, enum iommu_stop_reason why,
                                void *context)
{
    struct e1000 *e = context;
    __atomic_store_n(&e->iommu_stop, (int)why, __ATOMIC_RELEASE);
    netdev_kick();
    iommu_report_stop(DRIVER_E1000, pci,
                      e->dev.ifname[0] != '\0' ? e->dev.ifname : "e1000", why);
}

const char *e1000_test_iommu_stop(void)
{
    struct e1000 *e = kzalloc(sizeof *e);
    if (e == NULL)
        return "no memory";
    /* Registers that are RAM saying "link up, 1000 Mbit/s". Nothing
     * else is touched: the card is given up before. */
    uint8_t *regs = kzalloc(0x20000);
    /* An empty receive ring (no descriptor done), so that a poll which
     * missed the stop reads nothing instead of a NULL ring. */
    struct rx_desc *rx = kzalloc(RX_COUNT * sizeof *rx);
    if (regs == NULL || rx == NULL) {
        kfree(regs);
        kfree(rx);
        kfree(e);
        return "no memory";
    }
    *(volatile uint32_t *)(regs + REG_STATUS) = STATUS_LU | 2u << 6 | STATUS_FD;
    e->regs = regs;
    e->rx = rx;
    e->tx_lock = (struct spinlock)SPINLOCK_INIT("e1000 test");
    strlcpy(e->dev.ifname, "e1000test", sizeof e->dev.ifname);
    e->dev.ops = &e1000_ops;
    e->dev.driver_data = e;
    update_link(e);
    const char *problem = NULL;
    uint8_t frame[64] = { 0 };
    if (!e->dev.link_up)
        problem = "the pretend link is not up";
    e1000_iommu_stopped(NULL, IOMMU_STOP_QUARANTINE, e);
    if (problem == NULL && e1000_transmit(&e->dev, frame, sizeof frame) != -EIO)
        problem = "a send after the stop was not refused";
    e1000_poll(&e->dev);
    if (problem == NULL && !e->dead)
        problem = "the card was not given up";
    else if (problem == NULL && e->dev.link_up)
        problem = "the link stayed up";
    kfree(rx);
    kfree(regs);
    kfree(e);
    return problem;
}

/* For the tests: start a "card" whose registers are `regs` (RAM). */
const char *e1000_test_start(volatile uint8_t *regs, bool e1000e)
{
    struct e1000 e;
    memset(&e, 0, sizeof e);
    e.regs = regs;
    e.e1000e = e1000e;
    const char *problem = e1000_start(&e);
    e1000_cleanup(&e);
    return problem;
}

/* The model for `pci`'s IDs, or NULL: not one of ours. */
static const struct model *model_for(const struct pci_device *pci)
{
    if (pci->vendor_id != 0x8086)
        return NULL;
    for (size_t i = 0; i < sizeof models / sizeof models[0]; i++)
        if (models[i].device_id == pci->device_id)
            return &models[i];
    return NULL;
}

/* Ours by the IDs alone (netdev.h: the names, K447). */
bool e1000_claims(const struct pci_device *pci)
{
    return model_for(pci) != NULL;
}

int e1000_probe(const struct pci_device *pci)
{
    const struct model *model = model_for(pci);
    if (model == NULL)
        return 0;

    const struct pci_bar *bar = &pci->bars[0];
    if (bar->is_io || bar->address == 0 || bar->size < 0x10000) {
        klog_warn("Intel %s at %02x:%02x.%u: no usable register window (BAR 0)",
                  model->chip, pci->bus, pci->slot, pci->function);
        return -1;
    }
    struct e1000 *e = kzalloc(sizeof *e);
    if (e == NULL)
        return -1;
    e->pci = pci;
    e->e1000e = model->e1000e;
    e->tx_lock = (struct spinlock)SPINLOCK_INIT("e1000 tx");
    e->irq = -1;
    e->regs_size = bar->size;
    e->regs = vmm_map_physical(bar->address, bar->size, VMM_WRITE | VMM_UNCACHED);
    if (e->regs == NULL) {
        kfree(e);
        return -1;
    }
    pci_enable(pci, true);

    const char *problem = e1000_start(e);
    if (problem != NULL) {
        klog_warn("Intel %s at %02x:%02x.%u: %s; not used", model->chip, pci->bus, pci->slot,
                  pci->function, problem);
        e1000_cleanup(e);
        vmm_unmap_physical((void *)e->regs, e->regs_size);
        kfree(e);
        return -1;
    }

    struct netdev *dev = &e->dev;
    ksnprintf(dev->name, sizeof dev->name, "Intel %s (%s)", model->chip,
              model->e1000e ? "e1000e" : "e1000");
    strlcpy(dev->driver, model->e1000e ? "e1000e" : "e1000", sizeof dev->driver);
    ksnprintf(dev->location, sizeof dev->location, "%02x:%02x.%u", pci->bus, pci->slot,
              pci->function);
    dev->ops = &e1000_ops;
    dev->driver_data = e;
    if (netdev_register(dev) < 0) {
        klog_warn("%s: more than %d network adapters; not used", dev->name, NET_ADAPTERS_MAX);
        e1000_cleanup(e);
        vmm_unmap_physical((void *)e->regs, e->regs_size);
        kfree(e);
        return -1;
    }
    /* Registered: e lives for good. Told at once if the IOMMU stops the
     * card (K1050; -ENODEV: no IOMMU guards it). */
    (void)iommu_on_stop(pci, e1000_iommu_stopped, e);

    /* Interrupts: by message, else the legacy line, shared - and polling
     * in any case. */
    if (e1000_msi_setup(e)) {
        dev->has_irq = true;
    } else if (pci->irq_line < 16 && irq_register_shared(pci->irq_line, e1000_irq, e) == 0) {
        e->irq = pci->irq_line;
        dev->has_irq = true;
        pci_intx(pci, true);            /* a handler is there now (K66) */
        wr(e, REG_IMS, INT_WANTED);
    }
    const uint8_t *m = dev->mac;
    klog_ok("Network: %s at %s, %s, MAC %02x:%02x:%02x:%02x:%02x:%02x", dev->name,
            dev->location, dev->ifname, m[0], m[1], m[2], m[3], m[4], m[5]);
    char how[80];
    if (e->msi.mode != PCI_MSI_OFF) {
        pci_msi_describe(&e->msi, how, sizeof how);
        klog_detail("Interrupts by %s; %d receive and %d send buffers", how, RX_COUNT,
                    TX_COUNT);
    } else if (e->irq >= 0)
        klog_detail("Interrupts on IRQ %d; %d receive and %d send buffers", e->irq,
                    RX_COUNT, TX_COUNT);
    else
        klog_detail("No interrupt line: the driver polls; %d receive and %d send buffers",
                    RX_COUNT, TX_COUNT);
    update_link(e);
    if (!dev->link_up)
        klog_info("%s: no link yet (cable unplugged, or still negotiating)", dev->ifname);
    return 1;
}
