/*
 * iwl_pcie.c - the Intel Wi-Fi 6 AX201 driver's entry point: finding the
 * card on the PCI bus, and starting / stopping it for the station layer.
 * See iwl.h for the whole picture.
 *
 * AT BOOT (iwl_probe) only the cheap things happen: claim the PCI device,
 * map its register window, switch on bus mastering, register the device
 * with the station layer (which makes "wlan0"). Everything slow - waking
 * the card, loading 1.4 MB of firmware, calibration - happens on the wifi
 * thread (ops->start, iwl_start_device), so the boot doesn't wait for it,
 * and a card that fails leaves the rest of the system as it was: wired
 * networking, the desktop, everything. The reason is shown in the network
 * flyout and the full story is in `wifi log`.
 *
 * WHEN THE FIRMWARE STOPS (an error in CSR_INT) the transport only marks
 * the device (iwl_trans_fw_error); the wifi thread's next poll restarts
 * it (iwl_restart_device): a stop as clean as any other, then the whole
 * start again, and the station layer hears "connection lost" and joins
 * the network again. At most 3 restarts in 5 minutes; then the card
 * stays off until Wi-Fi is switched off and on.
 *
 * THE FIRMWARE FILE is a boot module (/boot/firmware/, put on the ISO by
 * the GNUmakefile when tools/fetch_firmware.sh has downloaded it). Its
 * name is built from the ids the card reports (iwl_fw_name_prefix); when
 * it isn't there the card is reported as "firmware missing".
 */
#include "drivers/net/iwl/iwl.h"
#include "drivers/net/netdev.h"
#include "drivers/pci.h"
#include "drivers/iommu/iommu.h"
#include "drivers/driver_list.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "proc/programs.h"
#include "net/wifi/wifi_log.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"

/* ------------------------------------------------------- start / stop -- */

static const char *firmware_find(struct iwl *d, const char *prefix)
{
    for (unsigned api = IWL_FW_API_MAX; api >= IWL_FW_API_MIN; api--) {
        ksnprintf(d->fw_name, sizeof d->fw_name, "%s-%u.ucode", prefix, api);
        const void *data;
        size_t size;
        if (boot_file_find("firmware", d->fw_name, &data, &size)) {
            d->fw_data = data;
            d->fw_size = size;
            return d->fw_name;
        }
        wifi_trace("iwl: no /boot/firmware/%s", d->fw_name);
    }
    ksnprintf(d->fw_name, sizeof d->fw_name, "%s-%u.ucode", prefix, IWL_FW_API_MAX);
    return NULL;
}

void iwl_forget_contexts(struct iwl *d)
{
    d->mac_added = d->link_added = d->phy_added = d->sta_added = false;
    d->link_active = false;
    d->tlc = d->ps_on = false;
    d->phy_channel = 0;
    d->scanning = false;
    d->missed_beacons = 0;
    d->beacon_warned = false;
    memset(&d->bss, 0, sizeof d->bss);
    d->waiting = d->got_answer = false;
    d->wait_notif = 0;
    d->got_notif = false;
}

static int fail(struct iwl *d, int err, bool firmware_missing, const char *why)
{
    wifi_log(KLOG_FAIL, "iwl: %s", why);
    wifi_hw_status(&d->hw, true, firmware_missing, "%s", why);
    (void)iwl_trans_stop(d);
    iwl_forget_contexts(d);
    d->fw_error = false;        /* a start that failed is not restarted */
    return err;
}

int iwl_start_device(struct iwl *d)
{
    char why[96] = "";
    char problem[128];
    /* Stopped by the IOMMU (K1050), or its bus mastering forbidden: not
     * started again this boot - switching bus mastering back on below
     * would go around the IOMMU's stop. */
    if (__atomic_load_n(&d->iommu_stop, __ATOMIC_ACQUIRE) != 0 ||
        (d->pci != NULL && pci_dma_forbidden(d->pci))) {
        d->dead = true;
        wifi_hw_status(&d->hw, true, false,
                       "The Wi-Fi card was stopped by the IOMMU (DMA isolation) for this "
                       "boot; restart the computer to use it again");
        return -EIO;
    }
    d->dead = false;
    d->alive = false;
    d->scanning = false;
    d->rfkill = false;                  /* looked at again: iwl_trans_start_fw */

    if (d->pci != NULL)                 /* back on if a stop took it away */
        pci_write16(d->pci, 0x04, (uint16_t)(pci_read16(d->pci, 0x04) | 0x0004));
    wifi_hw_status(&d->hw, false, false, "Waking the Wi-Fi card");
    int err = iwl_trans_wake(d, why, sizeof why);
    if (err < 0) {
        ksnprintf(problem, sizeof problem, "Wi-Fi card: %s", why);
        return fail(d, err, false, problem);
    }
    iwl_trans_identify(d);

    char prefix[48];
    if (!iwl_fw_name_prefix(d->hw_rev, d->rf_id, prefix, sizeof prefix)) {
        ksnprintf(problem, sizeof problem, "Unsupported Wi-Fi card: %s", prefix);
        return fail(d, -ENODEV, false, problem);
    }
    if (!d->fw_parsed) {
        if (firmware_find(d, prefix) == NULL) {
            ksnprintf(problem, sizeof problem, "Firmware missing: %s", d->fw_name);
            wifi_log(KLOG_WARN, "iwl: put %s from linux-firmware into firmware/ "
                     "(tools/fetch_firmware.sh) and rebuild the ISO", d->fw_name);
            return fail(d, -ENOENT, true, problem);
        }
        if (iwl_fw_parse(d->fw_data, d->fw_size, &d->fw, why, sizeof why) < 0) {
            ksnprintf(problem, sizeof problem, "Broken firmware file %s: %s", d->fw_name, why);
            return fail(d, -EINVAL, false, problem);
        }
        d->fw_parsed = true;
    }
    wifi_log(KLOG_INFO, "iwl: firmware %s: \"%s\", version %u.%u (API %u), %zu KB of code, "
             "%u commands listed%s", d->fw_name, d->fw.human, d->fw.major, d->fw.minor,
             d->fw.version, d->fw.image_bytes / 1024, (unsigned)d->fw.cmd_version_count,
             iwl_fw_has_capa(&d->fw, IWL_CAPA_MLD_API) ? ", MLD API" : "");

    wifi_hw_status(&d->hw, false, false, "Loading the Wi-Fi firmware");
    why[0] = '\0';
    err = iwl_trans_start_fw(d, why, sizeof why);
    if (err < 0) {
        ksnprintf(problem, sizeof problem, "Wi-Fi firmware: %s", why);
        return fail(d, err, false, problem);
    }
    wifi_hw_status(&d->hw, false, false, "Starting the Wi-Fi radio");
    why[0] = '\0';
    err = iwl_mvm_init(d, why, sizeof why);
    if (err < 0) {
        ksnprintf(problem, sizeof problem, "Wi-Fi start-up: %s", why);
        return fail(d, err, false, problem);
    }
    wifi_log(KLOG_OK, "iwl: ready; %zu pages of DMA memory in use", d->dma_pages);
    return 0;
}

bool iwl_stop_device(struct iwl *d)
{
    bool clean = iwl_trans_stop(d);
    iwl_forget_contexts(d);
    d->fw_error = false;
    wifi_trace("iwl: stopped; %zu pages of DMA memory still held", d->dma_pages);
    return clean;
}

/* ------------------------------------------------- firmware restarts -- */

void iwl_restart_log_clear(struct iwl_restart_log *log)
{
    memset(log, 0, sizeof *log);
}

bool iwl_restart_allowed(struct iwl_restart_log *log, uint64_t now_ms)
{
    if (log->given_up)
        return false;
    /* Forget the restarts that left the window (at[] is oldest first). */
    unsigned keep = 0;
    for (unsigned i = 0; i < log->count && i < IWL_RESTART_MAX; i++)
        if (now_ms < log->at[i] || now_ms - log->at[i] < IWL_RESTART_WINDOW_MS)
            log->at[keep++] = log->at[i];
    log->count = keep;
    if (log->count >= IWL_RESTART_MAX) {
        log->given_up = true;
        return false;
    }
    log->at[log->count++] = now_ms;
    return true;
}

/* Tell the station layer: a scan in progress ended, and the network -
 * if one was joined or being joined - is gone. It then reconnects to the
 * network it wanted, as after a deauthentication. */
static void tell_station(struct iwl *d, bool was_scanning)
{
    if (was_scanning)
        wifi_hw_scan_done(&d->hw, true);
    wifi_hw_lost(&d->hw);
}

/*
 * The firmware stopped (iwl_trans_fw_error). Like Linux's iwlwifi does
 * after a firmware error: stop the device the same way a stop or a failed
 * start does (the card's DMA stopped before any of its memory goes back),
 * then the whole start again - wake and reset, the firmware load, the
 * start-up conversation (INIT, NVM, regulatory, MAC and link). The new
 * firmware knows nothing of the network that was joined, so the station
 * layer is told the connection was lost, and reconnects.
 */
int iwl_restart_device(struct iwl *d)
{
    bool was_scanning = d->scanning;
    bool was_joined = d->sta_added || d->phy_added;
    d->fw_error = false;
    uint64_t now = timer_uptime_ms();
    if (!iwl_restart_allowed(&d->restarts, now)) {
        wifi_log(KLOG_FAIL, "iwl: the firmware stopped again: %u restarts within %u minutes is "
                 "the limit. Wi-Fi stays off until it is switched off and on.",
                 IWL_RESTART_MAX, IWL_RESTART_WINDOW_MS / 60000);
        (void)iwl_stop_device(d);
        wifi_hw_status(&d->hw, true, false,
                       "The Wi-Fi firmware keeps stopping; switch Wi-Fi off and on to try again");
        tell_station(d, was_scanning);
        return -EBUSY;
    }
    d->restarts_total++;
    wifi_log(KLOG_WARN, "iwl: restarting the firmware (restart %u of %u allowed within %u "
             "minutes; %u since boot)%s", d->restarts.count, IWL_RESTART_MAX,
             IWL_RESTART_WINDOW_MS / 60000, d->restarts_total,
             was_joined ? "; the network will be joined again" : "");
    if (!iwl_stop_device(d)) {
        /* Its DMA did not confirm stopping: its memory is kept and bus
         * mastering is off. Starting it again by ourselves (and again,
         * each time keeping more memory) is not worth the risk. */
        wifi_log(KLOG_FAIL, "iwl: the card could not be stopped cleanly: not restarting it. "
                 "Wi-Fi stays off until it is switched off and on.");
        wifi_hw_status(&d->hw, true, false,
                       "The Wi-Fi card did not stop cleanly; switch Wi-Fi off and on to try again");
        tell_station(d, was_scanning);
        return -EBUSY;
    }
    uint64_t start = timer_uptime_ms();
    int err = iwl_start_device(d);
    if (err < 0) {
        /* fail() said why and stopped the card again. */
        wifi_log(KLOG_FAIL, "iwl: the firmware restart failed; Wi-Fi stays off until it is "
                 "switched off and on");
    } else {
        wifi_hw_status(&d->hw, false, false, "%s", "Wi-Fi restarted");
        wifi_log(KLOG_OK, "iwl: firmware restarted in %lu ms",
                 (unsigned long)(timer_uptime_ms() - start));
    }
    tell_station(d, was_scanning);
    return err;
}

/* --------------------------------------------------------------- tests -- */

/*
 * The start-up on "registers" that are plain RAM (netdev_test.c): RAM
 * keeps what is written to it, so the card seems to take ownership but
 * its clock never starts (0x00), or everything reads all ones (0xFF).
 * Then - with the clock bits faked - the firmware load itself, with a
 * real or a made-up firmware, which must time out waiting for ALIVE and
 * give back every page.
 */
const char *iwl_test_start(volatile uint8_t *regs)
{
    static char why[96];
    struct iwl *d = kzalloc(sizeof *d);
    if (d == NULL)
        return "no memory";
    d->regs = regs;
    d->regs_size = 0x6000;
    d->test = true;
    why[0] = '\0';
    int err = iwl_trans_wake(d, why, sizeof why);
    iwl_trans_stop(d);
    kfree(d);
    if (err == 0)
        return NULL;
    return why[0] ? why : "failed";
}

/* The IOMMU stopped the card's DMA (iommu.h STOPPED DEVICES): its
 * thread, no locks. Flag it and kick the wifi thread: a command or wait
 * in progress ends at its next look, and op_poll gives the card up. */
static void iwl_iommu_stopped(const struct pci_device *pci, enum iommu_stop_reason why,
                              void *context)
{
    struct iwl *d = context;
    __atomic_store_n(&d->iommu_stop, (int)why, __ATOMIC_RELEASE);
    wifi_hw_kick(&d->hw);
    iommu_report_stop(DRIVER_IWLWIFI, pci, "Intel Wi-Fi", why);
}

const char *iwl_test_iommu_stop(volatile uint8_t *regs)
{
    struct iwl *d = kzalloc(sizeof *d);
    if (d == NULL)
        return "no memory";
    d->regs = regs;
    d->regs_size = 0x6000;
    d->test = true;
    iwl_iommu_stopped(NULL, IOMMU_STOP_QUARANTINE, d);
    const char *problem = NULL;
    uint64_t start = timer_uptime_ms();
    if (iwl_start_device(d) != -EIO)
        problem = "a card the IOMMU stopped was started again";
    else if (!d->dead)
        problem = "the card was not marked dead";
    else if (timer_uptime_ms() - start > 50)
        problem = "the refusal took too long";
    else if (d->dma_pages != 0)
        problem = "DMA memory was taken";
    kfree(d);
    return problem;
}

/* For iwl_test.c: run iwl_trans_start_fw with `fw` on RAM registers. */
const char *iwl_test_boot(volatile uint8_t *regs, const struct iwl_fw *fw, size_t *pages_used,
                          bool *ctxt_ok)
{
    static char why[96];
    struct iwl *d = kzalloc(sizeof *d);
    if (d == NULL)
        return "no memory";
    d->regs = regs;
    d->regs_size = 0x6000;
    d->test = true;
    d->fw = *fw;
    d->fw_parsed = true;
    why[0] = '\0';
    int err = iwl_trans_start_fw(d, why, sizeof why);
    *pages_used = d->dma_pages;
    *ctxt_ok = d->ctxt_info.size != 0 || d->fw_section_count > 0;
    iwl_trans_stop(d);
    *pages_used -= d->dma_pages;        /* what stop gave back */
    size_t left = d->dma_pages;
    kfree(d);
    if (left != 0)
        return "DMA memory was left behind";
    if (err == 0)
        return NULL;
    return why[0] ? why : "failed";
}

/* --------------------------------------------------------------- probe -- */

/* Put the device in D0 (full power) through its power management
 * capability, if it has one and isn't there. */
static void power_up(const struct pci_device *pci)
{
    if (!(pci_read16(pci, 0x06) & 0x10))       /* no capability list */
        return;
    uint8_t at = (uint8_t)(pci_read32(pci, 0x34) & 0xFC);
    for (int n = 0; at != 0 && n < 48; n++) {
        uint32_t head = pci_read32(pci, at);
        if ((head & 0xFF) == 0x01) {            /* power management */
            uint32_t csr = pci_read32(pci, (uint8_t)(at + 4));
            if (csr & 3) {
                klog_info("Intel Wi-Fi: waking from D%u", csr & 3);
                pci_write32(pci, (uint8_t)(at + 4), csr & ~3u);
                thread_sleep_ms(10);
            }
            return;
        }
        at = (uint8_t)((head >> 8) & 0xFC);
    }
}

/* Ours by the IDs alone (netdev.h: the names, K447). */
bool iwl_claims(const struct pci_device *pci)
{
    return pci->vendor_id == 0x8086 && netdev_is_ax201(pci->device_id);
}

int iwl_probe(const struct pci_device *pci)
{
    if (!iwl_claims(pci))
        return 0;
    const struct pci_bar *bar = &pci->bars[0];
    if (bar->is_io || bar->address == 0 || bar->size < IWL_BAR_MIN) {
        klog_warn("Intel Wi-Fi 6 AX201 at %02x:%02x.%u: no usable register window",
                  pci->bus, pci->slot, pci->function);
        return 0;                               /* reported as unsupported */
    }
    struct iwl *d = kzalloc(sizeof *d);
    if (d == NULL)
        return 0;
    d->pci = pci;
    d->regs_size = bar->size < 0x4000 ? bar->size : 0x4000;
    d->regs = vmm_map_physical(bar->address, d->regs_size, VMM_WRITE | VMM_UNCACHED);
    if (d->regs == NULL) {
        kfree(d);
        return 0;
    }
    power_up(pci);
    /* "Retry timeout" off (byte 0x41), as Intel's drivers do: it keeps
     * PCIe retries from interfering with the CPU's C3 state. */
    uint32_t v = pci_read32(pci, 0x40);
    pci_write32(pci, 0x40, v & ~0x0000FF00u);
    pci_enable(pci, true);
    /* Never the shared legacy line: INTx off. Messages (MSI) if the
     * machine gives them; proven by the firmware's ALIVE at each start,
     * else the driver polls (iwl.h, INTERRUPTS). */
    pci_write16(pci, 0x04, (uint16_t)(pci_read16(pci, 0x04) | 0x0400));
    iwl_irq_setup(d);

    uint32_t rev = iwl_read32(d, CSR_HW_REV);
    klog_info("Intel Wi-Fi 6 AX201 [8086:%04x] at %02x:%02x.%u: registers at %#lx (%lu KB), "
              "hardware revision %08x", pci->device_id, pci->bus, pci->slot, pci->function,
              (unsigned long)bar->address, (unsigned long)(bar->size / 1024), rev);
    wifi_log(KLOG_INFO, "iwl: PCI %02x:%02x.%u [8086:%04x], BAR0 %#lx (%lu KB), CSR_HW_REV %08x",
             pci->bus, pci->slot, pci->function, pci->device_id, (unsigned long)bar->address,
             (unsigned long)(bar->size / 1024), rev);

    strlcpy(d->hw.name, "Intel Wi-Fi 6 AX201", sizeof d->hw.name);
    strlcpy(d->hw.driver, "iwlwifi", sizeof d->hw.driver);
    ksnprintf(d->hw.location, sizeof d->hw.location, "%02x:%02x.%u", pci->bus, pci->slot,
              pci->function);
    d->hw.reports_beacons = true;
    d->hw.ops = &iwl_wifi_ops;
    d->hw.priv = d;
    if (wifi_attach(&d->hw) < 0) {
        klog_warn("Intel Wi-Fi: a Wi-Fi device is already attached; this one stays unused");
        pci_msi_disable(&d->msi);       /* its handler points into d */
        pci_write16(pci, 0x04, (uint16_t)(pci_read16(pci, 0x04) & ~0x0004));   /* no DMA */
        vmm_unmap_physical((void *)d->regs, d->regs_size);
        kfree(d);
        return 0;
    }
    /* Attached: d lives for good. Told at once if the IOMMU stops the card
     * (K1050; -ENODEV: no IOMMU guards it). */
    (void)iommu_on_stop(pci, iwl_iommu_stopped, d);
    return 1;
}
