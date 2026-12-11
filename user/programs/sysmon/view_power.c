/*
 * view_power.c - the Power page: the battery in detail, the power drawn
 * over the last ten minutes, the charger, the lid and the low-battery
 * levels the kernel acts on, the display backlight as the firmware sees it,
 * and the fans (the firmware's).
 *
 * Everything comes from the kernel's kept answers - HWINFO_POWER (the
 * power service: _BST, _BIX, _PSR, _LID) and HWINFO_FIRMWARE (the
 * backlight's _BCL and _BQC) - through the snapshot; the graph is the
 * battery rate sensor's history (sample.c keeps it, one value a sample).
 * Nothing here changes anything: the lid's setting is in Settings >
 * Power, and the brightness slider (the panel's pop-over, Settings >
 * Display) is what sets the backlight. The graph leaves out the
 * samples the firmware gave no rate for (sample.c), so a stale 0 W
 * doesn't pull the average down.
 */
#include "sysmon.h"

#define ROW_H   24

static int64_t page_total;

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
        ROW(rows, n, max, "Battery", COLOR_NONE,
            "not read: the kernel's power service needs the AML interpreter");
        return n;
    }
    if (b == NULL) {
        ROW(rows, n, max, "Battery", COLOR_NONE, "none (a desktop, or a virtual machine)");
        return n;
    }
    if (p->percent != HWINFO_POWER_UNKNOWN)
        ROW(rows, n, max, "Charge", LOOK_TEXT, "%u.%u %% \xC2\xB7 %s%s", p->percent / 10,
            p->percent % 10, power_state_text(p->state),
            (b->flags & HWINFO_BAT_CRITICAL) ? " \xC2\xB7 CRITICAL" : "");
    else
        ROW(rows, n, max, "Charge", COLOR_NONE, "unknown \xC2\xB7 %s", power_state_text(p->state));
    if (p->minutes != HWINFO_POWER_UNKNOWN)
        ROW(rows, n, max, p->state == HWINFO_POWER_STATE_CHARGING ? "Time to full" : "Time left",
            LOOK_TEXT, "%u h %02u min (the firmware's rate now)", p->minutes / 60,
            p->minutes % 60);
    if (b->rate_mw != HWINFO_POWER_UNKNOWN)
        ROW(rows, n, max, "Rate", LOOK_TEXT, "%u.%03u W %s", b->rate_mw / 1000, b->rate_mw % 1000,
            p->state == HWINFO_POWER_STATE_CHARGING ? "into the battery" : "drawn");
    else
        ROW(rows, n, max, "Rate", COLOR_NONE, "the battery doesn't say");
    if (b->voltage_mv != HWINFO_POWER_UNKNOWN) {
        if (b->design_voltage_mv != HWINFO_POWER_UNKNOWN)
            snprintf(a, sizeof a, " (design %u.%03u V)", b->design_voltage_mv / 1000,
                     b->design_voltage_mv % 1000);
        else
            a[0] = '\0';
        ROW(rows, n, max, "Voltage", LOOK_TEXT, "%u.%03u V%s", b->voltage_mv / 1000,
            b->voltage_mv % 1000, a);
    }
    energy(b->remaining_mwh, a, sizeof a);
    energy(b->full_mwh, c, sizeof c);
    energy(b->design_mwh, d, sizeof d);
    ROW(rows, n, max, "Energy", LOOK_TEXT, "%s left \xC2\xB7 full %s \xC2\xB7 design %s", a, c, d);
    if (b->wear != HWINFO_POWER_UNKNOWN)
        ROW(rows, n, max, "Wear", b->wear > 400 ? LOOK_WARNING : LOOK_TEXT,
            "%u.%u %% of the design capacity lost", b->wear / 10, b->wear % 10);
    if (b->cycles != HWINFO_POWER_UNKNOWN && (b->flags & HWINFO_BAT_BIX))
        ROW(rows, n, max, "Cycles", LOOK_TEXT, "%u", b->cycles);
    energy(b->warning_mwh, a, sizeof a);
    energy(b->low_mwh, c, sizeof c);
    ROW(rows, n, max, "Firmware levels", LOOK_TEXT, "warning at %s, low at %s", a, c);
    ROW(rows, n, max, "Model", LOOK_TEXT, "%s%s%s%s%s", b->manufacturer,
        b->manufacturer[0] ? " " : "", b->model, b->technology[0] ? ", " : "", b->technology);
    ROW(rows, n, max, "Reported as", LOOK_TEXT_2, "%s, %s%s \xC2\xB7 %s",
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
        ROW(rows, n, max, "Charger", COLOR_NONE, "not read (no AML interpreter)");
        return n;
    }
    if (p->flags & HWINFO_POWER_AC_PRESENT)
        ROW(rows, n, max, "Charger", LOOK_TEXT, "%s",
            (p->flags & HWINFO_POWER_AC_ONLINE) ? "plugged in" : "not plugged in");
    else
        ROW(rows, n, max, "Charger", COLOR_NONE, "no AC adapter device in the firmware");
    if (p->flags & HWINFO_POWER_LID_PRESENT)
        ROW(rows, n, max, "Lid", LOOK_TEXT, "%s \xC2\xB7 closing it %s \xC2\xB7 closed %u time%s",
            (p->flags & HWINFO_POWER_LID_OPEN) ? "open" : "closed",
            p->lid_action == HWINFO_LID_NOTHING ? "does nothing (Settings > Power)"
                                                : "shuts down cleanly",
            p->lid_closes, p->lid_closes == 1 ? "" : "s");
    else
        ROW(rows, n, max, "Lid", COLOR_NONE, "none");
    ROW(rows, n, max, "Low battery", LOOK_TEXT,
        "warning at %u %%, again at %u %%, clean shutdown at %u %%", p->warn_low,
        p->warn_very_low, p->shutdown_at);
    ROW(rows, n, max, "Warning now", p->warning == HWINFO_POWER_WARN_NONE ? LOOK_TEXT
                                                                          : LOOK_WARNING,
        "%s", p->warning == HWINFO_POWER_WARN_LOW        ? "battery low"
              : p->warning == HWINFO_POWER_WARN_VERY_LOW ? "battery very low"
              : p->warning == HWINFO_POWER_WARN_EMPTY    ? "battery empty: shutting down"
                                                         : "none");
    ROW(rows, n, max, "Power button", LOOK_TEXT, "%s",
        p->button == HWINFO_POWER_BUTTON_ASKING ? "pressed: asking \"Shut down?\""
                                                : "asks before shutting down");
    ROW(rows, n, max, "Firmware reads", LOOK_TEXT_2, "%lu since boot, %lu woken by the firmware",
        (unsigned long)p->refreshes, (unsigned long)p->events);
    return n;
}

/* The backlight card's rows. */
size_t power_backlight_rows(const struct snapshot *snap, struct info_row *rows, size_t max)
{
    size_t n = 0;
    const struct hwinfo_firmware *f = &snap->firmware;
    if (!snap->firmware_valid) {
        ROW(rows, n, max, "Backlight", COLOR_NONE, "not read (no AML interpreter)");
        return n;
    }
    if (!(f->backlight_flags & HWINFO_BACKLIGHT_PRESENT)) {
        ROW(rows, n, max, "Backlight", COLOR_NONE,
            "no display with ACPI brightness levels (_BCL)");
        return n;
    }
    ROW(rows, n, max, "Display", LOOK_TEXT, "%s", f->backlight_path);
    if (f->backlight_flags & HWINFO_BACKLIGHT_LEVELS) {
        ROW(rows, n, max, "Levels", LOOK_TEXT, "%u, from %u to %u%s", f->backlight_count,
            f->backlight_min, f->backlight_max,
            f->backlight_max == 100 ? " (per cent)" : "");
        ROW(rows, n, max, "Firmware's own", LOOK_TEXT, "%u on the charger, %u on battery",
            f->backlight_ac, f->backlight_battery);
    } else {
        ROW(rows, n, max, "Levels", COLOR_NONE, "_BCL did not answer a list");
    }
    if (f->backlight_flags & HWINFO_BACKLIGHT_CURRENT)
        ROW(rows, n, max, "Now (_BQC)", LOOK_TEXT, "%u", f->backlight_current);
    else
        ROW(rows, n, max, "Now (_BQC)", COLOR_NONE, "not reported by the firmware");
    ROW(rows, n, max, "The slider", LOOK_TEXT_2, "sets the Intel GPU's backlight if it can, else "
        "_BCM, else dims in software; `acpi backlight` says which");
    return n;
}

static int32_t kv_card(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, const char *title,
                       const struct info_row *rows, size_t n, bool draw)
{
    int32_t h = 48 + (int32_t)n * ROW_H + 8;
    if (!draw)
        return h;
    look_card(s, gfx_rect_make(x, y, w, h));
    gfx_draw_text(s, fonts.medium, x + 16, y + 14, title, LOOK_TEXT);
    int32_t label_w = w > 520 ? 140 : 118;
    for (size_t i = 0; i < n; i++)
        draw_key_value(s, x + 16, y + 48 + (int32_t)i * ROW_H, label_w, w - 32, rows[i].label,
                       rows[i].value, rows[i].color);
    return h;
}

/* The power drawn (or charged) over the history, with its average. */
static int32_t draw_graph(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, bool draw)
{
    const struct snapshot *snap = app.snap;
    int32_t h = 236;
    if (!draw)
        return h;
    look_card(s, gfx_rect_make(x, y, w, h));
    const struct hwinfo_battery *b = first_battery(snap);
    bool charging = snap->power_valid && snap->power.state == HWINFO_POWER_STATE_CHARGING;
    gfx_draw_text(s, fonts.medium, x + 16, y + 14,
                  charging ? "Power into the battery" : "Power drawn from the battery", LOOK_TEXT);
    static int64_t history[RING_LENGTH];
    uint32_t count = b != NULL ? sensor_history("acpi.battery.rate", history, RING_LENGTH) : 0;
    struct range none;
    memset(&none, 0, sizeof none);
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
    gfx_draw_text_fit(s, fonts.normal, x + 16, y + 42, line, w - 32, LOOK_TEXT_2);
    draw_history(s, gfx_rect_make(x + 16, y + 68, w - 32, h - 82), history, count, &none,
                 UNIT_WATT, charging ? LOOK_GOOD : LOOK_ACCENT_HOVER);
    return h;
}

static int32_t draw_fans_card(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, bool draw)
{
    char value[96], detail[240];
    fans_text(app.snap, value, sizeof value, detail, sizeof detail);
    int32_t h = 48 + text_height(fonts.normal, w - 32, detail) + 14;
    if (!draw)
        return h;
    look_card(s, gfx_rect_make(x, y, w, h));
    gfx_draw_text(s, fonts.medium, x + 16, y + 14, "Fans", LOOK_TEXT);
    gfx_draw_text_fit(s, fonts.bold, x + 80, y + 16, value, w - 96, LOOK_TEXT_2);
    gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x + 16, y + 44, w - 32, h - 50), detail,
                          GFX_ALIGN_LEFT, LOOK_TEXT_3);
    return h;
}

static int32_t layout(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, bool draw)
{
    static struct info_row battery[16], policy[10], light[8];
    size_t nb = power_battery_rows(app.snap, battery, 16);
    size_t np = power_policy_rows(app.snap, policy, 10);
    size_t nl = power_backlight_rows(app.snap, light, 8);
    bool wide = w >= 900;
    int32_t lw = wide ? (w - 12) / 2 : w, rw = wide ? w - lw - 12 : w;
    int32_t rx = wide ? x + lw + 12 : x;
    int32_t ly = y, ry;
    ly += kv_card(s, x, ly, lw, "Battery", battery, nb, draw) + 12;
    ry = wide ? y : ly;
    ry += draw_graph(s, rx, ry, rw, draw) + 12;
    if (wide) {
        ly += kv_card(s, x, ly, lw, "Charger, lid and the kernel's policy", policy, np, draw) + 12;
        ry += kv_card(s, rx, ry, rw, "Display backlight", light, nl, draw) + 12;
        ry += draw_fans_card(s, rx, ry, rw, draw) + 12;
        return (ly > ry ? ly : ry) - y;
    }
    ry += kv_card(s, x, ry, w, "Charger, lid and the kernel's policy", policy, np, draw) + 12;
    ry += kv_card(s, x, ry, w, "Display backlight", light, nl, draw) + 12;
    ry += draw_fans_card(s, x, ry, w, draw) + 12;
    return ry - y;
}

void power_draw(struct gfx_surface *s, const struct layout *l)
{
    if (app.snap == NULL) {
        gfx_draw_text_in(s, fonts.normal, l->body, "Measuring...", GFX_ALIGN_CENTER, LOOK_TEXT_3);
        return;
    }
    struct gfx_rect b = l->body;
    int32_t x = b.x + 12, w = b.w - 24;
    page_total = layout(s, x, 0, w, false);
    scroll_by(&app.power_scroll, 0, page_total, b.h);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, b);
    layout(s, x, b.y - (int32_t)app.power_scroll, w, true);
    s->clip = saved;
}

bool power_pointer(const struct layout *l, const struct input_event *e)
{
    return page_scroll_pointer(&app.power_scroll, page_total, l, e);
}
