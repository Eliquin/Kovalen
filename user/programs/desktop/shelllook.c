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
 *
 * High contrast (TK9, Settings > Accessibility): the person's kui theme
 * is "High contrast black" (kui_app_follow picks it, whatever dark or
 * light says), and the tints become solid: shell_tint a solid hover face
 * or the text colour, shell_line the white separator, shell_track the
 * 3:1 grey track - nothing faint, nothing see-through. Where faint tints
 * told states apart (rest, hover, pressed, chosen), shell_state_face gives
 * each its own solid token instead: one solid colour for every tint below
 * 0x60 would make them all alike (review of TK9).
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
    C(disabled, DISABLED);
    C(hover, HOVER);
    C(pressed, PRESSED);
    C(selected, ROW_SELECTED);
    C(island, ISLAND);
    C(island_edge, ISLAND_EDGE);
    C(privacy_edge, PRIVACY_EDGE);
    C(button_danger_hover, BUTTON_DANGER_HOVER);
#undef C
    look.ink = look.text | 0xFF000000u;
    look.radius_island = t->size[KUI_S_RADIUS_ISLAND];
    /* reduce motion: kui_app_follow zeroes every motion token (the person's
     * choice); the built-in fallback is not followed, so it is checked here */
    look.motion_long = desktop.choices.reduce_motion != 0 ? 0 : t->motion[KUI_M_LONG];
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
    look.dark = s->dark != 0 || s->high_contrast != 0;   /* high contrast: a black ground */
    look.high_contrast = s->high_contrast != 0;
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
        /* the person who needs high contrast keeps it even here */
        fill(look.high_contrast ? kui_theme_builtin_high_contrast() : kui_theme_builtin());
        return;
    }
    struct kui_choices k = {
        .size = sizeof k, .dark = look.dark, .accent = s->accent, .scale = 100,
        .text_size = 100, .reduce_motion = s->reduce_motion != 0,
        .focus_always = s->focus_always != 0, .week_start = s->week_start,
        .date_format = s->date_format, .temperature = s->temperature,
        .high_contrast = look.high_contrast,
    };
    if (kui_app_follow(look_app, &k, kui_system_theme(k.dark)) < 0) {
        look.dark = true;
        fill(look.high_contrast ? kui_theme_builtin_high_contrast() : kui_theme_builtin());
        return;
    }
    fill(kui_get_theme(kui_app_ui(look_app)));
}

uint32_t shell_tint(uint32_t alpha)
{
    if (look.high_contrast)
        return (alpha & 0xFFu) < 0x60 ? (look.hover | 0xFF000000u) : look.ink;
    return (look.ink & 0x00FFFFFFu) | ((alpha & 0xFFu) << 24);
}

uint32_t shell_line(uint32_t alpha)
{
    return look.high_contrast ? (look.separator | 0xFF000000u) : shell_tint(alpha);
}

uint32_t shell_track(uint32_t alpha)
{
    return look.high_contrast ? (look.slider_track | 0xFF000000u) : shell_tint(alpha);
}

enum shell_state shell_state_of(bool hot, bool down)
{
    return hot ? (down ? SHELL_PRESSED : SHELL_HOVER) : SHELL_REST;
}

uint32_t shell_state_face(enum shell_state st, uint32_t alpha)
{
    if (!look.high_contrast)
        return shell_tint(alpha);
    switch (st) {
    case SHELL_HOVER:    return look.hover | 0xFF000000u;
    case SHELL_PRESSED:  return look.pressed | 0xFF000000u;
    case SHELL_SELECTED: return look.selected | 0xFF000000u;
    case SHELL_REST:     break;
    }
    return 0;
}

uint32_t shell_state_ink(enum shell_state st, uint32_t ink)
{
    return look.high_contrast && st == SHELL_SELECTED ? look.on_accent : ink;
}

void shell_round_state(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                       enum shell_state st, uint32_t alpha, bool edged)
{
    uint32_t face = shell_state_face(st, alpha);
    if ((face >> 24) != 0)
        gfx_fill_round_rect(s, r, radius, face);
    else if (edged && look.high_contrast)
        gfx_draw_round_rect(s, r, radius, 1, look.flyout_edge | 0xFF000000u);
}

void shell_circle_state(struct gfx_surface *s, float cx, float cy, float radius,
                        enum shell_state st, uint32_t alpha, bool edged)
{
    uint32_t face = shell_state_face(st, alpha);
    if ((face >> 24) != 0)
        gfx_fill_circle(s, cx, cy, radius, face);
    else if (edged && look.high_contrast)
        gfx_draw_circle(s, cx, cy, radius - 0.5f, 1.0f, look.flyout_edge | 0xFF000000u);
}
