/*
 * view_events.c - the Events page, newest first: each time a sensor left
 * its range (or came back) - when, which sensor, from which status to
 * which, and the value then - and, among them by time, what the kernel
 * watchdog noticed (throttling, machine checks, lockups, hung threads,
 * interrupt storms, NVMe warnings: its own line of text). Reset (top
 * bar) starts the sensor log again; the watchdog's are since boot.
 */
#include "sysmon.h"

#define ROW_H 30
#define HEAD_H 28

/* Row k (newest first) of the merged list: a sensor event (*wd = NULL)
 * or a watchdog one. Both lists are oldest first; merge by uptime. */
static const struct event *row_at(const struct snapshot *snap, uint32_t k,
                                  const struct wd_event **wd)
{
    int64_t i = (int64_t)snap->event_count - 1, j = (int64_t)snap->wd_count - 1;
    for (uint32_t n = 0;; n++) {
        bool take_wd;
        if (i < 0)
            take_wd = true;
        else if (j < 0)
            take_wd = false;
        else
            take_wd = snap->wd_events[j].uptime_ms > snap->events[i].uptime_ms;
        if (n == k) {
            *wd = take_wd ? &snap->wd_events[j] : NULL;
            return take_wd ? NULL : &snap->events[i];
        }
        if (take_wd)
            j--;
        else
            i--;
    }
}

static enum kui_color_token wd_token(uint32_t kind)
{
    switch (kind) {
    case HWINFO_WD_LOCKUP: case HWINFO_WD_HUNG:
        return KUI_C_DANGER;
    case HWINFO_WD_MCE: case HWINFO_WD_STORM: case HWINFO_WD_NVME:
        return KUI_C_WARNING;
    default:
        return KUI_C_TEXT_2;
    }
}

struct event_columns {
    int32_t time, up, name, change, value;      /* widths; up 0: not shown */
};

static void columns_of(int32_t w, struct event_columns *c)
{
    c->time = 90;
    c->up = 110;
    c->change = 210;
    c->value = 140;
    c->name = w - c->time - c->up - c->change - c->value - 20;
    if (c->name < 160) {                /* narrow: no uptime column */
        c->name += c->up;
        c->up = 0;
    }
    if (c->name < 80)
        c->name = 80;
}

static void cell(kui_ui *ui, uint64_t key, const char *text, int32_t w,
                 enum kui_font_token font, enum kui_color_token color)
{
    kui_text(ui, text, .key = key, .width = KUI_FIXED(w), .height = KUI_GROW,
             .pad = { .right = 8 }, .font = KUI_FONT(font), .color = KUI_TOKEN(color));
}

static void event_row(kui_ui *ui, uint32_t k, const struct event_columns *c)
{
    const struct snapshot *snap = app.snap;
    const struct wd_event *wd;
    const struct event *ev = row_at(snap, k, &wd);
    char time[32], up[48], name[320];
    struct date_time dt;
    if (wd != NULL) {
        /* Its clock time from the snapshot's: uptimes are the same clock. */
        int64_t ago = snap->uptime_ms > wd->uptime_ms
            ? (int64_t)((snap->uptime_ms - wd->uptime_ms) / 1000) : 0;
        time_from_unix(snap->unix_time > ago ? snap->unix_time - ago : 0, &dt);
        format_duration(wd->uptime_ms, up, sizeof up);
    } else {
        time_from_unix(ev->unix_time > 0 ? ev->unix_time : 0, &dt);
        format_duration(ev->uptime_ms, up, sizeof up);
    }
    snprintf(time, sizeof time, "%02u:%02u:%02u", dt.hour, dt.minute, dt.second);
    if (wd != NULL)
        snprintf(name, sizeof name, "%s, %s: %s", time, wd_kind_name(wd->kind), wd->text);
    else
        snprintf(name, sizeof name, "%s, %s: %s to %s", time, ev->name,
                 status_name((enum status)ev->from), status_name((enum status)ev->to));
    kui_item(ui, .value = (int32_t)k, KUI_KEY_N("event", k), .name = name) {
        kui_row(ui, .width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER,
                .pad = { .left = 8 }) {
            cell(ui, kui_key("time"), time, c->time, KUI_F_MONO, KUI_C_TEXT_2);
            if (c->up > 0)
                cell(ui, kui_key("up"), up, c->up, KUI_F_BODY, KUI_C_TEXT_3);
            if (wd != NULL) {
                int32_t kind_w = view_text_width(ui, KUI_F_STRONG, wd_kind_name(wd->kind)) + 10;
                kui_text(ui, wd_kind_name(wd->kind), KUI_KEY("kind"), .width = KUI_FIXED(kind_w),
                         .font = KUI_FONT(KUI_F_STRONG), .color = KUI_TOKEN(wd_token(wd->kind)));
                kui_text(ui, wd->text, KUI_KEY("text"), .width = KUI_GROW);
            } else {
                char value[48];
                format_value((enum unit)ev->unit, ev->value, value, sizeof value);
                cell(ui, kui_key("name"), ev->name, c->name, KUI_F_BODY, KUI_C_TEXT);
                kui_row(ui, KUI_KEY("change"), .width = KUI_FIXED(c->change), .height = KUI_GROW,
                        .align_y = KUI_CENTER, .gap = 6) {
                    view_dot(ui, kui_key("from-dot"), status_token((enum status)ev->from));
                    kui_text(ui, status_name((enum status)ev->from), KUI_KEY("from"),
                             .color = KUI_TOKEN(KUI_C_TEXT_2));
                    kui_text(ui, "\xE2\x86\x92", KUI_KEY("arrow"),
                             .color = KUI_TOKEN(KUI_C_TEXT_3));
                    view_dot(ui, kui_key("to-dot"), status_token((enum status)ev->to));
                    kui_text(ui, status_name((enum status)ev->to), KUI_KEY("to"),
                             .color = KUI_TOKEN(status_token((enum status)ev->to)));
                }
                cell(ui, kui_key("value"), value, c->value, KUI_F_STRONG, KUI_C_TEXT);
            }
        }
    }
}

void events_view(kui_ui *ui)
{
    const struct snapshot *snap = app.snap;
    if (snap == NULL) {
        view_note(ui, "Measuring...");
        return;
    }
    char text[200];
    uint32_t rows = snap->event_count + snap->wd_count;
    if (snap->wd_count > 0)
        snprintf(text, sizeof text, "%u sensor event%s since the start or the last reset; "
                 "%u from the kernel watchdog since boot.", snap->event_count,
                 snap->event_count == 1 ? "" : "s", snap->wd_count);
    else if (snap->events_total > snap->event_count)
        snprintf(text, sizeof text, "The newest %u of %lu events since the start or the last "
                 "reset.", snap->event_count, (unsigned long)snap->events_total);
    else
        snprintf(text, sizeof text, "%u event%s since the start or the last reset.",
                 snap->event_count, snap->event_count == 1 ? "" : "s");
    struct event_columns c;
    columns_of(view_page_width(), &c);
    kui_column(ui, KUI_KEY("events"), .width = KUI_GROW, .height = KUI_GROW, .gap = 2) {
        kui_text(ui, text, KUI_KEY("summary"), .width = KUI_GROW, .height = KUI_FIXED(30),
                 .pad = { .left = 2 }, .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .height = KUI_FIXED(HEAD_H - 1),
                .pad = { .left = 8 }) {
            cell(ui, kui_key("time"), "Time", c.time, KUI_F_CAPTION, KUI_C_TEXT_3);
            if (c.up > 0)
                cell(ui, kui_key("up"), "Since start", c.up, KUI_F_CAPTION, KUI_C_TEXT_3);
            cell(ui, kui_key("name"), "Sensor or watchdog", c.name, KUI_F_CAPTION, KUI_C_TEXT_3);
            cell(ui, kui_key("change"), "Change", c.change, KUI_F_CAPTION, KUI_C_TEXT_3);
            cell(ui, kui_key("value"), "Value", c.value, KUI_F_CAPTION, KUI_C_TEXT_3);
        }
        kui_separator(ui);
        if (rows == 0) {
            view_note(ui, snap->wd_valid ? "No sensor has left its range; the kernel watchdog "
                                           "has noticed nothing."
                                         : "No sensor has left its range.");
        } else {
            struct kui_range in;
            kui_list(ui, in, KUI_KEY("rows"), .width = KUI_GROW, .height = KUI_GROW,
                     .count = rows, .item_height = ROW_H, .value = -1, .name = "Events") {
                for (uint32_t k = in.first; k < in.first + in.count && k < rows; k++)
                    event_row(ui, k, &c);
            }
        }
    }
}
