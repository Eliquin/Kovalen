/*
 * view_drivers.c - the Drivers page: every driver built into the kernel
 * (HWINFO_DRIVERS), by kind - storage, input, network, ... - with its
 * state (a dot: running green, failed red, turned off amber, not used
 * grey), what it is for, and the devices it runs or why it could not
 * start one. What the drivers reported themselves, not a guess from the
 * devices' classes; a file system's devices are its mounted volumes.
 */
#include "sysmon.h"

static const uint8_t kinds[] = {
    HWINFO_DRIVER_STORAGE, HWINFO_DRIVER_FILE_SYSTEM, HWINFO_DRIVER_INPUT,
    HWINFO_DRIVER_NETWORK, HWINFO_DRIVER_SOUND, HWINFO_DRIVER_DISPLAY, HWINFO_DRIVER_BUS,
    HWINFO_DRIVER_CAMERA, HWINFO_DRIVER_SYSTEM,
};

static enum kui_color_token state_token(uint8_t state)
{
    switch (state) {
    case HWINFO_DRIVER_RUNNING: return KUI_C_GOOD;
    case HWINFO_DRIVER_FAILED:  return KUI_C_DANGER;
    case HWINFO_DRIVER_OFF:     return KUI_C_WARNING;
    default:                    return KUI_C_DISABLED;
    }
}

static void driver_row(kui_ui *ui, uint32_t i, const struct hwinfo_driver *d, bool first)
{
    char devices[240], name[400];
    driver_devices_text(d, devices, sizeof devices);
    if (d->state == HWINFO_DRIVER_RUNNING && d->failures > 0) {
        size_t n = strlen(devices);
        snprintf(devices + n, sizeof devices - n, " \xC2\xB7 %u could not be started (%s)",
                 d->failures, d->message);
    }
    const char *state = driver_state_name(d->state);
    snprintf(name, sizeof name, "%s, %s: %s. %s", d->name, state, d->what, devices);
    if (!first)
        kui_row(ui, KUI_KEY_N("line", i), .width = KUI_GROW, .pad = { .left = 14, .right = 14 })
            kui_separator(ui);
    kui_row(ui, KUI_KEY_N("driver", i), .width = KUI_GROW, .height = KUI_FIXED(53),
            .align_y = KUI_CENTER, .pad = { .left = 18, .right = 14 }, .gap = 13, .name = name) {
        kui_box(ui, KUI_KEY("dot"), .width = KUI_FIXED(10), .height = KUI_FIXED(10),
                .radius = 5, .background = KUI_TOKEN(state_token(d->state)));
        kui_column(ui, KUI_KEY("text"), .width = KUI_GROW, .gap = 3) {
            kui_row(ui, KUI_KEY("top"), .width = KUI_GROW, .gap = 10) {
                kui_text(ui, d->name, KUI_KEY("name"), .font = KUI_FONT(KUI_F_STRONG));
                kui_text(ui, d->what, KUI_KEY("what"), .width = KUI_GROW,
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
            kui_text(ui, devices, KUI_KEY("devices"), .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(d->state == HWINFO_DRIVER_FAILED ? KUI_C_DANGER
                                                                        : KUI_C_TEXT_3));
        }
        view_pill(ui, kui_key("state"), state, view_tint(ui, state_token(d->state), 0x30), 0);
    }
}

void drivers_view(kui_ui *ui)
{
    const struct snapshot *snap = app.snap;
    if (snap == NULL) {
        view_note(ui, "Measuring...");
        return;
    }
    if (!snap->drivers_valid) {
        view_note(ui, "This kernel does not list its drivers (HWINFO_DRIVERS).");
        return;
    }
    char text[200];
    drivers_summary(snap->drivers, snap->driver_count, text, sizeof text);
    kui_scroll(ui, KUI_KEY("drivers"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_column(ui, KUI_KEY("in"), .width = KUI_GROW, .gap = 0, .pad = { .right = 12, .bottom = 8 }) {
            kui_text(ui, text, KUI_KEY("summary"), .width = KUI_GROW, .height = KUI_FIXED(30),
                     .pad = { .left = 2 }, .color = KUI_TOKEN(KUI_C_TEXT_2));
            unsigned shown = 0;
            for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
                unsigned count = 0;
                for (uint32_t i = 0; i < snap->driver_count; i++)
                    count += snap->drivers[i].kind == kinds[k];
                if (count == 0)
                    continue;
                if (shown++ > 0)
                    kui_box(ui, .height = KUI_FIXED(10));
                view_heading(ui, kui_key_n("kind", k), driver_kind_name(kinds[k]));
                /* One card per kind, a row per driver. */
                view_card(ui, KUI_KEY_N("card", k), .width = KUI_GROW, .gap = 0,
                         .pad = KUI_EDGES(0), .name = driver_kind_name(kinds[k])) {
                    bool first = true;
                    for (uint32_t i = 0; i < snap->driver_count; i++) {
                        if (snap->drivers[i].kind != kinds[k])
                            continue;
                        driver_row(ui, i, &snap->drivers[i], first);
                        first = false;
                    }
                }
            }
        }
    }
}
