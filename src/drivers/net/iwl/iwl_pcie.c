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
 * THE FIRMWARE FILE is a boot module (/boot/firmware/, put on the ISO by
 * the GNUmakefile when tools/fetch_firmware.sh has downloaded it). Its
 * name is built from the ids the card reports (iwl_fw_name_prefix); when
 * it isn't there the card is reported as "firmware missing".
 */
#include "drivers/net/iwl/iwl.h"
#include "drivers/net/netdev.h"
#include "drivers/pci.h"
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

static int fail(struct iwl *d, int err, bool firmware_missing, const char *why)
{
    wifi_log(KLOG_FAIL, "iwl: %s", why);
    wifi_hw_status(&d->hw, true, firmware_missing, "%s", why);
    iwl_trans_stop(d);
    d->mac_added = d->link_added = d->phy_added = d->sta_added = false;
    return err;
}

int iwl_start_device(struct iwl *d)
{
    char why[96] = "";
    char problem[128];
    d->dead = false;
    d->alive = false;
    d->scanning = false;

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

void iwl_stop_device(struct iwl *d)
{
    iwl_trans_stop(d);
    d->mac_added = d->link_added = d->phy_added = d->sta_added = false;
    d->link_active = false;
    d->scanning = false;
    wifi_trace("iwl: stopped; %zu pages of DMA memory still held", d->dma_pages);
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

int iwl_probe(const struct pci_device *pci)
{
    if (pci->vendor_id != 0x8086 || !netdev_is_ax201(pci->device_id))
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
    /* No interrupts: the driver polls (iwl.h). Disable INTx. */
    pci_write16(pci, 0x04, (uint16_t)(pci_read16(pci, 0x04) | 0x0400));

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
        pci_write16(pci, 0x04, (uint16_t)(pci_read16(pci, 0x04) & ~0x0004));   /* no DMA */
        vmm_unmap_physical((void *)d->regs, d->regs_size);
        kfree(d);
        return 0;
    }
    return 1;
}
