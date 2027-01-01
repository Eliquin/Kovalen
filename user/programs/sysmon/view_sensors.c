/*
 * view_sensors.c - the Sensors page: every sensor in a tree by device.
 *
 *   [o 41 in range  o 2 near a limit ...]  [Filter sensors]   Amber within [10 ^v] %
 *   Sensor | Current | Min | Max | Average | Expected range | Status | Last minute
 *   v Processor  Intel Core i7 . 9
 *       Package temperature   61.0 C ...
 *
 * The tree is a kui list (one Tab stop; Up/Down, Page Up/Down, Home/End
 * move the selection, and kui keeps it in view). A group's chevron, Enter
 * on its header, or Left/Right fold and unfold it; Left on a sensor goes
 * to its group. The selected sensor's 10-minute history, with its range
 * drawn as bands and where the range comes from, is in the panel under
 * the table when the window is tall enough. A sensor that cannot be read
 * says why across its value columns, in grey. Narrow windows drop
 * columns, least important first (sparkline, average, minimum, range,
 * maximum).
 *
 * The filter (Ctrl+F) keeps the sensors whose name, key or group holds
 * the typed text, with their groups open; Esc in it clears it. Ctrl+C
 * copies the selected sensor's values as text. The amber margin ("near
 * a limit", in per cent of the range) is the sampler's: it applies from
 * the next sample and is remembered (sample.margin).
 */
#include "sysmon.h"

#define HEAD_H     28
#define ROW_H      28
#define PANEL_H    220
#define ROWS_MAX   (SENSORS_MAX + GROUPS_MAX)

enum column { COL_NAME, COL_CURRENT, COL_MIN, COL_MAX, COL_AVG, COL_RANGE, COL_STATUS, COL_SPARK,
              COL_COUNT };
static const char *const column_names[COL_COUNT] = {
    "Sensor", "Current", "Min", "Max", "Average", "Expected range", "Status", "Last minute",
};
static const int32_t column_widths[COL_COUNT] = { 0, 92, 80, 80, 84, 140, 108, 72 };
/* Dropped in this order when there is no room. */
static const enum column drop_order[] = { COL_SPARK, COL_AVG, COL_MIN, COL_RANGE, COL_MAX };

struct columns {
    int32_t w[COL_COUNT];
    bool on[COL_COUNT];
};

struct vrow {
    int16_t group;
    int16_t sensor;                     /* -1: the group's header */
};

static struct vrow vrows[ROWS_MAX];
static size_t vrow_count;
static struct spark_paint sparks[ROWS_MAX];
static struct history_paint panel_history;

/* ------------------------------------------------------------- the rows -- */

static void columns_compute(int32_t w, struct columns *c)
{
    for (int i = 0; i < COL_COUNT; i++)
        c->on[i] = true;
    int32_t fixed = 0;
    for (int i = 1; i < COL_COUNT; i++)
        fixed += column_widths[i];
    for (size_t k = 0; k < sizeof drop_order / sizeof drop_order[0] && w - fixed < 170; k++) {
        c->on[drop_order[k]] = false;
        fixed -= column_widths[drop_order[k]];
    }
    c->w[COL_NAME] = w - fixed > 120 ? w - fixed : 120;
    for (int i = 1; i < COL_COUNT; i++)
        c->w[i] = c->on[i] ? column_widths[i] : 0;
}

static bool matches(const struct snapshot *s, const struct sensor *sen)
{
    const char *f = app.sensor_filter;
    if (f[0] == '\0')
        return true;
    return text_contains(sen->name, f) || text_contains(sen->key, f) ||
           (sen->group < s->group_count && text_contains(s->groups[sen->group].name, f));
}

static void build_rows(void)
{
    vrow_count = 0;
    const struct snapshot *s = app.snap;
    if (s == NULL)
        return;
    bool filtering = app.sensor_filter[0] != '\0';
    for (uint32_t g = 0; g < s->group_count && g < GROUPS_MAX; g++) {
        size_t header = vrow_count;
        vrows[vrow_count++] = (struct vrow){ (int16_t)g, -1 };
        size_t members = 0;
        /* Filtering opens every group with a match, folded or not. */
        bool open = filtering || !(app.collapsed & (1u << g));
        for (uint32_t i = 0; i < s->sensor_count && i < SENSORS_MAX; i++) {
            if (s->sensors[i].group != g || !matches(s, &s->sensors[i]))
                continue;
            members++;
            if (open && vrow_count < ROWS_MAX)
                vrows[vrow_count++] = (struct vrow){ (int16_t)g, (int16_t)i };
        }
        if (filtering && members == 0)
            vrow_count = header;        /* a group with nothing to show */
    }
}

/* The selected row in vrows (-1 none), and the selected sensor (NULL
 * none) even when its group is folded. */
static int selected_row(void)
{
    for (size_t r = 0; r < vrow_count; r++) {
        if (vrows[r].sensor < 0) {
            if (app.sensor_selected[0] == '\0' && vrows[r].group == app.group_selected)
                return (int)r;
            continue;
        }
        if (strcmp(app.snap->sensors[vrows[r].sensor].key, app.sensor_selected) == 0)
            return (int)r;
    }
    return -1;
}

static const struct sensor *selected_sensor(void)
{
    if (app.snap == NULL || app.sensor_selected[0] == '\0')
        return NULL;
    for (uint32_t i = 0; i < app.snap->sensor_count; i++)
        if (strcmp(app.snap->sensors[i].key, app.sensor_selected) == 0)
            return &app.snap->sensors[i];
    return NULL;
}

/* ---------------------------------------------------------------- view -- */

static void cell(kui_ui *ui, uint64_t key, const char *text, int32_t w, enum kui_align align,
                 enum kui_font_token font, enum kui_color_token color)
{
    kui_text(ui, text, .key = key, .width = KUI_FIXED(w), .height = KUI_GROW,
             .text_align = align, .pad = { .left = 6, .right = 8 }, .font = KUI_FONT(font),
             .color = KUI_TOKEN(color));
}

static void toolbar(kui_ui *ui, int32_t w)
{
    const struct snapshot *snap = app.snap;
    unsigned ok = 0, warn = 0, bad = 0, other = 0;
    for (uint32_t i = 0; i < snap->sensor_count; i++) {
        const struct sensor *sen = &snap->sensors[i];
        if (!sen->valid) other++;
        else if (sen->status == STATUS_OK) ok++;
        else if (sen->status == STATUS_WARN) warn++;
        else if (sen->status == STATUS_BAD) bad++;
        else other++;
    }
    struct { unsigned n; enum status st; const char *label, *brief; } parts[] = {
        { ok, STATUS_OK, "in range", "in range" }, { warn, STATUS_WARN, "near a limit", "near" },
        { bad, STATUS_BAD, "out of range", "out" },
        { other, STATUS_NONE, "no limit / not readable", "no limit" },
    };
    /* The counts in words when there is room, in brief (the full words
     * in the tooltip and the name) in a middling window, none narrower. */
    bool counts = w >= 760, brief = w < 1020;
    kui_row(ui, KUI_KEY("tools"), .width = KUI_GROW, .height = KUI_FIXED(36),
            .align_y = KUI_CENTER, .gap = 8, .pad = { .left = 4 }) {
        if (counts) {
            for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
                char text[64], shown[48];
                snprintf(text, sizeof text, "%u %s", parts[i].n, parts[i].label);
                snprintf(shown, sizeof shown, "%u %s", parts[i].n,
                         brief ? parts[i].brief : parts[i].label);
                kui_row(ui, KUI_KEY_N("count", i), .align_y = KUI_CENTER, .gap = 6,
                        .pad = { .right = brief ? 4 : 8 }, .name = text, .tooltip = text) {
                    view_dot(ui, kui_key("dot"), status_token(parts[i].st));
                    kui_text(ui, shown, KUI_KEY("text"), .color = KUI_TOKEN(KUI_C_TEXT_2));
                }
            }
        }
        kui_field(ui, app.sensor_filter, KUI_KEY("filter"), .variant = KUI_FIELD_SEARCH,
                  .width = KUI_FIXED(counts ? 200 : 240), .height = KUI_FIXED(30),
                  .msg = MSG_SENSOR_FILTER, .max_length = SENSOR_FILTER_MAX - 1,
                  .name = "Filter the sensors", .placeholder = "Filter sensors (Ctrl+F)");
        /* A full sensor table, said rather than hidden (audit 17, S5). */
        if (snap->sensors_untracked > 0 || snap->sensors_dropped > 0) {
            char text[64], tip[200];
            snprintf(text, sizeof text, "%u not tracked",
                     snap->sensors_untracked + snap->sensors_dropped);
            snprintf(tip, sizeof tip, "%u sensors have no history, statistics or events "
                     "and %u are not shown: more sensors than System Monitor keeps (%u)",
                     snap->sensors_untracked, snap->sensors_dropped, (unsigned)SENSORS_MAX);
            kui_text(ui, text, KUI_KEY("untracked"), .color = KUI_TOKEN(KUI_C_WARNING),
                     .name = tip, .tooltip = tip);
        }
        kui_box(ui, .width = KUI_GROW);
        /* The sensor log (K567): the chosen sensors to a CSV file. */
        char log_label[32], log_tip[160];
        if (app.log.active) {
            snprintf(log_label, sizeof log_label, "Stop log");
            snprintf(log_tip, sizeof log_tip, "Stop logging %u sensors (%llu rows so far) "
                     "and save the file", app.log.count, (unsigned long long)app.log.rows);
        } else if (app.log_count == 0) {
            snprintf(log_label, sizeof log_label, "Log");
            snprintf(log_tip, sizeof log_tip, "Log sensors to a CSV file in Documents: "
                     "choose them first with \"Log this sensor\" below");
        } else {
            snprintf(log_label, sizeof log_label, "Log %u", app.log_count);
            snprintf(log_tip, sizeof log_tip, "Log the %u chosen sensors to a CSV file in "
                     "Documents (choose them with \"Log this sensor\")", app.log_count);
        }
        kui_button(ui, log_label, KUI_KEY("log"), .msg = MSG_LOG,
                   .variant = app.log.active ? KUI_BUTTON_PRIMARY : KUI_BUTTON_NORMAL,
                   .name = app.log.active ? "Stop the sensor log" : "Start the sensor log",
                   .tooltip = log_tip);
        /* The amber band: a spin box (typed, the arrows or its chevrons),
         * 1 to 50 per cent of the range before a limit. */
        if (w >= 560)
            kui_text(ui, "Amber within", KUI_KEY("margin-label"),
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
        kui_spinbox(ui, KUI_KEY("margin"), .value = (int32_t)app.margin, .min = 1, .max = 50,
                    .msg = MSG_MARGIN, .width = KUI_FIXED(84),
                    .name = "Amber within, per cent of the range",
                    .tooltip = "Amber this near a limit, in per cent of the range");
        kui_text(ui, "%", KUI_KEY("margin-unit"), .color = KUI_TOKEN(KUI_C_TEXT_3));
    }
}

static void headings(kui_ui *ui, const struct columns *c)
{
    kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .height = KUI_FIXED(HEAD_H - 1),
            .pad = { .left = 6 }) {
        for (int i = 0; i < COL_COUNT; i++) {
            if (!c->on[i])
                continue;
            bool right = i >= COL_CURRENT && i <= COL_AVG;
            cell(ui, kui_key_n("col", (uint64_t)i), column_names[i], c->w[i],
                 right ? KUI_END : KUI_START, KUI_F_CAPTION, KUI_C_TEXT_3);
        }
    }
    kui_separator(ui);
}

static void group_row(kui_ui *ui, size_t r, int g, const struct columns *c, bool chosen)
{
    const struct snapshot *snap = app.snap;
    const struct group *grp = &snap->groups[g];
    bool open = app.sensor_filter[0] != '\0' || !(app.collapsed & (1u << g));
    /* The worst status in the group, so a folded group still shows it. */
    enum status worst = STATUS_NONE;
    unsigned count = 0;
    for (uint32_t i = 0; i < snap->sensor_count; i++) {
        const struct sensor *sen = &snap->sensors[i];
        if (sen->group != g)
            continue;
        count++;
        if (sen->valid && sen->status > worst && sen->status <= STATUS_BAD)
            worst = (enum status)sen->status;
    }
    char detail[128], name[200];
    if (grp->detail[0] != '\0')
        snprintf(detail, sizeof detail, "%s \xC2\xB7 %u", grp->detail, count);
    else
        snprintf(detail, sizeof detail, "%u", count);
    snprintf(name, sizeof name, "%s, %u sensors, %s%s%s", grp->name, count,
             open ? "open" : "folded", worst != STATUS_NONE ? ", worst " : "",
             worst != STATUS_NONE ? status_name(worst) : "");
    int32_t status_x = c->w[COL_NAME];
    for (int i = COL_CURRENT; i < COL_STATUS; i++)
        status_x += c->w[i];
    int32_t name_w = view_text_width(ui, KUI_F_STRONG, grp->name);
    kui_item(ui, .value = (int32_t)r, KUI_KEY_N("group", (uint64_t)g), .checked = chosen,
             .name = name) {
        kui_row(ui, KUI_KEY("in"), .width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER,
                .pad = { .left = 6 }) {
            kui_disclosure(ui, KUI_KEY("fold"), .checked = open, .msg = MSG_GROUP_0 + (uint32_t)g,
                           .width = KUI_FIXED(20), .height = KUI_FIXED(20),
                           .name = open ? "Fold" : "Unfold",
                           .flags = app.sensor_filter[0] != '\0' ? KUI_DISABLED : 0);
            kui_text(ui, grp->name, KUI_KEY("name"), .width = KUI_FIXED(name_w + 14),
                     .pad = { .left = 4 }, .font = KUI_FONT(KUI_F_STRONG));
            int32_t detail_w = status_x - 26 - name_w - 14 - 8;
            if (detail_w > 20)
                kui_text(ui, detail, KUI_KEY("detail"), .width = KUI_FIXED(detail_w),
                         .color = KUI_TOKEN(KUI_C_TEXT_3));
            if (worst != STATUS_NONE && !open) {
                kui_row(ui, KUI_KEY("worst"), .width = KUI_FIXED(c->w[COL_STATUS]),
                        .align_y = KUI_CENTER, .gap = 8, .pad = { .left = 8 }) {
                    view_dot(ui, kui_key("dot"), status_token(worst));
                    kui_text(ui, status_name(worst), KUI_KEY("text"),
                             .color = KUI_TOKEN(status_token(worst)));
                }
            }
        }
    }
}

static void sensor_row(kui_ui *ui, size_t r, const struct sensor *sen, const struct columns *c,
                       bool chosen)
{
    char text[96], name[240];
    enum unit u = (enum unit)sen->unit;
    enum status st = sen->valid ? (enum status)sen->status : STATUS_NONE;
    if (sen->valid)
        format_value(u, sen->value, text, sizeof text);
    else
        snprintf(text, sizeof text, "unavailable (%s)", sen->reason[0] ? sen->reason
                                                                       : "no reading");
    snprintf(name, sizeof name, "%s: %s, %s", sen->name, text,
             sen->valid ? status_name(st) : "not available");
    kui_item(ui, .value = (int32_t)r, KUI_KEY_N("sensor", (uint64_t)r), .checked = chosen,
             .name = name, .level = 1) {
        kui_row(ui, .width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER,
                .pad = { .left = 6 }) {
            cell(ui, kui_key("name"), sen->name, c->w[COL_NAME] - 18, KUI_START, KUI_F_BODY,
                 KUI_C_TEXT);
            if (!sen->valid) {
                /* "unavailable (reason)" across the value columns. */
                int32_t span = 0;
                for (int i = COL_CURRENT; i < COL_STATUS; i++)
                    span += c->w[i];
                cell(ui, kui_key("why"), text, span, KUI_START, KUI_F_BODY, KUI_C_DISABLED);
            } else {
                struct { enum column col; int64_t v; bool show; } values[] = {
                    { COL_CURRENT, sen->value, true },
                    { COL_MIN, sen->min, sen->has_stats },
                    { COL_MAX, sen->max, sen->has_stats },
                    { COL_AVG, sen->avg, sen->has_stats && u != UNIT_FLAG },
                };
                for (size_t k = 0; k < sizeof values / sizeof values[0]; k++) {
                    enum column col = values[k].col;
                    if (!c->on[col])
                        continue;
                    char v[48];
                    if (values[k].show)
                        format_value(u, values[k].v, v, sizeof v);
                    else
                        strlcpy(v, "\xE2\x80\x94", sizeof v);
                    cell(ui, kui_key_n("v", (uint64_t)col), v, c->w[col], KUI_END,
                         col == COL_CURRENT ? KUI_F_STRONG : KUI_F_BODY,
                         col == COL_CURRENT ? KUI_C_TEXT : KUI_C_TEXT_2);
                }
                if (c->on[COL_RANGE]) {
                    char v[96];
                    format_range(&sen->range, u, v, sizeof v);
                    cell(ui, kui_key("range"), v[0] ? v : "\xE2\x80\x94", c->w[COL_RANGE],
                         KUI_START, KUI_F_BODY, v[0] ? KUI_C_TEXT_2 : KUI_C_TEXT_3);
                }
            }
            kui_row(ui, KUI_KEY("status"), .width = KUI_FIXED(c->w[COL_STATUS]),
                    .height = KUI_GROW, .align_y = KUI_CENTER, .gap = 8, .pad = { .left = 8 }) {
                view_dot(ui, kui_key("dot"), status_token(st));
                kui_text(ui, sen->valid ? status_name(st) : "Not available", KUI_KEY("text"),
                         .width = KUI_GROW,
                         .color = KUI_TOKEN(sen->valid && st != STATUS_NONE ? status_token(st)
                                                                            : KUI_C_DISABLED));
            }
            if (c->on[COL_SPARK] && sen->spark_count >= 2) {
                spark_painter(&sparks[r], sen->spark, sen->spark_count,
                              st == STATUS_NONE ? KUI_C_ACCENT_HOVER : status_token(st),
                              app.snap->seq);
                kui_custom(ui, KUI_KEY("spark"), .width = KUI_FIXED(c->w[COL_SPARK] - 12),
                           .height = KUI_FIXED(ROW_H - 10), .painter = &sparks[r].painter);
            }
        }
    }
}

static void panel(kui_ui *ui, const struct sensor *sen, int32_t w)
{
    enum unit u = (enum unit)sen->unit;
    int32_t info_w = w >= 760 ? 300 : w / 3;
    char text[200], a[48], b[48], c[48];
    enum kui_color_token color = sen->valid && sen->status != STATUS_NONE
                                 ? status_token(sen->status) : KUI_C_ACCENT_HOVER;
    history_painter(&panel_history, sen->key, &sen->range, u, color, app.snap->seq);
    view_card(ui, KUI_KEY("panel"), .width = KUI_GROW, .height = KUI_FIXED(PANEL_H),
             .name = sen->name, .pad = { .left = 16, .right = 16, .top = 12, .bottom = 12 }) {
        kui_row(ui, KUI_KEY("in"), .width = KUI_GROW, .height = KUI_GROW, .gap = 16) {
            kui_column(ui, KUI_KEY("info"), .width = KUI_FIXED(info_w - 16),
                       .height = KUI_GROW, .gap = 2) {
                kui_text(ui, app.snap->groups[sen->group].name, KUI_KEY("group"),
                         .width = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(KUI_C_TEXT_3));
                kui_text(ui, sen->name, KUI_KEY("name"), .width = KUI_GROW,
                         .font = KUI_FONT(KUI_F_SUBTITLE));
                if (sen->valid) {
                    format_value(u, sen->value, a, sizeof a);
                    kui_text(ui, a, KUI_KEY("value"), .width = KUI_GROW,
                             .height = KUI_FIXED(32), .font = KUI_FONT(KUI_F_TITLE),
                             .color = KUI_TOKEN(sen->status == STATUS_NONE
                                                ? KUI_C_TEXT : status_token(sen->status)));
                    if (sen->has_stats) {
                        format_value(u, sen->min, a, sizeof a);
                        format_value(u, sen->max, b, sizeof b);
                        format_value(u, sen->avg, c, sizeof c);
                        if (u != UNIT_FLAG)
                            snprintf(text, sizeof text, "min %s \xC2\xB7 max %s \xC2\xB7 "
                                     "average %s", a, b, c);
                        else
                            snprintf(text, sizeof text, "min %s \xC2\xB7 max %s", a, b);
                        kui_text(ui, text, KUI_KEY("stats"), .width = KUI_GROW,
                                 .flags = KUI_WRAP, .color = KUI_TOKEN(KUI_C_TEXT_2));
                    }
                } else {
                    snprintf(text, sizeof text, "unavailable (%s)",
                             sen->reason[0] ? sen->reason : "no reading");
                    kui_text(ui, text, KUI_KEY("why"), .width = KUI_GROW, .flags = KUI_WRAP,
                             .color = KUI_TOKEN(KUI_C_DISABLED));
                }
                format_range(&sen->range, u, a, sizeof a);
                snprintf(text, sizeof text, "Expected: %s", a[0] ? a : "no limit known");
                kui_text(ui, text, KUI_KEY("expected"), .width = KUI_GROW, .pad = { .top = 4 });
                snprintf(text, sizeof text, "Source: %s",
                         sen->range.source[0] ? sen->range.source
                                              : "none (shown for information)");
                kui_text(ui, text, KUI_KEY("source"), .width = KUI_GROW, .flags = KUI_WRAP,
                         .color = KUI_TOKEN(KUI_C_TEXT_3));
                kui_box(ui, .height = KUI_GROW);
                /* Chosen for the sensor log (K567); fixed while one runs. */
                kui_checkbox(ui, "Log this sensor", KUI_KEY("log"),
                             .checked = app_log_chosen(sen->key), .msg = MSG_LOG_SENSOR,
                             .flags = app.log.active ? KUI_DISABLED : 0,
                             .tooltip = "Add this sensor to the log the toolbar's Log button "
                                        "writes to a CSV file");
                snprintf(text, sizeof text, "Key: %s", sen->key);
                kui_text(ui, text, KUI_KEY("key"), .width = KUI_GROW,
                         .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
            }
            kui_custom(ui, KUI_KEY("history"), .width = KUI_GROW, .height = KUI_GROW,
                       .painter = &panel_history.painter, .name = "Ten minutes of history");
        }
    }
}

kui_id sensors_filter_id(void)
{
    static const char *const path[] = { "sm", "body", "content", "page", "sensors", "tools",
                                        "filter" };
    return view_id(path, 7);
}

void sensors_view(kui_ui *ui)
{
    if (app.snap == NULL) {
        view_note(ui, "Measuring...");
        return;
    }
    build_rows();
    int32_t w = view_page_width(), h = view_page_height();
    struct columns c;
    columns_compute(w - 12, &c);
    const struct sensor *sel = selected_sensor();
    bool show_panel = sel != NULL && h >= 36 + HEAD_H + 3 * ROW_H + PANEL_H + 10;
    int chosen = selected_row();
    kui_column(ui, KUI_KEY("sensors"), .width = KUI_GROW, .height = KUI_GROW, .gap = 2) {
        toolbar(ui, w);
        headings(ui, &c);
        if (vrow_count == 0) {
            view_note(ui, app.sensor_filter[0] != '\0' ? "No sensor matches the filter."
                                                       : "No sensors.");
        } else {
            struct kui_range in;
            kui_list(ui, in, KUI_KEY("rows"), .width = KUI_GROW, .height = KUI_GROW,
                     .count = (uint32_t)vrow_count, .item_height = ROW_H, .value = chosen,
                     .msg = MSG_SENSOR_ROWS, .name = "Sensors") {
                for (uint32_t r = in.first; r < in.first + in.count && r < vrow_count; r++) {
                    if (vrows[r].sensor < 0)
                        group_row(ui, r, vrows[r].group, &c, (int)r == chosen);
                    else
                        sensor_row(ui, r, &app.snap->sensors[vrows[r].sensor], &c,
                                   (int)r == chosen);
                }
            }
        }
        if (show_panel) {
            kui_box(ui, .height = KUI_FIXED(8));
            panel(ui, sel, w);
        }
    }
}

/* -------------------------------------------------------------- input -- */

static void select_row(size_t r)
{
    if (r >= vrow_count)
        return;
    if (vrows[r].sensor < 0) {
        app.sensor_selected[0] = '\0';
        app.group_selected = vrows[r].group;
    } else {
        strlcpy(app.sensor_selected, app.snap->sensors[vrows[r].sensor].key,
                sizeof app.sensor_selected);
        app.group_selected = -1;
    }
}

static void fold(int group, bool open)
{
    if (group < 0 || group >= GROUPS_MAX || app.sensor_filter[0] != '\0')
        return;
    if (open)
        app.collapsed &= ~(1u << group);
    else
        app.collapsed |= 1u << group;
}

bool sensors_update(const struct kui_msg *m)
{
    if (m->msg >= MSG_GROUP_0 && m->msg < MSG_GROUP_0 + GROUPS_MAX) {
        fold((int)(m->msg - MSG_GROUP_0), m->value != 0);
        return true;
    }
    switch (m->msg) {
    case MSG_SENSOR_ROWS: {
        if (app.snap == NULL)
            return true;
        build_rows();
        if (m->value < 0 || (size_t)m->value >= vrow_count)
            return true;
        const struct vrow *v = &vrows[m->value];
        switch (m->what) {
        case KUI_WHAT_ACTIVATE:         /* Enter, a double-click: fold a group */
            select_row((size_t)m->value);
            if (v->sensor < 0)
                fold(v->group, (app.collapsed & (1u << v->group)) != 0);
            break;
        case KUI_WHAT_EXPAND:
            fold(v->group, true);
            break;
        case KUI_WHAT_COLLAPSE:         /* on a sensor: to its group */
            if (v->sensor < 0) {
                fold(v->group, false);
            } else {
                app.sensor_selected[0] = '\0';
                app.group_selected = v->group;
            }
            break;
        default:
            select_row((size_t)m->value);
            break;
        }
        return true;
    }
    case MSG_LOG_SENSOR: {
        const struct sensor *sen = selected_sensor();
        if (sen != NULL)
            app_log_choose(sen->key, m->value != 0);
        return true;
    }
    case MSG_MARGIN:
        if (m->value >= 1 && m->value <= 50 && (unsigned)m->value != app.margin) {
            app.margin = (unsigned)m->value;
            if (!app.scene)
                sampler_set_margin(app.margin);
        }
        return true;
    case MSG_SENSOR_FILTER: {
        /* Printable ASCII only: sensor names and keys are ASCII. */
        size_t n = 0;
        for (size_t i = 0; m->text != NULL && i < m->text_len &&
                           n + 1 < sizeof app.sensor_filter; i++)
            if ((unsigned char)m->text[i] >= 0x20 && (unsigned char)m->text[i] < 0x7F)
                app.sensor_filter[n++] = m->text[i];
        app.sensor_filter[n] = '\0';
        return true;
    }
    default:
        return false;
    }
}

bool sensors_key(int32_t key, uint32_t mods)
{
    /* Esc on the page (in the filter kui clears the field instead): no
     * sensor selected. */
    if (mods == 0 && key == KUI_KEY_ESCAPE &&
        (app.sensor_selected[0] != '\0' || app.group_selected >= 0)) {
        app.sensor_selected[0] = '\0';
        app.group_selected = -1;
        return true;
    }
    return false;
}

void sensors_copy(void)
{
    const struct sensor *sen = selected_sensor();
    if (sen == NULL) {
        app_message(true, "Select a sensor to copy its values.");
        return;
    }
    enum unit u = (enum unit)sen->unit;
    char text[640], v[48], lo[48], hi[48], avg[48], range[96];
    format_value(u, sen->value, v, sizeof v);
    format_value(u, sen->min, lo, sizeof lo);
    format_value(u, sen->max, hi, sizeof hi);
    format_value(u, sen->avg, avg, sizeof avg);
    format_range(&sen->range, u, range, sizeof range);
    int n;
    if (!sen->valid)
        n = snprintf(text, sizeof text, "%s (%s): unavailable (%s)\n", sen->name, sen->key,
                     sen->reason[0] ? sen->reason : "no reading");
    else
        n = snprintf(text, sizeof text,
                     "%s (%s): %s, %s\nmin %s, max %s, average %s\nexpected %s (%s)\n",
                     sen->name, sen->key, v, status_name((enum status)sen->status),
                     sen->has_stats ? lo : "-", sen->has_stats ? hi : "-",
                     sen->has_stats ? avg : "-", range[0] ? range : "no limit known",
                     sen->range.source[0] ? sen->range.source : "no source");
    if (n < 0)
        return;
    app_copy_text(sen->name, text, (size_t)n < sizeof text ? (size_t)n : sizeof text - 1);
}
