/*
 * power_devices.c - HWINFO_DEVICE_POWER: each PCI function's power state
 * (D0..D3hot, from its Power Management capability's PMCSR) and, for PCI
 * Express functions, its link's state (ASPM L0s/L1 supported and enabled,
 * clock power management, speed and width) - read from configuration
 * space, never written. See power_meter.h; docs/POWER.md says what the
 * states mean for the battery.
 *
 * WHAT IS NOT TOUCHED
 * With the boot option dgpu=off the discrete GPU (NVIDIA, the Legion's
 * RTX) is powered off through the firmware: its configuration space is
 * not read at all (a read could wake its link, or stall on a function
 * that is gone) - its row says so (HWINFO_DEVPOWER_SKIPPED). Every NVIDIA
 * function is left alone, the GPU's HD Audio function included: it shares
 * the GPU's power. THE HOOK: today this follows the boot option itself;
 * when the platform part of G6 adds its own "is the dGPU off" call (the
 * work behind dgpu=off), dgpu_left_alone() below asks that instead.
 *
 * Everything read is hostile (a broken or absent device answers all ones
 * or loops its capability list): power_model.c's decoder bounds it.
 */
#include "drivers/power/power_meter.h"
#include "drivers/power/power_model.h"
#include "drivers/sensors/sensors.h"
#include "drivers/pci.h"
#include "drivers/acpi/dgpu.h"
#include "lib/string.h"

#define VENDOR_NVIDIA 0x10DE

static bool cfg_read(void *ctx, uint8_t offset, uint32_t *value)
{
    if (offset & 3)
        return false;
    *value = pci_read32((const struct pci_device *)ctx, offset);
    return true;
}

/* See WHAT IS NOT TOUCHED. */
static bool dgpu_left_alone(const struct pci_device *d, bool dgpu_off)
{
    return pci_powered_off(d) || (dgpu_off && d->vendor_id == VENDOR_NVIDIA);
}

void power_devices_read(struct hwinfo_device_power *out)
{
    bool dgpu_off = dgpu_off_requested();
    if (dgpu_off)
        out->flags |= HWINFO_DEVPOWER_DGPU_OFF;
    size_t count = pci_device_count();
    uint32_t n = 0;
    for (size_t i = 0; i < count; i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d == NULL)
            continue;
        if (n == HWINFO_PCI_MAX) {
            out->h.flags |= HWINFO_FLAG_TRUNCATED;
            break;
        }
        struct hwinfo_devpower_fn *f = &out->fns[n++];
        f->bus = d->bus;
        f->slot = d->slot;
        f->function = d->function;
        f->vendor = d->vendor_id;
        f->device = d->device_id;
        f->class_code = d->class_code;
        f->subclass = d->subclass;
        strlcpy(f->driver, inventory_driver_for(d->vendor_id, d->device_id, d->class_code,
                                                d->subclass, d->prog_if), sizeof f->driver);
        if (dgpu_left_alone(d, dgpu_off)) {
            f->status = HWINFO_DEVPOWER_SKIPPED;
            f->d_state = 0xFF;
            f->pcie_type = 0xFF;
            strlcpy(f->why, "dgpu=off: powered off, not read", sizeof f->why);
            continue;
        }
        power_decode_function(cfg_read, (void *)d, f);
    }
    out->count = n;
}
