/*
 * face.c - the face of the lock screen's curtain and of the login screen's
 * first stage (owner, 31 December 2026): on the blurred desktop picture,
 *
 *   THE DAY        the day of the week in big capitals, widely spaced,
 *                  centred high (Inter Display Medium 168, or 80 on small
 *                  screens);
 *   THE CLOCK      hours and minutes in Inter Display Light (180, or 112) -
 *                  no seconds (owner, 31 December 2026) - in the person's
 *                  12- or 24-hour form (12-hour: "PM" small beside the
 *                  digits, where the design's seconds would have been),
 *                  and the full date under it in the person's order
 *                  (system_date_text, the panel's: "Thursday 31 December");
 *   THE CALENDAR   beside the clock: the month and year, the weekday
 *                  initials ("Mo Tu We", from the week start), the days,
 *                  today in an accent-filled circle, weekends dimmer (the
 *                  owner chose the larger of two calendars).
 *
 * Both screens draw it from here, from the same layout, so they look the
 * same: login_face_bottom keeps it above the curtain's "Press Ctrl+Alt+Del"
 * line and version corner AND above the welcome screen's Log in button on
 * every screen, whichever screen it is drawn on.
 *
 * SMALL SCREENS. login_face_layout tries, in order: the large faces with
 * the calendar; the small faces with it; the large faces without it; the
 * small faces without it - so on a small screen the calendar is dropped
 * first, then the type gets smaller. A face is chosen by its width (the
 * widest day name, so the spacing doesn't change from day to day) and the
 * height (six calendar rows, so nothing moves from month to month). The
 * day word's spacing is the owner's (0.34 of its size) where it fits and
 * at least 0.08 of it; less than that and the next choice is tried.
 *
 * MISSING FONTS. The Display faces hold only the characters they are drawn
 * with and are found by their exact size (gfx_font_find): a face that is
 * missing, or lacks a character, is never used. Without them the day and
 * the clock are drawn in Sans Bold 28 (the fallback choice), small but
 * whole - the screen must work with a damaged /res.
 *
 * Like welcome.c and rootprompt.c: no system calls and no state here, so
 * the host test (tests/host/login_test.c) and `login --selftest` draw what
 * the screens draw. The names of the days and months are calendar.h's
 * (user/lib/caldate.c), the date's order system_prefs.h's, the clock's
 * form desktop_prefs.h's: no second copy of any of them.
 */
#ifdef KUI_HOST                 /* the host test (tests/host/login_test.c) */
#  include <stdio.h>
#  include <string.h>
#else
#  include "kovalen.h"
#endif
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "calendar.h"
#include "system_prefs.h"       /* system_date_text, SYSTEM_DATE_* */
#include "desktop_prefs.h"      /* prefs_clock_text */
#include "login.h"

/* The two steps of faces (gfx_font_find sizes: tools/make_font.py). */
struct faces {
    int32_t day, clock;         /* Display Medium (capitals), Light (digits) */
    int32_t gap_x, gap_x_min;   /* between the clock and the calendar        */
    int32_t date_gap;           /* between the digits and the date           */
};
static const struct faces faces[] = {
    [LOGIN_FACES_LARGE]    = { 168, 180, 120, 56, 26 },
    [LOGIN_FACES_SMALL]    = { 80, 112, 64, 32, 14 },
    [LOGIN_FACES_FALLBACK] = { 0, 0, 48, 24, 8 },
};

#define TRACK_MAX      34       /* the day word's spacing, per cent of its size */
#define TRACK_MIN      8
#define TOP_IDEAL      19       /* the day word's top, per cent of the height   */
#define TOP_MIN        5
#define GAP_IDEAL      11       /* between the word and the clock, per cent     */
#define GAP_MIN        4
#define MARGIN_DIV     20       /* the sides: a twentieth of the width each ... */
#define MARGIN_MIN     16       /* ... at least this                            */
#define BOTTOM_GAP     24       /* above the hint and the Log in button         */
#define HINT_FROM_FOOT 80       /* the curtain's hint, this far above the foot  */
#define HINT_H         28
#define DATE_SIZE      28       /* the date and "PM" (at 100 % text)            */
#define CELL_W         58       /* the larger calendar (owner)                  */
#define CELL_H         50
#define NUMBER_SIZE    20
#define TITLE_SIZE     16
#define INITIAL_SIZE   13
#define TITLE_GAP      10
#define HEAD_GAP       10
#define AMPM_GAP       10
#define ROWS_MAX       6        /* a month spans 4-6 weeks: room for 6          */

/* --------------------------------------------------------------- look -- */

void login_face_look_default(struct login_face_look *l, bool high_contrast, uint32_t text_size)
{
    memset(l, 0, sizeof *l);
    l->high_contrast = high_contrast;
    l->clock_24h = true;
    l->week_start = 1;
    l->date_format = SYSTEM_DATE_DMY;
    l->text_size = login_text_size(text_size);
}

/* K1375 (decided, 1 January 2027): the locked screen shows no media
 * controls and no track title, because a locked screen doesn't show what
 * the person is doing. What the curtain knows of the person's session is
 * this struct and nothing else (the secure screen is nobody, on its own
 * display, with no connection to the desktop's media sessions); a field
 * added here is a new thing shown on a locked screen and needs the same
 * decision first. */
_Static_assert(sizeof(struct login_lock_look) == 12,
               "the curtain's look: week start, date format, clock, high contrast only (K1375)");

bool login_face_look_from_lock(const struct login_lock_look *given,
                               struct login_face_look *l)
{
    login_face_look_default(l, false, 100);
    if (given == NULL || given->version != LOGIN_LOCK_LOOK_VERSION ||
        (given->flags & ~LOGIN_LOCK_LOOK_ALL) != 0 ||
        !(given->week_start == 1 || given->week_start == 6 || given->week_start == 7) ||
        given->date_format > SYSTEM_DATE_YMD)
        return false;                   /* the kernel checks it too: never seen */
    l->clock_24h = (given->flags & LOGIN_LOCK_LOOK_24H) != 0;
    l->high_contrast = (given->flags & LOGIN_LOCK_LOOK_HIGH_CONTRAST) != 0;
    l->week_start = given->week_start;
    l->date_format = given->date_format;
    return true;
}

void login_face_golden_time(struct date_time *t)
{
    memset(t, 0, sizeof *t);
    t->year = 2026;
    t->month = 12;
    t->day = 31;
    t->hour = 15;
    t->minute = 42;
    t->weekday = 4;                     /* Thursday */
}

void login_curtain_golden_view(struct login_curtain *v, int32_t width, int32_t height)
{
    memset(v, 0, sizeof *v);
    v->width = width;
    v->height = height;
    login_face_look_default(&v->look, false, 100);
    v->time_known = true;
    login_face_golden_time(&v->time);
}

uint64_t login_face_tick_ms(unsigned second)
{
    if (second >= 59)
        return 250;                     /* the minute turns within a second */
    return (uint64_t)(59 - second) * 1000 + 250;
}

struct ink {
    uint32_t text, dim, weekend, accent, on_accent;
    uint32_t shadow, soft;              /* 0: none (high contrast) */
};

static void ink_of(const struct login_face_look *l, struct ink *k)
{
    struct login_palette p;
    login_palette_get(&p, l->high_contrast);
    if (l->high_contrast) {
        /* High contrast black: no shadows; weekends stay white (green
         * means "can't be used" there: the desktop's calendar does so). */
        *k = (struct ink){ p.text, p.text_dim, p.text, p.accent, p.on_accent, 0, 0 };
        return;
    }
    *k = (struct ink){ p.text, gfx_rgba(255, 255, 255, 0xC8), gfx_rgba(255, 255, 255, 0x80),
                       p.accent, p.on_accent, gfx_rgba(0, 0, 0, 0x50), gfx_rgba(0, 0, 0, 0x40) };
}

/* ---------------------------------------------------------- the words -- */

static bool time_valid(const struct date_time *t)
{
    return t != NULL && t->year >= CAL_YEAR_MIN && t->year <= CAL_YEAR_MAX &&
           cal_date_valid(cal_date_make(t->year, t->month, t->day)) && t->hour < 24 &&
           t->minute < 60;
}

static unsigned week_start_of(const struct login_face_look *l)
{
    return l->week_start == 6 || l->week_start == 7 ? l->week_start : 1;
}

static void upper(const char *in, char *out, size_t size)
{
    size_t i = 0;
    for (; in[i] != '\0' && i + 1 < size; i++)
        out[i] = in[i] >= 'a' && in[i] <= 'z' ? (char)(in[i] - 'a' + 'A') : in[i];
    out[i] = '\0';
}

/* The texts for `t`: the day in capitals, the clock's digits and its
 * "AM"/"PM", the date, the calendar's month and year. */
static void words(const struct login_face_look *l, const struct date_time *t, struct login_face *f)
{
    struct cal_date d = cal_date_make(t->year, t->month, t->day);
    const char *weekday = cal_weekday_name(cal_weekday(d));
    upper(weekday, f->day_text, sizeof f->day_text);
    char clock[16];
    prefs_clock_text(clock, sizeof clock, t->hour, t->minute, 0, l->clock_24h, false);
    /* "2:05 PM": the digits, then the mark (drawn small beside them). */
    char *space = strchr(clock, ' ');
    f->ampm_text[0] = '\0';
    if (space != NULL) {
        strlcpy(f->ampm_text, space + 1, sizeof f->ampm_text);
        *space = '\0';
    }
    strlcpy(f->clock_text, clock, sizeof f->clock_text);
    unsigned format = l->date_format <= SYSTEM_DATE_YMD ? l->date_format : SYSTEM_DATE_DMY;
    system_date_text(f->date_text, sizeof f->date_text, format, weekday, t->year, t->month,
                     t->day, cal_month_name(t->month), false);
    snprintf(f->month_text, sizeof f->month_text, "%s %d", cal_month_name(t->month),
             (int)t->year);
}

/* ------------------------------------------------------------ measure -- */

static int32_t advance16(const struct gfx_font *font, char c)
{
    return gfx_font_glyph(font, (uint8_t)c)->advance;
}

/* The word's width with `track` pixels between letters. */
static int32_t tracked_width(const struct gfx_font *font, const char *text, int32_t track)
{
    int64_t pen = 0;
    size_t n = strlen(text);
    for (size_t i = 0; i < n; i++)
        pen += advance16(font, text[i]) + (i + 1 < n ? (int64_t)track * 16 : 0);
    return (int32_t)((pen + 8) / 16);
}

static bool has_all(const struct gfx_font *font, const char *chars)
{
    if (font == NULL)
        return false;
    for (; *chars != '\0'; chars++)
        if (!gfx_font_has(font, (uint8_t)*chars))
            return false;
    return true;
}

/* The widest a clock's digits can be in `font`: four of its widest digit
 * and the colon, so the clock's box (and what a minute's tick redraws)
 * holds every time and nothing beside it moves. */
static int32_t clock_box_width(const struct gfx_font *font)
{
    int32_t widest = 0;
    for (char c = '0'; c <= '9'; c++)
        if (advance16(font, c) > widest)
            widest = advance16(font, c);
    return (4 * widest + advance16(font, ':') + 15) / 16;
}

int32_t login_face_bottom(int32_t width, int32_t height, uint32_t text_size)
{
    struct gfx_rect hint = login_curtain_hint(width, height);
    struct gfx_rect button = login_welcome_button(width, height, text_size);
    int32_t lowest = hint.y < button.y - LOGIN_RING_GAP ? hint.y : button.y - LOGIN_RING_GAP;
    return lowest - BOTTOM_GAP;
}

struct gfx_rect login_curtain_hint(int32_t width, int32_t height)
{
    return gfx_rect_make(0, height - HINT_FROM_FOOT, width, HINT_H);
}

/* The fonts of one choice; false if its faces can't be used. */
static bool pick_fonts(int which, const struct login_face_look *l, struct login_face *f)
{
    if (which == LOGIN_FACES_FALLBACK) {
        f->day_font = gfx_font_get(GFX_FONT_SANS_BOLD, 28);
        f->clock_font = gfx_font_get(GFX_FONT_SANS_BOLD, 28);
    } else {
        f->day_font = gfx_font_find(GFX_FONT_DISPLAY, faces[which].day);
        f->clock_font = gfx_font_find(GFX_FONT_DISPLAY, faces[which].clock);
        if (!has_all(f->day_font, "ABCDEFGHIJKLMNOPQRSTUVWXYZ") ||
            !has_all(f->clock_font, "0123456789:"))
            return false;
    }
    uint32_t ts = l->text_size;
    f->ampm_font = gfx_font_get(GFX_FONT_SANS, login_px(ts, DATE_SIZE));
    f->date_font = gfx_font_get(GFX_FONT_SANS, login_px(ts, DATE_SIZE));
    f->title_font = gfx_font_get(GFX_FONT_SANS_BOLD, login_px(ts, TITLE_SIZE));
    f->initial_font = gfx_font_get(GFX_FONT_SANS, login_px(ts, INITIAL_SIZE));
    f->number_font = gfx_font_get(GFX_FONT_SANS, login_px(ts, NUMBER_SIZE));
    f->today_font = gfx_font_get(GFX_FONT_SANS_BOLD, login_px(ts, NUMBER_SIZE));
    return true;
}

/* Try one choice at this size; true and `f` filled if it fits. */
static bool try_layout(int which, bool with_calendar, const struct login_face_look *l,
                       int32_t width, int32_t height, struct login_face *f)
{
    if (!pick_fonts(which, l, f))
        return false;
    const struct faces *k = &faces[which];
    int32_t margin = width / MARGIN_DIV > MARGIN_MIN ? width / MARGIN_DIV : MARGIN_MIN;
    int32_t room = width - 2 * margin;
    int32_t bottom = login_face_bottom(width, height, l->text_size);

    /* THE DAY: the spacing every day name fits with, at most the owner's. */
    int32_t size = f->day_font->size;
    int32_t track = size * TRACK_MAX / 100;
    for (int wd = 1; wd <= 7; wd++) {
        char name[16];
        upper(cal_weekday_name(wd), name, sizeof name);
        int32_t n = (int32_t)strlen(name), natural = tracked_width(f->day_font, name, 0);
        int32_t fits = n > 1 ? (room - natural) / (n - 1) : track;
        if (fits < track)
            track = fits;
    }
    if (track < size * TRACK_MIN / 100)
        return false;
    f->track = track;
    const struct gfx_glyph *cap = gfx_font_glyph(f->day_font, 'H');
    int32_t cap_h = cap->height;

    /* THE CLOCK, with room for "PM", and the date under it. */
    const struct gfx_glyph *zero = gfx_font_glyph(f->clock_font, '0');
    int32_t digits_h = zero->height;
    int32_t box_w = clock_box_width(f->clock_font);
    if (!l->clock_24h)
        box_w += AMPM_GAP + (gfx_text_width(f->ampm_font, "AM") > gfx_text_width(f->ampm_font, "PM")
                             ? gfx_text_width(f->ampm_font, "AM")
                             : gfx_text_width(f->ampm_font, "PM"));
    int32_t date_w = gfx_text_width(f->date_font, f->date_text);
    int32_t block_w = box_w > date_w ? box_w : date_w;
    int32_t block_h = digits_h + k->date_gap + f->date_font->line_height;

    /* THE CALENDAR: six rows' room, whatever the month. */
    f->cell_w = login_px(l->text_size, CELL_W);
    f->cell_h = login_px(l->text_size, CELL_H);
    f->title_h = f->title_font->line_height + TITLE_GAP;
    f->head_h = f->initial_font->line_height + HEAD_GAP;
    int32_t cal_w = 7 * f->cell_w, cal_h = f->title_h + f->head_h + ROWS_MAX * f->cell_h;

    int32_t gap_x = 0, group_w = block_w, group_h = block_h;
    if (with_calendar) {
        gap_x = k->gap_x;
        if (block_w + gap_x + cal_w > room)
            gap_x = room - block_w - cal_w;
        if (gap_x < k->gap_x_min)
            return false;
        group_w = block_w + gap_x + cal_w;
        if (cal_h > group_h)
            group_h = cal_h;
    }
    if (group_w > room)
        return false;

    /* Up and down: the owner's places where they fit, closer where not. */
    int32_t top_min = height * TOP_MIN / 100, gap_min = height * GAP_MIN / 100;
    int32_t spare = bottom - (top_min + cap_h + gap_min + group_h);
    if (spare < 0)
        return false;
    int32_t top = top_min, gap = gap_min;
    int32_t more = height * TOP_IDEAL / 100 - top_min;
    top += spare < more ? spare : more;
    spare -= spare < more ? spare : more;
    more = height * GAP_IDEAL / 100 - gap_min;
    gap += spare < more ? spare : more;

    f->faces = which;
    f->calendar = with_calendar;
    int32_t word_w = tracked_width(f->day_font, f->day_text, track);
    f->day = gfx_rect_make((width - word_w) / 2, top, word_w, cap_h);
    int32_t group_top = top + cap_h + gap;
    int32_t x0 = (width - group_w) / 2;
    int32_t by = group_top + (group_h - block_h) / 2;
    /* The digits' left bearing pulled out, so the clock and the date
     * start on one line. */
    f->digits_x = x0 - zero->left;
    f->digits_y = by - gfx_glyph_top(f->clock_font, zero);
    f->clock = gfx_rect_make(x0, by, box_w, digits_h);
    f->date = gfx_rect_make(x0, by + digits_h + k->date_gap, date_w, f->date_font->line_height);
    /* The tick's area: the box, the digits' bearings and the shadow. */
    f->clock_area = gfx_rect_make(x0 - 8, by - 8, box_w + 16, digits_h + 16);
    if (with_calendar)
        f->cal = gfx_rect_make(x0 + block_w + gap_x, group_top + (group_h - cal_h) / 2, cal_w,
                               cal_h);
    else
        f->cal = gfx_rect_make(0, 0, 0, 0);
    return true;
}

void login_face_layout(const struct login_face_look *l, const struct date_time *t,
                       int32_t width, int32_t height, struct login_face *f)
{
    memset(f, 0, sizeof *f);
    if (!time_valid(t) || width <= 0 || height <= 0)
        return;                         /* no time: no face (the hint stays) */
    words(l, t, f);
    static const struct { int faces; bool calendar; } order[] = {
        { LOGIN_FACES_LARGE, true }, { LOGIN_FACES_SMALL, true },
        { LOGIN_FACES_LARGE, false }, { LOGIN_FACES_SMALL, false },
        { LOGIN_FACES_FALLBACK, false },
    };
    for (size_t i = 0; i < sizeof order / sizeof order[0]; i++)
        if (try_layout(order[i].faces, order[i].calendar, l, width, height, f)) {
            f->shown = true;
            return;
        }
    /* Nothing fits (a screen smaller than any the kernel sets): no face. */
    memset(f, 0, sizeof *f);
}

/* -------------------------------------------------------------- draw -- */

static void text_at(struct gfx_surface *s, const struct gfx_font *font, int32_t x, int32_t y,
                    const char *text, uint32_t color, uint32_t shadow, int32_t lift)
{
    if (shadow != 0)
        gfx_draw_text(s, font, x + lift, y + lift, text, shadow);
    gfx_draw_text(s, font, x, y, text, color);
}

static void draw_day(struct gfx_surface *s, const struct login_face *f, const struct ink *k)
{
    const struct gfx_glyph *cap = gfx_font_glyph(f->day_font, 'H');
    int32_t y = f->day.y - gfx_glyph_top(f->day_font, cap);
    int64_t pen = 0;
    char one[2] = { 0, 0 };
    for (const char *p = f->day_text; *p != '\0'; p++) {
        one[0] = *p;
        text_at(s, f->day_font, f->day.x + (int32_t)((pen + 8) / 16), y, one, k->text, k->shadow, 2);
        pen += advance16(f->day_font, *p) + (int64_t)f->track * 16;
    }
}

static void draw_clock(struct gfx_surface *s, const struct login_face *f, const struct ink *k)
{
    text_at(s, f->clock_font, f->digits_x, f->digits_y, f->clock_text, k->text,
            k->shadow != 0 ? gfx_rgba(0, 0, 0, 0x60) : 0, 2);
    if (f->ampm_text[0] != '\0') {
        /* "PM" small and dim, its capitals' top on the digits' top. */
        int32_t x = f->digits_x + gfx_text_width(f->clock_font, f->clock_text) + AMPM_GAP;
        const struct gfx_glyph *p = gfx_font_glyph(f->ampm_font, 'P');
        text_at(s, f->ampm_font, x, f->clock.y - gfx_glyph_top(f->ampm_font, p), f->ampm_text,
                k->dim, k->shadow, 1);
    }
}

static void draw_calendar(struct gfx_surface *s, const struct login_face *f,
                          const struct login_face_look *l, const struct date_time *t,
                          const struct ink *k)
{
    int32_t x = f->cal.x, y = f->cal.y, cw = f->cell_w, ch = f->cell_h;
    /* The month and year over the first column's numbers. */
    int32_t inset = (cw - gfx_text_width(f->number_font, "8")) / 2 - 2;
    text_at(s, f->title_font, x + (inset > 0 ? inset : 0), y, f->month_text, k->text, k->shadow, 1);
    unsigned ws = week_start_of(l);
    for (int c = 0; c < 7; c++) {
        int wd = (int)((ws - 1 + (unsigned)c) % 7) + 1;      /* ISO weekday */
        char initial[3] = { 0, 0, 0 };
        memcpy(initial, cal_weekday_short(wd), 2);          /* "Mo", "Tu" ... */
        gfx_draw_text_in(s, f->initial_font, gfx_rect_make(x + c * cw, y + f->title_h, cw, f->head_h),
                         initial, GFX_ALIGN_CENTER, wd >= 6 ? k->weekend : k->dim);
    }
    int32_t gy = y + f->title_h + f->head_h;
    struct cal_date first = cal_date_make(t->year, t->month, 1);
    int lead = (int)(cal_day_number(first) -
                     cal_day_number(cal_grid_start_from(t->year, t->month, ws)));
    int days = cal_days_in_month(t->year, t->month);
    for (int n = 1; n <= days; n++) {
        int cell = lead + n - 1, col = cell % 7, row = cell / 7;
        int wd = (int)((ws - 1 + (unsigned)col) % 7) + 1;
        struct gfx_rect r = gfx_rect_make(x + col * cw, gy + row * ch, cw, ch);
        char number[12];
        snprintf(number, sizeof number, "%d", n);
        if (n == t->day) {
            float radius = (float)(ch < cw ? ch : cw) * 0.44f;
            gfx_fill_circle(s, (float)r.x + (float)cw / 2.0f, (float)r.y + (float)ch / 2.0f,
                            radius, k->accent);
            gfx_draw_text_in(s, f->today_font, r, number, GFX_ALIGN_CENTER, k->on_accent);
            continue;
        }
        if (k->soft != 0)
            gfx_draw_text_in(s, f->number_font, gfx_rect_make(r.x + 1, r.y + 1, cw, ch), number,
                             GFX_ALIGN_CENTER, k->soft);
        gfx_draw_text_in(s, f->number_font, r, number, GFX_ALIGN_CENTER,
                         wd >= 6 ? k->weekend : k->text);
    }
}

void login_draw_face(struct gfx_surface *s, const struct login_face *f,
                     const struct login_face_look *l, const struct date_time *t)
{
    if (!f->shown || !time_valid(t))
        return;
    struct ink k;
    ink_of(l, &k);
    draw_day(s, f, &k);
    draw_clock(s, f, &k);
    text_at(s, f->date_font, f->date.x, f->date.y, f->date_text, k.text, k.shadow, 1);
    if (f->calendar)
        draw_calendar(s, f, l, t, &k);
}

void login_draw_curtain(struct gfx_surface *s, const struct login_backdrop *b,
                        const struct login_curtain *v, const struct login_face *f)
{
    struct login_palette p;
    login_palette_get(&p, v->look.high_contrast);
    login_draw_ground(s, b, &p, true);
    if (v->time_known)
        login_draw_face(s, f, &v->look, &v->time);
    const struct gfx_font *large = gfx_font_get(GFX_FONT_SANS, 20);
    struct gfx_rect h = login_curtain_hint(v->width, v->height);
    if (!p.high_contrast)
        gfx_draw_text_in(s, large, gfx_rect_make(h.x + 1, h.y + 1, h.w, h.h), LOGIN_CURTAIN_HINT,
                         GFX_ALIGN_CENTER, gfx_rgba(0, 0, 0, 0x60));
    gfx_draw_text_in(s, large, h, LOGIN_CURTAIN_HINT, GFX_ALIGN_CENTER, p.text);
}

/* ------------------------------------------------------ meaning tree -- */

struct out {
    char  *buffer;
    size_t size, length;
};

static void add(struct out *o, const char *text)
{
    size_t n = strlen(text);
    if (o->length < o->size) {
        size_t room = o->size - o->length;
        memcpy(o->buffer + o->length, text, n < room ? n : room);
    }
    o->length += n;
}

/* One element: `indent`role name="..." at=x,y,w,h - the names here are
 * this file's own words (day and month names, digits), never outside
 * text, so they need no quoting. */
static void element(struct out *o, const char *indent, const char *role, const char *name,
                    struct gfx_rect r)
{
    char line[192];
    snprintf(line, sizeof line, "%s%s name=\"%s\" at=%d,%d,%d,%d\n", indent, role, name,
             (int)r.x, (int)r.y, (int)r.w, (int)r.h);
    add(o, line);
}

int login_face_elements(const struct login_face *f)
{
    if (!f->shown)
        return 0;
    return 3 + (f->calendar ? 2 : 0);   /* day, time, date; calendar, today */
}

size_t login_face_meaning(const struct login_face *f, const struct login_face_look *l,
                          const struct date_time *t, const char *indent, char *out,
                          size_t size)
{
    struct out o = { out, size, 0 };
    if (f->shown && time_valid(t)) {
        struct cal_date d = cal_date_make(t->year, t->month, t->day);
        char name[96];
        element(&o, indent, "text", cal_weekday_name(cal_weekday(d)), f->day);
        if (f->ampm_text[0] != '\0')
            snprintf(name, sizeof name, "%s %s", f->clock_text, f->ampm_text);
        else
            strlcpy(name, f->clock_text, sizeof name);
        element(&o, indent, "text", name, f->clock);
        element(&o, indent, "text", f->date_text, f->date);
        if (f->calendar) {
            snprintf(name, sizeof name, "%s, weeks from %s", f->month_text,
                     cal_weekday_name((int)week_start_of(l)));
            element(&o, indent, "calendar", name, f->cal);
            char deeper[16];
            snprintf(deeper, sizeof deeper, "%s  ", indent);
            snprintf(name, sizeof name, "%u %s %d, today", t->day, cal_month_name(t->month),
                     (int)t->year);
            /* Today's circle: its cell. */
            unsigned ws = week_start_of(l);
            int lead = (int)(cal_day_number(cal_date_make(t->year, t->month, 1)) -
                             cal_day_number(cal_grid_start_from(t->year, t->month, ws)));
            int cell = lead + t->day - 1;
            element(&o, deeper, "day", name,
                    gfx_rect_make(f->cal.x + (cell % 7) * f->cell_w,
                                  f->cal.y + f->title_h + f->head_h + (cell / 7) * f->cell_h,
                                  f->cell_w, f->cell_h));
        }
    }
    if (size > 0)
        out[o.length < size ? o.length : size - 1] = '\0';
    return o.length;
}

size_t login_curtain_meaning(const struct login_curtain *v, const struct login_face *f,
                             char *out, size_t size)
{
    struct out o = { out, size, 0 };
    int elements = 2 + (v->time_known ? login_face_elements(f) : 0);
    char line[160];
    snprintf(line, sizeof line, "kui-meaning 1 elements=%d width=%d height=%d scale=100%s\n",
             elements, (int)v->width, (int)v->height, v->look.high_contrast ? " contrast=high" : "");
    add(&o, line);
    element(&o, "", "group", "Locked", gfx_rect_make(0, 0, v->width, v->height));
    if (v->time_known) {
        char face[1024];
        size_t n = login_face_meaning(f, &v->look, &v->time, "  ", face, sizeof face);
        if (n < sizeof face)
            add(&o, face);
    }
    element(&o, "  ", "text", LOGIN_CURTAIN_HINT, login_curtain_hint(v->width, v->height));
    if (size > 0)
        out[o.length < size ? o.length : size - 1] = '\0';
    return o.length;
}
