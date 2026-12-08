/*
 * processes.c - the Processes page: one row per program, with the columns
 * the user chose, sortable by any of them, searchable, with a selection
 * the End task button, the Del key and the context menu act on.
 *
 *   Name           PID  Status    User   CPU    Memory  Threads  Handles
 *   [] desktop       1  Running   root   2.1%   3.4 MB        1       12
 *   [] spin          7  Running   root  24.9%   0.3 MB        1        0
 *
 * THE COLUMNS
 * Fourteen are available (model.c's column_info: PID, status, user, CPU,
 * CPU time, memory, threads, handles, parent, start time, file, command
 * line, priority); a right-click on the headings (or the Menu key with nothing
 * selected) opens a menu of check marks to choose, as in Windows, and the
 * Settings page has the same list. model.c's columns_layout() decides
 * the widths: when the window is narrow, the least important chosen
 * columns are left out of the layout - never squeezed into "..." - and
 * come back when it widens.
 *
 * GROUPS
 * As Windows' "Apps / Background processes / Windows processes": your
 * own programs first, then "Kovalen processes" - process 1, the services,
 * root's, the service accounts', the login screen's, and the kernel's own
 * line (its threads, the processor time no program accounts for) - then
 * other people's, if any run (model.c, process_group). Each group has a
 * header that folds it (click it, or Left/Right/Enter on it); sorting
 * works within each group. The grouping can be switched off (the column
 * menu, the Settings page): then it is one plain list as before.
 *
 * THE SELECTION IS A PID, NOT A ROW NUMBER
 * The table is rebuilt at every sample: programs start and end, and sorted
 * by CPU the rows move. If the selection were "row 5", it would silently
 * slide onto another program between your click and your Del key - and
 * you would end the wrong one. So the selection is the program's pid;
 * each refresh finds that pid's new row. If the program is gone, nothing
 * is selected (and End task is disabled) rather than something else.
 *
 * The scroll position is the first row shown, kept across refreshes and
 * only clamped when the list got shorter. Only the rows on screen are
 * drawn (plus one partly shown), so a hundred programs cost no more to
 * draw than twenty.
 *
 * KEYS (with the table focused, i.e. the search box not)
 *   Up/Down, PgUp/PgDn, Home/End   select
 *   Del / Shift+Del                End task / End process tree
 *   Enter, Alt+Enter               Properties
 *   Ctrl+C                         copy the program's details
 *   Ctrl+Left/Right                sort by the previous/next column
 *   Ctrl+Up/Down                   sort ascending/descending
 *   Menu, Shift+F10                the context menu (main.c)
 */
#include "taskmgr.h"

#define HEADER_HEIGHT  52
#define ROW_HEIGHT     28
#define FOOTER_HEIGHT  30
#define SCROLLBAR_W    10
#define CELL_PAD       10
#define DOUBLE_CLICK_MS 450

/* Where everything is, for a given body rectangle. */
struct table {
    struct gfx_rect header, rows, footer, track;
    int32_t col_x[COLUMN_COUNT], col_w[COLUMN_COUNT];   /* col_w 0 = not shown */
    int32_t right;                                      /* end of the last one */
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
    int32_t available = b.w - (t->scrollable ? SCROLLBAR_W + 4 : 0);
    columns_layout(app.columns, available, t->col_w);
    int32_t x = b.x;
    for (int c = 0; c < COLUMN_COUNT; c++) {
        t->col_x[c] = x;
        x += t->col_w[c];
    }
    t->right = x;
}

/* The size of the table the last time it was laid out: keyboard paging
 * and refreshes need it between draws. */
static size_t last_visible_rows = 10;

/* ---------------------------------------------------------------- view -- */

/* The row of view item i, or NULL for a header or the kernel's line. */
static const struct proc_row *row_at(size_t i)
{
    return i < app.view_count && VIEW_IS_ROW(app.view[i]) ? &app.monitor.rows[app.view[i]]
                                                          : NULL;
}

/* The position of the selected pid (or the focused header) in the view,
 * or -1. */
static long selected_index(void)
{
    if (app.selected_pid == 0) {
        if (app.focus_header < 0)
            return -1;
        for (size_t i = 0; i < app.view_count; i++)
            if (app.view[i] == VIEW_HEADER(app.focus_header))
                return (long)i;
        return -1;
    }
    for (size_t i = 0; i < app.view_count; i++) {
        const struct proc_row *r = row_at(i);
        if (r != NULL && r->pid == app.selected_pid)
            return (long)i;
    }
    return -1;
}

const struct proc_row *processes_selected(void)
{
    long i = selected_index();
    return i < 0 ? NULL : row_at((size_t)i);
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
    kernel_line_compute(m->rows, m->row_count, m->total_permille, m->sched.threads,
                        m->kthreads_known ? (long)m->kthread_count : -1,
                        m->have_memory_stats ? &m->memory : NULL, &app.kernel);
    if (app.grouped)
        app.view_count = build_grouped_view(m->rows, m->row_count, app.filter, app.sort_key,
                                            app.sort_descending, app.our_uid, app.collapsed,
                                            m->sched.threads > 0,
                                            m->kthreads_known ? m->kthreads : NULL,
                                            m->kthread_count, app.view, NULL);
    else
        app.view_count = build_view(m->rows, m->row_count, app.filter, app.sort_key,
                                    app.sort_descending, app.view);
    /* The selected program may have gone (or been filtered out, or its
     * group folded): then nothing is selected - never a neighbour in its
     * place. */
    if (selected_index() < 0) {
        app.selected_pid = 0;
        app.focus_header = -1;
    }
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

/* ---------------------------------------------------------- cell text -- */

/*
 * "Started" is a clock time: now minus the program's age. The clock
 * (unix_time) is a system call, so a redraw asks it once and every row
 * uses that answer (clock_now).
 */
struct clock_now {
    int64_t  unix_seconds;
    uint64_t uptime;
};

static void clock_read(struct clock_now *c)
{
    c->uptime = uptime_ms();
    c->unix_seconds = 0;
    unix_time(&c->unix_seconds);
}

static void cell_text(const struct proc_row *row, enum column c, const struct clock_now *now,
                      char *out, size_t size)
{
    out[0] = '\0';
    switch (c) {
    case COLUMN_NAME:     strlcpy(out, row->name, size); break;
    case COLUMN_PID:      snprintf(out, size, "%ld", (long)row->pid); break;
    case COLUMN_STATUS:   format_status(row, out, size); break;
    case COLUMN_USER:
        if (row->user != NULL && row->user[0] != '\0')
            strlcpy(out, row->user, size);
        else
            snprintf(out, size, "uid %u", row->uid);
        break;
    case COLUMN_CPU:      format_permille(row->cpu_permille, out, size); break;
    case COLUMN_CPU_TIME: format_cpu_time(row->cpu_time_ms, out, size); break;
    case COLUMN_MEMORY:   format_bytes(row->memory_bytes, out, size); break;
    case COLUMN_THREADS:  snprintf(out, size, "%u", row->threads); break;
    case COLUMN_PRIORITY:
        strlcpy(out, row->finished ? "" : priority_name(PROCESS_ENTRY_PRIORITY(row->flags)),
                size);
        break;
    case COLUMN_HANDLES:  snprintf(out, size, "%u", row->handles); break;
    case COLUMN_PARENT:
        if (row->parent_pid > 0)
            snprintf(out, size, "%ld", (long)row->parent_pid);
        else
            strlcpy(out, "-", size);
        break;
    case COLUMN_STARTED: {
        uint64_t age_s = now->uptime > row->start_ms ? (now->uptime - row->start_ms) / 1000 : 0;
        if (now->unix_seconds > 0)
            format_clock(now->unix_seconds - (int64_t)age_s, out, size);
        else
            format_uptime(row->start_ms, out, size);  /* no clock: since boot */
        break;
    }
    case COLUMN_PATH:
        strlcpy(out, row->extra != NULL ? row->extra->path : "", size);
        break;
    case COLUMN_COMMAND:
        strlcpy(out, row->extra != NULL ? row->extra->command_line : "", size);
        break;
    case COLUMN_COUNT:
        break;
    }
}

void processes_cell_text(const struct proc_row *row, enum column c, char *out, size_t size)
{
    struct clock_now now;
    clock_read(&now);
    cell_text(row, c, &now, out, size);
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
        enum gfx_align align = column_info[c].numeric ? GFX_ALIGN_RIGHT : GFX_ALIGN_LEFT;
        /* CPU and Memory show the machine's total above the label, as in
         * Windows: "23%" over "CPU". Top to bottom the cell holds the sort
         * chevron (y+4), the total (y+11..33) and the label (y+32..48),
         * so the chevron never touches the total's digits. */
        if (c == COLUMN_CPU || c == COLUMN_MEMORY)
            gfx_draw_text_in(s, fonts.medium, gfx_rect_make(text.x, cell.y + 11, text.w, 22),
                             totals[c == COLUMN_CPU ? 0 : 1], align, COLOR_TEXT);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(text.x, cell.y + 32, text.w, 16),
                         column_info[c].label, align, COLOR_TEXT_2);
        if (app.sort_key == (enum column)c)
            icon_chevron(s, cell.x + cell.w / 2, cell.y + 4, !app.sort_descending,
                         COLOR_TEXT_2);
        if (c > 0)
            gfx_draw_vline(s, cell.x, cell.y + 6, cell.h - 12, COLOR_STROKE);
    }
    gfx_draw_hline(s, t->header.x, t->header.y + t->header.h - 1, t->header.w, COLOR_STROKE);
}

/* A see-through "heat" chip behind a busy cell. */
static void heat_chip(struct gfx_surface *s, const struct table *t, enum column c, int32_t y,
                      uint32_t permille)
{
    uint32_t color = heat_color(permille);
    if (t->col_w[c] == 0 || color == 0)
        return;
    gfx_fill_round_rect(s, gfx_rect_make(t->col_x[c] + 2, y + 2, t->col_w[c] - 4,
                                         ROW_HEIGHT - 4), 5, color);
}

/* A group's header: a chevron, its title and count, and its share of
 * the CPU and the memory in those columns. */
static void draw_group_header(struct gfx_surface *s, const struct table *t, size_t view_index,
                              int32_t y)
{
    const struct monitor *m = &app.monitor;
    enum proc_group g = VIEW_GROUP(app.view[view_index]);
    bool folded = (app.collapsed & (1u << g)) != 0;
    struct gfx_rect pill = gfx_rect_make(t->rows.x + 2, y + 1, t->right - t->rows.x - 4,
                                         ROW_HEIGHT - 2);
    if (app.selected_pid == 0 && app.focus_header == (int)g)
        gfx_fill_round_rect(s, pill, 6, COLOR_SELECTED);
    else if ((int)view_index == app.hover_row)
        gfx_fill_round_rect(s, pill, 6, COLOR_HOVER);
    look_chevron(s, (float)(t->rows.x + 16), (float)y + ROW_HEIGHT / 2.0f, folded ? 3 : 1,
                 COLOR_TEXT_2);
    size_t members = 0;
    uint32_t cpu = 0;
    uint64_t memory = 0;
    for (size_t i = 0; i < m->row_count; i++) {
        const struct proc_row *r = &m->rows[i];
        if (process_group(r, app.our_uid) != g || !row_matches(r, app.filter))
            continue;
        members++;
        if (!r->finished)
            cpu += r->cpu_permille;
        memory += r->memory_bytes;
    }
    if (g == GROUP_SYSTEM && m->sched.threads > 0) {
        cpu += app.kernel.cpu_permille;
        memory += app.kernel.memory_bytes;
    }
    char text[96];
    snprintf(text, sizeof text, "%s (%zu)", group_title(g), members);
    gfx_draw_text_in(s, fonts.bold, gfx_rect_make(t->rows.x + 32, y, t->col_w[COLUMN_NAME] +
                                                  t->col_w[COLUMN_PID], ROW_HEIGHT),
                     text, GFX_ALIGN_LEFT, COLOR_TEXT);
    if (t->col_w[COLUMN_CPU] > 0) {
        format_permille(cpu > PERMILLE_MAX ? PERMILLE_MAX : cpu, text, sizeof text);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(t->col_x[COLUMN_CPU] + CELL_PAD, y,
                                                        t->col_w[COLUMN_CPU] - 2 * CELL_PAD,
                                                        ROW_HEIGHT),
                         text, GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    }
    if (t->col_w[COLUMN_MEMORY] > 0) {
        format_bytes(memory, text, sizeof text);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(t->col_x[COLUMN_MEMORY] + CELL_PAD, y,
                                                        t->col_w[COLUMN_MEMORY] - 2 * CELL_PAD,
                                                        ROW_HEIGHT),
                         text, GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    }
}

/* The kernel's own line: not a program (no pid, nothing to end). */
static void draw_kernel_line(struct gfx_surface *s, const struct table *t, int32_t y)
{
    char text[64];
    for (int c = 0; c < COLUMN_COUNT; c++) {
        if (t->col_w[c] == 0)
            continue;
        struct gfx_rect cell = gfx_rect_make(t->col_x[c] + CELL_PAD, y,
                                             t->col_w[c] - 2 * CELL_PAD, ROW_HEIGHT);
        text[0] = '\0';
        switch ((enum column)c) {
        case COLUMN_NAME:
            icon_app(s, cell.x + 4 + 16, y + (ROW_HEIGHT - 16) / 2, 16, true);
            cell.x += 46;
            cell.w -= 46;
            strlcpy(text, "Kernel", sizeof text);
            break;
        case COLUMN_STATUS:  strlcpy(text, "Running", sizeof text); break;
        case COLUMN_USER:    strlcpy(text, "root", sizeof text); break;
        case COLUMN_CPU:     format_permille(app.kernel.cpu_permille, text, sizeof text); break;
        case COLUMN_MEMORY:  format_bytes(app.kernel.memory_bytes, text, sizeof text); break;
        case COLUMN_THREADS: snprintf(text, sizeof text, "%u", app.kernel.threads); break;
        case COLUMN_PID:     strlcpy(text, "-", sizeof text); break;
        default: break;
        }
        bool quiet = c == COLUMN_STATUS || c == COLUMN_USER;
        gfx_draw_text_in(s, fonts.normal, cell, text,
                         column_info[c].numeric ? GFX_ALIGN_RIGHT : GFX_ALIGN_LEFT,
                         quiet ? COLOR_TEXT_2 : COLOR_TEXT);
    }
}

/* One of the kernel's threads (K145), indented under the kernel's line:
 * its name, state and CPU; nothing to end or select. */
static void draw_kthread_row(struct gfx_surface *s, const struct table *t,
                             const struct kthread_row *k, int32_t y)
{
    if (k->state == KERNEL_THREAD_RUNNING || k->cpu_permille > 0)
        heat_chip(s, t, COLUMN_CPU, y, k->cpu_permille * 3 / 2);
    char text[64];
    for (int c = 0; c < COLUMN_COUNT; c++) {
        if (t->col_w[c] == 0)
            continue;
        struct gfx_rect cell = gfx_rect_make(t->col_x[c] + CELL_PAD, y,
                                             t->col_w[c] - 2 * CELL_PAD, ROW_HEIGHT);
        text[0] = '\0';
        switch ((enum column)c) {
        case COLUMN_NAME:
            cell.x += 66;               /* under the kernel's name */
            cell.w -= 66;
            strlcpy(text, k->name, sizeof text);
            break;
        case COLUMN_STATUS:   strlcpy(text, kthread_state_text(k), sizeof text); break;
        case COLUMN_USER:     strlcpy(text, "root", sizeof text); break;
        case COLUMN_CPU:      format_permille(k->cpu_permille, text, sizeof text); break;
        case COLUMN_CPU_TIME: format_cpu_time(k->cpu_ns / 1000000, text, sizeof text); break;
        case COLUMN_THREADS:  strlcpy(text, "1", sizeof text); break;
        case COLUMN_PID:      strlcpy(text, "-", sizeof text); break;
        default: break;
        }
        bool quiet = c != COLUMN_NAME && c != COLUMN_CPU;
        gfx_draw_text_in(s, fonts.normal, cell, text,
                         column_info[c].numeric ? GFX_ALIGN_RIGHT : GFX_ALIGN_LEFT,
                         quiet ? COLOR_TEXT_3 : COLOR_TEXT_2);
    }
}

static void draw_row(struct gfx_surface *s, const struct table *t, size_t view_index,
                     int32_t y, const struct clock_now *now)
{
    const struct monitor *m = &app.monitor;
    if (VIEW_IS_HEADER(app.view[view_index])) {
        draw_group_header(s, t, view_index, y);
        return;
    }
    if (VIEW_IS_KTHREAD(app.view[view_index])) {
        size_t k = VIEW_KTHREAD_INDEX(app.view[view_index]);
        if ((int)view_index == app.hover_row)
            gfx_fill_round_rect(s, gfx_rect_make(t->rows.x + 2, y + 1, t->right - t->rows.x - 4,
                                                 ROW_HEIGHT - 2), 6, COLOR_HOVER);
        if (k < m->kthread_count)
            draw_kthread_row(s, t, &m->kthreads[k], y);
        return;
    }
    if (app.view[view_index] == VIEW_KERNEL) {
        if ((int)view_index == app.hover_row)
            gfx_fill_round_rect(s, gfx_rect_make(t->rows.x + 2, y + 1, t->right - t->rows.x - 4,
                                                 ROW_HEIGHT - 2), 6, COLOR_HOVER);
        draw_kernel_line(s, t, y);
        return;
    }
    const struct proc_row *row = &m->rows[app.view[view_index]];
    bool selected = row->pid == app.selected_pid;

    /* The heat tint of the busy cells first; the selection and hover
     * pills go over it, so a selected hot row still shows its warmth. */
    if (!row->finished)
        heat_chip(s, t, COLUMN_CPU, y, row->cpu_permille * 3 / 2);
    /* A program holding a quarter of the RAM is "hot". */
    uint64_t total = m->system.ram_managed;
    uint32_t share = total > 0 ? (uint32_t)(row->memory_bytes * PERMILLE_MAX / total) : 0;
    heat_chip(s, t, COLUMN_MEMORY, y, share * 4);

    struct gfx_rect pill = gfx_rect_make(t->rows.x + 2, y + 1, t->right - t->rows.x - 4,
                                         ROW_HEIGHT - 2);
    if (selected)
        gfx_fill_round_rect(s, pill, 6, COLOR_SELECTED);
    else if ((int)view_index == app.hover_row)
        gfx_fill_round_rect(s, pill, 6, COLOR_HOVER);

    uint32_t color = row->finished ? COLOR_TEXT_DISABLED : COLOR_TEXT;
    char text[PROCESS_DETAIL_TEXT_MAX];
    for (int c = 0; c < COLUMN_COUNT; c++) {
        if (t->col_w[c] == 0)
            continue;
        struct gfx_rect cell = gfx_rect_make(t->col_x[c] + CELL_PAD, y,
                                             t->col_w[c] - 2 * CELL_PAD, ROW_HEIGHT);
        if (c == COLUMN_NAME) {
            /* In groups, the rows sit under their header's title. */
            int32_t indent = app.grouped ? 16 : 0;
            icon_app(s, cell.x + 4 + indent, y + (ROW_HEIGHT - 16) / 2, 16,
                     (row->flags & PROCESS_ENTRY_SYSTEM) != 0);
            cell.x += 30 + indent;
            cell.w -= 30 + indent;
        }
        cell_text(row, (enum column)c, now, text, sizeof text);
        bool quiet = !row->finished && (c == COLUMN_STATUS || c == COLUMN_PATH ||
                                        c == COLUMN_COMMAND || c == COLUMN_USER);
        gfx_draw_text_in(s, fonts.normal, cell, text,
                         column_info[c].numeric ? GFX_ALIGN_RIGHT : GFX_ALIGN_LEFT,
                         quiet ? COLOR_TEXT_2 : color);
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
    char text[240];
    size_t n = (size_t)snprintf(text, sizeof text, "%u running, %zu listed  \xC2\xB7  "
                                "%u thread%s, %u handle%s", m->running, m->row_count,
                                m->threads, m->threads == 1 ? "" : "s",
                                m->handles, m->handles == 1 ? "" : "s");
    if (app.filter[0] != '\0' && n < sizeof text)
        n += (size_t)snprintf(text + n, sizeof text - n, "  \xC2\xB7  %zu shown",
                              app.view_count);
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
        if (gfx_text_width(fonts.normal, text) + 260 < r.w)
            gfx_draw_text_in(s, fonts.small, r, "Right-click a heading to choose columns",
                             GFX_ALIGN_RIGHT, COLOR_TEXT_3);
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
    struct clock_now now;
    clock_read(&now);
    /* One row more than fits whole: the last one shows partly. */
    for (size_t i = 0; app.scroll + i < app.view_count && i <= t.visible_rows; i++)
        draw_row(s, &t, app.scroll + i, t.rows.y + (int32_t)i * ROW_HEIGHT, &now);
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

void processes_menu_anchor(const struct layout *l, int32_t *x, int32_t *y)
{
    struct table t;
    table_compute(l, &t);
    long i = selected_index();
    if (i >= 0 && (size_t)i >= app.scroll && (size_t)i < app.scroll + t.visible_rows) {
        *x = t.rows.x + 60;
        *y = t.rows.y + (int32_t)((size_t)i - app.scroll + 1) * ROW_HEIGHT;
    } else {
        *x = t.header.x + 40;
        *y = t.header.y + t.header.h;
    }
}

/* --------------------------------------------------------------- input -- */

/* Put the keyboard on item i: a program (selected) or a group header
 * (focused, nothing selected). The kernel's line and its threads can't
 * be: they are passed over in the direction of travel (or the other way,
 * when nothing selectable is left that way). */
static bool selectable(size_t i)
{
    return VIEW_IS_ROW(app.view[i]) || VIEW_IS_HEADER(app.view[i]);
}

static void select_index_toward(size_t i, int direction)
{
    if (app.view_count == 0)
        return;
    if (i >= app.view_count)
        i = app.view_count - 1;
    size_t start = i;
    if (direction >= 0) {
        while (!selectable(i) && i + 1 < app.view_count)
            i++;
        while (!selectable(i) && i > 0)
            i--;
    } else {
        while (!selectable(i) && i > 0)
            i--;
        if (!selectable(i))
            i = start;
        while (!selectable(i) && i + 1 < app.view_count)
            i++;
    }
    const struct proc_row *r = row_at(i);
    if (r != NULL) {
        app.selected_pid = r->pid;
        app.focus_header = -1;
    } else if (VIEW_IS_HEADER(app.view[i])) {
        app.selected_pid = 0;
        app.focus_header = (int)VIEW_GROUP(app.view[i]);
    }
    ensure_visible(i);
}

static void select_index(size_t i)
{
    select_index_toward(i, 1);
}

/* Fold or unfold group g (or set it: fold < 0 toggles). */
static void fold_group(enum proc_group g, int fold)
{
    bool folded = (app.collapsed & (1u << g)) != 0;
    bool want = fold < 0 ? !folded : fold > 0;
    if (want == folded)
        return;
    if (want)
        app.collapsed |= 1u << g;
    else
        app.collapsed &= ~(1u << g);
    processes_refresh_view();
}

static void sort_by(enum column c, bool descending)
{
    app.sort_key = c;
    app.sort_descending = descending;
    processes_refresh_view();
    long i = selected_index();
    if (i >= 0)
        ensure_visible((size_t)i);
}

static void set_sort(enum column c)
{
    if (app.sort_key == c)
        sort_by(c, !app.sort_descending);   /* again: reverse */
    else
        /* Numbers start with the biggest (who uses the most?), text A-Z. */
        sort_by(c, column_info[c].numeric && c != COLUMN_PID && c != COLUMN_PARENT);
}

/* The next shown column after (or before) the sort column, for the keys. */
static void sort_step(int direction)
{
    uint32_t shown = app.columns | COLUMN_BIT(COLUMN_NAME);
    int c = (int)app.sort_key;
    for (int tries = 0; tries < COLUMN_COUNT; tries++) {
        c = (c + direction + COLUMN_COUNT) % COLUMN_COUNT;
        if (shown & COLUMN_BIT(c)) {
            set_sort((enum column)c);
            return;
        }
    }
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

/* For double-clicks: which program was clicked, and when. */
static int64_t last_click_pid;
static uint64_t last_click_ms;

bool processes_pointer(const struct layout *l, const struct input_event *e)
{
    struct table t;
    table_compute(l, &t);
    bool changed = false;
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool right = (e->changed & BUTTON_RIGHT) && (e->buttons & BUTTON_RIGHT);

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
        size_t step = 3 * (size_t)(e->wheel > 0 ? e->wheel : -e->wheel);
        if (e->wheel > 0)
            app.scroll = app.scroll > step ? app.scroll - step : 0;
        else
            app.scroll += step;
        clamp_scroll();
        changed = true;
    }

    if (right) {
        if (gfx_rect_contains(t.header, e->x, e->y)) {
            open_column_menu(e->x, e->y);
        } else if (row >= 0 && row_at((size_t)row) != NULL) {
            /* As everywhere: a right-click selects what it points at. */
            app.selected_pid = row_at((size_t)row)->pid;
            app.focus_header = -1;
            app_invalidate(DIRTY_CONTENT);
            open_process_menu(e->x, e->y);
        }
        return true;
    }

    if (pressed) {
        if (column >= 0) {
            set_sort((enum column)column);
            changed = true;
        } else if (row >= 0 && VIEW_IS_HEADER(app.view[row])) {
            /* A group's header: fold or unfold it. */
            enum proc_group g = VIEW_GROUP(app.view[row]);
            app.selected_pid = 0;
            app.focus_header = (int)g;
            fold_group(g, -1);
            changed = true;
        } else if (row >= 0 && row_at((size_t)row) != NULL) {
            int64_t pid = row_at((size_t)row)->pid;
            uint64_t now = uptime_ms();
            bool twice = pid == last_click_pid && now - last_click_ms < DOUBLE_CLICK_MS;
            app.selected_pid = pid;
            app.focus_header = -1;
            last_click_pid = pid;
            last_click_ms = now;
            if (twice) {
                last_click_pid = 0;
                app_do_action(ACT_PROPERTIES);
            }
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
    bool ctrl = (e->modifiers & MOD_CTRL) != 0;
    bool shift = (e->modifiers & MOD_SHIFT) != 0;
    long i = selected_index();
    size_t page = last_visible_rows > 1 ? last_visible_rows - 1 : 1;
    if (ctrl) {
        switch (e->key) {
        case KEY_LEFT:  sort_step(-1); return true;
        case KEY_RIGHT: sort_step(1); return true;
        case KEY_UP:    sort_by(app.sort_key, false); return true;
        case KEY_DOWN:  sort_by(app.sort_key, true); return true;
        case KEY_C:     app_do_action(ACT_COPY_DETAILS); return true;
        default:        return false;
        }
    }
    /* On a group's header: Left folds, Right unfolds, Enter and Space
     * toggle (as in a tree). */
    if (i >= 0 && VIEW_IS_HEADER(app.view[i])) {
        enum proc_group g = VIEW_GROUP(app.view[i]);
        switch (e->key) {
        case KEY_LEFT:     fold_group(g, 1); return true;
        case KEY_RIGHT:    fold_group(g, 0); return true;
        case KEY_ENTER:
        case KEY_KP_ENTER:
        case KEY_SPACE:    fold_group(g, -1); return true;
        default:           break;
        }
    }
    switch (e->key) {
    case KEY_UP:
        select_index_toward(i <= 0 ? 0 : (size_t)i - 1, -1);
        return true;
    case KEY_DOWN:
        select_index(i < 0 ? 0 : (size_t)i + 1);
        return true;
    case KEY_PAGE_UP:
        select_index_toward(i < 0 ? 0 : (size_t)i > page ? (size_t)i - page : 0, -1);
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
        app_do_action(shift ? ACT_END_TREE : ACT_END_TASK);
        return true;
    case KEY_ENTER:
    case KEY_KP_ENTER:
        if (processes_selected() != NULL)
            app_do_action(ACT_PROPERTIES);
        return processes_selected() != NULL;
    default:
        return false;
    }
}

/* ----------------------------------------------------- without a window -- */

/*
 * `taskmgr --kernel-threads` (K145): the rows the Processes page shows
 * under the kernel's line, as text - two samples half a second apart, so
 * the CPU column means what it does on the page. Exit 0 when there is at
 * least one named row and the kernel's line counts as many threads as
 * there are rows; 1 otherwise (or when the kernel can't list them).
 */
int processes_kernel_threads_cli(void)
{
    static struct kernel_thread_entry raw[KTHREAD_ROWS_MAX];
    static struct kthread_row before[KTHREAD_ROWS_MAX], rows[KTHREAD_ROWS_MAX];
    static uint16_t view[VIEW_MAX];
    long n = kernel_threads(raw, KTHREAD_ROWS_MAX);
    if (n < 0) {
        printf("taskmgr: the kernel can't list its threads: %s\n", error_name((int)n));
        return 1;
    }
    size_t old = kthreads_build(raw, (size_t)n > KTHREAD_ROWS_MAX ? KTHREAD_ROWS_MAX : (size_t)n,
                                before, KTHREAD_ROWS_MAX);
    uint64_t t0 = uptime_ms();
    sleep_ms(500);
    n = kernel_threads(raw, KTHREAD_ROWS_MAX);
    if (n < 0) {
        printf("taskmgr: the kernel can't list its threads: %s\n", error_name((int)n));
        return 1;
    }
    size_t count = kthreads_build(raw, (size_t)n > KTHREAD_ROWS_MAX ? KTHREAD_ROWS_MAX
                                                                    : (size_t)n,
                                  rows, KTHREAD_ROWS_MAX);
    struct sched_summary sched;
    memset(&sched, 0, sizeof sched);
    stats_sched(&sched);
    uint32_t cpus = sched.cpus > 0 ? sched.cpus : 1;
    kthreads_compute_cpu(rows, count, before, old, uptime_ms() - t0, cpus);
    struct kernel_line line;
    kernel_line_compute(NULL, 0, 0, sched.threads, (long)count, NULL, &line);
    size_t v = build_grouped_view(NULL, 0, "", COLUMN_CPU, true, UINT32_MAX, 0, true, rows,
                                  count, view, NULL);
    printf("Kernel: %u threads\n", line.threads);
    size_t shown = 0;
    bool coarse = false;
    for (size_t i = 0; i < v; i++) {
        if (!VIEW_IS_KTHREAD(view[i]) || VIEW_KTHREAD_INDEX(view[i]) >= count)
            continue;
        const struct kthread_row *k = &rows[VIEW_KTHREAD_INDEX(view[i])];
        char cpu[16], time[32];
        format_permille(k->cpu_permille, cpu, sizeof cpu);
        format_cpu_time(k->cpu_ns / 1000000, time, sizeof time);
        printf("    %-24s %-8s %6s %12s\n", k->name, kthread_state_text(k), cpu, time);
        coarse = coarse || (k->flags & KERNEL_THREAD_COARSE);
        shown++;
    }
    if (coarse)
        printf("(not root: CPU time in 100 ms steps)\n");
    return shown > 0 && shown == count && line.threads == count ? 0 : 1;
}
