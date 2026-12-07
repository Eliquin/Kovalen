/*
 * view_services.c - the Services page: every system service initk
 * (process 1) runs, with its state (a coloured dot: ready green;
 * starting, stopping and waiting to restart amber; failed red; stopped
 * grey), its restarts and its notes (critical, protected, session, left
 * out of this boot). Click one, or move with Up/Down, for its details:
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
#define TOP_H   34

static struct look_scrollbar service_bar;

struct services_layout {
    struct gfx_rect list, inner, details;
};

static void services_layout(const struct layout *l, struct services_layout *d)
{
    struct gfx_rect b = l->body;
    int32_t top = b.y + TOP_H;
    int32_t h = b.y + b.h - top;
    if (h < 0) h = 0;
    if (b.w >= 760) {
        int32_t dw = b.w * 38 / 100;
        d->list = gfx_rect_make(b.x, top, b.w - dw - 12, h);
        d->details = gfx_rect_make(b.x + b.w - dw, top, dw, h);
    } else {
        int32_t dh = h * 45 / 100;
        d->list = gfx_rect_make(b.x, top, b.w, h - dh - 10);
        d->details = gfx_rect_make(b.x, top + h - dh, b.w, dh);
    }
    int32_t ih = d->list.h - HEAD_H - 8;
    d->inner = gfx_rect_make(d->list.x + 1, d->list.y + HEAD_H + 4,
                             d->list.w - 2 - LOOK_SCROLLBAR_SIZE, ih > 0 ? ih : 0);
}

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

/* "Label   value" with the value wrapped; returns the height used. */
static int32_t detail_row(struct gfx_surface *s, int32_t x, int32_t y, int32_t w,
                          int32_t label_w, int32_t bottom, const char *label, const char *value,
                          uint32_t color)
{
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x, y, label_w - 8, 20), label,
                     GFX_ALIGN_LEFT, LOOK_TEXT_3);
    int32_t used = gfx_draw_text_wrapped(s, fonts.normal,
                                         gfx_rect_make(x + label_w, y + 2, w - label_w,
                                                       bottom - y),
                                         value, GFX_ALIGN_LEFT, color);
    return used > 18 ? used + 4 : 22;
}

static void draw_details(struct gfx_surface *s, struct gfx_rect r, const struct snapshot *snap)
{
    look_card(s, r);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, gfx_rect_inset(r, 1));
    struct gfx_rect hint = gfx_rect_inset(r, 16);
    char text[160];
    if (app.service_selected[0] == '\0') {
        gfx_draw_text_in(s, fonts.normal, hint, "Select a service to see its details",
                         GFX_ALIGN_CENTER, LOOK_TEXT_3);
        s->clip = saved;
        return;
    }
    if (strcmp(snap->service_asked, app.service_selected) != 0) {
        gfx_draw_text_in(s, fonts.normal, hint, "Asking initk...", GFX_ALIGN_CENTER, LOOK_TEXT_3);
        s->clip = saved;
        return;
    }
    if (snap->service_detail_error < 0) {
        if (snap->service_detail_error == -ENOENT)
            snprintf(text, sizeof text, "initk has no service called %s (any more).",
                     app.service_selected);
        else
            snprintf(text, sizeof text, "initk could not be asked about %s: %s.",
                     app.service_selected, error_name(snap->service_detail_error));
        gfx_draw_text_wrapped(s, fonts.normal, hint, text, GFX_ALIGN_CENTER, LOOK_TEXT_3);
        s->clip = saved;
        return;
    }
    const struct init_service_status *st = &snap->service_detail;
    int32_t x = r.x + 16, y = r.y + 12, w = r.w - 32, bottom = r.y + r.h;
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(x, y, w, 16), "Service", GFX_ALIGN_LEFT,
                     LOOK_TEXT_3);
    y += 18;
    y += gfx_draw_text_wrapped(s, fonts.medium, gfx_rect_make(x, y, w, bottom - y), st->name,
                               GFX_ALIGN_LEFT, LOOK_TEXT) + 4;
    if (st->description[0] != '\0')
        y += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x, y, w, bottom - y),
                                   st->description, GFX_ALIGN_LEFT, LOOK_TEXT_2);
    y += 10;
    look_separator(s, x, y, w);
    y += 10;
    int32_t label_w = w * 40 / 100;
    if (label_w > 120) label_w = 120;

    enum status color = service_state_status(st->state);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x, y, label_w - 8, 20), "State",
                     GFX_ALIGN_LEFT, LOOK_TEXT_3);
    draw_status_dot(s, x + label_w + 5, y + 10, color);
    gfx_draw_text_fit(s, fonts.bold, x + label_w + 16, y + 2, init_state_text(st->state),
                      w - label_w - 16, color == STATUS_NONE ? LOOK_TEXT : status_color(color));
    y += 22;
    init_since_text(st->since_ms, text, sizeof text);
    y += detail_row(s, x, y, w, label_w, bottom, "Since", text, LOOK_TEXT);
    if (st->why[0] != '\0')
        y += detail_row(s, x, y, w, label_w, bottom, "Why", st->why, LOOK_TEXT);
    if (st->pid > 0)
        snprintf(text, sizeof text, "pid %ld", (long)st->pid);
    else
        snprintf(text, sizeof text, "none");
    y += detail_row(s, x, y, w, label_w, bottom, "Process", text, LOOK_TEXT);
    snprintf(text, sizeof text, "%u", st->restarts);
    y += detail_row(s, x, y, w, label_w, bottom, "Restarts", text, LOOK_TEXT);
    init_last_exit_text(st, text, sizeof text);
    y += detail_row(s, x, y, w, label_w, bottom, "Last exit", text,
                    (st->flags & INIT_SERVICE_EXITED) && st->last_exit != 0
                    ? status_color(STATUS_WARN) : LOOK_TEXT);
    y += detail_row(s, x, y, w, label_w, bottom, "Should run",
                    (st->flags & INIT_SERVICE_WANTED) ? "yes" : "no", LOOK_TEXT);
    init_flags_text(st->flags, text, sizeof text);
    if (text[0] != '\0')
        detail_row(s, x, y, w, label_w, bottom, "Notes", text, LOOK_TEXT);
    s->clip = saved;
}

/* --------------------------------------------------------------- list -- */

void services_draw(struct gfx_surface *s, const struct layout *l)
{
    const struct snapshot *snap = app.snap;
    struct gfx_rect b = l->body;
    char text[200];
    const char *why = unavailable(snap, text, sizeof text);
    if (why != NULL) {
        struct gfx_rect r = gfx_rect_make(b.x + 40, b.y + 40, b.w - 80 > 0 ? b.w - 80 : 0,
                                          b.h - 40 > 0 ? b.h - 40 : 0);
        gfx_draw_text_wrapped(s, fonts.normal, r, why, GFX_ALIGN_CENTER, LOOK_TEXT_3);
        return;
    }
    struct services_layout d;
    services_layout(l, &d);
    services_summary(snap->services, snap->service_count, snap->service_total, text,
                     sizeof text);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(b.x + 14, b.y, b.w - 28, 30), text,
                     GFX_ALIGN_LEFT, LOOK_TEXT_2);

    struct gfx_rect list = d.list, inner = d.inner;
    look_card(s, list);
    int32_t x_name = inner.x + 30, x_restarts = inner.x + inner.w - 70;
    int32_t x_state = x_name + (inner.w >= 520 ? 190 : 140);
    int32_t x_notes = x_state + 150;
    bool notes = x_notes + 80 <= x_restarts;
    if (!notes)
        x_notes = x_restarts;
    int32_t hy = list.y + 4 + (HEAD_H - fonts.small->line_height) / 2;
    gfx_draw_text(s, fonts.small, x_name, hy, "Name", LOOK_TEXT_3);
    gfx_draw_text(s, fonts.small, x_state, hy, "State", LOOK_TEXT_3);
    if (notes)
        gfx_draw_text(s, fonts.small, x_notes, hy, "Notes", LOOK_TEXT_3);
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(x_restarts, list.y + 4, 60, HEAD_H),
                     "Restarts", GFX_ALIGN_RIGHT, LOOK_TEXT_3);
    look_separator(s, list.x + 8, list.y + HEAD_H + 2, list.w - 16);

    int64_t total = (int64_t)snap->service_count * ROW_H;
    scroll_by(&app.services_scroll, 0, total, inner.h);
    int selected = selected_row(snap);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, inner);
    for (uint32_t i = (uint32_t)(app.services_scroll / ROW_H); i < snap->service_count; i++) {
        int32_t y = inner.y + (int32_t)((int64_t)i * ROW_H - app.services_scroll);
        if (y >= inner.y + inner.h)
            break;
        const struct init_service_brief *sv = &snap->services[i];
        struct gfx_rect rr = gfx_rect_make(inner.x + 4, y, inner.w - 8, ROW_H - 2);
        if ((int)i == selected)
            gfx_fill_round_rect(s, rr, 5, COLOR_SELECTED);
        else if ((int)i == app.service_hover)
            gfx_fill_round_rect(s, rr, 5, LOOK_HOVER);
        int32_t ty = y + (ROW_H - 2 - fonts.normal->line_height) / 2;
        enum status st = service_state_status(sv->state);
        draw_status_dot(s, inner.x + 16, y + (ROW_H - 2) / 2, st);
        gfx_draw_text_fit(s, fonts.normal, x_name, ty, sv->name, x_state - x_name - 10,
                          LOOK_TEXT);
        gfx_draw_text_fit(s, fonts.normal, x_state, ty, init_state_text(sv->state),
                          x_notes - x_state - 10,
                          st == STATUS_OK || st == STATUS_NONE ? LOOK_TEXT_2 : status_color(st));
        if (notes) {
            init_flags_text(sv->flags, text, sizeof text);
            gfx_draw_text_fit(s, fonts.normal, x_notes, ty, text, x_restarts - x_notes - 10,
                              LOOK_TEXT_3);
        }
        snprintf(text, sizeof text, "%u", sv->restarts);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x_restarts, y, 60, ROW_H - 2), text,
                         GFX_ALIGN_RIGHT, sv->restarts > 0 ? LOOK_TEXT : LOOK_TEXT_3);
    }
    if (snap->service_count == 0)
        gfx_draw_text_in(s, fonts.normal, inner, "initk has no services", GFX_ALIGN_CENTER,
                         LOOK_TEXT_3);
    s->clip = saved;
    service_bar.rect = gfx_rect_make(list.x + list.w - LOOK_SCROLLBAR_SIZE - 2, inner.y,
                                     LOOK_SCROLLBAR_SIZE, inner.h);
    service_bar.vertical = true;
    service_bar.total = total;
    service_bar.visible = inner.h;
    service_bar.position = app.services_scroll;
    look_scrollbar_draw(s, &service_bar);

    draw_details(s, d.details, snap);
}

/* -------------------------------------------------------------- input -- */

static void ensure_visible(const struct services_layout *d, int row)
{
    if (row < 0)
        return;
    int64_t top = (int64_t)row * ROW_H;
    if (top < app.services_scroll)
        app.services_scroll = top;
    else if (top + ROW_H > app.services_scroll + d->inner.h)
        app.services_scroll = top + ROW_H - d->inner.h;
    if (app.services_scroll < 0)
        app.services_scroll = 0;
}

bool services_pointer(const struct layout *l, const struct input_event *e)
{
    const struct snapshot *snap = app.snap;
    char text[200];
    if (unavailable(snap, text, sizeof text) != NULL)
        return false;
    struct services_layout d;
    services_layout(l, &d);
    int64_t total = (int64_t)snap->service_count * ROW_H;
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool released = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool changed = false;
    if (app.dragging) {
        if (released) {
            app.dragging = false;
            service_bar.pressed = false;
            return true;
        }
        int64_t pos = look_scrollbar_position_at(&service_bar, e->y - app.drag_offset);
        return scroll_by(&app.services_scroll, pos - app.services_scroll, total, d.inner.h);
    }
    if (e->wheel != 0 && gfx_rect_contains(d.list, e->x, e->y))
        return scroll_by(&app.services_scroll, -(int64_t)e->wheel * ROW_H * 3, total,
                         d.inner.h);
    enum look_scroll_part part = look_scrollbar_hit(&service_bar, e->x, e->y);
    if (part != service_bar.hot) {
        service_bar.hot = part;
        changed = true;
    }
    if (pressed && part != LOOK_SCROLL_NONE) {
        if (part == LOOK_SCROLL_THUMB) {
            app.dragging = true;
            service_bar.pressed = true;
            app.drag_offset = e->y - look_scrollbar_thumb(&service_bar).y;
        } else {
            scroll_by(&app.services_scroll, part == LOOK_SCROLL_PAGE_BACK ? -d.inner.h
                                                                          : d.inner.h,
                      total, d.inner.h);
        }
        return true;
    }
    int hover = -1;
    if (gfx_rect_contains(d.inner, e->x, e->y)) {
        int64_t at = (int64_t)(e->y - d.inner.y) + app.services_scroll;
        if (at >= 0 && at / ROW_H < (int64_t)snap->service_count)
            hover = (int)(at / ROW_H);
    }
    if (hover != app.service_hover) {
        app.service_hover = hover;
        changed = true;
    }
    if (pressed && hover >= 0 && hover != selected_row(snap)) {
        select_row(snap, hover);
        changed = true;
    }
    return changed;
}

bool services_key(const struct layout *l, const struct input_event *e)
{
    const struct snapshot *snap = app.snap;
    char text[200];
    if (unavailable(snap, text, sizeof text) != NULL || snap->service_count == 0)
        return false;
    struct services_layout d;
    services_layout(l, &d);
    int page = d.inner.h / ROW_H - 1;
    if (page < 1) page = 1;
    int last = (int)snap->service_count - 1;
    int sel = selected_row(snap);
    switch (e->key) {
    case KEY_DOWN:      sel = sel < 0 ? 0 : sel + 1; break;
    case KEY_UP:        sel = sel <= 0 ? 0 : sel - 1; break;
    case KEY_PAGE_DOWN: sel = sel < 0 ? 0 : sel + page; break;
    case KEY_PAGE_UP:   sel = sel - page; break;
    case KEY_HOME:      sel = 0; break;
    case KEY_END:       sel = last; break;
    default:            return false;
    }
    if (sel > last) sel = last;
    if (sel < 0) sel = 0;
    if (sel == selected_row(snap))
        return false;
    select_row(snap, sel);
    ensure_visible(&d, sel);
    return true;
}
