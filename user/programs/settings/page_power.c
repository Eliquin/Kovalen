/*
 * page_power.c - Power: the battery, the charger and the lid.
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
 *   Low battery      what happens at 10 %, 5 % and 2 % - fixed, shown
 *
 * Kovalen never sleeps or hibernates: closing the lid shuts it down
 * cleanly, as the `shutdown` command does.
 */
#include "settingsapp.h"

enum { ID_LID = 1 };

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

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    char line[96], value[64];
    bool battery = battery_present();
    if (!have_pw || !(pw.flags & HWINFO_POWER_SERVICE)) {
        y = draw_hero(s, x, y, w, ICON_POWER, "Power",
                      "The firmware's power tables can't be read on this computer",
                      COLOR_TEXT_3);
    } else if (!battery) {
        y = draw_hero(s, x, y, w, ICON_POWER, "Power",
                      (pw.flags & HWINFO_POWER_AC_ONLINE) ? "No battery - running on mains power"
                                                          : "No battery found",
                      COLOR_TEXT_3);
    } else {
        if (percent_known(pw.percent))
            snprintf(line, sizeof line, "%u%% - %s", (pw.percent + 5) / 10,
                     state_name(pw.state));
        else
            strlcpy(line, state_name(pw.state), sizeof line);
        bool low = percent_known(pw.percent) && pw.percent <= 100 &&
                   pw.state == HWINFO_POWER_STATE_DISCHARGING;
        y = draw_hero(s, x, y, w, ICON_POWER, "Battery", line, low ? COLOR_WARNING : COLOR_GOOD);
    }
    y += GAP_SECTION - GAP_AFTER_CARD;

    /* The battery: a card of facts, or one row saying there is none. */
    y = draw_heading(s, x, y, w, "Battery");
    int rows = 1;
    const struct hwinfo_battery *b = NULL;
    for (uint32_t i = 0; battery && i < pw.battery_count && i < HWINFO_BATTERIES_MAX; i++)
        if (pw.batteries[i].flags & HWINFO_BAT_PRESENT) {
            b = &pw.batteries[i];
            break;
        }
    if (b != NULL)
        rows = 4;
    struct gfx_rect card = gfx_rect_make(x, y, w, 56 * rows);
    draw_card(s, card);
    if (b == NULL) {
        draw_row(s, gfx_rect_make(x, y, w, 56), "Charge",
                 "A laptop's battery shows here", "none");
        anchor_add("Charge", gfx_rect_make(x, y, w, 56));
        y += 56;
    } else {
        if (percent_known(pw.percent))
            snprintf(value, sizeof value, "%u%%", (pw.percent + 5) / 10);
        else
            strlcpy(value, "unknown", sizeof value);
        draw_row(s, gfx_rect_make(x, y, w, 56), "Charge", state_name(pw.state), value);
        anchor_add("Charge", gfx_rect_make(x, y, w, 56));
        y += 56;
        draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
        format_minutes(value, sizeof value, pw.minutes);
        draw_row(s, gfx_rect_make(x, y, w, 56),
                 pw.state == HWINFO_POWER_STATE_CHARGING ? "Full in" : "Time left",
                 "From what the battery draws now", value);
        y += 56;
        draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
        if (b->wear != HWINFO_POWER_UNKNOWN)
            snprintf(value, sizeof value, "%u%% of new", b->wear >= 1000 ? 0
                                                         : (1000 - b->wear + 5) / 10);
        else
            strlcpy(value, "unknown", sizeof value);
        if (b->full_mwh != HWINFO_POWER_UNKNOWN && b->design_mwh != HWINFO_POWER_UNKNOWN)
            snprintf(line, sizeof line, "Holds %u.%u Wh of %u.%u Wh when new",
                     b->full_mwh / 1000, (b->full_mwh % 1000) / 100, b->design_mwh / 1000,
                     (b->design_mwh % 1000) / 100);
        else
            strlcpy(line, "What it holds against when it was new", sizeof line);
        draw_row(s, gfx_rect_make(x, y, w, 56), "Health", line, value);
        y += 56;
        draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
        if (b->cycles != HWINFO_POWER_UNKNOWN && b->cycles != 0)
            snprintf(value, sizeof value, "%u", b->cycles);
        else
            strlcpy(value, "not counted", sizeof value);
        snprintf(line, sizeof line, "%s%s%s", b->manufacturer, b->manufacturer[0] ? " " : "",
                 b->model[0] ? b->model : "Battery");
        draw_row(s, gfx_rect_make(x, y, w, 56), "Charge cycles", line, value);
        y += 56;
    }
    anchor_add("Health", gfx_rect_make(x, card.y, w, card.h));
    y += GAP_AFTER_CARD;
    if (pw.flags & HWINFO_POWER_AC_PRESENT) {
        snprintf(line, sizeof line, "Charger: %s.",
                 (pw.flags & HWINFO_POWER_AC_ONLINE) ? "plugged in" : "not plugged in");
        y = draw_note(s, x, y, w, line);
    }
    y += GAP_SECTION;

    /* The lid. */
    y = draw_heading(s, x, y, w, "Lid");
    static const char *const labels[2] = { "Shut down", "Do nothing" };
    int32_t seg_w = segmented_width(labels, 2);
    bool narrow = w - seg_w - 2 * CARD_PAD < 200;
    int32_t row_h = narrow ? 92 : 60;
    card = gfx_rect_make(x, y, w, row_h);
    draw_card(s, card);
    draw_row(s, gfx_rect_make(x, y, narrow ? w : w - seg_w - 20, narrow ? 50 : row_h),
             "When the lid closes",
             (pw.flags & HWINFO_POWER_LID_PRESENT) ? "Kovalen never sleeps: it shuts down cleanly"
                                                   : "This computer has no lid", NULL);
    anchor_add("When the lid closes", gfx_rect_make(x, y, w, row_h));
    ui_segmented(s, x + w - CARD_PAD, narrow ? y + 66 : y + row_h / 2, ID_LID, labels, 2,
                 lid_nothing() ? 1 : 0, app.desktop != NULL);
    y += row_h + GAP_AFTER_CARD;
    y = draw_note(s, x, y, w,
                  "Do nothing is for working with the lid shut on an external screen. It holds "
                  "while you are logged in; after you log out a closed lid shuts down again.") +
        GAP_SECTION;

    /* Low battery: fixed. */
    y = draw_heading(s, x, y, w, "Low battery");
    uint32_t lo = have_pw && pw.warn_low ? pw.warn_low : 10;
    uint32_t vlo = have_pw && pw.warn_very_low ? pw.warn_very_low : 5;
    uint32_t off = have_pw && pw.shutdown_at ? pw.shutdown_at : 2;
    card = gfx_rect_make(x, y, w, 56 * 3);
    draw_card(s, card);
    snprintf(value, sizeof value, "%u%%", lo);
    draw_row(s, gfx_rect_make(x, y, w, 56), "Warning", "A notification: plug in the charger",
             value);
    anchor_add("Low battery", gfx_rect_make(x, y, w, 56 * 3));
    y += 56;
    draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
    snprintf(value, sizeof value, "%u%%", vlo);
    draw_row(s, gfx_rect_make(x, y, w, 56), "Urgent warning",
             "A message that stays until the charger is in", value);
    y += 56;
    draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
    snprintf(value, sizeof value, "%u%%", off);
    draw_row(s, gfx_rect_make(x, y, w, 56), "Shut down",
             "Cleanly, before the battery cuts out", value);
    anchor_add("Shut down", gfx_rect_make(x, y, w, 56));
    y += 56 + GAP_AFTER_CARD;
    y = draw_note(s, x, y, w,
                  "Only while running on the battery. Plugging in the charger cancels the "
                  "warnings. If the firmware says the battery is critical sooner, Kovalen shuts "
                  "down then.");
    return y - area.y;
}

static void activate(int id, int value)
{
    if (id == ID_LID && (value == 0 || value == 1) && (value == 1) != lid_nothing()) {
        settings_set_string(app.desktop, "power", "lid", value == 1 ? "nothing" : "shutdown");
        if (app_save_desktop()) {
            /* The desktop hands it over too, within 2 s; do it now. */
            int err = power_policy(POWER_POLICY_LID,
                                   value == 1 ? HWINFO_LID_NOTHING : HWINFO_LID_SHUT_DOWN);
            if (err < 0 && err != -ENODEV)
                app_toast(true, "Saved, but the kernel didn't take it: %s.", error_name(err));
            else
                app_toast(false, value == 1 ? "Closing the lid does nothing now."
                                            : "Closing the lid shuts Kovalen down.");
        }
    }
    app_redraw();
}

const struct page page_power = {
    .name = "Power",
    .key = "power",
    .keywords = "Battery=Charge|Charge|Charging=Charge|Time left=Charge|Health|Wear=Health|"
                "Cycles=Health|When the lid closes|Lid=When the lid closes|"
                "Laptop=When the lid closes|Low battery|Shut down|Shutdown=Shut down",
    .icon = ICON_POWER,
    .group_end = false,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .tick = tick,
};
