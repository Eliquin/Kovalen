/*
 * calendar.c - the clock's calendar pop-up, and the reminders.
 *
 *   +----------------------------------+
 *   |            14:05:09              |   the time (only this part is
 *   |     Friday, 4 December 2026      |   redrawn every second)
 *   |----------------------------------|
 *   |  December 2026 v          <  >   |   the title zooms out: months of
 *   | Wk Mo Tu We Th Fr Sa Su          |   the year, then years of a decade
 *   | 49 30  1  2  3 (4) 5  6          |   today in a circle; a dot under
 *   | 50  7  8  9 10 11 12 13          |   days with events; weekends and
 *   |  ...           .                 |   other months' days dimmer
 *   |----------------------------------|
 *   | Friday 4 December       [Today]  |   the agenda: the selected day's
 *   |  o 14:00  Meeting with Ana       |   events (click: the Calendar app
 *   |  o All day  Holiday              |   on that day)
 *   | [+ Add event: 14:00 Lunch      ] |   "14:00 Title" adds a timed event
 *   |                  Open Calendar > |
 *   +----------------------------------+
 *
 * It opens from the clock: under the Pantheon panel's centred clock, or
 * above the Classic taskbar's, each in its layout's style (a dark flyout,
 * or white in a glass frame).
 *
 * KEYS (the pop-up has the keyboard while open)
 *   arrows          move the focused day (a ring shows it); in the year
 *                   and decade views, the focused month or year
 *   PageUp/PageDown the previous / next month (year, decade)
 *   Home            today        Enter   the add box for that day (or
 *                                        zoom in, in the year/decade views)
 *   Tab             the add box and back; typing a letter starts it too
 *   Esc             clear the add box, or close the pop-up
 * The mouse wheel turns the months; clicking a day of the previous or
 * next month goes there.
 *
 * SMOOTH: nothing is worked out while drawing. The days with events and
 * the agenda are computed once when something changes (refresh()), and
 * the once-a-second tick damages only the clock text.
 *
 * REMINDERS
 * The same events (calendar.h, shared with the Calendar app) are checked
 * at the start of every minute: one stat of the file (it is read again
 * only if its time or size changed), and the due reminders only when the
 * cached time of the next one has come. Each reminder is shown once, as
 * a toast (notify.c): everything due after `shown_until` and up to now is
 * shown and then shown_until moves on to now - so a reminder is never
 * repeated, and one missed while the desktop was busy for a moment still
 * comes (up to REMINDER_LATE_S late; older ones are not worth a toast).
 *
 * K1310 step 2: a reminder is a live island of the desktop's own (a
 * reminder with "Snooze 10 min" and "Dismiss"; docs/NOTIFICATIONS.md 9),
 * ongoing - it stays until the person answers, since its buttons are
 * only on the island (the bell's list keeps its words). Snooze keeps the
 * occurrence (event id and day) for SNOOZE_S and shows it again then,
 * with its words as of that moment ("in 5 minutes", "now"); an event
 * deleted, moved (its date, start or repeat changed) or with its
 * reminder changed or turned off meanwhile is not shown. Dismiss and X
 * end it. At most SNOOZE_MAX wait at once (one more replaces the soonest;
 * it is in the bell's list), and at most REMINDERS_LIVE are islands at
 * once (one more ends the oldest; it stays in the bell's list), so
 * reminders never fill the desktop's share of live islands that
 * Transfers needs. Snoozes are kept in desktop.conf too (K1321, section
 * SNOOZE_SECTION: event, day, time and what was snoozed; saved once per
 * burst, desk_save_soon), so a desktop restart or a new session brings
 * them back; read once at the first minute check, those more than
 * REMINDER_LATE_S late or with a damaged line dropped.
 */
#include "desktop.h"
#include "calendar.h"

#define CAL_W           304
#define HEADER_H        84      /* the time and the date               */
#define NAV_H           30
#define DAYS_H          20      /* the weekday initials                */
#define CELL_H          30
#define GRID_ROWS       6
#define AGENDA_HEAD_H   30
#define AGENDA_ROW      24
#define AGENDA_ROWS_MAX 4
#define FIELD_H         30
#define FOOTER_H        30
#define WEEKNUM_W       26
#define REMINDER_LATE_S (10 * 60)
#define SNOOZE_S        (10 * 60)
#define SNOOZE_MAX      8
#define REMINDERS_LIVE  4
#define SNOOZE_SECTION  "reminder_snoozes"  /* desktop.conf: "s0".."s7"    */
#define AGENDA_MAX      32

/* What is under the pointer (or was pressed): a kind and an index. */
enum part { P_NONE, P_TITLE, P_PREV, P_NEXT, P_CELL, P_WEEKNUM, P_TODAY, P_EVENT, P_FIELD,
            P_OPEN };

static struct {
    /* What is shown. */
    int32_t         year;               /* the month (or year, decade)     */
    int             month;
    int             zoom;               /* 0 days, 1 months, 2 years       */
    struct cal_date sel;                /* the selected / focused day      */
    bool            ring;               /* show the keyboard focus ring    */
    bool            week_numbers;
    bool            field_focus;
    struct text_box add;
    char            message[96];        /* a problem with adding, or ""    */
    enum part       hover;
    int             hover_index;
    /* Worked out by refresh(). */
    bool            busy[GRID_ROWS * 7];
    struct cal_occurrence agenda[AGENDA_MAX];
    int             agenda_count;
    int             rows;               /* agenda rows that fit            */
} cp;

/* The events, shared by the pop-up and the reminders. */
static struct cal_store store;
static bool store_ready;

static struct {
    int64_t  shown_until;               /* reminders up to here are shown  */
    int64_t  next_due;                  /* the next one's time (cached)    */
    uint64_t next_check;                /* uptime of the next minute check */
    /* Snoozed occurrences (K1310 step 2): shown again at `at` if the
     * event still is what was snoozed (its date, start, repeat and
     * reminder as they were). */
    struct {
        uint32_t        event;
        int64_t         day;
        int64_t         at;
        struct cal_date date;
        int16_t         start, remind;
        uint8_t         repeat;
    } snoozed[SNOOZE_MAX];
    /* The reminders that are islands now, the oldest first. */
    uint64_t live[REMINDERS_LIVE];
    int      live_count;
} rem;

/* ------------------------------------------------------------ the store -- */

static void store_open(void)
{
    if (store_ready)
        return;
    cal_store_init(&store, CAL_EVENTS_FILE);
    cal_store_load(&store);             /* errors: an empty calendar, tried
                                           again at the next refresh       */
    store_ready = true;
}

/* The cached time of the next reminder is stale (the events changed). */
static void reminders_changed(int64_t now)
{
    rem.next_due = cal_next_reminder(store.events, store.count, now > rem.shown_until
                                                                ? rem.shown_until : now);
}

/* ------------------------------------------------------------ geometry -- */

static bool flat(void)
{
    return desktop.layout == LAYOUT_PANTHEON;
}

/* The box everything is laid out in: Classic has a glass frame around. */
static struct gfx_rect content(void)
{
    return flat() ? popup.rect : gfx_rect_inset(popup.rect, -8);
}

static struct gfx_rect time_rect(void)
{
    struct gfx_rect c = content();
    return gfx_rect_make(c.x, c.y + 8, c.w, 40);
}

/* The title over the grid: "December 2026", "2026" or "2020 - 2029". */
static void title_text(char *text, size_t size)
{
    if (cp.zoom == 0)
        snprintf(text, size, "%s %d", cal_month_name(cp.month), (int)cp.year);
    else if (cp.zoom == 1)
        snprintf(text, size, "%d", (int)cp.year);
    else
        snprintf(text, size, "%d \xE2\x80\x93 %d", (int)(cp.year / 10 * 10),
                 (int)(cp.year / 10 * 10 + 9));
}

static struct gfx_rect title_rect(void)
{
    struct gfx_rect c = content();
    char text[32];
    title_text(text, sizeof text);
    int32_t w = gfx_text_width(desktop.font_bold, text) + 20;
    return gfx_rect_make(c.x + 8, c.y + HEADER_H + 2, w, NAV_H - 4);
}

static struct gfx_rect arrow_rect(int side)        /* -1 previous, +1 next */
{
    struct gfx_rect c = content();
    int32_t x = c.x + c.w - 8 - (side < 0 ? 2 : 1) * 30;
    return gfx_rect_make(x, c.y + HEADER_H + 2, 28, NAV_H - 4);
}

static int32_t grid_top(void)
{
    return content().y + HEADER_H + NAV_H;
}

static int32_t weeknum_w(void)
{
    return cp.zoom == 0 && cp.week_numbers ? WEEKNUM_W : 0;
}

/* Day cell i (0-41) of the month grid. */
static struct gfx_rect cell_rect(int i)
{
    struct gfx_rect c = content();
    int32_t wn = weeknum_w();
    int32_t cw = (c.w - 16 - wn) / 7;
    int32_t x0 = c.x + 8 + wn + (c.w - 16 - wn - 7 * cw) / 2;
    return gfx_rect_make(x0 + (i % 7) * cw, grid_top() + DAYS_H + (i / 7) * CELL_H, cw, CELL_H);
}

/* Cell i (0-11) of the year or decade view: 4 across, 3 down. */
static struct gfx_rect zoom_rect(int i)
{
    struct gfx_rect c = content();
    int32_t h = (DAYS_H + GRID_ROWS * CELL_H) / 3;
    int32_t w = (c.w - 16) / 4;
    return gfx_rect_make(c.x + 8 + (i % 4) * w, grid_top() + (i / 4) * h, w, h);
}

static struct gfx_rect weeknum_header(void)
{
    struct gfx_rect c = content();
    return gfx_rect_make(c.x + 8, grid_top(), WEEKNUM_W, DAYS_H);
}

static int32_t agenda_top(void)
{
    return grid_top() + DAYS_H + GRID_ROWS * CELL_H + 8;
}

/* "Today" is offered only when the pop-up shows something else. */
static bool today_shown(void)
{
    struct cal_date d;
    desktop_cal_now(&d, NULL, NULL);
    return cp.zoom != 0 || !cal_same(cp.sel, d) || cp.year != d.year || cp.month != d.month;
}

static struct gfx_rect today_rect(void)
{
    struct gfx_rect c = content();
    int32_t w = gfx_text_width(desktop.font, "Today") + 20;
    return gfx_rect_make(c.x + c.w - 8 - w, agenda_top() + 3, w, AGENDA_HEAD_H - 6);
}

static struct gfx_rect event_rect(int i)
{
    struct gfx_rect c = content();
    return gfx_rect_make(c.x + 8, agenda_top() + AGENDA_HEAD_H + i * AGENDA_ROW, c.w - 16,
                         AGENDA_ROW);
}

static struct gfx_rect field_rect(void)
{
    struct gfx_rect c = content();
    return gfx_rect_make(c.x + 10, agenda_top() + AGENDA_HEAD_H + cp.rows * AGENDA_ROW + 4,
                         c.w - 20, FIELD_H - 4);
}

static struct gfx_rect open_rect(void)
{
    struct gfx_rect c = content();
    int32_t w = gfx_text_width(desktop.font, "Open Calendar") + 30;
    struct gfx_rect f = field_rect();
    return gfx_rect_make(c.x + c.w - 8 - w, f.y + f.h + 4, w, FOOTER_H - 6);
}

static int32_t total_height(int rows)
{
    int32_t h = HEADER_H + NAV_H + DAYS_H + GRID_ROWS * CELL_H + 8 + AGENDA_HEAD_H +
                rows * AGENDA_ROW + 4 + FIELD_H + FOOTER_H + 4;
    return flat() ? h : h + 16;
}

/* ------------------------------------------------------------- refresh -- */

static struct cal_date today(void)
{
    struct cal_date d;
    desktop_cal_now(&d, NULL, NULL);
    return d;
}

/* Work out the dots and the agenda again (after any change). */
static void refresh(void)
{
    store_open();
    int64_t first = cal_day_number(cal_grid_start_from(cp.year, cp.month, desktop.choices.week_start));
    cal_busy_days(store.events, store.count, first, GRID_ROWS * 7, cp.busy);
    int64_t day = cal_day_number(cp.sel);
    cp.agenda_count = cal_occurrences(store.events, store.count, day, day, cp.agenda, AGENDA_MAX);
    if (popup.kind == POPUP_CALENDAR)
        damage(popup.rect);
}

/* Show the month the selected day is in. */
static void follow_selection(void)
{
    cp.year = cp.sel.year;
    cp.month = cp.sel.month;
}

static void select_day(struct cal_date d)
{
    cp.sel = d;
    cp.message[0] = '\0';
    follow_selection();
    refresh();
}

/* ------------------------------------------------------------- drawing -- */

struct palette {
    uint32_t ink;           /* the time, the date                          */
    uint32_t plain;         /* days, titles                                */
    uint32_t dim;           /* weekends, initials, secondary text          */
    uint32_t faded;         /* the days of other months                    */
    uint32_t quiet;         /* week numbers, weekend initials: faded, but
                               in high contrast white (green there means
                               "not available", which they are not)      */
    uint32_t line;
    uint32_t arrow;
};

static struct palette colors(void)
{
    struct palette p;
    if (flat()) {
        p.ink = FLAT_TEXT;
        p.plain = FLAT_TEXT;
        p.dim = FLAT_TEXT_DIM;
        /* high contrast: other months' days in the disabled green, as Windows'
         * GrayText (grey on black would read under 7:1) */
        p.faded = look.high_contrast ? look.disabled
                : look.dark ? gfx_rgb(0x70, 0x70, 0x70) : shell_tint(0x60);
        p.quiet = look.high_contrast ? look.text : p.faded;
        p.line = look.field_border;
        p.arrow = FLAT_TEXT_DIM;
    } else {
        p.ink = gfx_rgb(0x1E, 0x39, 0x5B);
        p.plain = TEXT_DARK;
        p.dim = TEXT_GREY;
        p.faded = gfx_rgb(0xAA, 0xAA, 0xAA);
        p.quiet = p.faded;
        p.line = gfx_rgb(0xD6, 0xE5, 0xF5);
        p.arrow = gfx_rgb(0x3C, 0x5A, 0x80);
    }
    return p;
}

static void hover_back(struct gfx_surface *s, struct gfx_rect r, bool pressed)
{
    if (flat())
        draw_flat_hover(s, r, 6, pressed);
    else
        draw_selection(s, r);
}

static bool hovered(enum part p, int index)
{
    return cp.hover == p && cp.hover_index == index;
}

static void draw_header(struct gfx_surface *s, const struct palette *pal)
{
    struct gfx_rect c = content();
    int64_t now;
    struct cal_date d;
    int minute;
    desktop_cal_now(&d, &minute, &now);
    char text[64];
    snprintf(text, sizeof text, "%02d:%02d:%02d", minute / 60, minute % 60, (int)(now % 60));
    gfx_draw_text_in(s, desktop.font_huge, time_rect(), text, GFX_ALIGN_CENTER, pal->ink);
    cal_format_long(d, text, sizeof text);
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(c.x, c.y + 50, c.w, 20), text,
                     GFX_ALIGN_CENTER, pal->dim);
    gfx_draw_hline(s, c.x + 8, c.y + HEADER_H - 6, c.w - 16, pal->line);
}

static void draw_nav(struct gfx_surface *s, const struct palette *pal)
{
    struct gfx_rect t = title_rect();
    if (hovered(P_TITLE, 0))
        hover_back(s, t, false);
    char text[32];
    title_text(text, sizeof text);
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(t.x + 10, t.y, t.w - 10, t.h), text,
                     GFX_ALIGN_LEFT, pal->plain);
    for (int side = -1; side <= 1; side += 2) {
        struct gfx_rect a = arrow_rect(side);
        if (hovered(side < 0 ? P_PREV : P_NEXT, 0))
            hover_back(s, a, false);
        float cx = (float)a.x + 14.0f, cy = (float)a.y + (float)a.h / 2.0f;
        float dx = (float)side * 3.0f;
        gfx_draw_line_smooth(s, cx - dx, cy - 5.0f, cx + dx, cy, 2.0f, pal->arrow);
        gfx_draw_line_smooth(s, cx + dx, cy, cx - dx, cy + 5.0f, 2.0f, pal->arrow);
    }
}

static void draw_days(struct gfx_surface *s, const struct palette *pal)
{
    struct cal_date now = today();
    int64_t first = cal_day_number(cal_grid_start_from(cp.year, cp.month, desktop.choices.week_start));
    int64_t today_day = cal_day_number(now), sel_day = cal_day_number(cp.sel);
    if (cp.week_numbers) {
        struct gfx_rect wh = weeknum_header();
        if (hovered(P_WEEKNUM, 0))
            hover_back(s, wh, false);
        gfx_draw_text_in(s, desktop.font_small, wh, "Wk", GFX_ALIGN_CENTER, pal->quiet);
    }
    for (int i = 0; i < 7; i++) {
        struct gfx_rect r = cell_rect(i);
        /* the person's first day of the week first (Settings > Region) */
        static const char *const initials[] = { "Mo", "Tu", "We", "Th", "Fr", "Sa", "Su" };
        unsigned weekday = system_column_weekday((unsigned)i, desktop.choices.week_start);
        gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(r.x, grid_top(), r.w, DAYS_H),
                         initials[weekday - 1], GFX_ALIGN_CENTER,
                         weekday >= 6 ? pal->quiet : pal->dim);
    }
    for (int i = 0; i < GRID_ROWS * 7; i++) {
        int64_t day = first + i;
        struct cal_date d = cal_from_day_number(day);
        struct gfx_rect r = cell_rect(i);
        if (i % 7 == 0 && cp.week_numbers) {
            char wk[4];
            /* the row's Thursday decides its ISO week, whatever day the
             * row starts on */
            struct cal_date thursday =
                cal_add_days(d, system_weekday_column(4, desktop.choices.week_start));
            snprintf(wk, sizeof wk, "%d", cal_iso_week(thursday, NULL));
            gfx_draw_text_in(s, desktop.font_small,
                             gfx_rect_make(content().x + 8, r.y, WEEKNUM_W, r.h - 4), wk,
                             GFX_ALIGN_CENTER, pal->quiet);
        }
        bool this_month = d.month == cp.month;
        bool is_today = day == today_day;
        struct gfx_rect dot = gfx_rect_make(r.x + (r.w - 28) / 2, r.y + 1, 28, 28);
        /* high contrast: today is a cyan ring, a chosen day a cyan face
         * with black digits - both cyan faces would be alike */
        bool today_ring = is_today && flat() && look.high_contrast && day != sel_day;
        if (today_ring) {
            gfx_draw_circle(s, (float)dot.x + 14.0f, (float)dot.y + 14.0f, 13.0f, 2.0f,
                            look.accent);
        } else if (is_today && flat()) {
            gfx_fill_round_rect(s, dot, 14, look.accent);
        } else if (is_today) {
            gfx_fill_round_rect(s, gfx_rect_inset(r, -1), 3, gfx_rgb(0xDC, 0xEB, 0xFC));
            gfx_draw_round_rect(s, gfx_rect_inset(r, -1), 3, 1, gfx_rgb(0x3C, 0x7F, 0xB1));
        } else if (day == sel_day) {
            if (flat())
                gfx_fill_round_rect(s, dot, 14, shell_state_face(SHELL_SELECTED, 0x30));
            else
                draw_selection(s, gfx_rect_inset(r, -1));
        } else if (hovered(P_CELL, i)) {
            if (flat())
                gfx_fill_round_rect(s, dot, 14, shell_state_face(SHELL_HOVER, 0x18));
            else
                draw_glass_hover(s, gfx_rect_inset(r, -1), false);
        }
        if (day == sel_day && cp.ring) {
            if (flat())
                gfx_draw_circle(s, (float)dot.x + 14.0f, (float)dot.y + 14.0f, 14.5f, 1.5f,
                                look.high_contrast ? look.link   /* the yellow focus */
                                : is_today ? look.on_accent : FLAT_ACCENT);
            else
                gfx_draw_round_rect(s, gfx_rect_inset(r, -1), 3, 1, gfx_rgb(0x2C, 0x62, 0x8B));
        }
        bool on_cyan = flat() && ((is_today && !today_ring) ||
                                  (look.high_contrast && day == sel_day));
        uint32_t ink = on_cyan ? look.on_accent
                     : !this_month ? pal->faded
                     : cal_weekday_of_day(day) >= 6 ? pal->dim : pal->plain;
        char num[4];
        snprintf(num, sizeof num, "%u", d.day);
        gfx_draw_text_in(s, is_today ? desktop.font_bold : desktop.font,
                         gfx_rect_make(r.x, r.y, r.w, r.h - 4), num, GFX_ALIGN_CENTER, ink);
        if (cp.busy[i]) {
            uint32_t dc = on_cyan ? look.on_accent : this_month ? look.accent
                                                                      : gfx_with_alpha(look.accent, 0x80);
            gfx_fill_circle(s, (float)r.x + (float)r.w / 2.0f, (float)r.y + (float)r.h - 6.0f,
                            2.0f, dc);
        }
    }
}

/* The year (12 months) or the decade (12 years: one either side). */
static void draw_zoomed(struct gfx_surface *s, const struct palette *pal)
{
    struct cal_date now = today();
    int32_t decade = cp.year / 10 * 10;
    for (int i = 0; i < 12; i++) {
        struct gfx_rect r = gfx_rect_inset(zoom_rect(i), -3);
        char text[16];
        bool current, focused, outside = false;
        if (cp.zoom == 1) {
            snprintf(text, sizeof text, "%s", cal_month_short(i + 1));
            current = now.year == cp.year && now.month == i + 1;
            focused = cp.sel.year == cp.year && cp.sel.month == i + 1;
        } else {
            int32_t y = decade - 1 + i;
            snprintf(text, sizeof text, "%d", (int)y);
            current = now.year == y;
            focused = cp.sel.year == y;
            outside = i == 0 || i == 11;
            if (y < CAL_YEAR_MIN || y > CAL_YEAR_MAX)
                continue;
        }
        if (current && flat())
            gfx_fill_round_rect(s, r, 8, look.accent);
        else if (current)
            draw_selection(s, r);
        else if (hovered(P_CELL, i))
            hover_back(s, r, false);
        if (focused && cp.ring)
            gfx_draw_round_rect(s, r, 8, 1, flat() ? FLAT_ACCENT : gfx_rgb(0x2C, 0x62, 0x8B));
        else if (focused && !current)
            gfx_draw_round_rect(s, r, 8, 1, pal->line);
        gfx_draw_text_in(s, current ? desktop.font_bold : desktop.font, r, text, GFX_ALIGN_CENTER,
                         current && flat() ? look.on_accent : outside ? pal->faded : pal->plain);
    }
}

static void draw_agenda(struct gfx_surface *s, const struct palette *pal)
{
    struct gfx_rect c = content();
    int32_t top = agenda_top();
    gfx_draw_hline(s, c.x + 8, top - 4, c.w - 16, pal->line);
    char head[48];
    struct cal_date now = today();
    if (cal_same(cp.sel, now))
        snprintf(head, sizeof head, "Today");
    else
        system_date_text(head, sizeof head, desktop.choices.date_format,
                         cal_weekday_name(cal_weekday(cp.sel)), cp.sel.year, cp.sel.month,
                         cp.sel.day, cal_month_name(cp.sel.month), false);
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(c.x + 12, top, c.w - 100, AGENDA_HEAD_H),
                     head, GFX_ALIGN_LEFT, pal->plain);
    if (today_shown()) {
        struct gfx_rect tr = today_rect();
        if (hovered(P_TODAY, 0))
            hover_back(s, tr, false);
        gfx_draw_text_in(s, desktop.font, tr, "Today", GFX_ALIGN_CENTER,
                         flat() ? FLAT_ACCENT : gfx_rgb(0x1E, 0x5E, 0xA8));
    }

    int shown = cp.agenda_count < cp.rows ? cp.agenda_count : cp.rows;
    if (cp.agenda_count > cp.rows)
        shown = cp.rows - 1;            /* the last row says how many more */
    if (cp.message[0] != '\0') {
        gfx_draw_text_in(s, desktop.font, gfx_rect_inset(event_rect(0), 0), cp.message,
                         GFX_ALIGN_LEFT, gfx_rgb(0xE5, 0x4B, 0x4B));
    } else if (cp.agenda_count == 0) {
        gfx_draw_text_in(s, desktop.font, event_rect(0), "    No events", GFX_ALIGN_LEFT, pal->dim);
    }
    for (int i = 0; i < shown && cp.message[0] == '\0'; i++) {
        const struct cal_event *e = cp.agenda[i].event;
        struct gfx_rect r = event_rect(i);
        if (hovered(P_EVENT, i))
            hover_back(s, r, false);
        uint32_t rgb = cal_color_rgb(e->color);
        gfx_fill_circle(s, (float)r.x + 12.0f, (float)r.y + (float)r.h / 2.0f, 4.0f,
                        gfx_rgb(rgb >> 16, (rgb >> 8) & 0xFF, rgb & 0xFF));
        char at[8];
        if (e->start == CAL_ALL_DAY)
            strlcpy(at, "All day", sizeof at);
        else
            cal_format_time(e->start, at);
        gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(r.x + 22, r.y, 52, r.h), at,
                         GFX_ALIGN_LEFT, pal->dim);
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(r.x + 76, r.y, r.w - 80, r.h), e->title,
                         GFX_ALIGN_LEFT, pal->plain);
    }
    if (cp.agenda_count > shown && cp.message[0] == '\0' && shown < cp.rows) {
        struct gfx_rect r = event_rect(shown);
        char more[32];
        snprintf(more, sizeof more, "+%d more", cp.agenda_count - shown);
        if (hovered(P_EVENT, shown))
            hover_back(s, r, false);
        gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(r.x + 22, r.y, r.w - 26, r.h), more,
                         GFX_ALIGN_LEFT, pal->dim);
    }

    /* The add box. */
    struct gfx_rect f = field_rect();
    if (flat()) {
        gfx_fill_round_rect(s, f, 8, look.field);
        gfx_draw_round_rect(s, f, 8, 1, cp.field_focus ? FLAT_ACCENT : look.field_border);
        struct gfx_rect t = gfx_rect_make(f.x + 10, f.y, f.w - 20, f.h);
        if (cp.add.length == 0) {
            gfx_draw_text_in(s, desktop.font, t,
                             cp.field_focus ? "e.g. 14:00 Lunch with Ana" : "+ Add event",
                             GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
        } else {
            /* Scroll so the cursor shows. */
            int32_t cx = gfx_text_width_n(desktop.font, cp.add.text, cp.add.cursor);
            int32_t scroll = cx > t.w - 2 ? cx - (t.w - 2) : 0;
            struct gfx_rect saved = s->clip;
            gfx_set_clip(s, gfx_rect_intersect(saved, t));
            gfx_draw_text(s, desktop.font, t.x - scroll,
                          t.y + (t.h - desktop.font->line_height) / 2, cp.add.text, FLAT_TEXT);
            s->clip = saved;
        }
        if (cp.field_focus) {
            int32_t cx = gfx_text_width_n(desktop.font, cp.add.text, cp.add.cursor);
            if (cx > t.w - 2)
                cx = t.w - 2;
            gfx_draw_vline(s, t.x + cx, f.y + 7, f.h - 14, FLAT_TEXT);
        }
    } else {
        text_box_draw(s, f, &cp.add, cp.field_focus ? "e.g. 14:00 Lunch with Ana" : "+ Add event",
                      cp.field_focus);
    }

    struct gfx_rect o = open_rect();
    if (hovered(P_OPEN, 0))
        hover_back(s, o, false);
    uint32_t link = flat() ? FLAT_ACCENT : gfx_rgb(0x1E, 0x5E, 0xA8);
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(o.x + 8, o.y, o.w - 22, o.h), "Open Calendar",
                     GFX_ALIGN_LEFT, link);
    float ax = (float)(o.x + o.w - 12), ay = (float)o.y + (float)o.h / 2.0f;
    gfx_draw_line_smooth(s, ax - 3.0f, ay - 4.0f, ax + 1.0f, ay, 1.6f, link);
    gfx_draw_line_smooth(s, ax + 1.0f, ay, ax - 3.0f, ay + 4.0f, 1.6f, link);
}

static void calendar_draw(struct gfx_surface *s)
{
    struct palette pal = colors();
    if (flat()) {
        draw_popup_shadow(s, popup.rect, 10);
        draw_flyout(s, popup.rect, 10);
    } else {
        struct gfx_rect panel = content();
        draw_popup_shadow(s, popup.rect, 5);
        draw_dark_glass(s, popup.rect, 5);
        gfx_fill_rect(s, panel, gfx_rgb(0xFF, 0xFF, 0xFF));
        gfx_draw_rect(s, panel, 1, gfx_rgba(0, 0, 0, 0x60));
    }
    draw_header(s, &pal);
    draw_nav(s, &pal);
    if (cp.zoom == 0)
        draw_days(s, &pal);
    else
        draw_zoomed(s, &pal);
    draw_agenda(s, &pal);
}

/* -------------------------------------------------------------- actions -- */

/* Previous / next month, year or decade. */
static void step(int n)
{
    if (cp.zoom == 0) {
        cal_month_step(&cp.year, &cp.month, n);
        /* The selection goes along, to the same day of the month. */
        cp.sel = cal_add_months(cp.sel, n);
    } else {
        int32_t y = cp.year + n * (cp.zoom == 1 ? 1 : 10);
        if (y < CAL_YEAR_MIN)
            y = CAL_YEAR_MIN;
        if (y > CAL_YEAR_MAX)
            y = CAL_YEAR_MAX;
        cp.year = y;
    }
    cp.message[0] = '\0';
    refresh();
}

static void go_today(void)
{
    cp.zoom = 0;
    select_day(today());
}

static int calendar_app(void)
{
    for (int i = 0; i < app_count; i++)
        if (apps[i].program != NULL && strcmp(apps[i].program, "calendar") == 0)
            return i;
    return -1;
}

static void open_app(struct cal_date d)
{
    char date[11];
    cal_format_iso(d, date);
    int index = calendar_app();
    popup_close();
    if (index >= 0)
        app_launch(index, date);
}

static void add_event(void)
{
    struct cal_event e;
    if (cp.add.length == 0)
        return;
    if (!cal_quick_event(cp.add.text, cp.sel, &e)) {
        snprintf(cp.message, sizeof cp.message, "Type a title, e.g. \"14:00 Lunch\".");
        damage(popup.rect);
        return;
    }
    store_open();
    int err = cal_store_add(&store, &e);
    if (err < 0) {
        snprintf(cp.message, sizeof cp.message, "Couldn't add it: %s.", error_name(-err));
        damage(popup.rect);
        return;
    }
    text_box_clear(&cp.add);
    cp.message[0] = '\0';
    int64_t now = 0;
    desktop_unix_time(&now);
    reminders_changed(now);
    refresh();
}

static void zoom_in(int i)
{
    if (cp.zoom == 1) {
        cp.month = i + 1;
        cp.zoom = 0;
        int last = cal_days_in_month(cp.year, cp.month);
        cp.sel = cal_date_make(cp.year, cp.month, cp.sel.day > last ? last : cp.sel.day);
    } else {
        int32_t y = cp.year / 10 * 10 - 1 + i;
        if (y < CAL_YEAR_MIN || y > CAL_YEAR_MAX)
            return;
        cp.year = y;
        cp.zoom = 1;
    }
    refresh();
}

/* ---------------------------------------------------------------- input -- */

/* The part at (x, y) and its index. */
static enum part part_at(int32_t x, int32_t y, int *index)
{
    *index = 0;
    if (gfx_rect_contains(title_rect(), x, y))
        return P_TITLE;
    if (gfx_rect_contains(arrow_rect(-1), x, y))
        return P_PREV;
    if (gfx_rect_contains(arrow_rect(1), x, y))
        return P_NEXT;
    if (cp.zoom == 0) {
        if (cp.week_numbers && gfx_rect_contains(weeknum_header(), x, y))
            return P_WEEKNUM;
        if (!cp.week_numbers && gfx_rect_contains(gfx_rect_make(content().x, grid_top(), 20,
                                                                DAYS_H), x, y))
            return P_WEEKNUM;           /* where "Wk" would be: turns them on */
        for (int i = 0; i < GRID_ROWS * 7; i++) {
            if (gfx_rect_contains(cell_rect(i), x, y)) {
                *index = i;
                return P_CELL;
            }
        }
    } else {
        for (int i = 0; i < 12; i++) {
            if (gfx_rect_contains(zoom_rect(i), x, y)) {
                *index = i;
                return P_CELL;
            }
        }
    }
    if (today_shown() && gfx_rect_contains(today_rect(), x, y))
        return P_TODAY;
    int shown = cp.agenda_count < cp.rows ? cp.agenda_count : cp.rows;
    for (int i = 0; i < shown && cp.message[0] == '\0'; i++) {
        if (gfx_rect_contains(event_rect(i), x, y)) {
            *index = i;
            return P_EVENT;
        }
    }
    if (gfx_rect_contains(field_rect(), x, y))
        return P_FIELD;
    if (gfx_rect_contains(open_rect(), x, y))
        return P_OPEN;
    return P_NONE;
}

static void click(enum part p, int i)
{
    switch (p) {
    case P_TITLE:
        if (cp.zoom < 2) {
            cp.zoom++;
            damage(popup.rect);
        }
        break;
    case P_PREV: step(-1); break;
    case P_NEXT: step(1); break;
    case P_CELL:
        if (cp.zoom == 0) {
            int64_t first = cal_day_number(cal_grid_start_from(cp.year, cp.month, desktop.choices.week_start));
            cp.ring = false;
            select_day(cal_from_day_number(first + i));
        } else {
            zoom_in(i);
        }
        break;
    case P_WEEKNUM:
        cp.week_numbers = !cp.week_numbers;
        settings_set_bool(desktop.settings, "calendar", "week_numbers", cp.week_numbers);
        settings_save(desktop.settings);    /* a failure: only not kept   */
        damage(popup.rect);
        break;
    case P_TODAY:
        go_today();
        break;
    case P_EVENT:
        open_app(cp.sel);
        break;
    case P_FIELD:
        cp.field_focus = true;
        damage(popup.rect);
        break;
    case P_OPEN:
        open_app(cp.sel);
        break;
    case P_NONE:
    default:
        break;
    }
}

static bool calendar_pointer(const struct input_event *e)
{
    int index;
    enum part p = part_at(e->x, e->y, &index);
    if (p != cp.hover || index != cp.hover_index) {
        cp.hover = p;
        cp.hover_index = index;
        damage(popup.rect);
    }
    if (e->wheel != 0) {
        step(e->wheel > 0 ? -1 : 1);
        return true;
    }
    if ((e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT)) {
        if (p != P_FIELD && cp.field_focus && p != P_NONE) {
            cp.field_focus = false;
            damage(popup.rect);
        }
        click(p, index);
    }
    return true;
}

/* An arrow key: move the focused day (month, year) by n. */
static void move_focus(int days, int cells)
{
    cp.ring = true;
    if (cp.zoom == 0) {
        select_day(cal_add_days(cp.sel, days));
    } else if (cp.zoom == 1) {
        struct cal_date d = cal_add_months(cp.sel.year == cp.year ? cp.sel
                                           : cal_date_make(cp.year, 1, 1), cells);
        cp.sel = d;
        cp.year = d.year;
        refresh();
    } else {
        int32_t y = (cp.sel.year / 10 == cp.year / 10 ? cp.sel.year : cp.year) + cells;
        if (y < CAL_YEAR_MIN || y > CAL_YEAR_MAX)
            return;
        cp.sel = cal_add_months(cp.sel, (int64_t)(y - cp.sel.year) * 12);
        cp.year = y;
        refresh();
    }
}

static bool calendar_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    if (cp.field_focus) {
        switch (e->key) {
        case KEY_ENTER: case KEY_KP_ENTER:
            add_event();
            return true;
        case KEY_ESCAPE:
            if (cp.add.length == 0) {
                popup_close();
                return true;
            }
            text_box_clear(&cp.add);
            cp.message[0] = '\0';
            damage(popup.rect);
            return true;
        case KEY_TAB:
            cp.field_focus = false;
            damage(popup.rect);
            return true;
        default:
            if (text_box_key(&cp.add, e)) {
                cp.message[0] = '\0';
                damage(popup.rect);
            }
            return true;
        }
    }
    switch (e->key) {
    case KEY_ESCAPE:    popup_close(); return true;
    case KEY_LEFT:      move_focus(-1, -1); return true;
    case KEY_RIGHT:     move_focus(1, 1); return true;
    case KEY_UP:        move_focus(-7, -4); return true;
    case KEY_DOWN:      move_focus(7, 4); return true;
    case KEY_PAGE_UP:   step(-1); return true;
    case KEY_PAGE_DOWN: step(1); return true;
    case KEY_HOME:      cp.ring = true; go_today(); return true;
    case KEY_TAB:
        cp.field_focus = true;
        damage(popup.rect);
        return true;
    case KEY_ENTER: case KEY_KP_ENTER:
        if (cp.zoom == 1)
            zoom_in(cp.sel.year == cp.year ? cp.sel.month - 1 : 0);
        else if (cp.zoom == 2)
            zoom_in(cp.sel.year / 10 == cp.year / 10 ? cp.sel.year % 10 + 1 : 1);
        else
            cp.field_focus = true;
        damage(popup.rect);
        return true;
    default:
        break;
    }
    /* Typing starts the add box (but not shortcuts). */
    if (e->codepoint >= 0x20 && !(e->modifiers & (MOD_CTRL | MOD_LEFT_ALT)) && cp.zoom == 0) {
        cp.field_focus = true;
        text_box_key(&cp.add, e);
        damage(popup.rect);
    }
    return true;
}

static void calendar_closed(void)
{
    damage(bar_clock_rect());
}

void calendar_choices_changed(void)
{
    if (popup.kind == POPUP_CALENDAR)
        refresh();                      /* the grid's first day may have moved */
}

void calendar_toggle(void)
{
    if (popup.kind == POPUP_CALENDAR) {
        popup_close();
        return;
    }
    store_open();
    if (cal_store_refresh(&store) > 0) {  /* the app may have changed it  */
        int64_t now = 0;
        desktop_unix_time(&now);
        reminders_changed(now);
    }
    memset(&cp.add, 0, sizeof cp.add);
    cp.zoom = 0;
    cp.ring = false;
    cp.field_focus = false;
    cp.message[0] = '\0';
    cp.hover = P_NONE;
    cp.week_numbers = settings_get_bool(desktop.settings, "calendar", "week_numbers", true);
    cp.sel = today();
    follow_selection();

    /* As many agenda rows as the screen has room for (1-4). */
    int32_t room = flat() ? panel_flyout_room() : desktop.work.h - 24;
    cp.rows = AGENDA_ROWS_MAX;
    while (cp.rows > 1 && total_height(cp.rows) > room)
        cp.rows--;
    int32_t w = flat() ? CAL_W : CAL_W + 16, h = total_height(cp.rows);
    struct gfx_rect c = bar_clock_rect();
    bool below = flat();                /* the panel's clock is at the top */
    int32_t x = below ? c.x + c.w / 2 - w / 2 : c.x + c.w - w;
    if (x + w > desktop.width - 4)
        x = desktop.width - 4 - w;
    if (x < 4)
        x = 4;
    int32_t y = desktop.work.y + desktop.work.h - h - 6;
    if (y < 4)
        y = 4;
    if (below) {                        /* from the panel, wherever it is */
        struct gfx_rect at = panel_flyout(c, x, w, h);
        x = at.x;
        y = at.y;
    }
    struct popup p = {
        .kind = POPUP_CALENDAR,
        .rect = gfx_rect_make(x, y, w, h),
        .draw = calendar_draw,
        .pointer = calendar_pointer,
        .key = calendar_key,
        .closed = calendar_closed,
    };
    popup_open(&p);
    refresh();
    damage(c);
}

/* -------------------------------------------------------------- reminders -- */

/* A reminder's island id: the occurrence (event id, day). */
static uint64_t reminder_id(uint32_t event, int64_t day)
{
    return (uint64_t)event << 32 | (uint32_t)day;
}

static void reminder_event(uint64_t id, uint32_t what, uint32_t button);

static void live_forget(uint64_t id)
{
    for (int k = 0; k < rem.live_count; k++)
        if (rem.live[k] == id) {
            memmove(&rem.live[k], &rem.live[k + 1],
                    (size_t)(rem.live_count - k - 1) * sizeof rem.live[0]);
            rem.live_count--;
            return;
        }
}

/* Show one due reminder as its island (buttons: Snooze, Dismiss). */
static void reminder_show(const struct cal_due *due, int64_t now)
{
    /* the words in room to spare: notify_live_fill cuts them to the
     * island's on a whole letter (a title or place may be any UTF-8) */
    char title[CAL_TITLE_MAX], body[CAL_TITLE_MAX + CAL_PLACE_MAX + 128];
    cal_reminder_text(due, now, title, sizeof title, body, sizeof body);
    struct wm_island_set m;
    notify_live_fill(&m, WM_ISLAND_REMINDER, WM_ISLAND_ONGOING, 0, 0, title, body, "calendar",
                     "Snooze 10 min", "Dismiss");
    uint64_t id = reminder_id(due->event->id, due->day);
    live_forget(id);                    /* (shown again: the newest now) */
    if (rem.live_count == REMINDERS_LIVE) {
        uint64_t oldest = rem.live[0];
        live_forget(oldest);
        notify_live_clear(reminder_event, oldest);  /* its row stays in the bell */
    }
    if (notify_live_set(reminder_event, id, &m, NOTIFY_OPEN_COMMAND, "calendar") < 0) {
        notify_open(m.title, m.body, "calendar", NOTIFY_OPEN_COMMAND, "calendar");  /* plain */
        return;
    }
    if (rem.live_count < REMINDERS_LIVE)    /* (shown and ended at once: forgotten) */
        rem.live[rem.live_count++] = id;
}

static void snoozes_save(void);

/* The person answered a reminder's island. Snooze: again in SNOOZE_S;
 * Dismiss, X: over (nothing to do - each reminder shows once). */
static void reminder_event(uint64_t id, uint32_t what, uint32_t button)
{
    if (what == WM_ISLAND_EV_CLOSED || what == WM_ISLAND_EV_ENDED)
        live_forget(id);
    if (what != WM_ISLAND_EV_BUTTON || button != 0)
        return;
    int64_t now = 0;
    if (desktop_unix_time(&now) < 0)
        return;
    int at = 0;
    for (int k = 0; k < SNOOZE_MAX; k++) {
        if (rem.snoozed[k].event == 0) {
            at = k;
            break;
        }
        if (rem.snoozed[k].at < rem.snoozed[at].at)
            at = k;                     /* full: the soonest makes room */
    }
    uint32_t event = (uint32_t)(id >> 32);
    const struct cal_event *e = NULL;
    for (int i = 0; i < store.count && e == NULL; i++)
        if (store.events[i].id == event)
            e = &store.events[i];
    if (e == NULL)
        return;                         /* gone already: nothing to snooze */
    rem.snoozed[at].event = event;
    rem.snoozed[at].day = (int64_t)(int32_t)(uint32_t)id;
    rem.snoozed[at].at = now + SNOOZE_S;
    rem.snoozed[at].date = e->date;
    rem.snoozed[at].start = e->start;
    rem.snoozed[at].remind = e->remind;
    rem.snoozed[at].repeat = e->repeat;
    snoozes_save();
}

/* The shell scene's swap (calendar_scene_remind, below). */
static struct cal_store saved_store;
static bool saved_ready, scene_on;

/* K1321: the snoozes in `set` (desktop.conf), one key each: "EVENT DAY AT
 * YEAR-MONTH-DAY START REMIND REPEAT"; an empty slot's key removed. */
static void snoozes_save_to(struct settings *set)
{
    for (int k = 0; k < SNOOZE_MAX; k++) {
        char key[8], line[96];
        snprintf(key, sizeof key, "s%d", k);
        if (rem.snoozed[k].event == 0) {
            (void)settings_remove(set, SNOOZE_SECTION, key);   /* -ENOENT: none */
            continue;
        }
        snprintf(line, sizeof line, "%u %lld %lld %d-%u-%u %d %d %u", rem.snoozed[k].event,
                 (long long)rem.snoozed[k].day, (long long)rem.snoozed[k].at,
                 (int)rem.snoozed[k].date.year, (unsigned)rem.snoozed[k].date.month,
                 (unsigned)rem.snoozed[k].date.day, (int)rem.snoozed[k].start,
                 (int)rem.snoozed[k].remind, (unsigned)rem.snoozed[k].repeat);
        (void)settings_set_string(set, SNOOZE_SECTION, key, line);
    }
}

static void snoozes_save(void)
{
    if (scene_on || desktop.settings == NULL)
        return;                         /* the shell scene: never written */
    snoozes_save_to(desktop.settings);
    desk_save_soon();                   /* a failure: kept in memory, retried */
}

/* The next field of `*p` up to `stop` (or the end) as a number: false if
 * empty, too long or not a whole number. */
static bool snooze_field(const char **p, char stop, int64_t *out)
{
    char field[24];
    size_t n = 0;
    while ((*p)[n] != '\0' && (*p)[n] != stop) {
        if (n + 1 >= sizeof field)
            return false;
        field[n] = (*p)[n];
        n++;
    }
    field[n] = '\0';
    if (n == 0 || !parse_int(field, out))
        return false;
    *p += n;
    if (**p == stop && stop != '\0')
        (*p)++;
    return true;
}

/* One saved snooze read back: false for a line that isn't one (hostile or
 * damaged files are read, never trusted: every number in its range). */
static bool snooze_parse(const char *line, uint32_t *event, int64_t *day, int64_t *at,
                         struct cal_date *date, int16_t *start, int16_t *remind,
                         uint8_t *repeat)
{
    int64_t ev, d, when, year, month, mday, st, rm, rp;
    const char *p = line;
    if (line == NULL || strlen(line) > 90 || !snooze_field(&p, ' ', &ev) ||
        !snooze_field(&p, ' ', &d) || !snooze_field(&p, ' ', &when) ||
        !snooze_field(&p, '-', &year) || !snooze_field(&p, '-', &month) ||
        !snooze_field(&p, ' ', &mday) || !snooze_field(&p, ' ', &st) ||
        !snooze_field(&p, ' ', &rm) || !snooze_field(&p, '\0', &rp) || *p != '\0')
        return false;
    if (ev <= 0 || ev > UINT32_MAX || year < CAL_YEAR_MIN || year > CAL_YEAR_MAX ||
        month < 1 || month > 12 || mday < 1 || mday > 31 || st < INT16_MIN || st > INT16_MAX ||
        rm < INT16_MIN || rm > INT16_MAX || rp < 0 || rp > 255 || d < INT32_MIN ||
        d > INT32_MAX)
        return false;
    struct cal_date dd = cal_date_make((int32_t)year, (int)month, (int)mday);
    if (!cal_date_valid(dd))
        return false;
    *event = (uint32_t)ev;
    *day = d;
    *at = when;
    *date = dd;
    *start = (int16_t)st;
    *remind = (int16_t)rm;
    *repeat = (uint8_t)rp;
    return true;
}

/* K1321: the snoozes saved in `set`, as of `now`: one more than
 * REMINDER_LATE_S late (the desktop was off meanwhile) is not worth
 * showing, and one further ahead than a snooze can be is damaged; both
 * dropped, as are lines that aren't snoozes. True if any was dropped
 * (the file then wants saving). */
static bool snoozes_load_from(struct settings *set, int64_t now)
{
    bool dropped = false;
    memset(rem.snoozed, 0, sizeof rem.snoozed);
    for (int k = 0; k < SNOOZE_MAX; k++) {
        char key[8];
        snprintf(key, sizeof key, "s%d", k);
        const char *line = settings_get_string(set, SNOOZE_SECTION, key, NULL);
        if (line == NULL)
            continue;
        uint32_t event;
        int64_t day, at;
        struct cal_date date;
        int16_t start, remind;
        uint8_t repeat;
        if (!snooze_parse(line, &event, &day, &at, &date, &start, &remind, &repeat) ||
            at < now - REMINDER_LATE_S || at > now + SNOOZE_S + 60) {
            dropped = true;
            continue;
        }
        rem.snoozed[k].event = event;
        rem.snoozed[k].day = day;
        rem.snoozed[k].at = at;
        rem.snoozed[k].date = date;
        rem.snoozed[k].start = start;
        rem.snoozed[k].remind = remind;
        rem.snoozed[k].repeat = repeat;
    }
    return dropped;
}

/* Snoozed reminders whose time came: shown again, if the event is still
 * there as it was snoozed - not deleted, not moved (date, start, repeat),
 * its reminder neither changed nor turned off - and still has that day. */
static void snoozes_check(int64_t now)
{
    bool ended = false;
    for (int k = 0; k < SNOOZE_MAX; k++) {
        if (rem.snoozed[k].event == 0 || rem.snoozed[k].at > now)
            continue;
        uint32_t event = rem.snoozed[k].event;
        int64_t day = rem.snoozed[k].day;
        rem.snoozed[k].event = 0;
        ended = true;
        for (int i = 0; i < store.count; i++) {
            const struct cal_event *e = &store.events[i];
            if (e->id != event)
                continue;
            if (e->remind != CAL_NO_REMINDER && e->remind == rem.snoozed[k].remind &&
                e->start == rem.snoozed[k].start && e->repeat == rem.snoozed[k].repeat &&
                cal_same(e->date, rem.snoozed[k].date) && cal_occurs_on(e, day)) {
                struct cal_due due = { .event = &store.events[i], .day = day, .fire = now };
                reminder_show(&due, now);
            }
            break;
        }
    }
    if (ended)
        snoozes_save();                 /* shown (or gone): not again */
}

/* The shell scene's (islandscene.c): `e` as if it were the calendar's
 * only event, its reminder for `day` shown as of `now`; the snoozes
 * looked at as of `now`; everything put back. The store is swapped, never
 * written: the scene runs without the events file. */
void calendar_scene_remind(struct cal_event *e, int64_t day, int64_t now)
{
    if (!scene_on) {
        saved_store = store;
        saved_ready = store_ready;
        scene_on = true;
    }
    memset(&store, 0, sizeof store);
    store.events = e;
    store.count = 1;
    store.capacity = 1;
    store_ready = true;
    struct cal_due due = { .event = e, .day = day, .fire = now };
    reminder_show(&due, now);
}

void calendar_scene_snoozes(int64_t now)
{
    snoozes_check(now);
}

void calendar_scene_end(void)
{
    memset(rem.snoozed, 0, sizeof rem.snoozed);
    rem.live_count = 0;
    if (scene_on) {
        store = saved_store;
        store_ready = saved_ready;
        scene_on = false;
    }
}

int calendar_snoozed(void)
{
    int n = 0;
    for (int k = 0; k < SNOOZE_MAX; k++)
        n += rem.snoozed[k].event != 0;
    return n;
}

/* The start of every minute: notice changes to the file, show what is due. */
static void reminders_check(void)
{
    int64_t now = 0;
    if (desktop_unix_time(&now) < 0)
        return;                         /* no clock: no reminders          */
    if (!store_ready) {
        store_open();
        rem.shown_until = now - 60;     /* the minute that just began      */
        reminders_changed(now);
        /* K1321: the snoozes an earlier desktop kept */
        if (desktop.settings != NULL && snoozes_load_from(desktop.settings, now))
            snoozes_save();
    } else if (cal_store_refresh(&store) != 0) {
        reminders_changed(now);         /* changed (or unreadable: retried) */
        if (popup.kind == POPUP_CALENDAR)
            refresh();
    }
    if (now < rem.shown_until - 120) {  /* the clock was set back          */
        rem.shown_until = now;
        reminders_changed(now);
    }
    snoozes_check(now);
    if (rem.next_due > now)
        return;                         /* the cheap answer, nearly always */
    struct cal_due due[8];
    int n = cal_reminders_due(store.events, store.count, rem.shown_until, now, due, 8);
    for (int i = 0; i < n; i++) {
        if (now - due[i].fire > REMINDER_LATE_S)
            continue;                   /* too late to be useful           */
        reminder_show(&due[i], now);
    }
    rem.shown_until = now;
    reminders_changed(now);
}

/* The calendar shows seconds: redraw its clock when the second changes -
 * not on every pass of the main loop (that runs after every event).
 * And the reminders' minute check. Returns `next`, or sooner. */
uint64_t calendar_tick(uint64_t next)
{
    if (desktop.now >= rem.next_check) {
        reminders_check();
        /* At the start of the next minute (a little after: the clock
         * second has surely turned). */
        int64_t now = 0;
        desktop_unix_time(&now);
        int64_t into = now % 60;
        rem.next_check = desktop.now + (uint64_t)(60 - into) * 1000 + 200;
    }
    uint64_t until_check = rem.next_check - desktop.now;
    if (until_check < next)
        next = until_check;
    if (popup.kind != POPUP_CALENDAR)
        return next;
    /* The pointer left the pop-up: no hover left behind. */
    if (cp.hover != P_NONE && !gfx_rect_contains(popup.rect, desktop.pointer_x, desktop.pointer_y)) {
        cp.hover = P_NONE;
        damage(popup.rect);
    }
    static uint64_t last_second = UINT64_MAX;
    static struct cal_date last_day;
    uint64_t second = desktop.now / 1000;
    if (second != last_second) {
        last_second = second;
        damage(time_rect());
        /* At midnight the date line and "today" change too. */
        struct cal_date d = today();
        if (!cal_same(d, last_day)) {
            last_day = d;
            damage(popup.rect);
        }
    }
    uint64_t until = 1000 - desktop.now % 1000;
    return until < next ? until : next;
}

/* ------------------------------------------------------------ self-test -- */

#define CHECK SELFTEST_CHECK

void calendar_snoozes_selftest(struct settings *set)
{
    int64_t now = 1798700000;           /* 31 December 2026 */
    memset(rem.snoozed, 0, sizeof rem.snoozed);
    rem.snoozed[0].event = 7;
    rem.snoozed[0].day = 20818;
    rem.snoozed[0].at = now + 300;
    rem.snoozed[0].date = cal_date_make(2026, 12, 31);
    rem.snoozed[0].start = 600;
    rem.snoozed[0].remind = 15;
    rem.snoozed[0].repeat = 2;
    rem.snoozed[3].event = 9;           /* an all-day one: a negative start */
    rem.snoozed[3].day = 20819;
    rem.snoozed[3].at = now - 60;       /* just due */
    rem.snoozed[3].date = cal_date_make(2027, 1, 1);
    rem.snoozed[3].start = -1;
    rem.snoozed[3].remind = 0;
    rem.snoozed[3].repeat = 0;
    rem.snoozed[5].event = 11;          /* the desktop was off for an hour */
    rem.snoozed[5].day = 20818;
    rem.snoozed[5].at = now - 3600;
    rem.snoozed[5].date = cal_date_make(2026, 12, 30);
    snoozes_save_to(set);
    CHECK(settings_save(set) == 0, "the snoozes saved");
    memset(rem.snoozed, 0, sizeof rem.snoozed);
    CHECK(snoozes_load_from(set, now), "the late one dropped");
    CHECK(rem.snoozed[0].event == 7 && rem.snoozed[0].day == 20818 &&
              rem.snoozed[0].at == now + 300 && cal_same(rem.snoozed[0].date,
                                                         cal_date_make(2026, 12, 31)) &&
              rem.snoozed[0].start == 600 && rem.snoozed[0].remind == 15 &&
              rem.snoozed[0].repeat == 2, "a snooze read back whole");
    CHECK(rem.snoozed[3].event == 9 && rem.snoozed[3].start == -1 &&
              rem.snoozed[3].at == now - 60, "a just-due all-day one read back");
    CHECK(rem.snoozed[5].event == 0 && calendar_snoozed() == 2,
          "more than REMINDER_LATE_S late: not brought back (%d kept)", calendar_snoozed());
    /* saved again: the dropped one's key goes */
    snoozes_save_to(set);
    CHECK(settings_get_string(set, SNOOZE_SECTION, "s5", NULL) == NULL, "its key removed");
    /* hostile lines: none taken */
    static const char *const bad[] = {
        "0 1 1798700000 2026-12-31 0 0 0",          /* no event 0 */
        "7 1 1798700000 2026-02-30 0 0 0",          /* no 30 February */
        "7 1 1798700000 2026-12-31 99999 0 0",      /* past int16 */
        "7 1 1798700000 2026-12-31 0 0 300",        /* past a repeat's byte */
        "7 1 1798700000 2026-12-31 0 0",            /* a field short */
        "7 1 1798700000 2026-12-31 0 0 0 0",        /* one too many */
        "7 1 1798700000 2026-12-31 0 0 0x",         /* not a number */
        "7  1 1798700000 2026-12-31 0 0 0",         /* an empty field */
        "7 1 99999999999999999999 2026-12-31 0 0 0", /* too long a number */
        "7 1 1798701000 2026-12-31 0 0 0",          /* further ahead than a snooze */
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        settings_set_string(set, SNOOZE_SECTION, "s1", bad[i]);
        memset(rem.snoozed, 0, sizeof rem.snoozed);
        bool dropped = snoozes_load_from(set, now);
        CHECK(dropped && rem.snoozed[1].event == 0, "a bad line refused: %s", bad[i]);
    }
    settings_remove(set, SNOOZE_SECTION, "s1");
    memset(rem.snoozed, 0, sizeof rem.snoozed);
}
#undef CHECK
