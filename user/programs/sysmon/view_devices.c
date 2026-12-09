/*
 * view_devices.c - the Devices page: the hardware inventory as one
 * searchable list (category, name, detail), and the selected entry's
 * details on the right. devices_build() turns the inventory into those
 * rows; the report prints the same rows.
 *
 * Typing searches (case-insensitive, in every column and the details);
 * Escape clears the search; Up/Down/Page/Home/End move the selection.
 */
#include "sysmon.h"

/* ------------------------------------------------------- the row list -- */

struct builder {
    struct device_row *rows;
    size_t max, count;
    struct device_row *current;         /* NULL when past max */
    struct device_row spare;            /* written to when past max */
};

static struct device_row *row_add(struct builder *b, const char *category, const char *name)
{
    struct device_row *r = b->count < b->max ? &b->rows[b->count] : &b->spare;
    b->count++;
    memset(r, 0, sizeof *r);
    strlcpy(r->category, category, sizeof r->category);
    strlcpy(r->name, name[0] != '\0' ? name : "(no name)", sizeof r->name);
    b->current = r;
    return r;
}

static void PRINTF_FORMAT(2, 3) detail(struct device_row *r, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(r->detail, sizeof r->detail, format, args);
    va_end(args);
}

/* Append "Label: value\n" to the details (skipped when value is empty). */
static void PRINTF_FORMAT(3, 4) extra(struct device_row *r, const char *label,
                                      const char *format, ...)
{
    char value[200];
    va_list args;
    va_start(args, format);
    vsnprintf(value, sizeof value, format, args);
    va_end(args);
    if (value[0] == '\0')
        return;
    size_t n = strlen(r->extra);
    snprintf(r->extra + n, sizeof r->extra - n, "%s: %s\n", label, value);
}

static const char *or_dash(const char *s)
{
    return s != NULL && s[0] != '\0' ? s : "-";
}

static const char *serial_text(const char *serial, bool masked)
{
    return serial[0] != '\0' ? serial : masked ? "(root only)" : "-";
}

static void add_smbios(struct builder *b, const struct inventory *inv)
{
    const struct hwinfo_smbios *sm = &inv->smbios;
    bool masked = (sm->h.flags & HWINFO_FLAG_MASKED) != 0;
    char name[96];
    if (!(sm->flags & HWINFO_SMBIOS_PRESENT)) {
        struct device_row *r = row_add(b, "System", "System information (SMBIOS)");
        detail(r, "unavailable (%s)", inv->smbios_error[0] ? inv->smbios_error
                                      : sm->problem[0] ? sm->problem : "not present");
        return;
    }
    snprintf(name, sizeof name, "%s %s", sm->system_manufacturer, sm->system_product);
    struct device_row *r = row_add(b, "System", name);
    detail(r, "%s, version %s", chassis_name(sm->chassis_type), or_dash(sm->system_version));
    extra(r, "Manufacturer", "%s", sm->system_manufacturer);
    extra(r, "Product", "%s", sm->system_product);
    extra(r, "Version", "%s", sm->system_version);
    extra(r, "Family", "%s", sm->system_family);
    extra(r, "SKU", "%s", sm->system_sku);
    extra(r, "Chassis", "%s (type 0x%02x)", chassis_name(sm->chassis_type), sm->chassis_type);
    extra(r, "Serial number", "%s", serial_text(sm->system_serial, masked));
    bool uuid = false;
    for (int i = 0; i < 16; i++)
        uuid |= sm->system_uuid[i] != 0;
    if (uuid) {
        const uint8_t *u = sm->system_uuid;
        extra(r, "UUID", "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
              u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12],
              u[13], u[14], u[15]);
    } else {
        extra(r, "UUID", "%s", masked ? "(root only)" : "-");
    }
    extra(r, "SMBIOS", "version %u.%u, %u entries, %u bytes%s", sm->major, sm->minor,
          sm->structures, sm->table_length,
          (sm->flags & HWINFO_SMBIOS_DAMAGED) ? " (damaged: read up to the damage)" : "");

    if (sm->board_manufacturer[0] != '\0' || sm->board_product[0] != '\0') {
        snprintf(name, sizeof name, "%s %s", sm->board_manufacturer, sm->board_product);
        r = row_add(b, "System", name);
        detail(r, "mainboard, version %s", or_dash(sm->board_version));
        extra(r, "Manufacturer", "%s", sm->board_manufacturer);
        extra(r, "Product", "%s", sm->board_product);
        extra(r, "Version", "%s", sm->board_version);
        extra(r, "Serial number", "%s", serial_text(sm->board_serial, masked));
    }

    snprintf(name, sizeof name, "%s %s", sm->bios_vendor, sm->bios_version);
    r = row_add(b, "Firmware", name);
    detail(r, "released %s", or_dash(sm->bios_date));
    extra(r, "Vendor", "%s", sm->bios_vendor);
    extra(r, "Version", "%s", sm->bios_version);
    extra(r, "Date", "%s", sm->bios_date);
    if (sm->bios_major != 0xFF)
        extra(r, "BIOS release", "%u.%u", sm->bios_major, sm->bios_minor);
    if (sm->ec_major != 0xFF)
        extra(r, "Embedded controller", "firmware %u.%u", sm->ec_major, sm->ec_minor);
    if (sm->bios_rom_kb > 0)
        extra(r, "ROM size", "%u KiB", sm->bios_rom_kb);
    const struct hwinfo_system *sy = &inv->system;
    if (sy->firmware != 0)
        extra(r, "Started by", "%s", sy->firmware == HWINFO_FIRMWARE_UEFI ? "UEFI" : "BIOS");

    for (uint32_t i = 0; i < sm->memory_count && i < HWINFO_MEMORY_MAX; i++) {
        const struct hwinfo_memory_device *m = &sm->memory[i];
        if (m->size_mb == 0) {
            r = row_add(b, "Memory", m->locator);
            detail(r, "empty slot");
            extra(r, "Slot", "%s", m->locator);
            extra(r, "Bank", "%s", m->bank);
            continue;
        }
        snprintf(name, sizeof name, "%s %s %s", m->locator, m->manufacturer, m->part_number);
        r = row_add(b, "Memory", name);
        char size[32];
        format_bytes((uint64_t)m->size_mb << 20, size, sizeof size);
        unsigned mts = m->configured_mts ? m->configured_mts : m->speed_mts;
        if (mts > 0)
            detail(r, "%s %s, %u MT/s", size, memory_type_name(m->memory_type), mts);
        else
            detail(r, "%s %s", size, memory_type_name(m->memory_type));
        extra(r, "Slot", "%s", m->locator);
        extra(r, "Bank", "%s", m->bank);
        extra(r, "Size", "%s", size);
        extra(r, "Type", "%s (0x%02x)", memory_type_name(m->memory_type), m->memory_type);
        if (m->speed_mts > 0)
            extra(r, "Rated speed", "%u MT/s", m->speed_mts);
        if (m->configured_mts > 0)
            extra(r, "Running at", "%u MT/s", m->configured_mts);
        extra(r, "Width", "%u bits data, %u bits total", m->data_width, m->total_width);
        if (m->configured_mv > 0)
            extra(r, "Voltage", "%u.%03u V (rated %u.%03u - %u.%03u V)", m->configured_mv / 1000,
                  m->configured_mv % 1000, m->min_mv / 1000, m->min_mv % 1000,
                  m->max_mv / 1000, m->max_mv % 1000);
        extra(r, "Manufacturer", "%s", m->manufacturer);
        extra(r, "Part number", "%s", m->part_number);
        extra(r, "Serial number", "%s", serial_text(m->serial, masked));
    }
    if (inventory_smbios_battery(inv)) {
        snprintf(name, sizeof name, "%s %s", sm->battery_manufacturer, sm->battery_name);
        r = row_add(b, "Power", name);
        detail(r, "battery, %s (SMBIOS)", or_dash(sm->battery_chemistry));
        extra(r, "Chemistry", "%s", sm->battery_chemistry);
        if (sm->battery_design_mwh > 0)
            extra(r, "Design capacity", "%u mWh", sm->battery_design_mwh);
        if (sm->battery_design_mv > 0)
            extra(r, "Design voltage", "%u mV", sm->battery_design_mv);
    }
}

static void add_cpu(struct builder *b, const struct inventory *inv)
{
    const struct hwinfo_cpu *c = &inv->cpu;
    if (c->h.version == 0) {
        struct device_row *r = row_add(b, "Processor", "Processor");
        detail(r, "unavailable (%s)", or_dash(inv->cpu_error));
        return;
    }
    struct device_row *r = row_add(b, "Processor", c->brand);
    detail(r, "%u processors, family %u model 0x%02X stepping %u", c->cpus, c->family, c->model,
           c->stepping);
    extra(r, "Vendor", "%s", c->vendor);
    extra(r, "Signature", "family %u, model 0x%02X, stepping %u", c->family, c->model,
          c->stepping);
    extra(r, "Processors", "%u running", c->cpus);
    char layout[64];
    cpu_layout_text(c, layout, sizeof layout);
    if (layout[0] != '\0')
        extra(r, "Cores", "%s", layout);
    char vectors[128];
    cpu_vector_text(c, vectors, sizeof vectors);
    extra(r, "Vector registers", "%s", vectors);
    if (c->msr_valid & HWINFO_MSR_MICROCODE)
        extra(r, "Microcode", "0x%lx", (unsigned long)(c->microcode >> 32));
    if (c->tsc_hz > 0)
        extra(r, "TSC rate", "%lu.%03lu MHz", (unsigned long)(c->tsc_hz / 1000000),
              (unsigned long)(c->tsc_hz / 1000 % 1000));
    if (c->msr_valid & HWINFO_MSR_PLATFORM_INFO)
        extra(r, "Clocks", "base %u MHz, lowest %u MHz", ratio_base(c->platform_info) * 100,
              ratio_min(c->platform_info) * 100);
    if (c->msr_valid & HWINFO_MSR_TURBO_RATIOS)
        extra(r, "Turbo", "up to %u MHz (one core)", ratio_turbo_1core(c->turbo_ratio_limit) * 100);
    int tj = 0, offset = 0;
    if (cpu_tjmax(c, &tj, &offset))
        extra(r, "TjMax", "%d \xC2\xB0""C (offset %d)", tj, offset);
    if (c->hypervisor[0] != '\0')
        extra(r, "Hypervisor", "%s", c->hypervisor);
    extra(r, "Registers read", "%u of %u kinds", bit_count(c->msr_valid),
          bit_count(c->msr_tried));
}

static void add_storage(struct builder *b, const struct inventory *inv)
{
    char size[32];
    for (uint32_t i = 0; i < inv->nvme_count && i < NVME_MAX; i++) {
        const struct hwinfo_nvme *n = &inv->nvme[i];
        struct device_row *r = row_add(b, "Storage", n->model);
        format_bytes(n->size_bytes, size, sizeof size);
        detail(r, "%s, NVMe %u.%u, %s%s", or_dash(n->name), n->version >> 16,
               (n->version >> 8) & 0xFF, size,
               (n->flags & HWINFO_NVME_READ_ONLY) ? ", read-only" : "");
        extra(r, "Name", "%s", n->name);
        extra(r, "Model", "%s", n->model);
        extra(r, "Serial number", "%s", serial_text(n->serial, inv->root == false));
        extra(r, "Firmware", "%s", n->firmware);
        extra(r, "PCI address", "%s", n->pci);
        extra(r, "Size", "%s", size);
        extra(r, "Writes", "%s", (n->flags & HWINFO_NVME_READ_ONLY)
                                 ? "off (started without nvme=rw)" : "allowed (nvme=rw)");
        if (n->warning_temp_k > 0)
            extra(r, "Warning temperature", "%d \xC2\xB0""C", (int)n->warning_temp_k - 273);
        if (n->critical_temp_k > 0)
            extra(r, "Critical temperature", "%d \xC2\xB0""C", (int)n->critical_temp_k - 273);
        if (n->flags & HWINFO_NVME_DEAD)
            extra(r, "State", "stopped answering");
    }
    for (uint32_t i = 0; i < inv->disk_count && i < DISK_MAX; i++) {
        const struct disk_io *d = &inv->disks[i];
        char dname[DISK_NAME_MAX + 1];
        memcpy(dname, d->name, DISK_NAME_MAX);
        dname[DISK_NAME_MAX] = '\0';
        if (d->bus == DISK_BUS_NVME)
            continue;                   /* listed above, with its model */
        static const char *const buses[] = { "disk", "SATA disk", "NVMe disk", "USB disk",
                                             "memory disk" };
        struct device_row *r = row_add(b, "Storage", dname);
        format_bytes(d->sectors * 512, size, sizeof size);
        detail(r, "%s, %s%s", d->bus < 5 ? buses[d->bus] : "disk", size,
               (d->flags & DISK_READ_ONLY) ? ", read-only" : "");
        extra(r, "Bus", "%s", d->bus < 5 ? buses[d->bus] : "other");
        extra(r, "Size", "%s (%lu sectors)", size, (unsigned long)d->sectors);
        extra(r, "Errors", "%lu", (unsigned long)d->io_errors);
        extra(r, "Removable", "%s", (d->flags & DISK_REMOVABLE) ? "yes" : "no");
    }
    if (inv->disks_error[0] != '\0') {
        struct device_row *r = row_add(b, "Storage", "Disks");
        detail(r, "unavailable (%s)", inv->disks_error);
    }
}

static void add_pci(struct builder *b, const struct inventory *inv)
{
    if (inv->pci_error[0] != '\0') {
        struct device_row *r = row_add(b, "PCI", "PCI devices");
        detail(r, "unavailable (%s)", inv->pci_error);
        return;
    }
    char name[96];
    for (uint32_t i = 0; i < inv->pci.count && i < HWINFO_PCI_MAX; i++) {
        const struct hwinfo_pci_device *p = &inv->pci.devices[i];
        snprintf(name, sizeof name, "%s%s%s", p->vendor_name, p->vendor_name[0] ? " " : "",
                 p->class_name[0] ? p->class_name : "device");
        struct device_row *r = row_add(b, "PCI", name);
        detail(r, "%02x:%02x.%u  %04x:%04x  %s", p->bus, p->slot, p->function, p->vendor,
               p->device, p->driver[0] ? p->driver : "no driver");
        extra(r, "Address", "%02x:%02x.%u", p->bus, p->slot, p->function);
        extra(r, "Vendor:device", "%04x:%04x (%s)", p->vendor, p->device, or_dash(p->vendor_name));
        extra(r, "Subsystem", "%04x:%04x", p->subsystem_vendor, p->subsystem_device);
        extra(r, "Class", "%02x.%02x.%02x %s, revision %u", p->class_code, p->subclass,
              p->prog_if, p->class_name, p->revision);
        extra(r, "Driver", "%s", p->driver[0] ? p->driver : "none");
        extra(r, "Enabled by", "%s", or_dash(p->enabled_by));
        extra(r, "Interrupts", "%s%s", p->intx == HWINFO_INTX_ON ? "INTx, handled"
                                       : p->intx == HWINFO_INTX_POLLED ? "polled (INTx off)"
                                       : "no driver enabled them",
              p->irq_pin ? "" : " (no INTx pin)");
        extra(r, "Bus master", "%s", p->bus_master ? "yes (may do DMA)" : "no");
        extra(r, "IOMMU", "%s", iommu_state_name(p->iommu));
        for (int k = 0; k < 6; k++) {
            const struct hwinfo_pci_bar *bar = &p->bars[k];
            if (bar->size == 0)
                continue;
            char label[8], bsize[32];
            snprintf(label, sizeof label, "BAR %d", k);
            format_bytes(bar->size, bsize, sizeof bsize);
            extra(r, label, "%s 0x%lx, %s%s%s", (bar->flags & HWINFO_BAR_IO) ? "I/O" : "memory",
                  (unsigned long)bar->address, bsize,
                  (bar->flags & HWINFO_BAR_64BIT) ? ", 64-bit" : "",
                  (bar->flags & HWINFO_BAR_PREFETCH) ? ", prefetchable" : "");
        }
    }
}

static void add_usb(struct builder *b, const struct inventory *inv)
{
    if (inv->usb_error[0] != '\0') {
        struct device_row *r = row_add(b, "USB", "USB devices");
        detail(r, "unavailable (%s)", inv->usb_error);
        return;
    }
    char name[96];
    for (uint32_t i = 0; i < inv->usb.count && i < HWINFO_USB_MAX; i++) {
        const struct hwinfo_usb_device *u = &inv->usb.devices[i];
        const char *kind = (u->kinds & HWINFO_USB_KEYBOARD) ? "keyboard"
                         : (u->kinds & HWINFO_USB_MOUSE) ? "mouse"
                         : (u->kinds & HWINFO_USB_STORAGE) ? "storage"
                         : (u->kinds & HWINFO_USB_HID_OTHER) ? "input device"
                         : u->device_class == 0x09 ? "hub"
                         : u->device_class == 0xE0 ? "wireless (Bluetooth)" : "device";
        snprintf(name, sizeof name, "USB %s %04x:%04x", kind, u->vendor, u->product);
        struct device_row *r = row_add(b, "USB", name);
        detail(r, "controller %u port %u, %s", u->controller, u->port, usb_speed_name(u->speed));
        extra(r, "Vendor:product", "%04x:%04x", u->vendor, u->product);
        extra(r, "Class", "%02x.%02x.%02x", u->device_class, u->device_subclass,
              u->device_protocol);
        extra(r, "USB version", "%x.%02x", u->usb_version >> 8, u->usb_version & 0xFF);
        extra(r, "Device version", "%x.%02x", u->device_version >> 8, u->device_version & 0xFF);
        extra(r, "Port", "%u on controller %u (%s), slot %u", u->port, u->controller,
              or_dash(u->controller_pci), u->slot);
        extra(r, "Speed", "%s", usb_speed_name(u->speed));
        extra(r, "Disk", "%s", u->disk);
    }
}

static void add_other(struct builder *b, const struct inventory *inv)
{
    char text[64];
    for (uint32_t i = 0; i < inv->net_count && i < NET_ADAPTERS_MAX; i++) {
        const struct net_adapter_info *n = &inv->net[i];
        struct device_row *r = row_add(b, "Network", n->name);
        bool up = (n->flags & NET_ADAPTER_LINK_UP) != 0;
        if (n->flags & NET_ADAPTER_WIRELESS)
            detail(r, "%s, Wi-Fi, %s", n->ifname, up ? "connected" : "not connected");
        else if (up)
            detail(r, "%s, %u Mbit/s %s duplex", n->ifname, n->speed_mbps,
                   (n->flags & NET_ADAPTER_FULL_DUPLEX) ? "full" : "half");
        else
            detail(r, "%s, no link", n->ifname);
        extra(r, "Interface", "%s", n->ifname);
        extra(r, "Driver", "%s", n->driver);
        extra(r, "PCI address", "%s", n->location);
        format_mac(n->mac, !inv->root, text, sizeof text);
        extra(r, "MAC address", "%s", text);
        if (n->flags & NET_ADAPTER_IPV4)
            extra(r, "IPv4", "%u.%u.%u.%u%s", n->ipv4 >> 24, (n->ipv4 >> 16) & 0xFF,
                  (n->ipv4 >> 8) & 0xFF, n->ipv4 & 0xFF,
                  (n->flags & NET_ADAPTER_DHCP) ? " (DHCP)" : "");
        extra(r, "Interrupts", "%s", (n->flags & NET_ADAPTER_INTERRUPTS) ? "yes" : "polled");
        extra(r, "Link changes", "%lu", (unsigned long)n->link_changes);
    }
    if (inv->net_error[0] != '\0') {
        struct device_row *r = row_add(b, "Network", "Network adapters");
        detail(r, "unavailable (%s)", inv->net_error);
    }
    const struct net_wifi_status *w = &inv->wifi;
    if (inv->wifi_error[0] == '\0' && w->device[0] != '\0') {
        struct device_row *r = row_add(b, "Network", w->device);
        detail(r, "Wi-Fi: %s", or_dash(w->message));
        extra(r, "State", "%s", w->message);
        if (w->state == NET_WIFI_CONNECTED) {
            extra(r, "Network", "%s", w->ssid);
            extra(r, "Channel", "%u", w->channel);
            extra(r, "Signal", "%d dBm (quality %u %%)", w->signal_dbm, w->quality);
            format_mac(w->bssid, !inv->root, text, sizeof text);
            extra(r, "Access point", "%s", text);
        }
    }
    if (inv->audio_present) {
        struct device_row *r = row_add(b, "Audio", inv->audio.name);
        detail(r, "%u Hz, %u channels, %u bits, output %s", inv->audio.sample_rate,
               inv->audio.channels, inv->audio.bits, or_dash(inv->audio.output));
        extra(r, "Output", "%s", inv->audio.output);
        extra(r, "Volume", "%u %%%s", inv->audio.volume,
              (inv->audio.flags & AUDIO_FLAG_MUTED) ? " (muted)" : "");
        extra(r, "Volume control", "%s", (inv->audio.flags & AUDIO_FLAG_HW_VOLUME)
                                         ? "the codec's amplifier" : "in software");
    } else if (inv->audio_error[0] != '\0') {
        struct device_row *r = row_add(b, "Audio", "Sound");
        detail(r, "unavailable (%s)", inv->audio_error);
    }
    if (inv->display_error[0] == '\0' && inv->display.width > 0) {
        struct device_row *r = row_add(b, "Display", "Screen");
        detail(r, "%u x %u pixels", inv->display.width, inv->display.height);
        extra(r, "Size", "%u x %u pixels", inv->display.width, inv->display.height);
        if (inv->system.framebuffer_present)
            extra(r, "Set up by", "the bootloader (framebuffer, pitch %u bytes)",
                  inv->system.framebuffer_pitch);
    } else if (inv->display_error[0] != '\0') {
        struct device_row *r = row_add(b, "Display", "Screen");
        detail(r, "unavailable (%s)", inv->display_error);
    }
    if (inv->acpi.count > 0 || inv->acpi_error[0] != '\0') {
        struct device_row *r = row_add(b, "ACPI", "ACPI tables");
        if (inv->acpi_error[0] != '\0') {
            detail(r, "unavailable (%s)", inv->acpi_error);
        } else {
            detail(r, "%u tables, ACPI %s, OEM %s", inv->acpi.count,
                   inv->acpi.rsdp_revision >= 2 ? "2.0+" : "1.0", or_dash(inv->acpi.rsdp_oem));
            for (uint32_t i = 0; i < inv->acpi.count && i < HWINFO_ACPI_TABLES_MAX; i++) {
                const struct hwinfo_acpi_table *t = &inv->acpi.tables[i];
                char label[8], oem[8], id[9];
                snprintf(label, sizeof label, "%.4s", t->signature);
                memcpy(oem, t->oem_id, 6);
                oem[6] = '\0';
                memcpy(id, t->oem_table_id, 8);
                id[8] = '\0';
                for (int k = 0; label[k]; k++)
                    if ((unsigned char)label[k] < 0x20 || (unsigned char)label[k] > 0x7E)
                        label[k] = '?';
                for (int k = 0; oem[k]; k++)
                    if ((unsigned char)oem[k] < 0x20 || (unsigned char)oem[k] > 0x7E)
                        oem[k] = '?';
                for (int k = 0; id[k]; k++)
                    if ((unsigned char)id[k] < 0x20 || (unsigned char)id[k] > 0x7E)
                        id[k] = '?';
                extra(r, label, "rev %u, %u bytes, %s %s%s", t->revision, t->length, oem, id,
                      t->checksum_ok ? "" : ", BAD CHECKSUM");
            }
        }
    }
}

static const char *battery_state_text(uint32_t state)
{
    switch (state) {
    case HWINFO_POWER_STATE_DISCHARGING: return "discharging";
    case HWINFO_POWER_STATE_CHARGING:    return "charging";
    case HWINFO_POWER_STATE_FULL:        return "full";
    case HWINFO_POWER_STATE_IDLE:        return "not charging";
    default:                             return "unknown";
    }
}

/* The batteries and the charger, as the kernel's power service read them
 * from the firmware (_BST, _BIX/_BIF, _PSR). */
static void add_power(struct builder *b, const struct inventory *inv)
{
    struct device_row *r;
    if (!inv->power_valid) {
        r = row_add(b, "Power", "Battery, AC adapter");
        detail(r, "unavailable: no AML interpreter");
        extra(r, "Why", "they are read through the firmware's ACPI methods; the interpreter "
                        "is off (acpi=noaml) or failed to start");
        r = row_add(b, "Power", "Fans");
        detail(r, "controlled by the firmware; not read (K105)");
        return;
    }
    const struct hwinfo_power *p = &inv->power;
    bool any = false;
    for (uint32_t i = 0; i < p->battery_count && i < HWINFO_BATTERIES_MAX; i++) {
        const struct hwinfo_battery *bat = &p->batteries[i];
        if (!(bat->flags & HWINFO_BAT_PRESENT))
            continue;
        any = true;
        char name[64];
        strlcpy(name, "Battery", sizeof name);
        if (bat->model[0])
            snprintf(name, sizeof name, "%s%s%s", bat->manufacturer,
                     bat->manufacturer[0] ? " " : "", bat->model);
        r = row_add(b, "Power", name);
        if (bat->percent != HWINFO_POWER_UNKNOWN)
            detail(r, "battery, %u%%, %s", (bat->percent + 5) / 10,
                   battery_state_text(bat->state));
        else
            detail(r, "battery, %s", battery_state_text(bat->state));
        extra(r, "Firmware path", "%s", bat->path);
        if (bat->remaining_mwh != HWINFO_POWER_UNKNOWN)
            extra(r, "Remaining", "%u mWh", bat->remaining_mwh);
        if (bat->full_mwh != HWINFO_POWER_UNKNOWN)
            extra(r, "Full charge", "%u mWh", bat->full_mwh);
        if (bat->design_mwh != HWINFO_POWER_UNKNOWN)
            extra(r, "Design capacity", "%u mWh", bat->design_mwh);
        if (bat->wear != HWINFO_POWER_UNKNOWN)
            extra(r, "Wear", "%u.%u %% of the design capacity lost", bat->wear / 10,
                  bat->wear % 10);
        if (bat->rate_mw != HWINFO_POWER_UNKNOWN)
            extra(r, "Rate", "%u mW", bat->rate_mw);
        if (bat->minutes != HWINFO_POWER_UNKNOWN)
            extra(r, bat->state == HWINFO_POWER_STATE_CHARGING ? "Time to full" : "Time left",
                  "%u h %02u min", bat->minutes / 60, bat->minutes % 60);
        if (bat->voltage_mv != HWINFO_POWER_UNKNOWN)
            extra(r, "Voltage", "%u mV (design %u mV)", bat->voltage_mv,
                  bat->design_voltage_mv != HWINFO_POWER_UNKNOWN ? bat->design_voltage_mv : 0);
        if (bat->cycles != HWINFO_POWER_UNKNOWN)
            extra(r, "Cycles", "%u", bat->cycles);
        if (bat->warning_mwh != HWINFO_POWER_UNKNOWN && bat->low_mwh != HWINFO_POWER_UNKNOWN)
            extra(r, "Firmware levels", "warning %u mWh, low %u mWh", bat->warning_mwh,
                  bat->low_mwh);
        extra(r, "Technology", "%s", bat->technology);
        extra(r, "Serial number", "%s",
              serial_text(bat->serial, (p->h.flags & HWINFO_FLAG_MASKED) != 0));
        extra(r, "Reported as", "%s%s%s%s",
              (bat->flags & HWINFO_BAT_BIX) ? "_BIX" : (bat->flags & HWINFO_BAT_BIF) ? "_BIF" : "?",
              (bat->flags & HWINFO_BAT_UNIT_MA) ? ", mA/mAh" : ", mW/mWh",
              (bat->flags & HWINFO_BAT_CRITICAL) ? ", CRITICAL" : "",
              (bat->flags & HWINFO_BAT_READ_FAILED) ? ", last read failed" : "");
    }
    if (p->flags & HWINFO_POWER_AC_PRESENT) {
        r = row_add(b, "Power", "AC adapter");
        detail(r, (p->flags & HWINFO_POWER_AC_ONLINE) ? "plugged in" : "not plugged in");
    }
    if (p->flags & HWINFO_POWER_LID_PRESENT) {
        r = row_add(b, "Power", "Lid");
        detail(r, "%s; closing it %s", (p->flags & HWINFO_POWER_LID_OPEN) ? "open" : "closed",
               p->lid_action == HWINFO_LID_NOTHING ? "does nothing" : "shuts down");
    }
    if (!any && !(p->flags & HWINFO_POWER_AC_PRESENT)) {
        r = row_add(b, "Power", "Battery");
        detail(r, "none (a desktop, or a virtual machine)");
    }
    r = row_add(b, "Power", "Fans");
    detail(r, "controlled by the firmware (the EC); no speed to read (K105)");
}

size_t devices_build(const struct inventory *inv, struct device_row *rows, size_t max)
{
    struct builder b = { .rows = rows, .max = max };
    if (inv == NULL || inv->generation == 0)
        return 0;
    add_smbios(&b, inv);
    add_cpu(&b, inv);
    add_storage(&b, inv);
    add_other(&b, inv);
    add_power(&b, inv);
    add_usb(&b, inv);
    add_pci(&b, inv);
    return b.count;
}

/* -------------------------------------------------------------- page -- */

#define ROW_H        30
#define MAX_ROWS     320
#define SEARCH_H     LOOK_FIELD_H

static struct device_row rows[MAX_ROWS];
static size_t row_count;
static uint64_t rows_generation;
static uint16_t shown[MAX_ROWS];        /* indexes of the rows matching the search */
static size_t shown_count;
static char shown_search[48];
static uint64_t shown_generation;
static struct look_scrollbar device_bar;

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

/* Case-insensitive "needle in haystack" (ASCII; other bytes as they are). */
static bool contains(const char *hay, const char *needle)
{
    if (needle[0] == '\0')
        return true;
    for (; *hay != '\0'; hay++) {
        size_t i = 0;
        while (needle[i] != '\0' && lower(hay[i]) == lower(needle[i]))
            i++;
        if (needle[i] == '\0')
            return true;
    }
    return false;
}

static void refresh_rows(void)
{
    uint64_t gen = app.inv != NULL ? app.inv->generation : 0;
    if (gen != rows_generation) {
        size_t n = devices_build(app.inv, rows, MAX_ROWS);
        row_count = n > MAX_ROWS ? MAX_ROWS : n;
        rows_generation = gen;
    }
    if (shown_generation == gen && shown_generation != 0 &&
        strcmp(shown_search, app.search) == 0)
        return;
    shown_count = 0;
    for (size_t i = 0; i < row_count; i++) {
        const struct device_row *r = &rows[i];
        if (contains(r->category, app.search) || contains(r->name, app.search) ||
            contains(r->detail, app.search) || contains(r->extra, app.search))
            shown[shown_count++] = (uint16_t)i;
    }
    if (strcmp(shown_search, app.search) != 0) {
        app.device_scroll = 0;
        app.device_selected = shown_count > 0 ? 0 : -1;
    }
    if (app.device_selected >= (int)shown_count)
        app.device_selected = shown_count > 0 ? (int)shown_count - 1 : -1;
    strlcpy(shown_search, app.search, sizeof shown_search);
    shown_generation = gen;
}

struct device_layout {
    struct gfx_rect search, list, details;
};

static void device_layout(const struct layout *l, struct device_layout *d)
{
    struct gfx_rect b = l->body;
    d->search = gfx_rect_make(b.x + 12, b.y + 4, b.w > 380 ? 340 : b.w - 24, SEARCH_H);
    int32_t top = b.y + SEARCH_H + 14;
    int32_t h = b.y + b.h - top;
    if (h < 0) h = 0;
    if (b.w >= 760) {
        int32_t dw = b.w * 38 / 100;
        d->list = gfx_rect_make(b.x, top, b.w - dw - 12, h);
        d->details = gfx_rect_make(b.x + b.w - dw, top, dw, h);
    } else {
        int32_t dh = h * 40 / 100;
        d->list = gfx_rect_make(b.x, top, b.w, h - dh - 10);
        d->details = gfx_rect_make(b.x, top + h - dh, b.w, dh);
    }
}

static const char *category_color_name(const char *category, uint32_t *color)
{
    static const struct { const char *name; uint32_t color; } colors[] = {
        { "System", 0x2D7DD2 }, { "Firmware", 0x2D7DD2 }, { "Processor", 0xD2552D },
        { "Memory", 0x8E5BD2 }, { "Storage", 0x3CA06E }, { "Network", 0x2DB4C8 },
        { "Audio", 0xC8A02D }, { "Display", 0xC8A02D }, { "USB", 0x7A8A9A },
        { "PCI", 0x5A6A7A }, { "ACPI", 0x5A6A7A }, { "Power", 0xC8662D },
    };
    for (size_t i = 0; i < sizeof colors / sizeof colors[0]; i++)
        if (strcmp(colors[i].name, category) == 0) {
            uint32_t c = colors[i].color;
            *color = gfx_rgba((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF, 0x90);
            return category;
        }
    *color = gfx_rgba(0x60, 0x60, 0x60, 0x90);
    return category;
}

static void draw_details(struct gfx_surface *s, struct gfx_rect r)
{
    look_card(s, r);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, gfx_rect_inset(r, 1));
    if (app.device_selected < 0 || (size_t)app.device_selected >= shown_count) {
        gfx_draw_text_in(s, fonts.normal, gfx_rect_inset(r, 16), "Select a device to see its details",
                         GFX_ALIGN_CENTER, LOOK_TEXT_3);
        s->clip = saved;
        return;
    }
    const struct device_row *d = &rows[shown[app.device_selected]];
    int32_t x = r.x + 16, y = r.y + 12, w = r.w - 32;
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(x, y, w, 16), d->category, GFX_ALIGN_LEFT,
                     LOOK_TEXT_3);
    y += 18;
    y += gfx_draw_text_wrapped(s, fonts.medium, gfx_rect_make(x, y, w, r.y + r.h - y), d->name,
                               GFX_ALIGN_LEFT, LOOK_TEXT) + 4;
    y += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x, y, w, r.y + r.h - y), d->detail,
                               GFX_ALIGN_LEFT, LOOK_TEXT_2) + 10;
    look_separator(s, x, y, w);
    y += 10;
    int32_t label_w = w * 40 / 100;
    if (label_w > 150) label_w = 150;
    const char *p = d->extra;
    while (*p != '\0' && y < r.y + r.h - 8) {
        const char *end = strchr(p, '\n');
        size_t len = end != NULL ? (size_t)(end - p) : strlen(p);
        char line[256];
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = '\0';
        char *colon = strstr(line, ": ");
        if (colon != NULL) {
            *colon = '\0';
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x, y, label_w - 8, 20), line,
                             GFX_ALIGN_LEFT, LOOK_TEXT_3);
            int32_t used = gfx_draw_text_wrapped(s, fonts.normal,
                                                 gfx_rect_make(x + label_w, y + 2, w - label_w,
                                                               r.y + r.h - y),
                                                 colon + 2, GFX_ALIGN_LEFT, LOOK_TEXT);
            y += used > 18 ? used + 4 : 22;
        } else {
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x, y, w, 20), line, GFX_ALIGN_LEFT,
                             LOOK_TEXT);
            y += 22;
        }
        p = end != NULL ? end + 1 : p + len;
    }
    s->clip = saved;
}

void devices_draw(struct gfx_surface *s, const struct layout *l)
{
    refresh_rows();
    struct device_layout d;
    device_layout(l, &d);
    look_field(s, d.search, app.search, strlen(app.search), strlen(app.search),
               strlen(app.search), "Search devices (type)", app.search_focused ? LOOK_FOCUS : 0);
    icon_search(s, d.search.x + d.search.w - 24, d.search.y + 7, 16, LOOK_TEXT_3);
    char count[96];
    if (app.inv == NULL)
        snprintf(count, sizeof count, "Reading the inventory...");
    else if (app.search[0] != '\0')
        snprintf(count, sizeof count, "%zu of %zu devices \xC2\xB7 F5 reads again", shown_count,
                 row_count);
    else
        snprintf(count, sizeof count, "%zu devices \xC2\xB7 F5 reads again", row_count);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.search.x + d.search.w + 16, d.search.y,
                                                    l->body.x + l->body.w - d.search.x -
                                                    d.search.w - 28, d.search.h),
                     count, GFX_ALIGN_RIGHT, LOOK_TEXT_3);

    /* The list. */
    struct gfx_rect list = d.list;
    look_card(s, list);
    int64_t total = (int64_t)shown_count * ROW_H;
    struct gfx_rect inner = gfx_rect_make(list.x + 1, list.y + 4, list.w - 2 - LOOK_SCROLLBAR_SIZE,
                                          list.h - 8);
    scroll_by(&app.device_scroll, 0, total, inner.h);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, inner);
    int32_t cat_w = 84, detail_w = inner.w >= 560 ? inner.w * 42 / 100 : 0;
    size_t first = (size_t)(app.device_scroll / ROW_H);
    for (size_t i = first; i < shown_count; i++) {
        int32_t y = inner.y + (int32_t)((int64_t)i * ROW_H - app.device_scroll);
        if (y >= inner.y + inner.h)
            break;
        const struct device_row *row = &rows[shown[i]];
        struct gfx_rect rr = gfx_rect_make(inner.x + 4, y, inner.w - 8, ROW_H - 2);
        if ((int)i == app.device_selected)
            gfx_fill_round_rect(s, rr, 5, COLOR_SELECTED);
        else if ((int)i == app.device_hover)
            gfx_fill_round_rect(s, rr, 5, LOOK_HOVER);
        uint32_t pill;
        category_color_name(row->category, &pill);
        struct gfx_rect pr = gfx_rect_make(rr.x + 8, y + 6, cat_w - 12, ROW_H - 14);
        gfx_fill_round_rect(s, pr, 8, pill);
        gfx_draw_text_in(s, fonts.small, pr, row->category, GFX_ALIGN_CENTER, LOOK_TEXT);
        int32_t nx = rr.x + cat_w + 4;
        int32_t nw = rr.w - cat_w - 8 - (detail_w > 0 ? detail_w + 8 : 0);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(nx, y, nw, ROW_H - 2), row->name,
                         GFX_ALIGN_LEFT, LOOK_TEXT);
        if (detail_w > 0)
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(rr.x + rr.w - detail_w - 6, y,
                                                            detail_w, ROW_H - 2),
                             row->detail, GFX_ALIGN_LEFT,
                             strncmp(row->detail, "unavailable", 11) == 0 ||
                             strncmp(row->detail, "needs ACPI", 10) == 0 ||
                             strncmp(row->detail, "not read yet", 12) == 0 ? COLOR_NONE
                             : LOOK_TEXT_2);
    }
    if (shown_count == 0)
        gfx_draw_text_in(s, fonts.normal, inner, app.inv == NULL ? "Reading the inventory..."
                                                  : "No device matches the search",
                         GFX_ALIGN_CENTER, LOOK_TEXT_3);
    s->clip = saved;
    device_bar.rect = gfx_rect_make(list.x + list.w - LOOK_SCROLLBAR_SIZE - 2, inner.y,
                                    LOOK_SCROLLBAR_SIZE, inner.h);
    device_bar.vertical = true;
    device_bar.total = total;
    device_bar.visible = inner.h;
    device_bar.position = app.device_scroll;
    look_scrollbar_draw(s, &device_bar);

    draw_details(s, d.details);
}

static struct gfx_rect list_inner(const struct device_layout *d)
{
    return gfx_rect_make(d->list.x + 1, d->list.y + 4, d->list.w - 2 - LOOK_SCROLLBAR_SIZE,
                         d->list.h - 8);
}

static void ensure_visible(const struct layout *l)
{
    struct device_layout d;
    device_layout(l, &d);
    struct gfx_rect inner = list_inner(&d);
    if (app.device_selected < 0)
        return;
    int64_t top = (int64_t)app.device_selected * ROW_H;
    if (top < app.device_scroll)
        app.device_scroll = top;
    else if (top + ROW_H > app.device_scroll + inner.h)
        app.device_scroll = top + ROW_H - inner.h;
    if (app.device_scroll < 0)
        app.device_scroll = 0;
}

bool devices_pointer(const struct layout *l, const struct input_event *e)
{
    refresh_rows();
    struct device_layout d;
    device_layout(l, &d);
    struct gfx_rect inner = list_inner(&d);
    int64_t total = (int64_t)shown_count * ROW_H;
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool released = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool changed = false;
    if (app.dragging) {
        if (released) {
            app.dragging = false;
            device_bar.pressed = false;
            return true;
        }
        int64_t pos = look_scrollbar_position_at(&device_bar, e->y - app.drag_offset);
        return scroll_by(&app.device_scroll, pos - app.device_scroll, total, inner.h);
    }
    if (e->wheel != 0 && (gfx_rect_contains(d.list, e->x, e->y))) {
        changed |= scroll_by(&app.device_scroll, -(int64_t)e->wheel * ROW_H * 3, total, inner.h);
        if (!gfx_rect_contains(d.details, e->x, e->y))
            return changed;
    }
    enum look_scroll_part part = look_scrollbar_hit(&device_bar, e->x, e->y);
    if (part != device_bar.hot) {
        device_bar.hot = part;
        changed = true;
    }
    if (pressed && part != LOOK_SCROLL_NONE) {
        if (part == LOOK_SCROLL_THUMB) {
            app.dragging = true;
            device_bar.pressed = true;
            app.drag_offset = e->y - look_scrollbar_thumb(&device_bar).y;
        } else {
            changed |= scroll_by(&app.device_scroll,
                                 part == LOOK_SCROLL_PAGE_BACK ? -inner.h : inner.h, total, inner.h);
        }
        return true;
    }
    int hover = -1;
    if (gfx_rect_contains(inner, e->x, e->y)) {
        int64_t at = (int64_t)(e->y - inner.y) + app.device_scroll;
        if (at >= 0 && at / ROW_H < (int64_t)shown_count)
            hover = (int)(at / ROW_H);
    }
    if (hover != app.device_hover) {
        app.device_hover = hover;
        changed = true;
    }
    if (pressed) {
        bool focus = gfx_rect_contains(d.search, e->x, e->y) || hover >= 0;
        if (focus != app.search_focused) {
            app.search_focused = true;      /* typing always searches here */
            changed = true;
        }
        if (hover >= 0 && hover != app.device_selected) {
            app.device_selected = hover;
            changed = true;
        }
    }
    return changed;
}

bool devices_key(const struct layout *l, const struct input_event *e)
{
    refresh_rows();
    bool ctrl = (e->modifiers & (MOD_CTRL | MOD_ALT)) != 0;
    size_t len = strlen(app.search);
    struct device_layout d;
    device_layout(l, &d);
    int32_t page = list_inner(&d).h / ROW_H - 1;
    if (page < 1) page = 1;
    int sel = app.device_selected;
    int last = (int)shown_count - 1;
    switch (e->key) {
    case KEY_BACKSPACE:
        if (len == 0)
            return false;
        /* Remove one whole UTF-8 character. */
        while (len > 0 && ((unsigned char)app.search[len - 1] & 0xC0) == 0x80)
            len--;
        if (len > 0)
            len--;
        app.search[len] = '\0';
        refresh_rows();
        return true;
    case KEY_ESCAPE:
        if (len == 0)
            return false;
        app.search[0] = '\0';
        refresh_rows();
        return true;
    case KEY_DOWN:      sel = sel < 0 ? 0 : sel + 1; break;
    case KEY_UP:        sel = sel <= 0 ? 0 : sel - 1; break;
    case KEY_PAGE_DOWN: sel = sel < 0 ? 0 : sel + page; break;
    case KEY_PAGE_UP:   sel = sel - page; break;
    case KEY_HOME:      sel = 0; break;
    case KEY_END:       sel = last; break;
    default:
        if (!ctrl && e->codepoint >= 0x20 && e->codepoint != 0x7F) {
            char utf8[4];
            size_t n;
            uint32_t c = e->codepoint;
            if (c < 0x80) { utf8[0] = (char)c; n = 1; }
            else if (c < 0x800) { utf8[0] = (char)(0xC0 | (c >> 6));
                                  utf8[1] = (char)(0x80 | (c & 0x3F)); n = 2; }
            else if (c < 0x10000) { utf8[0] = (char)(0xE0 | (c >> 12));
                                    utf8[1] = (char)(0x80 | ((c >> 6) & 0x3F));
                                    utf8[2] = (char)(0x80 | (c & 0x3F)); n = 3; }
            else { utf8[0] = (char)(0xF0 | (c >> 18));
                   utf8[1] = (char)(0x80 | ((c >> 12) & 0x3F));
                   utf8[2] = (char)(0x80 | ((c >> 6) & 0x3F));
                   utf8[3] = (char)(0x80 | (c & 0x3F)); n = 4; }
            if (len + n >= sizeof app.search)
                return false;
            memcpy(app.search + len, utf8, n);
            app.search[len + n] = '\0';
            app.search_focused = true;
            refresh_rows();
            return true;
        }
        return false;
    }
    if (last < 0)
        return false;
    if (sel > last) sel = last;
    if (sel < 0) sel = 0;
    if (sel == app.device_selected)
        return false;
    app.device_selected = sel;
    ensure_visible(l);
    return true;
}
