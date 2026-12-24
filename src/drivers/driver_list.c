/*
 * driver_list.c - the drivers built into the kernel and what each one
 * did (driver_list.h). A fixed table: the names and what they are for
 * never change while the kernel runs; the drivers fill in the rest.
 */
#include "drivers/driver_list.h"
#include "drivers/pci.h"
#include "drivers/timer.h"
#include "sync/spinlock.h"
#include "lib/string.h"
#include "lib/kprintf.h"

#define NAMES_KEPT 8                /* devices remembered by name per driver */

struct driver_entry {
    const char *name, *what;
    uint8_t     kind;
    /* What happened. */
    bool        off;
    uint16_t    devices;
    uint32_t    failures;
    uint64_t    since_ms;
    char        device[NAMES_KEPT][24];
    char        message[96];
};

#define ENTRY(id, n, w, k) [id] = { .name = n, .what = w, .kind = HWINFO_DRIVER_##k }
static struct driver_entry list[DRIVER_COUNT] = {
    ENTRY(DRIVER_SERIAL,       "serial",   "Serial port (16550), the kernel's log",  SYSTEM),
    ENTRY(DRIVER_SCREEN,       "screen",   "The firmware's screen (framebuffer)",    DISPLAY),
    ENTRY(DRIVER_RTC,          "rtc",      "The real-time clock (CMOS)",             SYSTEM),
    ENTRY(DRIVER_ACPI,         "acpi",     "ACPI tables: power off, restart",        SYSTEM),
    ENTRY(DRIVER_IOMMU,        "vtd",      "DMA isolation (Intel VT-d IOMMU)",       SYSTEM),
    ENTRY(DRIVER_PS2_KEYBOARD, "ps2kbd",   "PS/2 keyboard",                          INPUT),
    ENTRY(DRIVER_PS2_MOUSE,    "ps2mouse", "PS/2 mouse and touchpad",                INPUT),
    ENTRY(DRIVER_VMMOUSE,      "vmmouse",  "Virtual machine pointer (VMware)",       INPUT),
    ENTRY(DRIVER_XHCI,         "xhci",     "USB controllers (xHCI)",                 BUS),
    ENTRY(DRIVER_USB_HID,      "usbhid",   "USB keyboards and mice",                 INPUT),
    ENTRY(DRIVER_USB_STORAGE,  "usbdisk",  "USB disks and sticks",                   STORAGE),
    ENTRY(DRIVER_USB_VIDEO,    "usbvideo", "USB cameras (USB Video Class)",          CAMERA),
    ENTRY(DRIVER_AHCI,         "ahci",     "SATA disks (AHCI)",                      STORAGE),
    ENTRY(DRIVER_NVME,         "nvme",     "NVMe disks",                             STORAGE),
    ENTRY(DRIVER_HDA,          "hda",      "Sound (Intel High Definition Audio)",    SOUND),
    ENTRY(DRIVER_E1000,        "e1000",    "Intel Ethernet (e1000, e1000e)",         NETWORK),
    ENTRY(DRIVER_RTL8168,      "rtl8168",  "Realtek Ethernet (RTL8168)",             NETWORK),
    ENTRY(DRIVER_IWLWIFI,      "iwlwifi",  "Intel Wi-Fi",                            NETWORK),
    ENTRY(DRIVER_FAT32,        "fat32",    "FAT32/16/12 volumes (read and write)",   FILE_SYSTEM),
    ENTRY(DRIVER_NTFS,         "ntfs",     "Windows NTFS volumes (read-only)",       FILE_SYSTEM),
    ENTRY(DRIVER_EXFAT,        "exfat",    "exFAT volumes (read and write)",         FILE_SYSTEM),
    ENTRY(DRIVER_EXT4,         "ext4",     "ext4 volumes (read-only)",               FILE_SYSTEM),
};
#undef ENTRY

static struct spinlock lock = SPINLOCK_INIT("driver list");

static bool valid(enum driver_id id)
{
    return (unsigned)id < DRIVER_COUNT;
}

void driver_attach(enum driver_id id, const char *device)
{
    if (!valid(id))
        return;
    uint64_t flags = spin_lock_irqsave(&lock);
    struct driver_entry *d = &list[id];
    if (d->devices < 0xFFFF) {
        if (d->devices < NAMES_KEPT)
            strlcpy(d->device[d->devices], device != NULL ? device : "", sizeof d->device[0]);
        d->devices++;
    }
    if (d->since_ms == 0)
        d->since_ms = timer_uptime_ms() | 1;    /* 0 means "never" */
    spin_unlock_irqrestore(&lock, flags);
}

void driver_detach(enum driver_id id, const char *device)
{
    if (!valid(id))
        return;
    uint64_t flags = spin_lock_irqsave(&lock);
    struct driver_entry *d = &list[id];
    size_t kept = d->devices < NAMES_KEPT ? d->devices : NAMES_KEPT;
    size_t at = kept;
    for (size_t i = 0; i < kept; i++)
        if (strncmp(d->device[i], device != NULL ? device : "", sizeof d->device[i] - 1) == 0) {
            at = i;
            break;
        }
    if (d->devices > 0) {
        /* A name not kept (the ninth device): drop the count only. */
        if (at < kept) {
            for (size_t i = at; i + 1 < kept; i++)
                memcpy(d->device[i], d->device[i + 1], sizeof d->device[i]);
            d->device[kept - 1][0] = '\0';
        }
        d->devices--;
    }
    spin_unlock_irqrestore(&lock, flags);
}

void driver_fail(enum driver_id id, const char *device, const char *why)
{
    if (!valid(id))
        return;
    uint64_t flags = spin_lock_irqsave(&lock);
    struct driver_entry *d = &list[id];
    d->failures++;
    ksnprintf(d->message, sizeof d->message, "%s: %s", device != NULL ? device : "?",
              why != NULL ? why : "could not be started");
    spin_unlock_irqrestore(&lock, flags);
}

void driver_off(enum driver_id id, const char *why)
{
    if (!valid(id))
        return;
    uint64_t flags = spin_lock_irqsave(&lock);
    list[id].off = true;
    strlcpy(list[id].message, why != NULL ? why : "turned off", sizeof list[id].message);
    spin_unlock_irqrestore(&lock, flags);
}

enum driver_id driver_named(const char *name)
{
    for (size_t i = 0; name != NULL && i < DRIVER_COUNT; i++)
        if (strcmp(list[i].name, name) == 0)
            return (enum driver_id)i;
    return DRIVER_COUNT;
}

/* Under the lock. */
static void entry_locked(enum driver_id id, struct hwinfo_driver *out)
{
    const struct driver_entry *d = &list[id];
    memset(out, 0, sizeof *out);
    strlcpy(out->name, d->name, sizeof out->name);
    strlcpy(out->what, d->what, sizeof out->what);
    out->kind = d->kind;
    out->devices = d->devices;
    out->failures = d->failures;
    out->since_ms = d->since_ms;
    out->state = d->devices > 0 ? HWINFO_DRIVER_RUNNING
               : d->off         ? HWINFO_DRIVER_OFF
               : d->failures > 0 ? HWINFO_DRIVER_FAILED
                                 : HWINFO_DRIVER_UNUSED;
    for (size_t i = 0; i < HWINFO_DRIVER_DEVICES_MAX && i < d->devices && i < NAMES_KEPT; i++)
        strlcpy(out->device[i], d->device[i], sizeof out->device[i]);
    strlcpy(out->message, d->message, sizeof out->message);
}

void driver_list_entry(enum driver_id id, struct hwinfo_driver *out)
{
    if (!valid(id)) {
        memset(out, 0, sizeof *out);
        return;
    }
    uint64_t flags = spin_lock_irqsave(&lock);
    entry_locked(id, out);
    spin_unlock_irqrestore(&lock, flags);
}

void driver_list_test_reset(enum driver_id id)
{
    if (!valid(id))
        return;
    uint64_t flags = spin_lock_irqsave(&lock);
    struct driver_entry *d = &list[id];
    d->off = false;
    d->devices = 0;
    d->failures = 0;
    d->since_ms = 0;
    memset(d->device, 0, sizeof d->device);
    d->message[0] = '\0';
    spin_unlock_irqrestore(&lock, flags);
}

void driver_list_report(struct hwinfo_drivers *out)
{
    _Static_assert(DRIVER_COUNT <= HWINFO_DRIVERS_MAX, "the list must fit the answer");
    out->count = DRIVER_COUNT;
    out->reserved = 0;
    uint64_t flags = spin_lock_irqsave(&lock);
    for (size_t i = 0; i < DRIVER_COUNT; i++)
        entry_locked((enum driver_id)i, &out->drivers[i]);
    spin_unlock_irqrestore(&lock, flags);
}

void driver_pci_name(const struct pci_device *pci, char out[16])
{
    ksnprintf(out, 16, "%02x:%02x.%x", pci->bus, pci->slot, pci->function);
}
