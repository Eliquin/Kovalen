/*
 * calendar.c - dates, events, the events file, repeats and reminders.
 * The interface, the file format and the rules are in calendar.h.
 *
 * THE DATE MATHS rests on the time library (src/lib/time.c), whose exact
 * day-number formulas also give file timestamps their dates: a date is
 * turned into "days since 1970" once, and everything else - weekdays,
 * week numbers, adding days - is integer arithmetic on that number.
 * Only adding MONTHS works on (year, month) instead, because months have
 * different lengths: count months as year * 12 + month, add, split again,
 * then clamp the day to the new month's length.
 *
 * REPEATS are never expanded into a list: cal_next_occurrence() answers
 * "the first day >= X on which this happens" with arithmetic (daily:
 * X itself; weekly: round up to the next multiple of 7 days from the
 * start; monthly/yearly: the month count between the two, tried once or
 * twice). Listing a month or finding the next reminder is then a few
 * steps per event, however long ago a weekly meeting began.
 *
 * THE FILE is read whole (it is small: CAL_FILE_MAX at most), parsed line
 * by line, and written whole - atomically, under a lock file, re-reading
 * it first, exactly as the settings library saves (user/lib/settings.c
 * has the long explanation of the lock and of file_replace).
 */
#include "kovalen.h"
#include "calendar.h"
#include "lib/time.h"

#define SECONDS_PER_DAY   86400
#define RANGE_DAYS_MAX    400           /* cal_occurrences, cal_next_reminder */
#define LOCK_WAIT_MS      3000
#define LOCK_STEP_MS      20
#define RENAME_TRIES      50

/* The longest line cal_event_format can write: the fixed fields (at most
 * the 160 bytes of its `head`), each text field with every byte escaped
 * into two (" notes=\"" + 2 x text + "\""), and the kept fields with their
 * space. It must fit in a line the reader takes, and CAL_EVENTS_MAX such
 * lines with CAL_KEPT_MAX of kept lines and the header in a file it
 * reads, so reader and writer always agree (audit 14). */
#define WORST_TEXT(max)   (9 + 2 * ((max) - 1) + 1)
#define WORST_LINE        (160 + WORST_TEXT(CAL_TITLE_MAX) + WORST_TEXT(CAL_PLACE_MAX) + \
                           WORST_TEXT(CAL_NOTES_MAX) + 1 + CAL_EXTRA_MAX)
#define FILE_HEADER_MAX   256
_Static_assert(WORST_LINE <= CAL_LINE_MAX, "an event line must fit in CAL_LINE_MAX");
_Static_assert(FILE_HEADER_MAX + (size_t)CAL_EVENTS_MAX * (CAL_LINE_MAX + 1) + CAL_KEPT_MAX
               <= CAL_FILE_MAX, "a full calendar must fit in CAL_FILE_MAX");

static void copy_text(char *dst, size_t size, const char *src, size_t n);

/* =============================================================== dates == */

bool cal_is_leap_year(int32_t year)
{
    return time_is_leap_year(year);
}

int cal_days_in_month(int32_t year, int month)
{
    if (month < 1 || month > 12)
        return 0;
    return time_days_in_month(year, (uint8_t)month);
}

bool cal_date_valid(struct cal_date d)
{
    return d.year >= CAL_YEAR_MIN && d.year <= CAL_YEAR_MAX && d.month >= 1 && d.month <= 12 &&
           d.day >= 1 && d.day <= cal_days_in_month(d.year, d.month);
}

int64_t cal_day_number(struct cal_date d)
{
    /* Midnight of the date in Unix time is an exact multiple of a day. */
    struct date_time dt = { d.year, d.month, d.day, 0, 0, 0, 0 };
    return time_to_unix(&dt) / SECONDS_PER_DAY;
}

struct cal_date cal_from_day_number(int64_t day)
{
    struct date_time dt;
    time_from_unix(day * SECONDS_PER_DAY, &dt);
    return cal_date_make(dt.year, dt.month, dt.day);
}

int cal_compare(struct cal_date a, struct cal_date b)
{
    if (a.year != b.year)
        return a.year < b.year ? -1 : 1;
    if (a.month != b.month)
        return a.month < b.month ? -1 : 1;
    if (a.day != b.day)
        return a.day < b.day ? -1 : 1;
    return 0;
}

int cal_weekday(struct cal_date d)
{
    return cal_weekday_of_day(cal_day_number(d));
}

int cal_iso_week(struct cal_date d, int32_t *iso_year)
{
    /* ISO 8601: a week belongs to the year that has its THURSDAY, and
     * week 1 is the one with the year's first Thursday. So: find this
     * week's Thursday; its year is the week's year, and counting
     * Thursdays from that year's first one gives the number. */
    int64_t day = cal_day_number(d);
    int64_t thursday = day - (cal_weekday_of_day(day) - 1) + 3;
    struct cal_date t = cal_from_day_number(thursday);
    int64_t jan1 = cal_day_number(cal_date_make(t.year, 1, 1));
    if (iso_year != NULL)
        *iso_year = t.year;
    return (int)((thursday - jan1) / 7 + 1);
}

int cal_iso_weeks_in_year(int32_t year)
{
    int jan1 = cal_weekday(cal_date_make(year, 1, 1));
    int dec31 = cal_weekday(cal_date_make(year, 12, 31));
    return jan1 == 4 || dec31 == 4 ? 53 : 52;
}

static int64_t first_day(void)
{
    return cal_day_number(cal_date_make(CAL_YEAR_MIN, 1, 1));
}

static int64_t last_day(void)
{
    return cal_day_number(cal_date_make(CAL_YEAR_MAX, 12, 31));
}

struct cal_date cal_add_days(struct cal_date d, int64_t n)
{
    int64_t day = cal_day_number(d);
    /* Clamp n first: day + n must not overflow either. */
    int64_t lo = first_day(), hi = last_day();
    if (n < lo - day)
        n = lo - day;
    if (n > hi - day)
        n = hi - day;
    return cal_from_day_number(day + n);
}

struct cal_date cal_add_months(struct cal_date d, int64_t n)
{
    int64_t lo = (int64_t)CAL_YEAR_MIN * 12, hi = (int64_t)CAL_YEAR_MAX * 12 + 11;
    int64_t months = (int64_t)d.year * 12 + (d.month - 1);
    if (n < lo - months)
        n = lo - months;
    if (n > hi - months)
        n = hi - months;
    months += n;
    int32_t year = (int32_t)(months / 12);
    int month = (int)(months % 12) + 1;
    int last = cal_days_in_month(year, month);
    return cal_date_make(year, month, d.day > last ? last : d.day);
}

void cal_month_step(int32_t *year, int *month, int n)
{
    struct cal_date d = cal_add_months(cal_date_make(*year, *month, 1), n);
    *year = d.year;
    *month = d.month;
}

struct cal_date cal_week_start(struct cal_date d, unsigned week_start)
{
    if (week_start < 1 || week_start > 7)
        week_start = 1;
    unsigned column = ((unsigned)cal_weekday(d) + 7 - week_start) % 7;
    return cal_add_days(d, -(int64_t)column);
}

struct cal_date cal_grid_start_from(int32_t year, int month, unsigned week_start)
{
    return cal_week_start(cal_date_make(year, month, 1), week_start);
}

int cal_grid_rows_from(int32_t year, int month, unsigned week_start)
{
    int64_t first = cal_day_number(cal_date_make(year, month, 1));
    int64_t lead = first - cal_day_number(cal_grid_start_from(year, month, week_start));
    return (int)((lead + cal_days_in_month(year, month) + 6) / 7);
}

struct cal_date cal_grid_start(int32_t year, int month)
{
    return cal_grid_start_from(year, month, 1);
}

int cal_grid_rows(int32_t year, int month)
{
    return cal_grid_rows_from(year, month, 1);
}

/* ------------------------------------------------------------- names -- */

static const char *const month_names[12] = {
    "January", "February", "March", "April", "May", "June", "July", "August", "September",
    "October", "November", "December"
};
static const char *const weekday_names[7] = {
    "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"
};
static const char *const month_shorts[12] = {
    "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};
static const char *const weekday_shorts[7] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };

const char *cal_month_name(int month)
{
    return month >= 1 && month <= 12 ? month_names[month - 1] : "?";
}

const char *cal_month_short(int month)
{
    return month >= 1 && month <= 12 ? month_shorts[month - 1] : "?";
}

const char *cal_weekday_name(int weekday)
{
    return weekday >= 1 && weekday <= 7 ? weekday_names[weekday - 1] : "?";
}

const char *cal_weekday_short(int weekday)
{
    return weekday >= 1 && weekday <= 7 ? weekday_shorts[weekday - 1] : "?";
}

size_t cal_format_long(struct cal_date d, char *out, size_t size)
{
    return snprintf(out, size, "%s, %u %s %d", cal_weekday_name(cal_weekday(d)), d.day,
                    cal_month_name(d.month), (int)d.year);
}

void cal_format_iso(struct cal_date d, char out[11])
{
    snprintf(out, 11, "%04d-%02u-%02u", (int)d.year, d.month, d.day);
}

void cal_format_time(int minutes, char out[6])
{
    if (minutes < 0 || minutes > 1440)
        minutes = 0;
    snprintf(out, 6, "%02d:%02d", minutes / 60, minutes % 60);
}

static bool digits(const char *p, int n, int *value)
{
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (p[i] < '0' || p[i] > '9')
            return false;
        v = v * 10 + (p[i] - '0');
    }
    *value = v;
    return true;
}

bool cal_parse_date(const char *text, struct cal_date *out)
{
    int y, m, d;
    if (strlen(text) != 10 || text[4] != '-' || text[7] != '-' || !digits(text, 4, &y) ||
        !digits(text + 5, 2, &m) || !digits(text + 8, 2, &d))
        return false;
    struct cal_date date = cal_date_make(y, m, d);
    if (m > 12 || d > 31 || !cal_date_valid(date))
        return false;
    *out = date;
    return true;
}

bool cal_parse_time(const char *text, int *minutes, bool allow_24)
{
    size_t n = strlen(text);
    int h, m;
    if (n == 5 && text[2] == ':' && digits(text, 2, &h) && digits(text + 3, 2, &m)) {
        /* HH:MM */
    } else if (n == 4 && text[1] == ':' && digits(text, 1, &h) && digits(text + 2, 2, &m)) {
        /* H:MM */
    } else {
        return false;
    }
    if (m > 59 || h > 24 || (h == 24 && (m != 0 || !allow_24)))
        return false;
    *minutes = h * 60 + m;
    return true;
}

bool cal_now(struct cal_date *today, int *minute_of_day, int64_t *seconds)
{
    int64_t now = 0;
    bool ok = unix_time(&now) == 0;
    if (!ok)
        now = 0;
    struct date_time dt;
    time_from_unix(now, &dt);
    if (today != NULL)
        *today = cal_date_make(dt.year, dt.month, dt.day);
    if (minute_of_day != NULL)
        *minute_of_day = dt.hour * 60 + dt.minute;
    if (seconds != NULL)
        *seconds = now;
    return ok;
}

/* ============================================================== events == */

static const char *const repeat_names[CAL_REPEAT_COUNT] = {
    "none", "daily", "weekly", "monthly", "yearly"
};
static const char *const repeat_labels[CAL_REPEAT_COUNT] = {
    "Does not repeat", "Every day", "Every week", "Every month", "Every year"
};
static const char *const color_names[CAL_COLOR_COUNT] = {
    "blue", "green", "orange", "red", "purple", "teal", "grey"
};
static const uint32_t color_values[CAL_COLOR_COUNT] = {
    0x3689E6, 0x68B723, 0xF37329, 0xED5353, 0xA56DE2, 0x28BCA3, 0x95A3AB
};

const int16_t cal_reminder_choices[] = { CAL_NO_REMINDER, 0, 5, 15, 30, 60, 1440 };
const int cal_reminder_choice_count =
    (int)(sizeof cal_reminder_choices / sizeof cal_reminder_choices[0]);

const char *cal_repeat_name(int repeat)
{
    return repeat >= 0 && repeat < CAL_REPEAT_COUNT ? repeat_names[repeat] : "?";
}

const char *cal_repeat_label(int repeat)
{
    return repeat >= 0 && repeat < CAL_REPEAT_COUNT ? repeat_labels[repeat] : "?";
}

const char *cal_color_name(int color)
{
    return color >= 0 && color < CAL_COLOR_COUNT ? color_names[color] : "?";
}

uint32_t cal_color_rgb(int color)
{
    return color >= 0 && color < CAL_COLOR_COUNT ? color_values[color] : color_values[0];
}

void cal_reminder_label(int remind, char *out, size_t size)
{
    if (remind < 0)
        snprintf(out, size, "None");
    else if (remind == 0)
        snprintf(out, size, "At the start");
    else if (remind % 1440 == 0)
        snprintf(out, size, "%d day%s before", remind / 1440, remind == 1440 ? "" : "s");
    else if (remind % 60 == 0)
        snprintf(out, size, "%d hour%s before", remind / 60, remind == 60 ? "" : "s");
    else
        snprintf(out, size, "%d minute%s before", remind, remind == 1 ? "" : "s");
}

void cal_event_init(struct cal_event *e, struct cal_date date)
{
    memset(e, 0, sizeof *e);
    e->date = date;
    e->start = CAL_ALL_DAY;
    e->end = CAL_ALL_DAY;
    e->remind = CAL_NO_REMINDER;
    e->repeat = CAL_REPEAT_NONE;
    e->color = CAL_COLOR_BLUE;
}

const char *cal_event_problem(const struct cal_event *e)
{
    bool blank = true;
    for (const char *p = e->title; *p != '\0'; p++)
        if (*p != ' ' && *p != '\t')
            blank = false;
    if (blank)
        return "Give the event a title.";
    if (!cal_date_valid(e->date))
        return "That date doesn't exist.";
    if (e->start != CAL_ALL_DAY) {
        if (e->start < 0 || e->start > 1439)
            return "The start time isn't a time of day.";
        if (e->end <= e->start)
            return "The end must be after the start.";
        if (e->end > 1440)
            return "The event must end by midnight.";
    }
    if (e->repeat >= CAL_REPEAT_COUNT)
        return "Unknown repeat rule.";
    if (e->color >= CAL_COLOR_COUNT)
        return "Unknown colour.";
    if (e->remind != CAL_NO_REMINDER && (e->remind < 0 || e->remind > CAL_REMIND_MAX))
        return "A reminder can be at most a week before.";
    return NULL;
}

/* A time at the start of `p` ("9:30", "14:00"): its length, or 0. */
static size_t leading_time(const char *p, int *minutes, bool allow_24)
{
    char word[6];
    size_t n = 0;
    while (n < 5 && ((p[n] >= '0' && p[n] <= '9') || p[n] == ':'))
        n++;
    for (size_t len = n; len >= 4; len--) {     /* "9:30" inside "9:30-" */
        memcpy(word, p, len);
        word[len] = '\0';
        if (cal_parse_time(word, minutes, allow_24))
            return len;
    }
    return 0;
}

bool cal_quick_event(const char *text, struct cal_date date, struct cal_event *out)
{
    cal_event_init(out, date);
    const char *p = text;
    while (*p == ' ')
        p++;
    int start, end;
    size_t n = leading_time(p, &start, false);
    if (n > 0 && (p[n] == ' ' || p[n] == '-' || p[n] == '\0')) {
        p += n;
        end = start + 60 > 1440 ? 1440 : start + 60;
        if (*p == '-') {
            size_t m = leading_time(p + 1, &end, true);
            if (m == 0)
                return false;
            p += 1 + m;
        }
        if (end <= start)
            return false;
        out->start = (int16_t)start;
        out->end = (int16_t)end;
        out->remind = CAL_QUICK_REMINDER;
    }
    while (*p == ' ')
        p++;
    copy_text(out->title, sizeof out->title, p, strlen(p));
    /* No trailing spaces, no line breaks (pasted text). */
    size_t len = strlen(out->title);
    while (len > 0 && out->title[len - 1] == ' ')
        out->title[--len] = '\0';
    for (char *q = out->title; *q != '\0'; q++)
        if ((unsigned char)*q < 0x20)
            *q = ' ';
    return cal_event_problem(out) == NULL;
}

/* ------------------------------------------------------ one line, out -- */

/* Append to a buffer, remembering if it overflowed. */
struct out {
    char  *p;
    size_t size, used;
    bool   full;
};

static void put(struct out *o, const char *text, size_t n)
{
    if (o->used + n + 1 > o->size) {
        o->full = true;
        return;
    }
    memcpy(o->p + o->used, text, n);
    o->used += n;
    o->p[o->used] = '\0';
}

static void put_str(struct out *o, const char *text)
{
    put(o, text, strlen(text));
}

/* key="text" with \" \\ \n \t escaped; other control characters become
 * spaces (they have no business in a calendar). */
static void put_quoted(struct out *o, const char *key, const char *text)
{
    put_str(o, " ");
    put_str(o, key);
    put_str(o, "=\"");
    for (const char *p = text; *p != '\0'; p++) {
        char c = *p;
        if (c == '"')
            put_str(o, "\\\"");
        else if (c == '\\')
            put_str(o, "\\\\");
        else if (c == '\n')
            put_str(o, "\\n");
        else if (c == '\t')
            put_str(o, "\\t");
        else if ((unsigned char)c < 0x20 || c == 0x7F)
            put_str(o, " ");
        else
            put(o, &c, 1);
    }
    put_str(o, "\"");
}

size_t cal_event_format(const struct cal_event *e, char *out, size_t size)
{
    if (size == 0)
        return 0;
    struct out o = { out, size, 0, false };
    out[0] = '\0';
    char date[11], text[48], a[6], b[6];
    cal_format_iso(e->date, date);
    if (e->start == CAL_ALL_DAY) {
        strlcpy(text, "all-day", sizeof text);
    } else {
        cal_format_time(e->start, a);
        cal_format_time(e->end, b);
        snprintf(text, sizeof text, "%s-%s", a, b);
    }
    char head[160], remind[16];
    if (e->remind == CAL_NO_REMINDER)
        strlcpy(remind, "none", sizeof remind);
    else
        snprintf(remind, sizeof remind, "%d", e->remind);
    snprintf(head, sizeof head, "event id=%08x date=%s time=%s repeat=%s remind=%s color=%s",
             e->id, date, text, cal_repeat_name(e->repeat), remind, cal_color_name(e->color));
    put_str(&o, head);
    put_quoted(&o, "title", e->title);
    if (e->place[0] != '\0')
        put_quoted(&o, "place", e->place);
    if (e->notes[0] != '\0')
        put_quoted(&o, "notes", e->notes);
    /* A newer version's fields, as they were (each starts with a space).
     * Only what a parse could have put there is written: a hand-made
     * event's extra that isn't " name=value ..." would corrupt the line. */
    if (e->extra[0] != '\0') {
        size_t n = strnlen(e->extra, sizeof e->extra);
        if (n < sizeof e->extra && memchr(e->extra, '\n', n) == NULL && e->extra[0] == ' ')
            put(&o, e->extra, n);
    }
    if (o.full) {
        out[0] = '\0';
        return 0;
    }
    return o.used;
}

/* ------------------------------------------------------- one line, in -- */

/* Copy at most size-1 bytes, never cutting a UTF-8 character in two. */
static void copy_text(char *dst, size_t size, const char *src, size_t n)
{
    if (n >= size) {
        n = size - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80)
            n--;                        /* src[n] continues a character    */
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int find_index(const char *const *names, int count, const char *value)
{
    for (int i = 0; i < count; i++)
        if (strcmp(names[i], value) == 0)
            return i;
    return -1;
}

static bool parse_hex32(const char *text, uint32_t *out)
{
    size_t n = strlen(text);
    if (n == 0 || n > 8)
        return false;
    uint32_t v = 0;
    for (size_t i = 0; i < n; i++) {
        char c = text[i];
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
              : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0)
            return false;
        v = v << 4 | (uint32_t)d;
    }
    *out = v;
    return true;
}

static bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

int cal_event_parse(const char *line, size_t length, struct cal_event *out, const char **why)
{
    const char *dummy;
    if (why == NULL)
        why = &dummy;
    *why = NULL;
    const char *p = line, *end = line + length;
    while (p < end && is_space(*p))
        p++;
    if (p == end || *p == '#')
        return 0;
    if (length > CAL_LINE_MAX) {
        *why = "line too long";
        return -1;
    }
    if ((size_t)(end - p) < 5 || memcmp(p, "event", 5) != 0 || (p + 5 < end && !is_space(p[5]))) {
        *why = "not an event line";
        return -1;
    }
    p += 5;

    struct cal_event e;
    cal_event_init(&e, cal_date_make(1970, 1, 1));
    bool have_date = false, have_title = false;
    /* The value of one field, unescaped: the longest is the notes. */
    char value[CAL_NOTES_MAX * 2];
    for (;;) {
        while (p < end && is_space(*p))
            p++;
        if (p == end)
            break;
        const char *field = p;          /* the whole name=value, kept raw  */
        char key[16];
        size_t k = 0;
        while (p < end && *p >= 'a' && *p <= 'z') {
            if (k + 1 >= sizeof key) {
                *why = "unknown field";
                return -1;
            }
            key[k++] = *p++;
        }
        key[k] = '\0';
        if (k == 0 || p == end || *p != '=') {
            *why = "expected name=value";
            return -1;
        }
        p++;
        size_t v = 0;
        if (p < end && *p == '"') {
            p++;
            bool closed = false;
            while (p < end) {
                char c = *p++;
                if (c == '"') {
                    closed = true;
                    break;
                }
                if (c == '\\') {
                    if (p == end)
                        break;
                    char x = *p++;
                    c = x == 'n' ? '\n' : x == 't' ? '\t' : x == '"' ? '"' : x == '\\' ? '\\' : 0;
                    if (c == 0) {
                        *why = "unknown escape";
                        return -1;
                    }
                }
                if (v + 1 < sizeof value)
                    value[v++] = c;     /* too long: cut (copy_text cuts again) */
            }
            if (!closed) {
                *why = "a quote is not closed";
                return -1;
            }
            if (p < end && !is_space(*p)) {
                *why = "text after a closing quote";
                return -1;
            }
        } else {
            while (p < end && !is_space(*p)) {
                if (*p == '"') {
                    *why = "a quote inside a word";
                    return -1;
                }
                if (v + 1 < sizeof value)
                    value[v++] = *p;
                p++;
            }
        }
        value[v] = '\0';

        if (strcmp(key, "id") == 0) {
            if (!parse_hex32(value, &e.id)) {
                *why = "bad id";
                return -1;
            }
        } else if (strcmp(key, "date") == 0) {
            if (!cal_parse_date(value, &e.date)) {
                *why = "bad date";
                return -1;
            }
            have_date = true;
        } else if (strcmp(key, "time") == 0) {
            int a, b;
            char *dash = strchr(value, '-');
            if (strcmp(value, "all-day") == 0) {
                e.start = e.end = CAL_ALL_DAY;
            } else if (dash != NULL) {
                *dash = '\0';
                if (!cal_parse_time(value, &a, false) || !cal_parse_time(dash + 1, &b, true)) {
                    *why = "bad time";
                    return -1;
                }
                e.start = (int16_t)a;
                e.end = (int16_t)b;
            } else {
                *why = "bad time";
                return -1;
            }
        } else if (strcmp(key, "repeat") == 0) {
            int r = find_index(repeat_names, CAL_REPEAT_COUNT, value);
            if (r < 0) {
                *why = "bad repeat";
                return -1;
            }
            e.repeat = (uint8_t)r;
        } else if (strcmp(key, "remind") == 0) {
            int64_t m;
            if (strcmp(value, "none") == 0) {
                e.remind = CAL_NO_REMINDER;
            } else if (parse_int(value, &m) && m >= 0 && m <= CAL_REMIND_MAX) {
                e.remind = (int16_t)m;
            } else {
                *why = "bad reminder";
                return -1;
            }
        } else if (strcmp(key, "color") == 0) {
            int c = find_index(color_names, CAL_COLOR_COUNT, value);
            if (c < 0) {
                *why = "bad colour";
                return -1;
            }
            e.color = (uint8_t)c;
        } else if (strcmp(key, "title") == 0) {
            copy_text(e.title, sizeof e.title, value, v);
            have_title = true;
        } else if (strcmp(key, "place") == 0) {
            copy_text(e.place, sizeof e.place, value, v);
        } else if (strcmp(key, "notes") == 0) {
            copy_text(e.notes, sizeof e.notes, value, v);
        } else {
            /* A field of a newer version: kept exactly as written, to be
             * written back (calendar.h). More than CAL_EXTRA_MAX holds:
             * the line is not understood, so it is kept whole instead. */
            size_t have = strlen(e.extra), n = (size_t)(p - field);
            if (have + 1 + n + 1 > sizeof e.extra) {
                *why = "too many fields this version doesn't know";
                return -1;
            }
            e.extra[have] = ' ';
            memcpy(e.extra + have + 1, field, n);
            e.extra[have + 1 + n] = '\0';
        }
    }
    if (!have_date || !have_title) {
        *why = !have_date ? "no date" : "no title";
        return -1;
    }
    /* A title or place is one line. */
    for (char *q = e.title; *q != '\0'; q++)
        if (*q == '\n' || *q == '\t')
            *q = ' ';
    for (char *q = e.place; *q != '\0'; q++)
        if (*q == '\n' || *q == '\t')
            *q = ' ';
    const char *problem = cal_event_problem(&e);
    if (problem != NULL) {
        *why = problem;
        return -1;
    }
    *out = e;
    return 1;
}

/* ============================================================ the store == */

void cal_store_init(struct cal_store *s, const char *path)
{
    memset(s, 0, sizeof *s);
    strlcpy(s->path, path, sizeof s->path);
    int64_t now = 0;
    unix_time(&now);
    s->seed = (uint32_t)now ^ (uint32_t)uptime_ms() * 2654435761u ^ (uint32_t)getpid() << 20;
    if (s->seed == 0)
        s->seed = 0x9E3779B9u;
}

void cal_store_free(struct cal_store *s)
{
    free(s->events);
    free(s->kept);
    s->events = NULL;
    s->kept = NULL;
    s->count = s->capacity = 0;
    s->kept_size = 0;
}

const struct cal_event *cal_store_find(const struct cal_store *s, uint32_t id)
{
    for (int i = 0; i < s->count; i++)
        if (s->events[i].id == id)
            return &s->events[i];
    return NULL;
}

static int store_append(struct cal_store *s, const struct cal_event *e)
{
    if (s->count >= CAL_EVENTS_MAX)
        return -ENOSPC;
    if (s->count == s->capacity) {
        int capacity = s->capacity == 0 ? 16 : s->capacity * 2;
        if (capacity > CAL_EVENTS_MAX)
            capacity = CAL_EVENTS_MAX;
        struct cal_event *grown = realloc(s->events, (size_t)capacity * sizeof *grown);
        if (grown == NULL)
            return -ENOMEM;
        s->events = grown;
        s->capacity = capacity;
    }
    s->events[s->count++] = *e;
    return 0;
}

/* Keep a line we didn't understand, to write it back unchanged. Every
 * such line is kept, of any length: the file they come from was at most
 * CAL_FILE_MAX, and a change whose file would pass it is refused. Out of
 * memory fails the whole read - a save must never drop the line. */
static int keep_line(struct cal_store *s, const char *line, size_t n)
{
    char *grown = realloc(s->kept, s->kept_size + n + 2);
    if (grown == NULL)
        return -ENOMEM;
    s->kept = grown;
    memcpy(s->kept + s->kept_size, line, n);
    s->kept_size += n;
    s->kept[s->kept_size++] = '\n';
    s->kept[s->kept_size] = '\0';
    return 0;
}

/* FNV-1a: a line's id when it has none - the same in every program. */
static uint32_t hash_line(const char *p, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++)
        h = (h ^ (uint8_t)p[i]) * 16777619u;
    return h;
}

int cal_store_parse(struct cal_store *s, const char *text, size_t size)
{
    struct cal_store fresh;
    memset(&fresh, 0, sizeof fresh);
    int err = 0;
    unsigned number = 0;
    size_t i = 0;
    struct cal_event e;
    while (i < size && err == 0) {
        size_t start = i;
        while (i < size && text[i] != '\n')
            i++;
        size_t n = i - start;
        if (i < size)
            i++;                        /* the '\n'                        */
        number++;
        const char *line = text + start;
        if (n > 0 && line[n - 1] == '\r')
            n--;
        int r = cal_event_parse(line, n, &e, NULL);
        if (r == 0)
            continue;
        if (r < 0 || fresh.count >= CAL_EVENTS_MAX) {
            fresh.skipped++;
            if (fresh.first_bad_line == 0)
                fresh.first_bad_line = (int)number;
            err = keep_line(&fresh, line, n);
            continue;
        }
        /* No id, or one already taken: make one up from the line. */
        if (e.id == 0 || cal_store_find(&fresh, e.id) != NULL) {
            uint32_t id = hash_line(line, n);
            while (id == 0 || cal_store_find(&fresh, id) != NULL)
                id = id * 2654435761u + 1;
            e.id = id;
        }
        err = store_append(&fresh, &e);
    }
    if (err < 0) {
        cal_store_free(&fresh);
        return err;
    }
    cal_store_free(s);
    s->events = fresh.events;
    s->count = fresh.count;
    s->capacity = fresh.capacity;
    s->kept = fresh.kept;
    s->kept_size = fresh.kept_size;
    s->skipped = fresh.skipped;
    s->first_bad_line = fresh.first_bad_line;
    return 0;
}

int cal_store_format(const struct cal_store *s, char **text, size_t *size)
{
    static const char header[] =
        "# Kovalen calendar: one event per line. The format is explained in\n"
        "# user/include/calendar.h; lines Kovalen can't read are kept as they are.\n";
    _Static_assert(sizeof header <= FILE_HEADER_MAX, "the header is counted in CAL_FILE_MAX");
    /* Two passes: measure, then write (a line is at most WORST_LINE). */
    char line[CAL_LINE_MAX + 1];
    size_t capacity = sizeof header + s->kept_size + 1;
    for (int i = 0; i < s->count; i++)
        capacity += cal_event_format(&s->events[i], line, sizeof line) + 1;
    char *buffer = malloc(capacity);
    if (buffer == NULL)
        return -ENOMEM;
    size_t used = strlcpy(buffer, header, capacity);
    for (int i = 0; i < s->count; i++) {
        size_t n = cal_event_format(&s->events[i], buffer + used, capacity - used);
        if (n == 0) {                   /* can't happen: WORST_LINE fits    */
            free(buffer);
            return -EINVAL;             /* never drop an event unsaid       */
        }
        used += n;
        buffer[used++] = '\n';
    }
    if (s->kept_size > 0) {
        memcpy(buffer + used, s->kept, s->kept_size);
        used += s->kept_size;
    }
    buffer[used] = '\0';
    *text = buffer;
    *size = used;
    return 0;
}

/* ------------------------------------------------------------- files -- */

static void path_with(const struct cal_store *s, const char *suffix, char *out, size_t size)
{
    snprintf(out, size, "%s%s", s->path, suffix);
}

static bool exists(const char *path)
{
    struct file_info info;
    return file_stat(path, &info) == 0;
}

/* The whole file: 0 with *text (malloc'd, '\0' at the end), -ENOENT, -EFBIG,
 * -EINVAL (a '\0' in it: not text), -ENOMEM, or a filesystem error. */
static int read_file(const char *path, char **text_out, size_t *size_out)
{
    *text_out = NULL;
    *size_out = 0;
    int handle = file_open(path, FILE_READ);
    if (handle < 0)
        return handle;
    struct file_info info;
    int err = file_fstat(handle, &info);
    if (err == 0 && info.type != FILE_TYPE_FILE)
        err = -EISDIR;
    if (err == 0 && info.size > CAL_FILE_MAX)
        err = -EFBIG;
    char *text = NULL;
    size_t size = 0, capacity = err == 0 ? (size_t)info.size + 1 : 0;
    if (err == 0 && (text = malloc(capacity + 1)) == NULL)
        err = -ENOMEM;
    /* Read until the end, even if the file grew since the fstat (then
     * it may still be within the limit). */
    while (err == 0) {
        if (size == capacity) {
            if (capacity > CAL_FILE_MAX) {
                err = -EFBIG;
                break;
            }
            size_t bigger = capacity * 2 > CAL_FILE_MAX + 1 ? CAL_FILE_MAX + 1 : capacity * 2;
            char *grown = realloc(text, bigger + 1);
            if (grown == NULL) {
                err = -ENOMEM;
                break;
            }
            text = grown;
            capacity = bigger;
        }
        long n = file_read(handle, text + size, capacity - size);
        if (n < 0)
            err = (int)n;
        else if (n == 0)
            break;
        else
            size += (size_t)n;
    }
    handle_close(handle);
    if (err == 0 && size > CAL_FILE_MAX)
        err = -EFBIG;
    if (err == 0 && memchr(text, '\0', size) != NULL)
        err = -EINVAL;
    if (err < 0) {
        free(text);
        return err;
    }
    text[size] = '\0';
    *text_out = text;
    *size_out = size;
    return 0;
}

/* Write data to path completely, and sync it (file_sync): on the disk
 * before any name points at it. */
static int write_file(const char *path, const char *data, size_t size)
{
    int handle = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (handle < 0)
        return handle;
    int err = 0;
    size_t done = 0;
    while (done < size) {
        long n = file_write(handle, data + done, size - done);
        if (n < 0) {
            err = (int)n;
            break;
        }
        if (n == 0) {
            err = -ENOSPC;
            break;
        }
        done += (size_t)n;
    }
    if (err == 0)
        err = file_sync(handle);
    int close_err = handle_close(handle);
    return err == 0 ? close_err : err;
}

/* Replace, rename or delete, waiting a little while someone has the file
 * open (a reader at that very moment: -EBUSY). */
static int replace_patiently(const char *from, const char *to)
{
    int err = -EBUSY;
    for (int i = 0; i < RENAME_TRIES && err == -EBUSY; i++) {
        err = file_replace(from, to);
        if (err == -EBUSY)
            sleep_ms(LOCK_STEP_MS);
    }
    return err;
}

static int rename_patiently(const char *from, const char *to)
{
    int err = -EBUSY;
    for (int i = 0; i < RENAME_TRIES && err == -EBUSY; i++) {
        err = file_rename(from, to);
        if (err == -EBUSY)
            sleep_ms(LOCK_STEP_MS);
    }
    return err;
}

static int delete_patiently(const char *path)
{
    int err = -EBUSY;
    for (int i = 0; i < RENAME_TRIES && err == -EBUSY; i++) {
        err = file_delete(path);
        if (err == -EBUSY)
            sleep_ms(LOCK_STEP_MS);
    }
    return err == -ENOENT ? 0 : err;
}

/* The lock: a file created exclusively and kept OPEN while we change the
 * events file. An open file can't be deleted, and a program's files are
 * closed when it ends however it ends - so a lock file that CAN be
 * deleted was left by a program that is gone, and is taken over. */
static int lock_file(const struct cal_store *s)
{
    char path[sizeof s->path + 8];
    path_with(s, ".lock", path, sizeof path);
    uint64_t start = uptime_ms();
    for (;;) {
        int handle = file_open(path, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
        if (handle >= 0 || handle != -EEXIST)
            return handle;
        int err = file_delete(path);
        if (err == 0 || err == -ENOENT)
            continue;
        if (err != -EBUSY)
            return err;
        if (uptime_ms() - start >= LOCK_WAIT_MS)
            return -EBUSY;
        sleep_ms(LOCK_STEP_MS);
    }
}

static void unlock_file(const struct cal_store *s, int handle)
{
    char path[sizeof s->path + 8];
    path_with(s, ".lock", path, sizeof path);
    handle_close(handle);
    file_delete(path);                  /* if this fails, the next one does */
}

/* A save by an older build (two renames) interrupted between them left
 * no file but .new (the finished new one) and .old: finish it. Any other
 * leftovers go (a .new beside the file: a save cut before its replace).
 * Only with the lock held. */
static void recover_locked(const struct cal_store *s)
{
    char new_path[sizeof s->path + 8], old_path[sizeof s->path + 8];
    path_with(s, ".new", new_path, sizeof new_path);
    path_with(s, ".old", old_path, sizeof old_path);
    if (!exists(s->path) && exists(old_path)) {
        if (exists(new_path))
            rename_patiently(new_path, s->path);
        else
            rename_patiently(old_path, s->path);
    }
    delete_patiently(new_path);
    delete_patiently(old_path);
}

/* Write the file atomically: .new completely and on the disk, then in
 * the old file's place in one step a power cut can't leave half done
 * (file_replace; docs/SAFE_SAVING.md). */
static int replace_locked(const struct cal_store *s, const char *text, size_t size)
{
    char new_path[sizeof s->path + 8];
    path_with(s, ".new", new_path, sizeof new_path);
    int err = write_file(new_path, text, size);
    if (err == 0)
        err = replace_patiently(new_path, s->path);
    if (err < 0)
        file_delete(new_path);              /* never in place: the old stays */
    return err;
}

static void take_stamp(struct cal_store *s)
{
    struct file_info info;
    s->stamp_exists = file_stat(s->path, &info) == 0;
    s->stamp_modified = s->stamp_exists ? info.modified : 0;
    s->stamp_size = s->stamp_exists ? info.size : 0;
}

bool cal_store_changed(const struct cal_store *s)
{
    struct file_info info;
    bool now_exists = file_stat(s->path, &info) == 0;
    if (now_exists != s->stamp_exists)
        return true;
    return now_exists && (info.modified != s->stamp_modified || info.size != s->stamp_size);
}

/* Read and parse the file (the lock may or may not be held). */
static int load_now(struct cal_store *s)
{
    char *text = NULL;
    size_t size = 0;
    int err = read_file(s->path, &text, &size);
    if (err == -ENOENT) {
        /* No file: maybe a save was interrupted (recover needs the lock,
         * so a reader just sees an empty calendar until the next save). */
        err = cal_store_parse(s, "", 0);
    } else if (err == 0) {
        err = cal_store_parse(s, text, size);
        free(text);
    }
    if (err == 0)
        take_stamp(s);
    return err;
}

int cal_store_load(struct cal_store *s)
{
    return load_now(s);
}

int cal_store_refresh(struct cal_store *s)
{
    if (!cal_store_changed(s))
        return 0;
    int err = load_now(s);
    return err < 0 ? err : 1;
}

enum change_kind { CHANGE_ADD, CHANGE_UPDATE, CHANGE_REMOVE };

static uint32_t next_random(uint32_t *seed)
{
    uint32_t x = *seed;                 /* xorshift32                      */
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *seed = x;
    return x;
}

/* The one way the file is changed: lock, re-read, apply, write, unlock. */
static int change(struct cal_store *s, enum change_kind kind, struct cal_event *e, uint32_t id)
{
    if (kind != CHANGE_REMOVE && cal_event_problem(e) != NULL)
        return -EINVAL;
    int lock = lock_file(s);
    if (lock < 0)
        return lock;
    recover_locked(s);
    int err = load_now(s);
    if (err < 0) {
        unlock_file(s, lock);
        return err;
    }
    if (kind == CHANGE_ADD) {
        uint32_t new_id;
        do
            new_id = next_random(&s->seed);
        while (new_id == 0 || cal_store_find(s, new_id) != NULL);
        e->id = new_id;
        err = store_append(s, e);
    } else {
        struct cal_event *found = (struct cal_event *)cal_store_find(s, id);
        if (found == NULL) {
            err = -ENOENT;
        } else if (kind == CHANGE_UPDATE) {
            *found = *e;
        } else {
            int index = (int)(found - s->events);
            memmove(&s->events[index], &s->events[index + 1],
                    (size_t)(s->count - index - 1) * sizeof *found);
            s->count--;
        }
    }
    if (err == 0) {
        char *text;
        size_t size;
        err = cal_store_format(s, &text, &size);
        if (err == 0) {
            /* The reader refuses a file over CAL_FILE_MAX: never write
             * one (a full calendar of the longest lines fits; only a file
             * with more kept lines than CAL_KEPT_MAX can get here). */
            err = size > CAL_FILE_MAX ? -EFBIG : replace_locked(s, text, size);
            free(text);
        }
    }
    if (err < 0)
        load_now(s);                    /* show the file as it is          */
    else
        take_stamp(s);
    unlock_file(s, lock);
    return err;
}

const char *cal_store_error_text(int err)
{
    _Static_assert(CAL_EVENTS_MAX == 2000 && CAL_FILE_MAX / (1024 * 1024) == 4,
                   "the sentences below name these limits");
    switch (err) {
    case -ENOENT: return "This event was deleted meanwhile (by another program).";
    case -ENOSPC: return "The calendar is full: it holds 2000 events at most. Delete old events first.";
    case -EFBIG:  return "The calendar file is too big (over 4 MiB). Delete old events or shorten "
                         "long notes first.";
    case -EBUSY:  return "Another program is changing the calendar. Try again in a moment.";
    case -EINVAL: return "The event isn't complete (a title, an end after its start).";
    case -ENOMEM: return "There isn't enough memory to change the calendar.";
    default:      return error_name(err < 0 ? -err : err);
    }
}

int cal_store_add(struct cal_store *s, struct cal_event *e)
{
    return change(s, CHANGE_ADD, e, 0);
}

int cal_store_update(struct cal_store *s, const struct cal_event *e)
{
    struct cal_event copy = *e;
    return change(s, CHANGE_UPDATE, &copy, e->id);
}

int cal_store_remove(struct cal_store *s, uint32_t id)
{
    return change(s, CHANGE_REMOVE, NULL, id);
}

/* ============================================== repeats and reminders == */

/* Division rounding towards minus infinity (C's rounds towards zero). */
static int64_t floor_div(int64_t a, int64_t b)
{
    int64_t q = a / b;
    return (a % b != 0 && (a < 0) != (b < 0)) ? q - 1 : q;
}

bool cal_next_occurrence(const struct cal_event *e, int64_t from, int64_t *day)
{
    int64_t start = cal_day_number(e->date);
    if (from <= start) {
        *day = start;
        return true;
    }
    switch (e->repeat) {
    case CAL_REPEAT_DAILY:
        *day = from;
        return from <= last_day();
    case CAL_REPEAT_WEEKLY: {
        int64_t d = start + (from - start + 6) / 7 * 7;
        *day = d;
        return d <= last_day();
    }
    case CAL_REPEAT_MONTHLY:
    case CAL_REPEAT_YEARLY: {
        /* The months from the start's month to from's month; the
         * occurrence that month may be before `from` (or clamped), then
         * it is the next one's. */
        int step = e->repeat == CAL_REPEAT_MONTHLY ? 1 : 12;
        struct cal_date f = cal_from_day_number(from);
        int64_t months = ((int64_t)f.year - e->date.year) * 12 + (f.month - e->date.month);
        int64_t k = months / step * step;
        for (int tries = 0; tries < 3; tries++, k += step) {
            struct cal_date c = cal_add_months(e->date, k);
            int64_t d = cal_day_number(c);
            int64_t made = ((int64_t)c.year - e->date.year) * 12 + (c.month - e->date.month);
            if (made != k)
                return false;           /* ran into year 9999              */
            if (d >= from) {
                *day = d;
                return true;
            }
        }
        return false;
    }
    case CAL_REPEAT_NONE:
    default:
        return false;
    }
}

bool cal_occurs_on(const struct cal_event *e, int64_t day)
{
    int64_t d;
    return cal_next_occurrence(e, day, &d) && d == day;
}

/* Sort order of occurrences: day, all-day first, start, title. */
static int occurrence_order(const struct cal_occurrence *a, const struct cal_occurrence *b)
{
    if (a->day != b->day)
        return a->day < b->day ? -1 : 1;
    if (a->event->start != b->event->start)
        return a->event->start < b->event->start ? -1 : 1;
    return strcmp(a->event->title, b->event->title);
}

int cal_occurrences(const struct cal_event *events, int count, int64_t first, int64_t last,
                    struct cal_occurrence *out, int max)
{
    if (last - first >= RANGE_DAYS_MAX)
        last = first + RANGE_DAYS_MAX - 1;
    int total = 0, stored = 0;
    for (int i = 0; i < count; i++) {
        int64_t d;
        bool more = cal_next_occurrence(&events[i], first, &d);
        while (more && d <= last) {
            total++;
            if (stored < max) {
                out[stored].event = &events[i];
                out[stored].day = d;
                stored++;
            }
            more = cal_next_occurrence(&events[i], d + 1, &d);
        }
    }
    /* Shell sort: no recursion, fine for a few thousand. */
    for (int gap = stored / 2; gap > 0; gap /= 2) {
        for (int i = gap; i < stored; i++) {
            struct cal_occurrence t = out[i];
            int j = i;
            for (; j >= gap && occurrence_order(&out[j - gap], &t) > 0; j -= gap)
                out[j] = out[j - gap];
            out[j] = t;
        }
    }
    return total;
}

void cal_busy_days(const struct cal_event *events, int count, int64_t first, int days,
                   bool *busy)
{
    if (days > RANGE_DAYS_MAX)
        days = RANGE_DAYS_MAX;
    for (int i = 0; i < days; i++)
        busy[i] = false;
    for (int i = 0; i < count; i++) {
        int64_t d;
        bool more = cal_next_occurrence(&events[i], first, &d);
        while (more && d < first + days) {
            busy[d - first] = true;
            more = cal_next_occurrence(&events[i], d + 1, &d);
        }
    }
}

int64_t cal_start_time(const struct cal_event *e, int64_t day)
{
    int minutes = e->start == CAL_ALL_DAY ? CAL_ALL_DAY_START : e->start;
    return day * SECONDS_PER_DAY + (int64_t)minutes * 60;
}

int64_t cal_reminder_time(const struct cal_event *e, int64_t day)
{
    if (e->remind == CAL_NO_REMINDER)
        return INT64_MAX;
    return cal_start_time(e, day) - (int64_t)e->remind * 60;
}

static int due_order(const struct cal_due *a, const struct cal_due *b)
{
    if (a->fire != b->fire)
        return a->fire < b->fire ? -1 : 1;
    int64_t sa = cal_start_time(a->event, a->day), sb = cal_start_time(b->event, b->day);
    if (sa != sb)
        return sa < sb ? -1 : 1;
    return strcmp(a->event->title, b->event->title);
}

int cal_reminders_due(const struct cal_event *events, int count, int64_t from, int64_t to,
                      struct cal_due *out, int max)
{
    if (to <= from)
        return 0;
    if (to - from > SECONDS_PER_DAY)
        from = to - SECONDS_PER_DAY;
    int stored = 0;
    for (int i = 0; i < count && stored < max; i++) {
        const struct cal_event *e = &events[i];
        if (e->remind == CAL_NO_REMINDER)
            continue;
        int64_t r = (int64_t)e->remind * 60;
        /* The start is in (from + r, to + r]: those days (a start is in
         * its own day, so the day before the first one can't be it). */
        int64_t lo = floor_div(from + r, SECONDS_PER_DAY);
        int64_t hi = floor_div(to + r, SECONDS_PER_DAY);
        int64_t d;
        bool more = cal_next_occurrence(e, lo, &d);
        while (more && d <= hi && stored < max) {
            int64_t fire = cal_reminder_time(e, d);
            if (fire > from && fire <= to) {
                out[stored].event = e;
                out[stored].day = d;
                out[stored].fire = fire;
                stored++;
            }
            more = cal_next_occurrence(e, d + 1, &d);
        }
    }
    for (int i = 1; i < stored; i++) {          /* insertion sort: few */
        struct cal_due t = out[i];
        int j = i;
        for (; j > 0 && due_order(&out[j - 1], &t) > 0; j--)
            out[j] = out[j - 1];
        out[j] = t;
    }
    return stored;
}

int64_t cal_next_reminder(const struct cal_event *events, int count, int64_t after)
{
    int64_t best = INT64_MAX;
    for (int i = 0; i < count; i++) {
        const struct cal_event *e = &events[i];
        if (e->remind == CAL_NO_REMINDER)
            continue;
        int64_t r = (int64_t)e->remind * 60;
        int64_t lo = floor_div(after + r, SECONDS_PER_DAY);
        int64_t d;
        bool more = cal_next_occurrence(e, lo, &d);
        /* Reminders get later with every occurrence: the first one after
         * `after` is this event's next. At most two days are early. */
        for (int tries = 0; more && tries < 4 && d < lo + RANGE_DAYS_MAX; tries++) {
            int64_t fire = cal_reminder_time(e, d);
            if (fire > after) {
                if (fire < best)
                    best = fire;
                break;
            }
            more = cal_next_occurrence(e, d + 1, &d);
        }
    }
    return best;
}

void cal_reminder_text(const struct cal_due *due, int64_t now, char *title, size_t title_size,
                       char *body, size_t body_size)
{
    const struct cal_event *e = due->event;
    strlcpy(title, e->title, title_size);
    int64_t today = floor_div(now, SECONDS_PER_DAY);
    struct cal_date date = cal_from_day_number(due->day);
    char when[48], at[6];
    if (due->day == today)
        strlcpy(when, "today", sizeof when);
    else if (due->day == today + 1)
        strlcpy(when, "tomorrow", sizeof when);
    else
        snprintf(when, sizeof when, "%s %u %s", cal_weekday_short(cal_weekday(date)), date.day,
                 cal_month_short(date.month));
    char text[96];
    if (e->start == CAL_ALL_DAY) {
        snprintf(text, sizeof text, "%s, all day", when);
    } else {
        cal_format_time(e->start, at);
        int64_t start = cal_start_time(e, due->day);
        int64_t minutes = floor_div(start - now + 30, 60);     /* rounded */
        if (start < now - 30)
            snprintf(text, sizeof text, "started at %s", at);
        else if (minutes == 0)
            snprintf(text, sizeof text, "now, %s", at);
        else if (minutes < 60 || (minutes < 180 && minutes % 60 != 0))
            snprintf(text, sizeof text, "in %d minute%s, %s", (int)minutes,
                     minutes == 1 ? "" : "s", at);
        else if (minutes % 60 == 0 && minutes < 24 * 60 && due->day == today)
            snprintf(text, sizeof text, "in %d hour%s, %s", (int)(minutes / 60),
                     minutes == 60 ? "" : "s", at);
        else
            snprintf(text, sizeof text, "%s, %s", when, at);
    }
    if (e->place[0] != '\0')
        snprintf(body, body_size, "%s \xC2\xB7 %s", text, e->place);
    else
        strlcpy(body, text, body_size);
}
