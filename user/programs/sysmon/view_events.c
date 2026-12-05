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

static int64_t events_total;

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

static uint32_t wd_color(uint32_t kind)
{
    switch (kind) {
    case HWINFO_WD_LOCKUP: case HWINFO_WD_HUNG:
        return status_color(STATUS_BAD);
    case HWINFO_WD_MCE: case HWINFO_WD_STORM: case HWINFO_WD_NVME:
        return status_color(STATUS_WARN);
    default:
        return LOOK_TEXT_2;
    }
}

void events_draw(struct gfx_surface *s, const struct layout *l)
{
    if (app.snap == NULL) {
        gfx_draw_text_in(s, fonts.normal, l->body, "Measuring...", GFX_ALIGN_CENTER, LOOK_TEXT_3);
        return;
    }
    const struct snapshot *snap = app.snap;
    struct gfx_rect b = l->body;
    char text[160];
    uint32_t rows = snap->event_count + snap->wd_count;
    if (snap->wd_count > 0)
        snprintf(text, sizeof text, "%u sensor event%s since the start or the last reset; "
                 "%u from the kernel watchdog since boot.", snap->event_count,
                 snap->event_count == 1 ? "" : "s", snap->wd_count);
    else if (snap->events_total > snap->event_count)
        snprintf(text, sizeof text, "The newest %u of %lu events since the start or the last reset.",
                 snap->event_count, (unsigned long)snap->events_total);
    else
        snprintf(text, sizeof text, "%u event%s since the start or the last reset.",
                 snap->event_count, snap->event_count == 1 ? "" : "s");
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(b.x + 14, b.y, b.w - 28, 30), text,
                     GFX_ALIGN_LEFT, LOOK_TEXT_2);
    struct gfx_rect head = gfx_rect_make(b.x, b.y + 34, b.w, HEAD_H);
    struct gfx_rect list = gfx_rect_make(b.x, head.y + HEAD_H, b.w, b.y + b.h - head.y - HEAD_H);
    if (list.h < 0) list.h = 0;
    int32_t x_time = b.x + 14, x_up = x_time + 90, x_name = x_up + 110;
    int32_t x_change = b.x + b.w - 360, x_value = b.x + b.w - 150;
    if (x_change < x_name + 160) {          /* narrow: no uptime column */
        x_name = x_up;
        x_up = -1;
    }
    gfx_draw_text(s, fonts.small, x_time, head.y + 6, "Time", LOOK_TEXT_3);
    if (x_up >= 0)
        gfx_draw_text(s, fonts.small, x_up, head.y + 6, "Since start", LOOK_TEXT_3);
    gfx_draw_text(s, fonts.small, x_name, head.y + 6, "Sensor or watchdog", LOOK_TEXT_3);
    gfx_draw_text(s, fonts.small, x_change, head.y + 6, "Change", LOOK_TEXT_3);
    gfx_draw_text(s, fonts.small, x_value, head.y + 6, "Value", LOOK_TEXT_3);
    look_separator(s, head.x + 8, head.y + HEAD_H - 1, head.w - 16);

    events_total = (int64_t)rows * ROW_H + (list.y - b.y) + 8;
    int64_t list_total = (int64_t)rows * ROW_H;
    scroll_by(&app.events_scroll, 0, list_total, list.h);
    if (rows == 0) {
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(list.x, list.y, list.w, 80),
                         snap->wd_valid ? "No sensor has left its range; the kernel watchdog "
                         "has noticed nothing." : "No sensor has left its range.",
                         GFX_ALIGN_CENTER, LOOK_TEXT_3);
        return;
    }
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, list);
    for (uint32_t k = 0; k < rows; k++) {
        int32_t y = list.y + (int32_t)((int64_t)k * ROW_H - app.events_scroll);
        if (y + ROW_H < list.y)
            continue;
        if (y >= list.y + list.h)
            break;
        const struct wd_event *wd;
        const struct event *ev = row_at(snap, k, &wd);
        int32_t ty = y + (ROW_H - fonts.normal->line_height) / 2;
        if (k % 2 == 1)
            gfx_fill_rect(s, gfx_rect_make(b.x + 6, y, b.w - 12, ROW_H),
                          gfx_rgba(0xFF, 0xFF, 0xFF, 0x06));
        struct date_time dt;
        if (wd != NULL) {
            /* Its clock time from the snapshot's: uptimes are the same clock. */
            int64_t ago = snap->uptime_ms > wd->uptime_ms
                ? (int64_t)((snap->uptime_ms - wd->uptime_ms) / 1000) : 0;
            time_from_unix(snap->unix_time > ago ? snap->unix_time - ago : 0, &dt);
            snprintf(text, sizeof text, "%02u:%02u:%02u", dt.hour, dt.minute, dt.second);
            gfx_draw_text(s, fonts.mono, x_time, ty, text, LOOK_TEXT_2);
            if (x_up >= 0) {
                format_duration(wd->uptime_ms, text, sizeof text);
                gfx_draw_text_fit(s, fonts.normal, x_up, ty, text, x_name - x_up - 8, LOOK_TEXT_3);
            }
            int32_t cx = gfx_draw_text(s, fonts.bold, x_name, ty, wd_kind_name(wd->kind),
                                       wd_color(wd->kind));
            gfx_draw_text_fit(s, fonts.normal, cx + 10, ty, wd->text, b.x + b.w - cx - 22,
                              LOOK_TEXT);
            continue;
        }
        time_from_unix(ev->unix_time > 0 ? ev->unix_time : 0, &dt);
        snprintf(text, sizeof text, "%02u:%02u:%02u", dt.hour, dt.minute, dt.second);
        gfx_draw_text(s, fonts.mono, x_time, ty, text, LOOK_TEXT_2);
        if (x_up >= 0) {
            format_duration(ev->uptime_ms, text, sizeof text);
            gfx_draw_text_fit(s, fonts.normal, x_up, ty, text, x_name - x_up - 8, LOOK_TEXT_3);
        }
        gfx_draw_text_fit(s, fonts.normal, x_name, ty, ev->name, x_change - x_name - 12, LOOK_TEXT);
        int32_t cx = x_change;
        draw_status_dot(s, cx + 5, y + ROW_H / 2 - 1, (enum status)ev->from);
        cx = gfx_draw_text(s, fonts.normal, cx + 14, ty, status_name((enum status)ev->from),
                           LOOK_TEXT_2);
        cx = gfx_draw_text(s, fonts.normal, cx + 6, ty, "\xE2\x86\x92", LOOK_TEXT_3);
        draw_status_dot(s, cx + 11, y + ROW_H / 2 - 1, (enum status)ev->to);
        gfx_draw_text_fit(s, fonts.normal, cx + 20, ty, status_name((enum status)ev->to),
                          x_value - cx - 28, status_color((enum status)ev->to));
        format_value((enum unit)ev->unit, ev->value, text, sizeof text);
        gfx_draw_text_fit(s, fonts.bold, x_value, ty, text, b.x + b.w - x_value - 12, LOOK_TEXT);
    }
    s->clip = saved;
    struct look_scrollbar bar = {
        .rect = gfx_rect_make(list.x + list.w - LOOK_SCROLLBAR_SIZE, list.y, LOOK_SCROLLBAR_SIZE,
                              list.h),
        .vertical = true, .total = list_total, .visible = list.h, .position = app.events_scroll,
    };
    look_scrollbar_draw(s, &bar);
}

bool events_pointer(const struct layout *l, const struct input_event *e)
{
    int64_t list_h = l->body.h - 34 - HEAD_H;
    if (e->wheel == 0 || !gfx_rect_contains(l->body, e->x, e->y))
        return false;
    int64_t list_total = events_total - (34 + HEAD_H) - 8;
    return scroll_by(&app.events_scroll, -(int64_t)e->wheel * ROW_H * 2, list_total, list_h);
}
