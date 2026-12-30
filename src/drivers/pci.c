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
 * temporary bogus address can't clash with anything - except on the
 * device that shows the boot picture (G6): switching its memory decoding
 * off, even for microseconds, is the one change to the display hardware
 * the firmware's framebuffer can't be sure to survive (some GPUs stop
 * their scan-out or hang on it). Its BARs are sized with decoding left
 * on and interrupts off on this CPU, each BAR put back at once; nothing
 * on this CPU touches its memory meanwhile, and the screen code only
 * writes through the framebuffer, which the sizing never moves for longer
 * than the few configuration cycles it takes.
 *
 * DEVICES KEPT OUT (G6)
 * pci_forbid_dma(d): the device may not master the bus again - the IOMMU
 * stopped it (a fault storm, its unit failing) - and pci_enable leaves
 * bus mastering off for it. pci_hold_off(d): no driver may take the
 * device (dgpu=off, drivers/dgpu.c): pci_enable refuses it and
 * pci_find_class skips it. pci_set_powered_off(d): it is powered off;
 * its configuration space is never touched again through this file
 * (reads give all ones, writes are dropped) until it is powered on.
 */
#include "drivers/pci.h"
#include "boot/boot_info.h"
#include "drivers/acpi/dgpu.h"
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

/* DEVICES KEPT OUT (above), by index in devices[]; written by the boot
 * and the IOMMU, read on every configuration access (bytes: no tearing). */
static bool dma_forbidden[PCI_MAX_DEVICES];
static bool held_off[PCI_MAX_DEVICES];
static bool powered_off[PCI_MAX_DEVICES];
static const struct pci_device *picture_device;     /* the boot framebuffer's */

static size_t index_of(const struct pci_device *d);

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

/*
 * PARTIAL WRITES (fresh review of K1056)
 * An 8- or 16-bit write goes to the data port at 0xCFC + (offset & 3)
 * with that width: the chipset turns it into a configuration write with
 * only those byte enables set (PCI Local Bus spec 3.0, 3.2.2.3.2; Linux's
 * pci_conf1_write does the same). It must NOT be read-modify-write of the
 * whole dword: many registers share a dword with a status register whose
 * bits are write-1-to-clear - Command with Status, PCIe Device/Link/Slot
 * Control with their Status, a bridge's I/O base with Secondary Status -
 * and writing back a status bit that read as 1 clears the event (a slot's
 * presence change the firmware's AML watches, a latched bus error a
 * driver reads). `trace` (NULL normally) records the port accesses made,
 * for the kernel test; it is filled under the lock, nothing else costs.
 */
static void raw_write_part(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset,
                           unsigned width, uint32_t value, struct pci_config_trace *trace)
{
    uint16_t port = (uint16_t)(CONFIG_DATA + (offset & 3u));
    uint64_t flags = spin_lock_irqsave(&config_lock);
    outl(CONFIG_ADDRESS, config_address(bus, slot, function, offset));
    if (width == 8)
        outb(port, (uint8_t)value);
    else
        outw(port, (uint16_t)value);
    if (trace != NULL) {
        trace->data_port = port;
        if (width == 8)
            trace->data_writes8++;
        else
            trace->data_writes16++;
    }
    spin_unlock_irqrestore(&config_lock, flags);
}

/* Is d powered off (no configuration access through this file)? */
static bool is_off(const struct pci_device *d)
{
    size_t i = index_of(d);
    return i < PCI_MAX_DEVICES && __atomic_load_n(&powered_off[i], __ATOMIC_ACQUIRE);
}

uint32_t pci_read32(const struct pci_device *d, uint8_t offset)
{
    if (is_off(d))
        return 0xFFFFFFFFu;             /* what a device that is not there reads */
    return raw_read32(d->bus, d->slot, d->function, offset);
}

uint16_t pci_read16(const struct pci_device *d, uint8_t offset)
{
    return (uint16_t)(pci_read32(d, offset & 0xFC) >> ((offset & 2) * 8));
}

void pci_write32(const struct pci_device *d, uint8_t offset, uint32_t value)
{
    if (is_off(d))
        return;
    raw_write32(d->bus, d->slot, d->function, offset, value);
}

void pci_write16(const struct pci_device *d, uint8_t offset, uint16_t value)
{
    if (is_off(d))
        return;
    raw_write_part(d->bus, d->slot, d->function, offset & 0xFE, 16, value, NULL);
}

static bool config_access_ok(uint8_t slot, uint8_t function, uint16_t offset, unsigned width)
{
    return slot < 32 && function < 8 && offset < 256 &&
           (width == 8 || width == 16 || width == 32) && offset % (width / 8) == 0;
}

bool pci_config_read(uint8_t bus, uint8_t slot, uint8_t function, uint16_t offset,
                     unsigned width, uint32_t *value)
{
    if (!config_access_ok(slot, function, offset, width))
        return false;
    uint32_t word = raw_read32(bus, slot, function, (uint8_t)(offset & 0xFC));
    unsigned shift = (offset & 3u) * 8;
    *value = width == 32 ? word : (word >> shift) & ((1u << width) - 1);
    return true;
}

bool pci_config_write_traced(uint8_t bus, uint8_t slot, uint8_t function, uint16_t offset,
                             unsigned width, uint32_t value, struct pci_config_trace *trace)
{
    if (!config_access_ok(slot, function, offset, width))
        return false;
    if (trace != NULL)
        *trace = (struct pci_config_trace){0};
    if (width == 32) {
        raw_write32(bus, slot, function, (uint8_t)offset, value);
        if (trace != NULL) {
            trace->data_port = CONFIG_DATA;
            trace->data_writes32 = 1;
        }
    } else {
        raw_write_part(bus, slot, function, (uint8_t)offset, width, value, trace);
    }
    return true;
}

bool pci_config_write(uint8_t bus, uint8_t slot, uint8_t function, uint16_t offset,
                      unsigned width, uint32_t value)
{
    return pci_config_write_traced(bus, slot, function, offset, width, value, NULL);
}

/* Read the BARs of a normal (header type 0) device, sizing each one.
 * `keep_decoding`: the boot picture's device (see SIZING A BAR). */
static void read_bars(struct pci_device *d, bool keep_decoding)
{
    uint16_t command = pci_read16(d, PCI_COMMAND);
    if (!keep_decoding)
        pci_write16(d, PCI_COMMAND, command & ~(COMMAND_IO | COMMAND_MEMORY));

    for (int i = 0; i < 6; i++) {
        uint8_t offset = (uint8_t)(0x10 + i * 4);
        uint32_t original = pci_read32(d, offset);
        struct pci_bar *bar = &d->bars[i];
        /* Decoding on: the moments the BAR holds all ones must be as few
         * as can be, with nothing on this CPU in between. */
        uint64_t irq = keep_decoding ? irq_save() : 0;

        if (original & 1) {                         /* I/O ports */
            pci_write32(d, offset, 0xFFFFFFFF);
            uint32_t mask = pci_read32(d, offset) & 0xFFFFFFFC;
            pci_write32(d, offset, original);
            if (keep_decoding)
                irq_restore(irq);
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
        if (keep_decoding)
            irq_restore(irq);

        bar->is_64bit = is_64;
        bar->prefetchable = (original & 8) != 0;
        bar->address = (original & 0xFFFFFFF0) | ((uint64_t)original_high << 32);
        bar->size = (mask & ~0xFull) ? ~(mask & ~0xFull) + 1 : 0;
        if (bar->size == 0)
            bar->address = 0;
        if (is_64 && i < 5)
            i++;                                    /* the next BAR was the high half */
    }

    if (!keep_decoding)
        pci_write16(d, PCI_COMMAND, command);
}

/*
 * Which device shows the boot picture? Before any BAR is sized: the
 * display device (class 3) with memory decoding on that has a memory BAR
 * whose base is the closest at or below the framebuffer's address. BARs
 * never overlap, so if the framebuffer is in any display device's BAR, it
 * is in that one (checked after sizing, pci_init). NULL without a
 * framebuffer or a candidate.
 */
static struct pci_device *find_picture_device(void)
{
    const struct boot_info *boot = boot_info();
    if (!boot->framebuffer_present || boot->framebuffer_physical == 0)
        return NULL;
    uint64_t fb = boot->framebuffer_physical;
    struct pci_device *best = NULL;
    uint64_t best_base = 0;
    for (size_t k = 0; k < device_count; k++) {
        struct pci_device *d = &devices[k];
        if (d->class_code != 0x03 || d->header_type != 0 ||
            !(pci_read16(d, PCI_COMMAND) & COMMAND_MEMORY))
            continue;
        for (int i = 0; i < 6; i++) {
            uint8_t offset = (uint8_t)(0x10 + i * 4);
            uint32_t low = pci_read32(d, offset);
            if (low & 1)
                continue;                           /* I/O */
            bool is_64 = ((low >> 1) & 3) == 2 && i < 5;
            uint64_t base = (low & 0xFFFFFFF0) |
                            (is_64 ? (uint64_t)pci_read32(d, (uint8_t)(offset + 4)) << 32 : 0);
            if (base != 0 && base <= fb && (best == NULL || base > best_base)) {
                best = d;
                best_base = base;
            }
            if (is_64)
                i++;
        }
    }
    return best;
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
    /* The BARs, once every device is known: the boot picture's device
     * keeps its decoding on while they are sized (SIZING A BAR). */
    struct pci_device *picture = find_picture_device();
    for (size_t k = 0; k < device_count; k++)
        if (devices[k].header_type == 0)
            read_bars(&devices[k], &devices[k] == picture);
    if (picture != NULL) {
        uint64_t fb = boot_info()->framebuffer_physical;
        bool holds = false;
        for (int b = 0; b < 6; b++) {
            const struct pci_bar *bar = &picture->bars[b];
            holds |= !bar->is_io && bar->size != 0 && fb >= bar->address &&
                     fb - bar->address < bar->size;
        }
        if (holds)
            picture_device = picture;
        klog_detail("PCI: %02x:%02x.%u shows the boot picture%s; its decoding stayed on "
                    "while its BARs were sized", picture->bus, picture->slot, picture->function,
                    holds ? "" : " (the framebuffer is in none of its BARs, though)");
    }
    /* dgpu=off: the NVIDIA GPU's functions are nobody's (drivers/acpi/dgpu.h). */
    dgpu_hold_off();
    return device_count;
}

const struct pci_device *pci_picture_device(void)
{
    return picture_device;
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
        if (held_off[i])
            continue;                               /* no driver takes it (dgpu=off) */
        if (d->class_code == class_code && d->subclass == subclass &&
            (prog_if == 0xFF || d->prog_if == prog_if) && n-- == 0)
            return d;
    }
    return NULL;
}

/*
 * What each device's driver asked for, by index in devices[]: for the
 * kernel test that checks every polled device really has its legacy
 * interrupt switched off (pci_test.c). Written only by drivers during
 * their probe; read by the test.
 */
static uint8_t intx_state[PCI_MAX_DEVICES];     /* enum pci_intx_state */
/* Where pci_enable was called from, per device (the System Monitor names
 * the function: which driver took the device). 0 = never enabled. */
static uintptr_t enabled_by[PCI_MAX_DEVICES];

/* d's index in devices[], or PCI_MAX_DEVICES if it is not one of ours
 * (compared as numbers: a pointer from elsewhere is no error, just not
 * tracked). */
static size_t index_of(const struct pci_device *d)
{
    uintptr_t at = (uintptr_t)d, base = (uintptr_t)devices;
    if (at < base || at >= base + device_count * sizeof devices[0] ||
        (at - base) % sizeof devices[0] != 0)
        return PCI_MAX_DEVICES;
    return (at - base) / sizeof devices[0];
}

static void set_command_bits(const struct pci_device *d, uint16_t set, uint16_t clear)
{
    uint16_t command = pci_read16(d, PCI_COMMAND);
    command = (uint16_t)((command | set) & ~clear);
    pci_write16(d, PCI_COMMAND, command);
}

/*
 * The legacy interrupt starts OFF (K66). A device that is only polled
 * still raises its INTx line whenever it has something to say - an NVMe
 * controller does for every admin completion - and on a line it shares
 * with another device nobody claims those interrupts: the kernel masks
 * the whole line after a while (idt.c) and the OTHER device, which does
 * use interrupts, goes deaf. So the line is only ever let through by
 * pci_intx(), which a driver calls once its handler is registered.
 */
void pci_enable(const struct pci_device *d, bool bus_master)
{
    size_t i = index_of(d);
    if (i < device_count && held_off[i]) {
        klog_warn("PCI: %02x:%02x.%u is kept from every driver (dgpu=off); not enabled",
                  d->bus, d->slot, d->function);
        return;
    }
    uint16_t set = COMMAND_MEMORY | COMMAND_IO | COMMAND_INTX_DISABLE;
    if (bus_master && i < device_count && dma_forbidden[i]) {
        klog_warn("PCI: %02x:%02x.%u may not do DMA any more (its IOMMU stopped it); "
                  "bus mastering stays off", d->bus, d->slot, d->function);
        bus_master = false;
    }
    if (bus_master)
        set |= COMMAND_BUS_MASTER;
    set_command_bits(d, set, 0);
    if (i < device_count && intx_state[i] == PCI_INTX_NOT_ENABLED)
        intx_state[i] = PCI_INTX_OFF;
    if (i < device_count && enabled_by[i] == 0)
        enabled_by[i] = (uintptr_t)__builtin_return_address(0);
}

uintptr_t pci_enabled_by(const struct pci_device *d)
{
    size_t i = index_of(d);
    return i < device_count ? enabled_by[i] : 0;
}

void pci_intx(const struct pci_device *d, bool enabled)
{
    if (enabled)
        set_command_bits(d, 0, COMMAND_INTX_DISABLE);
    else
        set_command_bits(d, COMMAND_INTX_DISABLE, 0);
    size_t i = index_of(d);
    if (i < device_count)
        intx_state[i] = enabled ? PCI_INTX_ON : PCI_INTX_OFF;
}

void pci_stop_dma(const struct pci_device *d)
{
    set_command_bits(d, COMMAND_INTX_DISABLE, COMMAND_BUS_MASTER);
    size_t i = index_of(d);
    if (i < device_count)
        intx_state[i] = PCI_INTX_OFF;
}

void pci_forbid_dma(const struct pci_device *d, bool forbidden)
{
    size_t i = index_of(d);
    if (i < device_count)
        __atomic_store_n(&dma_forbidden[i], forbidden, __ATOMIC_RELEASE);
    if (forbidden)
        pci_stop_dma(d);
}

bool pci_dma_forbidden(const struct pci_device *d)
{
    size_t i = index_of(d);
    return i < device_count && __atomic_load_n(&dma_forbidden[i], __ATOMIC_ACQUIRE);
}

void pci_hold_off(const struct pci_device *d, bool held)
{
    size_t i = index_of(d);
    if (i < device_count)
        __atomic_store_n(&held_off[i], held, __ATOMIC_RELEASE);
}

bool pci_held_off(const struct pci_device *d)
{
    size_t i = index_of(d);
    return i < device_count && __atomic_load_n(&held_off[i], __ATOMIC_ACQUIRE);
}

void pci_set_powered_off(const struct pci_device *d, bool off)
{
    size_t i = index_of(d);
    if (i < device_count)
        __atomic_store_n(&powered_off[i], off, __ATOMIC_RELEASE);
}

bool pci_powered_off(const struct pci_device *d)
{
    return is_off(d);
}

enum pci_intx_state pci_intx_state(const struct pci_device *d)
{
    size_t i = index_of(d);
    return i < device_count ? (enum pci_intx_state)intx_state[i] : PCI_INTX_NOT_ENABLED;
}

bool pci_intx_disabled(const struct pci_device *d)
{
    return (pci_read16(d, PCI_COMMAND) & COMMAND_INTX_DISABLE) != 0;
}

bool pci_bus_master(const struct pci_device *d)
{
    return (pci_read16(d, PCI_COMMAND) & COMMAND_BUS_MASTER) != 0;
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
