/*
 * page_appearance.c - Appearance: how windows look, and the desktop's
 * layout.
 *
 * How windows look (K481): the system-wide choices of the "system"
 * domain (system_prefs.h, res/defaults/system.conf) - the theme (dark,
 * light, or automatic by the hour, with the two hours), the accent colour
 * and the size. The desktop reads them again every two seconds and tells
 * every window; windows made with the toolkit (kui) restyle at once, the
 * others when they move to it (PLAN.md K483).
 *
 * The layout: settings of the desktop (domain "desktop",
 * res/defaults/desktop.conf):
 *
 *   layout.style        "pantheon": a thin panel along the top
 *                       "classic":  a Windows 7 taskbar along the bottom
 *   layout.window_list  how the Pantheon panel lists the open apps:
 *                       "titles" (icons and titles) or "icons"
 *   launcher.show_pinned  the Applications launcher's Pinned list at its
 *                       right (bool, on by default); the launcher itself
 *                       keeps launcher.view ("grid" or "list")
 *
 * Writing them is all it takes: the desktop reads its settings again
 * every two seconds (desktop/main.c) and rebuilds itself. The choice is
 * shown as two "radio cards", each with a small drawing of that desktop,
 * as macOS shows Light and Dark.
 */
#include "settingsapp.h"
#include "kui/theme.h"

enum { ID_STYLE = 1, ID_WINDOW_LIST, ID_THEME, ID_LIGHT_FROM, ID_DARK_FROM, ID_ACCENT,
       ID_SCALE, ID_PINNED };

static const char *const accent_titles[SYSTEM_ACCENT_COUNT] = {
    "Blue", "Purple", "Pink", "Red", "Orange", "Green", "Teal", "Graphite",
};
_Static_assert(SYSTEM_ACCENT_COUNT == KUI_ACCENT_COUNT, "one accent list");

static bool pantheon(void)
{
    return strcmp(settings_get_string(app.desktop, "layout", "style", "pantheon"),
                  "classic") != 0;
}

static bool icons_only(void)
{
    return strcmp(settings_get_string(app.desktop, "layout", "window_list", "titles"),
                  "icons") == 0;
}

static bool pinned_shown(void)
{
    return settings_get_bool(app.desktop, "launcher", "show_pinned", true);
}

static void enter(void)
{
}

/* A tiny desktop: wallpaper, a window, and the panel or the taskbar. */
static void draw_preview(struct gfx_surface *s, struct gfx_rect r, bool top_panel)
{
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, r));
    gfx_fill_gradient(s, r, gfx_rgb(0x1E, 0x2F, 0x6A), gfx_rgb(0x5E, 0x2C, 0x7C),
                      GFX_VERTICAL);
    gfx_fill_circle(s, (float)(r.x + r.w * 3 / 4), (float)(r.y + r.h / 3), (float)r.h / 3.0f,
                    gfx_rgba(0x6A, 0x8C, 0xFF, 0x30));
    /* A window. */
    struct gfx_rect win = gfx_rect_make(r.x + r.w / 5, r.y + r.h / 4, r.w * 3 / 5, r.h / 2);
    gfx_fill_round_rect(s, gfx_rect_inset(win, 1), 4, gfx_rgba(0, 0, 0, 0x50));
    gfx_fill_round_rect(s, win, 3, gfx_rgb(0x2C, 0x2C, 0x2C));
    gfx_fill_rect(s, gfx_rect_make(win.x, win.y + 3, win.w, 8), gfx_rgb(0x38, 0x38, 0x38));
    gfx_fill_round_rect(s, gfx_rect_make(win.x, win.y, win.w, 10), 3, gfx_rgb(0x38, 0x38, 0x38));
    gfx_fill_rect(s, gfx_rect_make(win.x + 6, win.y + 16, win.w / 3, 4),
                  gfx_rgba(0xFF, 0xFF, 0xFF, 0x50));
    gfx_fill_rect(s, gfx_rect_make(win.x + 6, win.y + 24, win.w / 2, 4),
                  gfx_rgba(0xFF, 0xFF, 0xFF, 0x30));
    if (top_panel) {
        /* Pantheon: a flat bar along the top - Applications on the left,
         * the clock in the middle, the power menu on the right. */
        struct gfx_rect bar = gfx_rect_make(r.x, r.y, r.w, 12);
        gfx_fill_rect(s, bar, gfx_rgba(0x14, 0x14, 0x14, 0xE8));
        gfx_fill_round_rect(s, gfx_rect_make(r.x + 3, r.y + 3, 22, 6), 3,
                            gfx_rgba(0xFF, 0xFF, 0xFF, 0x70));
        gfx_fill_round_rect(s, gfx_rect_make(r.x + 28, r.y + 3, 16, 6), 3,
                            gfx_rgba(0xFF, 0xFF, 0xFF, 0x30));
        gfx_fill_round_rect(s, gfx_rect_make(r.x + r.w / 2 - 10, r.y + 3, 20, 6), 3,
                            gfx_rgba(0xFF, 0xFF, 0xFF, 0x80));
        gfx_fill_circle(s, (float)(r.x + r.w - 8), (float)(r.y + 6), 2.5f,
                        gfx_rgba(0xFF, 0xFF, 0xFF, 0x90));
    } else {
        /* Classic: a glass taskbar along the bottom with the Start orb
         * and a few program buttons. */
        struct gfx_rect bar = gfx_rect_make(r.x, r.y + r.h - 14, r.w, 14);
        gfx_fill_rect(s, bar, gfx_rgba(0x16, 0x26, 0x3A, 0xE0));
        gfx_draw_hline(s, bar.x, bar.y, bar.w, gfx_rgba(0xFF, 0xFF, 0xFF, 0x40));
        gfx_fill_circle(s, (float)(r.x + 9), (float)(bar.y + 7), 5.0f, gfx_rgb(0x3C, 0x8C, 0xE0));
        for (int i = 0; i < 3; i++)
            gfx_fill_round_rect(s, gfx_rect_make(r.x + 19 + i * 16, bar.y + 3, 13, 8), 2,
                                gfx_rgba(0xFF, 0xFF, 0xFF, i == 0 ? 0x60 : 0x30));
        gfx_fill_rect(s, gfx_rect_make(r.x + r.w - 22, bar.y + 4, 16, 6),
                      gfx_rgba(0xFF, 0xFF, 0xFF, 0x50));
    }
    s->clip = saved;
    gfx_draw_round_rect(s, r, 4, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x20));
}

static void radio_card(struct gfx_surface *s, struct gfx_rect r, int value, bool selected,
                       const char *title, const char *text)
{
    bool hover = control_hovered(ID_STYLE, value);
    gfx_fill_round_rect(s, r, 10, hover && !selected ? gfx_rgb(0x38, 0x38, 0x38) : COLOR_CARD);
    gfx_draw_round_rect(s, r, 10, selected ? 2 : 1,
                        selected ? COLOR_ACCENT
                                 : hover ? gfx_rgba(0x90, 0x90, 0x90, 0xA0) : COLOR_CARD_BORDER);
    int32_t pw = r.w - 28;
    int32_t ph = pw * 10 / 16;
    struct gfx_rect preview = gfx_rect_make(r.x + 14, r.y + 14, pw, ph);
    draw_preview(s, preview, value == 0);
    if (selected)
        draw_check_badge(s, (float)(preview.x + preview.w - 12), (float)(preview.y + preview.h - 12),
                         9.0f);
    int32_t y = preview.y + preview.h + 10;
    gfx_draw_text_fit(s, fonts.bold, r.x + 16, y, title, r.w - 32, COLOR_TEXT);
    gfx_draw_text_wrapped(s, fonts.small,
                          gfx_rect_make(r.x + 16, y + fonts.bold->line_height + 2, r.w - 32, 34),
                          text, GFX_ALIGN_LEFT, COLOR_TEXT_2);
    if (control_focused(ID_STYLE, value) && controls.focus_visible)
        draw_focus_ring(s, r, 10);
    control_add(r, ID_STYLE, value, CONTROL_CHOICE, true);
}

/* "07:00 - 19:00" and the like: a light or dark span's first hour. */
static void hour_row(struct gfx_surface *s, struct gfx_rect row, int id, const char *label,
                     const char *detail, unsigned hour, bool enabled)
{
    draw_row(s, gfx_rect_make(row.x, row.y, row.w - 200, row.h), label, detail, NULL);
    int32_t bw = 34, right = row.x + row.w - 14, cy = row.y + row.h / 2;
    ui_button(s, gfx_rect_make(right - bw, cy - 15, bw, 30), id, 1, "+", BUTTON_NORMAL, enabled);
    char text[8];
    snprintf(text, sizeof text, "%02u:00", hour);
    gfx_draw_text_in(s, fonts.bold, gfx_rect_make(right - bw - 70, row.y, 70, row.h), text,
                     GFX_ALIGN_CENTER, enabled ? COLOR_TEXT : COLOR_DISABLED);
    ui_button(s, gfx_rect_make(right - 2 * bw - 70, cy - 15, bw, 30), id, -1, "-",
              BUTTON_NORMAL, enabled);
}

/* The accents: a row of coloured circles, the chosen one ringed and
 * checked. */
static int32_t accent_row(struct gfx_surface *s, int32_t x, int32_t y, int32_t w,
                          unsigned chosen)
{
    const int32_t d = 28, gap = 12;
    for (unsigned i = 0; i < SYSTEM_ACCENT_COUNT; i++) {
        struct gfx_rect r = gfx_rect_make(x + (int32_t)i * (d + gap), y, d, d);
        if (r.x + r.w > x + w)
            break;
        float cx = (float)r.x + d / 2.0f, cy = (float)r.y + d / 2.0f;
        bool hover = control_hovered(ID_ACCENT, (int)i);
        gfx_fill_circle(s, cx, cy, d / 2.0f - (hover ? 0.0f : 1.0f), kui_accent_swatch(i));
        if (i == chosen) {
            gfx_draw_circle(s, cx, cy, d / 2.0f + 3.0f, 2.0f, COLOR_TEXT);
            draw_check_badge(s, cx, cy, 7.0f);
        }
        if (control_focused(ID_ACCENT, (int)i) && controls.focus_visible)
            draw_focus_ring(s, gfx_rect_inset(r, -5), d / 2 + 5);
        control_add(r, ID_ACCENT, (int)i, CONTROL_CHOICE, true);
    }
    return y + d;
}

static int32_t draw_windows(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    struct system_prefs p;
    app_system_prefs(&p);
    bool automatic = p.theme == SYSTEM_THEME_AUTO;

    y = draw_heading(s, x, y, w, "Colours");
    /* The hours are always shown (search finds them), and take changes
     * only with Automatic, the one theme that reads them. */
    struct gfx_rect card = gfx_rect_make(x, y, w, 3 * ROW_H + 8);
    draw_card(s, card);
    static const char *const themes[] = { "Dark", "Light", "Automatic" };
    struct gfx_rect row = gfx_rect_make(x, y + 4, w, ROW_H);
    draw_row(s, gfx_rect_make(row.x, row.y, w - 290, row.h), "Theme",
             automatic ? "Light by day, dark in the evening" : "Dark or light windows", NULL);
    ui_segmented(s, x + w - 14, row.y + row.h / 2, ID_THEME, themes, 3, p.theme, true);
    row.y += ROW_H;
    draw_separator(s, x + 16, row.y, w - 32);
    hour_row(s, row, ID_LIGHT_FROM, "Light from", automatic ? NULL : "With Automatic",
             p.light_from, automatic);
    row.y += ROW_H;
    draw_separator(s, x + 16, row.y, w - 32);
    hour_row(s, row, ID_DARK_FROM, "Dark from",
             !automatic ? "With Automatic"
             : p.light_from == p.dark_from ? "The same hour: always dark" : NULL,
             p.dark_from, automatic);
    y += card.h + 12;

    y = draw_heading(s, x, y, w, "Accent colour");
    card = gfx_rect_make(x, y, w, 28 + 32);
    draw_card(s, card);
    accent_row(s, x + 20, y + 16, w - 160, p.accent);
    /* the chosen one by name (a colour alone says nothing to some) */
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x + w - 130, y, 116, card.h),
                     accent_titles[p.accent < SYSTEM_ACCENT_COUNT ? p.accent : 0],
                     GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    anchor_add("Accent colour", card);
    y += card.h + 12;

    y = draw_heading(s, x, y, w, "Size");
    card = gfx_rect_make(x, y, w, ROW_H + 8);
    draw_card(s, card);
    static const char *const scales[SYSTEM_SCALE_CHOICE_COUNT] = {
        "100%", "125%", "150%", "175%", "200%" };
    int chosen = 0;
    for (int i = 0; i < SYSTEM_SCALE_CHOICE_COUNT; i++)
        if (system_scale_choices[i] == p.scale)
            chosen = i;
    row = gfx_rect_make(x, y + 4, w, ROW_H);
    draw_row(s, gfx_rect_make(row.x, row.y, w - 320, row.h), "Window size",
             "Controls, text and spacing together", NULL);
    ui_segmented(s, x + w - 14, row.y + row.h / 2, ID_SCALE, scales, SYSTEM_SCALE_CHOICE_COUNT,
                 chosen, true);
    y += card.h + 12;
    return draw_note(s, x, y, w,
                     "Windows made with Kovalen UI change at once. The desktop's panel and the "
                     "apps not yet moved to it keep their dark look for now.") + 12;
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    bool is_pantheon = pantheon();

    y = draw_windows(s, x, y, w);

    y = draw_heading(s, x, y, w, "Desktop layout");
    int32_t gap = 16;
    int32_t card_w = (w - gap) / 2;
    if (card_w > 300)
        card_w = 300;
    int32_t card_h = (card_w - 28) * 10 / 16 + 14 + 10 + 13 + 2 + 34 + 10;
    radio_card(s, gfx_rect_make(x, y, card_w, card_h), 0, is_pantheon, "Pantheon",
               "A thin panel along the top: Applications, the open apps, the clock");
    radio_card(s, gfx_rect_make(x + card_w + gap, y, card_w, card_h), 1, !is_pantheon,
               "Classic", "A taskbar along the bottom with a Start menu, as in Windows 7");
    anchor_add("Desktop layout", gfx_rect_make(x, y, 2 * card_w + gap, card_h));
    y += card_h + 24;

    y = draw_heading(s, x, y, w, "Panel");
    struct gfx_rect card = gfx_rect_make(x, y, w, ROW_H + 8);
    draw_card(s, card);
    static const char *const labels[] = { "Icons and titles", "Icons only" };
    struct gfx_rect row = gfx_rect_make(x, y + 4, w, ROW_H);
    draw_row(s, gfx_rect_make(row.x, row.y, w - 260, row.h), "Open apps",
             is_pantheon ? "How the panel lists the apps that are open"
                         : "Only in the Pantheon layout",
             NULL);
    ui_segmented(s, x + w - 14, row.y + row.h / 2, ID_WINDOW_LIST, labels, 2,
                 icons_only() ? 1 : 0, is_pantheon);
    y += card.h + 12;

    y = draw_heading(s, x, y, w, "Applications launcher");
    card = gfx_rect_make(x, y, w, ROW_H + 8);
    draw_card(s, card);
    row = gfx_rect_make(x, y + 4, w, ROW_H);
    draw_row(s, gfx_rect_make(row.x, row.y, w - 80, row.h), "Pinned apps beside the apps",
             is_pantheon ? "A list of the apps you pinned, at the launcher's right"
                         : "Only in the Pantheon layout",
             NULL);
    ui_switch(s, x + w - 14, row.y + row.h / 2, ID_PINNED, pinned_shown(), is_pantheon);
    anchor_add("Applications launcher", card);
    y += card.h + 12;
    y = draw_note(s, x, y, w,
                  "The desktop shows a change within two seconds. You can also right-click "
                  "the panel or the taskbar to switch the layout.");
    return y - area.y;
}

/* An hour one step on (+1 / -1), round the clock. */
static uint8_t hour_step(uint8_t hour, int value)
{
    return (uint8_t)((hour + (value < 0 ? 23 : 1)) % 24);
}

static void activate_windows(int id, int value)
{
    struct system_prefs p;
    app_system_prefs(&p);
    struct system_prefs was = p;
    switch (id) {
    case ID_THEME:
        if (value >= SYSTEM_THEME_DARK && value <= SYSTEM_THEME_AUTO)
            p.theme = (uint8_t)value;
        break;
    case ID_LIGHT_FROM:
        if (p.theme == SYSTEM_THEME_AUTO)   /* only Automatic reads the hours */
            p.light_from = hour_step(p.light_from, value);
        break;
    case ID_DARK_FROM:
        if (p.theme == SYSTEM_THEME_AUTO)
            p.dark_from = hour_step(p.dark_from, value);
        break;
    case ID_ACCENT:
        if (value >= 0 && value < (int)SYSTEM_ACCENT_COUNT)
            p.accent = (uint8_t)value;
        break;
    case ID_SCALE:
        if (value >= 0 && value < SYSTEM_SCALE_CHOICE_COUNT)
            p.scale = (uint16_t)system_scale_choices[value];
        break;
    default:
        return;
    }
    if (memcmp(&p, &was, sizeof p) != 0)
        app_save_system(&p);
    app_redraw();
}

static void activate(int id, int value)
{
    if (id >= ID_THEME) {
        activate_windows(id, value);
        return;
    }
    if (id == ID_STYLE) {
        if ((value == 0) == pantheon())
            return;
        settings_set_string(app.desktop, "layout", "style", value == 0 ? "pantheon" : "classic");
        app_save_desktop();
    } else if (id == ID_WINDOW_LIST && pantheon()) {
        if ((value == 1) == icons_only())
            return;
        settings_set_string(app.desktop, "layout", "window_list", value == 1 ? "icons" : "titles");
        app_save_desktop();
    } else if (id == ID_PINNED && pantheon()) {
        settings_set_bool(app.desktop, "launcher", "show_pinned", !pinned_shown());
        app_save_desktop();
    }
    app_redraw();
}

const struct page page_appearance = {
    .name = "Appearance",
    .key = "appearance",
    .keywords = "Colours|Theme|Dark=Theme|Light=Theme|Automatic=Theme|Night=Theme|"
                "Light from|Dark from|Accent colour|Colour=Accent colour|Color=Accent colour|"
                "Size|Window size|Scale=Window size|Zoom=Window size|Bigger=Window size|"
                "Desktop layout|Pantheon=Desktop layout|Classic=Desktop layout|"
                "Taskbar=Desktop layout|Start menu=Desktop layout|Look=Desktop layout|"
                "Panel|Open apps|Icons only=Open apps|Icons and titles=Open apps|"
                "Window list=Open apps|Applications launcher|Pinned apps=Applications launcher|"
                "Start menu pins=Applications launcher",
    .icon = ICON_APPEARANCE,
    .enter = enter,
    .draw = draw,
    .activate = activate,
};
