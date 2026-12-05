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

size_t report_build(const struct snapshot *snap, const struct inventory *inv,
                    const char *program_version, char *out, size_t size)
{
    struct writer w = { out, size, 0 };
    if (size == 0)
        return 0;
    out[0] = '\0';
    char text[160], a[40], b[40], c[40], d[40];
    put(&w, "Kovalen System Monitor report\n");
    put(&w, "=============================\n");
    if (snap == NULL) {
        put(&w, "No sample was taken.\n");
        return w.length;
    }
    date_text(snap->unix_time, text, sizeof text);
    put(&w, "Taken:        %s (uptime %s)\n", text,
        (format_duration(snap->uptime_ms, a, sizeof a), a));
    if (inv != NULL && inv->system.kernel_name[0] != '\0')
        put(&w, "Kernel:       %s, built %s\n", inv->system.kernel_name, inv->system.build_date);
    put(&w, "Program:      sysmon %s, refresh %u ms, sample took %u us\n", program_version,
        snap->interval_ms, snap->sample_cost_us);
    put(&w, "Made by:      %s\n", snap->root ? "root (serial numbers included)"
                                             : "a user (serial numbers left out: root only)");

    heading(&w, "Verdict");
    put(&w, "%s\n", verdict_name((enum verdict)snap->verdict));
    for (uint32_t i = 0; i < snap->finding_count; i++) {
        const struct finding *f = &snap->findings[i];
        put(&w, "  [%-16s] %s: %s\n      %s\n", severity_name((enum severity)f->severity),
            f->area, f->title, f->detail);
    }

    heading(&w, "Sensors");
    put(&w, "%-32s %14s %14s %14s %14s  %-24s %-14s %s\n", "Sensor", "Current", "Min", "Max",
        "Average", "Expected", "Status", "Range source");
    for (uint32_t g = 0; g < snap->group_count; g++) {
        put(&w, "\n%s%s%s\n", snap->groups[g].name, snap->groups[g].detail[0] ? " - " : "",
            snap->groups[g].detail);
        for (uint32_t i = 0; i < snap->sensor_count; i++) {
            const struct sensor *sen = &snap->sensors[i];
            if (sen->group != g)
                continue;
            if (!sen->valid) {
                put(&w, "  %-30s %14s  unavailable (%s)\n", sen->name, "n/a", sen->reason);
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
            put(&w, "  %-30s %14s %14s %14s %14s  %-24s %-14s %s\n", sen->name, a, b, c, d,
                text[0] ? text : "-", status_name((enum status)sen->status),
                sen->range.source[0] ? sen->range.source : "-");
        }
    }

    heading(&w, "Events (sensors leaving or returning to their range)");
    if (snap->event_count == 0)
        put(&w, "None since the start or the last reset.\n");
    for (uint32_t i = 0; i < snap->event_count; i++) {
        const struct event *e = &snap->events[i];
        date_text(e->unix_time, text, sizeof text);
        format_value((enum unit)e->unit, e->value, a, sizeof a);
        put(&w, "  %s  %-40s %s -> %s at %s\n", text, e->name,
            status_name((enum status)e->from), status_name((enum status)e->to), a);
    }

    heading(&w, "Inventory");
    if (inv == NULL || inv->generation == 0) {
        put(&w, "Not read.\n");
        return w.length;
    }
    const struct hwinfo_smbios *sm = &inv->smbios;
    if (sm->flags & HWINFO_SMBIOS_PRESENT) {
        put(&w, "Computer:     %s %s (%s)", sm->system_manufacturer, sm->system_product,
            chassis_name(sm->chassis_type));
        if (sm->system_version[0] != '\0')
            put(&w, ", version %s", sm->system_version);
        if (sm->system_family[0] != '\0')
            put(&w, ", family %s", sm->system_family);
        put(&w, "\n");
        put(&w, "Serial:       %s\n", sm->system_serial[0] ? sm->system_serial
                                       : (sm->h.flags & HWINFO_FLAG_MASKED) ? "(root only)" : "-");
        if (sm->board_manufacturer[0] != '\0' || sm->board_product[0] != '\0')
            put(&w, "Board:        %s %s %s\n", sm->board_manufacturer, sm->board_product,
                sm->board_version);
        put(&w, "Firmware:     %s %s (%s)", sm->bios_vendor, sm->bios_version, sm->bios_date);
        if (sm->bios_major != 0xFF && (sm->bios_major | sm->bios_minor) != 0)
            put(&w, ", BIOS %u.%u", sm->bios_major, sm->bios_minor);
        if (sm->ec_major != 0xFF)
            put(&w, ", EC %u.%u", sm->ec_major, sm->ec_minor);
        put(&w, ", SMBIOS %u.%u\n", sm->major, sm->minor);
        put(&w, "Processor:    %s (socket %s), %u cores, %u threads", sm->cpu_version,
            sm->cpu_socket, sm->cpu_cores, sm->cpu_threads);
        if (sm->cpu_max_mhz > 0)
            put(&w, ", max %u MHz", sm->cpu_max_mhz);
        put(&w, "\n");
        put(&w, "Memory slots: %u\n", sm->memory_slots);
        for (uint32_t i = 0; i < sm->memory_count; i++) {
            const struct hwinfo_memory_device *m = &sm->memory[i];
            if (m->size_mb == 0) {
                put(&w, "  %-16s empty\n", m->locator);
                continue;
            }
            put(&w, "  %-16s %u MB %s", m->locator, m->size_mb, memory_type_name(m->memory_type));
            if (m->speed_mts > 0)
                put(&w, ", %u MT/s (running %u)", m->speed_mts, m->configured_mts);
            if (m->manufacturer[0] != '\0' || m->part_number[0] != '\0')
                put(&w, ", %s %s", m->manufacturer, m->part_number);
            if (m->serial[0] != '\0')
                put(&w, ", serial %s", m->serial);
            put(&w, "\n");
        }
        if (sm->flags & HWINFO_SMBIOS_BATTERY)
            put(&w, "Battery:      %s %s, %s, design %u mWh at %u mV (charge needs ACPI)\n",
                sm->battery_manufacturer, sm->battery_name, sm->battery_chemistry,
                sm->battery_design_mwh, sm->battery_design_mv);
    } else {
        put(&w, "SMBIOS:       %s\n", inv->smbios_error[0] ? inv->smbios_error
                                      : sm->problem[0] ? sm->problem : "not present");
    }
    if (snap->cpu_brand[0] != '\0') {
        put(&w, "CPU:          %s (%s), %u processors", snap->cpu_brand, snap->cpu_vendor,
            snap->cpus);
        if (snap->microcode_valid)
            put(&w, ", microcode 0x%lx", snap->microcode);
        put(&w, "\n");
        if (snap->ratio_base > 0)
            put(&w, "Clocks:       base %u MHz, lowest %u MHz, turbo up to %u MHz\n",
                snap->ratio_base * 100, snap->ratio_min * 100, snap->ratio_turbo * 100);
        if (snap->tjmax > 0)
            put(&w, "TjMax:        %d C\n", snap->tjmax);
        if (snap->pl1_mw > 0 || snap->tdp_mw > 0) {
            format_value(UNIT_WATT, snap->pl1_mw, a, sizeof a);
            format_value(UNIT_WATT, snap->pl2_mw, b, sizeof b);
            format_value(UNIT_WATT, snap->tdp_mw, c, sizeof c);
            put(&w, "Power:        TDP %s, PL1 %s, PL2 %s\n", c, a, b);
        }
        if (snap->hypervisor[0] != '\0')
            put(&w, "Virtual:      running under %s\n", snap->hypervisor);
    }
    const struct hwinfo_system *sy = &inv->system;
    if (sy->kernel_name[0] != '\0') {
        put(&w, "Boot:         %s %s, %s firmware\n", sy->bootloader, sy->bootloader_version,
            sy->firmware == HWINFO_FIRMWARE_UEFI ? "UEFI"
            : sy->firmware == HWINFO_FIRMWARE_BIOS ? "BIOS" : "unknown");
        put(&w, "Clock:        %s; TSC %lu Hz (%s)\n", sy->clock, sy->tsc_hz, sy->tsc_source);
        put(&w, "IOMMU:        %s, %u units, %lu faults\n", sy->iommu_active ? "on" : "off",
            sy->iommu_units, sy->iommu_faults);
        if (sy->framebuffer_present)
            put(&w, "Screen:       %u x %u (pitch %u)\n", sy->framebuffer_width,
                sy->framebuffer_height, sy->framebuffer_pitch);
    }
    put(&w, "\nDevices\n");
    static struct device_row rows[320];
    size_t n = devices_build(inv, rows, sizeof rows / sizeof rows[0]);
    if (n > sizeof rows / sizeof rows[0])
        n = sizeof rows / sizeof rows[0];
    for (size_t i = 0; i < n; i++)
        put(&w, "  %-8s %-48s %s\n", rows[i].category, rows[i].name, rows[i].detail);
    put(&w, "\nACPI tables:");
    for (uint32_t i = 0; i < inv->acpi.count; i++)
        put(&w, " %.4s%s", inv->acpi.tables[i].signature,
            inv->acpi.tables[i].checksum_ok ? "" : "(bad checksum)");
    put(&w, "%s\n", inv->acpi.count == 0 ? " none read" : "");
    put(&w, "\nNot readable yet: fan speeds, battery charge, AC adapter (need ACPI, planned "
            "for v0.4); chipset temperature.\n");
    return w.length;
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
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return h;
    size_t done = 0;
    while (done < length) {
        long n = file_write(h, text + done, length - done);
        if (n <= 0) {
            handle_close(h);
            return n < 0 ? (int)n : -EIO;
        }
        done += (size_t)n;
    }
    return handle_close(h);
}
