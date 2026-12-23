/*
 * shelllook.c - the shell's colours, taken from the person's theme.
 *
 * The panel, its drop-downs and the window title bars used to be drawn
 * in fixed dark colours (white text, a black panel), so choosing the
 * light theme left them black (the owner, 23 December 2026). Now every
 * colour the shell draws with comes from here, and this comes from the
 * Kovalen UI theme the apps use (res/themes, kui_system_theme) with the
 * person's accent - so the shell follows light, dark and any theme added
 * later, and changes the moment the person changes it.
 *
 * The theme is read through a small headless kui app (kui_app_follow
 * applies the accent and the text size the same way for every app); the
 * panel's own elements move onto that app in the shell's later steps.
 * If it can't be made (no memory at login), the built-in dark theme's
 * values are used: the shell is then dark, as it always was, never
 * unreadable.
 *
 * Tints: much of the shell is "a little of the text colour over the
 * background" (the pill under the pointer, a pressed button, a faint
 * line). shell_tint(alpha) is that: white over dark, near-black over
 * light, whatever the theme's text is.
 */
#include "desktop.h"
#include "kui/kui.h"

struct shell_look look;

static kui_app *look_app;
static bool look_tried;

static void fill(const struct kui_theme *t)
{
#define C(field, tok) look.field = kui_theme_color(t, KUI_C_##tok)
    C(text, TEXT);
    C(text_2, TEXT_2);
    C(text_3, TEXT_3);
    C(accent, ACCENT);
    C(accent_hover, ACCENT_HOVER);
    C(on_accent, ON_ACCENT);
    C(link, LINK);
    C(flyout, FLYOUT);
    C(flyout_edge, CARD_BORDER);
    C(flyout_shadow, FLYOUT_SHADOW);
    C(separator, SEPARATOR);
    C(knob, KNOB);
    C(knob_shadow, KNOB_SHADOW);
    C(slider_track, SLIDER_TRACK);
    C(field, FIELD);
    C(field_border, FIELD_BORDER);
    C(good, GOOD);
    C(warning, WARNING);
    C(danger, DANGER);
    C(button_danger, BUTTON_DANGER);
    C(button_danger_pressed, BUTTON_DANGER_PRESSED);
    C(panel, PANEL);
    C(panel_edge, PANEL_EDGE);
    C(panel_pill, PANEL_PILL);
    C(title_bar, TITLE_BAR);
    C(title_bar_away, TITLE_BAR_AWAY);
    C(window_edge, WINDOW_EDGE);
    C(window_edge_away, WINDOW_EDGE_AWAY);
    C(window_shadow, WINDOW_SHADOW);
    C(window_shadow_away, WINDOW_SHADOW_AWAY);
    C(toolbar_line, TOOLBAR_LINE);
#undef C
    look.ink = look.text | 0xFF000000u;
}

/* The look app draws nothing (yet): it only holds the theme. */
static void look_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    kui_box(ui, .width = KUI_GROW);
}
static void look_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)app;
    (void)state;
    (void)m;
    (void)user;
}

void shell_look_refresh(void)
{
    const struct system_choices *s = &desktop.choices;
    look.dark = s->dark != 0;
    if (!look_tried) {
        look_tried = true;
        static const struct kui_app_def def = { .size = sizeof def, .title = "shell look",
                                                .view = look_view, .update = look_update };
        if (kui_app_create(&def, &look_app) < 0) {
            printf("desktop: the shell's theme can't be read (no memory): it stays dark\n");
            look_app = NULL;
        }
    }
    if (look_app == NULL) {
        look.dark = true;
        fill(kui_theme_builtin());
        return;
    }
    struct kui_choices k = {
        .size = sizeof k, .dark = look.dark, .accent = s->accent, .scale = 100,
        .text_size = 100, .reduce_motion = s->reduce_motion != 0,
        .focus_always = s->focus_always != 0, .week_start = s->week_start,
        .date_format = s->date_format, .temperature = s->temperature,
    };
    if (kui_app_follow(look_app, &k, kui_system_theme(k.dark)) < 0) {
        look.dark = true;
        fill(kui_theme_builtin());
        return;
    }
    fill(kui_get_theme(kui_app_ui(look_app)));
}

uint32_t shell_tint(uint32_t alpha)
{
    return (look.ink & 0x00FFFFFFu) | ((alpha & 0xFFu) << 24);
}
