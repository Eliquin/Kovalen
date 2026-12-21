/*
 * page_region.c - Region: how dates and temperatures read (K481).
 *
 * Three system-wide choices of the "system" domain (system_prefs.h,
 * res/defaults/system.conf):
 *   Week starts on    Monday, Sunday or Saturday: the first column of
 *                     every month (the Calendar app, the desktop's
 *                     calendar)
 *   Date format       "Mon 21 December 2026", "Mon, December 21, 2026" or
 *                     "2026-12-21" (system_date_text)
 *   Temperature       Celsius or Fahrenheit (System Monitor)
 * The time zone and the clock's 24-hour choice stay on Date & Time, where
 * they were. The language and number formats are reserved names: Kovalen
 * speaks English only for now (system_prefs.h).
 */
#include "settingsapp.h"

enum { ID_WEEK_START = 1, ID_DATE_FORMAT, ID_TEMPERATURE };

static void enter(void)
{
}

/* Today in the format `f`, as the example under the choice. */
static void today_text(unsigned f, char *out, size_t size)
{
    static const char *const months[12] = {
        "January", "February", "March", "April", "May", "June", "July", "August",
        "September", "October", "November", "December" };
    static const char *const days[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    int64_t now = 0;
    struct date_time dt;
    if (unix_time(&now) != 0)
        now = 1797811200;               /* the clock is unknown: 21 December 2026 */
    time_from_unix(now, &dt);
    unsigned m = dt.month >= 1 && dt.month <= 12 ? dt.month : 1;
    system_date_text(out, size, f, days[dt.weekday % 7], dt.year, m, dt.day, months[m - 1],
                     true);
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    struct system_prefs p;
    app_system_prefs(&p);

    y = draw_heading(s, x, y, w, "Dates");
    struct gfx_rect card = gfx_rect_make(x, y, w, 2 * ROW_H + 8);
    draw_card(s, card);
    static const char *const weeks[] = { "Monday", "Sunday", "Saturday" };
    int week = p.week_start == 7 ? 1 : p.week_start == 6 ? 2 : 0;
    struct gfx_rect row = gfx_rect_make(x, y + 4, w, ROW_H);
    draw_row(s, gfx_rect_make(row.x, row.y, w - 280, row.h), "Week starts on",
             "The first column of every month", NULL);
    ui_segmented(s, x + w - CARD_PAD, row.y + row.h / 2, ID_WEEK_START, weeks, 3, week, true);
    row.y += ROW_H;
    draw_separator(s, x + 16, row.y, w - 32);
    static const char *const formats[] = { "21 Dec 2026", "Dec 21, 2026", "2026-12-21" };
    char example[64];
    today_text(p.date_format, example, sizeof example);
    draw_row(s, gfx_rect_make(row.x, row.y, w - 340, row.h), "Date format", example, NULL);
    ui_segmented(s, x + w - CARD_PAD, row.y + row.h / 2, ID_DATE_FORMAT, formats, 3,
                 p.date_format, true);
    y += card.h + 12;

    y = draw_heading(s, x, y, w, "Measures");
    card = gfx_rect_make(x, y, w, ROW_H + 8);
    draw_card(s, card);
    static const char *const temperatures[] = { "Celsius", "Fahrenheit" };
    row = gfx_rect_make(x, y + 4, w, ROW_H);
    draw_row(s, gfx_rect_make(row.x, row.y, w - 240, row.h), "Temperature",
             "System Monitor's sensors", NULL);
    ui_segmented(s, x + w - CARD_PAD, row.y + row.h / 2, ID_TEMPERATURE, temperatures, 2,
                 p.temperature, true);
    y += card.h + 12;
    y = draw_note(s, x, y, w,
                  "The time zone and the 24-hour clock are on Date & Time.");
    return y - area.y;
}

static void activate(int id, int value)
{
    struct system_prefs p;
    app_system_prefs(&p);
    struct system_prefs was = p;
    switch (id) {
    case ID_WEEK_START:
        if (value >= 0 && value < 3)
            p.week_start = system_week_start_days[value];
        break;
    case ID_DATE_FORMAT:
        if (value >= SYSTEM_DATE_DMY && value <= SYSTEM_DATE_YMD)
            p.date_format = (uint8_t)value;
        break;
    case ID_TEMPERATURE:
        if (value >= SYSTEM_TEMP_CELSIUS && value <= SYSTEM_TEMP_FAHRENHEIT)
            p.temperature = (uint8_t)value;
        break;
    default:
        return;
    }
    if (memcmp(&p, &was, sizeof p) != 0)
        app_save_system(&p);
    app_redraw();
}

const struct page page_region = {
    .name = "Region",
    .key = "region",
    .keywords = "Week starts on|First day of the week=Week starts on|Monday=Week starts on|"
                "Sunday=Week starts on|Date format|Dates=Date format|Temperature|"
                "Celsius=Temperature|Fahrenheit=Temperature|Units=Temperature|Regional",
    .icon = ICON_REGION,
    .enter = enter,
    .draw = draw,
    .activate = activate,
};
