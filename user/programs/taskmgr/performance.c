/*
 * performance.c - the Performance page: how busy the processors are and
 * how much memory is in use, now and over the last minute.
 *
 *   +-----------+------------------------------------------------------+
 *   | [~] CPU   |  CPU                          x86-64, 4 processors   |
 *   |     12%   |  % Utilization over 60 seconds                100%   |
 *   |           |  +------------------------------------------------+  |
 *   | [~] Memory|  |            the total, one minute               |  |
 *   |     41%   |  +------------------------------------------------+  |
 *   |           |  Logical processors: [cpu0] [cpu1] [cpu2] [cpu3]     |
 *   |           |  Utilization  Processes  Threads   Up time  ...      |
 *   +-----------+------------------------------------------------------+
 *
 * The left list shows each resource with a small live graph; the right
 * side shows the selected one big. Everything drawn here comes from the
 * monitor (sample.c): this file only lays out and draws, so a redraw never
 * waits for the kernel.
 *
 * Parts are dropped, not squeezed into illegibility, when the window is
 * small: first the per-processor graphs, then the details column, then
 * the left list.
 */
#include "taskmgr.h"

#define LIST_WIDTH      210
#define CARD_HEIGHT     70
#define CAPTION_HEIGHT  18
#define CORE_CELL_H     54
#define STATS_HEIGHT    118
#define GRAPH_MIN       70

/* ------------------------------------------------------------- layout -- */

static bool list_shown(const struct layout *l)
{
    return l->body.w >= 520;
}

static struct gfx_rect list_rect(const struct layout *l)
{
    if (!list_shown(l))
        return gfx_rect_make(l->body.x, l->body.y, 0, 0);
    int32_t w = l->body.w >= 800 ? LIST_WIDTH : 170;
    return gfx_rect_make(l->body.x + 8, l->body.y + 4, w, l->body.h - 12);
}

static struct gfx_rect card_rect(const struct layout *l, int item)
{
    struct gfx_rect list = list_rect(l);
    return gfx_rect_make(list.x, list.y + item * (CARD_HEIGHT + 4), list.w, CARD_HEIGHT);
}

static struct gfx_rect detail_rect(const struct layout *l)
{
    struct gfx_rect list = list_rect(l);
    int32_t x = list.w > 0 ? list.x + list.w + 20 : l->body.x + 16;
    return gfx_rect_make(x, l->body.y + 4, l->body.x + l->body.w - 20 - x, l->body.h - 14);
}

/* --------------------------------------------------------------- cards -- */

/* The card's second line: the long form if it fits in `width`, else a
 * short one (a narrow list must not end in "..."). */
static void card_line(enum perf_item item, int32_t width, char *line, size_t size)
{
    const struct monitor *m = &app.monitor;
    unsigned percent = item == PERF_CPU ? (m->total_permille + 5) / 10
                                        : (m->memory_permille + 5) / 10;
    if (item == PERF_CPU) {
        snprintf(line, size, "%u%%  \xC2\xB7  %zu CPU%s", percent, m->cpu_count,
                 m->cpu_count == 1 ? "" : "s");
    } else {
        char used[24], total[24];
        format_bytes(m->memory_used, used, sizeof used);
        format_bytes(m->system.ram_managed, total, sizeof total);
        snprintf(line, size, "%s / %s (%u%%)", used, total, percent);
        if (gfx_text_width(fonts.normal, line) > width)
            snprintf(line, size, "%s (%u%%)", used, percent);
    }
    if (gfx_text_width(fonts.normal, line) > width)
        snprintf(line, size, "%u%%", percent);
}

static void draw_card(struct gfx_surface *s, const struct layout *l, enum perf_item item)
{
    struct gfx_rect r = card_rect(l, item);
    bool selected = app.perf_item == item;
    if (selected) {
        gfx_fill_round_rect(s, r, 6, COLOR_ACCENT_LIGHT);
        gfx_fill_round_rect(s, gfx_rect_make(r.x, r.y + 22, 3, r.h - 44), 1, COLOR_ACCENT);
    } else if (app.hover_perf == (int)item) {
        gfx_fill_round_rect(s, r, 6, COLOR_HOVER);
    }
    const struct monitor *m = &app.monitor;
    struct gfx_rect spark = gfx_rect_make(r.x + 12, r.y + 14, 64, r.h - 28);
    draw_graph(s, spark, item == PERF_CPU ? &m->total_history : &m->memory_history,
               item == PERF_CPU ? COLOR_CPU : COLOR_MEMORY, false, m->samples);
    char line[96];
    int32_t tx = spark.x + spark.w + 12, tw = r.x + r.w - tx - 8;
    card_line(item, tw, line, sizeof line);
    gfx_draw_text_in(s, fonts.medium, gfx_rect_make(tx, r.y + 14, tw, 20),
                     item == PERF_CPU ? "CPU" : "Memory",
                     GFX_ALIGN_LEFT, COLOR_TEXT);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(tx, r.y + 36, tw, 18), line,
                     GFX_ALIGN_LEFT, COLOR_TEXT_2);
}

/* ----------------------------------------------------------- pieces -- */

/* A label above a big value, Windows' way of showing the main numbers. */
static void draw_stat(struct gfx_surface *s, int32_t x, int32_t y, int32_t w,
                      const char *label, const char *value)
{
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x, y, w, 18), label, GFX_ALIGN_LEFT,
                     COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.value, gfx_rect_make(x, y + 18, w, 28), value, GFX_ALIGN_LEFT,
                     COLOR_TEXT);
}

/* "Label:   value" lines in the details column. */
#define DETAIL_LABEL_W 190

static void draw_detail_line(struct gfx_surface *s, struct gfx_rect column, int line,
                             const char *label, const char *value)
{
    int32_t y = column.y + line * 20;
    int32_t label_w = column.w * 3 / 5 < DETAIL_LABEL_W ? column.w * 3 / 5 : DETAIL_LABEL_W;
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(column.x, y, label_w, 20), label,
                     GFX_ALIGN_LEFT, COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(column.x + label_w, y,
                                                    column.w - label_w, 20),
                     value, GFX_ALIGN_LEFT, COLOR_TEXT);
}

/* The title, the captions and the big graph; returns the y below it. */
static int32_t draw_main_graph(struct gfx_surface *s, struct gfx_rect d, const char *title,
                               const char *subtitle, const char *caption, const char *top,
                               const struct ring *history, uint32_t color, int32_t graph_h)
{
    gfx_draw_text_in(s, fonts.large, gfx_rect_make(d.x, d.y, d.w / 2, 38), title,
                     GFX_ALIGN_LEFT, COLOR_TEXT);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x + d.w / 3, d.y + 10, d.w - d.w / 3, 24),
                     subtitle, GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    int32_t y = d.y + 44;
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(d.x, y, d.w / 2, CAPTION_HEIGHT), caption,
                     GFX_ALIGN_LEFT, COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(d.x + d.w / 2, y, d.w / 2, CAPTION_HEIGHT),
                     top, GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    y += CAPTION_HEIGHT;
    draw_graph(s, gfx_rect_make(d.x, y, d.w, graph_h), history, color, true,
               app.monitor.samples);
    y += graph_h;
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(d.x, y, d.w / 2, CAPTION_HEIGHT),
                     "60 seconds", GFX_ALIGN_LEFT, COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(d.x + d.w / 2, y, d.w / 2, CAPTION_HEIGHT),
                     "0", GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    return y + CAPTION_HEIGHT;
}

/* --------------------------------------------------------------- CPU -- */

/* Columns of the per-processor grid: as many as fit at >= 110 px. */
static size_t core_columns(int32_t width, size_t cpus)
{
    size_t columns = width > 0 ? (size_t)(width / 110) : 1;
    if (columns < 1)
        columns = 1;
    if (columns > cpus)
        columns = cpus;
    return columns;
}

static void draw_cpu(struct gfx_surface *s, struct gfx_rect d)
{
    const struct monitor *m = &app.monitor;
    size_t cpus = m->cpu_count;

    /* How much room: the per-processor grid goes first if short. */
    size_t columns = core_columns(d.w, cpus ? cpus : 1);
    size_t grid_rows = cpus > 0 ? (cpus + columns - 1) / columns : 0;
    int32_t grid_h = grid_rows > 0 ? 22 + (int32_t)grid_rows * (CORE_CELL_H + 6) : 0;
    int32_t fixed = 44 + 2 * CAPTION_HEIGHT + STATS_HEIGHT + 8;
    if (d.h - fixed - grid_h < GRAPH_MIN + 40)
        grid_h = 0;
    int32_t graph_h = d.h - fixed - grid_h;
    if (graph_h < GRAPH_MIN)
        graph_h = GRAPH_MIN;

    char subtitle[64];
    snprintf(subtitle, sizeof subtitle, "x86-64  \xC2\xB7  %zu logical processor%s", cpus,
             cpus == 1 ? "" : "s");
    int32_t y = draw_main_graph(s, d, "CPU", subtitle, "% Utilization over 60 seconds",
                                "100%", &m->total_history, COLOR_CPU, graph_h);

    /* One small graph per processor ("logical processors" view). */
    if (grid_h > 0) {
        gfx_draw_text_in(s, fonts.bold, gfx_rect_make(d.x, y + 2, d.w, 18), "Logical processors",
                         GFX_ALIGN_LEFT, COLOR_TEXT);
        int32_t gy = y + 22;
        int32_t cell_w = (d.w - (int32_t)(columns - 1) * 6) / (int32_t)columns;
        for (size_t i = 0; i < cpus; i++) {
            struct gfx_rect cell = gfx_rect_make(d.x + (int32_t)(i % columns) * (cell_w + 6),
                                                 gy + (int32_t)(i / columns) * (CORE_CELL_H + 6),
                                                 cell_w, CORE_CELL_H);
            draw_graph(s, cell, &m->cpu_history[i], COLOR_CPU, false, m->samples);
            char label[32], value[16];
            snprintf(label, sizeof label, "CPU %u", m->cpus[i].index);
            format_permille(m->cpu_permille[i], value, sizeof value);
            gfx_draw_text(s, fonts.small, cell.x + 5, cell.y + 3, label, COLOR_TEXT_2);
            gfx_draw_text_in(s, fonts.small, gfx_rect_make(cell.x, cell.y + 3, cell.w - 5, 14),
                             value, GFX_ALIGN_RIGHT, COLOR_TEXT_2);
        }
        y += grid_h;
    }

    /* The numbers. */
    y += 8;
    char text[48];
    int32_t col = d.w >= 640 ? 130 : (d.w - 8) / 3;
    format_permille(m->total_permille, text, sizeof text);
    draw_stat(s, d.x, y, col, "Utilization", text);
    snprintf(text, sizeof text, "%u", m->running);
    draw_stat(s, d.x + col, y, col, "Processes", text);
    snprintf(text, sizeof text, "%u", m->threads);
    draw_stat(s, d.x + 2 * col, y, col, "Threads", text);
    format_uptime(m->system.uptime_ms, text, sizeof text);
    draw_stat(s, d.x, y + 54, col * 2, "Up time", text);

    /* The busiest processor, and some facts, at the right if there is room. */
    if (d.w >= 640) {
        struct gfx_rect details = gfx_rect_make(d.x + 3 * col + 20, y, d.w - 3 * col - 20, 110);
        size_t busiest = 0;
        for (size_t i = 1; i < cpus; i++)
            if (m->cpu_permille[i] > m->cpu_permille[busiest])
                busiest = i;
        snprintf(text, sizeof text, "%zu", cpus);
        draw_detail_line(s, details, 0, "Logical processors:", text);
        if (cpus > 0) {
            char value[16];
            format_permille(m->cpu_permille[busiest], value, sizeof value);
            snprintf(text, sizeof text, "CPU %u (%s)", m->cpus[busiest].index, value);
            draw_detail_line(s, details, 1, "Busiest processor:", text);
            snprintf(text, sizeof text, "%u per second", m->cpus[0].ticks_per_second);
            draw_detail_line(s, details, 2, "Timer ticks:", text);
        }
        if (m->cpu_error != 0) {
            snprintf(text, sizeof text, "unavailable (%s)", error_name(-m->cpu_error));
            draw_detail_line(s, details, 3, "Processor counters:", text);
        } else if (m->total_history.count == 0) {
            draw_detail_line(s, details, 3, "Measuring:", "the first second...");
        }
    }
}

/* ------------------------------------------------------------- memory -- */

static void draw_memory(struct gfx_surface *s, struct gfx_rect d)
{
    const struct monitor *m = &app.monitor;
    const struct system_info *info = &m->system;
    const int32_t composition_h = 22 + 34 + 10;
    int32_t fixed = 44 + 2 * CAPTION_HEIGHT + STATS_HEIGHT + 8;
    int32_t comp_h = d.h - fixed - composition_h >= GRAPH_MIN + 40 ? composition_h : 0;
    int32_t graph_h = d.h - fixed - comp_h;
    if (graph_h < GRAPH_MIN)
        graph_h = GRAPH_MIN;

    char total[24], used[24], available[24], text[64];
    format_bytes(info->ram_managed, total, sizeof total);
    format_bytes(m->memory_used, used, sizeof used);
    format_bytes(info->ram_available, available, sizeof available);
    char reported[24], subtitle[64];
    format_bytes(info->ram_reported, reported, sizeof reported);
    snprintf(subtitle, sizeof subtitle, "%s RAM", reported);
    int32_t y = draw_main_graph(s, d, "Memory", subtitle, "Memory usage", total,
                                &m->memory_history, COLOR_MEMORY, graph_h);

    /* Composition: in use, then available, in proportion. */
    if (comp_h > 0) {
        gfx_draw_text_in(s, fonts.bold, gfx_rect_make(d.x, y + 2, d.w, 18), "Memory composition",
                         GFX_ALIGN_LEFT, COLOR_TEXT);
        struct gfx_rect bar = gfx_rect_make(d.x, y + 22, d.w, 34);
        gfx_fill_rect(s, bar, COLOR_CARD);
        int32_t used_w = (int32_t)((int64_t)bar.w * m->memory_permille / PERMILLE_MAX);
        gfx_fill_rect(s, gfx_rect_make(bar.x, bar.y, used_w, bar.h),
                      gfx_mix(COLOR_CARD, COLOR_MEMORY, 0x40));
        gfx_draw_vline(s, bar.x + used_w, bar.y, bar.h, gfx_mix(COLOR_CARD, COLOR_MEMORY, 0xA0));
        gfx_draw_rect(s, bar, 1, gfx_mix(COLOR_CARD, COLOR_MEMORY, 0xA0));
        snprintf(text, sizeof text, "In use %s", used);
        if (gfx_text_width(fonts.small, text) + 12 < used_w)
            gfx_draw_text_in(s, fonts.small, gfx_rect_inset(gfx_rect_make(bar.x, bar.y, used_w,
                                                                          bar.h), -6),
                             text, GFX_ALIGN_LEFT, COLOR_TEXT);
        snprintf(text, sizeof text, "Available %s", available);
        if (gfx_text_width(fonts.small, text) + 12 < bar.w - used_w)
            gfx_draw_text_in(s, fonts.small,
                             gfx_rect_inset(gfx_rect_make(bar.x + used_w, bar.y, bar.w - used_w,
                                                          bar.h), -6),
                             text, GFX_ALIGN_RIGHT, COLOR_TEXT_2);
        y += comp_h;
    }

    y += 8;
    int32_t col = d.w >= 640 ? 150 : (d.w - 8) / 2;
    snprintf(text, sizeof text, "%s (%u%%)", used, (m->memory_permille + 5) / 10);
    draw_stat(s, d.x, y, col, "In use", text);
    draw_stat(s, d.x + col, y, col, "Available", available);
    format_bytes(info->kernel_heap, text, sizeof text);
    draw_stat(s, d.x, y + 54, col, "Kernel heap", text);
    format_bytes(info->ram_peak_used, text, sizeof text);
    draw_stat(s, d.x + col, y + 54, col, "Peak in use", text);

    if (d.w >= 640) {
        struct gfx_rect details = gfx_rect_make(d.x + 2 * col + 20, y, d.w - 2 * col - 20, 110);
        draw_detail_line(s, details, 0, "Managed by the kernel:", total);
        draw_detail_line(s, details, 1, "Reported by firmware:", reported);
        format_bytes(info->ram_reserved, text, sizeof text);
        draw_detail_line(s, details, 2, "Reserved (kernel, firmware):", text);
        format_bytes(info->kernel_heap_peak, text, sizeof text);
        draw_detail_line(s, details, 3, "Kernel heap peak:", text);
        if (m->system_error != 0) {
            snprintf(text, sizeof text, "unavailable (%s)", error_name(-m->system_error));
            draw_detail_line(s, details, 4, "Memory figures:", text);
        }
    }
}

/* -------------------------------------------------------------- page -- */

void performance_draw(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, l->body);
    gfx_fill_rect(s, l->body, COLOR_PANEL);
    if (list_shown(l)) {
        for (int i = 0; i < PERF_COUNT; i++)
            draw_card(s, l, (enum perf_item)i);
        struct gfx_rect list = list_rect(l);
        gfx_draw_vline(s, list.x + list.w + 9, list.y, list.h, COLOR_STROKE);
    }
    struct gfx_rect d = detail_rect(l);
    s->clip = gfx_rect_intersect(s->clip, d);
    if (d.w > 40 && d.h > 40) {
        if (app.perf_item == PERF_CPU)
            draw_cpu(s, d);
        else
            draw_memory(s, d);
    }
    s->clip = saved;
}

bool performance_pointer(const struct layout *l, const struct input_event *e)
{
    int hover = -1;
    if (list_shown(l))
        for (int i = 0; i < PERF_COUNT; i++)
            if (gfx_rect_contains(card_rect(l, i), e->x, e->y))
                hover = i;
    bool changed = hover != app.hover_perf;
    app.hover_perf = hover;
    if (hover >= 0 && (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT) &&
        app.perf_item != (enum perf_item)hover) {
        app.perf_item = (enum perf_item)hover;
        changed = true;
    }
    return changed;
}

bool performance_key(const struct input_event *e)
{
    if (e->key == KEY_UP && app.perf_item > 0) {
        app.perf_item--;
        return true;
    }
    if (e->key == KEY_DOWN && app.perf_item + 1 < PERF_COUNT) {
        app.perf_item++;
        return true;
    }
    return false;
}
