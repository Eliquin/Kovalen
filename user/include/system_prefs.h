/*
 * system_prefs.h - the person's system-wide choices (K481): how every
 * window looks, what helps them use it, how dates read, and what agents
 * may ask of them. Their names, the values they may have, and the small
 * sums that turn them into what programs follow.
 *
 * WHY HERE. These choices are kept in the "system" domain (settings.h,
 * res/defaults/system.conf) and written by the Settings app. The desktop
 * reads them, works out what they mean right now ("automatic" turns into
 * dark or light by the hour) and tells every window (the WM_EV_SETTINGS
 * event, user/wm/protocol.h); kui programs restyle themselves on it, and
 * a program without the desktop (the secure screen, a self-test) reads
 * the file itself. Settings, the desktop, the toolkit and the self-tests
 * must agree EXACTLY on what each key means, so that agreement lives
 * here once, as inline functions, like desktop_prefs.h.
 *
 * THE KEYS (all optional: a missing or invalid value means the default)
 *
 *   [appearance]    theme          dark | light | auto      (dark)
 *   [appearance]    light_from     0..23  auto: light from this hour (7)
 *   [appearance]    dark_from      0..23  auto: dark from this hour (19)
 *   [appearance]    accent         blue | purple | pink | red | orange |
 *                                  green | teal | graphite  (blue)
 *   [appearance]    scale          100 | 125 | 150 | 175 | 200 per cent:
 *                                  how big kui windows are drawn (100)
 *   [accessibility] text_size      100 | 125 | 150 per cent: text only
 *                                  (the fonts are bitmaps, so in steps)
 *   [accessibility] reduce_motion  bool   no animations          (false)
 *   [accessibility] focus_always   bool   the focus ring shows after a
 *                                         click too, not only after a
 *                                         key                    (false)
 *   [accessibility] high_contrast  bool   every window and the desktop
 *                                         in "High contrast black",
 *                                         whatever theme and accent;
 *                                         apps' own colours give way
 *                                         (TK9)                  (false)
 *   [regional]      week_start     monday | sunday | saturday (monday)
 *   [regional]      date_format    dmy | mdy | ymd:
 *                                  21 December 2026 | December 21, 2026 |
 *                                  2026-12-21                 (dmy)
 *   [regional]      temperature    celsius | fahrenheit       (celsius)
 *   [agents]        requests       ask | never: whether an agent may
 *                                  ask you (a dialog) for something its
 *                                  grants don't cover, such as a file
 *                                  outside them; "never" refuses those
 *                                  at once, saying this rule  (ask)
 *   [files]         name_clash     ask | rename: a paste or drop onto a
 *                                  name that is taken. ask: the clashing
 *                                  files wait, and you choose Replace,
 *                                  Keep both or Skip per file (the rest
 *                                  are copied); rename: the copy gets
 *                                  "name (2)", "(3)" ... at once (TR4;
 *                                  owner, 26 December 2026)   (ask)
 *   [files]         verify_copies  yes | no: Files and the desktop read
 *                                  each copy back and compare its
 *                                  BLAKE2b with the original's (moves
 *                                  always are; owner's choice for TR5:
 *                                  copies opt-in). The `transfer`
 *                                  command takes --verify itself, so a
 *                                  script does the same everywhere  (no)
 *   [files]         notify_done    yes | no: when the last of the
 *                                  person's transfers ends (copies,
 *                                  moves, deletes in transferk), the
 *                                  desktop says so in a notification
 *                                  (Do Not Disturb: only in the bell's
 *                                  list). Off: the owner's TR choice
 *                                  "nothing pops up while you are
 *                                  away"; the panel badge and Transfers
 *                                  show it either way (K821)    (no)
 *   [files]         trash_auto_delete  never | 1h | 24h | 7d | 30d: what
 *                                  has been in the Trash longer than
 *                                  this is deleted for good by transferk
 *                                  (a journaled delete job; a power cut
 *                                  midway drops it and the next sweep
 *                                  looks again; docs/TRANSFERS.md 17)
 *                                                             (never)
 *   [files]         trash_when_low  never | 5 | 10 | 20: when the free
 *                                  space of the Trash's volume falls under
 *                                  this per cent of it, the oldest items
 *                                  in the Trash are deleted for good until
 *                                  it is back (as Windows' Storage Sense;
 *                                  K895; docs/TRANSFERS.md 17)   (never)
 *   [files]         trash_max_size  none | 1gb | 5gb | 10gb | 50gb: the
 *                                  Trash's most; past it the oldest items
 *                                  are deleted for good until it is under
 *                                  again (the Recycle Bin's size; K895)
 *                                                             (none)
 *   [clipboard]     history        yes | no: keep the last items copied,
 *                                  for paste-again (the kernel keeps them,
 *                                  only for this account; proc/clipboard.h
 *                                  HISTORY)                   (no)
 *   [clipboard]     history_size   10 | 25 | 50 | 100 items   (25)
 *   [clipboard]     clear_at_logout  yes | no: forget the history (all
 *                                  but pinned items) when you log out (yes)
 *   [about]         name           the person's name for their Kovalen
 *                                  (Settings > About, "Kovalen name";
 *                                  system_name_check has the rule); shown
 *                                  in Settings > About and the desktop's
 *                                  About box. "" or a bad one: none, and
 *                                  "Kovalen" shows                ("")
 *
 * RESERVED (written down so the names are not used for anything else;
 * not shown in Settings until something follows them): [appearance]
 * contrast (more contrast short of high contrast), [appearance] font, [accessibility]
 * screen_reader, [accessibility] sticky_keys, [regional] language,
 * [regional] number_format, [regional] time_zone, [agents]
 * approval_timeout. A key nothing reads is never shown as a switch.
 *
 * Every app is on kui (K483) and follows the look; the desktop follows
 * the theme, the accent and high contrast, but not yet the scale or the
 * text size (PLAN.md K482).
 */
#ifndef KOVALEN_SYSTEM_PREFS_H
#define KOVALEN_SYSTEM_PREFS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "wm/protocol.h"          /* struct system_choices */

#define SYSTEM_PREFS_DOMAIN "system"

/* ---------------------------------------------------------- the values -- */

enum system_theme_mode { SYSTEM_THEME_DARK, SYSTEM_THEME_LIGHT, SYSTEM_THEME_AUTO };
enum system_date_format { SYSTEM_DATE_DMY, SYSTEM_DATE_MDY, SYSTEM_DATE_YMD };
enum system_temperature { SYSTEM_TEMP_CELSIUS, SYSTEM_TEMP_FAHRENHEIT };
enum system_agent_requests { SYSTEM_AGENTS_ASK, SYSTEM_AGENTS_NEVER };
enum system_name_clash { SYSTEM_CLASH_ASK, SYSTEM_CLASH_RENAME };
enum system_trash_age { SYSTEM_TRASH_NEVER, SYSTEM_TRASH_1H, SYSTEM_TRASH_24H,
                        SYSTEM_TRASH_7D, SYSTEM_TRASH_30D, SYSTEM_TRASH_AGE_COUNT };
enum system_trash_low { SYSTEM_TRASH_LOW_NEVER, SYSTEM_TRASH_LOW_5, SYSTEM_TRASH_LOW_10,
                        SYSTEM_TRASH_LOW_20, SYSTEM_TRASH_LOW_COUNT };
enum system_trash_max { SYSTEM_TRASH_MAX_NONE, SYSTEM_TRASH_MAX_1G, SYSTEM_TRASH_MAX_5G,
                        SYSTEM_TRASH_MAX_10G, SYSTEM_TRASH_MAX_50G, SYSTEM_TRASH_MAX_COUNT };

#define SYSTEM_LIGHT_FROM_DEFAULT 7u
#define SYSTEM_DARK_FROM_DEFAULT  19u
#define SYSTEM_SCALE_MIN          100u
#define SYSTEM_SCALE_MAX          200u
#define SYSTEM_SCALE_STEP         25u
#define SYSTEM_TEXT_SIZE_MAX      150u
#define SYSTEM_ACCENT_COUNT       8u     /* = KUI_ACCENT_COUNT (theme.h) */

/* The choices Settings offers, in the order shown. */
static const char *const system_theme_names[] = { "dark", "light", "auto" };
static const char *const system_accent_names[SYSTEM_ACCENT_COUNT] = {
    "blue", "purple", "pink", "red", "orange", "green", "teal", "graphite"
};
static const uint32_t system_scale_choices[] = { 100, 125, 150, 175, 200 };
#define SYSTEM_SCALE_CHOICE_COUNT 5
static const uint32_t system_text_size_choices[] = { 100, 125, 150 };
#define SYSTEM_TEXT_SIZE_CHOICE_COUNT 3
/* week_start as an ISO weekday: 1 = Monday ... 7 = Sunday. */
static const char *const system_week_start_names[] = { "monday", "sunday", "saturday" };
static const uint8_t system_week_start_days[] = { 1, 7, 6 };
static const char *const system_date_format_names[] = { "dmy", "mdy", "ymd" };
static const char *const system_temperature_names[] = { "celsius", "fahrenheit" };
static const char *const system_agent_requests_names[] = { "ask", "never" };
static const char *const system_name_clash_names[] = { "ask", "rename" };
static const char *const system_trash_age_names[SYSTEM_TRASH_AGE_COUNT] = {
    "never", "1h", "24h", "7d", "30d"
};
/* How long an item may stay in the Trash, in seconds (0: for ever). */
static const uint32_t system_trash_age_seconds[SYSTEM_TRASH_AGE_COUNT] = {
    0, 3600u, 24u * 3600u, 7u * 24u * 3600u, 30u * 24u * 3600u
};
/* K895: empty the Trash, oldest first, when the volume's free space is
 * under this per cent of it (0: never) ... */
static const char *const system_trash_low_names[SYSTEM_TRASH_LOW_COUNT] = {
    "never", "5", "10", "20"
};
static const uint8_t system_trash_low_percent[SYSTEM_TRASH_LOW_COUNT] = { 0, 5, 10, 20 };
/* ... or when it holds more than this many bytes (0: no limit). */
static const char *const system_trash_max_names[SYSTEM_TRASH_MAX_COUNT] = {
    "none", "1gb", "5gb", "10gb", "50gb"
};
static const uint64_t system_trash_max_bytes[SYSTEM_TRASH_MAX_COUNT] = {
    0, 1ull << 30, 5ull << 30, 10ull << 30, 50ull << 30
};
static const uint32_t system_clip_history_sizes[] = { 10, 25, 50, 100 };
#define SYSTEM_CLIP_HISTORY_SIZE_COUNT 4
#define SYSTEM_CLIP_HISTORY_DEFAULT    25
/* [about] name: at most this many bytes (UTF-8). */
#define SYSTEM_NAME_MAX                32
#define SYSTEM_NAME_MARKS_MAX 2     /* combining marks in a row, at most */

/* The person's choices as configured (what the file says, made valid). */
struct system_prefs {
    uint8_t  theme;                 /* enum system_theme_mode            */
    uint8_t  light_from, dark_from; /* hours 0..23                       */
    uint8_t  accent;                /* index into system_accent_names    */
    uint16_t scale;                 /* 100..200, a multiple of 25        */
    uint16_t text_size;             /* 100, 125 or 150                   */
    bool     reduce_motion, focus_always;
    bool     high_contrast;         /* TK9                               */
    uint8_t  week_start;            /* ISO weekday 1, 6 or 7             */
    uint8_t  date_format;           /* enum system_date_format           */
    uint8_t  temperature;           /* enum system_temperature           */
    uint8_t  agent_requests;        /* enum system_agent_requests        */
    uint8_t  name_clash;            /* enum system_name_clash (TR4)      */
    bool     verify_copies;         /* [files] verify_copies (TR6)       */
    bool     notify_done;           /* [files] notify_done (K821)        */
    uint8_t  trash_auto_delete;     /* enum system_trash_age             */
    uint8_t  trash_when_low;        /* enum system_trash_low (K895)      */
    uint8_t  trash_max_size;        /* enum system_trash_max (K895)      */
    bool     clip_history;          /* [clipboard] history               */
    uint8_t  clip_history_size;     /* 10, 25, 50 or 100                 */
    bool     clip_clear_at_logout;  /* [clipboard] clear_at_logout       */
    char     name[SYSTEM_NAME_MAX + 1];   /* [about] name; "" none           */
};

/* What programs follow, worked out by the desktop: the same, with
 * "automatic" settled into dark or light. It is part of the window
 * protocol (struct system_choices, user/wm/protocol.h): WM_EV_SETTINGS
 * carries it. */

/* A Kovalen name as typed, checked (the file and Settings use it): the
 * spaces at its ends dropped and runs of spaces made one, into
 * out[SYSTEM_NAME_MAX + 1]. NULL if it may be used ("" clears it), else
 * why not, in words for the person: longer than SYSTEM_NAME_MAX bytes;
 * not UTF-8 (overlong forms, surrogates and leads 0xF5-0xFF included);
 * a control character, or one that draws as nothing, looks like a space,
 * tags text or turns it around (system_prefs.c name_char_hidden has the
 * list: U+00AD, U+061C, U+180E, U+200B-U+200F, U+2028-U+202E,
 * U+2060-U+206F, U+3164, U+FE00-U+FE0F, U+FEFF, U+FFA0, U+E0000-U+E007F
 * and more) - a name must look like what it is; more than
 * SYSTEM_NAME_MARKS_MAX combining marks in a row; or one of < > " / \ |
 * (it is pasted into reports and file names). out is "" on a refusal. */
const char *system_name_check(const char *in, char out[SYSTEM_NAME_MAX + 1]);

/* The index of `name` in `names` (count of them), or -1. */
static inline int system_prefs_find(const char *const *names, size_t count, const char *name)
{
    if (name == NULL)
        return -1;
    for (size_t i = 0; i < count; i++) {
        const char *a = names[i], *b = name;
        while (*a != '\0' && *a == *b) {
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0')
            return (int)i;
    }
    return -1;
}

/* A configured scale made valid: out of range or between steps -> 100. */
static inline uint16_t system_prefs_scale(int64_t configured)
{
    if (configured < (int64_t)SYSTEM_SCALE_MIN || configured > (int64_t)SYSTEM_SCALE_MAX ||
        configured % (int64_t)SYSTEM_SCALE_STEP != 0)
        return (uint16_t)SYSTEM_SCALE_MIN;
    return (uint16_t)configured;
}

/* A configured text size made valid: one of the three choices, else 100. */
static inline uint16_t system_prefs_text_size(int64_t configured)
{
    for (int i = 0; i < SYSTEM_TEXT_SIZE_CHOICE_COUNT; i++)
        if (configured == (int64_t)system_text_size_choices[i])
            return (uint16_t)configured;
    return 100;
}

/* A configured hour made valid: 0..23, else `fallback`. */
static inline uint8_t system_prefs_hour(int64_t configured, unsigned fallback)
{
    return configured >= 0 && configured <= 23 ? (uint8_t)configured : (uint8_t)fallback;
}

/* The defaults: what Kovalen comes with. */
static inline void system_prefs_defaults(struct system_prefs *p)
{
    *p = (struct system_prefs){
        .theme = SYSTEM_THEME_DARK, .light_from = SYSTEM_LIGHT_FROM_DEFAULT,
        .dark_from = SYSTEM_DARK_FROM_DEFAULT, .accent = 0, .scale = 100, .text_size = 100,
        .week_start = 1, .date_format = SYSTEM_DATE_DMY, .temperature = SYSTEM_TEMP_CELSIUS,
        .agent_requests = SYSTEM_AGENTS_ASK, .name_clash = SYSTEM_CLASH_ASK,
        .trash_auto_delete = SYSTEM_TRASH_NEVER, .trash_when_low = SYSTEM_TRASH_LOW_NEVER,
        .trash_max_size = SYSTEM_TRASH_MAX_NONE, .clip_history = false,
        .clip_history_size = SYSTEM_CLIP_HISTORY_DEFAULT, .clip_clear_at_logout = true,
    };
}

/*
 * Is "automatic" dark at `hour` (0..23)? Light from light_from up to
 * dark_from; the rest is dark. light_from == dark_from means always dark
 * (there is no light span), so a mistake can't leave the screen white at
 * night. dark_from < light_from (light over midnight) works too.
 */
static inline bool system_prefs_auto_dark(unsigned light_from, unsigned dark_from, unsigned hour)
{
    if (light_from == dark_from)
        return true;
    if (light_from < dark_from)
        return !(hour >= light_from && hour < dark_from);
    return hour >= dark_from && hour < light_from;
}

/* The choices programs follow at `hour`. serial is left to the caller. */
static inline void system_prefs_resolve(const struct system_prefs *p, unsigned hour,
                                        struct system_choices *out)
{
    uint32_t serial = out->serial;
    *out = (struct system_choices){ 0 };
    out->serial = serial;
    out->dark = p->theme == SYSTEM_THEME_LIGHT ? 0
              : p->theme == SYSTEM_THEME_AUTO ? (uint8_t)system_prefs_auto_dark(
                                                    p->light_from, p->dark_from, hour)
              : 1;
    out->accent = p->accent < SYSTEM_ACCENT_COUNT ? p->accent : 0;
    out->scale = system_prefs_scale(p->scale);
    out->text_size = system_prefs_text_size(p->text_size);
    out->reduce_motion = p->reduce_motion;
    out->focus_always = p->focus_always;
    out->high_contrast = p->high_contrast;
    out->week_start = p->week_start == 6 || p->week_start == 7 ? p->week_start : 1;
    out->date_format = p->date_format <= SYSTEM_DATE_YMD ? p->date_format : SYSTEM_DATE_DMY;
    out->temperature = p->temperature <= SYSTEM_TEMP_FAHRENHEIT ? p->temperature
                                                                : SYSTEM_TEMP_CELSIUS;
    out->agent_requests = p->agent_requests <= SYSTEM_AGENTS_NEVER ? p->agent_requests
                                                                   : SYSTEM_AGENTS_ASK;
}

/* The defaults as programs follow them (no file, no desktop). */
static inline void system_choices_defaults(struct system_choices *c)
{
    struct system_prefs p;
    system_prefs_defaults(&p);
    c->serial = 0;
    system_prefs_resolve(&p, 12, c);
}

/* Are two sets of choices the same (the serial aside)? */
static inline bool system_choices_same(const struct system_choices *a,
                                       const struct system_choices *b)
{
    return a->dark == b->dark && a->accent == b->accent && a->scale == b->scale &&
           a->text_size == b->text_size && a->reduce_motion == b->reduce_motion &&
           a->focus_always == b->focus_always && a->high_contrast == b->high_contrast &&
           a->week_start == b->week_start &&
           a->date_format == b->date_format && a->temperature == b->temperature &&
           a->agent_requests == b->agent_requests;
}

/* Are received choices well formed (each field in its range)? A program
 * refuses ones that are not and keeps what it had. */
static inline bool system_choices_valid(const struct system_choices *c)
{
    for (size_t i = 0; i < sizeof c->reserved; i++)
        if (c->reserved[i] != 0)
            return false;
    return c->dark <= 1 && c->accent < SYSTEM_ACCENT_COUNT &&
           system_prefs_scale(c->scale) == c->scale &&
           system_prefs_text_size(c->text_size) == c->text_size && c->reduce_motion <= 1 &&
           c->focus_always <= 1 && c->high_contrast <= 1 &&
           (c->week_start == 1 || c->week_start == 6 ||
                                    c->week_start == 7) &&
           c->date_format <= SYSTEM_DATE_YMD && c->temperature <= SYSTEM_TEMP_FAHRENHEIT &&
           c->agent_requests <= SYSTEM_AGENTS_NEVER;
}

/* --------------------------------------------------- reading the file -- */

struct settings;

/* The choices in an open "system" domain (settings.h), each made valid:
 * an unknown name or a number out of range is the default. */
void system_prefs_read(struct settings *s, struct system_prefs *p);

/* The keys of `p` that differ from what the open "system" domain holds
 * now into it (not saved: the caller calls settings_save). Only those:
 * a change of one field never writes the others back as last read, so a
 * change another program saved meanwhile survives the merge, and a
 * default stays a default (audit 17, M3). 0; -EINVAL (no domain, or a
 * field out of range: nothing is written); else the first error of the
 * settings library. */
int system_prefs_write(struct settings *s, const struct system_prefs *p);

/* The choices programs follow now, read from the files (no desktop):
 * the person's /config/system.conf over /res/defaults/system.conf, with
 * "automatic" settled by the local hour. The defaults if neither can be
 * read. serial 0. (user/lib/system_prefs.c) */
void system_choices_load(struct system_choices *out);
/* [files] name_clash, read from the file now (enum system_name_clash):
 * Files and the desktop ask at each paste or drop. */
uint8_t system_name_clash_load(void);
/* [files] verify_copies, read from the file now: Files and the desktop
 * ask at each paste or drop (a copy gets TJ_VERIFY). */
bool system_verify_copies_load(void);
/* [files] notify_done, read from the file now: the desktop asks when
 * the last transfer has ended (K821). */
bool system_notify_done_load(void);
/* [files] trash_auto_delete in seconds (0: never), read from the file
 * now: transferk asks before each sweep of the Trash. */
uint32_t system_trash_age_load(void);
/* K895: [files] trash_when_low as a per cent (0: never) and [files]
 * trash_max_size in bytes (0: no limit), read from the file now. */
void system_trash_limits_load(uint32_t *low_percent, uint64_t *max_bytes);
/* Is n one of the history sizes offered? */
static inline bool system_clip_history_size_ok(int64_t n)
{
    for (int i = 0; i < SYSTEM_CLIP_HISTORY_SIZE_COUNT; i++)
        if (n == system_clip_history_sizes[i])
            return true;
    return false;
}

/* ------------------------------------------------------------ the sums -- */

/* How many days `weekday` (ISO, 1-7) is after the week's first day. */
static inline unsigned system_weekday_column(unsigned weekday, unsigned week_start)
{
    return (weekday + 7 - week_start) % 7;
}

/* The ISO weekday (1-7) in `column` (0-6) of a week starting week_start. */
static inline unsigned system_column_weekday(unsigned column, unsigned week_start)
{
    return (week_start - 1 + column) % 7 + 1;
}

/* Milli-degrees Celsius in the chosen unit, in tenths: 40000 -> 400
 * (40.0 °C) or 1040 (104.0 °F). Rounded to the nearest tenth. */
static inline int64_t system_temperature_tenths(int64_t milli_celsius, unsigned unit)
{
    int64_t v = unit == SYSTEM_TEMP_FAHRENHEIT ? milli_celsius * 9 / 5 + 32000 : milli_celsius;
    return v >= 0 ? (v + 50) / 100 : -((-v + 50) / 100);
}

static inline const char *system_temperature_symbol(unsigned unit)
{
    return unit == SYSTEM_TEMP_FAHRENHEIT ? "\xC2\xB0" "F" : "\xC2\xB0" "C";
}

/*
 * A date as text in the chosen format. month 1-12, `month_name` is its
 * name ("December" or "Dec", the caller's choice). weekday: a name to
 * put first ("Monday", "Mon") or NULL. with_year false leaves the year
 * out ("21 Dec", "Dec 21", "12-21"). Always terminated; cut if `size` is
 * too small.
 *   dmy: [Mon ]21 December[ 2026]
 *   mdy: [Mon, ]December 21[, 2026]
 *   ymd: [Mon ][2026-]12-21
 */
static inline void system_date_text(char *out, size_t size, unsigned format,
                                    const char *weekday, int32_t year, unsigned month,
                                    unsigned day, const char *month_name, bool with_year)
{
    if (size == 0)
        return;
    char text[96];
    size_t n = 0;
#define SP_PUT(c) do { if (n + 1 < sizeof text) text[n++] = (char)(c); } while (0)
#define SP_STR(s) do { for (const char *q_ = (s); *q_ != '\0'; q_++) SP_PUT(*q_); } while (0)
#define SP_NUM(v, w) do {                                                    \
        char d_[12]; int k_ = 0; uint32_t x_ = (uint32_t)(v);                 \
        do { d_[k_++] = (char)('0' + x_ % 10); x_ /= 10; } while (x_ && k_ < 11); \
        while (k_ < (w)) d_[k_++] = '0';                                     \
        while (k_ > 0) SP_PUT(d_[--k_]);                                     \
    } while (0)
    if (year < 0)
        year = 0;
    if (weekday != NULL) {
        SP_STR(weekday);
        SP_STR(format == SYSTEM_DATE_MDY ? ", " : " ");
    }
    if (month_name == NULL)
        month_name = "";
    switch (format) {
    case SYSTEM_DATE_MDY:
        SP_STR(month_name);
        SP_PUT(' ');
        SP_NUM(day, 1);
        if (with_year) {
            SP_STR(", ");
            SP_NUM(year, 1);
        }
        break;
    case SYSTEM_DATE_YMD:
        if (with_year) {
            SP_NUM(year, 4);
            SP_PUT('-');
        }
        SP_NUM(month, 2);
        SP_PUT('-');
        SP_NUM(day, 2);
        break;
    default:
        SP_NUM(day, 1);
        SP_PUT(' ');
        SP_STR(month_name);
        if (with_year) {
            SP_PUT(' ');
            SP_NUM(year, 1);
        }
        break;
    }
#undef SP_NUM
#undef SP_STR
#undef SP_PUT
    text[n] = '\0';
    size_t i = 0;
    for (; i + 1 < size && text[i] != '\0'; i++)
        out[i] = text[i];
    out[i] = '\0';
}

#endif
