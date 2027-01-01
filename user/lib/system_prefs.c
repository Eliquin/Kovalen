/*
 * system_prefs.c - reading the person's system-wide choices (K481) from
 * the "system" settings domain. The keys, their values and the sums are
 * in system_prefs.h; this file only turns the text the settings library
 * hands over into the struct, so that the desktop, the Settings app and
 * a program running without the desktop read the file the same way -
 * and back (system_prefs_write, for Settings), so what is written is
 * what is read.
 */
#include "kovalen.h"
#include "settings.h"
#include "system_prefs.h"
#include "lib/time.h"

/* A name from `names`, or `fallback` if the setting is missing or names
 * nothing there. */
static uint8_t pick(struct settings *s, const char *section, const char *key,
                    const char *const *names, size_t count, uint8_t fallback)
{
    int i = system_prefs_find(names, count, settings_get_string(s, section, key, ""));
    return i < 0 ? fallback : (uint8_t)i;
}

void system_prefs_read(struct settings *s, struct system_prefs *p)
{
    system_prefs_defaults(p);
    p->theme = pick(s, "appearance", "theme", system_theme_names, 3, p->theme);
    p->light_from = system_prefs_hour(settings_get_int(s, "appearance", "light_from", -1),
                                      SYSTEM_LIGHT_FROM_DEFAULT);
    p->dark_from = system_prefs_hour(settings_get_int(s, "appearance", "dark_from", -1),
                                     SYSTEM_DARK_FROM_DEFAULT);
    p->accent = pick(s, "appearance", "accent", system_accent_names, SYSTEM_ACCENT_COUNT, 0);
    p->scale = system_prefs_scale(settings_get_int(s, "appearance", "scale", 100));
    p->text_size = system_prefs_text_size(settings_get_int(s, "accessibility", "text_size", 100));
    p->reduce_motion = settings_get_bool(s, "accessibility", "reduce_motion", false);
    p->focus_always = settings_get_bool(s, "accessibility", "focus_always", false);
    p->high_contrast = settings_get_bool(s, "accessibility", "high_contrast", false);
    p->week_start = system_week_start_days[pick(s, "regional", "week_start",
                                                system_week_start_names, 3, 0)];
    p->date_format = pick(s, "regional", "date_format", system_date_format_names, 3,
                          SYSTEM_DATE_DMY);
    p->temperature = pick(s, "regional", "temperature", system_temperature_names, 2,
                          SYSTEM_TEMP_CELSIUS);
    p->agent_requests = pick(s, "agents", "requests", system_agent_requests_names, 2,
                             SYSTEM_AGENTS_ASK);
    p->name_clash = pick(s, "files", "name_clash", system_name_clash_names, 2,
                         SYSTEM_CLASH_ASK);
    p->verify_copies = s != NULL && settings_get_bool(s, "files", "verify_copies", false);
    p->notify_done = s != NULL && settings_get_bool(s, "files", "notify_done", false);
    p->trash_auto_delete = pick(s, "files", "trash_auto_delete", system_trash_age_names,
                                SYSTEM_TRASH_AGE_COUNT, SYSTEM_TRASH_NEVER);
    p->trash_when_low = pick(s, "files", "trash_when_low", system_trash_low_names,
                             SYSTEM_TRASH_LOW_COUNT, SYSTEM_TRASH_LOW_NEVER);
    p->trash_max_size = pick(s, "files", "trash_max_size", system_trash_max_names,
                             SYSTEM_TRASH_MAX_COUNT, SYSTEM_TRASH_MAX_NONE);
    p->clip_history = s != NULL && settings_get_bool(s, "clipboard", "history", false);
    int64_t size = settings_get_int(s, "clipboard", "history_size",
                                    SYSTEM_CLIP_HISTORY_DEFAULT);
    p->clip_history_size = system_clip_history_size_ok(size) ? (uint8_t)size
                                                             : SYSTEM_CLIP_HISTORY_DEFAULT;
    p->clip_clear_at_logout = s == NULL || settings_get_bool(s, "clipboard", "clear_at_logout",
                                                             true);
    /* a hand-edited name that breaks the rule reads as none */
    if (system_name_check(settings_get_string(s, "about", "name", ""), p->name) != NULL)
        p->name[0] = '\0';
}

/* The code point at s (its length in *len), or -1 for bytes that are not
 * UTF-8 (overlong forms and surrogates included). */
static int32_t utf8_at(const unsigned char *s, size_t *len)
{
    unsigned char c = s[0];
    if (c < 0x80) {
        *len = 1;
        return c;
    }
    /* 0xC0, 0xC1 (overlong) and 0xF5-0xFF (past U+10FFFF) never lead
     * (fresh review: 0xF5-0xFF were read as 3-byte leads). */
    int n = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
    if (n == 0)
        return -1;
    int32_t cp = c & (0x7F >> n);
    for (int i = 1; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80)
            return -1;
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    if ((n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
        (cp >= 0xD800 && cp <= 0xDFFF))
        return -1;
    *len = (size_t)n;
    return cp;
}

/* Characters a name never holds: controls (C0, C1), the ones that can't
 * be seen or that look like a space without being one, and the ones
 * that turn text around or tag it - so a name can't pass for another
 * one or hide a word. (Fresh review: U+061C, U+00AD, U+180E, U+2028/9,
 * the variation selectors, the Hangul fillers and the tags added.) */
static bool name_char_hidden(int32_t cp)
{
    return cp < 0x20 || (cp >= 0x7F && cp < 0xA0) || cp == 0x00AD || cp == 0x061C ||
           cp == 0x115F || cp == 0x1160 || cp == 0x180E || (cp >= 0x200B && cp <= 0x200F) ||
           cp == 0x2028 || cp == 0x2029 || (cp >= 0x202A && cp <= 0x202E) ||
           (cp >= 0x2060 && cp <= 0x206F) || cp == 0x3164 || (cp >= 0xFE00 && cp <= 0xFE0F) ||
           cp == 0xFEFF || cp == 0xFFA0 || (cp >= 0xFFF9 && cp <= 0xFFFB) ||
           (cp >= 0xE0000 && cp <= 0xE007F) || (cp >= 0xE0100 && cp <= 0xE01EF);
}

/* The combining marks' main blocks (accents drawn on the letter before). */
static bool name_char_combining(int32_t cp)
{
    return (cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
           (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
           (cp >= 0xFE20 && cp <= 0xFE2F);
}

const char *system_name_check(const char *in, char out[SYSTEM_NAME_MAX + 1])
{
    out[0] = '\0';
    if (in == NULL)
        return NULL;
    char tmp[SYSTEM_NAME_MAX + 1];
    size_t o = 0;
    bool space = false;
    unsigned marks = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p == ' ')
        p++;
    for (size_t i = 0; p[i] != '\0';) {
        size_t len;
        int32_t cp = utf8_at(p + i, &len);
        if (cp < 0)
            return "It isn't proper text (UTF-8).";
        if (name_char_hidden(cp))
            return "It has a character that can't be seen or that turns text around.";
        /* A pile of combining marks draws over the text around it. */
        marks = name_char_combining(cp) ? marks + 1 : 0;
        if (marks > SYSTEM_NAME_MARKS_MAX)
            return "It has too many accents on one letter.";
        if (cp == '<' || cp == '>' || cp == '"' || cp == '/' || cp == '\\' || cp == '|')
            return "It can't have < > \" / \\ or |.";
        if (cp == ' ') {
            space = true;
            i += len;
            continue;
        }
        if (space) {
            if (o + 1 > SYSTEM_NAME_MAX)
                return "It is too long: 32 letters at most (fewer with accents).";
            tmp[o++] = ' ';
            space = false;
        }
        if (o + len > SYSTEM_NAME_MAX)
            return "It is too long: 32 letters at most (fewer with accents).";
        memcpy(tmp + o, p + i, len);
        o += len;
        i += len;
    }
    tmp[o] = '\0';
    memcpy(out, tmp, o + 1);
    return NULL;
}

/* The index of `day` (an ISO weekday) in system_week_start_days; 0
 * (Monday) for anything else. */
static size_t week_start_index(unsigned day)
{
    for (size_t i = 0; i < sizeof system_week_start_days; i++)
        if (system_week_start_days[i] == day)
            return i;
    return 0;
}

int system_prefs_write(struct settings *s, const struct system_prefs *p)
{
    if (s == NULL || p == NULL)
        return -EINVAL;
    /* Out-of-range fields are refused, not clamped: the caller made them. */
    if (p->theme > SYSTEM_THEME_AUTO || p->light_from > 23 || p->dark_from > 23 ||
        p->accent >= SYSTEM_ACCENT_COUNT || system_prefs_scale(p->scale) != p->scale ||
        system_prefs_text_size(p->text_size) != p->text_size ||
        system_week_start_days[week_start_index(p->week_start)] != p->week_start ||
        p->date_format > SYSTEM_DATE_YMD || p->temperature > SYSTEM_TEMP_FAHRENHEIT ||
        p->agent_requests > SYSTEM_AGENTS_NEVER || p->name_clash > SYSTEM_CLASH_RENAME ||
        p->trash_auto_delete >= SYSTEM_TRASH_AGE_COUNT ||
        p->trash_when_low >= SYSTEM_TRASH_LOW_COUNT || p->trash_max_size >= SYSTEM_TRASH_MAX_COUNT ||
        !system_clip_history_size_ok(p->clip_history_size))
        return -EINVAL;
    char name[SYSTEM_NAME_MAX + 1];
    if (memchr(p->name, '\0', sizeof p->name) == NULL || system_name_check(p->name, name) != NULL ||
        strcmp(name, p->name) != 0)
        return -EINVAL;                 /* only a checked name is written */
    /* Only what differs from what `s` holds now is written (audit 17,
     * M3): a click on one control must not write every other key back
     * as this program last read it - that would undo a change another
     * program (`config set`, the desktop, a second Settings) saved since,
     * as the save merges key by key - nor pin every default into the
     * person's file, where a later change of the default never reaches. */
    struct system_prefs now;
    system_prefs_read(s, &now);
    int err = 0;
#define PUT(field, call)                                                       \
    do {                                                                       \
        if (p->field != now.field) {                                           \
            int e_ = (call);                                                   \
            if (e_ < 0 && err == 0)                                            \
                err = e_;                                                      \
        }                                                                      \
    } while (0)
    PUT(theme, settings_set_string(s, "appearance", "theme", system_theme_names[p->theme]));
    PUT(light_from, settings_set_int(s, "appearance", "light_from", p->light_from));
    PUT(dark_from, settings_set_int(s, "appearance", "dark_from", p->dark_from));
    PUT(accent, settings_set_string(s, "appearance", "accent", system_accent_names[p->accent]));
    PUT(scale, settings_set_int(s, "appearance", "scale", p->scale));
    PUT(text_size, settings_set_int(s, "accessibility", "text_size", p->text_size));
    PUT(reduce_motion, settings_set_bool(s, "accessibility", "reduce_motion", p->reduce_motion));
    PUT(focus_always, settings_set_bool(s, "accessibility", "focus_always", p->focus_always));
    PUT(high_contrast, settings_set_bool(s, "accessibility", "high_contrast", p->high_contrast));
    PUT(week_start, settings_set_string(s, "regional", "week_start",
                                        system_week_start_names[week_start_index(p->week_start)]));
    PUT(date_format, settings_set_string(s, "regional", "date_format",
                                         system_date_format_names[p->date_format]));
    PUT(temperature, settings_set_string(s, "regional", "temperature",
                                         system_temperature_names[p->temperature]));
    PUT(agent_requests, settings_set_string(s, "agents", "requests",
                                            system_agent_requests_names[p->agent_requests]));
    PUT(name_clash, settings_set_string(s, "files", "name_clash",
                                        system_name_clash_names[p->name_clash]));
    PUT(verify_copies, settings_set_bool(s, "files", "verify_copies", p->verify_copies));
    PUT(notify_done, settings_set_bool(s, "files", "notify_done", p->notify_done));
    PUT(trash_auto_delete, settings_set_string(s, "files", "trash_auto_delete",
                                               system_trash_age_names[p->trash_auto_delete]));
    PUT(trash_when_low, settings_set_string(s, "files", "trash_when_low",
                                            system_trash_low_names[p->trash_when_low]));
    PUT(trash_max_size, settings_set_string(s, "files", "trash_max_size",
                                            system_trash_max_names[p->trash_max_size]));
    PUT(clip_history, settings_set_bool(s, "clipboard", "history", p->clip_history));
    PUT(clip_history_size, settings_set_int(s, "clipboard", "history_size", p->clip_history_size));
    PUT(clip_clear_at_logout, settings_set_bool(s, "clipboard", "clear_at_logout",
                                                p->clip_clear_at_logout));
#undef PUT
    /* The name against the text as held, not as read: a hand-edited name
     * that breaks the rule reads as none, and writing none removes it. */
    if (strcmp(settings_get_string(s, "about", "name", ""), p->name) != 0) {
        int e = p->name[0] != '\0' ? settings_set_string(s, "about", "name", p->name)
                                   : settings_remove(s, "about", "name");
        if (e < 0 && err == 0)
            err = e;
    }
    return err;
}

void system_choices_load(struct system_choices *out)
{
    struct system_prefs p;
    struct settings *s = settings_open(SYSTEM_PREFS_DOMAIN);
    system_prefs_read(s, &p);           /* NULL reads as the defaults */
    settings_close(s);
    int64_t now = 0;
    unsigned hour = 12;
    if (unix_time(&now) == 0) {
        struct date_time dt;
        time_from_unix(now, &dt);
        hour = dt.hour;
    }
    out->serial = 0;
    system_prefs_resolve(&p, hour, out);
}

uint8_t system_name_clash_load(void)
{
    struct system_prefs p;
    struct settings *s = settings_open(SYSTEM_PREFS_DOMAIN);
    system_prefs_read(s, &p);           /* NULL reads as the defaults */
    settings_close(s);
    return p.name_clash;
}

bool system_verify_copies_load(void)
{
    struct system_prefs p;
    struct settings *s = settings_open(SYSTEM_PREFS_DOMAIN);
    system_prefs_read(s, &p);           /* NULL reads as the defaults */
    settings_close(s);
    return p.verify_copies;
}

bool system_notify_done_load(void)
{
    struct system_prefs p;
    struct settings *s = settings_open(SYSTEM_PREFS_DOMAIN);
    system_prefs_read(s, &p);           /* NULL reads as the defaults */
    settings_close(s);
    return p.notify_done;
}

uint32_t system_trash_age_load(void)
{
    struct system_prefs p;
    struct settings *s = settings_open(SYSTEM_PREFS_DOMAIN);
    system_prefs_read(s, &p);           /* NULL reads as the defaults */
    settings_close(s);
    return system_trash_age_seconds[p.trash_auto_delete];
}

void system_trash_limits_load(uint32_t *low_percent, uint64_t *max_bytes)
{
    struct system_prefs p;
    struct settings *s = settings_open(SYSTEM_PREFS_DOMAIN);
    system_prefs_read(s, &p);           /* NULL reads as the defaults */
    settings_close(s);
    *low_percent = system_trash_low_percent[p.trash_when_low];
    *max_bytes = system_trash_max_bytes[p.trash_max_size];
}
