/*
 * view_services.c - the Services page: every system service initk
 * (process 1) runs, with its state (a coloured dot: ready green;
 * starting, stopping and waiting to restart amber; failed red; stopped
 * grey), its restarts and its notes (critical, protected, session, left
 * out of this boot). Click one, or move with Up/Down, for its details
 * (Ctrl+C copies them):
 * what it is, since when it is in its state and why, its process, how
 * its last run ended.
 *
 * The page asks nobody itself: the sampler thread asks initk (at most
 * once a second, and at once for a newly selected service) and the
 * answers come with each snapshot. Without initk - a rescue boot, the
 * kernel's tests - the page says so instead of showing an empty list.
 */
#include "sysmon.h"

#define ROW_H   30
#define HEAD_H  28

/* Is there a list to show? Otherwise the words that say why not. */
static const char *unavailable(const struct snapshot *snap, char *text, size_t size)
{
    if (snap == NULL || !snap->services_read)
        return "Asking initk...";
    if (snap->services_error == -ENOENT)
        return "initk, the service manager, is not running (there is no process 1), so "
               "there are no services to show. This is so in a rescue boot and in the "
               "kernel's tests.";
    if (snap->services_error == -ETIMEDOUT)
        return "initk, the service manager, did not answer. It may be busy; the page asks "
               "again every second.";
    if (snap->services_error < 0) {
        snprintf(text, size, "initk, the service manager, could not be asked: %s.",
                 error_name(snap->services_error));
        return text;
    }
    return NULL;
}

/* The selected service's row in the list, -1 if it isn't there. */
static int selected_row(const struct snapshot *snap)
{
    if (app.service_selected[0] == '\0')
        return -1;
    for (uint32_t i = 0; i < snap->service_count; i++)
        if (strcmp(snap->services[i].name, app.service_selected) == 0)
            return (int)i;
    return -1;
}

static void select_row(const struct snapshot *snap, int row)
{
    if (row < 0 || (uint32_t)row >= snap->service_count)
        return;
    strlcpy(app.service_selected, snap->services[row].name, sizeof app.service_selected);
    sampler_select_service(app.service_selected);
}

/* ------------------------------------------------------------ details -- */

static void details_body(kui_ui *ui, const struct snapshot *snap)
{
    char text[200];
    if (app.service_selected[0] == '\0') {
        kui_text(ui, "Select a service to see its details", KUI_KEY("none"), .width = KUI_GROW,
                 .height = KUI_GROW, .text_align = KUI_CENTER, .color = KUI_TOKEN(KUI_C_TEXT_3));
        return;
    }
    if (strcmp(snap->service_asked, app.service_selected) != 0) {
        kui_text(ui, "Asking initk...", KUI_KEY("asking"), .width = KUI_GROW,
                 .height = KUI_GROW, .text_align = KUI_CENTER, .color = KUI_TOKEN(KUI_C_TEXT_3));
        return;
    }
    if (snap->service_detail_error < 0) {
        if (snap->service_detail_error == -ENOENT)
            snprintf(text, sizeof text, "initk has no service called %s (any more).",
                     app.service_selected);
        else
            snprintf(text, sizeof text, "initk could not be asked about %s: %s.",
                     app.service_selected, error_name(snap->service_detail_error));
        kui_column(ui, KUI_KEY("error"), .width = KUI_GROW, .height = KUI_GROW,
                   .align_y = KUI_CENTER) {
            kui_text(ui, text, KUI_KEY("text"), .width = KUI_GROW, .flags = KUI_WRAP,
                     .text_align = KUI_CENTER, .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
        return;
    }
    const struct init_service_status *st = &snap->service_detail;
    int32_t label_w = 120;
    kui_text(ui, "Service", KUI_KEY("kind"), .width = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
             .color = KUI_TOKEN(KUI_C_TEXT_3));
    kui_text(ui, st->name, KUI_KEY("name"), .width = KUI_GROW, .flags = KUI_WRAP,
             .font = KUI_FONT(KUI_F_SUBTITLE));
    if (st->description[0] != '\0')
        kui_text(ui, st->description, KUI_KEY("description"), .width = KUI_GROW,
                 .flags = KUI_WRAP, .color = KUI_TOKEN(KUI_C_TEXT_2));
    kui_box(ui, .height = KUI_FIXED(8));
    kui_separator(ui);
    kui_box(ui, .height = KUI_FIXED(8));
    enum status color = service_state_status(st->state);
    kui_row(ui, KUI_KEY("state"), .width = KUI_GROW, .height = KUI_FIXED(22),
            .align_y = KUI_CENTER) {
        kui_text(ui, "State", KUI_KEY("label"), .width = KUI_FIXED(label_w),
                 .color = KUI_TOKEN(KUI_C_TEXT_3));
        view_dot(ui, kui_key("dot"), status_token(color));
        kui_text(ui, init_state_text(st->state), KUI_KEY("value"), .width = KUI_GROW,
                 .pad = { .left = 7 }, .font = KUI_FONT(KUI_F_STRONG),
                 .color = KUI_TOKEN(color == STATUS_NONE ? KUI_C_TEXT : status_token(color)));
    }
    init_since_text(st->since_ms, text, sizeof text);
    view_kv(ui, kui_key("since"), label_w, "Since", text, KUI_C_TEXT);
    if (st->why[0] != '\0')
        view_kv(ui, kui_key("why"), label_w, "Why", st->why, KUI_C_TEXT);
    if (st->pid > 0)
        snprintf(text, sizeof text, "pid %ld", (long)st->pid);
    else
        strlcpy(text, "none", sizeof text);
    view_kv(ui, kui_key("process"), label_w, "Process", text, KUI_C_TEXT);
    snprintf(text, sizeof text, "%u", st->restarts);
    view_kv(ui, kui_key("restarts"), label_w, "Restarts", text, KUI_C_TEXT);
    init_last_exit_text(st, text, sizeof text);
    view_kv(ui, kui_key("exit"), label_w, "Last exit", text,
            (st->flags & INIT_SERVICE_EXITED) && st->last_exit != 0 ? KUI_C_WARNING
                                                                    : KUI_C_TEXT);
    view_kv(ui, kui_key("wanted"), label_w, "Should run",
            (st->flags & INIT_SERVICE_WANTED) ? "yes" : "no", KUI_C_TEXT);
    init_flags_text(st->flags, text, sizeof text);
    if (text[0] != '\0')
        view_kv(ui, kui_key("notes"), label_w, "Notes", text, KUI_C_TEXT);
}

static void details(kui_ui *ui, const struct snapshot *snap)
{
    view_card(ui, KUI_KEY("details"), .width = KUI_GROW, .height = KUI_GROW, .gap = 2,
             .name = "What initk says", .pad = { .left = 16, .right = 16, .top = 12,
                                                 .bottom = 12 }) {
        kui_scroll(ui, KUI_KEY("scroll"), .width = KUI_GROW, .height = KUI_GROW) {
            kui_column(ui, KUI_KEY("in"), .width = KUI_GROW, .gap = 2)
                details_body(ui, snap);
        }
    }
}

/* --------------------------------------------------------------- list -- */

struct columns {
    int32_t name, state, notes, restarts;   /* widths; notes 0: not shown */
};

static void cell(kui_ui *ui, uint64_t key, const char *text, int32_t w, enum kui_align align,
                 enum kui_color_token color)
{
    kui_text(ui, text, .key = key, .width = KUI_FIXED(w), .height = KUI_GROW,
             .text_align = align, .pad = { .right = 10 }, .color = KUI_TOKEN(color));
}

static void head_cell(kui_ui *ui, uint64_t key, const char *text, int32_t w,
                      enum kui_align align)
{
    kui_text(ui, text, .key = key, .width = KUI_FIXED(w), .height = KUI_GROW,
             .text_align = align, .pad = { .right = 10 }, .font = KUI_FONT(KUI_F_CAPTION),
             .color = KUI_TOKEN(KUI_C_TEXT_3));
}

static void service_row(kui_ui *ui, uint32_t i, const struct columns *c, bool chosen)
{
    const struct init_service_brief *sv = &app.snap->services[i];
    enum status st = service_state_status(sv->state);
    char notes[96], restarts[16], name[240];
    init_flags_text(sv->flags, notes, sizeof notes);
    snprintf(restarts, sizeof restarts, "%u", sv->restarts);
    snprintf(name, sizeof name, "%s, %s, %u restart%s%s%s", sv->name,
             init_state_text(sv->state), sv->restarts, sv->restarts == 1 ? "" : "s",
             notes[0] ? ", " : "", notes);
    kui_item(ui, .value = (int32_t)i, KUI_KEY_N("service", i), .checked = chosen, .name = name) {
        kui_row(ui, .width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER,
                .pad = { .left = 8, .right = 4 }) {
            kui_row(ui, KUI_KEY("dot-box"), .width = KUI_FIXED(26), .align_y = KUI_CENTER)
                view_dot(ui, kui_key("dot"), status_token(st));
            cell(ui, kui_key("name"), sv->name, c->name, KUI_START, KUI_C_TEXT);
            cell(ui, kui_key("state"), init_state_text(sv->state), c->state, KUI_START,
                 st == STATUS_OK || st == STATUS_NONE ? KUI_C_TEXT_2 : status_token(st));
            if (c->notes > 0)
                cell(ui, kui_key("notes"), notes, c->notes, KUI_START, KUI_C_TEXT_3);
            kui_box(ui, .width = KUI_GROW);
            cell(ui, kui_key("restarts"), restarts, c->restarts, KUI_END,
                 sv->restarts > 0 ? KUI_C_TEXT : KUI_C_TEXT_3);
        }
    }
}

kui_id services_list_id(void)
{
    static const char *const path[] = { "sm", "body", "content", "page", "services", "two",
                                        "list", "rows" };
    return view_id(path, 8);
}

void services_view(kui_ui *ui)
{
    const struct snapshot *snap = app.snap;
    char text[200];
    const char *why = unavailable(snap, text, sizeof text);
    if (why != NULL) {
        view_note(ui, why);
        return;
    }
    int32_t w = view_page_width();
    bool beside = w >= 760;
    int32_t list_w = beside ? w - w * 38 / 100 - 12 : w;
    struct columns c;
    int32_t inner = list_w - 8 - 8 - 26 - 4;
    c.name = inner >= 520 ? 190 : 140;
    c.state = inner >= 520 ? 150 : 124;
    c.restarts = 64;
    c.notes = inner - c.name - c.state - c.restarts;
    if (c.notes < 80)
        c.notes = 0;
    services_summary(snap->services, snap->service_count, snap->service_total, text,
                     sizeof text);
    int selected = selected_row(snap);
    kui_column(ui, KUI_KEY("services"), .width = KUI_GROW, .height = KUI_GROW, .gap = 4) {
        kui_text(ui, text, KUI_KEY("summary"), .width = KUI_GROW, .height = KUI_FIXED(30),
                 .pad = { .left = 2 }, .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_row(ui, KUI_KEY("two"), .width = KUI_GROW, .height = KUI_GROW,
                .gap = beside ? 12 : 0) {
            view_card(ui, KUI_KEY("list"), .width = KUI_FIXED(list_w), .height = KUI_GROW,
                     .pad = KUI_EDGES(4), .gap = 2) {
                kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .height = KUI_FIXED(HEAD_H - 2),
                        .align_y = KUI_CENTER, .pad = { .left = 34, .right = 4 }) {
                    head_cell(ui, kui_key("name"), "Name", c.name, KUI_START);
                    head_cell(ui, kui_key("state"), "State", c.state, KUI_START);
                    if (c.notes > 0)
                        head_cell(ui, kui_key("notes"), "Notes", c.notes, KUI_START);
                    kui_box(ui, .width = KUI_GROW);
                    head_cell(ui, kui_key("restarts"), "Restarts", c.restarts, KUI_END);
                }
                kui_row(ui, KUI_KEY("line"), .width = KUI_GROW, .pad = { .left = 4, .right = 4 })
                    kui_separator(ui);
                if (snap->service_count == 0) {
                    view_note(ui, "initk has no services");
                } else {
                    struct kui_range in;
                    kui_list(ui, in, KUI_KEY("rows"), .width = KUI_GROW, .height = KUI_GROW,
                             .count = snap->service_count, .item_height = ROW_H,
                             .value = selected, .msg = MSG_SERVICE_ROWS, .name = "Services") {
                        for (uint32_t i = in.first; i < in.first + in.count &&
                                                    i < snap->service_count; i++)
                            service_row(ui, i, &c, (int)i == selected);
                    }
                }
            }
            if (beside)
                details(ui, snap);
        }
        if (!beside)
            kui_column(ui, KUI_KEY("below"), .width = KUI_GROW,
                       .height = KUI_FIXED(view_page_height() * 45 / 100))
                details(ui, snap);
    }
}

/* -------------------------------------------------------------- input -- */

bool services_update(const struct kui_msg *m)
{
    if (m->msg != MSG_SERVICE_ROWS)
        return false;
    if (app.snap != NULL && m->value >= 0)
        select_row(app.snap, (int)m->value);
    return true;
}

void services_copy(void)
{
    const struct snapshot *snap = app.snap;
    if (snap == NULL || app.service_selected[0] == '\0' ||
        strcmp(snap->service_asked, app.service_selected) != 0 ||
        snap->service_detail_error < 0) {
        app_message(true, "Select a service to copy what initk says about it.");
        return;
    }
    const struct init_service_status *st = &snap->service_detail;
    char since[64], last[96], notes[96], text[800];
    init_since_text(st->since_ms, since, sizeof since);
    init_last_exit_text(st, last, sizeof last);
    init_flags_text(st->flags, notes, sizeof notes);
    int n = snprintf(text, sizeof text,
                     "%s: %s\nstate %s since %s%s%s\nprocess %ld, %u restart%s, last exit %s\n"
                     "should run: %s%s%s\n",
                     st->name, st->description, init_state_text(st->state), since,
                     st->why[0] ? ", " : "", st->why, (long)st->pid, st->restarts,
                     st->restarts == 1 ? "" : "s", last,
                     (st->flags & INIT_SERVICE_WANTED) ? "yes" : "no", notes[0] ? "; " : "",
                     notes);
    if (n < 0)
        return;
    app_copy_text(st->name, text, (size_t)n < sizeof text ? (size_t)n : sizeof text - 1);
}
