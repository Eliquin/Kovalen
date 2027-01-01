/*
 * prefs.c - the Terminal's preferences, kept in terminal.conf through the
 * settings library (settings.h): /res/defaults/terminal.conf has the
 * defaults, /config/terminal.conf the person's changes.
 *
 *   [appearance] scheme, font_size, cursor, cursor_blink
 *   [behavior]   scrollback, bell_flash, bell_sound, copy_on_select,
 *                right_click, paste_warning
 *   [window]     width, height (remembered when the window closes)
 *
 * Every value is checked: a word that isn't one of the choices, or a
 * number out of range, gives the default - a damaged file never stops
 * the Terminal (the settings library reports the line in `config`).
 */
#include "kovalen.h"
#include "settings.h"
#include "terminal.h"

const uint32_t prefs_scrollback_choices[PREFS_SCROLLBACK_CHOICES] = { 1000, 2000, 5000, 10000 };

void prefs_defaults(struct prefs *p)
{
    memset(p, 0, sizeof *p);
    strlcpy(p->scheme, "pantheon", sizeof p->scheme);
    p->font_size = PREFS_FONT_LARGE;
    p->cursor = CURSOR_BLOCK;
    p->cursor_blink = true;
    p->scrollback = 2000;
    p->bell_flash = true;
    p->bell_sound = false;
    p->copy_on_select = false;
    p->paste_warning = true;            /* audit 17 F3: on, as in Windows Terminal */
    p->right_click = RIGHT_CLICK_MENU;
    p->width = 0;                       /* 0: 90 x 28 cells */
    p->height = 0;
}

static const char *const cursor_names[] = { "block", "bar", "underline" };
static const char *const right_click_names[] = { "menu", "copy-paste" };

bool prefs_parse_cursor(const char *text, enum cursor_shape *out)
{
    for (int i = 0; i < 3; i++)
        if (text != NULL && strcmp(text, cursor_names[i]) == 0) {
            *out = (enum cursor_shape)i;
            return true;
        }
    return false;
}

bool prefs_parse_right_click(const char *text, enum right_click *out)
{
    for (int i = 0; i < 2; i++)
        if (text != NULL && strcmp(text, right_click_names[i]) == 0) {
            *out = (enum right_click)i;
            return true;
        }
    return false;
}

const char *prefs_cursor_name(enum cursor_shape shape)
{
    return (unsigned)shape < 3 ? cursor_names[shape] : cursor_names[0];
}

const char *prefs_right_click_name(enum right_click r)
{
    return (unsigned)r < 2 ? right_click_names[r] : right_click_names[0];
}

uint32_t prefs_nearest_scrollback(int64_t lines)
{
    uint32_t best = prefs_scrollback_choices[0];
    for (int i = 0; i < PREFS_SCROLLBACK_CHOICES; i++)
        if (lines >= (int64_t)prefs_scrollback_choices[i])
            best = prefs_scrollback_choices[i];
    return best;
}

int32_t prefs_nearest_font(int64_t size)
{
    return size <= (PREFS_FONT_SMALL + PREFS_FONT_LARGE) / 2 ? PREFS_FONT_SMALL
                                                             : PREFS_FONT_LARGE;
}

void prefs_load(struct prefs *p, struct settings *s)
{
    prefs_defaults(p);
    const char *scheme = settings_get_string(s, "appearance", "scheme", p->scheme);
    if (scheme_index(scheme) >= 0)
        strlcpy(p->scheme, scheme, sizeof p->scheme);
    p->font_size = prefs_nearest_font(settings_get_int_in(s, "appearance", "font_size",
                                                          p->font_size, 8, 72));
    prefs_parse_cursor(settings_get_string(s, "appearance", "cursor", ""), &p->cursor);
    p->cursor_blink = settings_get_bool(s, "appearance", "cursor_blink", p->cursor_blink);
    p->scrollback = prefs_nearest_scrollback(
        settings_get_int_in(s, "behavior", "scrollback", p->scrollback, 100, 1000000));
    p->bell_flash = settings_get_bool(s, "behavior", "bell_flash", p->bell_flash);
    p->bell_sound = settings_get_bool(s, "behavior", "bell_sound", p->bell_sound);
    p->copy_on_select = settings_get_bool(s, "behavior", "copy_on_select", p->copy_on_select);
    p->paste_warning = settings_get_bool(s, "behavior", "paste_warning", p->paste_warning);
    prefs_parse_right_click(settings_get_string(s, "behavior", "right_click", ""),
                            &p->right_click);
    p->width = (int32_t)settings_get_int_in(s, "window", "width", 0, 200, 8192);
    p->height = (int32_t)settings_get_int_in(s, "window", "height", 0, 120, 8192);
}

int prefs_store(const struct prefs *p, const struct prefs *was, struct settings *s)
{
    int err = 0;
    int e;
    /* Only what changed (was == NULL: everything), so the person's file
     * holds their choices and nothing else. */
#define CHANGED(field) (was == NULL || p->field != was->field)
#define KEEP(call) do { e = (call); if (e < 0 && err == 0) err = e; } while (0)
    if (was == NULL || strcmp(p->scheme, was->scheme) != 0)
        KEEP(settings_set_string(s, "appearance", "scheme", p->scheme));
    if (CHANGED(font_size))
        KEEP(settings_set_int(s, "appearance", "font_size", p->font_size));
    if (CHANGED(cursor))
        KEEP(settings_set_string(s, "appearance", "cursor", prefs_cursor_name(p->cursor)));
    if (CHANGED(cursor_blink))
        KEEP(settings_set_bool(s, "appearance", "cursor_blink", p->cursor_blink));
    if (CHANGED(scrollback))
        KEEP(settings_set_int(s, "behavior", "scrollback", p->scrollback));
    if (CHANGED(bell_flash))
        KEEP(settings_set_bool(s, "behavior", "bell_flash", p->bell_flash));
    if (CHANGED(bell_sound))
        KEEP(settings_set_bool(s, "behavior", "bell_sound", p->bell_sound));
    if (CHANGED(copy_on_select))
        KEEP(settings_set_bool(s, "behavior", "copy_on_select", p->copy_on_select));
    if (CHANGED(paste_warning))
        KEEP(settings_set_bool(s, "behavior", "paste_warning", p->paste_warning));
    if (CHANGED(right_click))
        KEEP(settings_set_string(s, "behavior", "right_click",
                                 prefs_right_click_name(p->right_click)));
    if (p->width > 0 && p->height > 0 && (CHANGED(width) || CHANGED(height))) {
        KEEP(settings_set_int(s, "window", "width", p->width));
        KEEP(settings_set_int(s, "window", "height", p->height));
    }
#undef KEEP
#undef CHANGED
    return err;
}
