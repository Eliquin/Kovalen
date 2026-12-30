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

/* Class codes used by name (PCI Code and ID Assignment Specification). */
#define PCI_CLASS_BRIDGE         0x06
#define PCI_SUBCLASS_PCI_BRIDGE  0x04       /* PCI-to-PCI bridge */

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

/* Configuration space by address, for a function no struct pci_device
 * names (ACPI's AML reaches the chipset's own functions this way:
 * drivers/acpi/acpi_os.c). Bus 0-255, slot 0-31, function 0-7, offset
 * 0-255 (the legacy 0xCF8 window: no extended space). 8, 16 or 32 bits,
 * naturally aligned; false for anything else (nothing is touched). */
bool pci_config_read(uint8_t bus, uint8_t slot, uint8_t function, uint16_t offset,
                     unsigned width, uint32_t *value);
bool pci_config_write(uint8_t bus, uint8_t slot, uint8_t function, uint16_t offset,
                      unsigned width, uint32_t value);

/* An 8- or 16-bit write (here and pci_write16) is a real partial write:
 * only those bytes reach the device, never a read-modify-write of the
 * dword that would write back - and so clear - the write-1-to-clear
 * status bits beside it (pci.c, PARTIAL WRITES). pci_config_write_traced
 * is pci_config_write that also says which port accesses it made (for
 * the kernel test; reads of the data port would show as data_reads). */
struct pci_config_trace {
    uint16_t data_port;             /* the data port of the last access   */
    unsigned data_reads;
    unsigned data_writes8, data_writes16, data_writes32;
};
bool pci_config_write_traced(uint8_t bus, uint8_t slot, uint8_t function, uint16_t offset,
                             unsigned width, uint32_t value, struct pci_config_trace *trace);

/*
 * Switch the device on: let it respond to memory (and I/O) accesses, and
 * optionally act as BUS MASTER - start memory transfers on its own (DMA).
 * Its legacy interrupt (INTx) is switched OFF: most of our drivers poll,
 * and a polled device's interrupts on a shared line would get the line
 * masked for the device that shares it (K66). A driver that registers a
 * handler calls pci_intx(d, true) afterwards.
 */
void pci_enable(const struct pci_device *d, bool bus_master);

/* Let the device's legacy interrupt through (true) or keep it off. Call
 * with true only once the interrupt handler is registered. */
void pci_intx(const struct pci_device *d, bool enabled);

/* No more DMA: clear bus master (and keep INTx off). The strongest stop
 * there is - a device that may not master the bus can't touch memory -
 * for a driver giving up a whole device before freeing its buffers. */
void pci_stop_dma(const struct pci_device *d);

/*
 * Devices kept out (pci.c, DEVICES KEPT OUT; G6).
 *   pci_forbid_dma(d, true): stop its DMA now (pci_stop_dma) and for good:
 *       pci_enable leaves bus mastering off. The IOMMU uses it for a
 *       device it quarantined or whose unit failed; false lifts it (tests).
 *   pci_hold_off(d, true): no driver may take it - pci_enable refuses,
 *       pci_find_class skips it (dgpu=off: the NVIDIA GPU's functions).
 *       A driver that walks pci_device_at itself must check pci_held_off.
 *   pci_set_powered_off(d, true): it is powered off; its configuration
 *       space is not touched through this file (reads give all ones,
 *       writes are dropped) until set false again.
 */
void pci_forbid_dma(const struct pci_device *d, bool forbidden);
bool pci_dma_forbidden(const struct pci_device *d);
void pci_hold_off(const struct pci_device *d, bool held);
bool pci_held_off(const struct pci_device *d);
void pci_set_powered_off(const struct pci_device *d, bool off);
bool pci_powered_off(const struct pci_device *d);

/* The device that shows the boot picture (the framebuffer is in one of
 * its BARs), whose decoding pci_init never switched off; NULL if none. */
const struct pci_device *pci_picture_device(void);

/* What the device's driver asked for (for the kernel tests). */
enum pci_intx_state {
    PCI_INTX_NOT_ENABLED,           /* no driver called pci_enable           */
    PCI_INTX_OFF,                   /* enabled, polled: INTx must be off     */
    PCI_INTX_ON,                    /* the driver has an interrupt handler   */
};
enum pci_intx_state pci_intx_state(const struct pci_device *d);

/* The address pci_enable was first called from for this device (0: never
 * enabled): the System Monitor turns it into the driver function's name. */
uintptr_t pci_enabled_by(const struct pci_device *d);

/* What the command register says right now. */
bool pci_intx_disabled(const struct pci_device *d);
bool pci_bus_master(const struct pci_device *d);

/* "Mass storage controller", "SATA (AHCI)" ... for listings. */
const char *pci_class_name(const struct pci_device *d);
const char *pci_vendor_name(uint16_t vendor_id);

#endif
