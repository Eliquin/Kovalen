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
        p->agent_requests > SYSTEM_AGENTS_NEVER || p->name_clash > SYSTEM_CLASH_RENAME)
        return -EINVAL;
    int err = 0;
#define PUT(call) do { int e_ = (call); if (e_ < 0 && err == 0) err = e_; } while (0)
    PUT(settings_set_string(s, "appearance", "theme", system_theme_names[p->theme]));
    PUT(settings_set_int(s, "appearance", "light_from", p->light_from));
    PUT(settings_set_int(s, "appearance", "dark_from", p->dark_from));
    PUT(settings_set_string(s, "appearance", "accent", system_accent_names[p->accent]));
    PUT(settings_set_int(s, "appearance", "scale", p->scale));
    PUT(settings_set_int(s, "accessibility", "text_size", p->text_size));
    PUT(settings_set_bool(s, "accessibility", "reduce_motion", p->reduce_motion));
    PUT(settings_set_bool(s, "accessibility", "focus_always", p->focus_always));
    PUT(settings_set_bool(s, "accessibility", "high_contrast", p->high_contrast));
    PUT(settings_set_string(s, "regional", "week_start",
                            system_week_start_names[week_start_index(p->week_start)]));
    PUT(settings_set_string(s, "regional", "date_format",
                            system_date_format_names[p->date_format]));
    PUT(settings_set_string(s, "regional", "temperature",
                            system_temperature_names[p->temperature]));
    PUT(settings_set_string(s, "agents", "requests",
                            system_agent_requests_names[p->agent_requests]));
    PUT(settings_set_string(s, "files", "name_clash", system_name_clash_names[p->name_clash]));
    PUT(settings_set_bool(s, "files", "verify_copies", p->verify_copies));
#undef PUT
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
