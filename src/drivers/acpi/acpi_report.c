/*
 * drivers/acpi/acpi_report.c - see acpi_report.h.
 *
 * The text is built in a growing buffer (at most ACPI_REPORT_MAX bytes);
 * one report at a time (a mutex), as the parts below write through one
 * sink.
 */
#include "drivers/acpi/acpi_report.h"
#include "drivers/acpi/aml.h"
#include "drivers/acpi/thermal.h"
#include "drivers/pci.h"
#include "drivers/backlight.h"
#include "boot/boot_info.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "abi/hwinfo.h"
#include "lib/kprintf.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "sync/mutex.h"
#include <stdarg.h>

static struct mutex report_mutex = MUTEX_INIT(report_mutex, "acpi report");

static struct {
    char *text;
    size_t length, capacity;
    bool short_of_memory;
} sink;

#define SINK_MAX ACPI_REPORT_MAX

static void out(const char *format, ...) KPRINTF_FORMAT(1, 2);
static void out(const char *format, ...)
{
    char piece[600];
    va_list args;
    va_start(args, format);
    size_t n = kvsnprintf(piece, sizeof piece, format, args);
    va_end(args);
    if (n >= sizeof piece)
        n = sizeof piece - 1;
    if (sink.short_of_memory)
        return;
    if (sink.length + n + 1 > sink.capacity) {
        size_t want = sink.capacity ? sink.capacity * 2 : 64 * 1024;
        while (want < sink.length + n + 1)
            want *= 2;
        char *grown = want <= SINK_MAX ? krealloc(sink.text, want) : NULL;
        if (grown == NULL) {
            sink.short_of_memory = true;
            return;
        }
        sink.text = grown;
        sink.capacity = want;
    }
    memcpy(sink.text + sink.length, piece, n);
    sink.length += n;
    sink.text[sink.length] = '\0';
}

static void summary(void)
{
    struct aml_summary s;
    acpi_aml_summary(&s);
    out("AML interpreter: %s", acpi_aml_state_name(s.state));
    if (s.state == AML_FAILED)
        out(" (%s)", s.why);
    out("\n");
    if (s.state != AML_RUNNING)
        return;
    out("  ACPICA %x; started in %lu ms\n", s.version, s.init_ms);
    out("  AML: %lu objects, %lu methods, errors %lu (warnings %lu)\n", s.objects,
            s.methods, s.errors, s.warnings);
    if (s.sci_irq >= 0)
        out("  SCI: line %d, %lu interrupts; %lu GPE events\n", s.sci_irq, s.sci, s.gpes);
    else
        out("  SCI: not used (events polled)\n");
    out("  Notifications: %lu ('acpi events')\n", s.notifies);
    out("  Memory mappings: %lu made, %lu reused, %lu unmapped; %lu kept for reuse\n",
            s.maps_made, s.maps_reused, s.maps_unmapped, s.maps_kept);
    out("  Waits: %lu cut (AML asked for forever), %lu long on ACPICA's own locks\n",
            s.waits_cut, s.internal_waits_long);
    out("  Shared ports (PCI configuration, CMOS): %lu AML accesses emulated, %lu refused, "
        "%lu NMI-mask bits dropped\n", s.ports_emulated, s.ports_refused,
        s.ports_nmi_mask_dropped);
    out("  Embedded controller: %s; %lu timeouts\n", s.ec[0] ? s.ec : "none",
            acpi_ec_timeouts());
}

static void print_line(const char *text, void *context)
{
    (void)context;
    out("%s\n", text);
}

static void tree(const char *path)
{
    long n = acpi_aml_tree(path[0] ? path : NULL, print_line, NULL);
    if (n == -ENODEV)
        out("acpi: the AML interpreter is not running\n");
    else if (n == -ENOENT)
        out("acpi: no object %s\n", path);
    else
        out("(%ld objects)\n", n);
}

static void eval(const char *path)
{
    struct aml_result r;
    int result = acpi_aml_eval_safe(path, &r);
    switch (result) {
    case 0: {
        char text[512];
        acpi_aml_result_text(&r, text, sizeof text);
        out("%s = %s\n", path, text);
        break;
    }
    case -EPERM:
        out("acpi: only these read-only methods, without arguments: _STA _BST _BIF _BIX "
                "_PSR _LID _BCL _BQC _TMP _HID _UID _ADR _CRS _STR _CRT\n");
        break;
    case -ENODEV:
        out("acpi: the AML interpreter is not running\n");
        break;
    case -ENOENT:
        out("acpi: no object %s\n", path);
        break;
    case -ENOMEM:
        /* Not always logged (finding the object can run short too, K653
         * review), and it says nothing about the method. */
        out("acpi: %s: ACPI is short of memory; try again\n", path);
        break;
    default:
        out("acpi: %s failed (see 'log problems')\n", path);
        break;
    }
}

static void devices(void)
{
    long n = acpi_aml_devices(print_line, NULL);
    if (n == -ENODEV)
        out("acpi: the AML interpreter is not running\n");
    else if (n == 0)
        out("No battery, charger, lid, buttons, EC, fans, thermal zones or backlight found.\n");
    else
        out("(%ld devices; 'acpi tree PATH' shows one, 'acpi eval PATH._STA' and others read it)\n",
            n);
}

static void events(void)
{
    struct aml_event list[AML_EVENTS_KEPT];
    size_t n = acpi_aml_events(list, AML_EVENTS_KEPT);
    if (n == 0) {
        out("No notifications from the firmware yet.\n");
        return;
    }
    for (size_t i = 0; i < n; i++) {
        const struct aml_event *e = &list[i];
        out("%6lu.%03lu s  %-13s %-28s", e->uptime_ms / 1000, e->uptime_ms % 1000,
                acpi_aml_event_kind_name(e->kind), e->path);
        if (e->kind == AML_EVENT_NOTIFY)
            out(" 0x%02x %s", e->value, acpi_aml_notify_meaning(e->value));
        else if (e->kind != AML_EVENT_POWER_BUTTON)
            out(" 0x%02x", e->value);
        out("\n");
    }
}

/*
 * acpi backlight (K198): how the panel's real brightness could be set on
 * this machine - READ ONLY, nothing is written and no method that
 * changes anything is run. It shows
 *   1. the firmware's way: the display with _BCL (levels, _BQC now) and
 *      whether _BCM (set a level) and _DOS exist - only looked up;
 *   2. the graphics devices, and which one holds the screen's picture
 *      (the boot framebuffer inside one of its memory windows): on a
 *      hybrid laptop that tells whether the Intel GPU drives the panel;
 *   3. the Intel GPU's own backlight registers, read through an uncached
 *      read-only mapping, only if its memory decoding is on: panel power
 *      (PP_STATUS/PP_CONTROL) and the PWM (south display: CTL1, FREQ,
 *      DUTY - the Cannon Lake and later layout, which Comet Lake uses -
 *      and the CPU side's CTL2/CTL).
 */
#define GPU_PP_STATUS        0xC7200u
#define GPU_PP_CONTROL       0xC7204u
#define GPU_SBLC_CTL1        0xC8250u   /* BXT_BLC_PWM_CTL1 / BLC_PWM_PCH_CTL1 */
#define GPU_SBLC_FREQ1       0xC8254u   /* BXT_BLC_PWM_FREQ1 / BLC_PWM_PCH_CTL2 */
#define GPU_SBLC_DUTY1       0xC8258u   /* BXT_BLC_PWM_DUTY1                  */
#define GPU_CPU_BLC_CTL2     0x48250u
#define GPU_CPU_BLC_CTL      0x48254u

static uint32_t gpu_read(const struct pci_bar *bar, uint32_t offset, bool *ok)
{
    *ok = false;
    if (bar->address == 0 || bar->is_io || bar->size < offset + 4)
        return 0;
    uint64_t page = (bar->address + offset) & ~0xFFFull;
    volatile uint8_t *base = vmm_map_physical(page, 4096, VMM_UNCACHED);   /* no VMM_WRITE */
    if (base == NULL)
        return 0;
    uint32_t value = *(volatile uint32_t *)(base + ((bar->address + offset) & 0xFFF));
    vmm_unmap_physical((void *)base, 4096);
    *ok = true;
    return value;
}

static void backlight_firmware(void)
{
    out("1. The firmware (ACPI)\n");
    if (!acpi_aml_running()) {
        out("   The AML interpreter is not running: the firmware's way can't be used.\n");
        return;
    }
    struct hwinfo_firmware *fw = kzalloc(sizeof *fw);
    if (fw == NULL) {
        out("   (out of memory)\n");
        return;
    }
    thermal_firmware_read(fw);
    if (!(fw->backlight_flags & HWINFO_BACKLIGHT_PRESENT)) {
        out("   No display with a backlight (_BCL) in the firmware's tables.\n");
        kfree(fw);
        return;
    }
    out("   Display:        %s\n", fw->backlight_path);
    if (fw->backlight_flags & HWINFO_BACKLIGHT_LEVELS)
        out("   Levels (_BCL):  %u, from %u to %u (on AC %u, on battery %u)\n",
            fw->backlight_count, fw->backlight_min, fw->backlight_max, fw->backlight_ac,
            fw->backlight_battery);
    else
        out("   Levels (_BCL):  not readable\n");
    if (fw->backlight_flags & HWINFO_BACKLIGHT_CURRENT)
        out("   Now (_BQC):     %u%s\n", fw->backlight_current,
            /* Read every 10 s: older means the last reads failed (K653). */
            fw->backlight_age_ms > 2 * THERMAL_BQC_EVERY_MS ? " (an older reading)" : "");
    else
        out("   Now (_BQC):     no answer (missing, or it failed)\n");
    static const char *const methods[] = { "_BCM", "_DOS", "_DOD", "_BQC" };
    char full[96];
    for (size_t i = 0; i < sizeof methods / sizeof methods[0]; i++) {
        const char *where = fw->backlight_path;
        /* _DOS and _DOD belong to the graphics device, the display's parent. */
        char parent[64];
        if (i == 1 || i == 2) {
            strlcpy(parent, fw->backlight_path, sizeof parent);
            char *dot = strrchr(parent, '.');
            if (dot != NULL)
                *dot = '\0';
            where = parent;
        }
        ksnprintf(full, sizeof full, "%s.%s", where, methods[i]);
        out("   %-15s %s\n", methods[i], acpi_aml_exists(full) ? "exists (not run)" : "missing");
    }
    kfree(fw);
}

/* The memory window of `d` that holds the boot framebuffer, or -1. */
static int framebuffer_bar(const struct pci_device *d, uint64_t fb)
{
    for (int b = 0; b < 6; b++) {
        const struct pci_bar *bar = &d->bars[b];
        if (!bar->is_io && bar->address != 0 && fb >= bar->address &&
            fb < bar->address + bar->size)
            return b;
    }
    return -1;
}

static void backlight_gpus(const struct pci_device **intel)
{
    out("2. The graphics devices\n");
    const struct boot_info *bi = boot_info();
    uint64_t fb = bi->framebuffer_present ? bi->framebuffer_physical : 0;
    if (fb != 0)
        out("   The screen's picture (boot framebuffer) is at 0x%llx, %llux%llu\n",
            (unsigned long long)fb, (unsigned long long)bi->framebuffer_width,
            (unsigned long long)bi->framebuffer_height);
    else
        out("   No boot framebuffer.\n");
    size_t found = 0;
    bool picture_found = false;
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *d = pci_device_at(i);
        if (d == NULL || d->class_code != 0x03)
            continue;
        found++;
        const char *maker = d->vendor_id == 0x8086 ? "Intel" :
                            d->vendor_id == 0x10DE ? "NVIDIA" :
                            d->vendor_id == 0x1002 ? "AMD" : "other";
        uint16_t command = pci_read16(d, 0x04);
        int bar = fb != 0 ? framebuffer_bar(d, fb) : -1;
        out("   %02x:%02x.%x %s %04x:%04x (class %02x.%02x), memory decoding %s%s\n",
            d->bus, d->slot, d->function, maker, d->vendor_id, d->device_id, d->class_code,
            d->subclass, (command & 0x2) ? "on" : "off",
            bar >= 0 ? " - HOLDS THE SCREEN'S PICTURE" : "");
        for (int b = 0; b < 6; b++)
            if (d->bars[b].address != 0)
                out("       BAR%d %s 0x%llx, %llu KiB%s\n", b, d->bars[b].is_io ? "I/O" : "memory",
                    (unsigned long long)d->bars[b].address,
                    (unsigned long long)(d->bars[b].size / 1024),
                    d->bars[b].prefetchable ? ", prefetchable" : "");
        if (bar >= 0)
            picture_found = true;
        if (d->vendor_id == 0x8086 && d->bus == 0 && d->slot == 2 && *intel == NULL)
            *intel = d;
    }
    if (found == 0)
        out("   None found.\n");
    else if (fb != 0 && !picture_found)
        out("   The picture is in none of their windows (a framebuffer the firmware keeps\n"
            "   in plain memory, or behind a bridge).\n");
}

static void backlight_intel(const struct pci_device *d)
{
    out("3. The Intel GPU's backlight registers (read only)\n");
    if (d == NULL) {
        out("   No Intel GPU at 00:02.0.\n");
        return;
    }
    if (!(pci_read16(d, 0x04) & 0x2)) {
        out("   Its memory decoding is off: not read.\n");
        return;
    }
    const struct pci_bar *bar = &d->bars[0];
    static const struct { uint32_t offset; const char *name; } regs[] = {
        { GPU_PP_STATUS, "PP_STATUS" }, { GPU_PP_CONTROL, "PP_CONTROL" },
        { GPU_SBLC_CTL1, "south PWM CTL1" }, { GPU_SBLC_FREQ1, "south PWM FREQ1" },
        { GPU_SBLC_DUTY1, "south PWM DUTY1" },
        { GPU_CPU_BLC_CTL2, "CPU PWM CTL2" }, { GPU_CPU_BLC_CTL, "CPU PWM CTL" },
    };
    uint32_t v[sizeof regs / sizeof regs[0]];
    for (size_t i = 0; i < sizeof regs / sizeof regs[0]; i++) {
        bool ok;
        v[i] = gpu_read(bar, regs[i].offset, &ok);
        if (!ok) {
            out("   Its register window (BAR0, %llu KiB) can't be read at 0x%x.\n",
                (unsigned long long)(bar->size / 1024), regs[i].offset);
            return;
        }
        out("   %-16s (0x%05x) = 0x%08x\n", regs[i].name, regs[i].offset, v[i]);
    }
    out("   Panel power:    %s; backlight enable bit %s\n",
        (v[0] & 0x80000000u) ? "on" : "off", (v[1] & 0x4u) ? "on" : "off");
    out("   South PWM:      %s", (v[2] & 0x80000000u) ? "enabled" : "disabled");
    if (v[3] != 0)
        out(", duty %u of %u = %u%% (as separate frequency and duty)", v[4], v[3],
            (unsigned)((uint64_t)v[4] * 100 / v[3]));
    out("\n");
    uint32_t hi = v[3] >> 16, lo = v[3] & 0xFFFF;
    if (hi != 0)
        out("                   or %u of %u = %u%% (as one register, older chipsets)\n", lo, hi,
            (unsigned)((uint64_t)lo * 100 / hi));
    out("   CPU PWM:        %s, CTL 0x%08x\n", (v[5] & 0x80000000u) ? "enabled" : "disabled", v[6]);
}

static void backlight(void)
{
    out("The screen's brightness: what this machine offers (nothing is changed)\n\n");
    backlight_firmware();
    out("\n");
    const struct pci_device *intel = NULL;
    backlight_gpus(&intel);
    out("\n");
    backlight_intel(intel);
    enum backlight_way w = backlight_way();
    out("\n4. What the brightness slider uses: %s\n",
        w == BACKLIGHT_INTEL ? "the Intel GPU's backlight (real)" :
        w == BACKLIGHT_ACPI ? "the firmware's _BCM (real)" : "software dimming");
    out("\nIf the slider does not change the real brightness, send this to Kovalen's\n"
        "developers (K198).\n");
}

int acpi_report(enum acpi_report_part part, const char *path, char **text, size_t *length)
{
    *text = NULL;
    *length = 0;
    if ((part == ACPI_REPORT_TREE || part == ACPI_REPORT_EVAL) ? path == NULL
                                                                : path != NULL && path[0] != '\0')
        return -EINVAL;
    if (part == ACPI_REPORT_EVAL && path[0] == '\0')
        return -EINVAL;
    mutex_lock(&report_mutex);
    sink.text = NULL;
    sink.length = sink.capacity = 0;
    sink.short_of_memory = false;
    switch (part) {
    case ACPI_REPORT_SUMMARY:   summary(); break;
    case ACPI_REPORT_TREE:      tree(path); break;
    case ACPI_REPORT_DEVICES:   devices(); break;
    case ACPI_REPORT_EVAL:      eval(path); break;
    case ACPI_REPORT_EVENTS:    events(); break;
    case ACPI_REPORT_BACKLIGHT: backlight(); break;
    default:
        mutex_unlock(&report_mutex);
        return -EINVAL;
    }
    char *got = sink.text;
    size_t got_length = sink.length;
    bool short_of_memory = sink.short_of_memory;
    sink.text = NULL;
    mutex_unlock(&report_mutex);
    if (short_of_memory) {
        kfree(got);
        return -ENOMEM;
    }
    if (got == NULL) {                  /* nothing was said: an empty text */
        got = kzalloc(1);
        if (got == NULL)
            return -ENOMEM;
    }
    *text = got;
    *length = got_length;
    return 0;
}
