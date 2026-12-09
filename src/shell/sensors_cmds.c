/*
 * sensors_cmds.c - `sensors`: every temperature the kernel can read, as
 * the System Monitor shows them. Anyone may look (nothing here is root's).
 *
 *   the firmware's sensors   ACPI thermal zones and Intel INT3403 sensors
 *                            (HWINFO_THERMAL, drivers/acpi/thermal.h): now,
 *                            and the lowest and highest since boot
 *   the processor's          the package and each core, from the read-only
 *                            thermal status registers (HWINFO_CPU,
 *                            drivers/sensors/cpu_sensors.c), how far below
 *                            TjMax; nothing under a hypervisor
 *   the fans                 what can be said: on laptops like the Legion 5
 *                            the EC runs them, and ACPI has no fan to read
 * Nothing is written: no trip point, no fan, no register.
 */
#include "shell/sensors_cmds.h"
#include "drivers/acpi/thermal.h"
#include "drivers/acpi/aml.h"
#include "drivers/sensors/sensors.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/format.h"
#include "lib/string.h"

/* "40.0 C" from tenths of a kelvin. */
static void celsius(uint32_t dk, char *out, size_t size)
{
    int t = (int)dk - 2732;
    ksnprintf(out, size, "%s%d.%d C", t < 0 ? "-" : "", (t < 0 ? -t : t) / 10,
              (t < 0 ? -t : t) % 10);
}

/* How a temperature is doing: near its critical level, or plainly hot. */
static const char *level_word(uint32_t dk, uint32_t critical_dk)
{
    if (critical_dk != 0) {
        if (dk + 50 >= critical_dk)
            return "  HOT (near critical)";
        if (dk + 150 >= critical_dk)
            return "  warm";
        return "";
    }
    if (dk >= 2732 + 900)
        return "  HOT";
    if (dk >= 2732 + 700)
        return "  warm";
    return "";
}

static void firmware_sensors(void)
{
    struct hwinfo_thermal *t = kzalloc(sizeof *t);
    if (t == NULL) {
        kprintf("sensors: out of memory\n");
        return;
    }
    thermal_read(t);
    if (!(t->flags & HWINFO_THERMAL_SERVICE)) {
        kprintf("Firmware sensors: not read (the AML interpreter is %s)\n",
                acpi_aml_running() ? "running but the reader is not"
                                   : "off: they need it - 'acpi'");
    } else if (t->count == 0) {
        kprintf("Firmware sensors: none (no ACPI thermal zone, no INT3403 sensor)\n");
    } else {
        kprintf("Firmware sensors (ACPI, read every %u s):\n", t->poll_ms / 1000);
        for (uint32_t i = 0; i < t->count && i < HWINFO_THERMAL_MAX; i++) {
            const struct hwinfo_thermal_sensor *s = &t->sensors[i];
            char now[24], lo[24], hi[24], crit[24];
            kprintf("  %-22s ", s->name);
            if (s->flags & HWINFO_THERMAL_VALID) {
                celsius(s->current_dk, now, sizeof now);
                celsius(s->min_dk, lo, sizeof lo);
                celsius(s->max_dk, hi, sizeof hi);
                kprintf("%-9s (since boot %s - %s)", now, lo, hi);
                if (s->flags & HWINFO_THERMAL_HAS_CRT) {
                    celsius(s->critical_dk, crit, sizeof crit);
                    kprintf(", critical %s", crit);
                }
                kprintf("%s", level_word(s->current_dk, s->critical_dk));
            } else if (s->flags & HWINFO_THERMAL_NO_TMP) {
                kprintf("not read: it has no _TMP");
            } else if (s->flags & HWINFO_THERMAL_FAILED) {
                kprintf("not read: its _TMP failed (%u time%s)", s->failures,
                        s->failures == 1 ? "" : "s");
            } else if (s->flags & HWINFO_THERMAL_BAD_VALUE) {
                kprintf("not read: _TMP said 0x%x, not a temperature", s->raw);
            } else {
                kprintf("not read yet");
            }
            kprintf("\n  %-22s %s\n", "", s->path);
        }
    }
    kfree(t);
}

static void processor_sensors(void)
{
    struct hwinfo_cpu *c = kzalloc(sizeof *c);
    if (c == NULL)
        return;
    cpu_sensors_read(c);
    int tjmax = (int)((c->temperature_target >> 16) & 0xFF);
    bool tj_ok = (c->msr_valid & HWINFO_MSR_TEMP_TARGET) && tjmax >= 50 && tjmax <= 130;
    bool pkg = (c->msr_valid & HWINFO_MSR_PKG_THERM) && (c->package_therm & (1ull << 31));
    bool cores = (c->msr_valid & HWINFO_MSR_THERM_STATUS) != 0;
    if (!tj_ok || (!pkg && !cores)) {
        kprintf("Processor: no temperatures (%s)\n",
                c->hypervisor[0] ? "a virtual machine does not show them"
                : !(c->msr_tried & HWINFO_MSR_THERM_STATUS)
                    ? "this processor has no digital thermal sensor Kovalen knows"
                    : "its thermal registers could not be read");
        kfree(c);
        return;
    }
    kprintf("Processor (its own registers, TjMax %d C):\n", tjmax);
    if (pkg) {
        int t = tjmax - (int)((c->package_therm >> 16) & 0x7F);
        kprintf("  %-22s %d C%s\n", "Package", t,
                t >= tjmax - 5 ? "  HOT (near TjMax)" : t >= tjmax - 20 ? "  warm" : "");
    }
    for (uint32_t i = 0; i < c->core_count && i < HWINFO_CPUS_MAX; i++) {
        const struct hwinfo_core *k = &c->cores[i];
        if (!(k->valid & HWINFO_CORE_THERM) || !(k->therm_status & (1ull << 31)))
            continue;
        bool seen = false;                  /* two threads, one core: once */
        for (uint32_t j = 0; j < i && k->topology != HWINFO_TOPOLOGY_UNKNOWN; j++)
            seen |= c->cores[j].package == k->package && c->cores[j].core == k->core &&
                    (c->cores[j].valid & HWINFO_CORE_THERM);
        if (seen)
            continue;
        int t = tjmax - (int)((k->therm_status >> 16) & 0x7F);
        char name[24];
        ksnprintf(name, sizeof name, "Core %u", k->topology != HWINFO_TOPOLOGY_UNKNOWN
                                                    ? (unsigned)k->core : (unsigned)k->index);
        kprintf("  %-22s %d C%s\n", name, t,
                t >= tjmax - 5 ? "  HOT (near TjMax)" : t >= tjmax - 20 ? "  warm" : "");
    }
    kfree(c);
}

/* The fans: the firmware's (the EC's) business; say what ACPI shows. */
static void fans(void)
{
    struct hwinfo_firmware *f = kzalloc(sizeof *f);
    if (f == NULL)
        return;
    thermal_firmware_read(f);
    const char *fan = NULL;
    for (uint32_t i = 0; i < f->device_count && i < HWINFO_FW_DEVICES_MAX; i++)
        if (strcmp(f->devices[i].kind, "fan") == 0)
            fan = f->devices[i].path;
    if (fan != NULL)
        kprintf("Fans: controlled by the firmware; ACPI has one (%s), its speed is not read "
                "yet. Kovalen never drives them.\n", fan);
    else if (f->flags & HWINFO_FW_DEVICES_READ)
        kprintf("Fans: controlled by the firmware (the embedded controller); ACPI shows no "
                "fan to read. Kovalen never drives them.\n");
    else
        kprintf("Fans: controlled by the firmware; not read (needs the AML interpreter).\n");
    kfree(f);
}

void cmd_sensors(const char *args)
{
    while (*args == ' ')
        args++;
    if (*args != '\0') {
        kprintf("Usage: sensors   every temperature: the firmware's sensors (ACPI) and the "
                "processor's; read only\n");
        return;
    }
    firmware_sensors();
    processor_sensors();
    fans();
}
