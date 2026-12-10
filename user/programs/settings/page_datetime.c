/*
 * page_datetime.c - Date & Time: the clock, a calendar, the uptime.
 *
 * Kovalen reads the date from the computer's real-time clock chip
 * (src/drivers/rtc.c) when it starts, and counts on from there with its
 * timer; SYS_TIME gives that as Unix time. The chip keeps LOCAL time (as
 * Windows does on a computer that also starts Windows).
 *
 * CHANGING IT (root; abi/clock.h)
 *   "Set Date & Time..."  a sheet with the date (YYYY-MM-DD) and the time
 *                         (HH:MM or HH:MM:SS): CLOCK_OP_SET writes the
 *                         clock and the chip.
 *   "Change..." (zone)    a sheet that steps through the zones below:
 *                         CLOCK_OP_SET_ZONE moves the clock by the
 *                         difference and the kernel keeps the choice in
 *                         root's clock.conf. Fixed offsets: summer time is
 *                         not followed by itself.
 * Anyone else sees both buttons greyed out (the kernel says -EPERM too).
 *
 * The calendar starts its weeks on Monday (ISO 8601, as in most of the
 * world); model.c works out where the 1st falls. The arrows page through
 * the months; "Today" comes back.
 */
#include "settingsapp.h"
#include "desktop_prefs.h"

enum { ID_MONTH = 1, ID_TODAY, ID_SET_TIME, ID_SET_ZONE, ID_DATE_FIELD, ID_TIME_FIELD,
       ID_ZONE_STEP, ID_OK, ID_CANCEL, ID_FORMAT /* ... + FORMAT_COUNT - 1: last */ };

/* The clock format switches: [clock] and [calendar] keys of the desktop's
 * settings (desktop_prefs.h), each read by the desktop within 2 s. */
static const struct {
    const char *section, *key, *label, *detail;
    bool fallback;
} formats[] = {
    { "clock", "format_24h", "24-hour clock", "14:05 rather than 2:05 PM", true },
    { "clock", "show_seconds", "Show seconds", "In the panel's clock", false },
    { "clock", "show_date", "Show the date in the panel", "Mon 7 Dec before the time "
      "(the Pantheon panel)", true },
    { "calendar", "week_numbers", "Week numbers", "In the panel's calendar", true },
};
#define FORMAT_COUNT ((int)(sizeof formats / sizeof formats[0]))

static bool format_on(int i)
{
    return settings_get_bool(app.desktop, formats[i].section, formats[i].key,
                             formats[i].fallback);
}

/* The zones offered: fixed offsets, with places that use them. */
static const struct { int16_t minutes; const char *places; } zones[] = {
    { -720, "Baker Island" },          { -660, "Pago Pago, Niue" },
    { -600, "Honolulu, Tahiti" },      { -540, "Anchorage" },
    { -480, "Los Angeles, Vancouver" }, { -420, "Denver, Phoenix" },
    { -360, "Chicago, Mexico City" },  { -300, "New York, Toronto, Bogota" },
    { -240, "Halifax, Santiago" },     { -210, "St. John's" },
    { -180, "Sao Paulo, Buenos Aires" }, { -120, "South Georgia" },
    { -60,  "Azores, Cape Verde" },    { 0,    "London, Lisbon, Reykjavik" },
    { 60,   "Berlin, Paris, Rome, Lagos" }, { 120, "Athens, Kyiv, Cairo" },
    { 180,  "Moscow, Istanbul, Nairobi" }, { 210, "Tehran" },
    { 240,  "Dubai, Baku" },           { 270,  "Kabul" },
    { 300,  "Karachi, Tashkent" },     { 330,  "Delhi, Mumbai, Colombo" },
    { 345,  "Kathmandu" },             { 360,  "Dhaka, Almaty" },
    { 390,  "Yangon" },                { 420,  "Bangkok, Jakarta, Hanoi" },
    { 480,  "Beijing, Singapore, Perth" }, { 540, "Tokyo, Seoul" },
    { 570,  "Adelaide, Darwin" },      { 600,  "Sydney, Brisbane" },
    { 660,  "Noumea, Solomon Islands" }, { 720, "Auckland, Fiji" },
    { 780,  "Tonga, Samoa" },          { 840,  "Kiritimati" },
};
#define ZONE_COUNT ((int)(sizeof zones / sizeof zones[0]))

static struct clock_zone zone;          /* the kernel's (flags: chosen, aligned) */
static bool root;
static enum { SHEET_NONE, SHEET_TIME, SHEET_ZONE } sheet;
static char date_text[FIELD_MAX], time_text[FIELD_MAX];
static struct look_edit date_field = LOOK_EDIT_ON(date_text);
static struct look_edit time_field = LOOK_EDIT_ON(time_text);
static int zone_pick;                   /* index into zones[] in the sheet */
static char sheet_error[120];

static void format_offset(int minutes, char *out, size_t size)
{
    int a = minutes < 0 ? -minutes : minutes;
    snprintf(out, size, "UTC%c%02d:%02d", minutes < 0 ? '-' : '+', a / 60, a % 60);
}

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
    if (clock_zone(&zone) < 0)
        memset(&zone, 0, sizeof zone);
    zone.name[sizeof zone.name - 1] = '\0';
    int64_t seconds;
    have_time = unix_time(&seconds) == 0 && seconds > 0;
    if (have_time)
        time_from_unix(seconds, &now);
}

static void enter(void)
{
    struct account_entry me;
    root = identity(&me) == 0 && me.uid == 0;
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
        prefs_clock_text(clock, sizeof clock, now.hour, now.minute, now.second, format_on(0),
                         true);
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

    /* How the clocks show the time. */
    y = draw_heading(s, x, y, w, "Clock format");
    card = gfx_rect_make(x, y, w, FORMAT_COUNT * 56);
    draw_card(s, card);
    for (int i = 0; i < FORMAT_COUNT; i++) {
        struct gfx_rect row = gfx_rect_make(x, y + i * 56, w, 56);
        if (i > 0)
            draw_separator(s, x + CARD_PAD, row.y, w - 2 * CARD_PAD);
        draw_row(s, gfx_rect_make(row.x, row.y, row.w - 60, row.h), formats[i].label,
                 formats[i].detail, NULL);
        anchor_add(formats[i].label, row);
        ui_switch(s, x + w - CARD_PAD, row.y + 28, ID_FORMAT + i, format_on(i),
                  app.desktop != NULL);
    }
    y += card.h + GAP_AFTER_CARD;
    y = draw_note(s, x, y, w, "For the panel (or taskbar) and the lock screen; the desktop "
                  "uses a change within two seconds.") + GAP_SECTION;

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
    char zone_text[96], offset[16];
    format_offset(zone.offset_minutes, offset, sizeof offset);
    if (zone.flags & CLOCK_ZONE_CHOSEN)
        snprintf(zone_text, sizeof zone_text, "%s (%s)", offset, zone.name);
    else
        strlcpy(zone_text, "Not chosen: the clock chip's own time", sizeof zone_text);
    const char *labels[] = { "Kovalen has been running for", "Started", "Lined up with the chip" };
    const char *values[] = { up, started,
                             (zone.flags & CLOCK_ZONE_ALIGNED)
                                 ? "Yes: seconds tick with the clock chip"
                                 : "Not yet (it looks for the chip's next second)" };
    int rows = 3;
    card = gfx_rect_make(x, y, w, (rows + 2) * ROW_H);
    draw_card(s, card);
    for (int i = 0; i < rows; i++) {
        if (i > 0)
            draw_separator(s, x + 14, y + i * ROW_H, w - 28);
        draw_row(s, gfx_rect_make(x, y + i * ROW_H, w, ROW_H), labels[i], NULL, values[i]);
    }
    /* The two that can change: the time zone, and the date and time. */
    int32_t ry = y + rows * ROW_H;
    int32_t bw = button_width("Set Date & Time...") + 8;
    draw_separator(s, x + 14, ry, w - 28);
    draw_row(s, gfx_rect_make(x, ry, w - bw - 24, ROW_H), "Time zone", zone_text, NULL);
    anchor_add("Time zone", gfx_rect_make(x, ry, w, ROW_H));
    ui_button(s, gfx_rect_make(x + w - CARD_PAD - bw, ry + (ROW_H - LOOK_BUTTON_H) / 2, bw,
                               LOOK_BUTTON_H), ID_SET_ZONE, 0, "Change...", BUTTON_NORMAL,
              root && have_time);
    ry += ROW_H;
    draw_separator(s, x + 14, ry, w - 28);
    draw_row(s, gfx_rect_make(x, ry, w - bw - 24, ROW_H), "Date and time",
             "Sets the computer's clock chip too", NULL);
    anchor_add("Set Date & Time", gfx_rect_make(x, ry, w, ROW_H));
    ui_button(s, gfx_rect_make(x + w - CARD_PAD - bw, ry + (ROW_H - LOOK_BUTTON_H) / 2, bw,
                               LOOK_BUTTON_H), ID_SET_TIME, 0, "Set Date & Time...",
              BUTTON_NORMAL, root);
    y += card.h + 12;
    y = draw_note(s, x, y, w,
                  root ? "The clock chip keeps local time, as Windows expects on a computer "
                         "that also starts Windows: changing it here changes it there too. "
                         "Summer time is not followed by itself - choose the zone again (or "
                         "set the time) when it starts and ends."
                       : "Only root can change the date, the time or the time zone.");
    return y - area.y;
}

/* ---- the sheets ---- */

static void open_sheet(int kind)
{
    sheet_error[0] = '\0';
    if (kind == SHEET_TIME) {
        field_clear(&date_field);
        field_clear(&time_field);
        if (have_time) {
            char text[FIELD_MAX];
            snprintf(text, sizeof text, "%04d-%02u-%02u", (int)now.year, now.month, now.day);
            field_set(&date_field, text);
            snprintf(text, sizeof text, "%02u:%02u", now.hour, now.minute);
            field_set(&time_field, text);
        }
        sheet = SHEET_TIME;
        control_focus(ID_TIME_FIELD, 0);
    } else {
        zone_pick = 0;
        for (int i = 0; i < ZONE_COUNT; i++)
            if (zones[i].minutes == zone.offset_minutes)
                zone_pick = i;
        sheet = SHEET_ZONE;
    }
}

static bool sheet_open(void)
{
    return sheet != SHEET_NONE;
}

static void close_sheet(void)
{
    sheet = SHEET_NONE;
    app_redraw();
}

/* "2026-12-06" and "14:05" (or "14:05:30") -> Unix seconds. */
static bool parse_date_time(const char *date, const char *time, int64_t *out)
{
    int64_t y, mo, d, h, mi, se = 0;
    char part[8];
    if (strlen(date) != 10 || date[4] != '-' || date[7] != '-')
        return false;
    memcpy(part, date, 4); part[4] = '\0';
    if (!parse_int(part, &y)) return false;
    memcpy(part, date + 5, 2); part[2] = '\0';
    if (!parse_int(part, &mo)) return false;
    memcpy(part, date + 8, 2); part[2] = '\0';
    if (!parse_int(part, &d)) return false;
    size_t tl = strlen(time);
    if ((tl != 5 && tl != 8) || time[2] != ':' || (tl == 8 && time[5] != ':'))
        return false;
    memcpy(part, time, 2); part[2] = '\0';
    if (!parse_int(part, &h)) return false;
    memcpy(part, time + 3, 2); part[2] = '\0';
    if (!parse_int(part, &mi)) return false;
    if (tl == 8) {
        memcpy(part, time + 6, 2); part[2] = '\0';
        if (!parse_int(part, &se)) return false;
    }
    if (y < 2000 || y > 2099 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 ||
        mi < 0 || mi > 59 || se < 0 || se > 59)
        return false;
    struct date_time dt = { .year = (int32_t)y, .month = (uint8_t)mo, .day = (uint8_t)d,
                            .hour = (uint8_t)h, .minute = (uint8_t)mi, .second = (uint8_t)se };
    if (!time_is_valid(&dt))
        return false;
    *out = time_to_unix(&dt);
    return true;
}

static void say_error(int err)
{
    if (err == -EPERM)
        strlcpy(sheet_error, "Only root may change the clock.", sizeof sheet_error);
    else if (err == -EIO)
        strlcpy(sheet_error, "The computer's clock chip didn't take it.", sizeof sheet_error);
    else
        snprintf(sheet_error, sizeof sheet_error, "That didn't work: %s.", error_name(err));
}

static void submit(void)
{
    if (sheet == SHEET_TIME) {
        int64_t seconds;
        if (!parse_date_time(date_field.text, time_field.text, &seconds)) {
            strlcpy(sheet_error, "Write the date as 2026-12-31 (2000-2099) and the time as "
                    "14:05 or 14:05:30.", sizeof sheet_error);
            app_redraw();
            return;
        }
        int err = clock_set_seconds(seconds);
        if (err < 0) {
            say_error(err);
        } else {
            sheet = SHEET_NONE;
            app_toast(false, "The clock is set.");
        }
    } else if (sheet == SHEET_ZONE) {
        struct clock_zone z;
        memset(&z, 0, sizeof z);
        z.offset_minutes = zones[zone_pick].minutes;
        strlcpy(z.name, zones[zone_pick].places, sizeof z.name);
        int err = clock_set_zone(&z);
        if (err < 0) {
            say_error(err);
        } else {
            sheet = SHEET_NONE;
            char offset[16];
            format_offset(z.offset_minutes, offset, sizeof offset);
            app_toast(false, "Time zone: %s (%s).", offset, z.name);
        }
    }
    read_clock();
    app_redraw();
}

static void draw_sheet(struct gfx_surface *s, struct gfx_rect panel)
{
    int32_t extra = sheet_error[0] ? 44 : 0;
    if (sheet == SHEET_TIME) {
        struct gfx_rect box = draw_sheet_box(s, panel, 400, 272 + extra, "Set Date & Time");
        int32_t x = box.x + 22, w = box.w - 44, y = box.y + 54;
        gfx_draw_text(s, fonts.normal, x, y, "Date (year-month-day)", COLOR_TEXT_2);
        y += fonts.normal->line_height + 4;
        ui_field(s, gfx_rect_make(x, y, w, 32), ID_DATE_FIELD, &date_field, "2026-12-31", true);
        y += 44;
        gfx_draw_text(s, fonts.normal, x, y, "Time (24-hour)", COLOR_TEXT_2);
        y += fonts.normal->line_height + 4;
        ui_field(s, gfx_rect_make(x, y, w, 32), ID_TIME_FIELD, &time_field, "14:05", true);
        y += 48;
        if (sheet_error[0])
            y += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x, y, w, 40), sheet_error,
                                       GFX_ALIGN_LEFT, COLOR_DANGER) + 6;
        int32_t ok_w = button_width("Set") + 16, cancel_w = button_width("Cancel") + 8;
        ui_button(s, gfx_rect_make(x + w - ok_w, y, ok_w, 32), ID_OK, 0, "Set", BUTTON_PRIMARY,
                  true);
        ui_button(s, gfx_rect_make(x + w - ok_w - 10 - cancel_w, y, cancel_w, 32), ID_CANCEL, 0,
                  "Cancel", BUTTON_NORMAL, true);
    } else if (sheet == SHEET_ZONE) {
        struct gfx_rect box = draw_sheet_box(s, panel, 440, 236 + extra, "Time Zone");
        int32_t x = box.x + 22, w = box.w - 44, y = box.y + 58;
        char offset[16];
        format_offset(zones[zone_pick].minutes, offset, sizeof offset);
        struct gfx_rect prev = gfx_rect_make(x, y, 36, 36);
        struct gfx_rect next = gfx_rect_make(x + w - 36, y, 36, 36);
        ui_button(s, prev, ID_ZONE_STEP, 0, "<", BUTTON_NORMAL, zone_pick > 0);
        ui_button(s, next, ID_ZONE_STEP, 1, ">", BUTTON_NORMAL, zone_pick < ZONE_COUNT - 1);
        gfx_draw_text_in(s, fonts.medium, gfx_rect_make(x + 44, y - 2, w - 88, 22), offset,
                         GFX_ALIGN_CENTER, COLOR_TEXT);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x + 44, y + 22, w - 88, 18),
                         zones[zone_pick].places, GFX_ALIGN_CENTER, COLOR_TEXT_2);
        y += 56;
        y = draw_note(s, x - 2, y, w + 4, "The clock moves by the difference to the zone it "
                      "is in now. Left and Right keys step too.") + 8;
        if (sheet_error[0])
            y += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x, y, w, 40), sheet_error,
                                       GFX_ALIGN_LEFT, COLOR_DANGER) + 6;
        int32_t ok_w = button_width("Choose") + 8, cancel_w = button_width("Cancel") + 8;
        ui_button(s, gfx_rect_make(x + w - ok_w, y, ok_w, 32), ID_OK, 0, "Choose",
                  BUTTON_PRIMARY, true);
        ui_button(s, gfx_rect_make(x + w - ok_w - 10 - cancel_w, y, cancel_w, 32), ID_CANCEL, 0,
                  "Cancel", BUTTON_NORMAL, true);
    }
}

static bool key(const struct input_event *e)
{
    if (sheet == SHEET_NONE || e->action == KEY_ACTION_RELEASE)
        return false;
    if (sheet == SHEET_ZONE) {
        if (e->key == KEY_LEFT && zone_pick > 0)
            zone_pick--;
        else if (e->key == KEY_RIGHT && zone_pick < ZONE_COUNT - 1)
            zone_pick++;
        else if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER)
            submit();
        else
            return false;
        app_redraw();
        return true;
    }
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
        if (controls.focus_id == ID_DATE_FIELD) {
            control_focus(ID_TIME_FIELD, 0);
            return true;
        }
        if (controls.focus_id == ID_TIME_FIELD) {
            submit();
            return true;
        }
        return false;
    }
    if (controls.focus_id == ID_DATE_FIELD)
        return field_key(&date_field, e);
    if (controls.focus_id == ID_TIME_FIELD)
        return field_key(&time_field, e);
    return false;
}

static void activate(int id, int value)
{
    if (id >= ID_FORMAT && id < ID_FORMAT + FORMAT_COUNT) {
        int i = id - ID_FORMAT;
        settings_set_bool(app.desktop, formats[i].section, formats[i].key, !format_on(i));
        app_save_desktop();
        app_redraw();
        return;
    }
    switch (id) {
    case ID_SET_TIME:  open_sheet(SHEET_TIME); app_redraw(); return;
    case ID_SET_ZONE:  open_sheet(SHEET_ZONE); app_redraw(); return;
    case ID_OK:        submit(); return;
    case ID_CANCEL:    sheet = SHEET_NONE; app_redraw(); return;
    case ID_ZONE_STEP:
        if (value == 0 && zone_pick > 0)
            zone_pick--;
        else if (value == 1 && zone_pick < ZONE_COUNT - 1)
            zone_pick++;
        app_redraw();
        return;
    default:
        break;
    }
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
                "Started|Set Date & Time|Change the time=Set Date & Time|"
                "Set the clock=Set Date & Time|Timezone=Time zone|UTC=Time zone|"
                "Lined up with the chip|Clock format|24-hour clock|12-hour=24-hour clock|"
                "AM/PM=24-hour clock|Show seconds|Seconds=Show seconds|"
                "Show the date in the panel|Week numbers",
    .icon = ICON_DATETIME,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .tick = tick,
    .key_press = key,
    .sheet_open = sheet_open,
    .draw_sheet = draw_sheet,
    .close_sheet = close_sheet,
};
