/*
 * sensors - every temperature the kernel can read, as the System Monitor
 * shows them (G8d: the kernel shell's `sensors`, as a program). Anyone
 * may look; nothing is written (no trip point, no fan, no register).
 *
 *   the firmware's sensors  ACPI thermal zones and Intel INT3403 sensors
 *                           (HWINFO_THERMAL): now, and the lowest and
 *                           highest since boot
 *   the processor's         the package and each core, from the read-only
 *                           thermal status registers (HWINFO_CPU), as how
 *                           far below TjMax; nothing under a hypervisor
 *   the fans                what can be said: on laptops like the Legion 5
 *                           the embedded controller runs them, and ACPI
 *                           has no fan to read (HWINFO_FIRMWARE)
 */
#include "command.h"

static struct command c = {
    .name = "sensors",
    .group = HELP_GROUP_HARDWARE,
    .usage = "sensors",
    .about = "Prints every temperature: the firmware's sensors (ACPI) and the processor's, "
             "and what can be said of the fans. Read only.",
    .options = COMMAND_JSON,
};

/* Tenths of a kelvin as tenths of a degree Celsius. */
static int tenths_celsius(uint32_t dk)
{
    return (int)dk - 2732;
}

/* "40.0 C" from tenths of a kelvin. */
static void celsius(uint32_t dk, char *out, size_t size)
{
    int t = tenths_celsius(dk);
    snprintf(out, size, "%s%d.%d C", t < 0 ? "-" : "", (t < 0 ? -t : t) / 10,
             (t < 0 ? -t : t) % 10);
}

/* How a temperature is doing: near its critical level, or plainly hot. */
static const char *level_word(uint32_t dk, uint32_t critical_dk)
{
    if (critical_dk != 0) {
        if (dk + 50 >= critical_dk)
            return "HOT (near critical)";
        if (dk + 150 >= critical_dk)
            return "warm";
        return "";
    }
    if (dk >= 2732 + 900)
        return "HOT";
    if (dk >= 2732 + 700)
        return "warm";
    return "";
}

static const char *not_read_reason(const struct hwinfo_thermal_sensor *s, char *out,
                                   size_t size)
{
    if (s->flags & HWINFO_THERMAL_NO_TMP)
        return "it has no _TMP";
    if (s->flags & HWINFO_THERMAL_FAILED) {
        snprintf(out, size, "its _TMP failed (%u time%s)", s->failures,
                 s->failures == 1 ? "" : "s");
        return out;
    }
    if (s->flags & HWINFO_THERMAL_BAD_VALUE) {
        snprintf(out, size, "_TMP said 0x%x, not a temperature", s->raw);
        return out;
    }
    return "not read yet";
}

static void firmware_sensors(const struct hwinfo_thermal *t, uint32_t aml_state, bool known)
{
    if (!known || !(t->flags & HWINFO_THERMAL_SERVICE)) {
        const char *why = !known ? "the kernel did not answer"
                        : aml_state == HWINFO_AML_RUNNING
                            ? "the AML interpreter runs, but the reader does not"
                            : "they need the AML interpreter, which is off";
        if (c.json) {
            json_object(&c, "firmware");
            json_bool(&c, "read", false);
            json_string(&c, "why", why);
            json_end_object(&c);
        } else {
            command_print(&c, "Firmware sensors: not read (%s)\n", why);
        }
        return;
    }
    uint32_t count = t->count < HWINFO_THERMAL_MAX ? t->count : HWINFO_THERMAL_MAX;
    if (c.json) {
        json_object(&c, "firmware");
        json_bool(&c, "read", true);
        json_uint(&c, "poll_ms", t->poll_ms);
        json_array(&c, "sensors");
    } else if (count == 0) {
        command_print(&c, "Firmware sensors: none (no ACPI thermal zone, no INT3403 sensor)\n");
    } else {
        command_print(&c, "Firmware sensors (ACPI, read every %u s):\n", t->poll_ms / 1000);
    }
    for (uint32_t i = 0; i < count; i++) {
        const struct hwinfo_thermal_sensor *s = &t->sensors[i];
        bool valid = (s->flags & HWINFO_THERMAL_VALID) != 0;
        bool crt = (s->flags & HWINFO_THERMAL_HAS_CRT) != 0;
        char why[64];
        if (c.json) {
            json_object(&c, NULL);
            json_string(&c, "name", s->name);
            json_string(&c, "path", s->path);
            if (valid) {
                json_int(&c, "celsius_tenths", tenths_celsius(s->current_dk));
                json_int(&c, "lowest_tenths", tenths_celsius(s->min_dk));
                json_int(&c, "highest_tenths", tenths_celsius(s->max_dk));
                if (crt)
                    json_int(&c, "critical_tenths", tenths_celsius(s->critical_dk));
                json_string(&c, "level", level_word(s->current_dk, crt ? s->critical_dk : 0));
            } else {
                json_null(&c, "celsius_tenths");
                json_string(&c, "not_read", not_read_reason(s, why, sizeof why));
            }
            json_end_object(&c);
            continue;
        }
        command_print(&c, "  %-22s ", s->name);
        if (valid) {
            char now[24], lo[24], hi[24], crit[24];
            celsius(s->current_dk, now, sizeof now);
            celsius(s->min_dk, lo, sizeof lo);
            celsius(s->max_dk, hi, sizeof hi);
            command_print(&c, "%-9s (since boot %s - %s)", now, lo, hi);
            if (crt) {
                celsius(s->critical_dk, crit, sizeof crit);
                command_print(&c, ", critical %s", crit);
            }
            const char *word = level_word(s->current_dk, crt ? s->critical_dk : 0);
            if (word[0] != '\0')
                command_print(&c, "  %s", word);
        } else {
            command_print(&c, "not read: %s", not_read_reason(s, why, sizeof why));
        }
        command_print(&c, "\n  %-22s %s\n", "", s->path);
    }
    if (c.json) {
        json_end_array(&c);
        json_end_object(&c);
    }
}

static const char *processor_word(int t, int tjmax)
{
    return t >= tjmax - 5 ? "HOT (near TjMax)" : t >= tjmax - 20 ? "warm" : "";
}

static void processor_line(const char *name, int t, int tjmax)
{
    const char *word = processor_word(t, tjmax);
    if (c.json) {
        json_object(&c, NULL);
        json_string(&c, "name", name);
        json_int(&c, "celsius", t);
        json_string(&c, "level", word);
        json_end_object(&c);
    } else {
        command_print(&c, "  %-22s %d C%s%s\n", name, t, word[0] ? "  " : "", word);
    }
}

static void processor_sensors(const struct hwinfo_cpu *p, bool known)
{
    int tjmax = known ? (int)((p->temperature_target >> 16) & 0xFF) : 0;
    bool tj_ok = known && (p->msr_valid & HWINFO_MSR_TEMP_TARGET) && tjmax >= 50 &&
                 tjmax <= 130;
    bool pkg = known && (p->msr_valid & HWINFO_MSR_PKG_THERM) &&
               (p->package_therm & (1ull << 31));
    bool cores = known && (p->msr_valid & HWINFO_MSR_THERM_STATUS) != 0;
    if (!tj_ok || (!pkg && !cores)) {
        const char *why = !known ? "the kernel did not answer"
                        : p->hypervisor[0] ? "a virtual machine does not show them"
                        : !(p->msr_tried & HWINFO_MSR_THERM_STATUS)
                            ? "this processor has no digital thermal sensor Kovalen knows"
                            : "its thermal registers could not be read";
        if (c.json) {
            json_object(&c, "processor");
            json_bool(&c, "read", false);
            json_string(&c, "why", why);
            json_end_object(&c);
        } else {
            command_print(&c, "Processor: no temperatures (%s)\n", why);
        }
        return;
    }
    if (c.json) {
        json_object(&c, "processor");
        json_bool(&c, "read", true);
        json_int(&c, "tjmax_celsius", tjmax);
        json_array(&c, "sensors");
    } else {
        command_print(&c, "Processor (its own registers, TjMax %d C):\n", tjmax);
    }
    if (pkg)
        processor_line("Package", tjmax - (int)((p->package_therm >> 16) & 0x7F), tjmax);
    uint32_t count = p->core_count < HWINFO_CPUS_MAX ? p->core_count : HWINFO_CPUS_MAX;
    for (uint32_t i = 0; i < count; i++) {
        const struct hwinfo_core *k = &p->cores[i];
        if (!(k->valid & HWINFO_CORE_THERM) || !(k->therm_status & (1ull << 31)))
            continue;
        bool seen = false;                  /* two threads, one core: once */
        for (uint32_t j = 0; j < i && k->topology != HWINFO_TOPOLOGY_UNKNOWN; j++)
            seen |= p->cores[j].package == k->package && p->cores[j].core == k->core &&
                    (p->cores[j].valid & HWINFO_CORE_THERM);
        if (seen)
            continue;
        char name[24];
        snprintf(name, sizeof name, "Core %u",
                 k->topology != HWINFO_TOPOLOGY_UNKNOWN ? (unsigned)k->core
                                                        : (unsigned)k->index);
        processor_line(name, tjmax - (int)((k->therm_status >> 16) & 0x7F), tjmax);
    }
    if (c.json) {
        json_end_array(&c);
        json_end_object(&c);
    }
}

/* The fans: the firmware's (the embedded controller's) business. */
static void fans(const struct hwinfo_firmware *f, bool known)
{
    const char *fan = NULL;
    uint32_t count = known ? (f->device_count < HWINFO_FW_DEVICES_MAX ? f->device_count
                                                                      : HWINFO_FW_DEVICES_MAX)
                           : 0;
    for (uint32_t i = 0; i < count; i++)
        if (strcmp(f->devices[i].kind, "fan") == 0)
            fan = f->devices[i].path;
    bool read = known && (f->flags & HWINFO_FW_DEVICES_READ);
    if (c.json) {
        json_object(&c, "fans");
        json_string(&c, "controlled_by", "firmware");
        json_bool(&c, "acpi_read", read);
        if (fan != NULL)
            json_string(&c, "acpi_fan", fan);
        else
            json_null(&c, "acpi_fan");
        json_end_object(&c);
    } else if (fan != NULL) {
        command_print(&c, "Fans: controlled by the firmware; ACPI has one (%s), its speed is "
                          "not read yet. Kovalen never drives them.\n", fan);
    } else if (read) {
        command_print(&c, "Fans: controlled by the firmware (the embedded controller); ACPI "
                          "shows no fan to read. Kovalen never drives them.\n");
    } else {
        command_print(&c, "Fans: controlled by the firmware; not read (needs the AML "
                          "interpreter).\n");
    }
}

static int selftest(void)
{
    int failures = 0;
    static char out[8192];
    const char *plain[] = { "sensors" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "Firmware sensors") &&
                            command_contains(out, "Processor") &&
                            command_contains(out, "Fans: controlled by the firmware"),
                  "the three parts");
    const char *json[] = { "sensors", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"firmware\":{") &&
                            command_contains(out, "\"processor\":{") &&
                            command_contains(out, "\"fans\":{") &&
                            command_contains(out, "\"ok\":true"),
                  "--json");
    const char *extra[] = { "sensors", "fan" };
    COMMAND_CHECK(failures, command_run_capture(extra, 2, out, sizeof out) == 2, "usage");
    printf("sensors selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc > 1)
        return command_usage(&c, "sensors takes no arguments");
    /* Large answers (a few KiB each): static, not on the stack. */
    static struct hwinfo_thermal thermal;
    static struct hwinfo_cpu cpu;
    static struct hwinfo_firmware firmware;
    bool thermal_ok = hwinfo(HWINFO_THERMAL, &thermal, sizeof thermal, 0) >= 0;
    bool cpu_ok = hwinfo(HWINFO_CPU, &cpu, sizeof cpu, 0) >= 0;
    bool firmware_ok = hwinfo(HWINFO_FIRMWARE, &firmware, sizeof firmware, 0) >= 0;
    firmware_sensors(&thermal, firmware_ok ? firmware.aml_state : HWINFO_AML_NOT_STARTED,
                     thermal_ok);
    processor_sensors(&cpu, cpu_ok);
    fans(&firmware, firmware_ok);
    return command_end(&c);
}
