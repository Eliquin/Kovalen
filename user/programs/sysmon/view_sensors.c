/*
 * view_sensors.c - the Sensors page: every sensor in a tree by device.
 *
 *   Sensor | Current | Min | Max | Average | Expected range | Status | (sparkline)
 *
 * A group header folds its sensors (click it, or Left/Right). Click a
 * sensor (or Up/Down) to select it: a panel below shows its 10-minute
 * history with the range drawn as bands, and where the range comes from.
 * A sensor that cannot be read says why across its value columns, in
 * grey. Narrow windows drop columns, least important first (sparkline,
 * average, minimum, range). The amber band ("near a limit") is set at the
 * top right, in per cent of the range.
 *
 * Scrolling is by pixels (wheel, scroll bar, keys), so it moves smoothly
 * and the selected row stays put while new values arrive.
 */
#include "sysmon.h"

#define TOOL_H     36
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
    int32_t x[COL_COUNT], w[COL_COUNT];
    bool on[COL_COUNT];
};

struct vrow {
    int16_t group;
    int16_t sensor;                     /* -1: the group's header */
};

struct sensor_layout {
    struct gfx_rect tool, head, table, panel;
    struct gfx_rect minus, plus;        /* the amber margin */
    struct columns cols;
};

static struct vrow vrows[ROWS_MAX];
static size_t vrow_count;

/* --------------------------------------------------------- the layout -- */

static void columns_compute(int32_t x, int32_t w, struct columns *c)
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
    int32_t at = x;
    for (int i = 0; i < COL_COUNT; i++) {
        c->x[i] = at;
        if (i != COL_NAME)
            c->w[i] = c->on[i] ? column_widths[i] : 0;
        at += c->w[i];
    }
}

static bool panel_shown(const struct layout *l)
{
    return app.sensor_selected[0] != '\0' && l->body.h >= TOOL_H + HEAD_H + 3 * ROW_H + PANEL_H;
}

static void sensor_layout(const struct layout *l, struct sensor_layout *sl)
{
    struct gfx_rect b = l->body;
    sl->tool = gfx_rect_make(b.x + 12, b.y, b.w - 24, TOOL_H);
    int32_t pw = 28;
    sl->plus = gfx_rect_make(sl->tool.x + sl->tool.w - pw, sl->tool.y + 4, pw, 26);
    sl->minus = gfx_rect_make(sl->plus.x - 54 - pw, sl->tool.y + 4, pw, 26);
    int32_t panel_h = panel_shown(l) ? PANEL_H : 0;
    sl->head = gfx_rect_make(b.x, b.y + TOOL_H + 2, b.w, HEAD_H);
    int32_t top = sl->head.y + HEAD_H;
    int32_t th = b.y + b.h - top - (panel_h > 0 ? panel_h + 10 : 0);
    sl->table = gfx_rect_make(b.x, top, b.w, th > 0 ? th : 0);
    sl->panel = panel_h > 0 ? gfx_rect_make(b.x, b.y + b.h - panel_h, b.w, panel_h)
                            : gfx_rect_make(0, 0, 0, 0);
    columns_compute(b.x + 12, b.w - 24 - LOOK_SCROLLBAR_SIZE, &sl->cols);
}

static void build_rows(void)
{
    vrow_count = 0;
    const struct snapshot *s = app.snap;
    if (s == NULL)
        return;
    for (uint32_t g = 0; g < s->group_count && g < GROUPS_MAX; g++) {
        vrows[vrow_count++] = (struct vrow){ (int16_t)g, -1 };
        if (app.collapsed & (1u << g))
            continue;
        for (uint32_t i = 0; i < s->sensor_count && i < SENSORS_MAX; i++)
            if (s->sensors[i].group == g && vrow_count < ROWS_MAX)
                vrows[vrow_count++] = (struct vrow){ (int16_t)g, (int16_t)i };
    }
}

static const struct sensor *selected_sensor(int *row)
{
    if (row != NULL)
        *row = -1;
    if (app.snap == NULL || app.sensor_selected[0] == '\0')
        return NULL;
    for (size_t r = 0; r < vrow_count; r++) {
        if (vrows[r].sensor < 0)
            continue;
        const struct sensor *sen = &app.snap->sensors[vrows[r].sensor];
        if (strcmp(sen->key, app.sensor_selected) == 0) {
            if (row != NULL)
                *row = (int)r;
            return sen;
        }
    }
    /* Folded away or gone: still show its panel if it exists. */
    for (uint32_t i = 0; i < app.snap->sensor_count; i++)
        if (strcmp(app.snap->sensors[i].key, app.sensor_selected) == 0)
            return &app.snap->sensors[i];
    return NULL;
}

/* ----------------------------------------------------------- drawing -- */

static void draw_toolbar(struct gfx_surface *s, const struct sensor_layout *sl)
{
    const struct snapshot *snap = app.snap;
    unsigned ok = 0, warn = 0, bad = 0, na = 0, nolimit = 0;
    for (uint32_t i = 0; snap != NULL && i < snap->sensor_count; i++) {
        const struct sensor *sen = &snap->sensors[i];
        if (!sen->valid) na++;
        else if (sen->status == STATUS_OK) ok++;
        else if (sen->status == STATUS_WARN) warn++;
        else if (sen->status == STATUS_BAD) bad++;
        else nolimit++;
    }
    int32_t x = sl->tool.x;
    struct { unsigned n; enum status st; const char *label; } parts[] = {
        { ok, STATUS_OK, "in range" }, { warn, STATUS_WARN, "near a limit" },
        { bad, STATUS_BAD, "out of range" }, { na + nolimit, STATUS_NONE, "no limit / not readable" },
    };
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        char text[64];
        snprintf(text, sizeof text, "%u %s", parts[i].n, parts[i].label);
        draw_status_dot(s, x + 5, sl->tool.y + TOOL_H / 2 - 1, parts[i].st);
        x += 14;
        x = gfx_draw_text(s, fonts.normal, x, sl->tool.y + (TOOL_H - fonts.normal->line_height) / 2 - 1,
                          text, LOOK_TEXT_2) + 18;
    }
    /* The amber margin: [-] 10 % [+] */
    char text[32];
    snprintf(text, sizeof text, "%u %%", app.margin);
    int32_t label_w = gfx_text_width(fonts.normal, "Amber within");
    if (sl->minus.x - label_w - 10 > x) {
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(sl->minus.x - label_w - 10, sl->tool.y,
                                                        label_w, TOOL_H - 2),
                         "Amber within", GFX_ALIGN_LEFT, LOOK_TEXT_3);
    }
    look_button(s, sl->minus, "\xE2\x88\x92", LOOK_BUTTON_NORMAL,
                (app.hover_margin == 0 ? LOOK_HOT : 0) | (app.margin <= 1 ? LOOK_OFF : 0));
    look_button(s, sl->plus, "+", LOOK_BUTTON_NORMAL,
                (app.hover_margin == 1 ? LOOK_HOT : 0) | (app.margin >= 50 ? LOOK_OFF : 0));
    gfx_draw_text_in(s, fonts.bold, gfx_rect_make(sl->minus.x + sl->minus.w, sl->tool.y,
                                                  sl->plus.x - sl->minus.x - sl->minus.w,
                                                  TOOL_H - 2),
                     text, GFX_ALIGN_CENTER, LOOK_TEXT);
}

static void draw_head(struct gfx_surface *s, const struct sensor_layout *sl)
{
    const struct columns *c = &sl->cols;
    look_separator(s, sl->head.x + 8, sl->head.y + HEAD_H - 1, sl->head.w - 16);
    for (int i = 0; i < COL_COUNT; i++) {
        if (!c->on[i] || c->w[i] == 0)
            continue;
        bool right = i >= COL_CURRENT && i <= COL_AVG;
        struct gfx_rect r = gfx_rect_make(c->x[i] + 6, sl->head.y, c->w[i] - 14, HEAD_H - 2);
        gfx_draw_text_in(s, fonts.small, r, column_names[i],
                         right ? GFX_ALIGN_RIGHT : GFX_ALIGN_LEFT, LOOK_TEXT_3);
    }
}

static void draw_sensor_row(struct gfx_surface *s, const struct sensor_layout *sl, int32_t y,
                            const struct sensor *sen)
{
    const struct columns *c = &sl->cols;
    char text[96];
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(c->x[COL_NAME] + 32, y,
                                                    c->w[COL_NAME] - 38, ROW_H),
                     sen->name, GFX_ALIGN_LEFT, LOOK_TEXT);
    enum unit u = (enum unit)sen->unit;
    if (!sen->valid) {
        /* "unavailable (reason)" across the value columns. */
        int32_t x0 = c->x[COL_CURRENT] + 6;
        int32_t x1 = c->on[COL_RANGE] ? c->x[COL_RANGE] + c->w[COL_RANGE]
                                       : c->x[COL_STATUS];
        snprintf(text, sizeof text, "unavailable (%s)", sen->reason[0] ? sen->reason : "no reading");
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x0, y, x1 - x0 - 8, ROW_H), text,
                         GFX_ALIGN_LEFT, COLOR_NONE);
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
            if (values[k].show)
                format_value(u, values[k].v, text, sizeof text);
            else
                snprintf(text, sizeof text, "\xE2\x80\x94");
            gfx_draw_text_in(s, col == COL_CURRENT ? fonts.bold : fonts.normal,
                             gfx_rect_make(c->x[col] + 6, y, c->w[col] - 14, ROW_H), text,
                             GFX_ALIGN_RIGHT, col == COL_CURRENT ? LOOK_TEXT : LOOK_TEXT_2);
        }
        if (c->on[COL_RANGE]) {
            format_range(&sen->range, u, text, sizeof text);
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(c->x[COL_RANGE] + 6, y,
                                                            c->w[COL_RANGE] - 10, ROW_H),
                             text[0] ? text : "\xE2\x80\x94", GFX_ALIGN_LEFT,
                             text[0] ? LOOK_TEXT_2 : LOOK_TEXT_3);
        }
    }
    enum status st = sen->valid ? (enum status)sen->status : STATUS_NONE;
    draw_status_dot(s, c->x[COL_STATUS] + 12, y + ROW_H / 2 - 1, st);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(c->x[COL_STATUS] + 22, y,
                                                    c->w[COL_STATUS] - 24, ROW_H),
                     sen->valid ? status_name(st) : "Not available", GFX_ALIGN_LEFT,
                     sen->valid && st != STATUS_NONE ? status_color(st) : COLOR_NONE);
    if (c->on[COL_SPARK] && sen->spark_count >= 2)
        draw_sparkline(s, gfx_rect_make(c->x[COL_SPARK] + 6, y + 5, c->w[COL_SPARK] - 12,
                                        ROW_H - 10),
                       sen->spark, sen->spark_count,
                       st == STATUS_NONE ? LOOK_ACCENT_HOVER : status_color(st));
}

static void draw_group_row(struct gfx_surface *s, const struct sensor_layout *sl, int32_t y,
                           int g)
{
    const struct group *grp = &app.snap->groups[g];
    const struct columns *c = &sl->cols;
    bool open = !(app.collapsed & (1u << g));
    icon_chevron_right(s, c->x[COL_NAME] + 10, y + ROW_H / 2, open, LOOK_TEXT_2);
    int32_t x = gfx_draw_text(s, fonts.bold, c->x[COL_NAME] + 24,
                              y + (ROW_H - fonts.bold->line_height) / 2, grp->name, LOOK_TEXT);
    /* The worst status in the group, so a folded group still shows it. */
    enum status worst = STATUS_NONE;
    unsigned count = 0;
    for (uint32_t i = 0; i < app.snap->sensor_count; i++) {
        const struct sensor *sen = &app.snap->sensors[i];
        if (sen->group != g)
            continue;
        count++;
        if (sen->valid && sen->status > worst && sen->status <= STATUS_BAD)
            worst = (enum status)sen->status;
    }
    char text[128];
    if (grp->detail[0] != '\0')
        snprintf(text, sizeof text, "%s \xC2\xB7 %u", grp->detail, count);
    else
        snprintf(text, sizeof text, "%u", count);
    int32_t end = c->x[COL_STATUS] - 8;
    if (end > x + 20)
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x + 12, y, end - x - 12, ROW_H), text,
                         GFX_ALIGN_LEFT, LOOK_TEXT_3);
    if (worst != STATUS_NONE && !open) {
        draw_status_dot(s, c->x[COL_STATUS] + 12, y + ROW_H / 2 - 1, worst);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(c->x[COL_STATUS] + 22, y,
                                                        c->w[COL_STATUS] - 24, ROW_H),
                         status_name(worst), GFX_ALIGN_LEFT, status_color(worst));
    }
}

static void draw_panel(struct gfx_surface *s, struct gfx_rect r, const struct sensor *sen)
{
    look_card(s, r);
    if (sen == NULL)
        return;
    enum unit u = (enum unit)sen->unit;
    int32_t info_w = r.w >= 760 ? 300 : r.w / 3;
    struct gfx_rect info = gfx_rect_make(r.x + 16, r.y + 12, info_w - 16, r.h - 24);
    struct gfx_rect graph = gfx_rect_make(r.x + info_w + 8, r.y + 12, r.w - info_w - 24,
                                          r.h - 24);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, info);
    char title[128], text[160], a[48], b[48], c[48];
    snprintf(title, sizeof title, "%s", app.snap->groups[sen->group].name);
    gfx_draw_text(s, fonts.small, info.x, info.y, title, LOOK_TEXT_3);
    gfx_draw_text_fit(s, fonts.medium, info.x, info.y + 16, sen->name, info.w, LOOK_TEXT);
    int32_t y = info.y + 42;
    if (sen->valid) {
        format_value(u, sen->value, a, sizeof a);
        gfx_draw_text(s, fonts.title, info.x, y, a, status_color(sen->status));
        y += 32;
        if (sen->has_stats) {
            format_value(u, sen->min, a, sizeof a);
            format_value(u, sen->max, b, sizeof b);
            format_value(u, sen->avg, c, sizeof c);
            snprintf(text, sizeof text, "min %s \xC2\xB7 max %s", a, b);
            gfx_draw_text_fit(s, fonts.normal, info.x, y, text, info.w, LOOK_TEXT_2);
            y += 20;
            if (u != UNIT_FLAG) {
                snprintf(text, sizeof text, "average %s", c);
                gfx_draw_text_fit(s, fonts.normal, info.x, y, text, info.w, LOOK_TEXT_2);
                y += 20;
            }
        }
    } else {
        snprintf(text, sizeof text, "unavailable (%s)", sen->reason[0] ? sen->reason : "no reading");
        y += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(info.x, y, info.w, 60), text,
                                   GFX_ALIGN_LEFT, COLOR_NONE) + 6;
    }
    y += 6;
    format_range(&sen->range, u, a, sizeof a);
    snprintf(text, sizeof text, "Expected: %s", a[0] ? a : "no limit known");
    gfx_draw_text_fit(s, fonts.normal, info.x, y, text, info.w, LOOK_TEXT);
    y += 20;
    snprintf(text, sizeof text, "Source: %s", sen->range.source[0] ? sen->range.source
                                              : "none (shown for information)");
    y += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(info.x, y, info.w,
                                                              info.y + info.h - y),
                               text, GFX_ALIGN_LEFT, LOOK_TEXT_3) + 4;
    snprintf(text, sizeof text, "Key: %s", sen->key);
    gfx_draw_text_fit(s, fonts.small, info.x, info.y + info.h - 16, text, info.w, LOOK_TEXT_3);
    s->clip = saved;

    static int64_t history[RING_LENGTH];
    uint32_t n = sensor_history(sen->key, history, RING_LENGTH);
    draw_history(s, graph, history, n, &sen->range, u,
                 sen->valid && sen->status != STATUS_NONE ? status_color(sen->status)
                                                          : LOOK_ACCENT_HOVER);
    uint32_t readings = 0;
    for (uint32_t i = 0; i < n; i++)
        readings += history[i] != VALUE_INVALID;
    if (readings == 0)
        return;                         /* the graph says "No readings yet" */
    uint64_t seconds = (uint64_t)n * (app.snap->interval_ms ? app.snap->interval_ms : 1000) / 1000;
    snprintf(text, sizeof text, "%lu min %02lu s of history", (unsigned long)(seconds / 60),
             (unsigned long)(seconds % 60));
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(graph.x, graph.y + 4, graph.w - 8, 16), text,
                     GFX_ALIGN_RIGHT, LOOK_TEXT_3);
}

void sensors_draw(struct gfx_surface *s, const struct layout *l)
{
    if (app.snap == NULL) {
        gfx_draw_text_in(s, fonts.normal, l->body, "Measuring...", GFX_ALIGN_CENTER, LOOK_TEXT_3);
        return;
    }
    build_rows();
    struct sensor_layout sl;
    sensor_layout(l, &sl);
    draw_toolbar(s, &sl);
    draw_head(s, &sl);
    int64_t total = (int64_t)vrow_count * ROW_H;
    scroll_by(&app.sensor_scroll, 0, total, sl.table.h);
    int sel_row = -1;
    const struct sensor *sel = selected_sensor(&sel_row);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, sl.table);
    size_t first = (size_t)(app.sensor_scroll / ROW_H);
    for (size_t r = first; r < vrow_count; r++) {
        int32_t y = sl.table.y + (int32_t)((int64_t)r * ROW_H - app.sensor_scroll);
        if (y >= sl.table.y + sl.table.h)
            break;
        struct gfx_rect rr = gfx_rect_make(sl.table.x + 6, y + 1,
                                           sl.table.w - 12 - LOOK_SCROLLBAR_SIZE, ROW_H - 2);
        if ((int)r == sel_row)
            gfx_fill_round_rect(s, rr, 5, COLOR_SELECTED);
        else if ((int)r == app.sensor_hover)
            gfx_fill_round_rect(s, rr, 5, LOOK_HOVER);
        if (vrows[r].sensor < 0)
            draw_group_row(s, &sl, y, vrows[r].group);
        else
            draw_sensor_row(s, &sl, y, &app.snap->sensors[vrows[r].sensor]);
    }
    s->clip = saved;
    app.scrollbar.rect = gfx_rect_make(sl.table.x + sl.table.w - LOOK_SCROLLBAR_SIZE - 2,
                                       sl.table.y, LOOK_SCROLLBAR_SIZE, sl.table.h);
    app.scrollbar.vertical = true;
    app.scrollbar.total = total;
    app.scrollbar.visible = sl.table.h;
    app.scrollbar.position = app.sensor_scroll;
    look_scrollbar_draw(s, &app.scrollbar);
    if (sl.panel.w > 0)
        draw_panel(s, sl.panel, sel);
}

/* ------------------------------------------------------------- input -- */

static void ensure_visible(const struct sensor_layout *sl, int row)
{
    if (row < 0)
        return;
    int64_t top = (int64_t)row * ROW_H;
    if (top < app.sensor_scroll)
        app.sensor_scroll = top;
    else if (top + ROW_H > app.sensor_scroll + sl->table.h)
        app.sensor_scroll = top + ROW_H - sl->table.h;
    if (app.sensor_scroll < 0)
        app.sensor_scroll = 0;
}

static void set_margin(int delta)
{
    int m = (int)app.margin + delta;
    if (m < 1) m = 1;
    if (m > 50) m = 50;
    if ((unsigned)m == app.margin)
        return;
    app.margin = (unsigned)m;
    sampler_set_margin(app.margin);
}

bool sensors_pointer(const struct layout *l, const struct input_event *e)
{
    if (app.snap == NULL)
        return false;
    build_rows();
    struct sensor_layout sl;
    sensor_layout(l, &sl);
    int64_t total = (int64_t)vrow_count * ROW_H;
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool released = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool changed = false;
    if (app.dragging) {
        if (released) {
            app.dragging = false;
            app.scrollbar.pressed = false;
            return true;
        }
        int64_t pos = look_scrollbar_position_at(&app.scrollbar, e->y - app.drag_offset);
        return scroll_by(&app.sensor_scroll, pos - app.sensor_scroll, total, sl.table.h);
    }
    if (e->wheel != 0 && gfx_rect_contains(sl.table, e->x, e->y))
        changed |= scroll_by(&app.sensor_scroll, -(int64_t)e->wheel * ROW_H * 3, total,
                             sl.table.h);
    int margin = gfx_rect_contains(sl.minus, e->x, e->y) ? 0
               : gfx_rect_contains(sl.plus, e->x, e->y) ? 1 : -1;
    if (margin != app.hover_margin) {
        app.hover_margin = margin;
        changed = true;
    }
    enum look_scroll_part part = look_scrollbar_hit(&app.scrollbar, e->x, e->y);
    if (part != app.scrollbar.hot) {
        app.scrollbar.hot = part;
        changed = true;
    }
    int hover = -1;
    if (part == LOOK_SCROLL_NONE && gfx_rect_contains(sl.table, e->x, e->y)) {
        int64_t at = (int64_t)(e->y - sl.table.y) + app.sensor_scroll;
        if (at >= 0 && at / ROW_H < (int64_t)vrow_count)
            hover = (int)(at / ROW_H);
    }
    if (hover != app.sensor_hover) {
        app.sensor_hover = hover;
        changed = true;
    }
    if (!pressed)
        return changed;
    if (margin >= 0) {
        set_margin(margin == 0 ? -1 : 1);
        return true;
    }
    if (part != LOOK_SCROLL_NONE) {
        if (part == LOOK_SCROLL_THUMB) {
            app.dragging = true;
            app.scrollbar.pressed = true;
            app.drag_offset = e->y - look_scrollbar_thumb(&app.scrollbar).y;
        } else {
            scroll_by(&app.sensor_scroll, part == LOOK_SCROLL_PAGE_BACK ? -sl.table.h : sl.table.h,
                      total, sl.table.h);
        }
        return true;
    }
    if (hover >= 0) {
        const struct vrow *v = &vrows[hover];
        if (v->sensor < 0) {
            app.collapsed ^= 1u << v->group;
        } else {
            const char *key = app.snap->sensors[v->sensor].key;
            if (strcmp(app.sensor_selected, key) == 0)
                app.sensor_selected[0] = '\0';
            else
                strlcpy(app.sensor_selected, key, sizeof app.sensor_selected);
            /* The panel takes room: keep the clicked row in view. */
            struct sensor_layout after;
            sensor_layout(l, &after);
            ensure_visible(&after, hover);
        }
        return true;
    }
    return changed;
}

bool sensors_key(const struct layout *l, const struct input_event *e)
{
    if (app.snap == NULL)
        return false;
    build_rows();
    struct sensor_layout sl;
    sensor_layout(l, &sl);
    int64_t total = (int64_t)vrow_count * ROW_H;
    int row = -1;
    const struct sensor *sel = selected_sensor(&row);
    int step = 0;
    switch (e->key) {
    case KEY_DOWN: step = 1; break;
    case KEY_UP:   step = -1; break;
    case KEY_PAGE_DOWN: return scroll_by(&app.sensor_scroll, sl.table.h - ROW_H, total, sl.table.h);
    case KEY_PAGE_UP:   return scroll_by(&app.sensor_scroll, ROW_H - sl.table.h, total, sl.table.h);
    case KEY_HOME:      return scroll_by(&app.sensor_scroll, -total, total, sl.table.h);
    case KEY_END:       return scroll_by(&app.sensor_scroll, total, total, sl.table.h);
    case KEY_ESCAPE:
        if (app.sensor_selected[0] == '\0')
            return false;
        app.sensor_selected[0] = '\0';
        return true;
    case KEY_LEFT:
    case KEY_RIGHT: {
        if (sel == NULL)
            return false;
        uint32_t bit = 1u << sel->group;
        bool fold = e->key == KEY_LEFT;
        if (((app.collapsed & bit) != 0) == fold)
            return false;
        app.collapsed ^= bit;
        return true;
    }
    case KEY_MINUS:
        set_margin(-1);
        return true;
    case KEY_EQUAL:
        set_margin(1);
        return true;
    default:
        return false;
    }
    /* Up/Down: the next sensor row, skipping headers. */
    int r = row;
    if (r < 0)
        r = step > 0 ? -1 : (int)vrow_count;
    do {
        r += step;
    } while (r >= 0 && r < (int)vrow_count && vrows[r].sensor < 0);
    if (r < 0 || r >= (int)vrow_count)
        return false;
    strlcpy(app.sensor_selected, app.snap->sensors[vrows[r].sensor].key,
            sizeof app.sensor_selected);
    struct sensor_layout after;
    sensor_layout(l, &after);
    ensure_visible(&after, r);
    return true;
}
