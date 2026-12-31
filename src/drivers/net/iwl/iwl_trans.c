/*
 * iwl_trans.c - the transport of the Intel Wi-Fi driver: everything
 * between the CPU and the card's firmware. See iwl.h for the picture.
 *
 * BRINGING THE CARD UP (iwl_trans_wake, then iwl_trans_start_fw)
 *  1. "prepare": set NIC_READY in HW_IF_CONFIG and see it stick - the
 *     driver, not the BIOS or a previous OS, now owns the card. If it
 *     doesn't stick, ask the card to wake up (PREPARE) and try again.
 *  2. Clear the "persistence" bit a previous OS may have left, reset the
 *     device (SW_RESET), let the integrated MAC power-gate once (Intel's
 *     sequence for 22000 CNVi parts) and reset again.
 *  3. APM ("advanced power management") init: a few chicken bits, then
 *     INIT_DONE, and wait for the MAC clock to be ready.
 *  4. Read who the card is: CSR_HW_REV (MAC), CSR_HW_RF_ID (radio), and
 *     through the peripheral registers the CNVi/CRF ids for the log.
 *  5. Build the "context info" in RAM: where the RX queue is, where the
 *     command queue is, and where each piece of the firmware image is
 *     (each copied into its own DMA block). Write its address to
 *     CSR_CTXT_INFO_BA and tell the card's boot ROM to go
 *     (UREG_CPU_INIT_RUN = 1). The ROM copies the firmware in itself.
 *  6. The firmware starts, sets up the RX DMA, raises ALIVE in CSR_INT:
 *     now the driver hands it the RX buffers (the free index) and the
 *     ALIVE notification arrives with the firmware's version and the
 *     addresses of its error logs.
 * Every wait has a time limit; a register reading all ones means the card
 * fell off the bus (or never answered) and stops everything at once.
 *
 * THE QUEUES
 *   RX: one queue. A table of "free" descriptors (le64: page address |
 *   buffer id) the driver fills, a table of "used" descriptors (le32:
 *   buffer id) the card fills, and a status word where the card writes
 *   how far it got. A buffer can hold several packets, each 64-byte
 *   aligned: le32 length+flags, a 4-byte header (command, group,
 *   sequence), the data.
 *   TX: "TFD" rings, 256-byte descriptors each listing up to 25 pieces
 *   ("TBs") of DMA memory. Queue 0 carries host commands; two more carry
 *   management and data frames once connected. The card is told how far
 *   the driver has filled a ring through HBUS_TARG_WRPTR.
 *
 * THE FIRMWARE IS NOT TRUSTED WITH OUR BOOKKEEPING
 * What the card writes into RAM - an answer's sequence number, the id of
 * a used RX buffer - only ever SELECTS among things the driver itself
 * knows to be valid. An answer must name a command slot that is in
 * flight (between the queue's read and write pointers): only then does
 * the read pointer move. A used RX buffer must be one the card owns (a
 * bitmap, set when the card is told of a free descriptor and cleared when
 * the buffer comes back): a buffer returned twice, or never given, would
 * otherwise be read while the card fills it again. Anything else is a
 * firmware error: the device is restarted (iwl_restart_device), as after
 * a crash. So is a host command that gets no answer in its time: the
 * slot would otherwise stay "in flight" for ever and fill the queue.
 *
 * INTERRUPTS
 * The card has one MSI vector (in "MSI mode", UREG_CHICK_MSI_ENABLE; not
 * MSI-X, whose causes go through a separate table). It sends a message
 * when a cause in CSR_INT is set and also set in CSR_INT_MASK. The
 * handler (iwl_interrupt) only clears the mask - the card stays quiet -
 * and kicks the wifi thread. The thread's poll (op_poll in iwl_mvm.c)
 * reads and acknowledges CSR_INT and the DMA causes (iwl_irq_ack) BEFORE
 * it looks at the RX queue, so a frame that lands meanwhile sets its
 * cause again, and arms the mask once it is done (iwl_irq_rearm); a
 * cause that came in between kicks the thread once more there, so none
 * waits for the safety poll. As Linux's iwlwifi does for its non-MSI-X
 * interrupts (pcie/rx.c, iwl_pcie_isr and iwl_pcie_irq_handler).
 * pci_msi_enable cannot make this card interrupt on demand, so the proof
 * is the firmware's own ALIVE: it must arrive as a message, or the card
 * goes back to being polled.
 *
 * Every cause that is read is acknowledged, in CSR_INT and in
 * CSR_FH_INT_STATUS (the RX causes include the high-priority one, bit 30:
 * K1330 - left set, it raised CSR_INT_FH_RX again at once, and the
 * Legion's AX201 sent 113,000-165,000 messages a second for hours with
 * the radio on; Linux acknowledges the same bits, iwl_pcie_irq_handler).
 *
 * THE STORM GUARD (K1330)
 * A cause that never clears turns the loop above into a storm: message,
 * mask off, a round with nothing to do, mask on, message again. So no
 * unknown cause can burn a CPU, iwl_irq_rearm counts EMPTY rounds - no
 * RX buffer taken, no ALIVE or radio switch handled - that still had a
 * reason to run (a message came since the last re-arm, or a wanted cause
 * is pending at the re-arm, with or without a message). A real interrupt
 * brings work: a frame, a command's answer, a notification. An empty
 * round is also a race: a frame that lands between the ack and the RX
 * read is taken by that round but leaves its cause set, so the next
 * round finds nothing - up to one empty round per working round, and
 * the high-priority RX cause bypasses coalescing, so in a download that
 * can be thousands a second. So only an empty round that FOLLOWS an
 * empty round counts; two in a row need a cause with nothing behind it.
 * IWL_STORM_EMPTY_ROUNDS (2000) counted in one window (fixed, not
 * sliding: cleared IWL_STORM_WINDOW_MS after its first round) is far
 * below a storm (the Legion's ran at 50-80 times it) and costs a few
 * tens of ms of one CPU before it trips. The margin is measured, not
 * assumed: the peak count of a window goes to hw.empty_rounds_peak, and
 * the wifi thread's once-a-minute line in `wifi log` shows it.
 * On a trip the mask stays off, the raw CSR_INT, CSR_INT_MASK (as the
 * round found it, before its own write: 0 means the handler had cleared
 * it) and CSR_FH_INT_STATUS are logged (WARN the first time, so the log
 * names the cause), hw.interrupts goes false - the wifi thread polls as
 * for a card without MSI, and Wi-Fi keeps working - and interrupts are
 * tried again after a back-off: 10 s, doubled at each trip up to 10
 * minutes, back to 10 s when the last trip is an hour or more ago (an
 * hour counted from that trip, the back-off spent polled included).
 * Should messages go on with the mask off (IWL_STORM_MASKED_MESSAGES
 * while polled: a storm the mask does not gate), the message interrupt
 * itself is switched off at the PCI device, logged with the count, and
 * switched on again at the retry, with the same back-off.
 */
#include "drivers/net/iwl/iwl.h"
#include "drivers/net/netdev.h"
#include "drivers/pci.h"
#include "drivers/pci_msi.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/dma.h"
#include "mm/memory.h"
#include "net/wifi/wifi_log.h"
#include "net/wifi/ieee80211.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"

/* ---------------------------------------------------- register access -- */

uint32_t iwl_read32(struct iwl *d, uint32_t reg)
{
    if (reg + 4 > d->regs_size)
        return 0xFFFFFFFFu;
    return *(volatile uint32_t *)(d->regs + reg);
}

void iwl_write32(struct iwl *d, uint32_t reg, uint32_t value)
{
    if (reg + 4 > d->regs_size)
        return;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);    /* RAM before the doorbell */
    *(volatile uint32_t *)(d->regs + reg) = value;
}

static void iwl_write8(struct iwl *d, uint32_t reg, uint8_t value)
{
    if (reg + 1 > d->regs_size)
        return;
    *(volatile uint8_t *)(d->regs + reg) = value;
}

void iwl_set_bits(struct iwl *d, uint32_t reg, uint32_t bits)
{
    iwl_write32(d, reg, iwl_read32(d, reg) | bits);
}

void iwl_clear_bits(struct iwl *d, uint32_t reg, uint32_t bits)
{
    iwl_write32(d, reg, iwl_read32(d, reg) & ~bits);
}

/* A short pause: every read crosses PCIe and takes about a microsecond;
 * read a harmless register twice per microsecond asked for. */
static void short_delay(struct iwl *d, unsigned us)
{
    for (unsigned i = 0; i < 2 * us; i++)
        (void)iwl_read32(d, CSR_HW_REV);
}

/* Wait for (reg & mask) == value. A few quick looks first, then 1 ms
 * sleeps up to the limit (rounded up to whole milliseconds). False on a
 * timeout or when the card reads all ones (gone). */
bool iwl_poll(struct iwl *d, uint32_t reg, uint32_t mask, uint32_t value, uint32_t timeout_us)
{
    for (int i = 0; i < 20; i++) {
        uint32_t v = iwl_read32(d, reg);
        if (v == 0xFFFFFFFFu)
            return false;
        if ((v & mask) == value)
            return true;
        short_delay(d, 5);
    }
    uint32_t ms = timeout_us / 1000 + 1;
    return netdev_wait_reg32(d->regs + reg, mask, value, ms);
}

bool iwl_grab_nic(struct iwl *d)
{
    iwl_set_bits(d, CSR_GP_CNTRL, GP_CNTRL_MAC_ACCESS_REQ);
    if (iwl_poll(d, CSR_GP_CNTRL, GP_CNTRL_MAC_CLOCK_READY | GP_CNTRL_GOING_TO_SLEEP,
                 GP_CNTRL_MAC_CLOCK_READY, 15000))
        return true;
    iwl_clear_bits(d, CSR_GP_CNTRL, GP_CNTRL_MAC_ACCESS_REQ);
    wifi_trace("iwl: no access to the card's inner registers (GP_CNTRL %08x)",
               iwl_read32(d, CSR_GP_CNTRL));
    return false;
}

void iwl_release_nic(struct iwl *d)
{
    iwl_clear_bits(d, CSR_GP_CNTRL, GP_CNTRL_MAC_ACCESS_REQ);
}

uint32_t iwl_read_prph(struct iwl *d, uint32_t addr)
{
    iwl_write32(d, HBUS_TARG_PRPH_RADDR, (addr & 0x000FFFFF) | (3u << 24));
    return iwl_read32(d, HBUS_TARG_PRPH_RDAT);
}

void iwl_write_prph(struct iwl *d, uint32_t addr, uint32_t value)
{
    iwl_write32(d, HBUS_TARG_PRPH_WADDR, (addr & 0x000FFFFF) | (3u << 24));
    iwl_write32(d, HBUS_TARG_PRPH_WDAT, value);
}

/* ------------------------------------------------------------- DMA -- */

/*
 * Every block the card may read or write. Physically contiguous pages
 * from the DMA allocator (mm/dma.h: with an IOMMU, mapped for this card
 * alone, and dma->phys is the address the CARD uses), zeroed, never
 * crossing a 4 GiB line (the card's DMA engines can't handle a piece that
 * does), recorded so that iwl_dma_check() can vouch for any address
 * before it goes into a descriptor.
 */
bool iwl_dma_alloc(struct iwl *d, struct iwl_dma *dma, size_t bytes, const char *what)
{
    memset(dma, 0, sizeof *dma);
    size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages == 0)
        pages = 1;
    size_t slot = IWL_DMA_RECORDS;
    for (size_t i = 0; i < IWL_DMA_RECORDS; i++)
        if (d->dma_records[i].size == 0) {
            slot = i;
            break;
        }
    if (slot == IWL_DMA_RECORDS) {
        wifi_log(KLOG_FAIL, "iwl: too many DMA blocks (for %s)", what);
        return false;
    }
    phys_addr_t phys;
    void *virt = dma_alloc_coherent(d->pci, pages * PAGE_SIZE, 0, &phys);
    if (virt == NULL) {
        wifi_log(KLOG_FAIL, "iwl: no %zu contiguous pages of memory for %s", pages, what);
        return false;
    }
    uint64_t last = phys + pages * PAGE_SIZE - 1;
    if ((phys >> 32) != (last >> 32)) {
        /* Rare (only a block straddling 4 GiB): try once more, keeping the
         * bad block meanwhile so it isn't handed out again. */
        phys_addr_t again_phys;
        void *again = dma_alloc_coherent(d->pci, pages * PAGE_SIZE, 0, &again_phys);
        dma_free_coherent(virt, pages * PAGE_SIZE);
        virt = again;
        phys = again_phys;
        last = phys + pages * PAGE_SIZE - 1;
        if (virt == NULL || (phys >> 32) != (last >> 32)) {
            dma_free_coherent(virt, pages * PAGE_SIZE);
            wifi_log(KLOG_FAIL, "iwl: memory for %s crosses a 4 GiB line", what);
            return false;
        }
    }
    dma->phys = phys;
    dma->virt = virt;
    dma->size = pages * PAGE_SIZE;
    memset(dma->virt, 0, dma->size);
    d->dma_records[slot] = *dma;
    d->dma_pages += pages;
    return true;
}

void iwl_dma_free(struct iwl *d, struct iwl_dma *dma)
{
    if (dma->size == 0)
        return;
    for (size_t i = 0; i < IWL_DMA_RECORDS; i++)
        if (d->dma_records[i].size != 0 && d->dma_records[i].phys == dma->phys) {
            memset(&d->dma_records[i], 0, sizeof d->dma_records[i]);
            break;
        }
    dma_free_coherent(dma->virt, dma->size);
    d->dma_pages -= dma->size / PAGE_SIZE;
    memset(dma, 0, sizeof *dma);
}

bool iwl_dma_check(const struct iwl *d, phys_addr_t phys, size_t length)
{
    if (length == 0)
        return false;
    for (size_t i = 0; i < IWL_DMA_RECORDS; i++) {
        const struct iwl_dma *r = &d->dma_records[i];
        if (r->size != 0 && phys >= r->phys && length <= r->size &&
            phys - r->phys <= r->size - length)
            return true;
    }
    return false;
}

/* An address for the card - or 0 if it isn't ours (then nothing is sent:
 * the caller fails, and the log says why). */
static uint64_t card_addr(struct iwl *d, phys_addr_t phys, size_t length, const char *what)
{
    if (iwl_dma_check(d, phys, length))
        return phys;
    wifi_log(KLOG_FAIL, "iwl: BUG: %s at %#lx (%zu bytes) is not driver DMA memory; refused",
             what, (unsigned long)phys, length);
    return 0;
}

/* ------------------------------------------------------- waking up -- */

static bool card_gone(struct iwl *d)
{
    return iwl_read32(d, CSR_HW_REV) == 0xFFFFFFFFu;
}

/* Step 1: take ownership of the card. */
static int prepare_card(struct iwl *d)
{
    iwl_set_bits(d, CSR_HW_IF_CONFIG, HW_IF_CONFIG_NIC_READY);
    if (iwl_poll(d, CSR_HW_IF_CONFIG, HW_IF_CONFIG_NIC_READY, HW_IF_CONFIG_NIC_READY, 50)) {
        iwl_set_bits(d, CSR_MBOX_SET, MBOX_OS_ALIVE);
        return 0;
    }
    if (card_gone(d))
        return -ENODEV;
    wifi_trace("iwl: card not ready yet, waking it (HW_IF_CONFIG %08x)",
               iwl_read32(d, CSR_HW_IF_CONFIG));
    iwl_set_bits(d, CSR_DBG_LINK_PWR_MGMT, LINK_PWR_MGMT_DISABLED);
    for (int attempt = 0; attempt < 10; attempt++) {
        iwl_set_bits(d, CSR_HW_IF_CONFIG, HW_IF_CONFIG_PREPARE);
        for (int t = 0; t < 15; t++) {      /* up to 150 ms each */
            iwl_set_bits(d, CSR_HW_IF_CONFIG, HW_IF_CONFIG_NIC_READY);
            if (iwl_poll(d, CSR_HW_IF_CONFIG, HW_IF_CONFIG_NIC_READY,
                         HW_IF_CONFIG_NIC_READY, 50)) {
                iwl_set_bits(d, CSR_MBOX_SET, MBOX_OS_ALIVE);
                wifi_trace("iwl: card ready after %d wake-up(s)", attempt + 1);
                return 0;
            }
            if (card_gone(d))
                return -ENODEV;
            thread_sleep_ms(10);
        }
    }
    return -ETIMEDOUT;
}

static int sw_reset(struct iwl *d)
{
    iwl_set_bits(d, CSR_RESET, CSR_RESET_SW_RESET);
    thread_sleep_ms(6);
    return prepare_card(d);
}

/* Step 3: power management init and wait for the MAC clock. */
static int apm_init(struct iwl *d)
{
    iwl_set_bits(d, CSR_GIO_CHICKEN_BITS, GIO_CHICKEN_L1A_NO_L0S_RX);
    iwl_set_bits(d, CSR_DBG_HPET_MEM, 0xFFFF0000);
    iwl_set_bits(d, CSR_HW_IF_CONFIG, HW_IF_CONFIG_HAP_WAKE);
    iwl_set_bits(d, CSR_GIO, CSR_GIO_L0S_DISABLED);
    iwl_set_bits(d, CSR_GP_CNTRL, GP_CNTRL_INIT_DONE);
    if (!iwl_poll(d, CSR_GP_CNTRL, GP_CNTRL_MAC_CLOCK_READY, GP_CNTRL_MAC_CLOCK_READY, 25000))
        return card_gone(d) ? -ENODEV : -ETIMEDOUT;
    return 0;
}

static void clear_persistence(struct iwl *d)
{
    if (!iwl_grab_nic(d))
        return;
    uint32_t hpm = iwl_read_prph(d, PRPH_HPM_DEBUG);
    if (hpm != 0xFFFFFFFFu && hpm != 0xa5a5a5a2u && (hpm & HPM_PERSISTENCE_BIT)) {
        uint32_t wprot = iwl_read_prph(d, PRPH_WPROT_22000);
        if (wprot & WPROT_WFPM_ACCESS)
            wifi_log(KLOG_WARN, "iwl: the persistence bit is set and write-protected");
        else
            iwl_write_prph(d, PRPH_HPM_DEBUG, hpm & ~HPM_PERSISTENCE_BIT);
        wifi_trace("iwl: cleared the persistence bit (HPM_DEBUG %08x)", hpm);
    }
    iwl_release_nic(d);
}

static void force_power_gating(struct iwl *d)
{
    if (apm_init(d) < 0 || !iwl_grab_nic(d))
        return;
    uint32_t v = iwl_read_prph(d, PRPH_HPM_HIPM_GEN_CFG);
    iwl_write_prph(d, PRPH_HPM_HIPM_GEN_CFG, v | HIPM_FORCE_ACTIVE);
    short_delay(d, 20);
    v = iwl_read_prph(d, PRPH_HPM_HIPM_GEN_CFG);
    iwl_write_prph(d, PRPH_HPM_HIPM_GEN_CFG, v | HIPM_PG_EN | HIPM_SLP_EN);
    short_delay(d, 20);
    v = iwl_read_prph(d, PRPH_HPM_HIPM_GEN_CFG);
    iwl_write_prph(d, PRPH_HPM_HIPM_GEN_CFG, v & ~HIPM_FORCE_ACTIVE);
    iwl_release_nic(d);
}

static const char *wake_problem(int err)
{
    return err == -ENODEV ? "the card does not answer (registers read all ones)"
                          : "the card did not wake up (timeout)";
}

int iwl_trans_wake(struct iwl *d, char *why, size_t why_size)
{
    int err = prepare_card(d);
    if (err < 0) {
        ksnprintf(why, why_size, "%s", wake_problem(err));
        return err;
    }
    wifi_trace("iwl: NIC ready (HW_IF_CONFIG %08x)", iwl_read32(d, CSR_HW_IF_CONFIG));
    clear_persistence(d);
    if ((err = sw_reset(d)) < 0) {
        ksnprintf(why, why_size, "%s after the reset", wake_problem(err));
        return err;
    }
    force_power_gating(d);
    if ((err = sw_reset(d)) < 0) {
        ksnprintf(why, why_size, "%s after power gating", wake_problem(err));
        return err;
    }
    if ((err = apm_init(d)) < 0) {
        ksnprintf(why, why_size, "the MAC clock did not start (GP_CNTRL %08x)",
                  iwl_read32(d, CSR_GP_CNTRL));
        return err;
    }
    wifi_trace("iwl: APM up, MAC clock ready (GP_CNTRL %08x)", iwl_read32(d, CSR_GP_CNTRL));
    return 0;
}

/* Step 4: who is it? (After iwl_trans_wake.) */
void iwl_trans_identify(struct iwl *d)
{
    d->hw_rev = iwl_read32(d, CSR_HW_REV);
    if (iwl_grab_nic(d)) {
        uint32_t v = iwl_read_prph(d, PRPH_WFPM_CTRL);
        iwl_write_prph(d, PRPH_WFPM_CTRL, v | WFPM_AUX_IF_MAC_OWNER);
        d->crf_id = iwl_read_prph(d, PRPH_SD_REG_VER);
        d->cnv_id = iwl_read_prph(d, PRPH_CNVI_AUX_MISC_CHIP);
        uint32_t otp = iwl_read_prph(d, PRPH_WFPM_OTP_CFG1);
        uint32_t mbox = iwl_read_prph(d, PRPH_CNVI_MBOX_C);
        iwl_release_nic(d);
        wifi_log(KLOG_INFO, "iwl: CNVi %08x, CRF %08x, OTP %08x, radio mailbox %08x", d->cnv_id,
                 d->crf_id, otp, mbox);
    }
    d->rf_id = iwl_read32(d, CSR_HW_RF_ID);
    wifi_log(KLOG_INFO, "iwl: MAC %s (CSR_HW_REV %08x, step %c), radio %s (CSR_HW_RF_ID %08x)",
             iwl_mac_type_name(d->hw_rev), d->hw_rev, 'A' + (d->hw_rev & 0xF),
             iwl_rf_type_name(d->rf_id), d->rf_id);
}

/* -------------------------------------------------------- the queues -- */

int iwl_txq_alloc(struct iwl *d, struct iwl_txq *q, unsigned slots, const char *what)
{
    memset(q, 0, sizeof *q);
    q->slots = slots;
    if (!iwl_dma_alloc(d, &q->tfds, (size_t)slots * IWL_TFD_SIZE, what) ||
        !iwl_dma_alloc(d, &q->bc, 1024, what) ||
        !iwl_dma_alloc(d, &q->buffers, (size_t)slots * IWL_SLOT_BUFFER, what)) {
        iwl_txq_free(d, q);
        return -ENOMEM;
    }
    q->used = true;
    return 0;
}

void iwl_txq_free(struct iwl *d, struct iwl_txq *q)
{
    iwl_dma_free(d, &q->tfds);
    iwl_dma_free(d, &q->bc);
    iwl_dma_free(d, &q->buffers);
    q->used = false;
}

static unsigned txq_in_use(const struct iwl_txq *q)
{
    return (q->write - q->read) & (IWL_TFD_QUEUE_MAX - 1);
}

bool iwl_txq_in_flight(const struct iwl_txq *q, unsigned idx)
{
    const unsigned wrap = IWL_TFD_QUEUE_MAX - 1;
    return ((idx - q->read) & wrap) < ((q->write - q->read) & wrap);
}

/* (iwl.h.) The firmware's ssn is a slot index (mod `slots`); in use are
 * at most slots - 2, so its distance from `read` is unique, and it must
 * be at most what is in use - `ssn == write`: all done. Behind `read` it
 * is stale if that slot was given back and not reused since: at most
 * `freed` back, and never into the slots past `write` still free. */
enum iwl_reclaim iwl_txq_reclaim(struct iwl_txq *q, unsigned ssn, uint64_t now_ms)
{
    unsigned mask = q->slots - 1;
    unsigned distance = ((ssn & mask) - (q->read & mask)) & mask;
    unsigned in_use = txq_in_use(q);
    if (distance > in_use) {
        unsigned behind = q->slots - distance;          /* 1 .. slots - in_use - 1 */
        unsigned given_back = q->slots - 1 - in_use;    /* slots not in [read, write] */
        if (q->freed < given_back)
            given_back = q->freed;
        return behind <= given_back ? IWL_RECLAIM_STALE : IWL_RECLAIM_BAD;
    }
    if (distance > 0) {
        q->read = (q->read + distance) & (IWL_TFD_QUEUE_MAX - 1);
        q->freed = q->freed + distance > q->slots ? q->slots : q->freed + distance;
        q->progress_ms = now_ms;
    }
    return IWL_RECLAIM_DONE;
}

bool iwl_tx_watchdog(struct iwl *d, uint64_t now_ms)
{
    if (d->dead || !d->alive)
        return false;
    struct iwl_txq *queues[2] = { &d->mgmtq, &d->dataq };
    for (unsigned i = 0; i < 2; i++) {
        struct iwl_txq *q = queues[i];
        if (!q->used || q->read == q->write || now_ms < q->progress_ms ||
            now_ms - q->progress_ms < IWL_TX_STALL_MS)
            continue;
        /* Linux's iwl_txq_stuck_timer does the same after its wd_timeout
         * (2.5 s): no TX response, no crash, a queue that never drains. */
        char what[112];
        ksnprintf(what, sizeof what, "TX queue %u made no progress for %lu ms with %u frame(s) "
                  "waiting (the firmware stopped answering)", q->id,
                  (unsigned long)(now_ms - q->progress_ms), txq_in_use(q));
        d->tx_stalls++;
        iwl_trans_firmware_fault(d, what);
        return true;
    }
    return false;
}

/*
 * A TFD: le16 number of TBs, then 25 x {le16 length, le64 address},
 * packed, then 4 bytes of padding - 256 bytes.
 */
void iwl_build_tfd(uint8_t *tfd, const phys_addr_t *addr, const uint16_t *len, unsigned n)
{
    memset(tfd, 0, IWL_TFD_SIZE);
    if (n > IWL_TFD_MAX_TBS)
        n = IWL_TFD_MAX_TBS;
    le16_put(tfd, (uint16_t)n);
    for (unsigned i = 0; i < n; i++) {
        le16_put(tfd + 2 + 10 * i, len[i]);
        le64_put(tfd + 4 + 10 * i, addr[i]);
    }
}

/* The byte count table entry for a frame: its length in dwords, and how
 * many 64-byte chunks of the TFD the card must fetch, minus one. */
uint16_t iwl_bc_entry(size_t length, unsigned num_tbs)
{
    unsigned filled = 2 + 10 * num_tbs;
    unsigned chunks = (filled + 63) / 64 - 1;
    return (uint16_t)(((length + 3) / 4) | (chunks << 12));
}

/* Fill the TFD at the ring's write position and move the write pointer.
 * The pieces must be in q->buffers. */
static int txq_push(struct iwl *d, struct iwl_txq *q, const phys_addr_t *addr,
                    const uint16_t *len, unsigned n, size_t byte_count)
{
    unsigned idx = q->write & (q->slots - 1);
    for (unsigned i = 0; i < n; i++)
        if (len[i] == 0 || card_addr(d, addr[i], len[i], "a TX piece") == 0)
            return -EFAULT;
    uint8_t *tfd = (uint8_t *)q->tfds.virt + (size_t)idx * IWL_TFD_SIZE;
    iwl_build_tfd(tfd, addr, len, n);
    if (byte_count > 0)
        le16_put((uint8_t *)q->bc.virt + 2 * idx, iwl_bc_entry(byte_count, n));
    if (q->read == q->write)
        q->progress_ms = timer_uptime_ms();     /* the oldest waiting frame (K1058) */
    q->write = (q->write + 1) & (IWL_TFD_QUEUE_MAX - 1);
    iwl_write32(d, HBUS_TARG_WRPTR, q->write | (q->id << 16));
    return 0;
}

/* -------------------------------------------------------- RX -- */

unsigned iwl_rx_walk(const uint8_t *buffer, size_t size,
                     void (*fn)(void *ctx, const uint8_t *pkt, size_t length), void *ctx)
{
    unsigned count = 0;
    size_t offset = 0;
    while (offset + 8 <= size) {
        const uint8_t *pkt = buffer + offset;
        uint32_t len_n_flags = le32_get(pkt);
        if (len_n_flags == 0x55550000u || len_n_flags == 0)
            break;                          /* "nothing more here" */
        size_t length = (len_n_flags & 0x3FFF) + 4;     /* + the length word */
        if (length < 8 || length > size - offset)
            break;                          /* doesn't make sense: stop */
        fn(ctx, pkt, length);
        count++;
        offset += (length + 63) & ~(size_t)63;
    }
    return count;
}

static void rx_one(void *ctx, const uint8_t *pkt, size_t length)
{
    struct iwl *d = ctx;
    if (d->dead)
        return;                 /* a firmware error was seen: the rest is not trusted */
    uint16_t seq = le16_get(pkt + 6);
    uint8_t cmd = pkt[4], group = pkt[5];
    size_t payload = length - 8;
    if (!(seq & 0x8000)) {
        /* An answer to something we sent: frees its slot - if that slot
         * is one we are waiting on (THE FIRMWARE IS NOT TRUSTED above). */
        unsigned queue = (seq >> 8) & 0x1F;
        if (queue == IWL_CMD_QUEUE && d->cmdq.used) {
            unsigned idx = seq & 0xFF;
            if (!iwl_txq_in_flight(&d->cmdq, idx)) {
                char what[112];
                ksnprintf(what, sizeof what, "answer %02x.%02x for command slot %u, which is "
                          "not in flight (read %u, write %u)", group, cmd, idx, d->cmdq.read,
                          d->cmdq.write);
                iwl_trans_firmware_fault(d, what);
                return;
            }
            d->cmdq.read = (idx + 1) & (IWL_TFD_QUEUE_MAX - 1);
            if (d->waiting && seq == d->wait_seq) {
                size_t n = payload < IWL_RESP_MAX ? payload : IWL_RESP_MAX;
                memcpy(d->answer, pkt + 8, n);
                d->answer_len = n;
                d->got_answer = true;
                d->waiting = false;
                return;
            }
        }
    }
    if (d->wait_notif != 0 && d->wait_notif == ((uint16_t)group << 8 | cmd)) {
        size_t n = payload < IWL_RESP_MAX ? payload : IWL_RESP_MAX;
        memcpy(d->notif, pkt + 8, n);
        d->notif_len = n;
        d->got_notif = true;
        d->wait_notif = 0;
    }
    iwl_rx_packet(d, pkt, length);
}

void iwl_rx_buffer(struct iwl *d, const uint8_t *buffer, size_t size)
{
    iwl_rx_walk(buffer, size, rx_one, d);
}

static bool rx_owned(const struct iwl *d, unsigned b)
{
    return (d->rx_owned[b / 64] >> (b % 64)) & 1;
}

static void rx_set_owned(struct iwl *d, unsigned b, bool owned)
{
    if (owned)
        d->rx_owned[b / 64] |= 1ull << (b % 64);
    else
        d->rx_owned[b / 64] &= ~(1ull << (b % 64));
}

/* Tell the card how far the free list is filled - in steps of 8, which
 * is how the hardware takes the index - and note the buffers it owns
 * from now on. */
static void rx_publish(struct iwl *d)
{
    const unsigned mask = IWL_RX_BUFFERS - 1;
    unsigned target = d->rx_write & ~7u;
    for (unsigned i = d->rx_visible; i != target; i = (i + 1) & mask)
        rx_set_owned(d, d->rx_free_id[i] - 1u, true);
    d->rx_visible = target;
    iwl_write32(d, RFH_Q0_FRBDCB_WIDX_TRG, target);
}

unsigned iwl_rx_poll(struct iwl *d)
{
    unsigned taken = 0;
    if (d->rx_status.size == 0 || d->dead)
        return 0;
    const unsigned mask = IWL_RX_BUFFERS - 1;
    volatile uint16_t *status = d->rx_status.virt;
    uint32_t *used = d->rx_used.virt;
    uint64_t *free_bd = d->rx_free.virt;
    unsigned closed = (*status & 0xFFF) & mask;
    bool moved = false;
    for (unsigned n = 0; n < IWL_RX_BUFFERS && d->rx_read != closed; n++) {
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t vid = ((volatile uint32_t *)used)[d->rx_read] & 0xFFF;
        if (vid == 0 || vid > IWL_RX_BUFFERS || !rx_owned(d, vid - 1)) {
            char what[96];
            ksnprintf(what, sizeof what, "used RX descriptor %u names buffer %u, which the "
                      "card does not own", d->rx_read, vid);
            iwl_trans_firmware_fault(d, what);
            return taken;       /* nothing more is read: the restart rebuilds it all */
        }
        unsigned b = vid - 1;
        rx_set_owned(d, b, false);
        const uint8_t *buf = (const uint8_t *)d->rx_buffers.virt + (size_t)b * IWL_RX_BUFFER_SIZE;
        iwl_rx_buffer(d, buf, IWL_RX_BUFFER_SIZE);
        /* Back to the card (everything was copied out); it owns it again
         * once rx_publish has told it. */
        free_bd[d->rx_write] = (d->rx_buffers.phys + (uint64_t)b * IWL_RX_BUFFER_SIZE) | vid;
        d->rx_free_id[d->rx_write] = (uint16_t)vid;
        d->rx_write = (d->rx_write + 1) & mask;
        moved = true;
        taken++;
        d->rx_read = (d->rx_read + 1) & mask;
        if (d->dead)
            return taken;       /* a packet in it was a firmware error */
    }
    if (moved)
        rx_publish(d);
    return taken;
}

/* The free list as it starts: all but the last 8 buffers listed (they
 * cycle from then on), none announced to the card yet. */
static void rx_fill_initial(struct iwl *d)
{
    uint64_t *free_bd = d->rx_free.virt;
    for (unsigned i = 0; i < IWL_RX_BUFFERS - 8; i++) {
        free_bd[i] = (d->rx_buffers.phys + (uint64_t)i * IWL_RX_BUFFER_SIZE) | (i + 1);
        d->rx_free_id[i] = (uint16_t)(i + 1);
    }
    d->rx_write = IWL_RX_BUFFERS - 8;
    d->rx_read = 0;
    d->rx_visible = 0;
    memset(d->rx_owned, 0, sizeof d->rx_owned);
}

void iwl_rx_init_state(struct iwl *d)
{
    rx_fill_initial(d);
    rx_publish(d);
}

static int rx_alloc(struct iwl *d)
{
    if (!iwl_dma_alloc(d, &d->rx_free, IWL_RX_BUFFERS * 8, "the RX free list") ||
        !iwl_dma_alloc(d, &d->rx_used, IWL_RX_BUFFERS * 4, "the RX used list") ||
        !iwl_dma_alloc(d, &d->rx_status, 16, "the RX status") ||
        !iwl_dma_alloc(d, &d->rx_buffers, (size_t)IWL_RX_BUFFERS * IWL_RX_BUFFER_SIZE,
                       "the RX buffers"))
        return -ENOMEM;
    rx_fill_initial(d);
    return 0;
}

/* ------------------------------------------------------- host commands -- */

int iwl_send_cmd(struct iwl *d, uint8_t group, uint8_t id, uint8_t version,
                 const void *data, size_t length, bool answer, uint32_t timeout_ms)
{
    struct iwl_txq *q = &d->cmdq;
    if (!q->used || d->dead)
        return -EIO;
    if (d->rfkill)
        return -EPERM;                  /* K1194: the radio is switched off */
    if (8 + length > IWL_SLOT_BUFFER)
        return -E2BIG;
    if (txq_in_use(q) >= q->slots - 2) {
        iwl_rx_poll(d);
        if (d->dead)
            return -EIO;
        if (txq_in_use(q) >= q->slots - 2) {
            /* Every command is waited for, and a lost answer is already a
             * firmware error: a full queue means the firmware broke. */
            iwl_trans_firmware_fault(d, "the command queue is full (the firmware stopped "
                                        "answering)");
            return -EIO;
        }
    }
    unsigned idx = q->write & (q->slots - 1);
    uint8_t *buf = (uint8_t *)q->buffers.virt + (size_t)idx * IWL_SLOT_BUFFER;
    phys_addr_t phys = q->buffers.phys + (phys_addr_t)idx * IWL_SLOT_BUFFER;
    uint16_t seq = (uint16_t)(IWL_CMD_QUEUE << 8 | (q->write & 0xFF));
    memset(buf, 0, 8);
    buf[0] = id;
    buf[1] = group;
    le16_put(buf + 2, seq);
    le16_put(buf + 4, (uint16_t)length);
    buf[6] = 0;
    buf[7] = version;
    if (length > 0)
        memcpy(buf + 8, data, length);
    size_t total = 8 + length;
    phys_addr_t addr[2] = { phys, phys + IWL_FIRST_TB_SIZE };
    uint16_t len[2] = { (uint16_t)(total < IWL_FIRST_TB_SIZE ? total : IWL_FIRST_TB_SIZE),
                        (uint16_t)(total > IWL_FIRST_TB_SIZE ? total - IWL_FIRST_TB_SIZE : 0) };
    d->waiting = true;
    d->got_answer = false;
    d->wait_seq = seq;
    wifi_trace("iwl: -> command %02x.%02x v%u, %zu bytes (seq %04x)", group, id, version,
               length, seq);
    int err = txq_push(d, q, addr, len, len[1] ? 2 : 1, 0);
    if (err < 0) {
        d->waiting = false;
        return err;
    }
    uint64_t deadline = timer_uptime_ms() + timeout_ms;
    for (;;) {
        iwl_rx_poll(d);
        if (d->got_answer)
            break;
        if (__atomic_load_n(&d->iommu_stop, __ATOMIC_ACQUIRE) != 0)
            d->dead = true;             /* stopped by the IOMMU: no answer comes */
        if (d->dead) {
            d->waiting = false;
            return -EIO;                /* the RX queue showed a firmware error */
        }
        uint32_t inta = iwl_read32(d, CSR_INT);
        if (inta == 0xFFFFFFFFu) {
            d->waiting = false;
            d->dead = true;
            wifi_log(KLOG_FAIL, "iwl: the card fell off the bus");
            return -ENODEV;
        }
        if (inta & (CSR_INT_SW_ERR | CSR_INT_HW_ERR)) {
            d->waiting = false;
            char during[32];
            ksnprintf(during, sizeof during, "during command %02x.%02x", group, id);
            iwl_trans_fw_error(d, inta, during);
            return -EIO;
        }
        if (timer_uptime_ms() >= deadline) {
            /* Its slot would stay in flight for ever: like Linux, a
             * command without an answer is a firmware error. */
            d->waiting = false;
            char what[64];
            ksnprintf(what, sizeof what, "no answer to command %02x.%02x within %u ms", group,
                      id, timeout_ms);
            iwl_trans_firmware_fault(d, what);
            return -ETIMEDOUT;
        }
        thread_sleep_ms(1);
    }
    (void)answer;
    wifi_trace("iwl: <- answer to %02x.%02x, %zu bytes", group, id, d->answer_len);
    return 0;
}

int iwl_wait_notif(struct iwl *d, uint8_t group, uint8_t id, uint32_t timeout_ms)
{
    /* A notification that arrived before this wait (got_notif from an
     * earlier one) is not the one waited for: start clean. */
    d->got_notif = false;
    d->wait_notif = (uint16_t)group << 8 | id;
    uint64_t deadline = timer_uptime_ms() + timeout_ms;
    for (;;) {
        iwl_rx_poll(d);
        if (d->got_notif)
            return 0;
        if (__atomic_load_n(&d->iommu_stop, __ATOMIC_ACQUIRE) != 0)
            d->dead = true;             /* stopped by the IOMMU: none comes */
        if (d->dead) {
            d->wait_notif = 0;
            return -EIO;
        }
        uint32_t inta = iwl_read32(d, CSR_INT);
        if (inta == 0xFFFFFFFFu) {
            d->wait_notif = 0;
            d->dead = true;
            return -ENODEV;
        }
        if (inta & (CSR_INT_SW_ERR | CSR_INT_HW_ERR)) {
            d->wait_notif = 0;
            char during[40];
            ksnprintf(during, sizeof during, "while waiting for %02x.%02x", group, id);
            iwl_trans_fw_error(d, inta, during);
            return -EIO;
        }
        if (timer_uptime_ms() >= deadline) {
            d->wait_notif = 0;
            return -ETIMEDOUT;
        }
        thread_sleep_ms(1);
    }
}

/* ------------------------------------------------------ data frames -- */

/*
 * One 802.11 frame on a data queue. The slot's buffer holds:
 *   4   the command header (TX_CMD 0x1c, group 0, sequence)
 *   20  the TX command: frame length, offload bits, flags, 8 bytes of
 *       crypto info (unused: Kovalen encrypts itself), the rate
 *   the 802.11 header (+2 bytes of padding when its length is not a
 *       multiple of 4, and the PAD bit set)
 *   the frame body
 * and the TFD lists it in three pieces: the first 20 bytes, the rest of
 * the command with the header, the body.
 */
int iwl_tx_frame(struct iwl *d, struct iwl_txq *q, const uint8_t *frame, size_t length,
                 uint32_t rate_n_flags, uint32_t tx_flags)
{
    if (!q->used || d->dead)
        return -EIO;
    if (length < WLAN_HDR_LEN)
        return -EINVAL;
    size_t hdr = wlan_header_length(frame);
    if (hdr > length)
        return -EINVAL;
    size_t pad = hdr % 4 ? 4 - hdr % 4 : 0;
    if (24 + hdr + pad + (length - hdr) > IWL_SLOT_BUFFER)
        return -E2BIG;
    if (txq_in_use(q) >= q->slots - 2)
        return -EAGAIN;
    unsigned idx = q->write & (q->slots - 1);
    uint8_t *buf = (uint8_t *)q->buffers.virt + (size_t)idx * IWL_SLOT_BUFFER;
    phys_addr_t phys = q->buffers.phys + (phys_addr_t)idx * IWL_SLOT_BUFFER;
    memset(buf, 0, 24 + hdr + pad);
    buf[0] = 0x1c;
    buf[1] = 0;
    le16_put(buf + 2, (uint16_t)((q->id & 0x1F) << 8 | idx));
    le16_put(buf + 4, (uint16_t)length);
    le16_put(buf + 6, pad ? (uint16_t)(1u << 13) : 0);     /* offload: PAD */
    le32_put(buf + 8, tx_flags);
    le32_put(buf + 20, rate_n_flags);
    memcpy(buf + 24, frame, hdr);
    memcpy(buf + 24 + hdr + pad, frame + hdr, length - hdr);
    size_t head = 24 + hdr + pad;
    phys_addr_t addr[3] = { phys, phys + IWL_FIRST_TB_SIZE, phys + head };
    uint16_t len[3] = { IWL_FIRST_TB_SIZE, (uint16_t)(head - IWL_FIRST_TB_SIZE),
                        (uint16_t)(length - hdr) };
    int err = txq_push(d, q, addr, len, length > hdr ? 3 : 2, length);
    if (err == 0)
        d->tx_frames++;
    return err;
}

/* -------------------------------------------------- loading the firmware -- */

static void irq_check_proof(struct iwl *d, uint64_t before);

static void free_fw_sections(struct iwl *d, bool paging_too)
{
    unsigned end = paging_too ? d->fw_section_count : d->paging_first;
    for (unsigned i = 0; i < end; i++)
        iwl_dma_free(d, &d->fw_sections[i]);
    if (paging_too)
        d->fw_section_count = 0;
}

static bool copy_section(struct iwl *d, const struct iwl_fw_section *s, uint64_t *slot,
                         const char *what)
{
    struct iwl_dma *dma = &d->fw_sections[d->fw_section_count];
    if (!iwl_dma_alloc(d, dma, s->size, what))
        return false;
    memcpy(dma->virt, s->data, s->size);
    d->fw_section_count++;
    uint64_t a = card_addr(d, dma->phys, s->size, what);
    if (a == 0)
        return false;
    le64_put((uint8_t *)slot, a);
    return true;
}

/* Context info offsets (Intel's "BOOT_LOADER_CONTEXT_INFO", 1792 bytes). */
#define CI_SIZE             1792
#define CI_CONTROL          8
#define CI_RBD_FREE         24
#define CI_RBD_USED         32
#define CI_RBD_STATUS       40
#define CI_HCMD_ADDR        48
#define CI_HCMD_SIZE        56
#define CI_UMAC_IMG         192
#define CI_LMAC_IMG         (192 + 512)
#define CI_VIRTUAL_IMG      (192 + 1024)
#define CI_TFD_FORMAT_LONG  0x0100
#define CI_RB_SIZE_4K       0x4

static unsigned log2u(unsigned v)
{
    unsigned r = 0;
    while (v > 1) {
        v >>= 1;
        r++;
    }
    return r;
}

static int build_context_info(struct iwl *d, char *why, size_t why_size)
{
    const struct iwl_fw *fw = &d->fw;
    if (fw->lmac_count > 64 || fw->umac_count > 64 || fw->paging_count > 64) {
        ksnprintf(why, why_size, "the firmware has too many sections");
        return -EINVAL;
    }
    if (!iwl_dma_alloc(d, &d->ctxt_info, CI_SIZE, "the context info")) {
        ksnprintf(why, why_size, "out of memory (context info)");
        return -ENOMEM;
    }
    uint8_t *ci = d->ctxt_info.virt;
    le16_put(ci + 0, (uint16_t)d->hw_rev);
    le16_put(ci + 2, 0);
    le16_put(ci + 4, CI_SIZE / 4);
    le32_put(ci + CI_CONTROL, CI_TFD_FORMAT_LONG | (log2u(IWL_RX_BUFFERS) << 4) |
                              (CI_RB_SIZE_4K << 9));
    uint64_t a1 = card_addr(d, d->rx_free.phys, IWL_RX_BUFFERS * 8, "the RX free list");
    uint64_t a2 = card_addr(d, d->rx_used.phys, IWL_RX_BUFFERS * 4, "the RX used list");
    uint64_t a3 = card_addr(d, d->rx_status.phys, 16, "the RX status");
    uint64_t a4 = card_addr(d, d->cmdq.tfds.phys, IWL_CMD_SLOTS * IWL_TFD_SIZE, "the cmd queue");
    if (!a1 || !a2 || !a3 || !a4) {
        ksnprintf(why, why_size, "internal error (DMA address check)");
        return -EFAULT;
    }
    le64_put(ci + CI_RBD_FREE, a1);
    le64_put(ci + CI_RBD_USED, a2);
    le64_put(ci + CI_RBD_STATUS, a3);
    le64_put(ci + CI_HCMD_ADDR, a4);
    ci[CI_HCMD_SIZE] = (uint8_t)(log2u(IWL_CMD_SLOTS) - 3);

    d->fw_section_count = 0;
    size_t bytes = 0;
    for (unsigned i = 0; i < fw->lmac_count; i++, bytes += fw->lmac[i - 1].size)
        if (!copy_section(d, &fw->lmac[i], (uint64_t *)(ci + CI_LMAC_IMG + 8 * i), "LMAC code"))
            goto no_memory;
    for (unsigned i = 0; i < fw->umac_count; i++, bytes += fw->umac[i - 1].size)
        if (!copy_section(d, &fw->umac[i], (uint64_t *)(ci + CI_UMAC_IMG + 8 * i), "UMAC code"))
            goto no_memory;
    d->paging_first = d->fw_section_count;
    for (unsigned i = 0; i < fw->paging_count; i++, bytes += fw->paging[i - 1].size)
        if (!copy_section(d, &fw->paging[i], (uint64_t *)(ci + CI_VIRTUAL_IMG + 8 * i),
                          "paging memory"))
            goto no_memory;
    wifi_log(KLOG_INFO, "iwl: firmware sections: %u LMAC, %u UMAC, %u paging (%zu KB) in RAM",
             fw->lmac_count, fw->umac_count, fw->paging_count, bytes / 1024);
    for (unsigned i = 0; i < fw->lmac_count; i++)
        wifi_trace("iwl:   LMAC %2u -> %08x, %u bytes", i, fw->lmac[i].address, fw->lmac[i].size);
    for (unsigned i = 0; i < fw->umac_count; i++)
        wifi_trace("iwl:   UMAC %2u -> %08x, %u bytes", i, fw->umac[i].address, fw->umac[i].size);
    wifi_trace("iwl: context info at %#lx, RX free %#lx used %#lx status %#lx, cmd queue %#lx",
               (unsigned long)d->ctxt_info.phys, (unsigned long)a1, (unsigned long)a2,
               (unsigned long)a3, (unsigned long)a4);
    return 0;

no_memory:
    ksnprintf(why, why_size, "out of memory for the firmware (%zu KB loaded so far)",
              bytes / 1024);
    return -ENOMEM;
}

static void parse_alive(struct iwl *d, const uint8_t *p, size_t n)
{
    uint16_t status = n >= 2 ? le16_get(p) : 0;
    size_t umac = n >= 116 ? 100 : 52;      /* two LMACs (newer) or one   */
    if (n >= 52) {
        d->ucode_major = le32_get(p + 4);
        d->ucode_minor = le32_get(p + 8);
        d->lmac_error_table = le32_get(p + 4 + 16);
    }
    if (n >= umac + 12)
        d->umac_error_table = le32_get(p + umac + 8);
    wifi_log(status == 0xCAFE ? KLOG_OK : KLOG_FAIL,
             "iwl: ALIVE: status %04x, LMAC %u.%u, UMAC %u.%u, error logs at %08x / %08x",
             status, d->ucode_major, d->ucode_minor, n >= umac + 8 ? le32_get(p + umac) : 0,
             n >= umac + 8 ? le32_get(p + umac + 4) : 0, d->lmac_error_table,
             d->umac_error_table);
}

int iwl_trans_start_fw(struct iwl *d, char *why, size_t why_size)
{
    int err = prepare_card(d);
    if (err < 0) {
        ksnprintf(why, why_size, "%s", wake_problem(err));
        return err;
    }
    iwl_write32(d, CSR_INT, 0xFFFFFFFFu);
    iwl_write32(d, CSR_FH_INT_STATUS, 0xFFFFFFFFu);    /* and the DMA causes (K1330) */
    /* With MSI on, ALIVE (and an early crash) interrupts: the proof that
     * messages work (INTERRUPTS above). Polled otherwise: see iwl.h. */
    iwl_write32(d, CSR_INT_MASK, d->irq ? IWL_INT_WANTED : 0);
    iwl_write8(d, CSR_INT_COALESCING, IWL_INT_COALESCING_DEFAULT);
    uint32_t gp = iwl_read32(d, CSR_GP_CNTRL);
    if (!(gp & GP_CNTRL_HW_RF_KILL_SW)) {
        ksnprintf(why, why_size, "the radio is switched off (the Wi-Fi key or switch)");
        wifi_log(KLOG_WARN, "iwl: hardware radio kill is on (GP_CNTRL %08x)", gp);
        d->rfkill = true;
        wifi_hw_radio_switch(&d->hw, true);     /* no device problem (K1194) */
        return -EPERM;
    }
    iwl_write32(d, CSR_UCODE_DRV_GP1_CLR, GP1_SW_RFKILL);
    iwl_write32(d, CSR_UCODE_DRV_GP1_CLR, GP1_CMD_BLOCKED);
    if ((err = apm_init(d)) < 0) {
        ksnprintf(why, why_size, "the MAC clock did not start");
        return err;
    }
    if (iwl_grab_nic(d)) {
        iwl_write_prph(d, PRPH_UREG_CHICK, UREG_CHICK_MSI_ENABLE);
        iwl_release_nic(d);
    }
    if (rx_alloc(d) < 0 || iwl_txq_alloc(d, &d->cmdq, IWL_CMD_SLOTS, "the command queue") < 0) {
        ksnprintf(why, why_size, "out of memory for the queues");
        return -ENOMEM;
    }
    d->cmdq.id = IWL_CMD_QUEUE;
    iwl_set_bits(d, CSR_MAC_SHADOW_REG_CTRL, 0x800FFFFF);
    if ((err = build_context_info(d, why, why_size)) < 0)
        return err;

    wifi_log(KLOG_INFO, "iwl: starting the firmware (context info at %#lx)",
             (unsigned long)d->ctxt_info.phys);
    iwl_write32(d, CSR_CTXT_INFO_BA, (uint32_t)d->ctxt_info.phys);
    iwl_write32(d, CSR_CTXT_INFO_BA + 4, (uint32_t)(d->ctxt_info.phys >> 32));
    if (!iwl_grab_nic(d)) {
        ksnprintf(why, why_size, "no access to the card to start it");
        return -EIO;
    }
    /* Latency tolerance (LTR) for the integrated MAC: 250 us. */
    uint32_t ltr = (1u << 31) | (2u << 26) | (250u << 16) | (1u << 15) | (2u << 10) | 250u;
    iwl_write_prph(d, PRPH_HPM_MAC_LTR, 0xF);
    iwl_write_prph(d, PRPH_HPM_UMAC_LTR, ltr);
    iwl_write_prph(d, PRPH_UREG_CPU_INIT_RUN, 1);
    iwl_release_nic(d);

    /* The boot ROM copies the firmware in and starts it: ALIVE. */
    uint64_t irq_before = d->irq ? pci_msi_count(&d->msi, 0) : 0;
    uint64_t start = timer_uptime_ms();
    uint32_t inta = 0;
    for (;;) {
        inta = iwl_read32(d, CSR_INT);
        if (inta == 0xFFFFFFFFu) {
            ksnprintf(why, why_size, "the card fell off the bus while starting");
            return -ENODEV;
        }
        if (inta & (CSR_INT_ALIVE | CSR_INT_SW_ERR | CSR_INT_HW_ERR))
            break;
        if (timer_uptime_ms() - start > (d->test ? 50u : 1000u)) {
            ksnprintf(why, why_size, "the firmware did not start (no ALIVE in 1 s)");
            wifi_log(KLOG_FAIL, "iwl: no ALIVE: CSR_INT %08x, GP_CNTRL %08x, RESET %08x", inta,
                     iwl_read32(d, CSR_GP_CNTRL), iwl_read32(d, CSR_RESET));
            iwl_trans_dump_error(d);
            return -ETIMEDOUT;
        }
        thread_sleep_ms(2);
    }
    iwl_write32(d, CSR_INT, inta);
    if (!(inta & CSR_INT_ALIVE)) {
        ksnprintf(why, why_size, "the firmware crashed while starting (CSR_INT %08x)", inta);
        iwl_trans_dump_error(d);
        return -EIO;
    }
    wifi_trace("iwl: ALIVE interrupt after %lu ms (CSR_INT %08x)",
               (unsigned long)(timer_uptime_ms() - start), inta);
    if (d->irq)
        irq_check_proof(d, irq_before);
    /* Now the RX DMA is set up: give it the buffers. */
    rx_publish(d);
    err = iwl_wait_notif(d, 0, 0x01, 1000);
    if (err < 0) {
        ksnprintf(why, why_size, "no ALIVE message from the firmware");
        return err;
    }
    parse_alive(d, d->notif, d->notif_len);
    if (d->notif_len < 2 || le16_get(d->notif) != 0xCAFE) {
        ksnprintf(why, why_size, "the firmware reported a failed start");
        return -EIO;
    }
    d->alive = true;
    /* The ROM has copied the image: only the paging memory stays. */
    free_fw_sections(d, false);
    iwl_dma_free(d, &d->ctxt_info);
    return 0;
}

/* ------------------------------------------------------- stop / errors -- */

/* The card could not confirm that its DMA stopped. Take away its right
 * to reach memory at all (PCI bus mastering), and keep its pages: memory
 * the card might still write into never goes back to the system. A
 * start switches bus mastering on again (iwl_start_device). */
static void abandon_dma(struct iwl *d)
{
    pci_write16(d->pci, 0x04, (uint16_t)(pci_read16(d->pci, 0x04) & ~0x0004));
    wifi_log(KLOG_WARN, "iwl: the card did not confirm its DMA stopped: bus mastering off, "
             "its %zu pages kept, never reused", d->dma_pages);
    memset(d->dma_records, 0, sizeof d->dma_records);
    memset(&d->ctxt_info, 0, sizeof d->ctxt_info);
    memset(d->fw_sections, 0, sizeof d->fw_sections);
    d->fw_section_count = 0;
    memset(&d->rx_free, 0, sizeof d->rx_free);
    memset(&d->rx_used, 0, sizeof d->rx_used);
    memset(&d->rx_status, 0, sizeof d->rx_status);
    memset(&d->rx_buffers, 0, sizeof d->rx_buffers);
    memset(&d->cmdq, 0, sizeof d->cmdq);
    memset(&d->mgmtq, 0, sizeof d->mgmtq);
    memset(&d->dataq, 0, sizeof d->dataq);
    d->dma_pages = 0;
    d->rx_read = d->rx_write = d->rx_visible = 0;
    memset(d->rx_owned, 0, sizeof d->rx_owned);
    d->dead = false;
}

bool iwl_trans_stop(struct iwl *d)
{
    d->alive = false;
    iwl_write32(d, CSR_INT_MASK, 0);
    bool quiet = false;
    if (!card_gone(d)) {
        /* Stop the card's DMA before any of its memory is freed. */
        iwl_set_bits(d, CSR_RESET, CSR_RESET_STOP_MASTER);
        quiet = iwl_poll(d, CSR_RESET, CSR_RESET_MASTER_DISABLED, CSR_RESET_MASTER_DISABLED,
                         2000);
        if (!quiet)
            wifi_trace("iwl: DMA did not report stopped (RESET %08x)", iwl_read32(d, CSR_RESET));
        iwl_set_bits(d, CSR_RESET, CSR_RESET_SW_RESET);
        thread_sleep_ms(6);
        iwl_clear_bits(d, CSR_GP_CNTRL, GP_CNTRL_INIT_DONE);
        iwl_write32(d, CSR_CTXT_INFO_BA, 0);
        iwl_write32(d, CSR_CTXT_INFO_BA + 4, 0);
        iwl_write32(d, CSR_INT, 0xFFFFFFFFu);
    }
    if (!quiet && d->pci != NULL && d->dma_pages > 0) {
        abandon_dma(d);
        return false;
    }
    iwl_trans_free(d);
    return true;
}

/* Everything the card could touch goes back. Only after the card was
 * stopped (or never started). */
void iwl_trans_free(struct iwl *d)
{
    free_fw_sections(d, true);
    iwl_dma_free(d, &d->ctxt_info);
    iwl_dma_free(d, &d->rx_free);
    iwl_dma_free(d, &d->rx_used);
    iwl_dma_free(d, &d->rx_status);
    iwl_dma_free(d, &d->rx_buffers);
    iwl_txq_free(d, &d->cmdq);
    iwl_txq_free(d, &d->mgmtq);
    iwl_txq_free(d, &d->dataq);
    d->rx_read = d->rx_write = d->rx_visible = 0;
    memset(d->rx_owned, 0, sizeof d->rx_owned);
    d->dead = false;
}

static void dump_table(struct iwl *d, const char *what, uint32_t addr, unsigned words)
{
    if (addr == 0 || addr == 0xFFFFFFFFu)
        return;
    if (!iwl_grab_nic(d))
        return;
    uint32_t v[32];
    if (words > 32)
        words = 32;
    iwl_write32(d, HBUS_TARG_MEM_RADDR, addr);
    for (unsigned i = 0; i < words; i++)
        v[i] = iwl_read32(d, HBUS_TARG_MEM_RDAT);
    iwl_release_nic(d);
    wifi_log(KLOG_FAIL, "iwl: %s error log at %08x: valid %08x, error id %08x, pc %08x, "
             "data %08x %08x", what, addr, v[0], v[1], v[2], v[7], v[8]);
    for (unsigned i = 0; i < words; i += 8)
        wifi_trace("iwl:   %s[%2u] %08x %08x %08x %08x %08x %08x %08x %08x", what, i, v[i],
                   v[i + 1], v[i + 2], v[i + 3], v[i + 4], v[i + 5], v[i + 6], v[i + 7]);
}

void iwl_trans_dump_error(struct iwl *d)
{
    wifi_log(KLOG_FAIL, "iwl: CSR_INT %08x, GP_CNTRL %08x, HW_IF_CONFIG %08x, RESET %08x",
             iwl_read32(d, CSR_INT), iwl_read32(d, CSR_GP_CNTRL),
             iwl_read32(d, CSR_HW_IF_CONFIG), iwl_read32(d, CSR_RESET));
    dump_table(d, "LMAC", d->lmac_error_table, 32);
    dump_table(d, "UMAC", d->umac_error_table, 16);
}

static void mark_for_restart(struct iwl *d)
{
    d->waiting = false;
    d->wait_notif = 0;
    d->dead = true;
    d->fw_error = true;
}

void iwl_trans_fw_error(struct iwl *d, uint32_t inta, const char *during)
{
    iwl_write32(d, CSR_INT, inta);
    wifi_log(KLOG_FAIL, "iwl: firmware error %s (CSR_INT %08x)", during, inta);
    iwl_trans_dump_error(d);
    mark_for_restart(d);
}

void iwl_trans_firmware_fault(struct iwl *d, const char *what)
{
    if (d->dead)
        return;
    wifi_log(KLOG_FAIL, "iwl: firmware error: %s", what);
    iwl_trans_dump_error(d);
    mark_for_restart(d);
}


/* ------------------------------------------------------- interrupts -- */

/* The message: keep the card quiet until the thread has looked
 * (INTERRUPTS above). Interrupt context: one register write, a kick. */
static void iwl_interrupt(void *context)
{
    struct iwl *d = context;
    iwl_write32(d, CSR_INT_MASK, 0);
    __atomic_fetch_add(&d->irq_count, 1, __ATOMIC_RELAXED);
    wifi_hw_kick(&d->hw);
}

static void irq_off(struct iwl *d)
{
    iwl_write32(d, CSR_INT_MASK, 0);
    if (d->pci != NULL)
        pci_msi_disable(&d->msi);
    d->irq = false;
    d->irq_proven = false;
    d->hw.interrupts = false;
}

bool iwl_irq_setup(struct iwl *d)
{
    char name[24];
    ksnprintf(name, sizeof name, "Wi-Fi %02x:%02x.%u", d->pci->bus, d->pci->slot,
              d->pci->function);
    struct pci_msi_request r = {
        .name = name, .vectors = 1, .min_vectors = 1,
        .allow_msi = true, .allow_msix = false,         /* MSI mode: UREG_CHICK */
        .handlers = { iwl_interrupt }, .contexts = { d },
        .cpu = -1,
        .prove = NULL,          /* proven by the firmware's ALIVE (irq_check_proof) */
    };
    iwl_write32(d, CSR_INT_MASK, 0);
    const char *why;
    int err = pci_msi_enable(&d->msi, d->pci, &r, &why);
    if (err < 0) {
        wifi_log(KLOG_INFO, "iwl: no message interrupts (%s): the card is polled", why);
        return false;
    }
    d->irq = true;
    return true;
}

/* Right after ALIVE was seen in CSR_INT: did it come as a message too
 * (the vector's count moved past `before`, read just before the start)?
 * Give the message a few ms (it is a write on its way); without one,
 * messages don't work on this machine and the card is polled. */
static void irq_check_proof(struct iwl *d, uint64_t before)
{
    for (int i = 0; i < 10 && pci_msi_count(&d->msi, 0) == before; i++)
        thread_sleep_ms(1);
    if (pci_msi_count(&d->msi, 0) == before) {
        /* What the card and its MSI registers say (K114: the Legion's
         * AX201 never sent one), and whether the message only came late. */
        char explain[256];
        pci_msi_explain(&d->msi, explain, sizeof explain);
        uint32_t chick = 0;
        bool grabbed = iwl_grab_nic(d);
        if (grabbed) {
            chick = iwl_read_prph(d, PRPH_UREG_CHICK);
            iwl_release_nic(d);
        }
        wifi_log(KLOG_WARN, "iwl: the firmware's ALIVE did not arrive as an interrupt: the card "
                 "is polled");
        wifi_log(KLOG_INFO, "iwl: CSR_INT %08x, CSR_INT_MASK %08x, UREG_CHICK %s%08x; %s",
                 iwl_read32(d, CSR_INT), iwl_read32(d, CSR_INT_MASK), grabbed ? "" : "(no access) ",
                 chick, explain);
        for (int i = 0; i < 500 && pci_msi_count(&d->msi, 0) == before; i++)
            thread_sleep_ms(1);
        if (pci_msi_count(&d->msi, 0) != before)
            wifi_log(KLOG_INFO, "iwl: the message did come, late (within 0.5 s)");
        irq_off(d);
        return;
    }
    if (!d->irq_proven) {
        char how[80];
        pci_msi_describe(&d->msi, how, sizeof how);
        wifi_log(KLOG_OK, "iwl: interrupts by %s", how);
    }
    d->irq_proven = true;
    d->hw.interrupts = true;
}

uint32_t iwl_irq_ack(struct iwl *d)
{
    uint32_t inta = iwl_read32(d, CSR_INT);
    if (inta == 0xFFFFFFFFu)
        return inta;
    /* The error causes stay for iwl_trans_fw_error, which logs them. */
    uint32_t ack = inta & ~(CSR_INT_SW_ERR | CSR_INT_HW_ERR);
    if (ack != 0)
        iwl_write32(d, CSR_INT, ack);
    /* The DMA causes, the high-priority RX one included (K1330). The DMA
     * error (bit 31) stays, as the CSR_INT error bits do: it is behind
     * CSR_INT_HW_ERR, which restarts the firmware. */
    uint32_t fh = iwl_read32(d, CSR_FH_INT_STATUS);
    if (fh != 0 && fh != 0xFFFFFFFFu && (fh & (CSR_FH_INT_RX_MASK | CSR_FH_INT_TX_MASK)))
        iwl_write32(d, CSR_FH_INT_STATUS, fh & (CSR_FH_INT_RX_MASK | CSR_FH_INT_TX_MASK));
    return inta;
}

/* The next back-off, grown for the trip after it: 10 s, doubled up to
 * 10 minutes, back to 10 s when the last trip is an hour ago or more
 * (that hour includes the back-off spent polled). */
static uint32_t storm_next_backoff(struct iwl *d, uint64_t now_ms)
{
    if (d->storm_trips > 0 && now_ms - d->storm_last_trip_ms >= IWL_STORM_FORGET_MS)
        d->storm_backoff_ms = IWL_STORM_BACKOFF_MS;
    if (d->storm_backoff_ms < IWL_STORM_BACKOFF_MS)
        d->storm_backoff_ms = IWL_STORM_BACKOFF_MS;
    uint32_t backoff = d->storm_backoff_ms;
    d->storm_backoff_ms = backoff >= IWL_STORM_BACKOFF_MAX_MS / 2 ? IWL_STORM_BACKOFF_MAX_MS
                                                                  : backoff * 2;
    return backoff;
}

/* The storm guard tripped (THE STORM GUARD above): the mask stays off,
 * the registers are logged, the card is polled until now + back-off.
 * `mask` is CSR_INT_MASK as this round found it, before its own write:
 * 0 when the handler cleared it (a message came), armed when not. */
static void storm_trip(struct iwl *d, uint32_t pending, uint32_t mask, uint64_t now_ms)
{
    uint32_t fh = iwl_read32(d, CSR_FH_INT_STATUS);
    iwl_write32(d, CSR_INT_MASK, 0);
    uint32_t backoff = storm_next_backoff(d, now_ms);
    d->storm_retry_ms = now_ms + backoff;
    d->storm_last_trip_ms = now_ms;
    d->storm_trips++;
    d->storm_prev_empty = false;
    /* Messages from here on, with the mask off, are not the mask's to
     * stop (storm_masked_messages). */
    d->storm_irq_seen = __atomic_load_n(&d->irq_count, __ATOMIC_RELAXED);
    d->hw.interrupts = false;           /* the wifi thread polls (wifi.c) */
    wifi_log(d->storm_trips == 1 ? KLOG_WARN : KLOG_INFO,
             "iwl: interrupt storm: %u rounds in a second found nothing to do; CSR_INT %08x, "
             "CSR_INT_MASK %08x, CSR_FH_INT_STATUS %08x; the card is polled, interrupts "
             "tried again in %u s (trip %u)", d->storm_empty, pending, mask, fh,
             backoff / 1000, d->storm_trips);
}

/* Polled after a trip, the mask off - yet messages keep coming: a storm
 * the mask does not gate. The message itself is switched off (MSI
 * disabled at the PCI device) until the retry, which switches it on. */
static void storm_masked_messages(struct iwl *d, uint64_t messages)
{
    if (d->pci != NULL)
        pci_msi_disable(&d->msi);
    d->irq = false;
    d->storm_msi_off = true;
    d->hw.interrupts = false;
    wifi_log(KLOG_WARN, "iwl: interrupt storm: %lu messages came with the card's mask off; its "
             "message interrupt is switched off until the retry", (unsigned long)messages);
}

/* The retry after a storm that needed the message off: switched on again
 * (the vector proved itself by the ALIVE earlier this boot, so no new
 * proof is asked). False: it could not be; polled for another back-off. */
static bool storm_msi_back_on(struct iwl *d, uint64_t now_ms)
{
    if (d->pci != NULL && !iwl_irq_setup(d)) {
        uint32_t backoff = storm_next_backoff(d, now_ms);
        d->storm_retry_ms = now_ms + backoff;
        wifi_log(KLOG_INFO, "iwl: the message interrupt could not be switched on again; "
                 "polled, tried again in %u s", backoff / 1000);
        return false;
    }
    d->irq = true;
    d->irq_proven = true;
    d->storm_msi_off = false;
    wifi_log(KLOG_INFO, "iwl: the message interrupt is switched on again");
    return true;
}

void iwl_irq_rearm(struct iwl *d, bool worked, uint64_t now_ms)
{
    if (!d->alive || d->dead)
        return;
    if (d->storm_msi_off) {
        if (now_ms < d->storm_retry_ms || !storm_msi_back_on(d, now_ms)) {
            d->hw.interrupts = false;
            return;
        }
    }
    if (!d->irq || !d->irq_proven)
        return;
    if (d->storm_retry_ms != 0) {
        if (now_ms < d->storm_retry_ms) {
            /* Polled for now. A restart's load arms the mask for its
             * ALIVE and irq_check_proof sets hw.interrupts: undone here. */
            iwl_write32(d, CSR_INT_MASK, 0);
            d->hw.interrupts = false;
            uint64_t messages = __atomic_load_n(&d->irq_count, __ATOMIC_RELAXED) -
                                d->storm_irq_seen;
            if (messages >= IWL_STORM_MASKED_MESSAGES)
                storm_masked_messages(d, messages);
            return;
        }
        d->storm_retry_ms = 0;
        d->storm_window_ms = now_ms;
        d->storm_empty = 0;
        d->storm_prev_empty = false;
        d->storm_irq_seen = __atomic_load_n(&d->irq_count, __ATOMIC_RELAXED);
        d->hw.interrupts = true;
        wifi_log(KLOG_INFO, "iwl: trying interrupts again after the storm");
    }
    /* A message since the last re-arm: this round had a reason to run. */
    uint64_t irqs = __atomic_load_n(&d->irq_count, __ATOMIC_RELAXED);
    bool messaged = irqs != d->storm_irq_seen;
    d->storm_irq_seen = irqs;
    /* The window is fixed, not sliding: counted from its first round,
     * cleared after IWL_STORM_WINDOW_MS. */
    if (now_ms - d->storm_window_ms >= IWL_STORM_WINDOW_MS) {
        d->storm_window_ms = now_ms;
        d->storm_empty = 0;
    }
    /* The round that may trip reads the mask before this write, for the
     * log (one register read, only then). */
    bool may_trip = !worked && d->storm_prev_empty &&
                    d->storm_empty + 1 >= IWL_STORM_EMPTY_ROUNDS;
    uint32_t mask_before = may_trip ? iwl_read32(d, CSR_INT_MASK) : 0;
    iwl_write32(d, CSR_INT_MASK, IWL_INT_WANTED);
    /* A cause that came after iwl_irq_ack: its message may never be sent
     * (the mask was clear when it arrived). Look once more. */
    uint32_t pending = iwl_read32(d, CSR_INT);
    bool wanted = pending != 0xFFFFFFFFu && (pending & IWL_INT_WANTED);
    bool empty = !worked && (messaged || wanted);
    /* Only an empty round right after another counts: a frame that lands
     * between the ack and the RX read leaves its cause set, so the round
     * after a working one may well be empty (one for each working round,
     * and the high-priority RX cause is not coalesced) - but two empty
     * rounds in a row need a cause with nothing behind it. */
    bool counted = empty && d->storm_prev_empty;
    d->storm_prev_empty = empty;
    if (counted) {
        d->storm_empty++;
        if (d->storm_empty > __atomic_load_n(&d->hw.empty_rounds_peak, __ATOMIC_RELAXED))
            __atomic_store_n(&d->hw.empty_rounds_peak, d->storm_empty, __ATOMIC_RELAXED);
        if (d->storm_empty >= IWL_STORM_EMPTY_ROUNDS) {
            storm_trip(d, pending, mask_before, now_ms);
            return;
        }
    }
    if (wanted)
        wifi_hw_kick(&d->hw);
}
