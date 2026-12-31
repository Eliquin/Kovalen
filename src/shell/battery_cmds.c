/*
 * battery_cmds.c - `battery`: the batteries, the charger, the lid and the
 * power policy, as the kernel's power service sees them (the same values
 * as the desktop's battery icon and the System Monitor: HWINFO_POWER,
 * drivers/acpi/battery.h). Anyone may look.
 *
 *   battery                          everything
 *   battery simulate PERCENT [ac]    root, only with the test SSDT
 *   battery simulate lid open|closed (tests/acpi/ktest-ssdt.asl): drive
 *   battery simulate off             its battery, charger and lid through
 *                                    a simulated EC (drivers/acpi/ec_sim.h)
 *                                    - for the end-to-end test and the
 *                                    screenshots; refused on real firmware
 */
#include "shell/battery_cmds.h"
#include "shell/users.h"
#include "drivers/acpi/battery.h"
#include "drivers/acpi/ec_sim.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

#define UNKNOWN HWINFO_POWER_UNKNOWN

static void print_minutes(uint32_t minutes)
{
    if (minutes / 60 > 0)
        kprintf("%u h %02u min", minutes / 60, minutes % 60);
    else
        kprintf("%u min", minutes);
}

static void print_energy(const char *label, uint32_t mwh)
{
    if (mwh == UNKNOWN)
        kprintf("%s unknown", label);
    else
        kprintf("%s %u.%03u Wh", label, mwh / 1000, mwh % 1000);
}

static void print_tenths(uint32_t tenths)
{
    kprintf("%u.%u %%", tenths / 10, tenths % 10);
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

static void print_battery(const struct hwinfo_battery *b)
{
    kprintf("  %s", b->path);
    if (!(b->flags & HWINFO_BAT_PRESENT)) {
        kprintf(": no battery in the slot\n");
        return;
    }
    if (b->model[0] || b->manufacturer[0])
        kprintf("  %s%s%s%s%s", b->model, b->manufacturer[0] ? " (" : "", b->manufacturer,
                b->technology[0] ? ", " : "", b->technology);
    if (b->manufacturer[0])
        kprintf(")");
    kprintf("\n    ");
    if (b->percent != UNKNOWN)
        print_tenths(b->percent);
    else
        kprintf("charge unknown");
    kprintf(", %s", battery_state_name(b->state));
    if (b->flags & HWINFO_BAT_CRITICAL)
        kprintf(", CRITICAL");
    if (b->flags & HWINFO_BAT_READ_FAILED)
        kprintf(" (the last reading failed)");
    kprintf("\n    ");
    print_energy("Remaining", b->remaining_mwh);
    print_energy(", full", b->full_mwh);
    print_energy(", design", b->design_mwh);
    kprintf("\n    Wear ");
    if (b->wear != UNKNOWN)
        print_tenths(b->wear);
    else
        kprintf("unknown");
    kprintf(", cycles ");
    if (b->cycles != UNKNOWN && (b->flags & HWINFO_BAT_BIX))
        kprintf("%u", b->cycles);
    else
        kprintf("unknown");
    kprintf("\n    Rate ");
    if (b->rate_mw != UNKNOWN)
        kprintf("%u.%03u W", b->rate_mw / 1000, b->rate_mw % 1000);
    else
        kprintf("unknown");
    if (b->voltage_mv != UNKNOWN)
        kprintf(", voltage %u.%03u V", b->voltage_mv / 1000, b->voltage_mv % 1000);
    if (b->design_voltage_mv != UNKNOWN)
        kprintf(" (design %u.%03u V)", b->design_voltage_mv / 1000, b->design_voltage_mv % 1000);
    kprintf("\n    Firmware: %s, %s", (b->flags & HWINFO_BAT_BIX) ? "_BIX" : "_BIF",
            (b->flags & HWINFO_BAT_UNIT_MA) ? "mA/mAh (converted)" : "mW/mWh");
    print_energy("; warning level", b->warning_mwh);
    print_energy(", low", b->low_mwh);
    if (b->serial[0])
        kprintf("; serial %s", b->serial);
    kprintf("\n");
}

static void show(void)
{
    struct hwinfo_power p;
    battery_read(&p, shell_is_root());
    if (!(p.flags & HWINFO_POWER_SERVICE)) {
        kprintf("battery: the power service is not running (it needs the AML interpreter: "
                "'acpi')\n");
        return;
    }
    uint32_t present = 0;
    for (uint32_t i = 0; i < p.battery_count; i++)
        present += (p.batteries[i].flags & HWINFO_BAT_PRESENT) != 0;
    if (p.battery_count == 0) {
        kprintf("Battery: none\n");
    } else if (present == 0) {
        kprintf("Battery: none in the slot\n");
    } else {
        kprintf("Battery: ");
        if (p.percent != UNKNOWN)
            print_tenths(p.percent);
        else
            kprintf("charge unknown");
        kprintf(", %s", battery_state_name(p.state));
        if (p.minutes != UNKNOWN) {
            kprintf(", ");
            print_minutes(p.minutes);
            kprintf(p.state == HWINFO_POWER_STATE_CHARGING ? " to full" : " left");
        }
        kprintf("\n");
    }
    for (uint32_t i = 0; i < p.battery_count; i++)
        print_battery(&p.batteries[i]);
    if (p.flags & HWINFO_POWER_AC_PRESENT)
        kprintf("Charger: %s\n", (p.flags & HWINFO_POWER_AC_ONLINE) ? "plugged in" : "unplugged");
    else
        kprintf("Charger: no AC adapter device\n");
    if (p.flags & HWINFO_POWER_LID_PRESENT)
        kprintf("Lid: %s; closing it %s\n", (p.flags & HWINFO_POWER_LID_OPEN) ? "open" : "closed",
                p.lid_action == HWINFO_LID_NOTHING ? "does nothing (Settings > Power)"
                                                   : "shuts down");
    if (present > 0)
        kprintf("Low battery: warnings at %u %% and %u %%, a clean shutdown at %u %%; now: %s\n",
                p.warn_low, p.warn_very_low, p.shutdown_at, warning_name(p.warning));
    if (p.button == HWINFO_POWER_BUTTON_ASKING)
        kprintf("Power button: asking; shuts down in %u s\n", p.button_seconds);
    if (p.flags & HWINFO_POWER_SHUTTING_DOWN)
        kprintf("Shutting down (%s)\n",
                p.shutdown_reason == HWINFO_POWER_REASON_BATTERY ? "battery empty"
                : p.shutdown_reason == HWINFO_POWER_REASON_LID   ? "lid closed"
                : p.shutdown_reason == HWINFO_POWER_REASON_THERMAL ? "too hot"
                                                                 : "power button");
    kprintf("(%lu readings, %lu firmware events)\n", p.refreshes, p.events);
}

#ifndef KOVALEN_RELEASE
/* `battery simulate`, the test SSDT's battery: the development kernel's
 * only (a release kernel carries no test firmware to drive, audit 13). */
static bool parse_percent(const char *s, uint32_t *out)
{
    uint32_t v = 0;
    size_t n = 0;
    while (s[n] >= '0' && s[n] <= '9' && n < 4)
        v = v * 10 + (uint32_t)(s[n++] - '0');
    if (n == 0 || (s[n] != '\0' && s[n] != ' ') || v > 100)
        return false;
    *out = v;
    return true;
}

static void simulate(const char *args)
{
    if (!shell_is_root()) {
        kprintf("battery: only root may simulate\n");
        return;
    }
    battery_simulate(args);
}

void battery_simulate(const char *args)
{
    while (*args == ' ')
        args++;
    if (strcmp(args, "off") == 0) {
        ec_sim_detach();
        battery_poke();
        kprintf("The simulated EC is gone: the test battery reads its defaults.\n");
        return;
    }
    if (!ec_sim_attached()) {
        int err = ec_sim_attach();
        if (err == -ENOENT) {
            kprintf("battery: simulate works only with the test SSDT "
                    "(tests/acpi/ktest-ssdt.aml); this firmware has none\n");
            return;
        }
        if (err != 0) {
            kprintf("battery: the simulated EC could not be attached (%s)\n", error_name(err));
            return;
        }
    }
    if (strncmp(args, "lid ", 4) == 0) {
        const char *how = args + 4;
        if (strcmp(how, "open") != 0 && strcmp(how, "closed") != 0) {
            kprintf("Usage: battery simulate lid open|closed\n");
            return;
        }
        ec_sim_lid(strcmp(how, "open") == 0);
        kprintf("Lid %s.\n", how);
        return;
    }
    uint32_t percent;
    if (!parse_percent(args, &percent)) {
        kprintf("Usage: battery simulate PERCENT [ac] | lid open|closed | off\n");
        return;
    }
    const char *rest = args;
    while (*rest != '\0' && *rest != ' ')
        rest++;
    while (*rest == ' ')
        rest++;
    bool ac = strcmp(rest, "ac") == 0;
    if (!ac && *rest != '\0') {
        kprintf("Usage: battery simulate PERCENT [ac]\n");
        return;
    }
    ec_sim_battery_percent(percent, ac);
    kprintf("Simulated: %u %%, %s.\n", percent, ac ? "charger plugged in" : "on battery");
}
#endif

void cmd_battery(const char *args)
{
    while (*args == ' ')
        args++;
    if (args[0] == '\0') {
        show();
#ifndef KOVALEN_RELEASE
    } else if (strncmp(args, "simulate", 8) == 0 && (args[8] == ' ' || args[8] == '\0')) {
        simulate(args + 8);
#endif
    } else {
#ifndef KOVALEN_RELEASE
        kprintf("Usage: battery              the battery, the charger, the lid\n"
                "       battery simulate ... (root, test SSDT only: PERCENT [ac] | "
                "lid open|closed | off)\n");
#else
        kprintf("Usage: battery              the battery, the charger, the lid\n");
#endif
    }
}
