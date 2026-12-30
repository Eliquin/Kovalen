/*
 * inventory.c - what the kernel already knows about the machine, put
 * into the shapes of abi/hwinfo.h for the System Monitor. See sensors.h.
 *
 * Nothing new is measured here: each driver keeps its own facts (the PCI
 * scan, the USB controller's devices, the NVMe disk's Identify answer and
 * health pages, the interrupt counters, the clock's calibration, the
 * IOMMU's fault log) and this file only asks for them and copies them.
 * The drivers' own functions take their locks; nothing here holds a lock
 * across another call.
 */
#include "boot/boot_timing.h"
#include "drivers/sensors/sensors.h"
#include "boot/verified_boot.h"
#include "drivers/acpi.h"
#include "drivers/pci.h"
#include "drivers/nvme.h"
#include "drivers/usb/xhci.h"
#include "drivers/timer.h"
#include "drivers/iommu/iommu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/tsc.h"
#include "arch/x86_64/irq_vector.h"
#include "arch/x86_64/cpu_idle.h"
#include "sync/mutex.h"
#include "boot/boot_info.h"
#include "boot/build_info.h"
#include "mm/mem_stats.h"
#include "lib/elf_symbols.h"
#include "lib/string.h"
#include "drivers/acpi/aml.h"
#include "lib/kprintf.h"

/* ---------------------------------------------------------------- ACPI -- */

void inventory_acpi(struct hwinfo_acpi *out)
{
    acpi_describe_tables(out);
    struct aml_summary aml;
    acpi_aml_summary(&aml);
    switch (aml.state) {
    case AML_OFF:       out->aml_state = HWINFO_AML_OFF; break;
    case AML_NO_TABLES: out->aml_state = HWINFO_AML_NO_TABLES; break;
    case AML_FAILED:    out->aml_state = HWINFO_AML_FAILED; break;
    case AML_RUNNING:   out->aml_state = HWINFO_AML_RUNNING; break;
    default:            out->aml_state = HWINFO_AML_NOT_STARTED; break;
    }
    out->aml_version = aml.version;
    out->aml_objects = aml.objects;
    out->aml_methods = aml.methods;
    out->aml_errors = aml.errors;
}

/* ----------------------------------------------------------------- PCI -- */

/*
 * The driver Kovalen has for a kind of device (the drivers look for them
 * the same way: by class, and for network cards by vendor and device).
 * Shown only when a driver actually enabled the device (pci_enabled_by);
 * the function that did it is shown next to it.
 */
const char *inventory_driver_for(uint16_t vendor, uint16_t device, uint8_t class_code,
                                 uint8_t subclass, uint8_t prog_if)
{
    if (class_code == 0x01 && subclass == 0x06 && prog_if == 0x01)
        return "ahci";
    if (class_code == 0x01 && subclass == 0x08 && prog_if == 0x02)
        return "nvme";
    if (class_code == 0x0C && subclass == 0x03 && prog_if == 0x30)
        return "xhci";
    if (class_code == 0x04 && subclass == 0x03)
        return "hda";
    if (class_code == 0x02 && vendor == 0x10EC && (device == 0x8168 || device == 0x8161 ||
                                                   device == 0x8136))
        return "rtl8168";
    if (class_code == 0x02 && vendor == 0x8086 && subclass == 0x80)
        return "iwlwifi";
    if (class_code == 0x02 && vendor == 0x8086)
        return "e1000";
    return "";
}

static uint8_t iommu_code(const struct pci_device *d)
{
    if (!iommu_active())
        return 0;
    switch (iommu_device_state(d)) {
    case IOMMU_DEVICE_PRIVATE:      return 1;
    case IOMMU_DEVICE_BLOCKED:      return 2;
    case IOMMU_DEVICE_PASSTHROUGH:  return 3;
    case IOMMU_DEVICE_UNTRANSLATED: return 4;
    }
    return 0;
}

void inventory_pci(struct hwinfo_pci *out)
{
    size_t count = pci_device_count();
    out->count = 0;
    for (size_t i = 0; i < count; i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d == NULL)
            continue;
        if (out->count >= HWINFO_PCI_MAX) {
            out->h.flags |= HWINFO_FLAG_TRUNCATED;
            break;
        }
        struct hwinfo_pci_device *p = &out->devices[out->count++];
        memset(p, 0, sizeof *p);
        p->bus = d->bus;
        p->slot = d->slot;
        p->function = d->function;
        p->header_type = d->header_type;
        p->vendor = d->vendor_id;
        p->device = d->device_id;
        /* Powered off (dgpu=off): its configuration space is not read. */
        bool off = pci_powered_off(d);
        if ((d->header_type & 0x7F) == 0 && !off) {
            /* Subsystem ids (offset 0x2C of a normal device): a READ of
             * configuration space, which changes nothing. */
            uint32_t sub = pci_read32(d, 0x2C);
            p->subsystem_vendor = (uint16_t)sub;
            p->subsystem_device = (uint16_t)(sub >> 16);
        }
        p->class_code = d->class_code;
        p->subclass = d->subclass;
        p->prog_if = d->prog_if;
        p->revision = d->revision;
        p->irq_line = d->irq_line;
        p->irq_pin = d->irq_pin;
        switch (pci_intx_state(d)) {
        case PCI_INTX_NOT_ENABLED: p->intx = HWINFO_INTX_NO_DRIVER; break;
        case PCI_INTX_OFF:         p->intx = HWINFO_INTX_POLLED; break;
        case PCI_INTX_ON:          p->intx = HWINFO_INTX_ON; break;
        }
        p->bus_master = !off && pci_bus_master(d);
        p->iommu = iommu_code(d);
        strlcpy(p->class_name, pci_class_name(d), sizeof p->class_name);
        const char *vendor = pci_vendor_name(d->vendor_id);
        strlcpy(p->vendor_name, vendor != NULL ? vendor : "", sizeof p->vendor_name);
        uintptr_t by = pci_enabled_by(d);
        if (off)
            strlcpy(p->driver, "off: dGPU off", sizeof p->driver);
        if (by != 0) {
            strlcpy(p->driver, inventory_driver_for(d->vendor_id, d->device_id, d->class_code,
                                                    d->subclass, d->prog_if),
                    sizeof p->driver);
            struct elf_symbol symbol;
            if (kernel_symbol_lookup(by, &symbol)) {
                size_t n = symbol.name_length < sizeof p->enabled_by - 1
                         ? symbol.name_length : sizeof p->enabled_by - 1;
                memcpy(p->enabled_by, symbol.name, n);
                p->enabled_by[n] = '\0';
            }
        }
        for (int b = 0; b < 6; b++) {
            p->bars[b].address = d->bars[b].address;
            p->bars[b].size = d->bars[b].size;
            p->bars[b].flags = (d->bars[b].is_io ? HWINFO_BAR_IO : 0) |
                               (d->bars[b].is_64bit ? HWINFO_BAR_64BIT : 0) |
                               (d->bars[b].prefetchable ? HWINFO_BAR_PREFETCH : 0);
        }
    }
}

/* ----------------------------------------------------- USB and NVMe -- */

void inventory_usb(struct hwinfo_usb *out)
{
    xhci_describe(out);
}

int inventory_nvme(uint32_t index, struct hwinfo_nvme *out)
{
    return nvme_describe(index, out, NVME_DESCRIBE_WAIT_MS);
}

/* ----------------------------------------------------------- interrupts -- */

void inventory_interrupts(struct hwinfo_interrupts *out)
{
    idt_irq_counts(out->irq, &out->spurious, &out->handled_mask);
    /* Version 4: when cpu_idle[] below is read (a kept copy for anyone
     * but root carries its own moment: syscall_hwinfo.c). */
    out->idle_sampled_us = timer_uptime_ns() / 1000;
    uint32_t n = 0;
    for (uint32_t i = 0; i < MAX_CPUS && n < HWINFO_CPUS_MAX; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || (i > 0 && !c->online))
            continue;
        out->cpus[n].timer_ticks = c->timer_ticks;
        out->cpus[n].ipis = c->ipis_received;
        out->cpus[n].shootdowns = c->shootdowns;
        /* Version 3: tickless idle (drivers/timer.c). */
        struct timer_cpu_stats ts;
        timer_cpu_stats(i, &ts);
        struct hwinfo_cpu_idle *idle = &out->cpu_idle[n];
        uint64_t slept_ns;
        cpu_idle_cpu_totals(i, &idle->sleeps, &slept_ns);
        idle->index = i;
        idle->ticks = ts.ticks;
        idle->sleep_us = slept_ns / 1000;
        idle->tickless_us = ts.nohz_ns / 1000;
        idle->flags = (ts.tickless ? HWINFO_CPU_IDLE_TICKLESS : 0) |
                      (ts.stopped ? HWINFO_CPU_IDLE_STOPPED : 0);
        n++;
    }
    out->cpu_count = n;

    /* Version 2: every source, message vectors included (an NVMe SSD, the
     * USB controller and the sound card interrupt by message now, so the
     * legacy lines above miss them). */
    static struct irq_stat stats[HWINFO_IRQ_SOURCES_MAX];     /* under stats_lock */
    static struct mutex stats_lock = MUTEX_INIT(stats_lock, "hwinfo interrupts");
    mutex_lock(&stats_lock);
    size_t total = irq_stats_snapshot(stats, HWINFO_IRQ_SOURCES_MAX);
    size_t count = total < HWINFO_IRQ_SOURCES_MAX ? total : HWINFO_IRQ_SOURCES_MAX;
    for (size_t i = 0; i < count; i++) {
        struct hwinfo_irq_source *s = &out->sources[i];
        strlcpy(s->name, stats[i].name, sizeof s->name);
        s->kind = (uint8_t)stats[i].kind;
        s->vector = stats[i].vector;
        s->line = stats[i].line;
        s->cpu = stats[i].cpu;
        s->count = stats[i].count;
    }
    mutex_unlock(&stats_lock);
    out->source_count = (uint32_t)count;
    out->source_total = (uint32_t)total;
    if (total > count)
        out->h.flags |= HWINFO_FLAG_TRUNCATED;
}

/* --------------------------------------------------------------- system -- */

void inventory_system(struct hwinfo_system *out)
{
    const struct boot_info *info = boot_info();
    strlcpy(out->kernel_name, kovalen_kernel_name, sizeof out->kernel_name);
    strlcpy(out->build_date, kovalen_build_date, sizeof out->build_date);
    strlcpy(out->build_commit, kovalen_build_commit, sizeof out->build_commit);
    strlcpy(out->bootloader, info->bootloader_name, sizeof out->bootloader);
    strlcpy(out->bootloader_version, info->bootloader_version, sizeof out->bootloader_version);
    strlcpy(out->clock, timer_clock_name(timer_clock_kind()), sizeof out->clock);
    const char *source = timer_tsc_rate_summary();
    strlcpy(out->tsc_source, source != NULL ? source : "", sizeof out->tsc_source);
    out->tsc_hz = timer_tsc_hz();
    out->firmware = info->firmware == BOOT_FIRMWARE_BIOS ? HWINFO_FIRMWARE_BIOS
                  : info->firmware == BOOT_FIRMWARE_UEFI32 ||
                    info->firmware == BOOT_FIRMWARE_UEFI64 ? HWINFO_FIRMWARE_UEFI : 0;
    out->framebuffer_present = info->framebuffer_present;
    if (info->framebuffer_present) {
        out->framebuffer_physical = info->framebuffer_physical;
        out->framebuffer_width = (uint32_t)info->framebuffer_width;
        out->framebuffer_height = (uint32_t)info->framebuffer_height;
        out->framebuffer_pitch = (uint32_t)info->framebuffer_pitch;
    }
    struct iommu_stats iommu;
    iommu_get_stats(&iommu);
    out->iommu_active = iommu_active();
    out->iommu_units = (uint32_t)iommu.units;
    out->iommu_translating = (uint32_t)iommu.units_translating;
    out->iommu_private = (uint32_t)iommu.devices_private;
    out->iommu_blocked = (uint32_t)iommu.devices_blocked;
    out->iommu_passthrough = (uint32_t)iommu.devices_passthrough;
    out->iommu_untranslated = (uint32_t)iommu.devices_untranslated;
    out->iommu_faults = iommu.faults;
    out->iommu_faults_not_logged = iommu.faults_not_logged;
    struct iommu_fault fault;
    if (iommu_last_fault(&fault)) {
        out->iommu_has_fault = 1;
        out->iommu_last_fault_address = fault.address;
        out->iommu_last_fault_bus = fault.bus;
        out->iommu_last_fault_devfn = fault.devfn;
        out->iommu_last_fault_reason = fault.reason;
        strlcpy(out->iommu_last_fault_text, iommu_fault_reason_name(fault.reason),
                sizeof out->iommu_last_fault_text);
    }
    struct mem_summary memory;
    mem_stats_summary(&memory);
    out->memory_reported = memory.ram_reported;

    uint32_t n = 0;
    for (uint32_t i = 0; i < MAX_CPUS && n < HWINFO_CPUS_MAX; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || (i > 0 && !c->online))
            continue;
        struct hwinfo_tsc_sync *t = &out->tsc[n++];
        t->offset = c->tsc_offset;
        t->error = c->tsc_sync_error;
        t->adjusted = c->tsc_adjusted;
        t->repairs = c->tsc_adjust_repairs;
        t->state = c->tsc_sync_state;
        t->adjust_choice = c->tsc_adjust_choice;
    }
    out->tsc_count = n;
    out->cpus = n;

    /* Version 2: Secure Boot and the boot files' hashes. */
    const struct verified_boot_status *vb = verified_boot_status();
    switch (vb->secure_boot.state) {
    case SECURE_BOOT_NOT_UEFI:   out->secure_boot = HWINFO_SECURE_BOOT_NOT_UEFI;   break;
    case SECURE_BOOT_OFF:        out->secure_boot = HWINFO_SECURE_BOOT_OFF;        break;
    case SECURE_BOOT_ON:         out->secure_boot = HWINFO_SECURE_BOOT_ON;         break;
    case SECURE_BOOT_SETUP_MODE: out->secure_boot = HWINFO_SECURE_BOOT_SETUP_MODE; break;
    case SECURE_BOOT_UNKNOWN:    out->secure_boot = HWINFO_SECURE_BOOT_UNKNOWN;    break;
    }
    out->shim_validation = vb->secure_boot.shim_validation;
    out->boot_hashes = vb->hashes == BOOT_HASH_OK     ? HWINFO_BOOT_HASH_OK
                     : vb->hashes == BOOT_HASH_FAILED ? HWINFO_BOOT_HASH_FAILED
                                                      : HWINFO_BOOT_HASH_NONE;
    out->boot_files_checked = vb->checked;
    out->boot_files_mismatched = vb->mismatched;
    out->boot_files_unlisted = vb->unlisted;
    out->boot_kernel_checked = vb->kernel_checked;
    strlcpy(out->secure_boot_note, vb->secure_boot.problem, sizeof out->secure_boot_note);
    strlcpy(out->boot_first_problem, vb->first_problem, sizeof out->boot_first_problem);
    const struct boot_policy_result *bp = &vb->policy;
    out->boot_policy = bp->policy == BOOT_POLICY_RELEASE ? HWINFO_BOOT_POLICY_RELEASE
                                                         : HWINFO_BOOT_POLICY_DEVELOPMENT;
    out->boot_policy_built = boot_policy_built() == BOOT_POLICY_RELEASE
                                 ? HWINFO_BOOT_POLICY_RELEASE : HWINFO_BOOT_POLICY_DEVELOPMENT;
    switch (bp->verdict) {
    case BOOT_VERDICT_MET:       out->boot_policy_verdict = HWINFO_BOOT_VERDICT_MET;       break;
    case BOOT_VERDICT_DEGRADED:  out->boot_policy_verdict = HWINFO_BOOT_VERDICT_DEGRADED;  break;
    case BOOT_VERDICT_UNCHECKED: out->boot_policy_verdict = HWINFO_BOOT_VERDICT_UNCHECKED; break;
    case BOOT_VERDICT_RESCUE:    out->boot_policy_verdict = HWINFO_BOOT_VERDICT_RESCUE;    break;
    }
    out->boot_files_missing = bp->missing;
    out->boot_critical_problems = bp->critical_problems;
    out->boot_files_left_out = bp->left_out;
    out->boot_would_rescue = bp->fails_closed;

    /* Version 3: the boot menu entry's options, as in effect (a release
     * kernel leaves out the ones it ignored). */
    char options[BOOT_CMDLINE_MAX];
    boot_options_in_effect(options, sizeof options);
    strlcpy(out->boot_options, options, sizeof out->boot_options);

    /* Version 4: the boot's steps. */
    boot_steps_get(out->boot_step_ms);
}
