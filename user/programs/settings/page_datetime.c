/*
 * page_datetime.c - Time & Language: the clock, a calendar, the clock
 * formats, the time zone and the uptime (Region is its sub-page).
 *
 * Kovalen reads the date from the computer's real-time clock chip
 * (src/drivers/rtc.c) when it starts, and counts on from there with its
 * timer; SYS_TIME gives that as Unix time. The chip keeps LOCAL time (as
 * Windows does on a computer that also starts Windows).
 *
 * CHANGING IT (root; abi/clock.h)
 *   "Set Date & Time"     a dialog with a calendar for the date and a time
 *                         box (hours and minutes; the seconds start at 0):
 *                         CLOCK_OP_SET writes the clock and the chip. No
 *                         text to parse, so no date can be mistyped.
 *   "Change..." (zone)    a dialog listing the zones below:
 *                         CLOCK_OP_SET_ZONE moves the clock by the
 *                         difference and the kernel keeps the choice in
 *                         root's clock.conf. Fixed offsets: summer time is
 *                         not followed by itself.
 * Anyone else sees both buttons greyed out (the kernel says -EPERM too).
 *
 * The calendar is kui's (kui_calendar: the one the taskbar shows); its
 * arrows page through the months, "Today" comes back.
 */
#include "settingsapp.h"
#include "desktop_prefs.h"

enum { ID_MONTH = 1, ID_TODAY, ID_DAY, ID_SET_TIME, ID_SET_ZONE, ID_OK, ID_CANCEL,
       ID_ZONE_PICK, ID_PICK_DAY, ID_MONTH_PICK, ID_PICK_TIME,
       ID_FORMAT /* ... + FORMAT_COUNT - 1: one per clock format switch */ };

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

/* A clock face with hands, drawn at the element's size (a painter: kui
 * repaints it when its version - the second shown - changes). */
static void paint_clock(void *user, struct gfx_surface *s, struct gfx_rect box,
                        const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    (void)scale;
    uint32_t text = kui_theme_color(theme, KUI_C_TEXT);
    uint32_t accent = kui_theme_color(theme, KUI_C_ACCENT);
    float r = (float)(box.w < box.h ? box.w : box.h) / 2.0f - 2.0f;
    float cx = (float)box.x + (float)box.w / 2.0f, cy = (float)box.y + (float)box.h / 2.0f;
    gfx_fill_circle(s, cx, cy, r, kui_theme_color(theme, KUI_C_SIDEBAR));
    gfx_draw_circle(s, cx, cy, r, 1.5f, kui_theme_color(theme, KUI_C_CARD_BORDER));
    const float pi = 3.14159265f;
    for (int i = 0; i < 60; i++) {
        float a = (float)i * pi / 30.0f;
        float inner = i % 5 == 0 ? r - r * 0.15f : r - r * 0.08f;
        float sx = gfx_sin(a), cs = gfx_cos(a);
        gfx_draw_line_smooth(s, cx + sx * inner, cy - cs * inner, cx + sx * (r - 3.0f),
                             cy - cs * (r - 3.0f), i % 5 == 0 ? 2.0f : 1.0f,
                             i % 5 == 0 ? text : (text & 0x00FFFFFFu) | 0x60000000u);
    }
    if (!have_time)
        return;
    float sec = (float)now.second, min = (float)now.minute + sec / 60.0f;
    float hour = (float)(now.hour % 12) + min / 60.0f;
    float ah = hour * pi / 6.0f, am = min * pi / 30.0f, as = sec * pi / 30.0f;
    gfx_draw_line_smooth(s, cx, cy, cx + gfx_sin(ah) * r * 0.5f, cy - gfx_cos(ah) * r * 0.5f,
                         3.5f, text);
    gfx_draw_line_smooth(s, cx, cy, cx + gfx_sin(am) * r * 0.75f, cy - gfx_cos(am) * r * 0.75f,
                         2.5f, text);
    gfx_draw_line_smooth(s, cx - gfx_sin(as) * 8.0f, cy + gfx_cos(as) * 8.0f,
                         cx + gfx_sin(as) * r * 0.82f, cy - gfx_cos(as) * r * 0.82f, 1.2f,
                         accent);
    gfx_fill_circle(s, cx, cy, 3.5f, accent);
}

static struct kui_painter clock_painter = { .paint = paint_clock };

static int32_t date_value(int32_t year, int month, int day)
{
    return year * 10000 + month * 100 + day;
}

/* ---- the dialogs ---- */

static int32_t pick_date;               /* the Set Date & Time dialog's date */
static int32_t pick_minutes;            /* ... and time, minutes after 0:00  */
static int32_t pick_year, pick_month;   /* its calendar's month              */

static void open_sheet(int kind)
{
    sheet_error[0] = '\0';
    if (kind == SHEET_TIME) {
        if (have_time) {
            pick_year = now.year;
            pick_month = now.month;
            pick_date = date_value(now.year, now.month, now.day);
            pick_minutes = now.hour * 60 + now.minute;
        } else {
            pick_year = 2026;
            pick_month = 1;
            pick_date = date_value(2026, 1, 1);
            pick_minutes = 12 * 60;
        }
        sheet = SHEET_TIME;
    } else {
        zone_pick = 0;
        for (int i = 0; i < ZONE_COUNT; i++)
            if (zones[i].minutes == zone.offset_minutes)
                zone_pick = i;
        sheet = SHEET_ZONE;
    }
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
        struct date_time dt = {
            .year = pick_date / 10000, .month = (uint8_t)(pick_date / 100 % 100),
            .day = (uint8_t)(pick_date % 100), .hour = (uint8_t)(pick_minutes / 60 % 24),
            .minute = (uint8_t)(pick_minutes % 60), .second = 0 };
        if (dt.year < 2000 || dt.year > 2099 || !time_is_valid(&dt)) {
            strlcpy(sheet_error, "Choose a date between 2000 and 2099.", sizeof sheet_error);
            return;
        }
        int err = clock_set_seconds(time_to_unix(&dt));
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
}

static void dialog_buttons(kui_ui *ui, const char *ok)
{
    if (sheet_error[0] != '\0')
        part_status(ui, sheet_error, DOT_DANGER);
    kui_row(ui, .key = kui_key("buttons"), .width = KUI_GROW, .gap = 8, .align_x = KUI_END) {
        kui_button(ui, "Cancel", .key = kui_key("cancel"), .msg = PM(ID_CANCEL));
        kui_button(ui, ok, .key = kui_key("ok"), .msg = PM(ID_OK),
                   .variant = KUI_BUTTON_PRIMARY);
    }
}

static void view_sheet(kui_ui *ui)
{
    if (sheet == SHEET_TIME) {
        kui_dialog_open(ui, KUI_P(.key = kui_key("set-time"), .msg = PM(ID_CANCEL),
                                  .width = KUI_FIXED(380), .gap = 12), "Set Date & Time");
        struct kui_month month = { .size = sizeof month, .year = pick_year,
                                   .month = pick_month, .chosen = pick_date,
                                   .today = have_time ? date_value(now.year, now.month, now.day)
                                                      : 0 };
        kui_calendar(ui, kui_key("calendar"), &month, PM(ID_PICK_DAY), PM(ID_MONTH_PICK));
        kui_row(ui, .key = kui_key("time-row"), .width = KUI_GROW, .gap = 10,
                .align_y = KUI_CENTER) {
            kui_text(ui, "Time", .width = KUI_GROW);
            kui_time_picker(ui, .key = kui_key("time"), .name = "Time", .value = pick_minutes,
                            .min = 0, .max = 24 * 60 - 1, .step = 1, .msg = PM(ID_PICK_TIME));
        }
        dialog_buttons(ui, "Set");
        kui_close(ui);
    } else if (sheet == SHEET_ZONE) {
        kui_dialog_open(ui, KUI_P(.key = kui_key("set-zone"), .msg = PM(ID_CANCEL),
                                  .width = KUI_FIXED(420), .gap = 12), "Time Zone");
        struct kui_range in;
        kui_list(ui, in, .key = kui_key("zones"), .width = KUI_GROW, .height = KUI_FIXED(300),
                 .count = ZONE_COUNT, .value = zone_pick, .msg = PM(ID_ZONE_PICK),
                 .item_height = 44, .name = "Time zones") {
            for (uint32_t i = in.first; i < in.first + in.count && i < (uint32_t)ZONE_COUNT;
                 i++) {
                char offset[16];
                format_offset(zones[i].minutes, offset, sizeof offset);
                kui_item(ui, .value = (int32_t)i, KUI_KEY_N("zone", i),
                         .checked = (int)i == zone_pick, .name = zones[i].places) {
                    kui_column(ui, .width = KUI_GROW, .gap = 1, .pad = { .left = 8 }) {
                        kui_text(ui, offset);
                        kui_text(ui, zones[i].places, .font = KUI_FONT(KUI_F_CAPTION),
                                 .color = KUI_TOKEN(KUI_C_TEXT_3));
                    }
                }
            }
        }
        kui_text(ui, "The clock moves by the difference to the zone it is in now. Summer "
                     "time is not followed by itself.", .key = kui_key("note"),
                 .flags = KUI_WRAP, .width = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
                 .color = KUI_TOKEN(KUI_C_TEXT_3));
        dialog_buttons(ui, "Choose");
        kui_close(ui);
    }
}

/* ---- the page ---- */

static void view(kui_ui *ui)
{
    /* The time, big, with a clock face. */
    clock_painter.version = have_time ? (uint64_t)now.hour * 3600 + now.minute * 60u +
                                        now.second + 1 : 0;
    kui_row(ui, .key = kui_key("now"), .width = KUI_GROW, .gap = 24, .align_y = KUI_CENTER,
            .background = KUI_TOKEN(KUI_C_CARD), .border = KUI_TOKEN(KUI_C_CARD_BORDER),
            .radius = 8, .pad = { .left = 20, .right = 20, .top = 16, .bottom = 16 },
            .name = "Clock") {
        kui_custom(ui, .painter = &clock_painter, .width = KUI_FIXED(116),
                   .height = KUI_FIXED(116), .name = "Clock face");
        kui_column(ui, .width = KUI_GROW, .gap = 4) {
            if (have_time) {
                char clock[16], date[64];
                prefs_clock_text(clock, sizeof clock, now.hour, now.minute, now.second,
                                 format_on(0), true);
                snprintf(date, sizeof date, "%s %u %s %d", day_names[now.weekday % 7],
                         now.day, month_names[(now.month - 1) % 12], (int)now.year);
                kui_text(ui, clock, .font = KUI_FONT(KUI_F_DISPLAY));
                kui_text(ui, date, .font = KUI_FONT(KUI_F_SUBTITLE),
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
            } else {
                kui_text(ui, "The time is not known", .font = KUI_FONT(KUI_F_SUBTITLE));
                kui_text(ui, "The real-time clock could not be read at start-up.",
                         .flags = KUI_WRAP, .width = KUI_GROW,
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
        }
    }

    /* The calendar: the month, today marked; < > page through months. */
    part_heading(ui, "Calendar");
    part_card_open(ui, "calendar");
    kui_row(ui, .key = kui_key("month"), .width = KUI_GROW, .gap = 12, .align_x = KUI_CENTER,
            .pad = { .left = 12, .right = 12, .top = 10, .bottom = 10 }) {
        struct kui_month month = { .size = sizeof month, .year = shown_year,
                                   .month = shown_month,
                                   .today = have_time ? date_value(now.year, now.month, now.day)
                                                      : 0 };
        kui_calendar(ui, kui_key("grid"), &month, PM(ID_DAY), PM(ID_MONTH));
    }
    part_line(ui);
    part_action(ui, "Today", NULL, "Today", ID_TODAY, 0, PART_NORMAL,
                have_time && (shown_year != now.year || shown_month != now.month));
    part_close(ui);

    /* How the clocks show the time. */
    part_heading(ui, "Clock format");
    part_card_open(ui, "format");
    for (int i = 0; i < FORMAT_COUNT; i++) {
        if (i > 0)
            part_line(ui);
        part_switch(ui, formats[i].label, formats[i].detail, ID_FORMAT + i, format_on(i),
                    app.desktop != NULL);
    }
    part_close(ui);
    part_note(ui, "For the panel (or taskbar) and the lock screen; the desktop uses a change "
                  "within two seconds.");

    /* Where the time comes from, and the two that can change. */
    part_heading(ui, "Clock");
    char up[64], started[48];
    uint64_t ms = uptime_ms();
    format_duration(ms, up, sizeof up);
    int64_t seconds;
    if (unix_time(&seconds) == 0 && seconds > 0) {
        struct date_time at;
        time_from_unix(seconds - (int64_t)(ms / 1000), &at);
        snprintf(started, sizeof started, "%u %s %d, %02u:%02u", at.day,
                 month_names[(at.month - 1) % 12], (int)at.year, at.hour, at.minute);
    } else {
        strlcpy(started, "Unknown", sizeof started);
    }
    char zone_text[96], offset[16];
    format_offset(zone.offset_minutes, offset, sizeof offset);
    if (zone.flags & CLOCK_ZONE_CHOSEN)
        snprintf(zone_text, sizeof zone_text, "%s (%s)", offset, zone.name);
    else
        strlcpy(zone_text, "Not chosen: the clock chip's own time", sizeof zone_text);
    part_card_open(ui, "clock");
    part_action(ui, "Time zone", zone_text, "Change...", ID_SET_ZONE, 0, PART_NORMAL,
                root && have_time);
    part_line(ui);
    part_action(ui, "Set Date & Time", "Sets the computer's clock chip too", "Set...",
                ID_SET_TIME, 0, PART_NORMAL, root);
    part_line(ui);
    part_value(ui, "Kovalen has been running for", NULL, up);
    part_line(ui);
    part_value(ui, "Started", NULL, started);
    part_line(ui);
    part_value(ui, "Lined up with the chip", NULL,
               (zone.flags & CLOCK_ZONE_ALIGNED) ? "Yes: seconds tick with the clock chip"
                                                 : "Not yet (it looks for the chip's next "
                                                   "second)");
    part_close(ui);
    part_note(ui, root ? "The clock chip keeps local time, as Windows expects on a computer "
                         "that also starts Windows: changing it here changes it there too. "
                         "Summer time is not followed by itself: choose the zone again (or "
                         "set the time) when it starts and ends."
                       : "Only root can change the date, the time or the time zone.");

    view_sheet(ui);
}

static void month_move(int32_t *year, int *month, int64_t value)
{
    month_step(year, month, value < 0 ? -1 : 1);
}

static void update(int id, int choice, const struct kui_msg *m)
{
    (void)choice;
    if (id >= ID_FORMAT && id < ID_FORMAT + FORMAT_COUNT) {
        int i = id - ID_FORMAT;
        if (app.desktop != NULL && (m->value != 0) != format_on(i)) {
            settings_set_bool(app.desktop, formats[i].section, formats[i].key, m->value != 0);
            app_save_desktop();
        }
        return;
    }
    switch (id) {
    case ID_SET_TIME:  open_sheet(SHEET_TIME); return;
    case ID_SET_ZONE:  open_sheet(SHEET_ZONE); return;
    case ID_OK:        submit(); return;
    case ID_CANCEL:    sheet = SHEET_NONE; return;
    case ID_ZONE_PICK:
        if (m->value >= 0 && m->value < ZONE_COUNT)
            zone_pick = (int)m->value;
        if (m->what == KUI_WHAT_ACTIVATE)
            submit();
        return;
    case ID_PICK_DAY:
        pick_date = (int32_t)m->value;
        pick_year = pick_date / 10000;
        pick_month = pick_date / 100 % 100;
        return;
    case ID_MONTH_PICK:
        month_move(&pick_year, &pick_month, m->value);
        return;
    case ID_PICK_TIME:
        if (m->value >= 0 && m->value < 24 * 60)
            pick_minutes = (int32_t)m->value;
        return;
    case ID_MONTH:
        month_move(&shown_year, &shown_month, m->value);
        return;
    case ID_DAY:
        /* a day of the page's calendar: show its month */
        shown_year = (int32_t)(m->value / 10000);
        shown_month = (int)(m->value / 100 % 100);
        return;
    case ID_TODAY:
        if (have_time) {
            shown_year = now.year;
            shown_month = now.month;
        }
        return;
    default:
        return;
    }
}

const struct page page_datetime = {
    .name = "Time & Language",
    .key = "time",
    .aliases = "datetime|date|clock",
    .keywords = "Clock|Time=Clock|Calendar|Month=Calendar|Time zone|"
                "Uptime=Kovalen has been running for|Running for=Kovalen has been running for|"
                "Started|Set Date & Time|Change the time=Set Date & Time|"
                "Set the clock=Set Date & Time|Timezone=Time zone|UTC=Time zone|"
                "Lined up with the chip|Clock format|24-hour clock|12-hour=24-hour clock|"
                "AM/PM=24-hour clock|Show seconds|Seconds=Show seconds|"
                "Show the date in the panel|Week numbers",
    .icon = ICON_DATETIME,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
};
