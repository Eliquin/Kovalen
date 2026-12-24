/*
 * driver_list.h - the drivers built into the kernel, and what each one
 * did: the devices it runs, the ones it could not start and why, or that
 * a boot option turned it off. The System Monitor's Drivers page reads it
 * (SYS_HWINFO HWINFO_DRIVERS); the drivers report to it themselves.
 *
 * Every function may be called from any context, interrupts included,
 * and before the heap exists (the serial port and the screen come
 * first): the list is static. A device name longer than 23 characters is
 * cut.
 */
#ifndef DRIVERS_DRIVER_LIST_H
#define DRIVERS_DRIVER_LIST_H

#include "abi/hwinfo.h"

enum driver_id {
    DRIVER_SERIAL,
    DRIVER_SCREEN,
    DRIVER_RTC,
    DRIVER_ACPI,
    DRIVER_IOMMU,
    DRIVER_PS2_KEYBOARD,
    DRIVER_PS2_MOUSE,
    DRIVER_VMMOUSE,
    DRIVER_XHCI,
    DRIVER_USB_HID,
    DRIVER_USB_STORAGE,
    DRIVER_USB_VIDEO,
    DRIVER_AHCI,
    DRIVER_NVME,
    DRIVER_HDA,
    DRIVER_E1000,
    DRIVER_RTL8168,
    DRIVER_IWLWIFI,
    DRIVER_FAT32,
    DRIVER_NTFS,
    DRIVER_EXFAT,
    DRIVER_EXT4,
    DRIVER_COUNT
};

/* DRIVER took DEVICE ("00:17.0", "usb0", "COM1"). */
void driver_attach(enum driver_id driver, const char *device);
/* DEVICE went away (unplugged, unmounted). */
void driver_detach(enum driver_id driver, const char *device);
/* DRIVER found DEVICE but could not start it, because of WHY. */
void driver_fail(enum driver_id driver, const char *device, const char *why);
/* A boot option turned DRIVER off: WHY names it. */
void driver_off(enum driver_id driver, const char *why);

/* The driver called NAME ("iwlwifi"); DRIVER_COUNT if none is. */
enum driver_id driver_named(const char *name);

/* For SYS_HWINFO: the whole list. */
void driver_list_report(struct hwinfo_drivers *out);

/* For the KTESTs: one driver's entry as the report would give it, and
 * forgetting what a test made one driver do. */
void driver_list_entry(enum driver_id driver, struct hwinfo_driver *out);
void driver_list_test_reset(enum driver_id driver);

/* The PCI address as the lists show it: "00:17.0". */
struct pci_device;
void driver_pci_name(const struct pci_device *pci, char out[16]);

#endif
