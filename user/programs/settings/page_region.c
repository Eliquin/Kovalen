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
 * they were (Time & Language, this page's parent). The language and number formats are reserved names: Kovalen
 * speaks English only for now (system_prefs.h).
 */
#include "settingsapp.h"

enum { ID_WEEK_START = 1, ID_DATE_FORMAT, ID_TEMPERATURE };

/* Today in the format `f`, as the example under the choice. */
static void today_text(unsigned f, char *out, size_t size)
{
    static const char *const months[12] = {
        "January", "February", "March", "April", "May", "June", "July", "August",
        "September", "October", "November", "December" };
    static const char *const days[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    int64_t now = 0;
    struct date_time dt;
    if (app_headless() || unix_time(&now) != 0)
        now = 1797811200;               /* the clock is unknown (or a self-test's
                                         * picture): 21 December 2026 */
    time_from_unix(now, &dt);
    unsigned m = dt.month >= 1 && dt.month <= 12 ? dt.month : 1;
    system_date_text(out, size, f, days[dt.weekday % 7], dt.year, m, dt.day, months[m - 1],
                     true);
}

static void view(kui_ui *ui)
{
    struct system_prefs p;
    app_system_prefs(&p);

    part_heading(ui, "Dates");
    part_card_open(ui, "dates");
    static const char *const weeks[] = { "Monday", "Sunday", "Saturday" };
    int week = p.week_start == 7 ? 1 : p.week_start == 6 ? 2 : 0;
    part_choices(ui, "Week starts on", "The first column of every month", ID_WEEK_START, weeks,
                 3, week, true);
    part_line(ui);
    static const char *const formats[] = { "21 Dec 2026", "Dec 21, 2026", "2026-12-21" };
    char example[64];
    today_text(p.date_format, example, sizeof example);
    part_choices(ui, "Date format", example, ID_DATE_FORMAT, formats, 3, p.date_format, true);
    part_close(ui);

    part_heading(ui, "Measures");
    part_card_open(ui, "measures");
    static const char *const temperatures[] = { "Celsius", "Fahrenheit" };
    part_choices(ui, "Temperature", "System Monitor's sensors", ID_TEMPERATURE, temperatures, 2,
                 p.temperature, true);
    part_close(ui);
    part_note(ui, "The time zone and the 24-hour clock are on Time & Language.");
}

static void update(int id, int choice, const struct kui_msg *m)
{
    (void)m;
    struct system_prefs p;
    app_system_prefs(&p);
    struct system_prefs was = p;
    switch (id) {
    case ID_WEEK_START:
        if (choice >= 0 && choice < 3)
            p.week_start = system_week_start_days[choice];
        break;
    case ID_DATE_FORMAT:
        if (choice >= SYSTEM_DATE_DMY && choice <= SYSTEM_DATE_YMD)
            p.date_format = (uint8_t)choice;
        break;
    case ID_TEMPERATURE:
        if (choice >= SYSTEM_TEMP_CELSIUS && choice <= SYSTEM_TEMP_FAHRENHEIT)
            p.temperature = (uint8_t)choice;
        break;
    default:
        return;
    }
    if (memcmp(&p, &was, sizeof p) != 0)
        app_save_system(&p);
}

const struct page page_region = {
    .name = "Region",
    .key = "time/region",
    .aliases = "region",
    .keywords = "Week starts on|First day of the week=Week starts on|Monday=Week starts on|"
                "Sunday=Week starts on|Date format|Dates=Date format|Temperature|"
                "Celsius=Temperature|Fahrenheit=Temperature|Units=Temperature|Regional=Dates",
    .icon = ICON_REGION,
    .view = view,
    .update = update,
};
