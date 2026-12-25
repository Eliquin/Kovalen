/*
 * views.c - drawing the Calendar's body: the month, week and day views
 * and the search results (the tool bar, the banner and the dialogs are
 * toolkit elements: main.c, editor.c).
 *
 *  [Today] [<] [>]  December 2026            [Month|Week|Day] [Search..] [+ New event]
 *  ---------------------------------------------------------------------------------
 *   Wk  Mon     Tue     Wed     Thu     Fri     Sat     Sun
 *   49  30      1       2       3      (4)      5       6        <- today in a circle
 *               . 09:00 Standup        Holiday                   <- events as chips
 *
 * The body is one custom element (paint_body, its painter) that follows
 * the pointer itself (KUI_TRACK). While painting, every clickable thing
 * is recorded as a TARGET with the rectangle it was drawn in
 * (target_add); a click is then looked up in that list (body_hit), so
 * what you click is exactly what you see - there is no second copy of
 * the layout to get wrong. Coordinates are the window's: the body starts
 * under the tool bar (TOOLBAR_H).
 *
 * THE PERSON'S LOOK (K481): colours are the theme's tokens (INK) and
 * sizes are points made pixels at the window's scale (PX), so the body
 * follows dark or light, the accent and the scale like the toolkit's
 * own elements. At dark 100% that is exactly the reference picture.
 */
#include "calapp.h"

#define OCC_MAX     600                 /* occurrences shown in one view   */
#define CHIP_H      18
#define HEADER_H    48                  /* week view: the days' names      */
#define ALLDAY_ROW  22

/* The colours of weekends and of today's column, a step off the window. */
#define WEEKEND_TINT    INK(WEEKEND)
#define TODAY_TINT      gfx_with_alpha(INK(ACCENT), 0x16)
#define NOW_LINE        INK(DANGER)
/* A soft wash of the text's colour: white on dark, black on light. */
#define WASH(a)         gfx_with_alpha(INK(TEXT), (a))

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

static void target_add(enum target_kind kind, int index, int64_t day, uint32_t id,
                       struct gfx_rect r)
{
    if (app.target_count >= TARGETS_MAX)
        return;                             /* (far more than fit on screen) */
    struct target *t = &app.targets[app.target_count++];
    t->kind = kind;
    t->index = index;
    t->day = day;
    t->id = id;
    t->rect = r;
}

struct target body_hit(int32_t x, int32_t y)
{
    for (int i = app.target_count - 1; i >= 0; i--)     /* the last drawn is on top */
        if (gfx_rect_contains(app.targets[i].rect, x, y))
            return app.targets[i];
    struct target none = { T_NONE, 0, 0, 0, { 0, 0, 0, 0 } };
    return none;
}

int32_t banner_height(void)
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

static unsigned hot(enum target_kind kind, int index)
{
    return app.hover.kind == kind && app.hover.index == index ? LOOK_HOT : 0;
}

/* look_hover in the theme's colours: the pill under the pointer. */
static void hover(struct gfx_surface *s, struct gfx_rect r, int32_t radius, unsigned flags)
{
    if (flags & LOOK_HOT)
        gfx_fill_round_rect(s, r, PX(radius), INK(HOVER));
}

static void separator(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    gfx_draw_hline(s, x, y, w, INK(SEPARATOR));
}

/* ---------------------------------------------------------- month view -- */

/* An event in a month cell or the all-day strip: a coloured pill (all
 * day) or a dot with the time (timed). In high contrast an all-day pill
 * is the window's ground with an edge and a dot in the event's colour and
 * the theme's text (21:1): black text on the blue, red and violet event
 * colours is under 7:1 (owner's choice, option B, 25 December 2026;
 * K582). */
static void draw_chip(struct gfx_surface *s, struct gfx_rect r, const struct cal_event *e,
                      int64_t day, bool faded)
{
    uint32_t color = event_color(e->color);
    const struct gfx_font *f = FONT(CAPTION);
    bool is_hot = app.hover.kind == T_EVENT && app.hover.id == e->id && app.hover.day == day;
    if (e->start == CAL_ALL_DAY && app.high_contrast) {
        gfx_fill_round_rect(s, r, PX(4), INK(WINDOW));
        gfx_draw_round_rect(s, r, PX(4), is_hot ? PX(2) : PX(1), color);
        gfx_fill_circle(s, (float)(r.x + PX(7)), (float)r.y + (float)r.h / 2.0f,
                        3.5f * (float)app.scale / 100.0f, color);
        gfx_draw_text_in(s, f, gfx_rect_make(r.x + PX(14), r.y, r.w - PX(18), r.h), e->title,
                         GFX_ALIGN_LEFT, faded ? INK(TEXT_3) : INK(TEXT));
        return;
    }
    if (e->start == CAL_ALL_DAY) {
        gfx_fill_round_rect(s, r, PX(4), gfx_with_alpha(color, faded ? 0x60 : is_hot ? 0xFF : 0xD0));
        gfx_draw_text_in(s, f, gfx_rect_make(r.x + PX(6), r.y, r.w - PX(10), r.h), e->title,
                         GFX_ALIGN_LEFT, INK(TEXT));
        return;
    }
    if (is_hot)
        gfx_fill_round_rect(s, r, PX(4), WASH(0x18));
    gfx_fill_circle(s, (float)(r.x + PX(7)), (float)r.y + (float)r.h / 2.0f,
                    3.5f * (float)app.scale / 100.0f, color);
    char text[CAL_TITLE_MAX + 8], at[6];
    cal_format_time(e->start, at);
    snprintf(text, sizeof text, "%s %s", at, e->title);
    gfx_draw_text_in(s, f, gfx_rect_make(r.x + PX(14), r.y, r.w - PX(16), r.h), text, GFX_ALIGN_LEFT,
                     faded ? INK(TEXT_3) : INK(TEXT_2));
}

static void draw_month(struct gfx_surface *s, struct gfx_rect body)
{
    int32_t wn = app.week_numbers ? PX(34) : 0;
    int rows = cal_grid_rows_from(app.selected.year, app.selected.month, app.week_start);
    int32_t cell_w = (body.w - PX(16) - wn) / 7;
    int32_t gx = body.x + PX(8) + wn, gy = body.y + PX(30);
    int32_t cell_h = (body.h - PX(30) - PX(8)) / rows;
    if (cell_h < PX(24))
        cell_h = PX(24);
    const struct gfx_font *small = FONT(CAPTION);

    /* The weekday names (and the week-number column's "Wk"). */
    for (int i = 0; i < 7; i++) {
        unsigned wd = system_column_weekday((unsigned)i, app.week_start);
        gfx_draw_text_in(s, small, gfx_rect_make(gx + i * cell_w, body.y + PX(4), cell_w, PX(24)),
                         cal_weekday_short((int)wd), GFX_ALIGN_CENTER,
                         wd >= 6 ? INK(TEXT_3) : INK(TEXT_2));
    }
    struct gfx_rect wk = gfx_rect_make(body.x + PX(6), body.y + PX(6),
                                       app.week_numbers ? wn : PX(28), PX(20));
    hover(s, wk, 5, hot(T_WEEK_NUMBERS, 0));
    gfx_draw_text_in(s, small, wk, app.week_numbers ? "Wk" : "#", GFX_ALIGN_CENTER, INK(TEXT_3));
    target_add(T_WEEK_NUMBERS, 0, 0, 0, wk);

    struct cal_date start = cal_grid_start_from(app.selected.year, app.selected.month, app.week_start);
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
        gfx_draw_rect(s, r, 1, INK(CELL_LINE));
        target_add(T_DAY, 0, day, 0, r);
        if (day == selected) {
            struct gfx_rect in = gfx_rect_inset(r, PX(2));
            gfx_fill_round_rect(s, in, PX(6), WASH(0x10));
            gfx_draw_round_rect(s, in, PX(6), 1, INK(ACCENT));
        } else if (app.hover.kind == T_DAY && app.hover.day == day) {
            gfx_fill_round_rect(s, gfx_rect_inset(r, PX(2)), PX(6), WASH(0x08));
        }
        if (cell % 7 == 0 && app.week_numbers) {
            /* the ISO week of the row: the week its Thursday is in */
            char wn_text[4];
            struct cal_date thursday = cal_from_day_number(
                day + system_weekday_column(4, app.week_start));
            snprintf(wn_text, sizeof wn_text, "%d", cal_iso_week(thursday, NULL));
            gfx_draw_text_in(s, small, gfx_rect_make(body.x + PX(6), r.y + PX(6), wn - PX(6),
                                                     PX(18)),
                             wn_text, GFX_ALIGN_CENTER, INK(TEXT_3));
        }
        char num[4];
        snprintf(num, sizeof num, "%u", d.day);
        /* The number's box is 24 x 22 points, or wider when the person's
         * text size (Settings > Accessibility) makes "28" wider than that:
         * a day number is never cut to "..." (TK9). */
        const struct gfx_font *nf = day == today ? FONT(STRONG) : FONT(BODY);
        int32_t nw = gfx_text_width(nf, num) + PX(6);
        if (nw < PX(24))
            nw = PX(24);
        if (nw > r.w - PX(8))
            nw = r.w - PX(8) > 0 ? r.w - PX(8) : 0;
        struct gfx_rect nr = gfx_rect_make(r.x + PX(6), r.y + PX(5), nw, PX(22));
        if (day == today) {
            float radius = (float)(nw - PX(2) > PX(22) ? nw - PX(2) : PX(22)) / 2.0f;
            gfx_fill_circle(s, (float)nr.x + (float)nw / 2.0f,
                            (float)nr.y + (float)PX(22) / 2.0f, radius, INK(ACCENT));
            gfx_draw_text_in(s, FONT(STRONG), nr, num, GFX_ALIGN_CENTER, INK(ON_ACCENT));
        } else {
            uint32_t ink = !this_month ? INK(DISABLED) : weekend(day) ? INK(TEXT_2) : INK(TEXT);
            gfx_draw_text_in(s, FONT(BODY), nr, num, GFX_ALIGN_CENTER, ink);
        }

        /* Its events, as many as fit; then "+N more". */
        while (next < total && occ[next].day < day)
            next++;
        int count = 0;
        while (next + count < total && occ[next + count].day == day)
            count++;
        int fit = (cell_h - PX(32)) / (PX(CHIP_H) + PX(2));
        int shown = count <= fit ? count : fit - 1;
        if (shown < 0)
            shown = 0;
        for (int k = 0; k < shown; k++) {
            const struct cal_occurrence *o = &occ[next + k];
            struct gfx_rect c = gfx_rect_make(r.x + PX(4), r.y + PX(30) + k * (PX(CHIP_H) + PX(2)),
                                              r.w - PX(8), PX(CHIP_H));
            draw_chip(s, c, o->event, day, !this_month);
            target_add(T_EVENT, 0, day, o->event->id, c);
        }
        if (count > shown) {
            char more[24];
            snprintf(more, sizeof more, shown == 0 ? "%d event%s" : "+%d more", count - shown,
                     shown == 0 && count - shown == 1 ? "" : "s");
            struct gfx_rect m = gfx_rect_make(r.x + PX(4),
                                              r.y + PX(30) + shown * (PX(CHIP_H) + PX(2)),
                                              r.w - PX(8), PX(CHIP_H));
            if (shown == 0)             /* a tiny cell: next to the number */
                m = gfx_rect_make(r.x + PX(32), r.y + PX(7), r.w - PX(36), PX(CHIP_H));
            hover(s, m, 4, app.hover.kind == T_MORE && app.hover.day == day ? LOOK_HOT : 0);
            gfx_draw_text_in(s, small, gfx_rect_make(m.x + PX(6), m.y, m.w - PX(8), m.h), more,
                             GFX_ALIGN_LEFT, INK(TEXT_2));
            target_add(T_MORE, 0, day, 0, m);
        }
    }
}

/* ------------------------------------------------------ week/day views -- */

void grid_layout(struct grid *g)
{
    g->days = app.view == VIEW_DAY ? 1 : 7;
    g->first = cal_day_number(app.view == VIEW_DAY ? app.selected
                                                   : cal_week_start(app.selected, app.week_start));
    g->x = PX(GUTTER_W);
    g->w = app.px_width - PX(GUTTER_W) - PX(12);
    if (g->w < g->days)
        g->w = g->days;
    g->header_y = PX(TOOLBAR_H);
    g->allday_y = g->header_y + PX(HEADER_H);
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
    g->allday_h = rows * PX(ALLDAY_ROW) + PX(8);
    g->top = g->allday_y + g->allday_h + 1;
    g->bottom = app.px_height - PX(banner_height());
    if (g->bottom < g->top + PX(20))
        g->bottom = g->top + PX(20);
}

int grid_minute_at(const struct grid *g, int32_t y)
{
    return (int)(((int64_t)(y - g->top + app.scroll)) * 60 / PX(HOUR_H));
}

int grid_column_at(const struct grid *g, int32_t x)
{
    int32_t col_w = g->w / g->days;
    if (x < g->x || col_w <= 0)
        return -1;
    int c = (x - g->x) / col_w;
    return c < g->days ? c : -1;
}

void clamp_scroll(void)
{
    struct grid g;
    grid_layout(&g);
    int32_t max = 24 * PX(HOUR_H) - (g.bottom - g.top);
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
    gfx_fill_round_rect(s, r, PX(5), gfx_mix(color, INK(EDITOR),
                                              ghost ? 0x50 : hovered ? 0x90 : 0x70));
    gfx_fill_round_rect(s, gfx_rect_make(r.x, r.y, PX(4), r.h), PX(2), color);
    if (ghost)
        gfx_draw_round_rect(s, r, PX(5), PX(2), INK(TEXT));
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, gfx_rect_inset(r, 1)));
    const struct gfx_font *bold = FONT(STRONG), *small = FONT(CAPTION);
    char when[24];
    time_range(e, when, sizeof when);
    int32_t tx = r.x + PX(8), tw = r.w - PX(12), ty = r.y + PX(3);
    if (r.h < PX(34)) {
        char text[CAL_TITLE_MAX + 24];
        snprintf(text, sizeof text, "%s  %s", e->title, when);
        gfx_draw_text_fit(s, small, tx, r.y + (r.h - small->line_height) / 2, text, tw,
                          INK(TEXT));
    } else {
        gfx_draw_text_fit(s, bold, tx, ty, e->title, tw, INK(TEXT));
        gfx_draw_text_fit(s, small, tx, ty + bold->line_height, when, tw, INK(TEXT_2));
        if (e->place[0] != '\0' &&
            r.h >= PX(3) + bold->line_height + 2 * small->line_height + PX(4))
            gfx_draw_text_fit(s, small, tx, ty + bold->line_height + small->line_height,
                              e->place, tw, INK(TEXT_2));
    }
    s->clip = saved;
}

static struct gfx_rect block_rect(const struct grid *g, int column, int lane, int lanes, int start,
                                  int end)
{
    int32_t col_w = g->w / g->days;
    int32_t lane_w = (col_w - PX(6)) / (lanes > 0 ? lanes : 1);
    int32_t y0 = g->top - app.scroll + start * PX(HOUR_H) / 60;
    int32_t y1 = g->top - app.scroll + end * PX(HOUR_H) / 60;
    if (y1 - y0 < PX(18))
        y1 = y0 + PX(18);
    return gfx_rect_make(g->x + column * col_w + PX(2) + lane * lane_w, y0 + 1, lane_w - PX(2),
                         y1 - y0 - 2);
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
                gfx_fill_round_rect(s, r, PX(5), gfx_with_alpha(event_color(e->color), 0x30));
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
    grid_layout(&g);
    int32_t col_w = g.w / g.days;
    int64_t today = today_day();
    const struct gfx_font *small = FONT(CAPTION);

    /* The days' names and numbers. */
    for (int c = 0; c < g.days; c++) {
        int64_t day = g.first + c;
        struct cal_date d = cal_from_day_number(day);
        struct gfx_rect h = gfx_rect_make(g.x + c * col_w, g.header_y, col_w, PX(HEADER_H));
        hover(s, gfx_rect_inset(h, PX(3)), 6, app.hover.kind == T_DAY && app.hover.day == day
                                                   ? LOOK_HOT : 0);
        char name[40];
        if (g.days == 1)
            snprintf(name, sizeof name, "%s", cal_weekday_name(cal_weekday(d)));
        else
            snprintf(name, sizeof name, "%s", cal_weekday_short(cal_weekday(d)));
        gfx_draw_text_in(s, small, gfx_rect_make(h.x, h.y + PX(4), h.w, PX(16)), name,
                         GFX_ALIGN_CENTER,
                         weekend(day) ? INK(TEXT_3) : INK(TEXT_2));
        char num[4];
        snprintf(num, sizeof num, "%u", d.day);
        struct gfx_rect nr = gfx_rect_make(h.x + h.w / 2 - PX(13), h.y + PX(20), PX(26), PX(24));
        if (day == today) {
            float radius = (float)PX(24) / 2.0f;
            gfx_fill_circle(s, (float)nr.x + (float)PX(26) / 2.0f, (float)nr.y + radius, radius,
                            INK(ACCENT));
        }
        gfx_draw_text_in(s, FONT(SUBTITLE), nr, num, GFX_ALIGN_CENTER,
                         day == today ? INK(ON_ACCENT) : INK(TEXT));
        target_add(T_DAY, 0, day, 0, h);
    }
    if (app.week_numbers && g.days == 7) {
        char wk[12];
        struct cal_date thursday = cal_from_day_number(
            g.first + system_weekday_column(4, app.week_start));
        snprintf(wk, sizeof wk, "W%d", cal_iso_week(thursday, NULL));
        gfx_draw_text_in(s, small, gfx_rect_make(0, g.header_y, PX(GUTTER_W), PX(HEADER_H)), wk,
                         GFX_ALIGN_CENTER, INK(TEXT_3));
    }
    separator(s, 0, g.allday_y - 1, app.px_width);

    /* The all-day strip. */
    gfx_draw_text_in(s, small, gfx_rect_make(0, g.allday_y, PX(GUTTER_W) - PX(6),
                                             PX(ALLDAY_ROW) + PX(8)), "all day",
                     GFX_ALIGN_RIGHT, INK(TEXT_3));
    int n = cal_occurrences(app.store.events, app.store.count, g.first, g.first + g.days - 1, occ,
                            OCC_MAX);
    if (n > OCC_MAX)
        n = OCC_MAX;
    int max_rows = (g.allday_h - PX(8)) / PX(ALLDAY_ROW);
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
            struct gfx_rect chip = gfx_rect_make(strip.x + PX(3),
                                                 strip.y + PX(4) + row * PX(ALLDAY_ROW),
                                                 strip.w - PX(6), PX(ALLDAY_ROW) - PX(3));
            draw_chip(s, chip, occ[i].event, day, false);
            target_add(T_EVENT, 0, day, occ[i].event->id, chip);
            row++;
        }
        if (hidden > 0) {
            char more[16];
            snprintf(more, sizeof more, "+%d", hidden);
            gfx_draw_text_in(s, small, gfx_rect_make(strip.x, strip.y + strip.h - PX(14),
                                                     strip.w - PX(6), PX(12)),
                             more, GFX_ALIGN_RIGHT, INK(TEXT_2));
        }
    }
    separator(s, 0, g.top - 1, app.px_width);

    /* The time grid, clipped to its area and scrolled. */
    struct gfx_rect area = gfx_rect_make(0, g.top, app.px_width, g.bottom - g.top);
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
    int32_t hour_h = PX(HOUR_H);
    for (int h = 0; h <= 24; h++) {
        int32_t y = g.top - app.scroll + h * hour_h;
        if (y < g.top - hour_h || y > g.bottom + hour_h)
            continue;
        gfx_draw_hline(s, g.x, y, g.w, gfx_rgba(0x80, 0x80, 0x80, 0x38));
        gfx_draw_hline(s, g.x, y + hour_h / 2, g.w, gfx_rgba(0x80, 0x80, 0x80, 0x16));
        if (h > 0 && h < 24) {
            char label[6];
            cal_format_time(h * 60, label);
            gfx_draw_text_in(s, small, gfx_rect_make(0, y - PX(8), PX(GUTTER_W) - PX(8), PX(16)),
                             label,
                             GFX_ALIGN_RIGHT, INK(TEXT_3));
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
        int32_t y = g.top - app.scroll + app.now_minute * hour_h / 60;
        int32_t x = g.x + (int32_t)col * col_w;
        gfx_fill_rect(s, gfx_rect_make(x, y - PX(2) / 2, col_w, PX(2)), NOW_LINE);
        gfx_fill_circle(s, (float)x + 1.0f, (float)y, 4.5f * (float)app.scale / 100.0f, NOW_LINE);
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
        if (!calapp_matches(&app.store.events[i], app.search))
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
    const struct gfx_font *bold = FONT(STRONG), *small = FONT(CAPTION);
    if (n == 0) {
        char text[FIELD_MAX + 40];
        snprintf(text, sizeof text, "No events match \"%s\"", app.search);
        gfx_draw_text_in(s, FONT(SUBTITLE),
                         gfx_rect_make(body.x, body.y + PX(60), body.w, PX(24)), text,
                         GFX_ALIGN_CENTER, INK(TEXT_2));
        gfx_draw_text_in(s, small, gfx_rect_make(body.x, body.y + PX(88), body.w, PX(18)),
                         "The title, the place and the notes are searched.", GFX_ALIGN_CENTER,
                         INK(TEXT_3));
        return;
    }
    int32_t result_h = PX(RESULT_H);
    int fit = (body.h - PX(24)) / result_h;
    int32_t x = body.x + PX(24), w = body.w - PX(48);
    for (int k = 0; k < n && k < fit; k++) {
        const struct cal_event *e = &app.store.events[match[k]];
        struct gfx_rect r = gfx_rect_make(x, body.y + PX(12) + k * result_h, w, result_h - PX(4));
        int64_t day = cal_day_number(e->date);
        hover(s, r, LOOK_RADIUS, app.hover.kind == T_EVENT && app.hover.id == e->id
                                          ? LOOK_HOT : 0);
        gfx_fill_circle(s, (float)(r.x + PX(16)), (float)(r.y + PX(16)),
                        5.0f * (float)app.scale / 100.0f, event_color(e->color));
        gfx_draw_text_fit(s, bold, r.x + PX(32), r.y + PX(6), e->title, r.w - PX(40), INK(TEXT));
        char date[64], when[24], line[CAL_PLACE_MAX + 128];
        cal_format_long(e->date, date, sizeof date);
        time_range(e, when, sizeof when);
        int at = snprintf(line, sizeof line, "%s \xC2\xB7 %s", date, when);
        if (e->repeat != CAL_REPEAT_NONE)
            at += snprintf(line + at, sizeof line - (size_t)at, " \xC2\xB7 %s",
                           cal_repeat_label(e->repeat));
        if (e->place[0] != '\0')
            snprintf(line + at, sizeof line - (size_t)at, " \xC2\xB7 %s", e->place);
        gfx_draw_text_fit(s, small, r.x + PX(32), r.y + PX(8) + bold->line_height, line,
                          r.w - PX(40),
                          INK(TEXT_2));
        target_add(T_EVENT, 0, day, e->id, r);
    }
    if (n > fit && fit >= 0) {
        char more[48];
        snprintf(more, sizeof more, "and %d more - type more to narrow the search", n - fit);
        gfx_draw_text_in(s, small, gfx_rect_make(x, body.y + PX(12) + fit * result_h, w, PX(18)),
                         more,
                         GFX_ALIGN_LEFT, INK(TEXT_3));
    }
}

/* ------------------------------------------------------------- banner -- */

void banner_text(char *text, size_t size)
{
    if (app.message[0] != '\0')
        strlcpy(text, app.message, size);
    else if (app.load_error < 0)
        snprintf(text, size, "Your calendar (%s) couldn't be read: %s.", CAL_EVENTS_FILE,
                 error_name(-app.load_error));
    else
        snprintf(text, size,
                 "%d line%s of %s couldn't be read (the first is line %d); %s kept as %s.",
                 app.store.skipped, app.store.skipped == 1 ? "" : "s", CAL_EVENTS_FILE,
                 app.store.first_bad_line, app.store.skipped == 1 ? "it is" : "they are",
                 app.store.skipped == 1 ? "it is" : "they are");
}

/* --------------------------------------------------------------- paint -- */

void paint_body(struct gfx_surface *s, struct gfx_rect body)
{
    app.target_count = 0;
    app.px_width = body.x + body.w;         /* the window's, in pixels */
    app.px_height = body.y + body.h + PX(banner_height());
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, body));
    gfx_fill_rect(s, body, INK(WINDOW));
    if (app.search[0] != '\0')
        draw_results(s, body);
    else if (app.view == VIEW_MONTH)
        draw_month(s, body);
    else
        draw_week(s);
    s->clip = saved;
}
