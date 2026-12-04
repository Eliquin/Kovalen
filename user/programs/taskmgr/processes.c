/*
 * processes.c - the Processes page: one row per program, sortable by any
 * column, searchable, with a selection that "End task" acts on.
 *
 *   Name        PID   Status    CPU    Memory   Threads  Handles
 *   [] desktop    1   Running   2.1%   3.4 MB         1       12
 *   [] spin       7   Running  24.9%   0.3 MB         1        0
 *
 * THE SELECTION IS A PID, NOT A ROW NUMBER
 * The table is rebuilt every second: programs start and end, and sorted by
 * CPU the rows move. If the selection were "row 5", it would silently
 * slide onto another program between your click and your Del key - and
 * you would end the wrong one. So the selection is the program's pid;
 * each refresh finds that pid's new row. If the program is gone, nothing
 * is selected (and End task is disabled) rather than something else.
 *
 * The scroll position is the first row shown, kept across refreshes and
 * only clamped when the list got shorter.
 *
 * Columns are dropped from the right end of the less important ones
 * (Handles, Threads, Status, PID) when the window is too narrow, so the
 * name, CPU and memory always fit.
 */
#include "taskmgr.h"

#define HEADER_HEIGHT  52
#define ROW_HEIGHT     28
#define FOOTER_HEIGHT  30
#define SCROLLBAR_W    10
#define CELL_PAD       10
#define NAME_MIN_WIDTH 150
#define NAME_MAX_WIDTH 340

struct column_info {
    const char *label;
    int32_t     width;              /* 0: takes what is left (the name)    */
    bool        numeric;            /* right-aligned; sorts busiest first   */
};

static const struct column_info columns[COLUMN_COUNT] = {
    [COLUMN_NAME]    = { "Name",    0,   false },
    [COLUMN_PID]     = { "PID",     64,  true  },
    [COLUMN_STATUS]  = { "Status",  150, false },
    [COLUMN_CPU]     = { "CPU",     80,  true  },
    [COLUMN_MEMORY]  = { "Memory",  100, true  },
    [COLUMN_THREADS] = { "Threads", 72,  true  },
    [COLUMN_HANDLES] = { "Handles", 72,  true  },
};

/* Which columns go first when space runs out. */
static const enum column drop_order[] = {
    COLUMN_HANDLES, COLUMN_THREADS, COLUMN_STATUS, COLUMN_PID,
};

/* Where everything is, for a given body rectangle. */
struct table {
    struct gfx_rect header, rows, footer, track;
    int32_t col_x[COLUMN_COUNT], col_w[COLUMN_COUNT];   /* col_w 0 = hidden */
    size_t  visible_rows;
    bool    scrollable;
};

static void table_compute(const struct layout *l, struct table *t)
{
    struct gfx_rect b = l->body;
    t->header = gfx_rect_make(b.x, b.y, b.w, HEADER_HEIGHT);
    t->footer = gfx_rect_make(b.x, b.y + b.h - FOOTER_HEIGHT, b.w, FOOTER_HEIGHT);
    int32_t rows_h = b.h - HEADER_HEIGHT - FOOTER_HEIGHT;
    t->rows = gfx_rect_make(b.x, b.y + HEADER_HEIGHT, b.w, rows_h > 0 ? rows_h : 0);
    t->visible_rows = t->rows.h > 0 ? (size_t)(t->rows.h / ROW_HEIGHT) : 0;
    t->scrollable = app.view_count > t->visible_rows;
    t->track = t->scrollable
             ? gfx_rect_make(t->rows.x + t->rows.w - SCROLLBAR_W - 2, t->rows.y + 2,
                             SCROLLBAR_W, t->rows.h - 4)
             : gfx_rect_make(0, 0, 0, 0);

    /* The columns: all of them if they fit, else drop the least useful. */
    int32_t available = b.w - (t->scrollable ? SCROLLBAR_W + 4 : 0);
    bool shown[COLUMN_COUNT];
    int32_t fixed = 0;
    for (int c = 0; c < COLUMN_COUNT; c++) {
        shown[c] = true;
        fixed += columns[c].width;
    }
    for (size_t i = 0; i < sizeof drop_order / sizeof drop_order[0]; i++) {
        if (available - fixed >= NAME_MIN_WIDTH)
            break;
        shown[drop_order[i]] = false;
        fixed -= columns[drop_order[i]].width;
    }
    /* The name takes what is left, up to NAME_MAX_WIDTH; beyond that the
     * other columns share the extra in proportion to their widths, so a
     * wide window gets a balanced table instead of a vast name column. */
    int32_t name_w = available - fixed > 60 ? available - fixed : 60;
    int32_t extra = 0;
    if (name_w > NAME_MAX_WIDTH) {
        extra = name_w - NAME_MAX_WIDTH;
        name_w = NAME_MAX_WIDTH;
    }
    int32_t x = b.x, given = 0;
    for (int c = 0; c < COLUMN_COUNT; c++) {
        int32_t w = 0;
        if (shown[c] && c == COLUMN_NAME) {
            w = name_w;
        } else if (shown[c]) {
            int32_t share = fixed > 0 ? (int32_t)((int64_t)extra * columns[c].width / fixed) : 0;
            w = columns[c].width + share;
            given += share;
        }
        t->col_x[c] = x;
        t->col_w[c] = w;
        x += w;
    }
    /* Rounding leftovers go to the last shown column: the table always
     * ends exactly at the right edge. */
    for (int c = COLUMN_COUNT - 1; c >= 0; c--)
        if (t->col_w[c] > 0) {
            t->col_w[c] += extra - given;
            break;
        }
}

/* The size of the table the last time it was laid out: keyboard paging
 * and refreshes need it between draws. */
static size_t last_visible_rows = 10;

/* ---------------------------------------------------------------- view -- */

/* The position of the selected pid in the view, or -1. */
static long selected_index(void)
{
    if (app.selected_pid == 0)
        return -1;
    const struct monitor *m = &app.monitor;
    for (size_t i = 0; i < app.view_count; i++)
        if (m->rows[app.view[i]].pid == app.selected_pid)
            return (long)i;
    return -1;
}

const struct proc_row *processes_selected(void)
{
    long i = selected_index();
    return i < 0 ? NULL : &app.monitor.rows[app.view[i]];
}

static void clamp_scroll(void)
{
    size_t max = app.view_count > last_visible_rows ? app.view_count - last_visible_rows : 0;
    if (app.scroll > max)
        app.scroll = max;
}

/* Scroll just enough to show row i. */
static void ensure_visible(size_t i)
{
    if (i < app.scroll)
        app.scroll = i;
    else if (last_visible_rows > 0 && i >= app.scroll + last_visible_rows)
        app.scroll = i - last_visible_rows + 1;
    clamp_scroll();
}

void processes_refresh_view(void)
{
    const struct monitor *m = &app.monitor;
    app.view_count = build_view(m->rows, m->row_count, app.filter, app.sort_key,
                                app.sort_descending, app.view);
    /* The selected program may have gone (or been filtered out): then
     * nothing is selected - never a neighbour in its place. */
    if (selected_index() < 0)
        app.selected_pid = 0;
    if (app.hover_row >= (int)app.view_count)
        app.hover_row = -1;
    clamp_scroll();
}

void processes_header_totals(char *cpu, size_t cpu_size, char *memory, size_t memory_size)
{
    const struct monitor *m = &app.monitor;
    snprintf(cpu, cpu_size, "%u%%", (m->total_permille + 5) / 10);
    snprintf(memory, memory_size, "%u%%", (m->memory_permille + 5) / 10);
}

/* ------------------------------------------------------------- drawing -- */

static void draw_header(struct gfx_surface *s, const struct table *t)
{
    gfx_fill_rect(s, t->header, COLOR_PANEL);
    char totals[2][16];
    processes_header_totals(totals[0], sizeof totals[0], totals[1], sizeof totals[1]);
    for (int c = 0; c < COLUMN_COUNT; c++) {
        if (t->col_w[c] == 0)
            continue;
        struct gfx_rect cell = gfx_rect_make(t->col_x[c], t->header.y, t->col_w[c],
                                             t->header.h);
        if (app.hover_column == c)
            gfx_fill_round_rect(s, gfx_rect_make(cell.x + 2, cell.y + 3, cell.w - 4, cell.h - 7),
                                6, COLOR_HOVER);
        struct gfx_rect text = gfx_rect_inset(cell, -CELL_PAD);
        enum gfx_align align = columns[c].numeric ? GFX_ALIGN_RIGHT : GFX_ALIGN_LEFT;
        /* CPU and Memory show the machine's total above the label, as in
         * Windows: "23%" over "CPU".  Top to bottom the cell holds the
         * sort chevron (y+4), the total (y+11..33) and the label
         * (y+32..48), so the chevron never touches the total's digits. */
        if (c == COLUMN_CPU || c == COLUMN_MEMORY) {
            gfx_draw_text_in(s, fonts.medium, gfx_rect_make(text.x, cell.y + 11, text.w, 22),
                             totals[c == COLUMN_CPU ? 0 : 1], align, COLOR_TEXT);
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(text.x, cell.y + 32, text.w, 16),
                             columns[c].label, align, COLOR_TEXT_2);
        } else {
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(text.x, cell.y + 32, text.w, 16),
                             columns[c].label, align, COLOR_TEXT_2);
        }
        if (app.sort_key == (enum column)c)
            icon_chevron(s, cell.x + cell.w / 2, cell.y + 4, !app.sort_descending,
                         COLOR_TEXT_2);
        if (c > 0)
            gfx_draw_vline(s, cell.x, cell.y + 6, cell.h - 12, COLOR_STROKE);
    }
    gfx_draw_hline(s, t->header.x, t->header.y + t->header.h - 1, t->header.w, COLOR_STROKE);
}

static void draw_row(struct gfx_surface *s, const struct table *t, size_t view_index,
                     int32_t y)
{
    const struct monitor *m = &app.monitor;
    const struct proc_row *row = &m->rows[app.view[view_index]];
    int32_t right = t->col_x[COLUMN_COUNT - 1] + t->col_w[COLUMN_COUNT - 1];
    struct gfx_rect full = gfx_rect_make(t->rows.x, y, right - t->rows.x, ROW_HEIGHT);
    bool selected = row->pid == app.selected_pid;

    /* The heat tint of the busy cells first (small rounded chips); the
     * selection and hover pills go over it, so a selected hot row still
     * shows a trace of its warmth. */
    if (t->col_w[COLUMN_CPU] > 0) {
        uint32_t heat = row->finished ? 0 : row->cpu_permille * 3 / 2;
        if (heat_color(heat) != 0)
            gfx_fill_round_rect(s, gfx_rect_make(t->col_x[COLUMN_CPU] + 2, y + 2,
                                                 t->col_w[COLUMN_CPU] - 4, ROW_HEIGHT - 4),
                                5, heat_color(heat));
    }
    if (t->col_w[COLUMN_MEMORY] > 0) {
        /* A program holding a quarter of the RAM is "hot". */
        uint64_t total = m->system.ram_managed;
        uint32_t share = total > 0 ? (uint32_t)(row->memory_bytes * PERMILLE_MAX / total) : 0;
        if (heat_color(share * 4) != 0)
            gfx_fill_round_rect(s, gfx_rect_make(t->col_x[COLUMN_MEMORY] + 2, y + 2,
                                                 t->col_w[COLUMN_MEMORY] - 4, ROW_HEIGHT - 4),
                                5, heat_color(share * 4));
    }
    /* Selection and hover are rounded "pills", as on the panel. */
    struct gfx_rect pill = gfx_rect_make(full.x + 2, y + 1, full.w - 4, ROW_HEIGHT - 2);
    if (selected)
        gfx_fill_round_rect(s, pill, 6, COLOR_SELECTED);
    else if ((int)view_index == app.hover_row)
        gfx_fill_round_rect(s, pill, 6, COLOR_HOVER);

    uint32_t color = row->finished ? COLOR_TEXT_DISABLED : COLOR_TEXT;
    char text[96];
    for (int c = 0; c < COLUMN_COUNT; c++) {
        if (t->col_w[c] == 0)
            continue;
        struct gfx_rect cell = gfx_rect_inset(gfx_rect_make(t->col_x[c], y, t->col_w[c],
                                                            ROW_HEIGHT), -CELL_PAD);
        cell.y = y;
        cell.h = ROW_HEIGHT;
        switch ((enum column)c) {
        case COLUMN_NAME:
            icon_app(s, cell.x + 4, y + (ROW_HEIGHT - 16) / 2, 16,
                     (row->flags & PROCESS_ENTRY_SYSTEM) != 0);
            cell.x += 30;
            cell.w -= 30;
            gfx_draw_text_in(s, fonts.normal, cell, row->name, GFX_ALIGN_LEFT, color);
            continue;
        case COLUMN_PID:     snprintf(text, sizeof text, "%ld", (long)row->pid); break;
        case COLUMN_STATUS:  format_status(row, text, sizeof text); break;
        case COLUMN_CPU:     format_permille(row->cpu_permille, text, sizeof text); break;
        case COLUMN_MEMORY:  format_bytes(row->memory_bytes, text, sizeof text); break;
        case COLUMN_THREADS: snprintf(text, sizeof text, "%u", row->threads); break;
        case COLUMN_HANDLES: snprintf(text, sizeof text, "%u", row->handles); break;
        case COLUMN_COUNT:   continue;
        }
        gfx_draw_text_in(s, fonts.normal, cell, text,
                         columns[c].numeric ? GFX_ALIGN_RIGHT : GFX_ALIGN_LEFT,
                         c == COLUMN_STATUS && !row->finished ? COLOR_TEXT_2 : color);
    }
}

/* The scroll bar's thumb for the current scroll position. */
static struct gfx_rect thumb_rect(const struct table *t)
{
    if (!t->scrollable || app.view_count == 0)
        return gfx_rect_make(0, 0, 0, 0);
    int32_t h = (int32_t)((int64_t)t->track.h * (int64_t)t->visible_rows /
                          (int64_t)app.view_count);
    if (h < 24)
        h = 24;
    if (h > t->track.h)
        h = t->track.h;
    size_t max = app.view_count - t->visible_rows;
    int32_t y = t->track.y + (max > 0 ? (int32_t)((int64_t)(t->track.h - h) *
                                                  (int64_t)app.scroll / (int64_t)max) : 0);
    return gfx_rect_make(t->track.x, y, t->track.w, h);
}

static void draw_footer(struct gfx_surface *s, const struct table *t)
{
    const struct monitor *m = &app.monitor;
    gfx_draw_hline(s, t->footer.x, t->footer.y, t->footer.w, COLOR_STROKE);
    char text[200];
    size_t n = (size_t)snprintf(text, sizeof text, "%u running, %zu listed, %u thread%s",
                                m->running, m->row_count, m->threads,
                                m->threads == 1 ? "" : "s");
    if (app.filter[0] != '\0' && n < sizeof text)
        n += snprintf(text + n, sizeof text - n, "  \xC2\xB7  %zu shown", app.view_count);
    if (m->list_full && n < sizeof text)
        snprintf(text + n, sizeof text - n, "  \xC2\xB7  the list holds at most %d programs",
                 PROCESS_LIST_MAX);
    struct gfx_rect r = gfx_rect_make(t->footer.x + CELL_PAD, t->footer.y + 1,
                                      t->footer.w - 2 * CELL_PAD, t->footer.h - 1);
    if (m->list_error != 0) {
        char error[160];
        snprintf(error, sizeof error, "The process list could not be read (%s); "
                 "showing the last one.", error_name(-m->list_error));
        gfx_draw_text_in(s, fonts.normal, r, error, GFX_ALIGN_LEFT, COLOR_DANGER);
    } else {
        gfx_draw_text_in(s, fonts.normal, r, text, GFX_ALIGN_LEFT, COLOR_TEXT_2);
    }
}

void processes_draw(struct gfx_surface *s, const struct layout *l)
{
    struct table t;
    table_compute(l, &t);
    last_visible_rows = t.visible_rows > 0 ? t.visible_rows : 1;
    clamp_scroll();

    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, l->body);
    gfx_fill_rect(s, l->body, COLOR_PANEL);
    draw_header(s, &t);

    s->clip = gfx_rect_intersect(saved, t.rows);
    if (app.view_count == 0) {
        char text[96];
        if (app.filter[0] != '\0')
            snprintf(text, sizeof text, "No results for \xE2\x80\x9C%s\xE2\x80\x9D", app.filter);
        else
            snprintf(text, sizeof text, "No programs to show");
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(t.rows.x, t.rows.y + 24, t.rows.w, 24),
                         text, GFX_ALIGN_CENTER, COLOR_TEXT_2);
    }
    /* One row more than fits whole: the last one shows partly. */
    for (size_t i = 0; app.scroll + i < app.view_count && i <= t.visible_rows; i++)
        draw_row(s, &t, app.scroll + i, t.rows.y + (int32_t)i * ROW_HEIGHT);
    if (t.scrollable) {
        /* The shared look's slim pill (look_scrollbar_draw's colours). */
        struct gfx_rect thumb = gfx_rect_inset(thumb_rect(&t), -2);
        gfx_fill_round_rect(s, t.track, SCROLLBAR_W / 2, gfx_rgba(0xFF, 0xFF, 0xFF, 0x0C));
        gfx_fill_round_rect(s, thumb, thumb.w / 2,
                            app.dragging_thumb ? gfx_rgba(0xFF, 0xFF, 0xFF, 0xB0)
                                               : gfx_rgba(0xFF, 0xFF, 0xFF, 0x60));
    }
    s->clip = gfx_rect_intersect(saved, l->body);
    draw_footer(s, &t);
    s->clip = saved;
}

/* --------------------------------------------------------------- input -- */

static void select_index(size_t i)
{
    if (app.view_count == 0)
        return;
    if (i >= app.view_count)
        i = app.view_count - 1;
    app.selected_pid = app.monitor.rows[app.view[i]].pid;
    ensure_visible(i);
}

static void set_sort(enum column c)
{
    if (app.sort_key == c) {
        app.sort_descending = !app.sort_descending;     /* again: reverse */
    } else {
        app.sort_key = c;
        /* Numbers start with the biggest (who uses the most?), text A-Z. */
        app.sort_descending = columns[c].numeric && c != COLUMN_PID;
    }
    processes_refresh_view();
    long i = selected_index();
    if (i >= 0)
        ensure_visible((size_t)i);
}

/* Scroll so the thumb's top is at pointer y - grab. */
static void drag_thumb_to(const struct table *t, int32_t pointer_y)
{
    struct gfx_rect thumb = thumb_rect(t);
    int32_t room = t->track.h - thumb.h;
    size_t max = app.view_count > t->visible_rows ? app.view_count - t->visible_rows : 0;
    if (room <= 0 || max == 0)
        return;
    int64_t top = pointer_y - app.drag_grab - t->track.y;
    if (top < 0)
        top = 0;
    if (top > room)
        top = room;
    app.scroll = (size_t)((top * (int64_t)max + room / 2) / room);
}

bool processes_pointer(const struct layout *l, const struct input_event *e)
{
    struct table t;
    table_compute(l, &t);
    bool changed = false;
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);

    if (app.dragging_thumb) {
        if (!(e->buttons & BUTTON_LEFT))
            app.dragging_thumb = false;
        else
            drag_thumb_to(&t, e->y);
        return true;
    }

    /* Hover: which header, which row. */
    int column = -1, row = -1;
    if (gfx_rect_contains(t.header, e->x, e->y)) {
        for (int c = 0; c < COLUMN_COUNT; c++)
            if (t.col_w[c] > 0 && e->x >= t.col_x[c] && e->x < t.col_x[c] + t.col_w[c])
                column = c;
    } else if (gfx_rect_contains(t.rows, e->x, e->y) &&
               !(t.scrollable && e->x >= t.track.x - 2)) {
        size_t i = app.scroll + (size_t)((e->y - t.rows.y) / ROW_HEIGHT);
        if (i < app.view_count)
            row = (int)i;
    }
    if (column != app.hover_column || row != app.hover_row) {
        app.hover_column = column;
        app.hover_row = row;
        changed = true;
    }

    if (e->wheel != 0 && gfx_rect_contains(l->body, e->x, e->y)) {
        size_t step = 3;
        if (e->wheel > 0)
            app.scroll = app.scroll > step * (size_t)e->wheel ? app.scroll - step * (size_t)e->wheel : 0;
        else
            app.scroll += step * (size_t)(-e->wheel);
        clamp_scroll();
        changed = true;
    }

    if (pressed) {
        if (column >= 0) {
            set_sort((enum column)column);
            changed = true;
        } else if (row >= 0) {
            app.selected_pid = app.monitor.rows[app.view[row]].pid;
            changed = true;
        } else if (t.scrollable && gfx_rect_contains(gfx_rect_inset(t.track, 2), e->x, e->y)) {
            struct gfx_rect thumb = thumb_rect(&t);
            if (gfx_rect_contains(gfx_rect_inset(thumb, 2), e->x, e->y)) {
                app.dragging_thumb = true;
                app.drag_grab = e->y - thumb.y;
            } else {
                /* The track above or below the thumb: a page at a time. */
                size_t page = t.visible_rows > 1 ? t.visible_rows - 1 : 1;
                if (e->y < thumb.y)
                    app.scroll = app.scroll > page ? app.scroll - page : 0;
                else
                    app.scroll += page;
                clamp_scroll();
            }
            changed = true;
        }
    }
    return changed;
}

bool processes_key(const struct layout *l, const struct input_event *e)
{
    (void)l;
    long i = selected_index();
    size_t page = last_visible_rows > 1 ? last_visible_rows - 1 : 1;
    switch (e->key) {
    case KEY_UP:
        select_index(i <= 0 ? 0 : (size_t)i - 1);
        return true;
    case KEY_DOWN:
        select_index(i < 0 ? 0 : (size_t)i + 1);
        return true;
    case KEY_PAGE_UP:
        select_index(i < 0 ? 0 : (size_t)i > page ? (size_t)i - page : 0);
        return true;
    case KEY_PAGE_DOWN:
        select_index(i < 0 ? page : (size_t)i + page);
        return true;
    case KEY_HOME:
        select_index(0);
        return true;
    case KEY_END:
        if (app.view_count > 0)
            select_index(app.view_count - 1);
        return true;
    case KEY_DELETE:
        app_confirm_end();              /* it checks there is something to end */
        return true;
    default:
        return false;
    }
}
