/*
 * dgpu.h - switching the discrete NVIDIA GPU off (PLAN.md G6 and K381).
 *
 * DEFAULT
 * Off on every boot; the boot option `dgpu=on` (the boot menu's "NVIDIA
 * graphics on" entry) leaves it powered. The owner's Legion 5 measured
 * 23.8 W idle on battery with the GPU on and 11.3 W with it off (15
 * December 2026), and Kovalen has no NVIDIA driver, so the GPU only cost
 * power. When an NVIDIA driver comes, it will need `dgpu=on` or a change
 * here. Note: on many Legion 5 boards the HDMI port is wired to the NVIDIA
 * GPU, so an HDMI monitor needs `dgpu=on` (and that driver).
 *
 * WHY
 * The Legion 5 15IMH6 has an NVIDIA GPU beside the Intel one. Kovalen has
 * no driver for it and draws through the Intel GPU (in hybrid mode), yet
 * the firmware leaves the NVIDIA GPU powered: measured on battery it is
 * the likely reason the machine draws ~25 W where Windows idles at 10-15 W
 * (K381). Windows and Linux put an unused dGPU into D3cold: the GPU's
 * functions to D3hot, then the firmware's power resources of the PCI
 * Express root port above it (its _PR3) switched off, which cuts the
 * GPU's power rails.
 *
 * WHAT POWERING IT OFF DOES
 *   - at the PCI scan (pci_init -> dgpu_hold_off): every function of
 *     vendor 0x10DE (NVIDIA) is held off - no Kovalen driver may take it
 *     (pci_enable refuses, pci_find_class skips it; hda.c checks it too,
 *     as the GPU's HDMI audio function is an HD Audio controller);
 *   - once the AML interpreter runs (acpi_aml_init -> dgpu_power_off):
 *     each function to D3hot through its PCI power management capability
 *     (PMCSR), then the root port above it to D3hot, its _PS3 if it has
 *     one, and the power resources its _PR3 names switched off (_OFF, in
 *     reverse order, each only if no other device needs it in D0: no other
 *     device's _PR0 names it) and checked (_STA reads 0);
 *   - from then on the functions are powered off for pci.c: their
 *     configuration space is never read or written again by Kovalen (the
 *     PCI listing, the IOMMU, the System Monitor), until _ON.
 * Anything unexpected stops the sequence where it is, with a log line;
 * what was done stays done (a function in D3hot is harmless).
 *
 * With `dgpu=on` nothing here touches anything.
 */
#ifndef DRIVERS_ACPI_DGPU_H
#define DRIVERS_ACPI_DGPU_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define DGPU_VENDOR_NVIDIA 0x10DE

/* True unless `dgpu=on` is on the command line. */
bool dgpu_off_requested(void);

/* pci_init, after the scan: with dgpu=off, hold off every NVIDIA
 * function (pci_hold_off). Returns how many. */
size_t dgpu_hold_off(void);

/* acpi_aml_init, at its end (the AML runs): power the held-off GPU down
 * as described above. Logs every step. */
void dgpu_power_off(void);

/* What dgpu_power_off did, for the log and the tests. */
struct dgpu_report {
    uint32_t functions;         /* NVIDIA functions held off               */
    uint32_t in_d3hot;          /* ... that reached D3hot                   */
    bool     port_found;        /* the root port and its ACPI node          */
    bool     port_d3hot;
    uint32_t resources;         /* power resources in its _PR3              */
    uint32_t resources_off;     /* ... switched off and reading 0           */
    bool     powered_off;       /* the functions are off for pci.c          */
    char     port_path[48];     /* "\_SB.PCI0.PEG0"                         */
    char     why[96];           /* where it stopped, if it did              */
};
void dgpu_last_report(struct dgpu_report *out);

/* The power resources of `port_path`'s _PR3 (any device with one, such as
 * the test SSDT's \_SB.KPEG): switched off (on = false: _OFF in reverse
 * order, each only if no other device's _PR0 needs it) or on (_ON, in
 * order). How many now read as wanted (their _STA), or -ENODEV (no AML),
 * -ENOENT (no such device or no _PR3), -EIO (an _ON/_OFF failed, or a
 * resource did not follow), -EBUSY (another device's _PR0 needs one). */
int dgpu_port_power(const char *port_path, bool on);

#endif
