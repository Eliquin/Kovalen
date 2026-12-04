/*
 * pci.c - finding and configuring PCI devices. See pci.h.
 *
 * SCANNING
 * We simply try every possible bus/slot address (256 x 32) and see whether
 * a device answers: a missing device reads as vendor 0xFFFF. That is a few
 * thousand port accesses, done once at boot - simpler and more robust than
 * following the tree of PCI bridges.
 *
 * SIZING A BAR
 * A BAR holds the address where the device's registers are. To learn how
 * BIG the region is, write all ones to it and read it back: the device
 * keeps the low bits that can't be changed at zero, and the size can be
 * read from the lowest bit that stuck. Then the original value is put
 * back. While doing this, the device's decoding is switched off, so the
 * temporary bogus address can't clash with anything.
 */
#include "drivers/pci.h"
#include "arch/x86_64/io.h"
#include "arch/x86_64/cpu.h"
#include "sync/spinlock.h"
#include "lib/kprintf.h"
#include "lib/klog.h"

#define CONFIG_ADDRESS 0xCF8
#define CONFIG_DATA    0xCFC

#define PCI_COMMAND            0x04
#define COMMAND_IO             (1u << 0)
#define COMMAND_MEMORY         (1u << 1)
#define COMMAND_BUS_MASTER     (1u << 2)
#define COMMAND_INTX_DISABLE   (1u << 10)

static struct pci_device devices[PCI_MAX_DEVICES];
static size_t device_count;
static size_t devices_dropped;

/* The address/data port pair is one shared resource. */
static struct spinlock config_lock = SPINLOCK_INIT("pci config");

static uint32_t config_address(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset)
{
    return (1u << 31) | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
           ((uint32_t)function << 8) | (offset & 0xFC);
}

static uint32_t raw_read32(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset)
{
    uint64_t flags = spin_lock_irqsave(&config_lock);
    outl(CONFIG_ADDRESS, config_address(bus, slot, function, offset));
    uint32_t value = inl(CONFIG_DATA);
    spin_unlock_irqrestore(&config_lock, flags);
    return value;
}

static void raw_write32(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset,
                        uint32_t value)
{
    uint64_t flags = spin_lock_irqsave(&config_lock);
    outl(CONFIG_ADDRESS, config_address(bus, slot, function, offset));
    outl(CONFIG_DATA, value);
    spin_unlock_irqrestore(&config_lock, flags);
}

uint32_t pci_read32(const struct pci_device *d, uint8_t offset)
{
    return raw_read32(d->bus, d->slot, d->function, offset);
}

uint16_t pci_read16(const struct pci_device *d, uint8_t offset)
{
    return (uint16_t)(pci_read32(d, offset & 0xFC) >> ((offset & 2) * 8));
}

void pci_write32(const struct pci_device *d, uint8_t offset, uint32_t value)
{
    raw_write32(d->bus, d->slot, d->function, offset, value);
}

void pci_write16(const struct pci_device *d, uint8_t offset, uint16_t value)
{
    /* Configuration space is accessed in 32-bit units: read, modify the
     * half we want, write back. */
    uint8_t aligned = offset & 0xFC;
    unsigned shift = (offset & 2) * 8;
    uint64_t flags = spin_lock_irqsave(&config_lock);
    outl(CONFIG_ADDRESS, config_address(d->bus, d->slot, d->function, aligned));
    uint32_t old = inl(CONFIG_DATA);
    uint32_t value32 = (old & ~(0xFFFFu << shift)) | ((uint32_t)value << shift);
    outl(CONFIG_ADDRESS, config_address(d->bus, d->slot, d->function, aligned));
    outl(CONFIG_DATA, value32);
    spin_unlock_irqrestore(&config_lock, flags);
}

/* Read the BARs of a normal (header type 0) device, sizing each one. */
static void read_bars(struct pci_device *d)
{
    uint16_t command = pci_read16(d, PCI_COMMAND);
    pci_write16(d, PCI_COMMAND, command & ~(COMMAND_IO | COMMAND_MEMORY));

    for (int i = 0; i < 6; i++) {
        uint8_t offset = (uint8_t)(0x10 + i * 4);
        uint32_t original = pci_read32(d, offset);
        struct pci_bar *bar = &d->bars[i];

        if (original & 1) {                         /* I/O ports */
            pci_write32(d, offset, 0xFFFFFFFF);
            uint32_t mask = pci_read32(d, offset) & 0xFFFFFFFC;
            pci_write32(d, offset, original);
            bar->is_io = true;
            bar->address = original & 0xFFFFFFFC;
            bar->size = mask ? (~mask & 0xFFFF) + 1 : 0;
            continue;
        }

        bool is_64 = ((original >> 1) & 3) == 2;
        uint32_t original_high = is_64 && i < 5 ? pci_read32(d, offset + 4) : 0;
        pci_write32(d, offset, 0xFFFFFFFF);
        uint64_t mask = pci_read32(d, offset) & 0xFFFFFFF0;
        /* An unimplemented BAR reads back all zeros. For a 32-bit BAR the
         * fixed upper half added below would turn that into a "4 GiB"
         * region; remember it is empty before that happens. */
        bool low_empty = mask == 0;
        if (is_64 && i < 5) {
            pci_write32(d, offset + 4, 0xFFFFFFFF);
            mask |= (uint64_t)pci_read32(d, offset + 4) << 32;
            pci_write32(d, offset + 4, original_high);
        } else if (!low_empty) {
            mask |= 0xFFFFFFFF00000000ull;          /* 32-bit: upper bits fixed */
        }
        pci_write32(d, offset, original);

        bar->is_64bit = is_64;
        bar->prefetchable = (original & 8) != 0;
        bar->address = (original & 0xFFFFFFF0) | ((uint64_t)original_high << 32);
        bar->size = (mask & ~0xFull) ? ~(mask & ~0xFull) + 1 : 0;
        if (bar->size == 0)
            bar->address = 0;
        if (is_64 && i < 5)
            i++;                                    /* the next BAR was the high half */
    }

    pci_write16(d, PCI_COMMAND, command);
}

static void add_device(uint8_t bus, uint8_t slot, uint8_t function)
{
    if (device_count == PCI_MAX_DEVICES) {
        devices_dropped++;
        return;
    }
    struct pci_device *d = &devices[device_count++];
    *d = (struct pci_device){ .bus = bus, .slot = slot, .function = function };
    uint32_t id = pci_read32(d, 0x00);
    uint32_t class_reg = pci_read32(d, 0x08);
    uint32_t header = pci_read32(d, 0x0C);
    uint32_t interrupt = pci_read32(d, 0x3C);
    d->vendor_id = id & 0xFFFF;
    d->device_id = id >> 16;
    d->revision = class_reg & 0xFF;
    d->prog_if = (class_reg >> 8) & 0xFF;
    d->subclass = (class_reg >> 16) & 0xFF;
    d->class_code = class_reg >> 24;
    d->header_type = (header >> 16) & 0x7F;
    d->irq_line = interrupt & 0xFF;
    d->irq_pin = (interrupt >> 8) & 0xFF;
    if (d->irq_pin == 0 || d->irq_line > 15)
        d->irq_line = 0xFF;                         /* no usable legacy IRQ */
    if (d->header_type == 0)
        read_bars(d);
}

size_t pci_init(void)
{
    device_count = 0;
    for (unsigned bus = 0; bus < 256; bus++) {
        for (uint8_t slot = 0; slot < 32; slot++) {
            uint32_t id = raw_read32((uint8_t)bus, slot, 0, 0);
            if ((id & 0xFFFF) == 0xFFFF)
                continue;
            add_device((uint8_t)bus, slot, 0);
            /* Bit 7 of the header type: more functions in this slot. */
            if (!((raw_read32((uint8_t)bus, slot, 0, 0x0C) >> 16) & 0x80))
                continue;
            for (uint8_t function = 1; function < 8; function++)
                if ((raw_read32((uint8_t)bus, slot, function, 0) & 0xFFFF) != 0xFFFF)
                    add_device((uint8_t)bus, slot, function);
        }
    }
    if (devices_dropped > 0)
        klog_warn("PCI: %lu devices ignored (more than %d)",
                (uint64_t)devices_dropped, PCI_MAX_DEVICES);
    return device_count;
}

size_t pci_device_count(void)
{
    return device_count;
}

const struct pci_device *pci_device_at(size_t index)
{
    return index < device_count ? &devices[index] : NULL;
}

const struct pci_device *pci_find_class(uint8_t class_code, uint8_t subclass,
                                        uint8_t prog_if, size_t n)
{
    for (size_t i = 0; i < device_count; i++) {
        const struct pci_device *d = &devices[i];
        if (d->class_code == class_code && d->subclass == subclass &&
            (prog_if == 0xFF || d->prog_if == prog_if) && n-- == 0)
            return d;
    }
    return NULL;
}

void pci_enable(const struct pci_device *d, bool bus_master)
{
    uint16_t command = pci_read16(d, PCI_COMMAND);
    command |= COMMAND_MEMORY | COMMAND_IO;
    command &= ~COMMAND_INTX_DISABLE;
    if (bus_master)
        command |= COMMAND_BUS_MASTER;
    pci_write16(d, PCI_COMMAND, command);
}

const char *pci_class_name(const struct pci_device *d)
{
    switch (d->class_code) {
    case 0x01:
        switch (d->subclass) {
        case 0x01: return "IDE controller";
        case 0x06: return d->prog_if == 0x01 ? "SATA controller (AHCI)" : "SATA controller";
        case 0x07: return "SAS controller";
        case 0x08: return "NVMe controller";
        case 0x00: return "SCSI controller";
        default:   return "Storage controller";
        }
    case 0x02: return "Network controller";
    case 0x03: return "Display controller";
    case 0x04:
        switch (d->subclass) {
        case 0x01: return "Audio controller";
        case 0x03: return "Audio controller (HD Audio)";
        default:   return "Multimedia controller";
        }
    case 0x05: return "Memory controller";
    case 0x06:
        switch (d->subclass) {
        case 0x00: return "Host bridge";
        case 0x01: return "ISA bridge";
        case 0x04: return "PCI bridge";
        case 0x80: return "Bridge";
        default:   return "Bridge";
        }
    case 0x07: return "Communication controller";
    case 0x08: return "System peripheral";
    case 0x09: return "Input device";
    case 0x0C:
        switch (d->subclass) {
        case 0x03: return "USB controller";
        case 0x05: return "SMBus controller";
        default:   return "Serial bus controller";
        }
    default:   return "Other device";
    }
}

const char *pci_vendor_name(uint16_t vendor_id)
{
    switch (vendor_id) {
    case 0x8086: return "Intel";
    case 0x15AD: return "VMware";
    case 0x1234: return "QEMU";
    case 0x1B36: return "Red Hat";
    case 0x1AF4: return "VirtIO";
    case 0x1022: return "AMD";
    case 0x10DE: return "NVIDIA";
    case 0x1000: return "LSI";
    case 0x104B: return "BusLogic";
    default:     return "";
    }
}
