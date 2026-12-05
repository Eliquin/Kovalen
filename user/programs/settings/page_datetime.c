/*
 * page_datetime.c - Date & Time: the clock, a calendar, the uptime.
 *
 * Kovalen reads the date once, from the computer's real-time clock chip
 * (src/drivers/rtc.c), when it starts, and counts on from there with its
 * timer; SYS_TIME gives that as Unix time. There are no time zones: the
 * time is whatever the clock chip says (in VMware, your computer's local
 * time). And there is no way to SET the clock - no driver writes the
 * chip - so this page shows the time, live, and says where to change it.
 *
 * The calendar starts its weeks on Monday (ISO 8601, as in most of the
 * world); model.c works out where the 1st falls. The arrows page through
 * the months; "Today" comes back.
 */
#include "settingsapp.h"

enum { ID_MONTH = 1, ID_TODAY };

static const char *const month_names[] = {
    "January", "February", "March", "April", "May", "June", "July", "August", "September",
    "October", "November", "December",
};
static const char *const day_names[] = {
    "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday",
};

static bool have_time;
static struct date_time now;
static int32_t shown_year;              /* the calendar's month */
static int shown_month;

static void read_clock(void)
{
    int64_t seconds;
    have_time = unix_time(&seconds) == 0 && seconds > 0;
    if (have_time)
        time_from_unix(seconds, &now);
}

static void enter(void)
{
    read_clock();
    if (have_time) {
        shown_year = now.year;
        shown_month = now.month;
    } else {
        shown_year = 2026;
        shown_month = 1;
    }
}

static bool tick(void)
{
    read_clock();
    return true;
}

/* A clock face with hands, like the one in macOS's Date & Time. */
static void draw_clock_face(struct gfx_surface *s, float cx, float cy, float r)
{
    gfx_fill_circle(s, cx, cy, r, gfx_rgb(0x1E, 0x1E, 0x1E));
    gfx_draw_circle(s, cx, cy, r, 1.5f, gfx_rgba(0x90, 0x90, 0x90, 0x80));
    const float pi = 3.14159265f;
    for (int i = 0; i < 60; i++) {
        float a = (float)i * pi / 30.0f;
        float inner = i % 5 == 0 ? r - 9.0f : r - 5.0f;
        float sx = gfx_sin(a), cs = gfx_cos(a);
        gfx_draw_line_smooth(s, cx + sx * inner, cy - cs * inner, cx + sx * (r - 3.0f),
                             cy - cs * (r - 3.0f), i % 5 == 0 ? 2.0f : 1.0f,
                             i % 5 == 0 ? COLOR_TEXT : gfx_rgba(0xFF, 0xFF, 0xFF, 0x60));
    }
    if (!have_time)
        return;
    float sec = (float)now.second, min = (float)now.minute + sec / 60.0f;
    float hour = (float)(now.hour % 12) + min / 60.0f;
    float ah = hour * pi / 6.0f, am = min * pi / 30.0f, as = sec * pi / 30.0f;
    gfx_draw_line_smooth(s, cx, cy, cx + gfx_sin(ah) * r * 0.5f, cy - gfx_cos(ah) * r * 0.5f,
                         3.5f, COLOR_TEXT);
    gfx_draw_line_smooth(s, cx, cy, cx + gfx_sin(am) * r * 0.75f, cy - gfx_cos(am) * r * 0.75f,
                         2.5f, COLOR_TEXT);
    gfx_draw_line_smooth(s, cx - gfx_sin(as) * 8.0f, cy + gfx_cos(as) * 8.0f,
                         cx + gfx_sin(as) * r * 0.82f, cy - gfx_cos(as) * r * 0.82f, 1.2f,
                         gfx_rgb(0xF0, 0x8A, 0x3C));
    gfx_fill_circle(s, cx, cy, 3.5f, gfx_rgb(0xF0, 0x8A, 0x3C));
}

static int32_t draw_calendar(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    int rows = calendar_rows(shown_year, shown_month);
    int32_t cell_h = 32;
    int32_t h = 56 + 24 + rows * cell_h + 12;
    draw_card(s, gfx_rect_make(x, y, w, h));
    anchor_add("Calendar", gfx_rect_make(x, y, w, h));

    /* "December 2026"   [<] [Today] [>] */
    char title[40];
    snprintf(title, sizeof title, "%s %d", month_names[shown_month - 1], (int)shown_year);
    gfx_draw_text(s, fonts.medium, x + 18, y + 18, title, COLOR_TEXT);
    int32_t right = x + w - 14;
    struct gfx_rect next = gfx_rect_make(right - 32, y + 14, 32, 30);
    int32_t today_w = button_width("Today");
    struct gfx_rect today = gfx_rect_make(next.x - 6 - today_w, y + 14, today_w, 30);
    struct gfx_rect prev = gfx_rect_make(today.x - 6 - 32, y + 14, 32, 30);
    ui_button(s, prev, ID_MONTH, 0, "", BUTTON_NORMAL, true);
    ui_button(s, today, ID_TODAY, 0, "Today", BUTTON_NORMAL,
              have_time && (shown_year != now.year || shown_month != now.month));
    ui_button(s, next, ID_MONTH, 1, "", BUTTON_NORMAL, true);
    float py = (float)prev.y + 15.0f;
    gfx_draw_line_smooth(s, (float)prev.x + 18.0f, py - 5.0f, (float)prev.x + 13.0f, py, 1.6f,
                         COLOR_TEXT);
    gfx_draw_line_smooth(s, (float)prev.x + 13.0f, py, (float)prev.x + 18.0f, py + 5.0f, 1.6f,
                         COLOR_TEXT);
    gfx_draw_line_smooth(s, (float)next.x + 14.0f, py - 5.0f, (float)next.x + 19.0f, py, 1.6f,
                         COLOR_TEXT);
    gfx_draw_line_smooth(s, (float)next.x + 19.0f, py, (float)next.x + 14.0f, py + 5.0f, 1.6f,
                         COLOR_TEXT);

    /* The grid: Mo Tu We Th Fr Sa Su. */
    static const char *const heads[] = { "Mo", "Tu", "We", "Th", "Fr", "Sa", "Su" };
    int32_t gx = x + 14, gw = w - 28;
    int32_t col_w = gw / 7;
    int32_t gy = y + 56;
    for (int c = 0; c < 7; c++)
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(gx + c * col_w, gy, col_w, 18), heads[c],
                         GFX_ALIGN_CENTER, c >= 5 ? COLOR_TEXT_3 : COLOR_TEXT_2);
    gy += 24;
    int first = calendar_first_weekday(shown_year, shown_month);
    int days = time_days_in_month(shown_year, (uint8_t)shown_month);
    for (int d = 1; d <= days; d++) {
        int cell = first - 1 + d - 1;
        int c = cell % 7, r = cell / 7;
        struct gfx_rect box = gfx_rect_make(gx + c * col_w, gy + r * cell_h, col_w, cell_h);
        bool is_today = have_time && now.year == shown_year && now.month == shown_month &&
                        now.day == d;
        char number[4];
        snprintf(number, sizeof number, "%d", d);
        if (is_today)
            gfx_fill_circle(s, (float)box.x + (float)box.w / 2.0f,
                            (float)box.y + (float)box.h / 2.0f, 14.0f, COLOR_ACCENT);
        gfx_draw_text_in(s, is_today ? fonts.bold : fonts.normal, box, number, GFX_ALIGN_CENTER,
                         is_today || c < 5 ? COLOR_TEXT : COLOR_TEXT_2);
    }
    return y + h;
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;

    /* The time, big, with a clock face. */
    struct gfx_rect card = gfx_rect_make(x, y, w, 150);
    draw_card(s, card);
    draw_clock_face(s, (float)(x + 82), (float)(y + 75), 58.0f);
    int32_t tx = x + 164, tw = w - 180;
    if (have_time) {
        char clock[16], date[64];
        snprintf(clock, sizeof clock, "%02u:%02u:%02u", now.hour, now.minute, now.second);
        snprintf(date, sizeof date, "%s %u %s %d", day_names[now.weekday % 7], now.day,
                 month_names[now.month - 1], (int)now.year);
        gfx_draw_text_fit(s, fonts.large, tx, y + 36, clock, tw, COLOR_TEXT);
        gfx_draw_text_fit(s, fonts.medium, tx, y + 36 + fonts.large->line_height + 4, date, tw,
                          COLOR_TEXT_2);
    } else {
        gfx_draw_text_fit(s, fonts.medium, tx, y + 50, "The time is not known", tw, COLOR_TEXT);
        gfx_draw_text_fit(s, fonts.normal, tx, y + 76,
                          "The real-time clock could not be read at start-up.", tw,
                          COLOR_TEXT_2);
    }
    y += card.h + 20;

    y = draw_calendar(s, x, y, w) + 20;

    /* Where the time comes from. */
    y = draw_heading(s, x, y, w, "Clock");
    char up[64], started[48];
    uint64_t ms = uptime_ms();
    format_duration(ms, up, sizeof up);
    int64_t seconds;
    if (unix_time(&seconds) == 0 && seconds > 0) {
        struct date_time at;
        time_from_unix(seconds - (int64_t)(ms / 1000), &at);
        snprintf(started, sizeof started, "%u %s %d, %02u:%02u", at.day,
                 month_names[at.month - 1], (int)at.year, at.hour, at.minute);
    } else {
        strlcpy(started, "unknown", sizeof started);
    }
    const char *labels[] = { "Kovalen has been running for", "Started", "Time zone" };
    const char *values[] = { up, started, "None: the clock's own time" };
    int rows = 3;
    card = gfx_rect_make(x, y, w, rows * ROW_H);
    draw_card(s, card);
    for (int i = 0; i < rows; i++) {
        if (i > 0)
            draw_separator(s, x + 14, y + i * ROW_H, w - 28);
        draw_row(s, gfx_rect_make(x, y + i * ROW_H, w, ROW_H), labels[i], NULL, values[i]);
    }
    y += card.h + 12;
    y = draw_note(s, x, y, w,
                  "Kovalen reads the date from the computer's clock chip when it starts and "
                  "counts on from there. It can't set the clock: to change the date or time, "
                  "change your computer's clock (VMware gives it to the virtual machine) or "
                  "the time in the firmware (BIOS) set-up, then restart.");
    return y - area.y;
}

static void activate(int id, int value)
{
    if (id == ID_MONTH)
        month_step(&shown_year, &shown_month, value == 0 ? -1 : 1);
    else if (id == ID_TODAY && have_time) {
        shown_year = now.year;
        shown_month = now.month;
    }
    app_redraw();
}

const struct page page_datetime = {
    .name = "Date & Time",
    .key = "datetime",
    .keywords = "Clock|Time=Clock|Calendar|Month=Calendar|Time zone|"
                "Uptime=Kovalen has been running for|Running for=Kovalen has been running for|"
                "Started",
    .icon = ICON_DATETIME,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .tick = tick,
};
