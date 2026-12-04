/*
 * views.c - drawing the Calendar app: the tool bar, the month, week and
 * day views, the search results and the message banner.
 *
 *  [Today] [<] [>]  December 2026            [Month|Week|Day] [Search..] [+ New event]
 *  ---------------------------------------------------------------------------------
 *   Wk  Mon     Tue     Wed     Thu     Fri     Sat     Sun
 *   49  30      1       2       3      (4)      5       6        <- today in a circle
 *               . 09:00 Standup        Holiday                   <- events as chips
 *
 * The whole window is painted at once whenever something changes (it is
 * small, and nothing animates). While painting, every clickable thing is
 * recorded as a TARGET with the rectangle it was drawn in (target_add);
 * a click is then looked up in that list, so what you click is exactly
 * what you see - there is no second copy of the layout to get wrong.
 */
#include "calapp.h"

#define OCC_MAX     600                 /* occurrences shown in one view   */
#define CHIP_H      18
#define BANNER_H    30
#define HEADER_H    48                  /* week view: the days' names      */
#define ALLDAY_ROW  22

/* The colours of weekends and of today's column, a step off the window. */
#define WEEKEND_TINT    gfx_rgba(0x00, 0x00, 0x00, 0x22)
#define TODAY_TINT      gfx_rgba(0x2D, 0x7D, 0xD2, 0x16)
#define NOW_LINE        gfx_rgb(0xE5, 0x4B, 0x4B)

static struct cal_occurrence occ[OCC_MAX];

uint32_t event_color(int color)
{
    uint32_t c = cal_color_rgb(color);
    return gfx_rgb(c >> 16, (c >> 8) & 0xFF, c & 0xFF);
}

static bool weekend(int64_t day)
{
    return cal_weekday_of_day(day) >= 6;
}

static int64_t today_day(void)
{
    return cal_day_number(app.today);
}

static int32_t banner_height(void)
{
    if (app.message[0] != '\0')
        return BANNER_H;
    if (!app.banner_closed && (app.store.skipped > 0 || app.load_error < 0))
        return BANNER_H;
    return 0;
}

/* "14:00-15:00" (with an en dash), or "All day". */
static void time_range(const struct cal_event *e, char *out, size_t size)
{
    if (e->start == CAL_ALL_DAY) {
        strlcpy(out, "All day", size);
        return;
    }
    char a[6], b[6];
    cal_format_time(e->start, a);
    cal_format_time(e->end, b);
    snprintf(out, size, "%s\xE2\x80\x93%s", a, b);
}

/* ------------------------------------------------------------ tool bar -- */

static unsigned hot(enum target_kind kind, int index)
{
    return app.hover.kind == kind && app.hover.index == index ? LOOK_HOT : 0;
}

static void title_text(char *out, size_t size)
{
    if (app.search.length > 0) {
        strlcpy(out, "Search", size);
        return;
    }
    if (app.view == VIEW_MONTH) {
        snprintf(out, size, "%s %d", cal_month_name(app.selected.month), (int)app.selected.year);
    } else if (app.view == VIEW_WEEK) {
        struct cal_date a = calapp_week_start(app.selected), b = cal_add_days(a, 6);
        if (a.year != b.year)
            snprintf(out, size, "%u %s %d \xE2\x80\x93 %u %s %d", a.day, cal_month_short(a.month),
                     (int)a.year, b.day, cal_month_short(b.month), (int)b.year);
        else
            snprintf(out, size, "%u %s \xE2\x80\x93 %u %s %d", a.day, cal_month_short(a.month),
                     b.day, cal_month_short(b.month), (int)b.year);
    } else {
        /* "Fri 4 December 2026": the header below says "Friday". */
        snprintf(out, size, "%s %u %s %d", cal_weekday_short(cal_weekday(app.selected)),
                 app.selected.day, cal_month_name(app.selected.month), (int)app.selected.year);
    }
}

static void draw_toolbar(struct gfx_surface *s)
{
    int32_t w = s->width;
    gfx_fill_rect(s, gfx_rect_make(0, 0, w, TOOLBAR_H), LOOK_TOOLBAR);
    look_separator(s, 0, TOOLBAR_H - 1, w);
    int32_t y = (TOOLBAR_H - LOOK_BUTTON_H) / 2;

    struct gfx_rect r = gfx_rect_make(12, y, look_button_width("Today"), LOOK_BUTTON_H);
    look_button(s, r, "Today", LOOK_BUTTON_NORMAL, hot(T_TODAY, 0));
    target_add(T_TODAY, 0, 0, 0, r);
    int32_t x = r.x + r.w + 6;
    for (int side = 0; side < 2; side++) {
        struct gfx_rect a = gfx_rect_make(x, y, 30, LOOK_BUTTON_H);
        enum target_kind k = side == 0 ? T_PREV : T_NEXT;
        uint32_t ink = look_button(s, a, NULL, LOOK_BUTTON_FLAT, hot(k, 0));
        look_chevron(s, (float)a.x + 15.0f, (float)a.y + 15.0f, side == 0 ? 2 : 3, ink);
        target_add(k, 0, 0, 0, a);
        x += 32;
    }

    /* From the right: + New event, the search box, the view tabs. */
    int32_t right = w - 12;
    int32_t nw = look_button_width("+ New event");
    struct gfx_rect n = gfx_rect_make(right - nw, y, nw, LOOK_BUTTON_H);
    look_button(s, n, "+ New event", LOOK_BUTTON_PRIMARY, hot(T_NEW, 0));
    target_add(T_NEW, 0, 0, 0, n);
    int32_t sw = w >= 900 ? 200 : w >= 760 ? 150 : 110;
    struct gfx_rect sr = gfx_rect_make(n.x - 10 - sw, y, sw, LOOK_FIELD_H);
    field_draw(s, sr, &app.search, "Search events",
               (app.search_focus && !app.editor.open ? LOOK_FOCUS : 0) | hot(T_SEARCH, 0));
    target_add(T_SEARCH, 0, 0, 0, sr);
    static const char *const names[VIEW_COUNT] = { "Month", "Week", "Day" };
    int32_t tx = sr.x - 12 - 3 * 62;
    for (int v = 0; v < VIEW_COUNT; v++) {
        struct gfx_rect t = gfx_rect_make(tx + v * 62, y, 60, LOOK_BUTTON_H);
        look_tab(s, t, names[v],
                 (app.view == (enum view)v && app.search.length == 0 ? LOOK_ON : 0) | hot(T_VIEW, v));
        target_add(T_VIEW, v, 0, 0, t);
    }

    char title[80];
    title_text(title, sizeof title);
    int32_t title_w = tx - 16 - (x + 8);
    if (title_w > 40)
        gfx_draw_text_in(s, look_font(LOOK_FONT_TITLE), gfx_rect_make(x + 8, 0, title_w, TOOLBAR_H),
                         title, GFX_ALIGN_LEFT, LOOK_TEXT);
}

/* ---------------------------------------------------------- month view -- */

/* An event in a month cell or the all-day strip: a coloured pill (all
 * day) or a dot with the time (timed). */
static void draw_chip(struct gfx_surface *s, struct gfx_rect r, const struct cal_event *e,
                      int64_t day, bool faded)
{
    uint32_t color = event_color(e->color);
    const struct gfx_font *f = look_font(LOOK_FONT_SMALL);
    bool is_hot = app.hover.kind == T_EVENT && app.hover.id == e->id && app.hover.day == day;
    if (e->start == CAL_ALL_DAY) {
        gfx_fill_round_rect(s, r, 4, gfx_with_alpha(color, faded ? 0x60 : is_hot ? 0xFF : 0xD0));
        gfx_draw_text_in(s, f, gfx_rect_make(r.x + 6, r.y, r.w - 10, r.h), e->title,
                         GFX_ALIGN_LEFT, LOOK_TEXT);
        return;
    }
    if (is_hot)
        gfx_fill_round_rect(s, r, 4, LOOK_HOVER);
    gfx_fill_circle(s, (float)r.x + 7.0f, (float)r.y + (float)r.h / 2.0f, 3.5f, color);
    char text[CAL_TITLE_MAX + 8], at[6];
    cal_format_time(e->start, at);
    snprintf(text, sizeof text, "%s %s", at, e->title);
    gfx_draw_text_in(s, f, gfx_rect_make(r.x + 14, r.y, r.w - 16, r.h), text, GFX_ALIGN_LEFT,
                     faded ? LOOK_TEXT_3 : LOOK_TEXT_2);
}

static void draw_month(struct gfx_surface *s, struct gfx_rect body)
{
    int32_t wn = app.week_numbers ? 34 : 0;
    int rows = cal_grid_rows(app.selected.year, app.selected.month);
    int32_t cell_w = (body.w - 16 - wn) / 7;
    int32_t gx = body.x + 8 + wn, gy = body.y + 30;
    int32_t cell_h = (body.h - 30 - 8) / rows;
    if (cell_h < 24)
        cell_h = 24;
    const struct gfx_font *small = look_font(LOOK_FONT_SMALL);

    /* The weekday names (and the week-number column's "Wk"). */
    for (int i = 0; i < 7; i++)
        gfx_draw_text_in(s, small, gfx_rect_make(gx + i * cell_w, body.y + 4, cell_w, 24),
                         cal_weekday_short(i + 1), GFX_ALIGN_CENTER,
                         i >= 5 ? LOOK_TEXT_3 : LOOK_TEXT_2);
    struct gfx_rect wk = gfx_rect_make(body.x + 6, body.y + 6, app.week_numbers ? wn : 28, 20);
    look_hover(s, wk, 5, hot(T_WEEK_NUMBERS, 0));
    gfx_draw_text_in(s, small, wk, app.week_numbers ? "Wk" : "#", GFX_ALIGN_CENTER, LOOK_TEXT_3);
    target_add(T_WEEK_NUMBERS, 0, 0, 0, wk);

    struct cal_date start = cal_grid_start(app.selected.year, app.selected.month);
    int64_t first = cal_day_number(start), last = first + rows * 7 - 1;
    int total = cal_occurrences(app.store.events, app.store.count, first, last, occ, OCC_MAX);
    if (total > OCC_MAX)
        total = OCC_MAX;
    int64_t today = today_day(), selected = cal_day_number(app.selected);
    int next = 0;                       /* occ is sorted by day            */

    for (int cell = 0; cell < rows * 7; cell++) {
        int64_t day = first + cell;
        struct cal_date d = cal_from_day_number(day);
        bool this_month = d.month == app.selected.month;
        struct gfx_rect r = gfx_rect_make(gx + (cell % 7) * cell_w, gy + (cell / 7) * cell_h,
                                          cell_w, cell_h);
        if (weekend(day))
            gfx_fill_rect(s, r, WEEKEND_TINT);
        gfx_draw_rect(s, r, 1, gfx_rgba(0x80, 0x80, 0x80, 0x28));
        target_add(T_DAY, 0, day, 0, r);
        if (day == selected) {
            struct gfx_rect in = gfx_rect_inset(r, 2);
            gfx_fill_round_rect(s, in, 6, gfx_rgba(0xFF, 0xFF, 0xFF, 0x10));
            gfx_draw_round_rect(s, in, 6, 1, LOOK_ACCENT);
        } else if (app.hover.kind == T_DAY && app.hover.day == day) {
            gfx_fill_round_rect(s, gfx_rect_inset(r, 2), 6, gfx_rgba(0xFF, 0xFF, 0xFF, 0x08));
        }
        if (cell % 7 == 0 && app.week_numbers) {
            char wn_text[4];
            snprintf(wn_text, sizeof wn_text, "%d", cal_iso_week(d, NULL));
            gfx_draw_text_in(s, small, gfx_rect_make(body.x + 6, r.y + 6, wn - 6, 18), wn_text,
                             GFX_ALIGN_CENTER, LOOK_TEXT_3);
        }
        char num[4];
        snprintf(num, sizeof num, "%u", d.day);
        struct gfx_rect nr = gfx_rect_make(r.x + 6, r.y + 5, 24, 22);
        if (day == today) {
            gfx_fill_circle(s, (float)nr.x + 12.0f, (float)nr.y + 11.0f, 11.0f, LOOK_ACCENT);
            gfx_draw_text_in(s, look_font(LOOK_FONT_BOLD), nr, num, GFX_ALIGN_CENTER, LOOK_TEXT);
        } else {
            uint32_t ink = !this_month ? LOOK_DISABLED : weekend(day) ? LOOK_TEXT_2 : LOOK_TEXT;
            gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL), nr, num, GFX_ALIGN_CENTER, ink);
        }

        /* Its events, as many as fit; then "+N more". */
        while (next < total && occ[next].day < day)
            next++;
        int count = 0;
        while (next + count < total && occ[next + count].day == day)
            count++;
        int fit = (cell_h - 32) / (CHIP_H + 2);
        int shown = count <= fit ? count : fit - 1;
        if (shown < 0)
            shown = 0;
        for (int k = 0; k < shown; k++) {
            const struct cal_occurrence *o = &occ[next + k];
            struct gfx_rect c = gfx_rect_make(r.x + 4, r.y + 30 + k * (CHIP_H + 2), r.w - 8, CHIP_H);
            draw_chip(s, c, o->event, day, !this_month);
            target_add(T_EVENT, 0, day, o->event->id, c);
        }
        if (count > shown) {
            char more[24];
            snprintf(more, sizeof more, shown == 0 ? "%d event%s" : "+%d more", count - shown,
                     shown == 0 && count - shown == 1 ? "" : "s");
            struct gfx_rect m = gfx_rect_make(r.x + 4, r.y + 30 + shown * (CHIP_H + 2), r.w - 8,
                                              CHIP_H);
            if (shown == 0)             /* a tiny cell: next to the number */
                m = gfx_rect_make(r.x + 32, r.y + 7, r.w - 36, CHIP_H);
            look_hover(s, m, 4, app.hover.kind == T_MORE && app.hover.day == day ? LOOK_HOT : 0);
            gfx_draw_text_in(s, small, gfx_rect_make(m.x + 6, m.y, m.w - 8, m.h), more,
                             GFX_ALIGN_LEFT, LOOK_TEXT_2);
            target_add(T_MORE, 0, day, 0, m);
        }
    }
}

/* ------------------------------------------------------ week/day views -- */

void grid_layout(struct gfx_surface *s, struct grid *g)
{
    g->days = app.view == VIEW_DAY ? 1 : 7;
    g->first = cal_day_number(app.view == VIEW_DAY ? app.selected : calapp_week_start(app.selected));
    g->x = GUTTER_W;
    g->w = s->width - GUTTER_W - 12;
    if (g->w < g->days)
        g->w = g->days;
    g->header_y = TOOLBAR_H;
    g->allday_y = g->header_y + HEADER_H;
    /* As many all-day rows as the busiest day needs (1-3). */
    int rows = 1;
    int n = cal_occurrences(app.store.events, app.store.count, g->first, g->first + g->days - 1,
                            occ, OCC_MAX);
    if (n > OCC_MAX)
        n = OCC_MAX;
    for (int i = 0, run = 0; i < n; i++) {
        bool all_day = occ[i].event->start == CAL_ALL_DAY;
        run = (i > 0 && occ[i].day == occ[i - 1].day && all_day) ? run + 1 : all_day ? 1 : 0;
        if (run > rows)
            rows = run;
    }
    if (rows > 3)
        rows = 3;
    g->allday_h = rows * ALLDAY_ROW + 8;
    g->top = g->allday_y + g->allday_h + 1;
    g->bottom = s->height - banner_height();
    if (g->bottom < g->top + 20)
        g->bottom = g->top + 20;
}

int grid_minute_at(const struct grid *g, int32_t y)
{
    return (int)(((int64_t)(y - g->top + app.scroll)) * 60 / HOUR_H);
}

int grid_column_at(const struct grid *g, int32_t x)
{
    int32_t col_w = g->w / g->days;
    if (x < g->x || col_w <= 0)
        return -1;
    int c = (x - g->x) / col_w;
    return c < g->days ? c : -1;
}

void clamp_scroll(struct gfx_surface *s)
{
    struct grid g;
    grid_layout(s, &g);
    int32_t max = 24 * HOUR_H - (g.bottom - g.top);
    if (app.scroll > max)
        app.scroll = max;
    if (app.scroll < 0)
        app.scroll = 0;
}

/* One timed event as a block: a tinted box with a strong left edge. */
static void draw_block(struct gfx_surface *s, struct gfx_rect r, const struct cal_event *e,
                       bool hovered, bool ghost)
{
    uint32_t color = event_color(e->color);
    gfx_fill_round_rect(s, r, 5, gfx_mix(color, LOOK_EDITOR, ghost ? 0x50 : hovered ? 0x90 : 0x70));
    gfx_fill_round_rect(s, gfx_rect_make(r.x, r.y, 4, r.h), 2, color);
    if (ghost)
        gfx_draw_round_rect(s, r, 5, 2, LOOK_TEXT);
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, gfx_rect_inset(r, 1)));
    const struct gfx_font *bold = look_font(LOOK_FONT_BOLD), *small = look_font(LOOK_FONT_SMALL);
    char when[24];
    time_range(e, when, sizeof when);
    if (r.h < 34) {
        char text[CAL_TITLE_MAX + 24];
        snprintf(text, sizeof text, "%s  %s", e->title, when);
        gfx_draw_text_fit(s, small, r.x + 8, r.y + (r.h - small->line_height) / 2, text, r.w - 12,
                          LOOK_TEXT);
    } else {
        gfx_draw_text_fit(s, bold, r.x + 8, r.y + 3, e->title, r.w - 12, LOOK_TEXT);
        gfx_draw_text_fit(s, small, r.x + 8, r.y + 3 + bold->line_height, when, r.w - 12,
                          LOOK_TEXT_2);
        if (e->place[0] != '\0' && r.h >= 3 + bold->line_height + 2 * small->line_height + 4)
            gfx_draw_text_fit(s, small, r.x + 8, r.y + 3 + bold->line_height + small->line_height,
                              e->place, r.w - 12, LOOK_TEXT_2);
    }
    s->clip = saved;
}

static struct gfx_rect block_rect(const struct grid *g, int column, int lane, int lanes, int start,
                                  int end)
{
    int32_t col_w = g->w / g->days;
    int32_t lane_w = (col_w - 6) / (lanes > 0 ? lanes : 1);
    int32_t y0 = g->top - app.scroll + start * HOUR_H / 60;
    int32_t y1 = g->top - app.scroll + end * HOUR_H / 60;
    if (y1 - y0 < 18)
        y1 = y0 + 18;
    return gfx_rect_make(g->x + column * col_w + 2 + lane * lane_w, y0 + 1, lane_w - 2, y1 - y0 - 2);
}

/* Side by side when they overlap: each event gets a LANE (the first one
 * free when it starts); events that overlap, directly or through others,
 * form a cluster and share its width equally. */
#define LANES_MAX 8
static void draw_timed(struct gfx_surface *s, const struct grid *g, int column, int from, int to)
{
    int lane_of[OCC_MAX];
    int lane_end[LANES_MAX];
    int i = from;
    while (i < to) {
        /* One cluster: [i, j). */
        int j = i, lanes = 0, cluster_end = -1;
        for (; j < to; j++) {
            const struct cal_event *e = occ[j].event;
            if (j > i && e->start >= cluster_end)
                break;
            int lane = 0;
            while (lane < lanes && lane_end[lane] > e->start)
                lane++;
            if (lane == lanes) {
                if (lanes < LANES_MAX)
                    lanes++;
                else
                    lane = LANES_MAX - 1;   /* very crowded: overlap   */
            }
            lane_end[lane] = e->end;
            lane_of[j - from] = lane;
            if (e->end > cluster_end)
                cluster_end = e->end;
        }
        for (int k = i; k < j; k++) {
            const struct cal_event *e = occ[k].event;
            struct gfx_rect r = block_rect(g, column, lane_of[k - from], lanes, e->start, e->end);
            bool picked = app.dragging && app.drag_moved && app.drag_id == e->id &&
                          app.drag_day == occ[k].day;
            bool hovered = app.hover.kind == T_EVENT && app.hover.id == e->id &&
                           app.hover.day == occ[k].day;
            if (picked) {
                gfx_fill_round_rect(s, r, 5, gfx_with_alpha(event_color(e->color), 0x30));
                continue;               /* the ghost shows where it goes   */
            }
            draw_block(s, r, e, hovered, false);
            target_add(T_EVENT, 0, occ[k].day, e->id, r);
        }
        i = j;
    }
}

static void draw_week(struct gfx_surface *s)
{
    struct grid g;
    grid_layout(s, &g);
    int32_t col_w = g.w / g.days;
    int64_t today = today_day();
    const struct gfx_font *small = look_font(LOOK_FONT_SMALL);

    /* The days' names and numbers. */
    for (int c = 0; c < g.days; c++) {
        int64_t day = g.first + c;
        struct cal_date d = cal_from_day_number(day);
        struct gfx_rect h = gfx_rect_make(g.x + c * col_w, g.header_y, col_w, HEADER_H);
        look_hover(s, gfx_rect_inset(h, 3), 6, app.hover.kind == T_DAY && app.hover.day == day
                                                   ? LOOK_HOT : 0);
        char name[40];
        if (g.days == 1)
            snprintf(name, sizeof name, "%s", cal_weekday_name(cal_weekday(d)));
        else
            snprintf(name, sizeof name, "%s", cal_weekday_short(cal_weekday(d)));
        gfx_draw_text_in(s, small, gfx_rect_make(h.x, h.y + 4, h.w, 16), name, GFX_ALIGN_CENTER,
                         weekend(day) ? LOOK_TEXT_3 : LOOK_TEXT_2);
        char num[4];
        snprintf(num, sizeof num, "%u", d.day);
        struct gfx_rect nr = gfx_rect_make(h.x + h.w / 2 - 13, h.y + 20, 26, 24);
        if (day == today)
            gfx_fill_circle(s, (float)nr.x + 13.0f, (float)nr.y + 12.0f, 12.0f, LOOK_ACCENT);
        gfx_draw_text_in(s, look_font(LOOK_FONT_MEDIUM), nr, num, GFX_ALIGN_CENTER, LOOK_TEXT);
        target_add(T_DAY, 0, day, 0, h);
    }
    if (app.week_numbers && g.days == 7) {
        char wk[12];
        snprintf(wk, sizeof wk, "W%d", cal_iso_week(app.selected, NULL));
        gfx_draw_text_in(s, small, gfx_rect_make(0, g.header_y, GUTTER_W, HEADER_H), wk,
                         GFX_ALIGN_CENTER, LOOK_TEXT_3);
    }
    look_separator(s, 0, g.allday_y - 1, s->width);

    /* The all-day strip. */
    gfx_draw_text_in(s, small, gfx_rect_make(0, g.allday_y, GUTTER_W - 6, ALLDAY_ROW + 8), "all day",
                     GFX_ALIGN_RIGHT, LOOK_TEXT_3);
    int n = cal_occurrences(app.store.events, app.store.count, g.first, g.first + g.days - 1, occ,
                            OCC_MAX);
    if (n > OCC_MAX)
        n = OCC_MAX;
    int max_rows = (g.allday_h - 8) / ALLDAY_ROW;
    for (int c = 0; c < g.days; c++) {
        int64_t day = g.first + c;
        struct gfx_rect strip = gfx_rect_make(g.x + c * col_w, g.allday_y, col_w, g.allday_h);
        target_add(T_ALLDAY, 0, day, 0, strip);
        int row = 0, hidden = 0;
        for (int i = 0; i < n; i++) {
            if (occ[i].day != day || occ[i].event->start != CAL_ALL_DAY)
                continue;
            if (row >= max_rows) {
                hidden++;
                continue;
            }
            struct gfx_rect chip = gfx_rect_make(strip.x + 3, strip.y + 4 + row * ALLDAY_ROW,
                                                 strip.w - 6, ALLDAY_ROW - 3);
            draw_chip(s, chip, occ[i].event, day, false);
            target_add(T_EVENT, 0, day, occ[i].event->id, chip);
            row++;
        }
        if (hidden > 0) {
            char more[16];
            snprintf(more, sizeof more, "+%d", hidden);
            gfx_draw_text_in(s, small, gfx_rect_make(strip.x, strip.y + strip.h - 14, strip.w - 6, 12),
                             more, GFX_ALIGN_RIGHT, LOOK_TEXT_2);
        }
    }
    look_separator(s, 0, g.top - 1, s->width);

    /* The time grid, clipped to its area and scrolled. */
    struct gfx_rect area = gfx_rect_make(0, g.top, s->width, g.bottom - g.top);
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, area));
    for (int c = 0; c < g.days; c++) {
        int64_t day = g.first + c;
        struct gfx_rect col = gfx_rect_make(g.x + c * col_w, g.top, col_w, g.bottom - g.top);
        if (day == today && g.days > 1)
            gfx_fill_rect(s, col, TODAY_TINT);
        else if (weekend(day))
            gfx_fill_rect(s, col, WEEKEND_TINT);
        gfx_draw_vline(s, col.x, g.allday_y, g.bottom - g.allday_y, gfx_rgba(0x80, 0x80, 0x80, 0x30));
        target_add(T_SLOT, c, day, 0, col);
    }
    for (int h = 0; h <= 24; h++) {
        int32_t y = g.top - app.scroll + h * HOUR_H;
        if (y < g.top - HOUR_H || y > g.bottom + HOUR_H)
            continue;
        gfx_draw_hline(s, g.x, y, g.w, gfx_rgba(0x80, 0x80, 0x80, 0x38));
        gfx_draw_hline(s, g.x, y + HOUR_H / 2, g.w, gfx_rgba(0x80, 0x80, 0x80, 0x16));
        if (h > 0 && h < 24) {
            char label[6];
            cal_format_time(h * 60, label);
            gfx_draw_text_in(s, small, gfx_rect_make(0, y - 8, GUTTER_W - 8, 16), label,
                             GFX_ALIGN_RIGHT, LOOK_TEXT_3);
        }
    }
    /* Timed events, day by day (occ is sorted by day, then start). */
    for (int c = 0; c < g.days; c++) {
        int64_t day = g.first + c;
        int from = 0;
        while (from < n && (occ[from].day < day ||
                            (occ[from].day == day && occ[from].event->start == CAL_ALL_DAY)))
            from++;
        int to = from;
        while (to < n && occ[to].day == day)
            to++;
        draw_timed(s, &g, c, from, to);
    }
    /* Now: a red line across today. */
    int64_t col = today - g.first;
    if (col >= 0 && col < g.days) {
        int32_t y = g.top - app.scroll + app.now_minute * HOUR_H / 60;
        int32_t x = g.x + (int32_t)col * col_w;
        gfx_fill_rect(s, gfx_rect_make(x, y - 1, col_w, 2), NOW_LINE);
        gfx_fill_circle(s, (float)x + 1.0f, (float)y, 4.5f, NOW_LINE);
    }
    /* The event being dragged, where it would land. */
    if (app.dragging && app.drag_moved) {
        const struct cal_event *e = cal_store_find(&app.store, app.drag_id);
        int64_t c = app.drop_day - g.first;
        if (e != NULL && c >= 0 && c < g.days) {
            struct cal_event moved = *e;
            calapp_move(&moved, cal_from_day_number(app.drop_day), app.drop_start);
            draw_block(s, block_rect(&g, (int)c, 0, 1, moved.start, moved.end), &moved, true, true);
        }
    }
    s->clip = saved;
}

/* ------------------------------------------------------- search results -- */

#define RESULT_H 52

static void draw_results(struct gfx_surface *s, struct gfx_rect body)
{
    /* The matching events by date (repeating ones by their first day),
     * as indexes into the store: sorted with insertion sort (few). */
    static int match[CAL_EVENTS_MAX];
    int n = 0;
    for (int i = 0; i < app.store.count; i++) {
        if (!calapp_matches(&app.store.events[i], app.search.text))
            continue;
        const struct cal_event *e = &app.store.events[i];
        int j = n++;
        for (; j > 0; j--) {
            const struct cal_event *o = &app.store.events[match[j - 1]];
            int order = cal_compare(o->date, e->date);
            if (order < 0 || (order == 0 && o->start <= e->start))
                break;
            match[j] = match[j - 1];
        }
        match[j] = i;
    }
    const struct gfx_font *bold = look_font(LOOK_FONT_BOLD), *small = look_font(LOOK_FONT_SMALL);
    if (n == 0) {
        char text[FIELD_MAX + 40];
        snprintf(text, sizeof text, "No events match \"%s\"", app.search.text);
        gfx_draw_text_in(s, look_font(LOOK_FONT_MEDIUM),
                         gfx_rect_make(body.x, body.y + 60, body.w, 24), text, GFX_ALIGN_CENTER,
                         LOOK_TEXT_2);
        gfx_draw_text_in(s, small, gfx_rect_make(body.x, body.y + 88, body.w, 18),
                         "The title, the place and the notes are searched.", GFX_ALIGN_CENTER,
                         LOOK_TEXT_3);
        return;
    }
    int fit = (body.h - 24) / RESULT_H;
    int32_t x = body.x + 24, w = body.w - 48;
    for (int k = 0; k < n && k < fit; k++) {
        const struct cal_event *e = &app.store.events[match[k]];
        struct gfx_rect r = gfx_rect_make(x, body.y + 12 + k * RESULT_H, w, RESULT_H - 4);
        int64_t day = cal_day_number(e->date);
        look_hover(s, r, LOOK_RADIUS, app.hover.kind == T_EVENT && app.hover.id == e->id
                                          ? LOOK_HOT : 0);
        gfx_fill_circle(s, (float)r.x + 16.0f, (float)r.y + 16.0f, 5.0f, event_color(e->color));
        gfx_draw_text_fit(s, bold, r.x + 32, r.y + 6, e->title, r.w - 40, LOOK_TEXT);
        char date[64], when[24], line[CAL_PLACE_MAX + 128];
        cal_format_long(e->date, date, sizeof date);
        time_range(e, when, sizeof when);
        int at = snprintf(line, sizeof line, "%s \xC2\xB7 %s", date, when);
        if (e->repeat != CAL_REPEAT_NONE)
            at += snprintf(line + at, sizeof line - (size_t)at, " \xC2\xB7 %s",
                           cal_repeat_label(e->repeat));
        if (e->place[0] != '\0')
            snprintf(line + at, sizeof line - (size_t)at, " \xC2\xB7 %s", e->place);
        gfx_draw_text_fit(s, small, r.x + 32, r.y + 8 + bold->line_height, line, r.w - 40,
                          LOOK_TEXT_2);
        target_add(T_EVENT, 0, day, e->id, r);
    }
    if (n > fit && fit >= 0) {
        char more[48];
        snprintf(more, sizeof more, "and %d more - type more to narrow the search", n - fit);
        gfx_draw_text_in(s, small, gfx_rect_make(x, body.y + 12 + fit * RESULT_H, w, 18), more,
                         GFX_ALIGN_LEFT, LOOK_TEXT_3);
    }
}

/* ------------------------------------------------------------- banner -- */

static void draw_banner(struct gfx_surface *s)
{
    int32_t h = banner_height();
    if (h == 0)
        return;
    struct gfx_rect r = gfx_rect_make(0, s->height - h, s->width, h);
    gfx_fill_rect(s, r, gfx_mix(LOOK_WARNING, LOOK_WINDOW, 0x40));
    look_separator(s, 0, r.y, r.w);
    char text[256];
    if (app.message[0] != '\0')
        strlcpy(text, app.message, sizeof text);
    else if (app.load_error < 0)
        snprintf(text, sizeof text, "Your calendar (%s) couldn't be read: %s.", CAL_EVENTS_FILE,
                 error_name(-app.load_error));
    else
        snprintf(text, sizeof text,
                 "%d line%s of %s couldn't be read (the first is line %d); %s kept as %s.",
                 app.store.skipped, app.store.skipped == 1 ? "" : "s", CAL_EVENTS_FILE,
                 app.store.first_bad_line, app.store.skipped == 1 ? "it is" : "they are",
                 app.store.skipped == 1 ? "it is" : "they are");
    gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL), gfx_rect_make(14, r.y, r.w - 60, r.h), text,
                     GFX_ALIGN_LEFT, LOOK_TEXT);
    struct gfx_rect x = gfx_rect_make(r.w - 38, r.y + 3, 28, 24);
    look_hover(s, x, 5, hot(T_BANNER_CLOSE, 0));
    float cx = (float)x.x + 14.0f, cy = (float)x.y + 12.0f;
    gfx_draw_line_smooth(s, cx - 4.5f, cy - 4.5f, cx + 4.5f, cy + 4.5f, 1.6f, LOOK_TEXT);
    gfx_draw_line_smooth(s, cx - 4.5f, cy + 4.5f, cx + 4.5f, cy - 4.5f, 1.6f, LOOK_TEXT);
    target_add(T_BANNER_CLOSE, 0, 0, 0, x);
}

/* --------------------------------------------------------------- paint -- */

void paint(struct gfx_surface *s)
{
    app.target_count = 0;
    gfx_reset_clip(s);
    gfx_clear(s, LOOK_WINDOW);
    draw_toolbar(s);
    struct gfx_rect body = gfx_rect_make(0, TOOLBAR_H, s->width,
                                         s->height - TOOLBAR_H - banner_height());
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, body));
    if (app.search.length > 0)
        draw_results(s, body);
    else if (app.view == VIEW_MONTH)
        draw_month(s, body);
    else
        draw_week(s);
    s->clip = saved;
    draw_banner(s);
    if (app.editor.open)
        editor_paint(s);
}
