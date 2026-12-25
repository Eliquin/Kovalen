/*
 * settings_page.c - the Task Manager's own Settings page.
 *
 *   Update speed      ( ) Fast - twice a second
 *                     (o) Normal - every second
 *                     ( ) Slow - every 4 seconds
 *                     ( ) Paused - F5 updates once
 *   Graphs            CPU: one graph per logical processor    [on/off]
 *   Process columns   [x] PID  [x] Status  [ ] User  ...   (Reset)
 *   Diagnostics       how long the last sample and the last view took
 *
 * Every choice takes effect at once and is remembered (main.c writes it
 * to /config/taskmgr.conf when the window closes). The same choices are
 * also on the right-click menus (columns on the headings, the CPU graph
 * mode on the graph): this page is where they are all in one place, and
 * reachable without a mouse.
 *
 * The page is kui's own controls (radio buttons, a switch, check boxes, a
 * button) in a scrolling column, one column of sections when narrow and
 * two when there is room: Tab and the arrows move between them, Space
 * presses, and the meaning tree names each.
 */
#include "taskmgr.h"

#define ROW_H      32
#define HEADER_H   40
#define COLUMN_W   380
#define PAD        24

static const char *const speed_labels[SPEED_COUNT] = {
    "Fast \xE2\x80\x94 twice a second",
    "Normal \xE2\x80\x94 every second",
    "Slow \xE2\x80\x94 every 4 seconds",
    "Paused \xE2\x80\x94 F5 updates once",
};

static void diagnostic_text(int which, char *out, size_t size)
{
    const struct monitor *m = &app.monitor;
    switch (which) {
    case 0:
        snprintf(out, size, "Last sample took %lu.%03lu ms (%lu samples so far)",
                 (unsigned long)(m->sample_cost_us / 1000),
                 (unsigned long)(m->sample_cost_us % 1000), (unsigned long)m->samples);
        break;
    case 1: {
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
    case 2:
        /* kui draws only what changed; what this program spends per frame
         * is describing it (view.c measures that). */
        snprintf(out, size, "Last view took %lu.%03lu ms",
                 (unsigned long)(app.view_cost_us / 1000),
                 (unsigned long)(app.view_cost_us % 1000));
        break;
    default: {
        /* Our own row in the table: what the Task Manager itself costs. */
        for (size_t i = 0; i < m->row_count; i++)
            if (m->rows[i].pid == app.self_pid) {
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

static void heading(kui_ui *ui, const char *text, uint64_t key)
{
    kui_column(ui, .key = key, .width = KUI_GROW, .height = KUI_FIXED(HEADER_H),
               .pad = { .top = 8 }) {
        kui_text(ui, text, KUI_KEY("text"), .width = KUI_GROW, .height = KUI_GROW,
                 .font = KUI_FONT(KUI_F_SUBTITLE));
    }
}

static void left_sections(kui_ui *ui)
{
    heading(ui, "Update speed", kui_key("speed-heading"));
    kui_column(ui, KUI_KEY("speed"), .width = KUI_GROW, .name = "Update speed") {
        for (int s = 0; s < SPEED_COUNT; s++)
            kui_row(ui, KUI_KEY_N("speed-row", (uint64_t)s), .width = KUI_GROW,
                    .height = KUI_FIXED(ROW_H), .pad = { .left = 8 }, .align_y = KUI_CENTER) {
                kui_radio(ui, speed_labels[s], KUI_KEY_N("speed", (uint64_t)s),
                          .checked = app.speed == (enum speed)s,
                          .msg = MSG_SET_SPEED_0 + (uint32_t)s);
            }
    }
    heading(ui, "Graphs", kui_key("graphs-heading"));
    kui_card(ui, KUI_KEY("per-core-card"), .width = KUI_GROW, .height = KUI_FIXED(ROW_H + 8)) {
        kui_row(ui, .width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER) {
            kui_text(ui, "CPU: one graph per logical processor", KUI_KEY("label"),
                     .width = KUI_GROW);
            kui_switch(ui, "", KUI_KEY("per-core"), .checked = app.cpu_per_core,
                       .msg = MSG_SET_PER_CORE, .name = "CPU: one graph per logical processor");
        }
    }
    heading(ui, "Diagnostics", kui_key("diagnostics-heading"));
    static const int order[4] = { 0, 1, 2, 3 };
    for (int k = 0; k < 4; k++) {
        char text[200];
        diagnostic_text(order[k], text, sizeof text);
        kui_row(ui, KUI_KEY_N("diagnostic", (uint64_t)k), .width = KUI_GROW,
                .height = KUI_FIXED(ROW_H - 8), .pad = { .left = 8 }, .align_y = KUI_CENTER) {
            kui_text(ui, text, KUI_KEY("text"), .width = KUI_GROW,
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
        }
    }
}

static void column_section(kui_ui *ui)
{
    heading(ui, "Process columns", kui_key("columns-heading"));
    kui_column(ui, KUI_KEY("columns"), .width = KUI_GROW, .name = "Process columns") {
        for (int c = 1; c < COLUMN_COUNT; c++)          /* Name always shows */
            kui_row(ui, KUI_KEY_N("column-row", (uint64_t)c), .width = KUI_GROW,
                    .height = KUI_FIXED(ROW_H - 2), .pad = { .left = 8 },
                    .align_y = KUI_CENTER) {
                kui_checkbox(ui, column_info[c].label, KUI_KEY_N("column", (uint64_t)c),
                             .checked = (app.columns & COLUMN_BIT(c)) != 0,
                             .msg = MSG_SET_COLUMN_0 + (uint32_t)c);
            }
    }
    kui_box(ui, .height = KUI_FIXED(6));
    bool usual = app.columns == columns_default();
    for (int c = 0; c < COLUMN_COUNT; c++)
        usual = usual && app.column_widths[c] == 0;     /* K538: the widths too */
    kui_row(ui, KUI_KEY("reset-row"), .width = KUI_GROW) {
        kui_button(ui, "Reset columns", KUI_KEY("reset"), .msg = MSG_SET_RESET,
                   .flags = usual ? KUI_DISABLED : 0,
                   .tooltip = usual ? "These are the usual columns"
                                    : "The usual columns, at their usual widths");
    }
}

void settings_view(kui_ui *ui)
{
    int32_t w = app.body_w;
    bool two = w >= 2 * COLUMN_W + 3 * PAD;
    kui_scroll(ui, KUI_KEY("settings"), .width = KUI_GROW, .height = KUI_GROW,
               .name = "Task Manager settings") {
        kui_row(ui, KUI_KEY("sections"), .width = KUI_GROW, .gap = PAD,
                .pad = { .left = PAD, .right = PAD, .top = 8, .bottom = 8 }) {
            if (two) {
                kui_column(ui, KUI_KEY("left"), .width = KUI_FIXED(COLUMN_W))
                    left_sections(ui);
                kui_column(ui, KUI_KEY("right"), .width = KUI_FIXED(COLUMN_W))
                    column_section(ui);
            } else {
                kui_column(ui, KUI_KEY("left"), .width = KUI_GROW) {
                    left_sections(ui);
                    kui_box(ui, .height = KUI_FIXED(8));
                    column_section(ui);
                }
            }
        }
    }
}

bool settings_update(const struct kui_msg *m)
{
    if (m->msg >= MSG_SET_SPEED_0 && m->msg < MSG_SET_SPEED_0 + SPEED_COUNT) {
        app_set_speed((enum speed)(m->msg - MSG_SET_SPEED_0));
        return true;
    }
    if (m->msg > MSG_SET_COLUMN_0 && m->msg < MSG_SET_COLUMN_0 + COLUMN_COUNT) {
        enum column c = (enum column)(m->msg - MSG_SET_COLUMN_0);
        /* The check box says what it wants (.value = !checked): only a
         * change toggles, so a repeated message can't undo itself. */
        bool on = (app.columns & COLUMN_BIT(c)) != 0;
        if ((m->value != 0) != on)
            app_toggle_column(c);
        return true;
    }
    switch (m->msg) {
    case MSG_SET_PER_CORE:
        app.cpu_per_core = m->value != 0;
        app.graph.id = GRAPH_NONE;
        return true;
    case MSG_SET_RESET:
        app_reset_columns();
        return true;
    default:
        return false;
    }
}
