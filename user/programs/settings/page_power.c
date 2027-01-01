/*
 * page_power.c - Power & Battery: the battery, the charger, the power
 * mode and the lid.
 *
 * The kernel's power service reads them (HWINFO_POWER, abi/hwinfo.h
 * "power") and makes every decision itself: this page shows what it
 * knows and sets the one choice there is.
 *
 *   Battery          the charge, the state, the time left; its health
 *                    (wear against the design capacity) and cycles
 *   When the lid     Shut down (the default) or Do nothing - [power] lid
 *   closes           in desktop.conf; the desktop hands it to the kernel
 *                    (POWER_POLICY_LID), which forgets it at log-out
 *   Power mode       Power saver, Balanced (the default) or Performance -
 *                    [power] profile; "Use Power saver on battery"
 *                    ([power] saver_on_battery, on by default). The
 *                    desktop hands both to the kernel (POWER_POLICY_CPU_
 *                    PROFILE, _SAVER_ON_BATTERY), which sets the
 *                    processor's Speed Shift range and energy preference
 *   Low battery      what happens at 10 %, 5 % and 2 % - fixed, shown
 *
 * Kovalen never sleeps or hibernates: closing the lid shuts it down
 * cleanly, as the `shutdown` command does.
 */
#include "settingsapp.h"

enum { ID_LID = 1, ID_PROFILE, ID_SAVER };

static struct hwinfo_power pw;
static bool have_pw;

static bool percent_known(uint32_t tenths)
{
    return tenths != HWINFO_POWER_UNKNOWN && tenths <= 1000;
}

static bool battery_present(void)
{
    if (!have_pw || !(pw.flags & HWINFO_POWER_SERVICE))
        return false;
    for (uint32_t i = 0; i < pw.battery_count && i < HWINFO_BATTERIES_MAX; i++)
        if (pw.batteries[i].flags & HWINFO_BAT_PRESENT)
            return true;
    return false;
}

static bool lid_nothing(void)
{
    const char *lid = app.desktop != NULL
                          ? settings_get_string(app.desktop, "power", "lid", "shutdown")
                          : "shutdown";
    return strcmp(lid, "nothing") == 0;
}

/* [power] profile: "saver", "balanced" (the default), "performance". */
static const char *const profile_keys[HWINFO_PROFILE_COUNT] = { "saver", "balanced",
                                                                 "performance" };

static uint32_t chosen_profile(void)
{
    const char *v = app.desktop != NULL
                        ? settings_get_string(app.desktop, "power", "profile", "balanced")
                        : "balanced";
    for (uint32_t i = 0; i < HWINFO_PROFILE_COUNT; i++)
        if (strcmp(v, profile_keys[i]) == 0)
            return i;
    return HWINFO_PROFILE_BALANCED;
}

static bool saver_on_battery(void)
{
    return app.desktop == NULL || settings_get_bool(app.desktop, "power", "saver_on_battery",
                                                    true);
}

static bool have_cpu(void)
{
    return have_pw && pw.h.size >= sizeof pw && pw.h.version >= 2;
}

static void enter(void)
{
    have_pw = power_status(&pw) == 0;
}

static bool tick(void)
{
    uint64_t before = pw.generation;
    bool had = have_pw;
    have_pw = power_status(&pw) == 0;
    return had != have_pw || before != pw.generation;
}

static const char *state_name(uint32_t state)
{
    switch (state) {
    case HWINFO_POWER_STATE_DISCHARGING: return "On battery";
    case HWINFO_POWER_STATE_CHARGING:    return "Charging";
    case HWINFO_POWER_STATE_FULL:        return "Fully charged";
    case HWINFO_POWER_STATE_IDLE:        return "Plugged in, not charging";
    default:                             return "No battery";
    }
}

static void format_minutes(char *out, size_t size, uint32_t minutes)
{
    if (minutes == HWINFO_POWER_UNKNOWN)
        strlcpy(out, "unknown", size);
    else if (minutes < 60)
        snprintf(out, size, "%u min", minutes);
    else
        snprintf(out, size, "%u h %02u min", minutes / 60, minutes % 60);
}

static const struct hwinfo_battery *first_battery(void)
{
    for (uint32_t i = 0; battery_present() && i < pw.battery_count && i < HWINFO_BATTERIES_MAX;
         i++)
        if (pw.batteries[i].flags & HWINFO_BAT_PRESENT)
            return &pw.batteries[i];
    return NULL;
}

static void view(kui_ui *ui)
{
    char line[128], value[64];
    const struct hwinfo_battery *b = first_battery();
    if (!have_pw || !(pw.flags & HWINFO_POWER_SERVICE)) {
        part_hero(ui, ICON_POWER, "Power",
                  "The firmware's power tables can't be read on this computer", DOT_GREY);
    } else if (b == NULL) {
        part_hero(ui, ICON_POWER, "Power",
                  (pw.flags & HWINFO_POWER_AC_ONLINE) ? "No battery: running on mains power"
                                                      : "No battery found", DOT_GREY);
    } else {
        if (percent_known(pw.percent))
            snprintf(line, sizeof line, "%u %%, %s", (pw.percent + 5) / 10,
                     state_name(pw.state));
        else
            strlcpy(line, state_name(pw.state), sizeof line);
        bool low = percent_known(pw.percent) && pw.percent <= 100 &&
                   pw.state == HWINFO_POWER_STATE_DISCHARGING;
        part_hero(ui, ICON_POWER, "Battery", line, low ? DOT_WARNING : DOT_GOOD);
    }

    /* The battery: a card of facts, or one row saying there is none. */
    part_heading(ui, "Battery");
    part_card_open(ui, "battery");
    if (b == NULL) {
        part_value(ui, "Charge", "A laptop's battery shows here", "None");
    } else {
        if (percent_known(pw.percent))
            snprintf(value, sizeof value, "%u %%", (pw.percent + 5) / 10);
        else
            strlcpy(value, "Unknown", sizeof value);
        part_value(ui, "Charge", state_name(pw.state), value);
        if (percent_known(pw.percent))
            kui_row(ui, .key = kui_key("charge-bar"), .width = KUI_GROW,
                    .pad = { .left = 14, .right = 14, .bottom = 10 }) {
                kui_progress(ui, .name = "Battery charge", .value = (int32_t)pw.percent,
                             .min = 0, .max = 1000, .width = KUI_GROW);
            }
        part_line(ui);
        format_minutes(value, sizeof value, pw.minutes);
        part_value(ui, pw.state == HWINFO_POWER_STATE_CHARGING ? "Full in" : "Time left",
                   "From what the battery draws now", value);
        part_line(ui);
        if (b->wear != HWINFO_POWER_UNKNOWN)
            snprintf(value, sizeof value, "%u %% of new", b->wear >= 1000 ? 0
                                                          : (1000 - b->wear + 5) / 10);
        else
            strlcpy(value, "Unknown", sizeof value);
        if (b->full_mwh != HWINFO_POWER_UNKNOWN && b->design_mwh != HWINFO_POWER_UNKNOWN)
            snprintf(line, sizeof line, "Holds %u.%u Wh of %u.%u Wh when new",
                     b->full_mwh / 1000, (b->full_mwh % 1000) / 100, b->design_mwh / 1000,
                     (b->design_mwh % 1000) / 100);
        else
            strlcpy(line, "What it holds against when it was new", sizeof line);
        part_value(ui, "Health", line, value);
        part_line(ui);
        if (b->cycles != HWINFO_POWER_UNKNOWN && b->cycles != 0)
            snprintf(value, sizeof value, "%u", b->cycles);
        else
            strlcpy(value, "Not counted", sizeof value);
        char maker[sizeof b->manufacturer + sizeof b->model + 2];
        snprintf(maker, sizeof maker, "%.*s%s%.*s", (int)sizeof b->manufacturer,
                 b->manufacturer, b->manufacturer[0] ? " " : "", (int)sizeof b->model,
                 b->model[0] ? b->model : "Battery");
        part_value(ui, "Charge cycles", maker, value);
    }
    if (have_pw && (pw.flags & HWINFO_POWER_AC_PRESENT)) {
        part_line(ui);
        part_value(ui, "Charger", NULL,
                   (pw.flags & HWINFO_POWER_AC_ONLINE) ? "Plugged in" : "Not plugged in");
    }
    part_close(ui);

    /* The processor's power mode. */
    part_heading(ui, "Power mode");
    part_card_open(ui, "mode");
    static const char *const modes[HWINFO_PROFILE_COUNT] = { "Power saver", "Balanced",
                                                              "Performance" };
    const char *detail = "How fast the processor may run, and how much power it may draw";
    if (have_cpu() && !(pw.cpu.flags & HWINFO_CPUPM_HWP))
        detail = "This processor has no Speed Shift: its firmware sets the clock";
    part_choices(ui, "Power mode", detail, ID_PROFILE, modes, HWINFO_PROFILE_COUNT,
                 (int)chosen_profile(), app.desktop != NULL);
    part_line(ui);
    part_switch(ui, "Use Power saver on battery",
                "Back to your choice when the charger is plugged in", ID_SAVER,
                saver_on_battery(), app.desktop != NULL);
    part_close(ui);
    if (have_cpu()) {
        const struct hwinfo_cpu_power *c = &pw.cpu;
        char idle[32];
        if (c->cstate_count > 0 && c->cstate_count <= HWINFO_CSTATES_MAX)
            snprintf(idle, sizeof idle, "%.*s", (int)sizeof c->cstates[0].name,
                     c->cstates[c->cstate_count - 1].name);
        else
            strlcpy(idle, "C1", sizeof idle);
        snprintf(line, sizeof line, "In force now: %s%s. Speed Shift %s; idle down to %s.",
                 c->profile == HWINFO_PROFILE_SAVER ? "Power saver"
                 : c->profile == HWINFO_PROFILE_PERFORMANCE ? "Performance" : "Balanced",
                 c->profile != c->profile_chosen ? " (on battery)" : "",
                 (c->flags & HWINFO_CPUPM_HWP_ON) ? "on"
                 : (c->flags & HWINFO_CPUPM_HWP) ? "off" : "not available", idle);
        part_note(ui, line);
    }

    /* The lid. */
    part_heading(ui, "Lid");
    /* The person's alone (audit 17): a closed lid that does nothing (or
     * shuts down) is a physical surprise. */
    part_card_open_flags(ui, "lid", KUI_PERSON_ONLY);
    static const char *const labels[2] = { "Shut down", "Do nothing" };
    part_choices(ui, "When the lid closes",
                 have_pw && (pw.flags & HWINFO_POWER_LID_PRESENT)
                     ? "Kovalen never sleeps: it shuts down cleanly"
                     : "This computer has no lid", ID_LID, labels, 2, lid_nothing() ? 1 : 0,
                 app.desktop != NULL);
    part_close(ui);
    part_note(ui, "Do nothing is for working with the lid shut on an external screen. It holds "
                  "while you are logged in; after you log out a closed lid shuts down again.");

    /* Low battery: fixed. */
    part_heading(ui, "Low battery");
    uint32_t lo = have_pw && pw.warn_low ? pw.warn_low : 10;
    uint32_t vlo = have_pw && pw.warn_very_low ? pw.warn_very_low : 5;
    uint32_t off = have_pw && pw.shutdown_at ? pw.shutdown_at : 2;
    char v1[16], v2[16], v3[16];
    snprintf(v1, sizeof v1, "%u %%", lo);
    snprintf(v2, sizeof v2, "%u %%", vlo);
    snprintf(v3, sizeof v3, "%u %%", off);
    part_card_open(ui, "low");
    part_value(ui, "Warning", "A notification: plug in the charger", v1);
    part_line(ui);
    part_value(ui, "Urgent warning", "A message that stays until the charger is in", v2);
    part_line(ui);
    part_value(ui, "Shut down", "Cleanly, before the battery cuts out", v3);
    part_close(ui);
    part_note(ui, "Only while running on the battery. Plugging in the charger cancels the "
                  "warnings. If the firmware says the battery is critical sooner, Kovalen shuts "
                  "down then.");
}

static void taken(int err)
{
    if (err < 0 && err != -ENODEV)
        app_toast(true, "Saved, but the kernel didn't take it: %s.", error_name(err));
}

static void update(int id, int value, const struct kui_msg *m)
{
    if (app.desktop == NULL)
        return;
    if (id == ID_LID && app_refuse_agent(m, "what the lid does"))
        return;
    if (id == ID_LID && (value == 0 || value == 1) && (value == 1) != lid_nothing()) {
        settings_set_string(app.desktop, "power", "lid", value == 1 ? "nothing" : "shutdown");
        if (app_save_desktop()) {
            /* The desktop hands it over too, within 2 s; do it now. */
            int err = power_policy(POWER_POLICY_LID,
                                   value == 1 ? HWINFO_LID_NOTHING : HWINFO_LID_SHUT_DOWN);
            taken(err);
            if (err >= 0 || err == -ENODEV)
                app_toast(false, value == 1 ? "Closing the lid does nothing now."
                                            : "Closing the lid shuts Kovalen down.");
        }
    }
    if (id == ID_PROFILE && value >= 0 && value < (int)HWINFO_PROFILE_COUNT &&
        (uint32_t)value != chosen_profile()) {
        settings_set_string(app.desktop, "power", "profile", profile_keys[value]);
        if (app_save_desktop())
            taken(power_policy(POWER_POLICY_CPU_PROFILE, (uint64_t)value));
    }
    if (id == ID_SAVER && (m->value != 0) != saver_on_battery()) {
        bool on = m->value != 0;
        settings_set_bool(app.desktop, "power", "saver_on_battery", on);
        if (app_save_desktop())
            taken(power_policy(POWER_POLICY_SAVER_ON_BATTERY, on ? 1 : 0));
    }
    have_pw = power_status(&pw) == 0;
}

const struct page page_power = {
    .name = "Power & Battery",
    .key = "power",
    .aliases = "battery",
    .keywords = "Battery=Charge|Charge|Charging=Charge|Time left=Charge|Health|Wear=Health|"
                "Cycles=Health|Charger|When the lid closes|Lid=When the lid closes|"
                "Laptop=When the lid closes|Low battery|Shut down|Shutdown=Shut down|"
                "Power mode|Profile=Power mode|Performance=Power mode|Power saver=Power mode|"
                "Battery saver=Use Power saver on battery|Use Power saver on battery",
    .icon = ICON_POWER,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
};
