/*
 * view_thermal.c - the Thermal page: every temperature, one card each,
 * with its value now, its lowest and highest, a colour for how it is
 * doing and its history.
 *
 *   Processor            the package and each core (HWINFO_CPU's thermal
 *                        registers), coloured against TjMax
 *   Firmware sensors     the ACPI thermal zones and Intel INT3403 sensors
 *                        the kernel reads (HWINFO_THERMAL): lowest and
 *                        highest since boot (the kernel's), coloured
 *                        against the zone's _CRT, else Kovalen's 90 C
 *   Other                anything else in degrees (the SSDs)
 *   Fans                 what can be said: the firmware's (fans_text)
 *
 * The values are the Sensors page's (the same struct sensor, the same
 * ranges and statistics): this page only arranges them.
 */
#include "sysmon.h"

#define CARD_H      156
#define CARD_GAP    10

static int64_t page_total;

enum section { SECTION_CPU, SECTION_FIRMWARE, SECTION_OTHER, SECTION_COUNT };
static const char *const section_names[SECTION_COUNT] = {
    "Processor (its own thermal registers)",
    "Firmware sensors (ACPI)",
    "Other temperatures",
};

static enum section section_of(const struct sensor *sen)
{
    if (strncmp(sen->key, "acpi.temp.", 10) == 0)
        return SECTION_FIRMWARE;
    if (strncmp(sen->key, "cpu.", 4) == 0 || strncmp(sen->key, "core.", 5) == 0)
        return SECTION_CPU;
    return SECTION_OTHER;
}

/* A temperature worth a card ("Hottest processor" repeats a core). */
static bool shown(const struct sensor *sen)
{
    return sen->unit == UNIT_CELSIUS && strcmp(sen->key, "cpu.max.temp") != 0;
}

/* The kernel's record of a firmware sensor ("acpi.temp.N"). */
const struct hwinfo_thermal_sensor *thermal_sensor_of(const struct snapshot *snap,
                                                      const char *key)
{
    if (!snap->thermal_valid || strncmp(key, "acpi.temp.", 10) != 0)
        return NULL;
    unsigned i = 0;
    const char *p = key + 10;
    for (; *p >= '0' && *p <= '9' && i < 1000; p++)
        i = i * 10 + (unsigned)(*p - '0');
    if (p == key + 10 || *p != '\0' || i >= snap->thermal.count || i >= HWINFO_THERMAL_MAX)
        return NULL;
    return &snap->thermal.sensors[i];
}

static int32_t columns_for(int32_t w)
{
    return w >= 960 ? 3 : w >= 600 ? 2 : 1;
}

static void draw_card(struct gfx_surface *s, struct gfx_rect r, const struct sensor *sen)
{
    const struct snapshot *snap = app.snap;
    look_card(s, r);
    enum status st = sen->valid ? (enum status)sen->status : STATUS_NONE;
    int32_t x = r.x + 14, w = r.w - 28;
    draw_status_dot(s, x + 4, r.y + 20, st);
    char value[48];
    if (sen->valid)
        format_value(UNIT_CELSIUS, sen->value, value, sizeof value);
    else
        strlcpy(value, "not read", sizeof value);
    int32_t vw = gfx_text_width(fonts.title, value);
    gfx_draw_text_fit(s, fonts.bold, x + 16, r.y + 12, sen->name, w - vw - 28, LOOK_TEXT);
    gfx_draw_text(s, fonts.title, x + w - vw, r.y + 8, value,
                  !sen->valid ? COLOR_NONE : st == STATUS_OK || st == STATUS_NONE ? LOOK_TEXT
                                                                                : status_color(st));
    /* Second line: lowest and highest, or why there is no reading. */
    char line[200], a[40], b[40];
    const struct hwinfo_thermal_sensor *fw = thermal_sensor_of(snap, sen->key);
    if (fw != NULL && fw->min_dk != 0) {
        format_value(UNIT_CELSIUS, decikelvin_milli(fw->min_dk), a, sizeof a);
        format_value(UNIT_CELSIUS, decikelvin_milli(fw->max_dk), b, sizeof b);
        snprintf(line, sizeof line, "since boot %s - %s \xC2\xB7 %s", a, b, fw->path);
    } else if (fw != NULL) {
        snprintf(line, sizeof line, "%s \xC2\xB7 %s", sen->reason[0] ? sen->reason : "no reading yet",
                 fw->path);
    } else if (!sen->valid) {
        snprintf(line, sizeof line, "%s", sen->reason);
    } else if (sen->has_stats) {
        format_value(UNIT_CELSIUS, sen->min, a, sizeof a);
        format_value(UNIT_CELSIUS, sen->max, b, sizeof b);
        snprintf(line, sizeof line, "%s - %s since the monitor started", a, b);
    } else {
        line[0] = '\0';
    }
    gfx_draw_text_fit(s, fonts.small, x, r.y + 38, line, w, LOOK_TEXT_3);
    char range[96];
    format_range(&sen->range, UNIT_CELSIUS, range, sizeof range);
    snprintf(line, sizeof line, "%s%s%s", range[0] ? range : "no limit known",
             sen->range.source[0] ? " \xC2\xB7 " : "", sen->range.source);
    gfx_draw_text_fit(s, fonts.small, x, r.y + 54, line, w, LOOK_TEXT_3);
    /* The history. */
    static int64_t history[RING_LENGTH];
    uint32_t n = sensor_history(sen->key, history, RING_LENGTH);
    draw_history(s, gfx_rect_make(x, r.y + 74, w, r.h - 86), history, n, &sen->range,
                 UNIT_CELSIUS, st == STATUS_NONE || st == STATUS_OK ? LOOK_ACCENT_HOVER
                                                                     : status_color(st));
}

static void draw_fans(struct gfx_surface *s, struct gfx_rect r)
{
    look_card(s, r);
    char value[96], detail[240];
    fans_text(app.snap, value, sizeof value, detail, sizeof detail);
    gfx_draw_text(s, fonts.medium, r.x + 14, r.y + 12, "Fans", LOOK_TEXT);
    gfx_draw_text_fit(s, fonts.bold, r.x + 80, r.y + 14, value, r.w - 94, LOOK_TEXT_2);
    gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(r.x + 14, r.y + 40, r.w - 28, r.h - 46),
                          detail, GFX_ALIGN_LEFT, LOOK_TEXT_3);
}

/* Lay out (draw = false: only measure) the sections; returns the height. */
static int32_t layout(struct gfx_surface *s, int32_t x, int32_t y0, int32_t w, bool draw)
{
    const struct snapshot *snap = app.snap;
    int32_t cols = columns_for(w);
    int32_t cw = (w - CARD_GAP * (cols - 1)) / cols;
    int32_t y = y0;
    unsigned total = 0, hot = 0, warm = 0;
    for (uint32_t i = 0; i < snap->sensor_count; i++) {
        const struct sensor *sen = &snap->sensors[i];
        if (!shown(sen) || !sen->valid)
            continue;
        total++;
        hot += sen->status == STATUS_BAD;
        warm += sen->status == STATUS_WARN;
    }
    if (draw) {
        char line[200];
        snprintf(line, sizeof line, "%u temperature%s read \xC2\xB7 %u near %s limit \xC2\xB7 %u over "
                 "it \xC2\xB7 green normal, amber warm, red hot", total, total == 1 ? "" : "s",
                 warm, warm == 1 ? "its" : "their", hot);
        gfx_draw_text_fit(s, fonts.normal, x + 2, y + 2, line, w, LOOK_TEXT_2);
    }
    y += 28;
    for (int sec = 0; sec < SECTION_COUNT; sec++) {
        uint32_t count = 0;
        for (uint32_t i = 0; i < snap->sensor_count; i++)
            if (shown(&snap->sensors[i]) && section_of(&snap->sensors[i]) == (enum section)sec)
                count++;
        if (count == 0 && sec != SECTION_FIRMWARE)
            continue;
        if (draw) {
            char title[120];
            if (sec == SECTION_FIRMWARE && snap->thermal_valid)
                snprintf(title, sizeof title, "%s \xC2\xB7 read by the kernel every %u s",
                         section_names[sec], snap->thermal.poll_ms / 1000);
            else
                strlcpy(title, section_names[sec], sizeof title);
            gfx_draw_text(s, fonts.medium, x + 2, y + 4, title, LOOK_TEXT);
        }
        y += 32;
        if (count == 0) {
            if (draw)
                gfx_draw_text_fit(s, fonts.normal, x + 2, y,
                                  !snap->thermal_valid
                                      ? "None read: they need the AML interpreter (acpi=noaml, "
                                        "or a kernel without HWINFO_THERMAL)."
                                      : "None: the firmware has no thermal zone and no INT3403 "
                                        "sensor.", w, COLOR_NONE);
            y += 30;
            continue;
        }
        uint32_t k = 0;
        for (uint32_t i = 0; i < snap->sensor_count; i++) {
            const struct sensor *sen = &snap->sensors[i];
            if (!shown(sen) || section_of(sen) != (enum section)sec)
                continue;
            int32_t cx = x + (int32_t)(k % (uint32_t)cols) * (cw + CARD_GAP);
            int32_t cy = y + (int32_t)(k / (uint32_t)cols) * (CARD_H + CARD_GAP);
            if (draw && cy + CARD_H >= s->clip.y && cy <= s->clip.y + s->clip.h)
                draw_card(s, gfx_rect_make(cx, cy, cw, CARD_H), sen);
            k++;
        }
        y += (int32_t)((k + (uint32_t)cols - 1) / (uint32_t)cols) * (CARD_H + CARD_GAP) + 6;
    }
    if (draw)
        draw_fans(s, gfx_rect_make(x, y, w, 84));
    y += 84 + 8;
    return y - y0;
}

void thermal_draw(struct gfx_surface *s, const struct layout *l)
{
    if (app.snap == NULL) {
        gfx_draw_text_in(s, fonts.normal, l->body, "Measuring...", GFX_ALIGN_CENTER, LOOK_TEXT_3);
        return;
    }
    struct gfx_rect b = l->body;
    int32_t x = b.x + 12, w = b.w - 24;
    page_total = layout(s, x, 0, w, false);
    scroll_by(&app.thermal_scroll, 0, page_total, b.h);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, b);
    layout(s, x, b.y - (int32_t)app.thermal_scroll, w, true);
    s->clip = saved;
}

bool thermal_pointer(const struct layout *l, const struct input_event *e)
{
    return page_scroll_pointer(&app.thermal_scroll, page_total, l, e);
}
