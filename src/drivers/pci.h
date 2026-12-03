/*
 * pci.h - the PCI bus: how the kernel finds the devices in the computer.
 *
 * WHAT IS PCI?
 * Almost every device in a PC (the disk controller, network card, USB
 * controller, graphics card) sits on the PCI bus - including in VMware and
 * QEMU, which emulate one. Each device has a small "configuration space":
 * 256 bytes that say what it is (vendor, device id, class) and where its
 * registers are (the BARs - "base address registers").
 *
 * A device is addressed by bus (0-255), slot (0-31) and function (0-7) -
 * written 00:1f.2 for bus 0, slot 0x1f, function 2. We read configuration
 * space through two I/O ports (0xCF8: which device and register, 0xCFC:
 * the data), the method every PC supports.
 *
 * CLASS CODES
 * The class says what KIND of device it is, independent of the maker:
 * class 0x01 subclass 0x06 prog-if 0x01 is "AHCI SATA controller", whoever
 * built it. That's how a driver finds its hardware.
 */
#ifndef DRIVERS_PCI_H
#define DRIVERS_PCI_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define PCI_MAX_DEVICES 128

struct pci_bar {
    uint64_t address;       /* physical address (memory) or port (I/O); 0 = unused */
    uint64_t size;
    bool     is_io;         /* I/O ports instead of memory                  */
    bool     is_64bit;
    bool     prefetchable;
};

struct pci_device {
    uint8_t  bus, slot, function;
    uint16_t vendor_id, device_id;
    uint8_t  class_code, subclass, prog_if, revision;
    uint8_t  header_type;           /* 0 = normal device, 1 = bridge        */
    uint8_t  irq_line;              /* legacy IRQ (0-15), 0xFF if unknown   */
    uint8_t  irq_pin;               /* 0 = none, 1-4 = INTA..INTD           */
    struct pci_bar bars[6];
};

/* Find every device. Called once at boot. Returns how many. */
size_t pci_init(void);

size_t pci_device_count(void);
const struct pci_device *pci_device_at(size_t index);

/* The n-th (0, 1, ...) device with this class/subclass/prog-if; NULL when
 * there are no more. prog_if 0xFF matches any. */
const struct pci_device *pci_find_class(uint8_t class_code, uint8_t subclass,
                                        uint8_t prog_if, size_t n);

/* Configuration space access (offset must be aligned to the size). */
uint32_t pci_read32(const struct pci_device *d, uint8_t offset);
uint16_t pci_read16(const struct pci_device *d, uint8_t offset);
void     pci_write32(const struct pci_device *d, uint8_t offset, uint32_t value);
void     pci_write16(const struct pci_device *d, uint8_t offset, uint16_t value);

/*
 * Switch the device on: let it respond to memory (and I/O) accesses, and
 * optionally act as BUS MASTER - start memory transfers on its own (DMA).
 * Also allows its legacy interrupt.
 */
void pci_enable(const struct pci_device *d, bool bus_master);

/* "Mass storage controller", "SATA (AHCI)" ... for listings. */
const char *pci_class_name(const struct pci_device *d);
const char *pci_vendor_name(uint16_t vendor_id);

#endif
