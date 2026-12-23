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
#define CARDS_MAX   64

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

static struct history_paint card_history[CARDS_MAX];

static void card(kui_ui *ui, size_t k, const struct sensor *sen)
{
    const struct snapshot *snap = app.snap;
    enum status st = sen->valid ? (enum status)sen->status : STATUS_NONE;
    char value[48];
    if (sen->valid)
        format_value(UNIT_CELSIUS, sen->value, value, sizeof value);
    else
        strlcpy(value, "not read", sizeof value);
    /* Second line: lowest and highest, or why there is no reading. */
    char line[200], range_line[200], a[40], b[40];
    const struct hwinfo_thermal_sensor *fw = thermal_sensor_of(snap, sen->key);
    if (fw != NULL && fw->min_dk != 0) {
        format_value(UNIT_CELSIUS, decikelvin_milli(fw->min_dk), a, sizeof a);
        format_value(UNIT_CELSIUS, decikelvin_milli(fw->max_dk), b, sizeof b);
        snprintf(line, sizeof line, "since boot %s - %s \xC2\xB7 %s", a, b, fw->path);
    } else if (fw != NULL) {
        snprintf(line, sizeof line, "%s \xC2\xB7 %s",
                 sen->reason[0] ? sen->reason : "no reading yet", fw->path);
    } else if (!sen->valid) {
        snprintf(line, sizeof line, "%s", sen->reason);
    } else if (sen->has_stats) {
        format_value(UNIT_CELSIUS, sen->min, a, sizeof a);
        format_value(UNIT_CELSIUS, sen->max, b, sizeof b);
        snprintf(line, sizeof line, "%s - %s since the monitor started", a, b);
    } else {
        line[0] = '\0';
    }
    char range[96];
    format_range(&sen->range, UNIT_CELSIUS, range, sizeof range);
    snprintf(range_line, sizeof range_line, "%s%s%s", range[0] ? range : "no limit known",
             sen->range.source[0] ? " \xC2\xB7 " : "", sen->range.source);
    char name[160];
    snprintf(name, sizeof name, "%s: %s%s%s", sen->name, value, sen->valid ? ", " : "",
             sen->valid ? status_name(st) : "");
    if (k < CARDS_MAX)
        history_painter(&card_history[k], sen->key, &sen->range, UNIT_CELSIUS,
                        st == STATUS_NONE || st == STATUS_OK ? KUI_C_ACCENT_HOVER
                                                             : status_token(st),
                        snap->seq);
    view_card(ui, KUI_KEY_N("card", k), .width = KUI_GROW, .height = KUI_FIXED(CARD_H),
             .gap = 0, .name = name, .pad = { .left = 14, .right = 14, .top = 8, .bottom = 12 }) {
        kui_row(ui, KUI_KEY("top"), .width = KUI_GROW, .height = KUI_FIXED(30),
                .align_y = KUI_CENTER, .gap = 8) {
            view_dot(ui, kui_key("dot"), status_token(st));
            kui_text(ui, sen->name, KUI_KEY("name"), .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_STRONG));
            kui_text(ui, value, KUI_KEY("value"), .font = KUI_FONT(KUI_F_TITLE),
                     .color = KUI_TOKEN(!sen->valid ? KUI_C_DISABLED
                                        : st == STATUS_OK || st == STATUS_NONE ? KUI_C_TEXT
                                        : status_token(st)));
        }
        kui_text(ui, line, KUI_KEY("line"), .width = KUI_GROW, .height = KUI_FIXED(16),
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
        kui_text(ui, range_line, KUI_KEY("range"), .width = KUI_GROW, .height = KUI_FIXED(18),
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
        if (k < CARDS_MAX)
            kui_custom(ui, KUI_KEY("history"), .width = KUI_GROW, .height = KUI_GROW,
                       .painter = &card_history[k].painter, .name = "History");
    }
}

static void fans_card(kui_ui *ui)
{
    char value[96], detail[240];
    fans_text(app.snap, value, sizeof value, detail, sizeof detail);
    view_card(ui, KUI_KEY("fans"), .width = KUI_GROW, .gap = 2, .name = "Fans",
             .pad = { .left = 14, .right = 14, .top = 10, .bottom = 12 }) {
        kui_row(ui, KUI_KEY("top"), .width = KUI_GROW, .height = KUI_FIXED(28),
                .align_y = KUI_CENTER, .gap = 18) {
            kui_text(ui, "Fans", KUI_KEY("title"), .font = KUI_FONT(KUI_F_SUBTITLE));
            kui_text(ui, value, KUI_KEY("value"), .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_STRONG), .color = KUI_TOKEN(KUI_C_TEXT_2));
        }
        kui_text(ui, detail, KUI_KEY("detail"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .color = KUI_TOKEN(KUI_C_TEXT_3));
    }
}

void thermal_view(kui_ui *ui)
{
    const struct snapshot *snap = app.snap;
    if (snap == NULL) {
        view_note(ui, "Measuring...");
        return;
    }
    int32_t cols = columns_for(view_page_width());
    unsigned total = 0, hot = 0, warm = 0;
    for (uint32_t i = 0; i < snap->sensor_count; i++) {
        const struct sensor *sen = &snap->sensors[i];
        if (!shown(sen) || !sen->valid)
            continue;
        total++;
        hot += sen->status == STATUS_BAD;
        warm += sen->status == STATUS_WARN;
    }
    char line[200];
    snprintf(line, sizeof line, "%u temperature%s read \xC2\xB7 %u near %s limit \xC2\xB7 %u "
             "over it \xC2\xB7 green normal, amber warm, red hot", total, total == 1 ? "" : "s",
             warm, warm == 1 ? "its" : "their", hot);
    size_t k = 0;
    kui_scroll(ui, KUI_KEY("thermal"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_column(ui, KUI_KEY("in"), .width = KUI_GROW, .gap = 0, .pad = { .right = 12, .bottom = 8 }) {
            kui_text(ui, line, KUI_KEY("summary"), .width = KUI_GROW, .height = KUI_FIXED(28),
                     .pad = { .left = 2 }, .color = KUI_TOKEN(KUI_C_TEXT_2));
            for (int sec = 0; sec < SECTION_COUNT; sec++) {
                uint32_t count = 0;
                for (uint32_t i = 0; i < snap->sensor_count; i++)
                    if (shown(&snap->sensors[i]) &&
                        section_of(&snap->sensors[i]) == (enum section)sec)
                        count++;
                if (count == 0 && sec != SECTION_FIRMWARE)
                    continue;
                char title[120];
                if (sec == SECTION_FIRMWARE && snap->thermal_valid)
                    snprintf(title, sizeof title, "%s \xC2\xB7 read by the kernel every %u s",
                             section_names[sec], snap->thermal.poll_ms / 1000);
                else
                    strlcpy(title, section_names[sec], sizeof title);
                view_heading(ui, kui_key_n("title", (uint64_t)sec), title);
                if (count == 0) {
                    kui_text(ui, !snap->thermal_valid
                                     ? "None read: they need the AML interpreter (acpi=noaml, "
                                       "or a kernel without HWINFO_THERMAL)."
                                     : "None: the firmware has no thermal zone and no INT3403 "
                                       "sensor.",
                             KUI_KEY_N("none", (uint64_t)sec), .width = KUI_GROW,
                             .flags = KUI_WRAP, .pad = { .left = 2, .bottom = 12 },
                             .color = KUI_TOKEN(KUI_C_DISABLED));
                    continue;
                }
                kui_grid(ui, KUI_KEY_N("cards", (uint64_t)sec), .width = KUI_GROW,
                         .columns = (uint8_t)cols, .gap = CARD_GAP, .pad = { .bottom = 6 }) {
                    for (uint32_t i = 0; i < snap->sensor_count; i++) {
                        const struct sensor *sen = &snap->sensors[i];
                        if (!shown(sen) || section_of(sen) != (enum section)sec)
                            continue;
                        card(ui, k++, sen);
                    }
                }
            }
            kui_box(ui, .height = KUI_FIXED(4));
            fans_card(ui);
        }
    }
}
