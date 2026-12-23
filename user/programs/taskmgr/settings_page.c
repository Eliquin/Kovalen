/*
 * settings_page.c - the Task Manager's own Settings page.
 *
 *   Update speed      ( ) Fast - twice a second
 *                     (o) Normal - every second
 *                     ( ) Slow - every 4 seconds
 *                     ( ) Paused - F5 updates once
 *   Graphs            CPU: one graph per logical processor    [on/off]
 *   Process columns   [x] PID  [x] Status  [ ] User  ...   (Reset)
 *   Diagnostics       how long the last sample and redraw took
 *
 * Every choice takes effect at once and is remembered (main.c writes it
 * to /config/taskmgr.conf when the window closes). The same choices are
 * also on the right-click menus (columns on the headings, the CPU graph
 * mode on the graph): this page is where they are all in one place, and
 * reachable without a mouse.
 *
 * HOW IT IS BUILT
 * The page is a list of rows (struct row) laid out once per call in one
 * or two columns, depending on the width; drawing, hit-testing and the
 * keyboard all walk the same list, so they can't disagree about where a
 * control is. The keyboard moves a focus ring over the rows that do
 * something (Up/Down, Tab is the app's page switch); Space or Enter
 * activates. If the rows don't fit, the page scrolls (wheel, or by moving
 * the focus).
 */
#include "taskmgr.h"

#define ROW_H      32
#define HEADER_H   40
#define COLUMN_W   380
#define PAD        24

enum row_kind { ROW_HEADER, ROW_SPEED, ROW_PER_CORE, ROW_COLUMN, ROW_RESET, ROW_TEXT };

struct row {
    enum row_kind kind;
    int           value;            /* the speed, the column                */
    struct gfx_rect r;              /* where (before scrolling)             */
};

#define ROWS_MAX 32
static struct row rows[ROWS_MAX];
static size_t row_count;
static int32_t content_h;           /* the height of everything           */
static int32_t scroll;              /* pixels scrolled                     */

static const char *const speed_labels[SPEED_COUNT] = {
    "Fast \xE2\x80\x94 twice a second",
    "Normal \xE2\x80\x94 every second",
    "Slow \xE2\x80\x94 every 4 seconds",
    "Paused \xE2\x80\x94 F5 updates once",
};

static bool focusable(const struct row *r)
{
    return r->kind == ROW_SPEED || r->kind == ROW_PER_CORE || r->kind == ROW_COLUMN ||
           r->kind == ROW_RESET;
}

/* Lay the rows out for the page's body: one column if narrow, two if
 * there is room (speed, graphs and diagnostics left; columns right). */
static void build(const struct layout *l)
{
    struct gfx_rect b = l->body;
    bool two = b.w >= 2 * COLUMN_W + 3 * PAD;
    int32_t col_w = two ? COLUMN_W : b.w - 2 * PAD;
    int32_t x = b.x + PAD, y = b.y + 8;
    row_count = 0;
#define ADD(k, v, h) do {                                                     \
        if (row_count < ROWS_MAX) {                                           \
            rows[row_count++] = (struct row){ (k), (v),                       \
                                              gfx_rect_make(x, y, col_w, (h)) }; \
            y += (h);                                                         \
        }                                                                     \
    } while (0)
    ADD(ROW_HEADER, 0, HEADER_H);
    for (int s = 0; s < SPEED_COUNT; s++)
        ADD(ROW_SPEED, s, ROW_H);
    ADD(ROW_HEADER, 1, HEADER_H);
    ADD(ROW_PER_CORE, 0, ROW_H + 8);
    ADD(ROW_HEADER, 3, HEADER_H);
    ADD(ROW_TEXT, 0, ROW_H - 8);
    ADD(ROW_TEXT, 4, ROW_H - 8);
    ADD(ROW_TEXT, 1, ROW_H - 8);
    ADD(ROW_TEXT, 2, ROW_H - 8);
    int32_t left_end = y;
    if (two) {
        x += COLUMN_W + PAD;
        y = b.y + 8;
    } else {
        y += 8;
    }
    ADD(ROW_HEADER, 2, HEADER_H);
    for (int c = 1; c < COLUMN_COUNT; c++)          /* Name always shows */
        ADD(ROW_COLUMN, c, ROW_H - 2);
    y += 6;
    ADD(ROW_RESET, 0, LOOK_BUTTON_H + 4);
#undef ADD
    int32_t end = y > left_end ? y : left_end;
    content_h = end - b.y + 8;
    int32_t max = content_h > b.h ? content_h - b.h : 0;
    if (scroll > max)
        scroll = max;
    if (scroll < 0)
        scroll = 0;
}

static struct gfx_rect on_screen(const struct row *r)
{
    return gfx_rect_make(r->r.x, r->r.y - scroll, r->r.w, r->r.h);
}

static const char *header_text(int which)
{
    switch (which) {
    case 0:  return "Update speed";
    case 1:  return "Graphs";
    case 2:  return "Process columns";
    default: return "Diagnostics";
    }
}

static void diagnostic_text(int which, char *out, size_t size)
{
    const struct monitor *m = &app.monitor;
    switch (which) {
    case 0:
        snprintf(out, size, "Last sample took %lu.%03lu ms (%lu samples so far)",
                 (unsigned long)(m->sample_cost_us / 1000),
                 (unsigned long)(m->sample_cost_us % 1000), (unsigned long)m->samples);
        break;
    case 4: {
        /* Where that time went, part by part (in sample.c's order). */
        static const char *const names[SAMPLE_PARTS] = {
            "CPUs", "scheduler", "programs", "memory", "disks", "network", "sound",
        };
        size_t n = (size_t)snprintf(out, size, "    ");
        for (int i = 0; i < SAMPLE_PARTS && n < size; i++)
            n += (size_t)snprintf(out + n, size - n, "%s%s %lu.%lu", i ? ", " : "", names[i],
                                  (unsigned long)(m->part_cost_us[i] / 1000),
                                  (unsigned long)(m->part_cost_us[i] % 1000 / 100));
        if (n < size)
            snprintf(out + n, size - n, " ms");
        break;
    }
    case 1:
        snprintf(out, size, "Last redraw took %lu.%03lu ms",
                 (unsigned long)(app.draw_cost_us / 1000),
                 (unsigned long)(app.draw_cost_us % 1000));
        break;
    default: {
        /* Our own row in the table: what the Task Manager itself costs. */
        int64_t self = app.self_pid;
        for (size_t i = 0; i < m->row_count; i++)
            if (m->rows[i].pid == self) {
                char memory[24], cpu[16];
                format_bytes(m->rows[i].memory_bytes, memory, sizeof memory);
                format_permille(m->rows[i].cpu_permille, cpu, sizeof cpu);
                snprintf(out, size, "The Task Manager itself: %s memory, %s CPU", memory, cpu);
                return;
            }
        strlcpy(out, "", size);
        break;
    }
    }
}

/* A round radio button / a square check box, 18 px, centred on cy. */
static void draw_radio(struct gfx_surface *s, int32_t x, int32_t cy, bool on)
{
    float cx = (float)x + 9.0f, fy = (float)cy;
    gfx_fill_circle(s, cx, fy, 9.0f, on ? COLOR_ACCENT : LOOK_FIELD_BORDER);
    gfx_fill_circle(s, cx, fy, on ? 7.5f : 8.0f, on ? COLOR_ACCENT : COLOR_PANEL);
    if (on)
        gfx_fill_circle(s, cx, fy, 3.5f, gfx_rgb(0xFF, 0xFF, 0xFF));
}

static void draw_checkbox(struct gfx_surface *s, int32_t x, int32_t cy, bool on)
{
    struct gfx_rect box = gfx_rect_make(x, cy - 9, 18, 18);
    if (on) {
        gfx_fill_round_rect(s, box, 4, COLOR_ACCENT);
        look_check(s, (float)x + 9.0f, (float)cy, gfx_rgb(0xFF, 0xFF, 0xFF));
    } else {
        gfx_draw_round_rect(s, box, 4, 1, LOOK_FIELD_BORDER);
    }
}

void settings_draw(struct gfx_surface *s, const struct layout *l)
{
    build(l);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, l->body);
    gfx_fill_rect(s, l->body, COLOR_PANEL);
    char text[160];
    for (size_t i = 0; i < row_count; i++) {
        const struct row *row = &rows[i];
        struct gfx_rect r = on_screen(row);
        if (r.y + r.h < l->body.y || r.y > l->body.y + l->body.h)
            continue;
        bool hot = app.hover_setting == (int)i;
        bool focus = app.settings_focus == (int)i;
        if (focusable(row) && row->kind != ROW_RESET && row->kind != ROW_PER_CORE)
            look_hover(s, r, LOOK_RADIUS, hot ? LOOK_HOT : 0);
        int32_t cy = r.y + r.h / 2;
        struct gfx_rect label = gfx_rect_make(r.x + 36, r.y, r.w - 44, r.h);
        switch (row->kind) {
        case ROW_HEADER:
            gfx_draw_text_in(s, fonts.medium, gfx_rect_make(r.x, r.y + 8, r.w, r.h - 8),
                             header_text(row->value), GFX_ALIGN_LEFT, COLOR_TEXT);
            break;
        case ROW_SPEED:
            draw_radio(s, r.x + 8, cy, app.speed == (enum speed)row->value);
            gfx_draw_text_in(s, fonts.normal, label, speed_labels[row->value], GFX_ALIGN_LEFT,
                             COLOR_TEXT);
            break;
        case ROW_PER_CORE:
            look_card(s, r);
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 12, r.y, r.w - 70, r.h),
                             "CPU: one graph per logical processor", GFX_ALIGN_LEFT,
                             COLOR_TEXT);
            look_switch(s, r.x + r.w - 12, cy, app.cpu_per_core, hot ? LOOK_HOT : 0);
            break;
        case ROW_COLUMN: {
            bool on = (app.columns & COLUMN_BIT(row->value)) != 0;
            draw_checkbox(s, r.x + 8, cy, on);
            gfx_draw_text_in(s, fonts.normal, label, column_info[row->value].label,
                             GFX_ALIGN_LEFT, COLOR_TEXT);
            break;
        }
        case ROW_RESET: {
            struct gfx_rect b = gfx_rect_make(r.x, r.y, look_button_width("Reset columns"),
                                              LOOK_BUTTON_H);
            look_button(s, b, "Reset columns", LOOK_BUTTON_NORMAL, hot ? LOOK_HOT : 0);
            if (focus)
                look_focus_ring(s, b, LOOK_RADIUS);
            focus = false;
            break;
        }
        case ROW_TEXT:
            diagnostic_text(row->value, text, sizeof text);
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 8, r.y, r.w - 8, r.h), text,
                             GFX_ALIGN_LEFT, COLOR_TEXT_2);
            break;
        }
        if (focus && focusable(row))
            look_focus_ring(s, r, LOOK_RADIUS);
    }
    if (content_h > l->body.h)
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(l->body.x, l->body.y + l->body.h - 18,
                                                       l->body.w - 12, 18),
                         "Scroll for more", GFX_ALIGN_RIGHT, COLOR_TEXT_3);
    s->clip = saved;
}

/* Do what row i is for. */
static void activate(size_t i)
{
    if (i >= row_count)
        return;
    const struct row *row = &rows[i];
    switch (row->kind) {
    case ROW_SPEED:    app_set_speed((enum speed)row->value); break;
    case ROW_PER_CORE: app.cpu_per_core = !app.cpu_per_core; break;
    case ROW_COLUMN:   app_toggle_column((enum column)row->value); break;
    case ROW_RESET:    app_reset_columns(); break;
    case ROW_HEADER:
    case ROW_TEXT:     return;
    }
    app_invalidate(DIRTY_CONTENT);
}

bool settings_pointer(const struct layout *l, const struct input_event *e)
{
    build(l);
    bool changed = false;
    int hover = -1;
    if (gfx_rect_contains(l->body, e->x, e->y))
        for (size_t i = 0; i < row_count; i++)
            if (focusable(&rows[i]) && gfx_rect_contains(on_screen(&rows[i]), e->x, e->y))
                hover = (int)i;
    if (hover >= 0 && rows[hover].kind == ROW_RESET) {
        struct gfx_rect r = on_screen(&rows[hover]);
        if (e->x >= r.x + look_button_width("Reset columns"))
            hover = -1;
    }
    if (hover != app.hover_setting) {
        app.hover_setting = hover;
        changed = true;
    }
    if (e->wheel != 0 && gfx_rect_contains(l->body, e->x, e->y)) {
        scroll -= e->wheel * 3 * ROW_H;
        build(l);                       /* clamps it */
        changed = true;
    }
    if ((e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT) && hover >= 0) {
        app.settings_focus = hover;
        activate((size_t)hover);
        changed = true;
    }
    return changed;
}

/* The next focusable row from `from` in `direction`, or `from`. */
static int next_focus(int from, int direction)
{
    int i = from;
    for (size_t tries = 0; tries < row_count; tries++) {
        i += direction;
        if (i < 0 || (size_t)i >= row_count)
            return from;
        if (focusable(&rows[i]))
            return i;
    }
    return from;
}

bool settings_key(const struct input_event *e)
{
    struct gfx_surface *surface = app.window != NULL ? wm_window_surface(app.window) : NULL;
    if (surface == NULL)
        return false;
    struct layout l;
    layout_compute(surface, &l);
    build(&l);
    if (app.settings_focus < 0 || (size_t)app.settings_focus >= row_count ||
        !focusable(&rows[app.settings_focus]))
        app.settings_focus = next_focus(-1, 1);
    switch (e->key) {
    case KEY_UP:
        app.settings_focus = next_focus(app.settings_focus, -1);
        break;
    case KEY_DOWN:
        app.settings_focus = next_focus(app.settings_focus, 1);
        break;
    case KEY_HOME:
        app.settings_focus = next_focus(-1, 1);
        break;
    case KEY_END:
        app.settings_focus = next_focus((int)row_count, -1);
        break;
    case KEY_SPACE:
    case KEY_ENTER:
    case KEY_KP_ENTER:
        activate((size_t)app.settings_focus);
        return true;
    default:
        return false;
    }
    /* Scroll the focused row into view. */
    struct gfx_rect r = on_screen(&rows[app.settings_focus]);
    if (r.y < l.body.y)
        scroll -= l.body.y - r.y + 8;
    else if (r.y + r.h > l.body.y + l.body.h)
        scroll += r.y + r.h - (l.body.y + l.body.h) + 8;
    build(&l);
    return true;
}
