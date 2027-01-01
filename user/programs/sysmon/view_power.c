/*
 * view_power.c - the Power page: the battery in detail, the power drawn
 * over the last ten minutes, the charger, the lid and the low-battery
 * levels the kernel acts on, the display backlight (the level Kovalen set
 * and how - the Intel GPU's PWM, the firmware's _BCM or software - with
 * the firmware's own view, _BQC, beside it: K1048), and the fans (the
 * firmware's).
 *
 * The power kit's cards (docs/POWER.md): where the power goes (the
 * battery, the package and its parts side by side - never added - the
 * platform, the rest as an estimate), the processor's energy and idle
 * states (the owner's card: every cpu.power.* and idle sensor), the
 * busiest wake-up sources, the estimate per program, and the devices'
 * power states. Every value says what it is: measured power, measured
 * energy, estimate, activity only, or unavailable with the reason.
 *
 * Everything comes from the kernel's kept answers - HWINFO_POWER (the
 * power service: _BST, _BIX, _PSR, _LID), HWINFO_FIRMWARE (the
 * backlight's _BCL and _BQC) and the power kit's (HWINFO_ENERGY and the
 * rest, sample.c's build_power_kit) - through the snapshot; the graph is the
 * battery rate sensor's history (sample.c keeps it, one value a sample).
 * Nothing here changes anything: the lid's setting is in Settings >
 * Power, and the brightness slider (the panel's pop-over, Settings >
 * Display) is what sets the backlight. The graph leaves out the
 * samples the firmware gave no rate for (sample.c), so a stale 0 W
 * doesn't pull the average down.
 */
#include "sysmon.h"

#define DOT " \xC2\xB7 "

#define ROW(rows, n, max, l, c, ...) do { if ((n) < (max)) {                         \
        strlcpy((rows)[n].label, (l), sizeof (rows)[n].label);                         \
        snprintf((rows)[n].value, sizeof (rows)[n].value, __VA_ARGS__);                \
        (rows)[n].color = (c); (n)++; } } while (0)

static void energy(uint32_t mwh, char *out, size_t size)
{
    if (mwh == HWINFO_POWER_UNKNOWN)
        snprintf(out, size, "unknown");
    else
        snprintf(out, size, "%u.%u Wh", mwh / 1000, (mwh % 1000) / 100);
}

static const struct hwinfo_battery *first_battery(const struct snapshot *snap)
{
    for (uint32_t i = 0; snap->power_valid && i < snap->power.battery_count &&
                         i < HWINFO_BATTERIES_MAX; i++)
        if (snap->power.batteries[i].flags & HWINFO_BAT_PRESENT)
            return &snap->power.batteries[i];
    return NULL;
}

/* The battery card's rows. */
size_t power_battery_rows(const struct snapshot *snap, struct info_row *rows, size_t max)
{
    size_t n = 0;
    const struct hwinfo_power *p = &snap->power;
    const struct hwinfo_battery *b = first_battery(snap);
    char a[48], c[48], d[48];
    if (!snap->power_valid) {
        ROW(rows, n, max, "Battery", KUI_C_DISABLED,
            "not read: the kernel's power service needs the AML interpreter");
        return n;
    }
    if (b == NULL) {
        ROW(rows, n, max, "Battery", KUI_C_DISABLED, "none (a desktop, or a virtual machine)");
        return n;
    }
    if (p->percent != HWINFO_POWER_UNKNOWN)
        ROW(rows, n, max, "Charge", KUI_C_TEXT, "%u.%u %% \xC2\xB7 %s%s", p->percent / 10,
            p->percent % 10, power_state_text(p->state),
            (b->flags & HWINFO_BAT_CRITICAL) ? " \xC2\xB7 CRITICAL" : "");
    else
        ROW(rows, n, max, "Charge", KUI_C_DISABLED, "unknown \xC2\xB7 %s", power_state_text(p->state));
    if (p->minutes != HWINFO_POWER_UNKNOWN)
        ROW(rows, n, max, p->state == HWINFO_POWER_STATE_CHARGING ? "Time to full" : "Time left",
            KUI_C_TEXT, "%u h %02u min (the firmware's rate now)", p->minutes / 60,
            p->minutes % 60);
    if (b->rate_mw != HWINFO_POWER_UNKNOWN)
        ROW(rows, n, max, "Rate", KUI_C_TEXT, "%u.%03u W %s", b->rate_mw / 1000, b->rate_mw % 1000,
            p->state == HWINFO_POWER_STATE_CHARGING ? "into the battery" : "drawn");
    else
        ROW(rows, n, max, "Rate", KUI_C_DISABLED, "the battery doesn't say");
    if (b->voltage_mv != HWINFO_POWER_UNKNOWN) {
        if (b->design_voltage_mv != HWINFO_POWER_UNKNOWN)
            snprintf(a, sizeof a, " (design %u.%03u V)", b->design_voltage_mv / 1000,
                     b->design_voltage_mv % 1000);
        else
            a[0] = '\0';
        ROW(rows, n, max, "Voltage", KUI_C_TEXT, "%u.%03u V%s", b->voltage_mv / 1000,
            b->voltage_mv % 1000, a);
    }
    energy(b->remaining_mwh, a, sizeof a);
    energy(b->full_mwh, c, sizeof c);
    energy(b->design_mwh, d, sizeof d);
    ROW(rows, n, max, "Energy", KUI_C_TEXT, "%s left \xC2\xB7 full %s \xC2\xB7 design %s", a, c, d);
    if (b->wear != HWINFO_POWER_UNKNOWN)
        ROW(rows, n, max, "Wear", b->wear > 400 ? KUI_C_WARNING : KUI_C_TEXT,
            "%u.%u %% of the design capacity lost", b->wear / 10, b->wear % 10);
    if (b->cycles != HWINFO_POWER_UNKNOWN && (b->flags & HWINFO_BAT_BIX))
        ROW(rows, n, max, "Cycles", KUI_C_TEXT, "%u", b->cycles);
    energy(b->warning_mwh, a, sizeof a);
    energy(b->low_mwh, c, sizeof c);
    ROW(rows, n, max, "Firmware levels", KUI_C_TEXT, "warning at %s, low at %s", a, c);
    ROW(rows, n, max, "Model", KUI_C_TEXT, "%s%s%s%s%s", b->manufacturer,
        b->manufacturer[0] ? " " : "", b->model, b->technology[0] ? ", " : "", b->technology);
    ROW(rows, n, max, "Reported as", KUI_C_TEXT_2, "%s, %s%s \xC2\xB7 %s",
        (b->flags & HWINFO_BAT_BIX) ? "_BIX" : "_BIF",
        (b->flags & HWINFO_BAT_UNIT_MA) ? "mA/mAh (converted)" : "mW/mWh",
        (b->flags & HWINFO_BAT_READ_FAILED) ? ", last _BST failed" : "", b->path);
    return n;
}

/* The charger, lid and policy card's rows. */
size_t power_policy_rows(const struct snapshot *snap, struct info_row *rows, size_t max)
{
    size_t n = 0;
    const struct hwinfo_power *p = &snap->power;
    if (!snap->power_valid) {
        ROW(rows, n, max, "Charger", KUI_C_DISABLED, "not read (no AML interpreter)");
        return n;
    }
    if (p->flags & HWINFO_POWER_AC_PRESENT)
        ROW(rows, n, max, "Charger", KUI_C_TEXT, "%s",
            (p->flags & HWINFO_POWER_AC_ONLINE) ? "plugged in" : "not plugged in");
    else
        ROW(rows, n, max, "Charger", KUI_C_DISABLED, "no AC adapter device in the firmware");
    if (p->flags & HWINFO_POWER_LID_PRESENT)
        ROW(rows, n, max, "Lid", KUI_C_TEXT, "%s \xC2\xB7 closing it %s \xC2\xB7 closed %u time%s",
            (p->flags & HWINFO_POWER_LID_OPEN) ? "open" : "closed",
            p->lid_action == HWINFO_LID_NOTHING ? "does nothing (Settings > Power)"
                                                : "shuts down cleanly",
            p->lid_closes, p->lid_closes == 1 ? "" : "s");
    else
        ROW(rows, n, max, "Lid", KUI_C_DISABLED, "none");
    ROW(rows, n, max, "Low battery", KUI_C_TEXT,
        "warning at %u %%, again at %u %%, clean shutdown at %u %%", p->warn_low,
        p->warn_very_low, p->shutdown_at);
    ROW(rows, n, max, "Warning now", p->warning == HWINFO_POWER_WARN_NONE ? KUI_C_TEXT
                                                                          : KUI_C_WARNING,
        "%s", p->warning == HWINFO_POWER_WARN_LOW        ? "battery low"
              : p->warning == HWINFO_POWER_WARN_VERY_LOW ? "battery very low"
              : p->warning == HWINFO_POWER_WARN_EMPTY    ? "battery empty: shutting down"
                                                         : "none");
    ROW(rows, n, max, "Power button", KUI_C_TEXT, "%s",
        p->button == HWINFO_POWER_BUTTON_ASKING ? "pressed: asking \"Shut down?\""
                                                : "asks before shutting down");
    ROW(rows, n, max, "Firmware reads", KUI_C_TEXT_2, "%lu since boot, %lu woken by the firmware",
        (unsigned long)p->refreshes, (unsigned long)p->events);
    return n;
}

/* K1048: the level Kovalen set, and how (HWINFO_ENERGY: the power kit's
 * backlight report, src/drivers/backlight.h). The firmware's _BQC is not
 * it: Kovalen dims through the Intel GPU's PWM where it can, which the
 * firmware never hears of (on the Legion _BQC stays at 100 at any
 * brightness). */
static void backlight_set_rows(const struct snapshot *snap, struct info_row *rows, size_t *n,
                               size_t max)
{
    if (!snap->kit_valid) {
        ROW(rows, *n, max, "Brightness", KUI_C_DISABLED, "not reported by this kernel");
        return;
    }
    const struct hwinfo_energy *e = &snap->energy;
    char level[24];
    if (e->backlight_percent == HWINFO_POWER_UNKNOWN || !(e->backlight_flags & HWINFO_BL_SET))
        strlcpy(level, "not set since start", sizeof level);
    else
        snprintf(level, sizeof level, "%u %%", e->backlight_percent);
    switch (e->backlight_way) {
    case HWINFO_BL_INTEL:
        ROW(rows, *n, max, "Brightness", KUI_C_TEXT, "%s" DOT "the Intel GPU's PWM", level);
        if (!(e->backlight_flags & HWINFO_BL_READ) || e->backlight_frequency == 0) {
            ROW(rows, *n, max, "PWM duty", KUI_C_DISABLED, "its registers could not be read");
        } else {
            /* The duty out of the period, as the panel gets it (already
             * the right way up for an inverted PWM), to a tenth. */
            uint64_t permille = (uint64_t)e->backlight_duty * 1000u / e->backlight_frequency;
            ROW(rows, *n, max, "PWM duty", KUI_C_TEXT, "%u of %u (%u.%u %%)%s%s",
                e->backlight_duty, e->backlight_frequency, (unsigned)(permille / 10),
                (unsigned)(permille % 10),
                (e->backlight_flags & HWINFO_BL_PWM_ON) ? "" : DOT "the PWM is off",
                (e->backlight_flags & HWINFO_BL_PANEL_ON) ? "" : DOT "the panel's power is off");
        }
        break;
    case HWINFO_BL_ACPI:
        ROW(rows, *n, max, "Brightness", KUI_C_TEXT, "%s" DOT "the firmware's _BCM", level);
        break;
    case HWINFO_BL_NONE:
        ROW(rows, *n, max, "Brightness", KUI_C_TEXT, "%s" DOT "dimmed in software (no "
            "backlight control found)", level);
        break;
    default:
        ROW(rows, *n, max, "Brightness", KUI_C_TEXT_2, "%s" DOT "the way is chosen when the "
            "slider first moves", level);
        break;
    }
}

/* The backlight card's rows: the level Kovalen set and how (K1048), then
 * the firmware's view - its levels and _BQC. */
size_t power_backlight_rows(const struct snapshot *snap, struct info_row *rows, size_t max)
{
    size_t n = 0;
    const struct hwinfo_firmware *f = &snap->firmware;
    if (!snap->firmware_valid && !snap->kit_valid) {
        ROW(rows, n, max, "Backlight", KUI_C_DISABLED, "not read (no AML interpreter)");
        return n;
    }
    backlight_set_rows(snap, rows, &n, max);
    if (!snap->firmware_valid) {
        ROW(rows, n, max, "Firmware (_BQC)", KUI_C_DISABLED, "not read (no AML interpreter)");
        return n;
    }
    if (!(f->backlight_flags & HWINFO_BACKLIGHT_PRESENT)) {
        ROW(rows, n, max, "Firmware", KUI_C_DISABLED,
            "no display with ACPI brightness levels (_BCL)");
        return n;
    }
    ROW(rows, n, max, "Display", KUI_C_TEXT, "%s", f->backlight_path);
    if (f->backlight_flags & HWINFO_BACKLIGHT_LEVELS) {
        ROW(rows, n, max, "Levels", KUI_C_TEXT, "%u, from %u to %u%s", f->backlight_count,
            f->backlight_min, f->backlight_max,
            f->backlight_max == 100 ? " (per cent)" : "");
        ROW(rows, n, max, "Firmware's own", KUI_C_TEXT, "%u on the charger, %u on battery",
            f->backlight_ac, f->backlight_battery);
    } else {
        ROW(rows, n, max, "Levels", KUI_C_DISABLED, "_BCL did not answer a list");
    }
    if (f->backlight_flags & HWINFO_BACKLIGHT_CURRENT)
        /* The kernel reads _BQC every 10 s: a level older than two reads
         * is the last good one, kept while reads failed (K653). It is the
         * firmware's view only: dimming through the Intel PWM never
         * reaches it (K1048). */
        ROW(rows, n, max, "Firmware (_BQC)", KUI_C_TEXT_2, "%u%s", f->backlight_current,
            f->backlight_age_ms > 20000 ? " (an older reading)" : "");
    else
        ROW(rows, n, max, "Firmware (_BQC)", KUI_C_DISABLED, "not reported by the firmware");
    return n;
}

/* ------------------------------------------------------- the power kit -- */

static const struct sensor *sensor_of(const struct snapshot *snap, const char *key)
{
    for (uint32_t i = 0; i < snap->sensor_count; i++)
        if (strcmp(snap->sensors[i].key, key) == 0)
            return &snap->sensors[i];
    return NULL;
}

/* A sensor's value and what it is ("measured power", "estimate"), or
 * "unavailable - why". Never adds two sensors together. */
static void sensor_row(struct info_row *rows, size_t *n, size_t max, const struct snapshot *snap,
                       const char *key, const char *label, const char *kind)
{
    const struct sensor *sen = sensor_of(snap, key);
    char v[32], a[32];
    if (sen == NULL) {
        /* sample.c leaves out a RAPL part the processor refused (graphics
         * and DRAM often are), and an older kernel has no kit sensors. */
        ROW(rows, *n, max, label, KUI_C_DISABLED, "unavailable" DOT "not reported on this machine");
    } else if (!sen->valid) {
        ROW(rows, *n, max, label, KUI_C_DISABLED, "unavailable" DOT "%s", sen->reason);
    } else {
        format_value((enum unit)sen->unit, sen->value, v, sizeof v);
        if (sen->has_stats) {
            format_value((enum unit)sen->unit, sen->avg, a, sizeof a);
            ROW(rows, *n, max, label, KUI_C_TEXT, "%s" DOT "%s (since start: avg %s)", v, kind, a);
        } else {
            ROW(rows, *n, max, label, KUI_C_TEXT, "%s" DOT "%s", v, kind);
        }
    }
}

void power_cst_limit_text(const struct hwinfo_energy *e, char *out, size_t size)
{
    const char *lock = e->cst_locked ? ", locked by the firmware" : ", not locked";
    if (!(e->flags & HWINFO_ENERGY_CST_CONFIG))
        snprintf(out, size, "unavailable" DOT "%s",
                 (e->flags & HWINFO_ENERGY_HYPERVISOR) ? "a virtual machine"
                                                       : "MSR 0xE2 not read on this processor");
    else if (e->cst_limit == HWINFO_PC_LIMIT_UNKNOWN)
        snprintf(out, size, "raw 0x%llx%s (encoding not known for this model)",
                 (unsigned long long)e->pkg_cst_config, lock);
    else if (e->cst_limit == 0)
        snprintf(out, size, "no package C-state allowed%s", lock);
    else
        snprintf(out, size, "down to PC%u%s", e->cst_limit, lock);
}

/* "Where the power goes": the battery (the whole system), the package
 * and its parts side by side, the platform, the rest as an estimate. */
size_t power_where_rows(const struct snapshot *snap, struct info_row *rows, size_t max)
{
    size_t n = 0;
    if (!snap->kit_valid) {
        ROW(rows, n, max, "Power kit", KUI_C_DISABLED,
            "unavailable" DOT "this kernel has no HWINFO_ENERGY");
        return n;
    }
    sensor_row(rows, &n, max, snap, "power.system", "System (battery)", "measured power");
    sensor_row(rows, &n, max, snap, "cpu.power.pkg", "Package", "measured power");
    sensor_row(rows, &n, max, snap, "cpu.power.cores", "  of it: cores", "measured power");
    sensor_row(rows, &n, max, snap, "cpu.power.gfx", "  of it: graphics", "measured power");
    sensor_row(rows, &n, max, snap, "cpu.power.dram", "Memory (DRAM)", "measured power");
    sensor_row(rows, &n, max, snap, "cpu.power.psys", "Platform (PSys)", "measured power");
    sensor_row(rows, &n, max, snap, "power.rest", "Rest of platform", "estimate: battery - package");
    const struct hwinfo_battery_meter *b = &snap->energy.battery;
    if (b->flags & HWINFO_BMETER_PRESENT) {
        char e[32] = "";
        if (b->integrated_ms > 0)
            snprintf(e, sizeof e, "%llu.%03llu Wh", (unsigned long long)(b->integrated_uwh / 1000000),
                     (unsigned long long)(b->integrated_uwh / 1000 % 1000));
        uint64_t age = snap->energy.now_ms > b->sample_ms ? snap->energy.now_ms - b->sample_ms : 0;
        if (b->integrated_ms > 0)
            ROW(rows, n, max, "Drawn since boot", KUI_C_TEXT,
                "%s over %llu min on battery" DOT "measured energy", e,
                (unsigned long long)(b->integrated_ms / 60000));
        ROW(rows, n, max, "Battery readings", KUI_C_TEXT_2,
            "%llu since boot, every %u s; the last %llu s ago", (unsigned long long)b->samples,
            b->poll_ms / 1000, (unsigned long long)(age / 1000));
    }
    char cst[96];
    power_cst_limit_text(&snap->energy, cst, sizeof cst);
    ROW(rows, n, max, "C-state limit", (snap->energy.flags & HWINFO_ENERGY_DECODED_CST) &&
                                           snap->energy.cst_limit < 8 ? KUI_C_WARNING : KUI_C_TEXT,
        "%s (MSR 0xE2)", cst);
    return n;
}

/* The owner's card: every "cpu.power." and "cpu.idle." / "cpu.pc" sensor
 * as the kernel reported it - RAPL is measured energy turned into watts,
 * the idle rows the share of time asleep. From the snapshot only. */
size_t power_cpu_energy_rows(const struct snapshot *snap, struct info_row *rows, size_t max)
{
    size_t n = 0;
    for (uint32_t i = 0; i < snap->sensor_count; i++) {
        const struct sensor *sen = &snap->sensors[i];
        bool power = strncmp(sen->key, "cpu.power.", 10) == 0;
        if (!power && strncmp(sen->key, "cpu.idle.", 9) != 0 && strncmp(sen->key, "cpu.pc", 6) != 0)
            continue;
        char label[32];
        strlcpy(label, sen->name, sizeof label);
        sensor_row(rows, &n, max, snap, sen->key, label,
                   power ? "measured power"
                   : sen->unit == UNIT_PERCENT ? "measured residency" : "measured");
    }
    if (n == 0)
        ROW(rows, n, max, "Processor", KUI_C_DISABLED, "No CPU power sensors were reported by the kernel.");
    return n;
}

size_t power_wakeup_rows(const struct snapshot *snap, struct info_row *rows, size_t max)
{
    size_t n = 0;
    if (!snap->kit_valid) {
        ROW(rows, n, max, "Wake-ups", KUI_C_DISABLED, "unavailable" DOT "this kernel does not count them");
        return n;
    }
    if (!snap->wake_valid) {
        ROW(rows, n, max, "Wake-ups", KUI_C_DISABLED, "waiting for the second sample");
        return n;
    }
    char v[32];
    format_value(UNIT_PER_SECOND, (int64_t)snap->wake_total_milli, v, sizeof v);
    ROW(rows, n, max, "All sources", KUI_C_TEXT_2, "%s" DOT "activity only (they overlap: an "
        "interrupt often wakes a thread)", v);
    for (uint32_t i = 0; i < snap->wake_count && i < WAKE_TOP; i++) {
        const struct wake_source *w = &snap->wake[i];
        format_value(UNIT_PER_SECOND, w->per_s_milli, v, sizeof v);
        ROW(rows, n, max, w->kind, KUI_C_TEXT, "%s" DOT "%s", v, w->name);
    }
    return n;
}

/* The PCI functions that keep power: awake (D0), links that could save
 * power (ASPM) but don't, functions left alone. */
size_t power_device_rows(const struct snapshot *snap, struct info_row *rows, size_t max)
{
    size_t n = 0;
    if (!snap->devpower_valid) {
        ROW(rows, n, max, "Devices", KUI_C_DISABLED, "unavailable" DOT "this kernel does not report them");
        return n;
    }
    uint32_t awake = 0, d3 = 0, no_pm = 0, aspm_off = 0;
    for (uint32_t i = 0; i < snap->devpower_count; i++) {
        const struct hwinfo_devpower_fn *f = &snap->devpower[i];
        if (f->status != HWINFO_DEVPOWER_READ)
            continue;
        if (f->d_state == 0)
            awake++;
        else if (f->d_state == 3)
            d3++;
        else if (f->d_state == 0xFF)
            no_pm++;
        if ((f->link_flags & HWINFO_LINK_PCIE) && f->aspm_support && !f->aspm_control)
            aspm_off++;
    }
    ROW(rows, n, max, "PCI functions", KUI_C_TEXT,
        "%u awake (D0), %u asleep (D3), %u without power management" DOT "state", awake, d3,
        no_pm);
    ROW(rows, n, max, "PCIe links", aspm_off ? KUI_C_WARNING : KUI_C_TEXT,
        "%u could save power (ASPM) but have it off" DOT "state", aspm_off);
    for (uint32_t i = 0; i < snap->devpower_count; i++) {
        const struct hwinfo_devpower_fn *f = &snap->devpower[i];
        char label[32];
        snprintf(label, sizeof label, "%02x:%02x.%u", f->bus, f->slot, f->function);
        if (f->status == HWINFO_DEVPOWER_SKIPPED) {
            ROW(rows, n, max, label, KUI_C_DISABLED, "%04x:%04x" DOT "unavailable" DOT "%s", f->vendor,
                f->device, f->why);
        } else if ((f->link_flags & HWINFO_LINK_PCIE) && f->aspm_support && !f->aspm_control) {
            ROW(rows, n, max, label, KUI_C_TEXT, "%04x:%04x %s" DOT "D%u, ASPM off (supports%s%s)",
                f->vendor, f->device, f->driver[0] ? f->driver : "(no driver)",
                f->d_state == 0xFF ? 0 : f->d_state,
                (f->aspm_support & HWINFO_ASPM_L0S) ? " L0s" : "",
                (f->aspm_support & HWINFO_ASPM_L1) ? " L1" : "");
        }
    }
    if (snap->devpower_flags & HWINFO_DEVPOWER_DGPU_OFF)
        ROW(rows, n, max, "Discrete GPU", KUI_C_TEXT_2, "powered off (the default; dgpu=on keeps it), its configuration "
            "space is not read");
    else
        ROW(rows, n, max, "Discrete GPU", KUI_C_TEXT_2, "its power: the D-state only (no NVIDIA "
            "driver: no energy, clock or load readings)");
    ROW(rows, n, max, "Not covered", KUI_C_TEXT_3, "NVMe power states (APST), Bluetooth, fan "
        "speeds: unavailable (docs/POWER.md)");
    return n;
}

size_t power_app_rows(const struct snapshot *snap, struct info_row *rows, size_t max)
{
    size_t n = 0;
    if (!snap->apps_valid) {
        ROW(rows, n, max, "Programs", KUI_C_DISABLED, "unavailable" DOT "this kernel does not estimate it");
        return n;
    }
    if (!(snap->apps_flags & HWINFO_APP_ENERGY_ON)) {
        ROW(rows, n, max, "Programs", KUI_C_DISABLED, "unavailable" DOT "%s", snap->apps_why);
        return n;
    }
    if (snap->apps_kernel_mw < 0) {
        ROW(rows, n, max, "Programs", KUI_C_DISABLED, "waiting for the second sample");
        return n;
    }
    char v[32];
    for (uint32_t i = 0; i < snap->app_count && i < APP_TOP; i++) {
        const struct app_power *a = &snap->apps[i];
        if (a->measuring)
            strlcpy(v, "measuring", sizeof v);
        else
            format_value(UNIT_WATT, a->mw, v, sizeof v);
        ROW(rows, n, max, a->name, KUI_C_TEXT, "%s%s, %llu.%03llu J since it started" DOT
            "estimate", v, a->measuring ? "" : " now",
            (unsigned long long)(a->energy_uj / 1000000),
            (unsigned long long)(a->energy_uj / 1000 % 1000));
    }
    if (snap->apps_truncated)
        ROW(rows, n, max, "More programs", KUI_C_TEXT_3, "not listed: the kernel names the "
            "first %u programs only", (unsigned)HWINFO_APPS_MAX);
    format_value(UNIT_WATT, snap->apps_kernel_mw, v, sizeof v);
    ROW(rows, n, max, "The kernel", KUI_C_TEXT_2, "%s now" DOT "estimate", v);
    if (snap->apps_others_mw > 0) {
        format_value(UNIT_WATT, snap->apps_others_mw, v, sizeof v);
        ROW(rows, n, max, "Other accounts", KUI_C_TEXT_2, "%s now" DOT "estimate", v);
    }
    return n;
}

/* The power drawn (or charged) over the history, with its average. */
static struct history_paint battery_history;

/* The battery graph's top (owner, 30 December 2026, K380): the scale
 * runs from 0 W to the most this battery has moved since System Monitor
 * started - charging or drawing - rounded up to a whole watt, and never
 * less than 10 W, so an idle machine's few watts don't fill the height.
 * Not a number written in for one laptop: a machine that draws 60 W
 * under load gets a 60 W top the first time it does. */
int64_t battery_graph_top(int64_t *peak, const int64_t *history, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
        if (history[i] != VALUE_INVALID && history[i] > *peak)
            *peak = history[i];
    int64_t top = *peak < BATTERY_GRAPH_MIN_TOP ? BATTERY_GRAPH_MIN_TOP : *peak;
    return (top + 999) / 1000 * 1000;
}

static void graph_card(kui_ui *ui)
{
    const struct snapshot *snap = app.snap;
    const struct hwinfo_battery *b = first_battery(snap);
    bool charging = snap->power_valid && snap->power.state == HWINFO_POWER_STATE_CHARGING;
    static int64_t history[RING_LENGTH];
    uint32_t count = b != NULL ? sensor_history("acpi.battery.rate", history, RING_LENGTH) : 0;
    char line[200];
    int64_t avg, lo, hi;
    if (b == NULL) {
        snprintf(line, sizeof line, "%s", snap->power_valid ? "No battery: nothing to draw."
                                          : "Not read: no AML interpreter.");
    } else if (history_stats(history, count, &avg, &lo, &hi)) {
        char a[32], l[32], m[32];
        format_value(UNIT_WATT, avg, a, sizeof a);
        format_value(UNIT_WATT, lo, l, sizeof l);
        format_value(UNIT_WATT, hi, m, sizeof m);
        int64_t left = snap->power.state == HWINFO_POWER_STATE_DISCHARGING &&
                               b->remaining_mwh != HWINFO_POWER_UNKNOWN
                           ? minutes_at_rate(b->remaining_mwh, avg) : -1;
        char t[48] = "";
        if (left >= 0)
            snprintf(t, sizeof t, " \xC2\xB7 at that, %ld h %02ld min left", (long)(left / 60),
                     (long)(left % 60));
        snprintf(line, sizeof line, "average %s (%s - %s) over %u samples%s", a, l, m, count, t);
    } else {
        snprintf(line, sizeof line, "%s", "the firmware reports no rate");
    }
    const char *title = charging ? "Power into the battery" : "Power drawn from the battery";
    struct range none;
    memset(&none, 0, sizeof none);
    history_painter(&battery_history, "acpi.battery.rate", &none, UNIT_WATT,
                    charging ? KUI_C_GOOD : KUI_C_ACCENT_HOVER, snap->seq);
    static int64_t battery_peak;                /* the UI thread's only */
    battery_history.zero_top = battery_graph_top(&battery_peak, history, count);
    view_card(ui, KUI_KEY("graph"), .width = KUI_GROW, .height = KUI_FIXED(236), .gap = 2,
             .name = title, .pad = { .left = 16, .right = 16, .top = 12, .bottom = 14 }) {
        kui_text(ui, title, KUI_KEY("title"), .width = KUI_GROW, .height = KUI_FIXED(28),
                 .font = KUI_FONT(KUI_F_SUBTITLE));
        kui_text(ui, line, KUI_KEY("line"), .width = KUI_GROW, .height = KUI_FIXED(24),
                 .color = KUI_TOKEN(KUI_C_TEXT_2));
        if (b != NULL)
            kui_custom(ui, KUI_KEY("history"), .width = KUI_GROW, .height = KUI_GROW,
                       .painter = &battery_history.painter, .name = "Battery power history");
    }
}

static void fans_card(kui_ui *ui)
{
    char value[96], detail[240];
    fans_text(app.snap, value, sizeof value, detail, sizeof detail);
    view_card(ui, KUI_KEY("fans"), .width = KUI_GROW, .gap = 2, .name = "Fans",
             .pad = { .left = 16, .right = 16, .top = 12, .bottom = 14 }) {
        kui_row(ui, KUI_KEY("top"), .width = KUI_GROW, .height = KUI_FIXED(30),
                .align_y = KUI_CENTER, .gap = 18) {
            kui_text(ui, "Fans", KUI_KEY("title"), .font = KUI_FONT(KUI_F_SUBTITLE));
            kui_text(ui, value, KUI_KEY("value"), .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_STRONG), .color = KUI_TOKEN(KUI_C_TEXT_2));
        }
        kui_text(ui, detail, KUI_KEY("detail"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .color = KUI_TOKEN(KUI_C_TEXT_3));
    }
}

void power_view(kui_ui *ui)
{
    if (app.snap == NULL) {
        view_note(ui, "Measuring...");
        return;
    }
    static struct info_row battery[16], policy[10], light[8], where[16], cpu[40], wake[16],
                           dev[24], apps[16];
    size_t nb = power_battery_rows(app.snap, battery, 16);
    size_t np = power_policy_rows(app.snap, policy, 10);
    size_t nl = power_backlight_rows(app.snap, light, 8);
    size_t nw = power_where_rows(app.snap, where, 16);
    size_t nc = power_cpu_energy_rows(app.snap, cpu, 40);
    size_t nk = power_wakeup_rows(app.snap, wake, 16);
    size_t nd = power_device_rows(app.snap, dev, 24);
    size_t na = power_app_rows(app.snap, apps, 16);
    static const char *const where_sub = "Measured power comes from the battery and the "
        "processor's own counters; the package's parts are shown beside it, never added. "
        "The rest of the platform is an estimate.";
    static const char *const cpu_sub = "RAPL power is measured energy; idle rows show time "
        "spent asleep.";
    static const char *const wake_sub = "Every wake-up costs power: the busiest sources, per "
        "second (activity only).";
    static const char *const dev_sub = "What each PCI function and PCIe link is set to save "
        "(state, from configuration space).";
    static const char *const apps_sub = "An estimate: the package's energy shared by CPU time. "
        "The screen, Wi-Fi and disks are not in it.";
    int32_t w = view_page_width();
    bool wide = w >= 900;
    int32_t cw = wide ? (w - 12) / 2 : w;
    kui_scroll(ui, KUI_KEY("power"), .width = KUI_GROW, .height = KUI_GROW) {
        if (wide) {
            kui_row(ui, KUI_KEY("two"), .width = KUI_GROW, .gap = 12, .pad = { .right = 12, .bottom = 8 }) {
                kui_column(ui, KUI_KEY("left"), .width = KUI_FIXED(cw), .gap = 12) {
                    view_kv_card(ui, kui_key("battery"), "Battery", NULL, battery, nb, cw);
                    view_kv_card(ui, kui_key("where"), "Where the power goes", where_sub,
                                 where, nw, cw);
                    view_kv_card(ui, kui_key("wake"), "Wake-ups", wake_sub, wake, nk, cw);
                    view_kv_card(ui, kui_key("devices"), "Devices", dev_sub, dev, nd, cw);
                    view_kv_card(ui, kui_key("policy"), "Charger, lid and the kernel's policy",
                                 NULL, policy, np, cw);
                }
                kui_column(ui, KUI_KEY("right"), .width = KUI_GROW, .gap = 12) {
                    graph_card(ui);
                    view_kv_card(ui, kui_key("cpu"), "CPU energy and idle states", cpu_sub,
                                 cpu, nc, cw);
                    view_kv_card(ui, kui_key("apps"), "Energy per program", apps_sub, apps, na,
                                 cw);
                    view_kv_card(ui, kui_key("light"), "Display backlight", NULL, light, nl,
                                 cw);
                    fans_card(ui);
                }
            }
        } else {
            kui_column(ui, KUI_KEY("one"), .width = KUI_GROW, .gap = 12, .pad = { .right = 12, .bottom = 8 }) {
                view_kv_card(ui, kui_key("battery"), "Battery", NULL, battery, nb, w);
                graph_card(ui);
                view_kv_card(ui, kui_key("where"), "Where the power goes", where_sub, where, nw,
                             w);
                view_kv_card(ui, kui_key("cpu"), "CPU energy and idle states", cpu_sub, cpu,
                             nc, w);
                view_kv_card(ui, kui_key("wake"), "Wake-ups", wake_sub, wake, nk, w);
                view_kv_card(ui, kui_key("apps"), "Energy per program", apps_sub, apps, na, w);
                view_kv_card(ui, kui_key("devices"), "Devices", dev_sub, dev, nd, w);
                view_kv_card(ui, kui_key("policy"), "Charger, lid and the kernel's policy",
                             NULL, policy, np, w);
                view_kv_card(ui, kui_key("light"), "Display backlight", NULL, light, nl, w);
                fans_card(ui);
            }
        }
    }
}
