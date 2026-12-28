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
 * Sixteen are available (model.c's column_info: PID, status, user, CPU,
 * CPU time, memory, disk, network, threads, handles, parent, start time,
 * file, command line, priority, memory band - K835); a right-click on the headings (or the Menu key with
 * nothing selected) opens a menu of check marks to choose, as in Windows,
 * and the Settings page has the same list. model.c's columns_layout()
 * decides the widths from the page's width (kui tells it in MSG_BODY_SIZE,
 * app.body_w, less the scroll lane when the rows overflow): when the window is
 * narrow, the least important chosen columns are left out of the layout -
 * never squeezed into "..." - and come back when it widens.
 *
 * GROUPS
 * As Windows' "Apps / Background processes / Windows processes": your
 * own programs first, then "Kovalen processes" - process 1, the services,
 * root's, the service accounts', the login screen's, and the kernel's own
 * line (its threads, the processor time no program accounts for) - then
 * other people's, if any run (model.c, process_group). Each group has a
 * header that folds it (click it, or Left/Right/Enter/Space on it);
 * sorting works within each group. The grouping can be switched off (the
 * column menu, the Settings page): then it is one plain list.
 *
 * THE SELECTION IS A PID, NOT A ROW NUMBER
 * The table is rebuilt at every sample: programs start and end, and sorted
 * by CPU the rows move. If the selection were "row 5", it would silently
 * slide onto another program between your click and your Del key - and
 * you would end the wrong one. So the selection is the program's pid;
 * each refresh finds that pid's new row. If the program is gone, nothing
 * is selected (and End task is disabled) rather than something else.
 *
 * THE TABLE IS A kui LIST
 * kui keeps the scroll position, the keyboard (Up/Down, PgUp/PgDn,
 * Home/End move and say so with the new index; Enter and a double-click
 * activate: Properties; Left/Right fold a group) and draws only the rows
 * in sight - the view describes just those (kui_list's range), so a
 * hundred programs cost no more than twenty. Each row's key is its pid
 * (a header's its group, a kernel thread's its id), so a re-sort moves
 * rows instead of rewriting them. The kernel's line and its threads are
 * rows with a message of their own: a click on them selects nothing, and
 * the keys pass over them.
 *
 * KEYS (with the table focused; main.c sends what the list doesn't use)
 *   Up/Down, PgUp/PgDn, Home/End   select
 *   Del / Shift+Del                End task / End process tree
 *   Enter, Alt+Enter               Properties
 *   Ctrl+C                         copy the program's details
 *   Ctrl+Left/Right                sort by the previous/next column
 *   Ctrl+Up/Down                   sort ascending/descending
 *   Menu, Shift+F10                the context menu
 */
#include "taskmgr.h"

#define TOTALS_H       24           /* the totals over CPU and Memory   */
#define HEADER_H       28           /* kui's header-height token         */
#define ROW_H          28
#define FOOTER_H       30
#define CELL_PAD       10
#define EDGE_W         8            /* a heading's edge: kui's splitter strip */
#define SCROLL_ROOM    14           /* the scroll bar's lane, when it has one */
#define NAME_INDENT    16           /* rows under their group's title     */
#define KTHREAD_INDENT 66           /* kernel threads under "Kernel"      */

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
}

void processes_header_totals(char *cpu, size_t cpu_size, char *memory, size_t memory_size)
{
    const struct monitor *m = &app.monitor;
    snprintf(cpu, cpu_size, "%u%%", (m->total_permille + 5) / 10);
    snprintf(memory, memory_size, "%u%%", (m->memory_permille + 5) / 10);
}

kui_id processes_list_id(void)
{
    static const char *const path[] = { "tm", "body", "content", "page", "processes", "rows" };
    return view_id(path, 6);
}

/* ---------------------------------------------------------- cell text -- */

/*
 * "Started" is a clock time: now minus the program's age. The clock
 * (unix_time) is a system call, so a frame asks it once and every row
 * uses that answer (clock_now).
 */
struct clock_now {
    int64_t  unix_seconds;
    uint64_t uptime;
};

static void clock_read(struct clock_now *c)
{
    c->uptime = app_now_ms();
    c->unix_seconds = 0;
    if (app.scene)
        c->unix_seconds = 1798761600;   /* 2027-01-01 00:00:00 UTC: fixed */
    else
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
    /* Another account's traffic is not ours to see (the kernel's rule,
     * K14): a dash, as for any value not known; an ended program none. */
    case COLUMN_DISK:
        if (row->io_rated)
            format_bytes_rate(row->disk_rate, out, size);
        else if (!row->finished)
            strlcpy(out, row->io_known ? "" : "-", size);
        break;
    case COLUMN_NETWORK:
        if (row->io_rated)
            format_bits_rate(row->net_rate > UINT64_MAX / 8 ? UINT64_MAX : row->net_rate * 8,
                             out, size);
        else if (!row->finished)
            strlcpy(out, row->io_known ? "" : "-", size);
        break;
    case COLUMN_THREADS:  snprintf(out, size, "%u", row->threads); break;
    case COLUMN_PRIORITY:
        strlcpy(out, row->finished ? "" : priority_name(PROCESS_ENTRY_PRIORITY(row->flags)),
                size);
        break;
    case COLUMN_HANDLES:  snprintf(out, size, "%u", row->handles); break;
    /* K835: where the kernel puts it when RAM runs out; "-" not known. */
    case COLUMN_BAND:
        if (!row->finished)
            strlcpy(out, row->band_known ? band_name(row->band) : "-", size);
        break;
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

/* ------------------------------------------------------------- the view -- */

/* The widths of this frame's columns (points; 0: not shown). */
static int32_t widths[COLUMN_COUNT];

static uint8_t column_align(int c)
{
    return column_info[c].numeric ? KUI_END : KUI_START;
}

/* A cell of plain text in column c, `width` points. */
static void text_cell(kui_ui *ui, int c, int32_t width, const char *text,
                      enum kui_color_token color)
{
    kui_text(ui, text, KUI_KEY_N("c", (uint64_t)c), .width = KUI_FIXED(width),
             .height = KUI_GROW, .pad = { .left = CELL_PAD, .right = CELL_PAD },
             .text_align = column_align(c), .color = KUI_TOKEN(color));
}

/* A cell with a see-through "heat" chip behind it (2 points in from the
 * row's edges), as Windows tints its busy CPU and Memory cells. */
static void heat_cell(kui_ui *ui, int c, const char *text, uint32_t permille,
                      enum kui_color_token color)
{
    uint32_t heat = heat_color(permille);
    if (heat == 0) {
        text_cell(ui, c, widths[c], text, color);
        return;
    }
    kui_column(ui, KUI_KEY_N("c", (uint64_t)c), .width = KUI_FIXED(widths[c]),
               .height = KUI_GROW, .pad = KUI_EDGES(2)) {
        kui_text(ui, text, KUI_KEY("t"), .width = KUI_GROW, .height = KUI_GROW,
                 .pad = { .left = CELL_PAD - 2, .right = CELL_PAD - 2 },
                 .text_align = column_align(c), .background = KUI_ARGB(heat), .radius = 5,
                 .color = KUI_TOKEN(color));
    }
}

/* How busy a program's traffic looks: `hot` bytes per second or more is
 * as hot as a program using the whole CPU. (Windows tints by the share
 * of the device's speed, which the kernel doesn't know; a fixed scale is
 * honest about what it is.) */
#define DISK_HOT    (16ull << 20)       /* 16 MiB/s */
#define NETWORK_HOT (1ull << 20)        /* 1 MiB/s, 8 Mbps */
static uint32_t traffic_heat(uint64_t rate, uint64_t hot)
{
    if (rate == 0)
        return 0;
    if (rate >= hot)
        return PERMILLE_MAX;
    uint32_t permille = (uint32_t)(rate * PERMILLE_MAX / hot);
    return permille > 0 ? permille : 1;
}

/* The Name cell: an indent, an icon (none for a kernel thread), the
 * name. */
static void name_cell(kui_ui *ui, int32_t indent, const struct gfx_surface *picture,
                      const char *text, enum kui_color_token color)
{
    kui_row(ui, KUI_KEY_N("c", COLUMN_NAME), .width = KUI_FIXED(widths[COLUMN_NAME]),
            .height = KUI_GROW, .align_y = KUI_CENTER,
            .pad = { .left = CELL_PAD + 4 + indent, .right = CELL_PAD }, .gap = 10) {
        if (picture != NULL)
            kui_image(ui, KUI_KEY("icon"), .image = picture, .width = KUI_FIXED(16),
                      .height = KUI_FIXED(16));
        kui_text(ui, text, KUI_KEY("name"), .width = KUI_GROW, .color = KUI_TOKEN(color));
    }
}

/* The totals over the headings and the headings themselves. */
static void headings(kui_ui *ui)
{
    char totals[2][16];
    processes_header_totals(totals[0], sizeof totals[0], totals[1], sizeof totals[1]);
    kui_row(ui, KUI_KEY("totals"), .width = KUI_GROW, .height = KUI_FIXED(TOTALS_H),
            .align_y = KUI_END) {
        for (int c = 0; c < COLUMN_COUNT; c++) {
            if (widths[c] == 0)
                continue;
            /* CPU and Memory show the machine's total above the label, as
             * in Windows: "23%" over "CPU". */
            const char *text = c == COLUMN_CPU ? totals[0] : c == COLUMN_MEMORY ? totals[1] : "";
            kui_text(ui, text, KUI_KEY_N("total", (uint64_t)c), .width = KUI_FIXED(widths[c]),
                     .pad = { .left = CELL_PAD, .right = CELL_PAD },
                     .text_align = column_align(c), .font = KUI_FONT(KUI_F_SUBTITLE),
                     .name = c == COLUMN_CPU ? "CPU in all" : c == COLUMN_MEMORY ? "Memory in use"
                                                                                : NULL);
        }
    }
    /* 28 points with the line under them, as before. Between two
     * headings, a splitter on their edge (K538): dragging it sizes the
     * column before it, a double-click gives that column its usual width
     * again. It takes half its strip from each heading, so the cells
     * under them keep their places. */
    int last = -1;
    for (int c = 0; c < COLUMN_COUNT; c++)
        if (widths[c] != 0)
            last = c;
    kui_row(ui, KUI_KEY("heads"), .width = KUI_GROW, .height = KUI_FIXED(HEADER_H - 1)) {
        bool after_edge = false;
        for (int c = 0; c < COLUMN_COUNT; c++) {
            if (widths[c] == 0)
                continue;
            bool sorted = app.sort_key == (enum column)c;
            int32_t w = widths[c] - (after_edge ? EDGE_W / 2 : 0) - (c != last ? EDGE_W / 2 : 0);
            kui_header(ui, column_info[c].label, KUI_KEY_N("head", (uint64_t)c),
                       .width = KUI_FIXED(w > 0 ? w : 0), .height = KUI_GROW, .checked = sorted,
                       .variant = sorted && app.sort_descending ? 1 : 0,
                       .msg = MSG_SORT_0 + (uint32_t)c, .text_align = column_align(c),
                       .flags = KUI_ASKS_MENU, .value = c,
                       .tooltip = "Sort by this column; right-click to choose the columns");
            after_edge = c != last;
            if (c != last) {
                char name[48];
                snprintf(name, sizeof name, "Width of the %s column", column_info[c].label);
                kui_splitter(ui, KUI_KEY_N("edge", (uint64_t)c), .width = KUI_FIXED(EDGE_W),
                             .value = widths[c],
                             .min = c == COLUMN_NAME ? NAME_MIN_WIDTH : COLUMN_MIN_WIDTH,
                             .max = COLUMN_MAX_WIDTH, .msg = MSG_EDGE_0 + (uint32_t)c,
                             .name = name,
                             .tooltip = "Drag to size the column; double-click to fit it to its "
                                        "widest cell");
            }
        }
    }
    kui_separator(ui);
}

/* A group's header: a chevron, its title and count, and its share of the
 * CPU and the memory in those columns. */
static void group_header(kui_ui *ui, size_t i)
{
    const struct monitor *m = &app.monitor;
    enum proc_group g = VIEW_GROUP(app.view[i]);
    bool folded = (app.collapsed & (1u << g)) != 0;
    size_t members = 0;
    uint32_t cpu = 0;
    uint64_t memory = 0;
    for (size_t k = 0; k < m->row_count; k++) {
        const struct proc_row *r = &m->rows[k];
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
    char title[96], text[32];
    snprintf(title, sizeof title, "%s (%zu)", group_title(g), members);
    kui_item(ui, .value = (int32_t)i, KUI_KEY_N("group", (uint64_t)g), .msg = MSG_GROUP_ROW,
             .checked = app.selected_pid == 0 && app.focus_header == (int)g,
             .align_y = KUI_CENTER, .name = title) {
        /* The title may run over the PID column (it is short). */
        int32_t first = widths[COLUMN_NAME] + widths[COLUMN_PID];
        kui_row(ui, KUI_KEY("title"), .width = KUI_FIXED(first), .height = KUI_GROW,
                .align_y = KUI_CENTER, .pad = { .left = 8, .right = CELL_PAD }, .gap = 8) {
            kui_mark(ui, KUI_KEY("fold"), .mark = folded ? KUI_MARK_CHEVRON_RIGHT
                                                         : KUI_MARK_CHEVRON_DOWN,
                     .width = KUI_FIXED(16), .height = KUI_FIXED(16),
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
            kui_text(ui, title, KUI_KEY("text"), .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_STRONG));
        }
        for (int c = COLUMN_PID + 1; c < COLUMN_COUNT; c++) {
            if (widths[c] == 0)
                continue;
            text[0] = '\0';
            if (c == COLUMN_CPU)
                format_permille(cpu > PERMILLE_MAX ? PERMILLE_MAX : cpu, text, sizeof text);
            else if (c == COLUMN_MEMORY)
                format_bytes(memory, text, sizeof text);
            text_cell(ui, c, widths[c], text, KUI_C_TEXT_2);
        }
    }
}

/* The kernel's own line: not a program (no pid, nothing to end). */
static void kernel_line(kui_ui *ui, size_t i)
{
    char text[64];
    kui_item(ui, .value = (int32_t)i, KUI_KEY("kernel"), .msg = MSG_KERNEL_ROW,
             .align_y = KUI_CENTER, .name = "Kernel") {
        for (int c = 0; c < COLUMN_COUNT; c++) {
            if (widths[c] == 0)
                continue;
            if (c == COLUMN_NAME) {
                name_cell(ui, NAME_INDENT, icon(ICON_APP_SYSTEM), "Kernel", KUI_C_TEXT);
                continue;
            }
            text[0] = '\0';
            switch ((enum column)c) {
            case COLUMN_STATUS:  strlcpy(text, "Running", sizeof text); break;
            case COLUMN_USER:    strlcpy(text, "root", sizeof text); break;
            case COLUMN_CPU:     format_permille(app.kernel.cpu_permille, text, sizeof text); break;
            case COLUMN_MEMORY:  format_bytes(app.kernel.memory_bytes, text, sizeof text); break;
            case COLUMN_THREADS: snprintf(text, sizeof text, "%u", app.kernel.threads); break;
            case COLUMN_PID:     strlcpy(text, "-", sizeof text); break;
            default:             break;
            }
            bool quiet = c == COLUMN_STATUS || c == COLUMN_USER;
            text_cell(ui, c, widths[c], text, quiet ? KUI_C_TEXT_2 : KUI_C_TEXT);
        }
    }
}

/* One of the kernel's threads (K145), indented under the kernel's line:
 * its name, state and CPU; nothing to end or select. */
static void kthread_row(kui_ui *ui, size_t i, const struct kthread_row *k)
{
    char text[64];
    kui_item(ui, .value = (int32_t)i, KUI_KEY_N("kthread", k->id), .msg = MSG_KERNEL_ROW,
             .align_y = KUI_CENTER, .name = k->name) {
        for (int c = 0; c < COLUMN_COUNT; c++) {
            if (widths[c] == 0)
                continue;
            if (c == COLUMN_NAME) {
                name_cell(ui, KTHREAD_INDENT - 4, NULL, k->name, KUI_C_TEXT_2);
                continue;
            }
            text[0] = '\0';
            switch ((enum column)c) {
            case COLUMN_STATUS:   strlcpy(text, kthread_state_text(k), sizeof text); break;
            case COLUMN_USER:     strlcpy(text, "root", sizeof text); break;
            case COLUMN_CPU:      format_permille(k->cpu_permille, text, sizeof text); break;
            case COLUMN_CPU_TIME: format_cpu_time(k->cpu_ns / 1000000, text, sizeof text); break;
            case COLUMN_THREADS:  strlcpy(text, "1", sizeof text); break;
            case COLUMN_PID:      strlcpy(text, "-", sizeof text); break;
            default:              break;
            }
            enum kui_color_token color = c == COLUMN_CPU ? KUI_C_TEXT_2 : KUI_C_TEXT_3;
            if (c == COLUMN_CPU && (k->state == KERNEL_THREAD_RUNNING || k->cpu_permille > 0))
                heat_cell(ui, c, text, k->cpu_permille * 3 / 2, color);
            else
                text_cell(ui, c, widths[c], text, color);
        }
    }
}

static void program_row(kui_ui *ui, size_t i, const struct proc_row *row,
                        const struct clock_now *now)
{
    const struct monitor *m = &app.monitor;
    enum kui_color_token color = row->finished ? KUI_C_DISABLED : KUI_C_TEXT;
    char text[PROCESS_DETAIL_TEXT_MAX];
    kui_item(ui, .value = (int32_t)i, KUI_KEY_N("pid", (uint64_t)row->pid),
             .checked = row->pid == app.selected_pid, .align_y = KUI_CENTER,
             .name = row->name) {
        for (int c = 0; c < COLUMN_COUNT; c++) {
            if (widths[c] == 0)
                continue;
            cell_text(row, (enum column)c, now, text, sizeof text);
            if (c == COLUMN_NAME) {
                name_cell(ui, app.grouped ? NAME_INDENT : 0,
                          icon((row->flags & PROCESS_ENTRY_SYSTEM) ? ICON_APP_SYSTEM : ICON_APP),
                          text, color);
                continue;
            }
            bool quiet = !row->finished && (c == COLUMN_STATUS || c == COLUMN_PATH ||
                                            c == COLUMN_COMMAND || c == COLUMN_USER);
            enum kui_color_token tone = quiet ? KUI_C_TEXT_2 : color;
            if (c == COLUMN_CPU && !row->finished) {
                heat_cell(ui, c, text, row->cpu_permille * 3 / 2, tone);
            } else if (c == COLUMN_MEMORY) {
                /* A program holding a quarter of the RAM is "hot". */
                uint64_t total = m->system.ram_managed;
                uint32_t share = total > 0 ? (uint32_t)(row->memory_bytes * PERMILLE_MAX / total)
                                           : 0;
                heat_cell(ui, c, text, share > PERMILLE_MAX / 4 ? PERMILLE_MAX : share * 4, tone);
            } else if ((c == COLUMN_DISK || c == COLUMN_NETWORK) && row->io_rated) {
                heat_cell(ui, c, text, traffic_heat(c == COLUMN_DISK ? row->disk_rate
                                                                     : row->net_rate,
                                                    c == COLUMN_DISK ? DISK_HOT : NETWORK_HOT),
                          tone);
            } else {
                text_cell(ui, c, widths[c], text, tone);
            }
        }
    }
}

static void footer(kui_ui *ui)
{
    const struct monitor *m = &app.monitor;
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
    kui_separator(ui);
    kui_row(ui, KUI_KEY("footer"), .width = KUI_GROW, .height = KUI_FIXED(FOOTER_H - 1),
            .pad = { .left = CELL_PAD, .right = CELL_PAD }, .align_y = KUI_CENTER, .gap = 16) {
        if (m->list_error != 0) {
            char error[160];
            snprintf(error, sizeof error, "The process list could not be read (%s); "
                     "showing the last one.", error_name(-m->list_error));
            kui_text(ui, error, KUI_KEY("left"), .width = KUI_GROW,
                     .color = KUI_TOKEN(KUI_C_DANGER));
        } else {
            kui_text(ui, text, KUI_KEY("left"), .color = KUI_TOKEN(KUI_C_TEXT_2));
            /* The hint only where it fits beside the counts. */
            const struct gfx_font *f = kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100);
            if (f != NULL && gfx_text_width(f, text) + 260 < app.body_w - 2 * CELL_PAD)
                kui_text(ui, "Right-click a heading to choose columns", KUI_KEY("hint"),
                         .width = KUI_GROW, .text_align = KUI_END,
                         .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
    }
}

void processes_view(kui_ui *ui)
{
    /* The columns share the width; a scroll bar takes its lane only when
     * the rows don't all fit (as before the move). */
    int32_t rows_h = app.body_h - TOTALS_H - HEADER_H - FOOTER_H;
    bool scrollable = rows_h < (int32_t)app.view_count * ROW_H;
    int32_t room = app.body_w - (scrollable ? SCROLL_ROOM : 0);
    columns_layout_sized(app.columns, app.column_widths, room > 0 ? room : 0,
                         kui_get_choices(ui)->text_size, widths);
    struct clock_now now;
    clock_read(&now);
    kui_column(ui, KUI_KEY("processes"), .width = KUI_GROW, .height = KUI_GROW) {
        headings(ui);
        if (app.view_count == 0) {
            char text[96];
            if (app.filter[0] != '\0')
                snprintf(text, sizeof text, "No results for \xE2\x80\x9C%s\xE2\x80\x9D",
                         app.filter);
            else
                snprintf(text, sizeof text, "No programs to show");
            kui_column(ui, KUI_KEY("empty"), .width = KUI_GROW, .height = KUI_GROW,
                       .pad = { .top = 24 }) {
                kui_text(ui, text, KUI_KEY("line"), .width = KUI_GROW, .height = KUI_FIXED(24),
                         .text_align = KUI_CENTER, .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
        } else {
            long chosen = selected_index();
            struct kui_range in;
            kui_list(ui, in, KUI_KEY("rows"), .width = KUI_GROW, .height = KUI_GROW,
                     .count = (uint32_t)app.view_count, .item_height = ROW_H,
                     .value = (int32_t)chosen, .msg = MSG_ROWS, .name = "Processes") {
                for (uint32_t i = in.first; i < in.first + in.count && i < app.view_count; i++) {
                    uint16_t v = app.view[i];
                    if (VIEW_IS_HEADER(v))
                        group_header(ui, i);
                    else if (v == VIEW_KERNEL)
                        kernel_line(ui, i);
                    else if (VIEW_IS_KTHREAD(v) &&
                             VIEW_KTHREAD_INDEX(v) < app.monitor.kthread_count)
                        kthread_row(ui, i, &app.monitor.kthreads[VIEW_KTHREAD_INDEX(v)]);
                    else if (VIEW_IS_ROW(v))
                        program_row(ui, i, &app.monitor.rows[v], &now);
                }
            }
        }
        footer(ui);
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

/* The menu of the selected program, or of the headings when there is
 * none: at the pointer (x, y in the window's pixels). */
static void open_menu_for(size_t i, int32_t x, int32_t y)
{
    if (i < app.view_count && row_at(i) != NULL)
        app_open_menu(MENU_PROCESS, x, y);
    else if (i >= app.view_count || VIEW_IS_HEADER(app.view[i]))
        app_open_menu(MENU_COLUMNS, x, y);
}

/* K750: the width that fits column c's widest cell - its heading (with
 * room for the sort arrow) and its text in each row of the view, at most
 * FIT_ROWS of them - as Windows fits a column on a double-click of its
 * heading's edge. In points (the widths are), kept within the limits. */
#define FIT_ROWS 512
int32_t processes_fit_width(enum column c)
{
    if ((int)c < 0 || c >= COLUMN_COUNT || app.kui == NULL)
        return 0;
    const struct gfx_font *font = kui_theme_font(kui_get_theme(kui_app_ui(app.kui)),
                                                 KUI_F_BODY, 100);
    if (font == NULL)
        return column_info[c].width;
    int32_t widest = gfx_text_width(font, column_info[c].label) + 2 * CELL_PAD + 16;
    struct clock_now now;
    clock_read(&now);
    char text[PROCESS_DETAIL_TEXT_MAX];
    size_t seen = 0;
    for (size_t i = 0; i < app.view_count && seen < FIT_ROWS; i++) {
        const struct proc_row *row = row_at(i);
        if (row == NULL)
            continue;
        seen++;
        cell_text(row, c, &now, text, sizeof text);
        int32_t w = gfx_text_width(font, text) + 2 * CELL_PAD;
        if (c == COLUMN_NAME)           /* the indent, the icon and its gap */
            w += 4 + (app.grouped ? NAME_INDENT : 0) + 16 + 10;
        if (w > widest)
            widest = w;
    }
    return column_width_clamp(c, widest);
}

bool processes_update(const struct kui_msg *m)
{
    if (m->msg >= MSG_EDGE_0 && m->msg < MSG_EDGE_0 + COLUMN_COUNT) {
        /* A heading's edge (K538): dragged (or keyed) to a new width for
         * the column before it; a double-click fits it to its widest
         * cell (K750). Reset columns gives the usual widths back. */
        enum column c = (enum column)(m->msg - MSG_EDGE_0);
        if (m->what == KUI_WHAT_ACTIVATE)
            app.column_widths[c] = processes_fit_width(c);
        else
            app.column_widths[c] = column_width_clamp(c, m->value);
        return true;
    }
    if (m->msg >= MSG_SORT_0 && m->msg < MSG_SORT_0 + COLUMN_COUNT) {
        enum column c = (enum column)(m->msg - MSG_SORT_0);
        if (m->what == KUI_WHAT_MENU)
            app_open_menu(MENU_COLUMNS, m->x, m->y);
        else
            set_sort(c);
        return true;
    }
    if (m->msg == MSG_KERNEL_ROW)
        return true;                    /* the kernel's rows: nothing to do */
    if (m->msg == MSG_GROUP_ROW) {
        /* A click on a group's header (its own message: the keys only
         * move onto it) folds or unfolds it; a right-click asks for the
         * column menu. */
        size_t g = m->value >= 0 && (uint64_t)m->value < app.view_count ? (size_t)m->value
                                                                        : app.view_count;
        if (g < app.view_count && VIEW_IS_HEADER(app.view[g])) {
            select_index_toward(g, 1);
            if (m->what == KUI_WHAT_MENU)
                app_open_menu(MENU_COLUMNS, m->x, m->y);
            else
                fold_group(VIEW_GROUP(app.view[g]), -1);
        }
        return true;
    }
    if (m->msg != MSG_ROWS)
        return false;
    long before = selected_index();
    size_t i = m->value >= 0 && (uint64_t)m->value < app.view_count ? (size_t)m->value
                                                                    : app.view_count;
    if (i >= app.view_count) {
        if (m->what == KUI_WHAT_MENU)
            app_open_menu(MENU_COLUMNS, m->x, m->y);
        return true;
    }
    switch (m->what) {
    case KUI_WHAT_PRESS:
        if (!selectable(i)) {           /* the keys reached the kernel's rows */
            select_index_toward(i, before >= 0 && (long)i < before ? -1 : 1);
            break;
        }
        select_index_toward(i, 1);
        break;
    case KUI_WHAT_ACTIVATE:
        if (VIEW_IS_HEADER(app.view[i]))
            fold_group(VIEW_GROUP(app.view[i]), -1);
        else if (row_at(i) != NULL) {
            select_index_toward(i, 1);
            app_do_action(ACT_PROPERTIES);
        }
        break;
    case KUI_WHAT_EXPAND:
    case KUI_WHAT_COLLAPSE:
        if (VIEW_IS_HEADER(app.view[i]))
            fold_group(VIEW_GROUP(app.view[i]), m->what == KUI_WHAT_COLLAPSE ? 1 : 0);
        break;
    case KUI_WHAT_MENU:
        /* As everywhere: a right-click selects what it points at. */
        if (row_at(i) != NULL)
            select_index_toward(i, 1);
        open_menu_for(i, m->x, m->y);
        break;
    default:
        break;
    }
    return true;
}

bool processes_key(int32_t key, uint32_t mods)
{
    bool ctrl = (mods & KUI_MOD_CTRL) != 0;
    bool shift = (mods & KUI_MOD_SHIFT) != 0;
    if (ctrl && !shift) {
        switch (key) {
        case KUI_KEY_LEFT:  sort_step(-1); return true;
        case KUI_KEY_RIGHT: sort_step(1); return true;
        case KUI_KEY_UP:    sort_by(app.sort_key, false); return true;
        case KUI_KEY_DOWN:  sort_by(app.sort_key, true); return true;
        case 'c':           app_do_action(ACT_COPY_DETAILS); return true;
        default:            return false;
        }
    }
    if (ctrl)
        return false;
    long i = selected_index();
    switch (key) {
    case KUI_KEY_SPACE:                 /* on a group's header: fold it */
        if (i >= 0 && VIEW_IS_HEADER(app.view[i])) {
            fold_group(VIEW_GROUP(app.view[i]), -1);
            return true;
        }
        return false;
    case KUI_KEY_DELETE:
        app_do_action(shift ? ACT_END_TREE : ACT_END_TASK);
        return true;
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
