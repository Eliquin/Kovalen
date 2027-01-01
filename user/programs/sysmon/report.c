/*
 * report.c - the System Monitor's text report. See sysmon.h.
 *
 * One plain-text file someone can attach to a bug report or compare
 * between two days: the verdict and the findings, every sensor with its
 * current/min/max/average values, range, status and where the range came
 * from, the event log, and the inventory. Serial numbers, UUIDs and MAC
 * addresses appear only when root made it (the kernel hands them out to
 * root only; for anyone else they are blank and the report says so).
 */
#include "sysmon.h"

const char *chassis_name(uint8_t type)
{
    switch (type) {
    case 0x03: return "desktop";
    case 0x04: return "low-profile desktop";
    case 0x06: return "mini tower";
    case 0x07: return "tower";
    case 0x08: return "portable";
    case 0x09: return "laptop";
    case 0x0A: return "notebook";
    case 0x0E: return "sub-notebook";
    case 0x1E: return "tablet";
    case 0x1F: return "convertible";
    case 0x20: return "detachable";
    case 0x23: return "mini PC";
    case 0x01: return "other";
    default:   return "unknown";
    }
}

const char *memory_type_name(uint8_t type)
{
    switch (type) {
    case 0x12: return "DDR";
    case 0x13: return "DDR2";
    case 0x18: return "DDR3";
    case 0x1A: return "DDR4";
    case 0x1B: return "LPDDR";
    case 0x1C: return "LPDDR2";
    case 0x1D: return "LPDDR3";
    case 0x1E: return "LPDDR4";
    case 0x22: return "DDR5";
    case 0x23: return "LPDDR5";
    case 0x07: return "RAM";
    default:   return "unknown";
    }
}

const char *usb_speed_name(uint8_t speed)
{
    switch (speed) {
    case 1:  return "full speed (12 Mbit/s)";
    case 2:  return "low speed (1.5 Mbit/s)";
    case 3:  return "high speed (480 Mbit/s)";
    case 4:  return "SuperSpeed (5 Gbit/s)";
    case 5:  return "SuperSpeed+ (10 Gbit/s)";
    default: return "unknown speed";
    }
}

const char *iommu_state_name(uint8_t code)
{
    switch (code) {
    case 1:  return "isolated (private)";
    case 2:  return "blocked";
    case 3:  return "pass-through";
    case 4:  return "not translated";
    default: return "no IOMMU";
    }
}

void nvme_warning_names(uint8_t bits, char *out, size_t size)
{
    static const char *const names[] = {
        "spare below threshold", "temperature out of range", "reliability degraded",
        "read-only", "volatile backup failed", "persistent memory read-only",
    };
    size_t o = 0;
    out[0] = '\0';
    for (int i = 0; i < 6; i++)
        if (bits & (1u << i))
            o += snprintf(out + o, o < size ? size - o : 0, "%s%s", o ? ", " : "", names[i]);
    if (bits == 0)
        snprintf(out, size, "none");
}

const char *wd_kind_name(uint32_t kind)
{
    switch (kind) {
    case HWINFO_WD_THROTTLE:   return "Throttling";
    case HWINFO_WD_MCE:        return "Machine check";
    case HWINFO_WD_LOCKUP:     return "Soft lockup";
    case HWINFO_WD_HUNG:       return "Hung thread";
    case HWINFO_WD_STORM:      return "Interrupt storm";
    case HWINFO_WD_NVME:       return "NVMe warning";
    case HWINFO_WD_SUPPRESSED: return "Not logged";
    default:                   return "Watchdog";
    }
}

const char *irq_kind_name(uint8_t kind)
{
    switch (kind) {
    case HWINFO_IRQ_LEGACY: return "legacy";
    case HWINFO_IRQ_MSI:    return "MSI";
    case HWINFO_IRQ_MSIX:   return "MSI-X";
    case HWINFO_IRQ_OTHER:  return "message";
    default:                return "?";
    }
}

/* --------------------------------------------------------- the writer -- */

struct writer {
    char  *out;
    size_t size, length;
};

static void put(struct writer *w, const char *format, ...) PRINTF_FORMAT(2, 3);

static void put(struct writer *w, const char *format, ...)
{
    if (w->length + 1 >= w->size)
        return;
    va_list args;
    va_start(args, format);
    size_t n = vsnprintf(w->out + w->length, w->size - w->length, format, args);
    va_end(args);
    w->length += n;
    if (w->length >= w->size)
        w->length = w->size - 1;
}

static void heading(struct writer *w, const char *title)
{
    put(w, "\n%s\n", title);
    for (size_t i = 0; title[i] != '\0'; i++)
        put(w, "-");
    put(w, "\n");
}

static void date_text(int64_t unix_time, char *out, size_t size)
{
    if (unix_time <= 0) {
        snprintf(out, size, "unknown");
        return;
    }
    struct date_time dt;
    time_from_unix(unix_time, &dt);
    snprintf(out, size, "%d-%02u-%02u %02u:%02u:%02u", (int)dt.year, dt.month, dt.day, dt.hour,
             dt.minute, dt.second);
}

static void part_verdict(struct writer *w, const struct snapshot *snap,
                       const struct inventory *inv)
{
    char text[160] __attribute__((unused)), a[40] __attribute__((unused)),
         b[40] __attribute__((unused)), c[40] __attribute__((unused)),
         d[40] __attribute__((unused)), line[200] __attribute__((unused));
    (void)snap; (void)inv;
    heading(w, "Verdict");
    put(w, "%s\n", verdict_name((enum verdict)snap->verdict));
    for (uint32_t i = 0; i < snap->finding_count; i++) {
        const struct finding *f = &snap->findings[i];
        put(w, "  [%-16s] %s: %s\n      %s\n", severity_name((enum severity)f->severity),
            f->area, f->title, f->detail);
    }
}

static void part_sensors(struct writer *w, const struct snapshot *snap,
                       const struct inventory *inv)
{
    char text[160] __attribute__((unused)), a[40] __attribute__((unused)),
         b[40] __attribute__((unused)), c[40] __attribute__((unused)),
         d[40] __attribute__((unused)), line[200] __attribute__((unused));
    (void)snap; (void)inv;
    heading(w, "Sensors");
    put(w, "%-32s %14s %14s %14s %14s  %-24s %-14s %s\n", "Sensor", "Current", "Min", "Max",
        "Average", "Expected", "Status", "Range source");
    for (uint32_t g = 0; g < snap->group_count; g++) {
        put(w, "\n%s%s%s\n", snap->groups[g].name, snap->groups[g].detail[0] ? " - " : "",
            snap->groups[g].detail);
        for (uint32_t i = 0; i < snap->sensor_count; i++) {
            const struct sensor *sen = &snap->sensors[i];
            if (sen->group != g)
                continue;
            if (!sen->valid) {
                put(w, "  %-30s %14s  unavailable (%s)\n", sen->name, "n/a", sen->reason);
                continue;
            }
            format_value((enum unit)sen->unit, sen->value, a, sizeof a);
            if (sen->has_stats) {
                format_value((enum unit)sen->unit, sen->min, b, sizeof b);
                format_value((enum unit)sen->unit, sen->max, c, sizeof c);
                format_value((enum unit)sen->unit, sen->avg, d, sizeof d);
            } else {
                b[0] = c[0] = d[0] = '\0';
            }
            if (sen->unit == UNIT_FLAG)
                d[0] = '\0';            /* an average of yes/no means nothing */
            format_range(&sen->range, (enum unit)sen->unit, text, sizeof text);
            put(w, "  %-30s %14s %14s %14s %14s  %-24s %-14s %s\n", sen->name, a, b, c, d,
                text[0] ? text : "-", status_name((enum status)sen->status),
                sen->range.source[0] ? sen->range.source : "-");
        }
    }
}

static void part_events(struct writer *w, const struct snapshot *snap,
                       const struct inventory *inv)
{
    char text[160] __attribute__((unused)), a[40] __attribute__((unused)),
         b[40] __attribute__((unused)), c[40] __attribute__((unused)),
         d[40] __attribute__((unused)), line[200] __attribute__((unused));
    (void)snap; (void)inv;
    heading(w, "Events (sensors leaving or returning to their range)");
    if (snap->event_count == 0)
        put(w, "None since the start or the last reset.\n");
    for (uint32_t i = 0; i < snap->event_count; i++) {
        const struct event *e = &snap->events[i];
        date_text(e->unix_time, text, sizeof text);
        format_value((enum unit)e->unit, e->value, a, sizeof a);
        put(w, "  %s  %-40s %s -> %s at %s\n", text, e->name,
            status_name((enum status)e->from), status_name((enum status)e->to), a);
    }
}

static void part_watchdog(struct writer *w, const struct snapshot *snap,
                       const struct inventory *inv)
{
    char text[160] __attribute__((unused)), a[40] __attribute__((unused)),
         b[40] __attribute__((unused)), c[40] __attribute__((unused)),
         d[40] __attribute__((unused)), line[200] __attribute__((unused));
    (void)snap; (void)inv;
    heading(w, "Kernel watchdog");
    if (!snap->wd_valid) {
        put(w, "Not available: this kernel does not answer HWINFO_WATCHDOG.\n");
    } else {
        put(w, "Looked %lu times; %lu event(s) since the start.\n",
            (unsigned long)snap->wd_rounds, (unsigned long)snap->wd_total);
        put(w, "Counts:       throttling %lu, machine checks %lu (corrected %lu, %u banks), "
            "soft lockups %lu, hung threads %lu, interrupt storms %lu, NVMe warnings %lu, "
            "not logged %lu\n",
            (unsigned long)snap->wd_counts[HWINFO_WD_THROTTLE],
            (unsigned long)snap->wd_counts[HWINFO_WD_MCE], (unsigned long)snap->wd_mca_corrected,
            snap->wd_mca_banks, (unsigned long)snap->wd_counts[HWINFO_WD_LOCKUP],
            (unsigned long)snap->wd_counts[HWINFO_WD_HUNG],
            (unsigned long)snap->wd_counts[HWINFO_WD_STORM],
            (unsigned long)snap->wd_counts[HWINFO_WD_NVME],
            (unsigned long)snap->wd_counts[HWINFO_WD_SUPPRESSED]);
        put(w, "Thresholds:   soft lockup %u s, hung thread %u s, interrupt storm %u/s%s\n",
            snap->wd_lockup_s, snap->wd_hung_s, snap->wd_storm_per_s,
            (snap->wd_active & HWINFO_WD_ACTIVE(HWINFO_WD_THROTTLE)) ? ""
                : "; throttling not readable here");
        for (uint32_t i = 0; i < snap->wd_count; i++) {
            const struct wd_event *e = &snap->wd_events[i];
            format_duration(e->uptime_ms, a, sizeof a);
            put(w, "  +%-12s %-16s %s\n", a, wd_kind_name(e->kind), e->text);
        }
    }
}

static void part_interrupts(struct writer *w, const struct snapshot *snap,
                       const struct inventory *inv)
{
    char text[160] __attribute__((unused)), a[40] __attribute__((unused)),
         b[40] __attribute__((unused)), c[40] __attribute__((unused)),
         d[40] __attribute__((unused)), line[200] __attribute__((unused));
    (void)snap; (void)inv;
    heading(w, "Interrupts by source");
    if (snap->irq_source_count == 0) {
        put(w, "Not available: this kernel lists only the legacy lines (see Sensors).\n");
    } else {
        put(w, "  %-32s %-8s %6s %4s %14s %12s\n", "Source", "Kind", "Vector", "CPU", "Count",
            "Per second");
        for (uint32_t i = 0; i < snap->irq_source_count; i++) {
            const struct irq_source *src = &snap->irq_sources[i];
            if (src->rate >= 0)
                snprintf(a, sizeof a, "%ld", (long)(src->rate / 1000));
            else
                snprintf(a, sizeof a, "-");
            put(w, "  %-32s %-8s %6u %4u %14lu %12s\n", src->name, irq_kind_name(src->kind),
                src->vector, src->cpu, (unsigned long)src->count, a);
        }
        if (snap->irq_source_total > snap->irq_source_count)
            put(w, "  (%u more not listed)\n", snap->irq_source_total - snap->irq_source_count);
        if (snap->irq_coarse)
            put(w, "  (counts and rates in steps of 16: exact only for root)\n");
    }
}

static void part_drivers(struct writer *w, const struct snapshot *snap,
                       const struct inventory *inv)
{
    char text[160] __attribute__((unused)), a[40] __attribute__((unused)),
         b[40] __attribute__((unused)), c[40] __attribute__((unused)),
         d[40] __attribute__((unused)), line[200] __attribute__((unused));
    (void)snap; (void)inv;
    heading(w, "Drivers");
    if (!snap->drivers_valid) {
        put(w, "Not available: this kernel does not answer HWINFO_DRIVERS.\n");
    } else {
        drivers_summary(snap->drivers, snap->driver_count, line, sizeof line);
        put(w, "%s\n", line);
        for (uint32_t i = 0; i < snap->driver_count; i++) {
            const struct hwinfo_driver *d = &snap->drivers[i];
            char devices[160];
            driver_devices_text(d, devices, sizeof devices);
            put(w, "  %-10s %-12s %-10s %-44s %s\n", d->name, driver_kind_name(d->kind),
                driver_state_name(d->state), d->what, devices);
            if (d->state == HWINFO_DRIVER_RUNNING && d->failures > 0)
                put(w, "  %-10s %u device(s) could not be started; the last: %s\n", "",
                    d->failures, d->message);
        }
    }
}

static void part_services(struct writer *w, const struct snapshot *snap,
                       const struct inventory *inv)
{
    char text[160] __attribute__((unused)), a[40] __attribute__((unused)),
         b[40] __attribute__((unused)), c[40] __attribute__((unused)),
         d[40] __attribute__((unused)), line[200] __attribute__((unused));
    (void)snap; (void)inv;
    heading(w, "Services");
    if (!snap->services_read) {
        put(w, "Not asked yet.\n");
    } else if (snap->services_error == -ENOENT) {
        put(w, "No service manager: initk is not running (a rescue boot or the kernel's "
            "tests).\n");
    } else if (snap->services_error < 0) {
        put(w, "initk could not be asked: %s.\n", error_name(snap->services_error));
    } else {
        services_summary(snap->services, snap->service_count, snap->service_total, line,
                         sizeof line);
        put(w, "%s\n", line);
        for (uint32_t i = 0; i < snap->service_count; i++) {
            const struct init_service_brief *sv = &snap->services[i];
            put(w, "  %-16s %-10s %3u restart%s%s%s\n", sv->name, init_state_text(sv->state),
                sv->restarts, sv->restarts == 1 ? " " : "s",
                (sv->flags & INIT_SERVICE_CRITICAL) ? "  critical" : "",
                (sv->flags & INIT_SERVICE_PROTECTED) ? "  protected" : "");
        }
    }
}

/* The AML interpreter, in one line: "AML: 1234 objects, 456 methods,
 * errors 0 (ACPICA 20260930)". */
static const char *aml_text(const struct inventory *inv, char *out, size_t size)
{
    const struct hwinfo_acpi *a = &inv->acpi;
    if (a->h.size < sizeof *a) {
        snprintf(out, size, "AML not reported by this kernel");
        return out;
    }
    switch (a->aml_state) {
    case HWINFO_AML_RUNNING:
        snprintf(out, size, "AML: %lu objects, %lu methods, errors %lu (ACPICA %x)",
                 a->aml_objects, a->aml_methods, a->aml_errors, a->aml_version);
        break;
    case HWINFO_AML_OFF:
        snprintf(out, size, "AML off (boot option acpi=noaml)");
        break;
    case HWINFO_AML_FAILED:
        snprintf(out, size, "AML interpreter failed to start (see the log)");
        break;
    case HWINFO_AML_NO_TABLES:
        snprintf(out, size, "no ACPI tables");
        break;
    default:
        snprintf(out, size, "AML not started");
        break;
    }
    return out;
}

/* The processor's power management, in a few lines (`hw`, the report). */
static void cpu_power_lines(struct writer *w, const struct snapshot *snap)
{
    if (snap == NULL || !snap->cpu_power_valid)
        return;
    const struct hwinfo_cpu_power *c = &snap->cpu_power;
    put(w, "Power mode:   %s", cpu_profile_name(c->profile));
    if (c->profile != c->profile_chosen)
        put(w, " (on battery; chosen %s)", cpu_profile_name(c->profile_chosen));
    put(w, "; Power saver on battery %s\n", c->saver_on_battery ? "on" : "off");
    put(w, "Speed Shift:  %s", !(c->flags & HWINFO_CPUPM_HWP) ? "not on this processor"
                               : (c->flags & HWINFO_CPUPM_HWP_ON) ? "on" : "off");
    if (c->flags & HWINFO_CPUPM_NOHWP)
        put(w, " (boot option nohwp)");
    if (c->hwp_highest != 0)
        put(w, ", performance %u-%u (efficient %u, guaranteed %u), request %u-%u EPP 0x%02x",
            c->hwp_lowest, c->hwp_highest, c->hwp_efficient, c->hwp_guaranteed, c->req_min,
            c->req_max, c->req_epp);
    put(w, "; %u of %u processors\n", c->cpus_applied, c->cpus_online);
    put(w, "Idle states:  %s:", c->idle_source == HWINFO_IDLE_CST ? "the firmware's _CST"
                                : c->idle_source == HWINFO_IDLE_CPUID ? "CPUID" : "hlt only");
    uint64_t total = 0;
    for (uint32_t i = 0; i < c->cstate_count && i < HWINFO_CSTATES_MAX; i++)
        total += c->cstates[i].residency_us;
    for (uint32_t i = 0; i < c->cstate_count && i < HWINFO_CSTATES_MAX; i++) {
        char name[8];
        memcpy(name, c->cstates[i].name, sizeof name);
        name[sizeof name - 1] = '\0';
        uint64_t share = total ? c->cstates[i].residency_us * 1000 / total : 0;
        put(w, " %s %lu.%lu%%", name, (unsigned long)(share / 10), (unsigned long)(share % 10));
    }
    put(w, " of the time asleep%s%s\n", (c->flags & HWINFO_CPUPM_IDLE_HALT) ? " (idle=halt)" : "",
        (c->flags & HWINFO_CPUPM_ARAT) ? "" : " (no ARAT)");
}

static void part_board(struct writer *w, const struct snapshot *snap,
                       const struct inventory *inv)
{
    char text[160] __attribute__((unused)), a[40] __attribute__((unused)),
         b[40] __attribute__((unused)), c[40] __attribute__((unused)),
         d[40] __attribute__((unused)), line[200] __attribute__((unused));
    (void)snap; (void)inv;
    heading(w, "Computer");
    if (inv == NULL || inv->generation == 0) {
        put(w, "Not read.\n");
        return;
    }
    const struct hwinfo_smbios *sm = &inv->smbios;
    if (sm->flags & HWINFO_SMBIOS_PRESENT) {
        put(w, "Computer:     %s %s (%s)", sm->system_manufacturer, sm->system_product,
            chassis_name(sm->chassis_type));
        if (sm->system_version[0] != '\0')
            put(w, ", version %s", sm->system_version);
        if (sm->system_family[0] != '\0')
            put(w, ", family %s", sm->system_family);
        put(w, "\n");
        put(w, "Serial:       %s\n", sm->system_serial[0] ? sm->system_serial
                                       : (sm->h.flags & HWINFO_FLAG_MASKED) ? "(root only)" : "-");
        if (sm->board_manufacturer[0] != '\0' || sm->board_product[0] != '\0')
            put(w, "Board:        %s %s %s\n", sm->board_manufacturer, sm->board_product,
                sm->board_version);
        put(w, "Firmware:     %s %s (%s)", sm->bios_vendor, sm->bios_version, sm->bios_date);
        if (sm->bios_major != 0xFF && (sm->bios_major | sm->bios_minor) != 0)
            put(w, ", BIOS %u.%u", sm->bios_major, sm->bios_minor);
        if (sm->ec_major != 0xFF)
            put(w, ", EC %u.%u", sm->ec_major, sm->ec_minor);
        put(w, ", SMBIOS %u.%u\n", sm->major, sm->minor);
        put(w, "Processor:    %s (socket %s), %u cores, %u threads", sm->cpu_version,
            sm->cpu_socket, sm->cpu_cores, sm->cpu_threads);
        if (sm->cpu_max_mhz > 0)
            put(w, ", max %u MHz", sm->cpu_max_mhz);
        put(w, "\n");
        put(w, "Memory slots: %u\n", sm->memory_slots);
        for (uint32_t i = 0; i < sm->memory_count; i++) {
            const struct hwinfo_memory_device *m = &sm->memory[i];
            if (m->size_mb == 0) {
                put(w, "  %-16s empty\n", m->locator);
                continue;
            }
            put(w, "  %-16s %u MB %s", m->locator, m->size_mb, memory_type_name(m->memory_type));
            if (m->speed_mts > 0)
                put(w, ", %u MT/s (running %u)", m->speed_mts, m->configured_mts);
            if (m->manufacturer[0] != '\0' || m->part_number[0] != '\0')
                put(w, ", %s %s", m->manufacturer, m->part_number);
            if (m->serial[0] != '\0')
                put(w, ", serial %s", m->serial);
            put(w, "\n");
        }
        if (inventory_smbios_battery(inv))
            put(w, "Battery:      %s %s, %s, design %u mWh at %u mV (SMBIOS)\n",
                sm->battery_manufacturer, sm->battery_name, sm->battery_chemistry,
                sm->battery_design_mwh, sm->battery_design_mv);
    } else {
        put(w, "SMBIOS:       %s\n", inv->smbios_error[0] ? inv->smbios_error
                                      : sm->problem[0] ? sm->problem : "not present");
    }
    if (snap->cpu_brand[0] != '\0') {
        put(w, "CPU:          %s (%s), %u processors", snap->cpu_brand, snap->cpu_vendor,
            snap->cpus);
        if (snap->cpu_layout[0] != '\0')
            put(w, " (%s)", snap->cpu_layout);
        if (snap->microcode_valid)
            put(w, ", microcode 0x%lx", snap->microcode);
        put(w, "\n");
        if (inv->cpu.h.version != 0) {
            cpu_vector_text(&inv->cpu, text, sizeof text);
            put(w, "Vectors:      %s\n", text);
        }
        if (snap->ratio_base > 0)
            put(w, "Clocks:       base %u MHz, lowest %u MHz, turbo up to %u MHz\n",
                snap->ratio_base * 100, snap->ratio_min * 100, snap->ratio_turbo * 100);
        if (snap->tjmax > 0)
            put(w, "TjMax:        %d C\n", snap->tjmax);
        if (snap->pl1_mw > 0 || snap->tdp_mw > 0) {
            format_value(UNIT_WATT, snap->pl1_mw, a, sizeof a);
            format_value(UNIT_WATT, snap->pl2_mw, b, sizeof b);
            format_value(UNIT_WATT, snap->tdp_mw, c, sizeof c);
            put(w, "Power:        TDP %s, PL1 %s, PL2 %s\n", c, a, b);
        }
        if (snap->hypervisor[0] != '\0')
            put(w, "Virtual:      running under %s\n", snap->hypervisor);
    }
    put(w, "ACPI:         %s\n", aml_text(inv, text, sizeof text));
}

static void part_boot(struct writer *w, const struct snapshot *snap,
                       const struct inventory *inv)
{
    char text[160] __attribute__((unused)), a[40] __attribute__((unused)),
         b[40] __attribute__((unused)), c[40] __attribute__((unused)),
         d[40] __attribute__((unused)), line[200] __attribute__((unused));
    (void)snap; (void)inv;
    heading(w, "Boot");
    if (inv == NULL || inv->generation == 0) {
        put(w, "Not read.\n");
        return;
    }
    const struct hwinfo_system *sy = &inv->system;
    if (sy->kernel_name[0] != '\0') {
        put(w, "Boot:         %s %s, %s firmware\n", sy->bootloader, sy->bootloader_version,
            sy->firmware == HWINFO_FIRMWARE_UEFI ? "UEFI"
            : sy->firmware == HWINFO_FIRMWARE_BIOS ? "BIOS" : "unknown");
        char boot_value[96], boot_detail[320];
        boot_security(sy, boot_value, sizeof boot_value, boot_detail, sizeof boot_detail);
        put(w, "Boot check:   %s\n              %s\n", boot_value, boot_detail);
        boot_policy_state(sy, boot_value, sizeof boot_value, boot_detail, sizeof boot_detail);
        put(w, "Boot policy:  %s\n              %s\n", boot_value, boot_detail);
        char options[HWINFO_BOOT_OPTIONS_MAX + 64];
        boot_options_text(sy, options, sizeof options);
        put(w, "Boot options: %s\n", options);
        char steps[512];
        boot_steps_report(sy, steps, sizeof steps);
        put(w, "Boot steps (ms since the kernel started):\n%s", steps);
        char stages[4096];              /* every stage and worker: a few KiB */
        boot_stages_report(&inv->boot_stages, inv->boot_stages_error, stages, sizeof stages);
        put(w, "Boot stages (ms since the kernel started):\n%s", stages);
        put(w, "Clock:        %s; TSC %lu Hz (%s)\n", sy->clock, sy->tsc_hz, sy->tsc_source);
        put(w, "IOMMU:        %s, %u units, %lu faults\n", sy->iommu_active ? "on" : "off",
            sy->iommu_units, sy->iommu_faults);
        if (sy->framebuffer_present)
            put(w, "Screen:       %u x %u (pitch %u)\n", sy->framebuffer_width,
                sy->framebuffer_height, sy->framebuffer_pitch);
    }
}

static const char *device_category;     /* report_only_devices; NULL: all */

void report_only_devices(const char *category)
{
    device_category = category;
}

static void part_devices(struct writer *w, const struct snapshot *snap,
                       const struct inventory *inv)
{
    char text[160] __attribute__((unused)), a[40] __attribute__((unused)),
         b[40] __attribute__((unused)), c[40] __attribute__((unused)),
         d[40] __attribute__((unused)), line[200] __attribute__((unused));
    (void)snap; (void)inv;
    heading(w, "Devices");
    if (inv == NULL || inv->generation == 0) {
        put(w, "Not read.\n");
        return;
    }
    /* The inventory is read when System Monitor starts; the battery and
     * the charger change, so they come from this sample like the Power
     * section's (K257: "charging, 43 %" here, "discharging, 32 %" there). */
    static struct inventory fresh;
    if (snap != NULL && snap->power_valid) {
        fresh = *inv;
        fresh.power = snap->power;
        fresh.power_valid = true;
        inv = &fresh;
    }
    static struct device_row rows[320];
    size_t n = devices_build(inv, rows, sizeof rows / sizeof rows[0]);
    if (n > sizeof rows / sizeof rows[0])
        n = sizeof rows / sizeof rows[0];
    size_t shown = 0;
    for (size_t i = 0; i < n; i++) {
        if (device_category != NULL && strcmp(rows[i].category, device_category) != 0)
            continue;
        put(w, "  %-8s %-48s %s\n", rows[i].category, rows[i].name, rows[i].detail);
        shown++;
    }
    if (device_category != NULL) {
        if (shown == 0)
            put(w, "  None.\n");
        return;
    }
    cpu_power_lines(w, snap);
    put(w, "\nACPI tables:");
    for (uint32_t i = 0; i < inv->acpi.count; i++)
        put(w, " %.4s%s", inv->acpi.tables[i].signature,
            inv->acpi.tables[i].checksum_ok ? "" : "(bad checksum)");
    put(w, "%s\n", inv->acpi.count == 0 ? " none read" : "");
    if (inv->power_valid) {
        const struct hwinfo_power *p = &inv->power;
        for (uint32_t i = 0; i < p->battery_count && i < HWINFO_BATTERIES_MAX; i++) {
            const struct hwinfo_battery *b = &p->batteries[i];
            if (!(b->flags & HWINFO_BAT_PRESENT))
                continue;
            put(w, "Battery %u:    %s %s, ", i + 1, b->manufacturer, b->model);
            if (b->percent != HWINFO_POWER_UNKNOWN)
                put(w, "%u.%u%%", b->percent / 10, b->percent % 10);
            else
                put(w, "charge unknown");
            if (b->wear != HWINFO_POWER_UNKNOWN)
                put(w, ", wear %u.%u%%", b->wear / 10, b->wear % 10);
            if (b->cycles != HWINFO_POWER_UNKNOWN)
                put(w, ", %u cycles", b->cycles);
            put(w, "%s\n", (b->flags & HWINFO_BAT_CRITICAL) ? ", CRITICAL" : "");
        }
        if (p->flags & HWINFO_POWER_AC_PRESENT)
            put(w, "AC adapter:   %s\n",
                (p->flags & HWINFO_POWER_AC_ONLINE) ? "plugged in" : "not plugged in");
        if (p->flags & HWINFO_POWER_LID_PRESENT)
            put(w, "Lid:          %s\n", (p->flags & HWINFO_POWER_LID_OPEN) ? "open" : "closed");
        put(w, "\nFans: controlled by the firmware (K105). Not readable yet: chipset "
                "temperature.\n");
    } else {
        put(w, "\nNot readable yet: battery charge, AC adapter, the firmware's "
                "temperatures (the AML interpreter is off); chipset temperature. Fans: "
                "controlled by the firmware (K105).\n");
    }
}

static void part_header(struct writer *w, const struct snapshot *snap,
                        const struct inventory *inv, const char *program_version)
{
    char text[160], a[40];
    put(w, "Kovalen System Monitor report\n");
    put(w, "=============================\n");
    if (snap == NULL) {
        put(w, "No sample was taken.\n");
        return;
    }
    date_text(snap->unix_time, text, sizeof text);
    put(w, "Taken:        %s (uptime %s)\n", text,
        (format_duration(snap->uptime_ms, a, sizeof a), a));
    if (inv != NULL && inv->system.kernel_name[0] != '\0')
        put(w, "Kernel:       %s, built %s%s%s\n", inv->system.kernel_name, inv->system.build_date,
            inv->system.build_commit[0] != '\0' ? ", commit " : "", inv->system.build_commit);
    put(w, "Program:      sysmon %s, refresh %u ms, sample took %u us\n", program_version,
        snap->interval_ms, snap->sample_cost_us);
    put(w, "Made by:      %s\n", snap->root ? "root (serial numbers included)"
                                             : "a user (serial numbers left out: root only)");
}

/* Each NVMe disk's own health report (SMART / Health log page): the
 * first thing to look at before copying files off a disk that may be
 * failing. USB sticks and SATA disks give none here. */
static void part_disks(struct writer *w, const struct snapshot *snap,
                       const struct inventory *inv)
{
    (void)snap;
    heading(w, "Disk health");
    if (inv == NULL || inv->generation == 0) {
        put(w, "Not read.\n");
        return;
    }
    if (inv->nvme_count == 0) {
        put(w, "No NVMe disk. (USB sticks and SATA disks report no health here.)\n");
        return;
    }
    for (uint32_t i = 0; i < inv->nvme_count; i++) {
        const struct hwinfo_nvme *n = &inv->nvme[i];
        put(w, "%s: %s, firmware %s, %lu GB\n", n->name, n->model, n->firmware,
            (unsigned long)(n->size_bytes / 1000000000ull));
        if (!(n->flags & HWINFO_NVME_HEALTH)) {
            put(w, "  Its health report could not be read (%s).\n",
                n->health_status < 0 ? error_name(n->health_status) : "the disk said no");
            continue;
        }
        char warnings[160];
        nvme_warning_names(n->critical_warning, warnings, sizeof warnings);
        bool worn = n->percentage_used >= 90;
        bool spare_low = n->available_spare <= n->spare_threshold;
        const char *verdict = n->critical_warning ? "FAILING - copy what matters off it now"
                              : n->media_errors > 0 || worn || spare_low
                                  ? "worn or with errors - keep a copy of what matters"
                                  : "healthy";
        put(w, "  Verdict:           %s\n", verdict);
        put(w, "  Warnings:          %s\n", warnings);
        put(w, "  Wear:              %u%% of its rated life used\n", n->percentage_used);
        put(w, "  Spare blocks:      %u%% left (it warns below %u%%)\n", n->available_spare,
            n->spare_threshold);
        if (n->composite_temp_k > 0)
            put(w, "  Temperature:       %d C%s\n", (int)n->composite_temp_k - 273,
                n->warning_temp_k > 0 && n->composite_temp_k >= n->warning_temp_k ? " (hot)" : "");
        put(w, "  Media errors:      %lu (data it could not read back correctly)\n",
            (unsigned long)n->media_errors);
        /* The controller's error log counts every command it turned down
         * (often a system asking for something the disk doesn't have):
         * not damage. Media errors above are the ones that matter. */
        put(w, "  Commands refused:  %lu (the disk's error log, not damaged data)\n",
            (unsigned long)n->error_log_entries);
        put(w, "  Powered on:        %lu hours, %lu times; %lu unsafe shutdowns\n",
            (unsigned long)n->power_on_hours, (unsigned long)n->power_cycles,
            (unsigned long)n->unsafe_shutdowns);
        put(w, "  Written in all:    %lu GB; read %lu GB\n",
            (unsigned long)(n->data_units_written * 512 / 1000000ull),
            (unsigned long)(n->data_units_read * 512 / 1000000ull));
        if (n->warning_temp_minutes > 0 || n->critical_temp_minutes > 0)
            put(w, "  Too hot:           %u minutes above warning, %u above critical\n",
                n->warning_temp_minutes, n->critical_temp_minutes);
    }
}

/* Every temperature: the processor's (its MSRs), the firmware's own
 * sensors (ACPI thermal zones and INT3403 sensors, read by the kernel
 * every 2 s), and the fans. */
static void part_thermal(struct writer *w, const struct snapshot *snap,
                         const struct inventory *inv)
{
    char a[40], b[40], c[40];
    (void)inv;
    heading(w, "Temperatures");
    put(w, "Processor:\n");
    unsigned cpu = 0;
    for (uint32_t i = 0; i < snap->sensor_count; i++) {
        const struct sensor *sen = &snap->sensors[i];
        if (sen->unit != UNIT_CELSIUS || strncmp(sen->key, "cpu.", 4) != 0)
            continue;
        cpu++;
        if (!sen->valid) {
            put(w, "  %-30s n/a (%s)\n", sen->name, sen->reason);
            continue;
        }
        format_value(UNIT_CELSIUS, sen->value, a, sizeof a);
        put(w, "  %-30s %10s  %s\n", sen->name, a, status_name((enum status)sen->status));
    }
    if (cpu == 0)
        put(w, "  None read.\n");
    put(w, "Firmware sensors (ACPI):\n");
    if (!snap->thermal_valid) {
        put(w, "  Not read: the kernel's thermal reader needs the AML interpreter.\n");
    } else if (snap->thermal.count == 0) {
        put(w, "  None: no ACPI thermal zone, no INT3403 sensor.\n");
    } else {
        put(w, "  (read every %u s by the kernel; %lu passes)\n", snap->thermal.poll_ms / 1000,
            (unsigned long)snap->thermal.passes);
        for (uint32_t i = 0; i < snap->thermal.count && i < HWINFO_THERMAL_MAX; i++) {
            const struct hwinfo_thermal_sensor *t = &snap->thermal.sensors[i];
            put(w, "  %-30s ", t->name);
            if (t->flags & HWINFO_THERMAL_VALID) {
                format_value(UNIT_CELSIUS, decikelvin_milli(t->current_dk), a, sizeof a);
                format_value(UNIT_CELSIUS, decikelvin_milli(t->min_dk), b, sizeof b);
                format_value(UNIT_CELSIUS, decikelvin_milli(t->max_dk), c, sizeof c);
                put(w, "%10s  since boot %s - %s", a, b, c);
            } else {
                put(w, "%10s  %s", "n/a", thermal_reason(t));
            }
            if (t->flags & HWINFO_THERMAL_HAS_CRT) {
                format_value(UNIT_CELSIUS, decikelvin_milli(t->critical_dk), a, sizeof a);
                put(w, ", critical %s", a);
            }
            if (t->failures > 0)
                put(w, ", %u failed read%s", t->failures, t->failures == 1 ? "" : "s");
            put(w, "\n  %-30s %s (%s)\n", "", t->path,
                t->kind == HWINFO_THERMAL_ZONE ? "thermal zone" : "INT3403 sensor");
        }
        if (snap->thermal.flags & HWINFO_THERMAL_TRUNCATED)
            put(w, "  (more sensors than fit: the first %u)\n", HWINFO_THERMAL_MAX);
    }
    char fan_value[96], fan_detail[240];
    fans_text(snap, fan_value, sizeof fan_value, fan_detail, sizeof fan_detail);
    put(w, "Fans: %s.\n  %s\n", fan_value, fan_detail);
}

static void put_rows(struct writer *w, const struct info_row *rows, size_t n)
{
    for (size_t i = 0; i < n; i++)
        put(w, "  %-18s %s\n", rows[i].label, rows[i].value);
}

/* The battery in detail, the power drawn lately, the charger, the lid,
 * the low-battery levels, the display backlight. */
static void part_power(struct writer *w, const struct snapshot *snap,
                       const struct inventory *inv)
{
    (void)inv;
    struct info_row rows[16];
    heading(w, "Power");
    put(w, "Battery:\n");
    put_rows(w, rows, power_battery_rows(snap, rows, 16));
    static int64_t history[RING_LENGTH];
    uint32_t count = sensor_history("acpi.battery.rate", history, RING_LENGTH);
    int64_t avg, lo, hi;
    if (history_stats(history, count, &avg, &lo, &hi)) {
        char a[32], l[32], h[32];
        format_value(UNIT_WATT, avg, a, sizeof a);
        format_value(UNIT_WATT, lo, l, sizeof l);
        format_value(UNIT_WATT, hi, h, sizeof h);
        put(w, "  %-18s average %s (%s - %s) over %u samples\n", "Power drawn", a, l, h, count);
        const struct hwinfo_battery *b = NULL;
        for (uint32_t i = 0; snap->power_valid && i < snap->power.battery_count &&
                             i < HWINFO_BATTERIES_MAX; i++)
            if (snap->power.batteries[i].flags & HWINFO_BAT_PRESENT) {
                b = &snap->power.batteries[i];
                break;
            }
        int64_t left = b != NULL && snap->power.state == HWINFO_POWER_STATE_DISCHARGING
                           ? minutes_at_rate(b->remaining_mwh, avg) : -1;
        if (left >= 0)
            put(w, "  %-18s %ld h %02ld min at that average\n", "Estimated left",
                (long)(left / 60), (long)(left % 60));
    }
    put(w, "Charger, lid and levels:\n");
    put_rows(w, rows, power_policy_rows(snap, rows, 16));
    put(w, "Display backlight:\n");
    put_rows(w, rows, power_backlight_rows(snap, rows, 16));
    /* The power kit (docs/POWER.md): each value says what it is. */
    static struct info_row kit[40];
    put(w, "Where the power goes:\n");
    put_rows(w, kit, power_where_rows(snap, kit, 40));
    put(w, "Wake-ups (per second):\n");
    put_rows(w, kit, power_wakeup_rows(snap, kit, 40));
    put(w, "Energy per program:\n");
    put_rows(w, kit, power_app_rows(snap, kit, 40));
    put(w, "Devices:\n");
    put_rows(w, kit, power_device_rows(snap, kit, 40));
}

/* What the firmware's ACPI code describes and says (read only). */
static void part_firmware(struct writer *w, const struct snapshot *snap,
                          const struct inventory *inv)
{
    (void)inv;
    static char rows[12][2][120];
    heading(w, "Firmware (ACPI)");
    size_t n = firmware_summary_rows(snap, rows, 12);
    for (size_t i = 0; i < n; i++)
        put(w, "%-21s %s\n", rows[i][0], rows[i][1]);
    if (!snap->firmware_valid)
        return;
    const struct hwinfo_firmware *f = &snap->firmware;
    uint32_t devices = f->device_count < HWINFO_FW_DEVICES_MAX ? f->device_count
                                                               : HWINFO_FW_DEVICES_MAX;
    put(w, "Devices (%u present%s):\n", devices,
        (f->flags & HWINFO_FW_DEVICES_TRUNCATED) ? ", more than fit" : "");
    for (uint32_t i = 0; i < devices; i++)
        put(w, "  %-24s %s\n", f->devices[i].kind, f->devices[i].path);
    if (devices == 0)
        put(w, "  %s\n", (f->flags & HWINFO_FW_DEVICES_READ) ? "None worth listing."
                                                              : "Not listed.");
    uint32_t events = f->event_count < HWINFO_FW_EVENTS_MAX ? f->event_count
                                                            : HWINFO_FW_EVENTS_MAX;
    put(w, "Recent events (the last %u of %lu, newest first):\n", events,
        (unsigned long)f->event_sequence);
    for (uint32_t k = 0; k < events; k++) {
        const struct hwinfo_fw_event *e = &f->events[events - 1 - k];
        char what[120], when[48];
        uint64_t ago = snap->uptime_system_ms > e->uptime_ms ? snap->uptime_system_ms - e->uptime_ms
                                                             : 0;
        format_duration(ago, when, sizeof when);
        fw_event_text(e, what, sizeof what);
        put(w, "  %10s ago  %-28s %s\n", when, e->path, what);
    }
    if (events == 0)
        put(w, "  None since boot.\n");
}

size_t report_build_parts(const struct snapshot *snap, const struct inventory *inv,
                          const char *program_version, unsigned parts, char *out, size_t size)
{
    struct writer w = { out, size, 0 };
    if (size == 0)
        return 0;
    out[0] = '\0';
    if (parts & REPORT_HEADER)
        part_header(&w, snap, inv, program_version);
    if (snap == NULL) {
        if (!(parts & REPORT_HEADER))
            put(&w, "No sample was taken.\n");
        return w.length;
    }
    static void (*const fns[])(struct writer *, const struct snapshot *,
                               const struct inventory *) = {
        part_verdict, part_sensors, part_events, part_watchdog, part_interrupts,
        part_drivers, part_services, part_board, part_boot, part_devices, part_disks,
        part_thermal, part_power, part_firmware,
    };
    for (unsigned i = 0; i < sizeof fns / sizeof fns[0]; i++)
        if (parts & (REPORT_VERDICT << i))
            fns[i](&w, snap, inv);
    return w.length;
}

size_t report_build(const struct snapshot *snap, const struct inventory *inv,
                    const char *program_version, char *out, size_t size)
{
    return report_build_parts(snap, inv, program_version, REPORT_ALL, out, size);
}

/* -------------------------------------------------------------- saving -- */

int report_default_path(char *out, size_t size, int64_t unix_time)
{
    struct account_entry me;
    int err = identity(&me);
    if (err < 0)
        return err;
    TERMINATE(me.name);
    struct date_time dt;
    time_from_unix(unix_time > 0 ? unix_time : 0, &dt);
    size_t n = snprintf(out, size, "/home/%s/Documents/sysmon-%04d%02u%02u-%02u%02u%02u.txt",
                        me.name, (int)dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second);
    return n < size ? 0 : -ENAMETOOLONG;
}

int report_save(const char *path, const char *text, size_t length)
{
    /* Make the folder (~/Documents) if it is missing. */
    char folder[256];
    strlcpy(folder, path, sizeof folder);
    char *slash = strrchr(folder, '/');
    if (slash != NULL && slash != folder) {
        *slash = '\0';
        struct file_info info;
        if (file_stat(folder, &info) != 0) {
            int err = dir_create(folder);
            if (err < 0 && err != -EEXIST)
                return err;
        }
    }
    /* Whole or not at all (docs/SAFE_SAVING.md; audit 17, R1): a power cut
     * or a full disk leaves the file as it was, never empty or cut. */
    return file_save_atomic(path, text, length);
}

int report_unique_path(char *path, size_t size)
{
    struct file_info info;
    if (file_stat(path, &info) != 0)
        return 0;                       /* free: the name as it is */
    size_t len = strlen(path);
    const char *dot = strrchr(path, '.');
    const char *slash = strrchr(path, '/');
    size_t stem = dot != NULL && (slash == NULL || dot > slash) ? (size_t)(dot - path) : len;
    char base[256], ext[16];
    if (stem >= sizeof base || len - stem >= sizeof ext)
        return -ENAMETOOLONG;
    memcpy(base, path, stem);
    base[stem] = '\0';
    strlcpy(ext, path + stem, sizeof ext);
    for (int i = 2; i < 100; i++) {
        char next[256];
        size_t n = (size_t)snprintf(next, sizeof next, "%s-%d%s", base, i, ext);
        if (n >= sizeof next || n >= size)
            return -ENAMETOOLONG;
        if (file_stat(next, &info) != 0) {
            strlcpy(path, next, size);
            return 0;
        }
    }
    return -EEXIST;
}
