/*
 * battery - the batteries, the charger, the lid and the low-battery policy
 * (G8d: the kernel shell's `battery`, as a program). It reads the same
 * answer as the desktop's battery icon and the System Monitor
 * (HWINFO_POWER, abi/hwinfo.h); anyone may look, and the batteries'
 * serial numbers are there for root only (the kernel masks them).
 *
 * `battery simulate ...` (the test SSDT's simulated EC, for the end-to-end
 * tests) stays in the kernel's console: it drives a kernel test fixture
 * that no system call reaches, on purpose.
 */
#include "command.h"

#define UNKNOWN HWINFO_POWER_UNKNOWN

static struct command c = {
    .name = "battery",
    .group = HELP_GROUP_POWER,
    .usage = "battery",
    .about = "Prints the batteries, the charger, the lid and the low-battery policy.",
    .options = COMMAND_JSON,
};

static const char *state_name(uint32_t state)
{
    switch (state) {
    case HWINFO_POWER_STATE_DISCHARGING: return "discharging";
    case HWINFO_POWER_STATE_CHARGING:    return "charging";
    case HWINFO_POWER_STATE_FULL:        return "full";
    case HWINFO_POWER_STATE_IDLE:        return "plugged in, not charging";
    default:                             return "no battery";
    }
}

static const char *warning_name(uint32_t w)
{
    switch (w) {
    case HWINFO_POWER_WARN_LOW:      return "battery low";
    case HWINFO_POWER_WARN_VERY_LOW: return "battery very low";
    case HWINFO_POWER_WARN_EMPTY:    return "battery empty: shutting down";
    default:                         return "none";
    }
}

static const char *reason_name(uint32_t r)
{
    switch (r) {
    case HWINFO_POWER_REASON_BATTERY: return "battery empty";
    case HWINFO_POWER_REASON_LID:     return "lid closed";
    case HWINFO_POWER_REASON_THERMAL: return "too hot";
    case HWINFO_POWER_REASON_BUTTON:  return "power button";
    default:                          return "none";
    }
}

/* "12.345 Wh" or "unknown": thousandths of a unit. */
static void thousandths(char *out, size_t size, uint32_t value, const char *unit)
{
    if (value == UNKNOWN)
        snprintf(out, size, "unknown");
    else
        snprintf(out, size, "%u.%03u %s", value / 1000, value % 1000, unit);
}

static void tenths(char *out, size_t size, uint32_t value)
{
    if (value == UNKNOWN)
        snprintf(out, size, "unknown");
    else
        snprintf(out, size, "%u.%u %%", value / 10, value % 10);
}

/* A value that may be UNKNOWN, as JSON: the number or null. */
static void json_known(const char *key, uint32_t value)
{
    if (value == UNKNOWN)
        json_null(&c, key);
    else
        json_uint(&c, key, value);
}

static void print_battery(const struct hwinfo_battery *b)
{
    command_print(&c, "  %s", b->path);
    if (!(b->flags & HWINFO_BAT_PRESENT)) {
        command_print(&c, ": no battery in the slot\n");
        return;
    }
    if (b->model[0] || b->manufacturer[0])
        command_print(&c, "  %s%s%s%s%s%s", b->model, b->manufacturer[0] ? " (" : "",
                      b->manufacturer, b->technology[0] ? ", " : "", b->technology,
                      b->manufacturer[0] ? ")" : "");
    char a[24], f[24], d[24];
    tenths(a, sizeof a, b->percent);
    command_print(&c, "\n    %s, %s%s%s\n", b->percent == UNKNOWN ? "charge unknown" : a,
                  state_name(b->state), (b->flags & HWINFO_BAT_CRITICAL) ? ", CRITICAL" : "",
                  (b->flags & HWINFO_BAT_READ_FAILED) ? " (the last reading failed)" : "");
    thousandths(a, sizeof a, b->remaining_mwh, "Wh");
    thousandths(f, sizeof f, b->full_mwh, "Wh");
    thousandths(d, sizeof d, b->design_mwh, "Wh");
    command_print(&c, "    Remaining %s, full %s, design %s\n", a, f, d);
    tenths(a, sizeof a, b->wear);
    if (b->cycles != UNKNOWN && (b->flags & HWINFO_BAT_BIX))
        snprintf(f, sizeof f, "%u", b->cycles);
    else
        snprintf(f, sizeof f, "unknown");
    command_print(&c, "    Wear %s, cycles %s\n", a, f);
    thousandths(a, sizeof a, b->rate_mw, "W");
    command_print(&c, "    Rate %s", a);
    if (b->voltage_mv != UNKNOWN) {
        thousandths(a, sizeof a, b->voltage_mv, "V");
        command_print(&c, ", voltage %s", a);
    }
    if (b->design_voltage_mv != UNKNOWN) {
        thousandths(a, sizeof a, b->design_voltage_mv, "V");
        command_print(&c, " (design %s)", a);
    }
    thousandths(a, sizeof a, b->warning_mwh, "Wh");
    thousandths(f, sizeof f, b->low_mwh, "Wh");
    command_print(&c, "\n    Firmware: %s, %s; warning level %s, low %s",
                  (b->flags & HWINFO_BAT_BIX) ? "_BIX" : "_BIF",
                  (b->flags & HWINFO_BAT_UNIT_MA) ? "mA/mAh (converted)" : "mW/mWh", a, f);
    if (b->serial[0])
        command_print(&c, "; serial %s", b->serial);
    command_print(&c, "\n");
}

static void json_battery(const struct hwinfo_battery *b)
{
    json_object(&c, NULL);
    json_string(&c, "path", b->path);
    json_bool(&c, "present", (b->flags & HWINFO_BAT_PRESENT) != 0);
    if (b->flags & HWINFO_BAT_PRESENT) {
        json_string(&c, "model", b->model);
        json_string(&c, "manufacturer", b->manufacturer);
        json_string(&c, "technology", b->technology);
        if (b->serial[0])
            json_string(&c, "serial", b->serial);
        json_string(&c, "state", state_name(b->state));
        json_bool(&c, "critical", (b->flags & HWINFO_BAT_CRITICAL) != 0);
        json_bool(&c, "last_reading_failed", (b->flags & HWINFO_BAT_READ_FAILED) != 0);
        json_known("percent_tenths", b->percent);
        json_known("remaining_mwh", b->remaining_mwh);
        json_known("full_mwh", b->full_mwh);
        json_known("design_mwh", b->design_mwh);
        json_known("wear_tenths", b->wear);
        json_known("cycles", (b->flags & HWINFO_BAT_BIX) ? b->cycles : UNKNOWN);
        json_known("rate_mw", b->rate_mw);
        json_known("voltage_mv", b->voltage_mv);
        json_known("design_voltage_mv", b->design_voltage_mv);
    }
    json_end_object(&c);
}

static int show(void)
{
    static struct hwinfo_power p;
    int err = power_status(&p);
    if (err < 0) {
        command_error(&c, err, "can't read the power state");
        return 1;
    }
    if (!(p.flags & HWINFO_POWER_SERVICE)) {
        command_error(&c, -ENODEV, "the power service is not running (it needs "
                                   "the firmware's AML interpreter)");
        return 1;
    }
    uint32_t count = p.battery_count < HWINFO_BATTERIES_MAX ? p.battery_count
                                                            : HWINFO_BATTERIES_MAX;
    uint32_t present = 0;
    for (uint32_t i = 0; i < count; i++)
        present += (p.batteries[i].flags & HWINFO_BAT_PRESENT) != 0;
    bool ac = (p.flags & HWINFO_POWER_AC_PRESENT) != 0;
    bool lid = (p.flags & HWINFO_POWER_LID_PRESENT) != 0;

    if (c.json) {
        json_uint(&c, "batteries_present", present);
        json_string(&c, "state", state_name(present ? p.state : HWINFO_POWER_STATE_NONE));
        json_known("percent_tenths", present ? p.percent : UNKNOWN);
        json_known("minutes", present ? p.minutes : UNKNOWN);
        json_array(&c, "batteries");
        for (uint32_t i = 0; i < count; i++)
            json_battery(&p.batteries[i]);
        json_end_array(&c);
        if (ac)
            json_bool(&c, "charger_plugged_in", (p.flags & HWINFO_POWER_AC_ONLINE) != 0);
        else
            json_null(&c, "charger_plugged_in");
        if (lid) {
            json_bool(&c, "lid_open", (p.flags & HWINFO_POWER_LID_OPEN) != 0);
            json_string(&c, "lid_closing", p.lid_action == HWINFO_LID_NOTHING ? "nothing"
                                                                              : "shuts down");
        } else {
            json_null(&c, "lid_open");
        }
        json_object(&c, "low_battery");
        json_uint(&c, "warn_percent", p.warn_low);
        json_uint(&c, "very_low_percent", p.warn_very_low);
        json_uint(&c, "shutdown_percent", p.shutdown_at);
        json_string(&c, "now", warning_name(p.warning));
        json_end_object(&c);
        json_bool(&c, "shutting_down", (p.flags & HWINFO_POWER_SHUTTING_DOWN) != 0);
        if (p.flags & HWINFO_POWER_SHUTTING_DOWN)
            json_string(&c, "shutdown_reason", reason_name(p.shutdown_reason));
        json_uint(&c, "readings", p.refreshes);
        json_uint(&c, "firmware_events", p.events);
        return 0;
    }

    char text[24];
    if (count == 0) {
        command_print(&c, "Battery: none\n");
    } else if (present == 0) {
        command_print(&c, "Battery: none in the slot\n");
    } else {
        tenths(text, sizeof text, p.percent);
        command_print(&c, "Battery: %s, %s", p.percent == UNKNOWN ? "charge unknown" : text,
                      state_name(p.state));
        if (p.minutes != UNKNOWN) {
            if (p.minutes >= 60)
                command_print(&c, ", %u h %02u min", p.minutes / 60, p.minutes % 60);
            else
                command_print(&c, ", %u min", p.minutes);
            command_print(&c, p.state == HWINFO_POWER_STATE_CHARGING ? " to full" : " left");
        }
        command_print(&c, "\n");
    }
    for (uint32_t i = 0; i < count; i++)
        print_battery(&p.batteries[i]);
    if (ac)
        command_print(&c, "Charger: %s\n",
                      (p.flags & HWINFO_POWER_AC_ONLINE) ? "plugged in" : "unplugged");
    else
        command_print(&c, "Charger: no AC adapter device\n");
    if (lid)
        command_print(&c, "Lid: %s; closing it %s\n",
                      (p.flags & HWINFO_POWER_LID_OPEN) ? "open" : "closed",
                      p.lid_action == HWINFO_LID_NOTHING ? "does nothing (Settings > Power)"
                                                         : "shuts down");
    if (present > 0)
        command_print(&c, "Low battery: warnings at %u %% and %u %%, a clean shutdown at "
                          "%u %%; now: %s\n",
                      p.warn_low, p.warn_very_low, p.shutdown_at, warning_name(p.warning));
    if (p.button == HWINFO_POWER_BUTTON_ASKING)
        command_print(&c, "Power button: asking; shuts down in %u s\n", p.button_seconds);
    if (p.flags & HWINFO_POWER_SHUTTING_DOWN)
        command_print(&c, "Shutting down (%s)\n", reason_name(p.shutdown_reason));
    command_print(&c, "(%lu readings, %lu firmware events)\n", (unsigned long)p.refreshes,
                  (unsigned long)p.events);
    return 0;
}

/* The test machine (QEMU with the test SSDT, tests/acpi/ktest-ssdt.asl)
 * has the power service; without it the answer is the clean refusal. */
static int selftest(void)
{
    int failures = 0;
    static char out[4096];
    static struct hwinfo_power p;
    bool service = power_status(&p) == 0 && (p.flags & HWINFO_POWER_SERVICE);
    const char *plain[] = { "battery" };
    int code = command_run_capture(plain, 1, out, sizeof out);
    if (service) {
        COMMAND_CHECK(failures, code == 0 && command_contains(out, "Battery: ") &&
                                command_contains(out, "readings"), "the report");
    } else {
        COMMAND_CHECK(failures, code == 1 && command_contains(out, "not running"),
                      "the refusal without the power service");
    }
    const char *json[] = { "battery", "--json" };
    code = command_run_capture(json, 2, out, sizeof out);
    COMMAND_CHECK(failures, code == (service ? 0 : 1) &&
                            command_contains(out, "\"command\":\"battery\"") &&
                            (!service || command_contains(out, "\"batteries\":[")),
                  "--json");
    const char *extra[] = { "battery", "simulate", "50" };
    COMMAND_CHECK(failures, command_run_capture(extra, 3, out, sizeof out) == 2 &&
                            command_contains(out, "kernel's console"),
                  "simulate is the console's");
    printf("battery selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc > 1 && strcmp(argv[1], "simulate") == 0)
        return command_usage(&c, "battery simulate drives the test firmware's simulated "
                                 "EC: type it in the kernel's console");
    if (argc > 1)
        return command_usage(&c, "battery takes no arguments");
    show();             /* a failure is in c's status and errors already */
    return command_end(&c);
}
