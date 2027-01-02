/*
 * page_appearance.c - Personalisation (once "Appearance"): how windows
 * look, and the desktop's layout. Its sub-page is Wallpaper.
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
 * shown as two cards, each with a small drawing of that desktop (a kui
 * custom element; pressing it chooses) and a radio button.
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

/* The preview's painter: `user` is 1 for Pantheon (the panel on top). */
static void paint_preview(void *user, struct gfx_surface *s, struct gfx_rect r,
                          const struct kui_theme *theme, uint32_t scale)
{
    (void)theme;
    (void)scale;
    draw_preview(s, r, user != NULL);
}

static const struct kui_painter preview_pantheon = { .paint = paint_preview, .user = (void *)1 };
static const struct kui_painter preview_classic = { .paint = paint_preview, .user = NULL };

/* A layout to choose: its picture (pressing it chooses too), a radio
 * button with its name, and a line about it. */
static void layout_card(kui_ui *ui, int value, bool selected, const char *title,
                        const char *text)
{
    kui_column(ui, KUI_KEY_N("layout", (uint64_t)value), .width = KUI_GROW, .max_width = 300,
               .gap = 8, .pad = KUI_EDGES(12), .radius = 10,
               .background = KUI_TOKEN(KUI_C_CARD),
               .border = KUI_TOKEN(selected ? KUI_C_ACCENT : KUI_C_CARD_BORDER)) {
        kui_custom(ui, .painter = value == 0 ? &preview_pantheon : &preview_classic,
                   .width = KUI_GROW, .height = KUI_FIXED(150), .msg = PMC(ID_STYLE, value),
                   .name = title);
        kui_radio(ui, title, .checked = selected, .msg = PMC(ID_STYLE, value));
        kui_text(ui, text, .flags = KUI_WRAP, .width = KUI_GROW,
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_2));
    }
}

/* "07:00": a light or dark span's first hour, typed or stepped. */
static void hour_row(kui_ui *ui, int id, const char *label, const char *detail, unsigned hour,
                     bool enabled)
{
    part_row_open(ui, label, detail);
    kui_time_picker(ui, .key = kui_key("ctl"), .name = label, .value = (int32_t)hour * 60,
                    .min = 0, .max = 23 * 60, .step = 60, .msg = PM(id),
                    .flags = enabled ? 0 : KUI_DISABLED);
    part_close(ui);
}

static void view_windows(kui_ui *ui)
{
    struct system_prefs p;
    app_system_prefs(&p);
    bool automatic = p.theme == SYSTEM_THEME_AUTO;

    part_heading(ui, "Colours");
    /* The hours are always shown (search finds them), and take changes
     * only with Automatic, the one theme that reads them. */
    part_card_open(ui, "colours");
    static const char *const themes[] = { "Dark", "Light", "Automatic" };
    part_choices(ui, "Theme",
                 automatic ? "Light by day, dark in the evening" : "Dark or light windows",
                 ID_THEME, themes, 3, p.theme, true);
    part_line(ui);
    hour_row(ui, ID_LIGHT_FROM, "Light from", automatic ? NULL : "With Automatic",
             p.light_from, automatic);
    part_line(ui);
    hour_row(ui, ID_DARK_FROM, "Dark from",
             !automatic ? "With Automatic"
             : p.light_from == p.dark_from ? "The same hour: always dark" : NULL,
             p.dark_from, automatic);
    part_close(ui);

    part_heading(ui, "Accent colour");
    part_card_open(ui, "accent");
    part_row_open(ui, "Accent", accent_titles[p.accent < SYSTEM_ACCENT_COUNT ? p.accent : 0]);
    uint32_t swatches[SYSTEM_ACCENT_COUNT];
    for (unsigned i = 0; i < SYSTEM_ACCENT_COUNT; i++)
        swatches[i] = kui_accent_swatch(i);
    kui_colours(ui, kui_key("ctl"), swatches, SYSTEM_ACCENT_COUNT,
                p.accent < SYSTEM_ACCENT_COUNT ? (int32_t)p.accent : 0, PM(ID_ACCENT), 0);
    part_close(ui);
    part_close(ui);

    part_heading(ui, "Size");
    part_card_open(ui, "size");
    static const char *const scales[SYSTEM_SCALE_CHOICE_COUNT] = {
        "100%", "125%", "150%", "175%", "200%" };
    int chosen = 0;
    for (int i = 0; i < SYSTEM_SCALE_CHOICE_COUNT; i++)
        if (system_scale_choices[i] == p.scale)
            chosen = i;
    part_choices(ui, "Window size", "Controls, text and spacing together", ID_SCALE, scales,
                 SYSTEM_SCALE_CHOICE_COUNT, chosen, true);
    part_close(ui);
    part_note(ui, "Every window changes at once; the desktop within two seconds.");
}

static void view(kui_ui *ui)
{
    bool is_pantheon = pantheon();

    view_windows(ui);

    /* The layout, the panel's list and the launcher are the person's
     * alone, as every control of the panel's own page (audit 17). */
    part_heading(ui, "Desktop layout");
    kui_row(ui, KUI_KEY("layouts"), .width = KUI_GROW, .gap = 16, .flags = KUI_PERSON_ONLY) {
        layout_card(ui, 0, is_pantheon, "Pantheon",
                    "A thin panel along the top: Applications, the open apps, the clock");
        layout_card(ui, 1, !is_pantheon, "Classic",
                    "A taskbar along the bottom with a Start menu, as in Windows 7");
    }

    part_heading(ui, "Panel");
    part_card_open_flags(ui, "panel", KUI_PERSON_ONLY);
    static const char *const labels[] = { "Icons and titles", "Icons only" };
    part_choices(ui, "Open apps",
                 is_pantheon ? "How the panel lists the apps that are open"
                             : "Only in the Pantheon layout",
                 ID_WINDOW_LIST, labels, 2, icons_only() ? 1 : 0, is_pantheon);
    part_close(ui);

    part_heading(ui, "Applications launcher");
    part_card_open_flags(ui, "launcher", KUI_PERSON_ONLY);
    part_switch(ui, "Pinned apps beside the apps",
                is_pantheon ? "A list of the apps you pinned, at the launcher's right"
                            : "Only in the Pantheon layout",
                ID_PINNED, pinned_shown(), is_pantheon);
    part_close(ui);
    part_note(ui, "The desktop shows a change within two seconds. You can also right-click "
                  "the panel or the taskbar to switch the layout.");
}

static void update_windows(int id, int choice, const struct kui_msg *m)
{
    struct system_prefs p;
    app_system_prefs(&p);
    struct system_prefs was = p;
    int64_t v = m->value;
    switch (id) {
    case ID_THEME:
        if (choice >= SYSTEM_THEME_DARK && choice <= SYSTEM_THEME_AUTO)
            p.theme = (uint8_t)choice;
        break;
    case ID_LIGHT_FROM:
        if (p.theme == SYSTEM_THEME_AUTO && v >= 0 && v < 24 * 60)  /* only Automatic reads it */
            p.light_from = (uint8_t)(v / 60);
        break;
    case ID_DARK_FROM:
        if (p.theme == SYSTEM_THEME_AUTO && v >= 0 && v < 24 * 60)
            p.dark_from = (uint8_t)(v / 60);
        break;
    case ID_ACCENT:
        if (v >= 0 && v < (int)SYSTEM_ACCENT_COUNT)
            p.accent = (uint8_t)v;
        break;
    case ID_SCALE:
        if (choice >= 0 && choice < SYSTEM_SCALE_CHOICE_COUNT)
            p.scale = (uint16_t)system_scale_choices[choice];
        break;
    default:
        return;
    }
    if (memcmp(&p, &was, sizeof p) != 0)
        app_save_system(&p);
}

static void update(int id, int choice, const struct kui_msg *m)
{
    /* ID_PINNED is numbered after the window choices but is the
     * desktop's: it once went to update_windows, which dropped it, so
     * the switch did nothing (audit 17). */
    if (id >= ID_THEME && id != ID_PINNED) {
        update_windows(id, choice, m);
        return;
    }
    if ((id == ID_STYLE || id == ID_WINDOW_LIST || id == ID_PINNED) &&
        app_refuse_agent(m, "the desktop's layout"))
        return;
    if (id == ID_STYLE) {
        if ((choice == 0) == pantheon())
            return;
        settings_set_string(app.desktop, "layout", "style", choice == 0 ? "pantheon" : "classic");
        app_save_desktop();
    } else if (id == ID_WINDOW_LIST && pantheon()) {
        if ((choice == 1) == icons_only())
            return;
        settings_set_string(app.desktop, "layout", "window_list",
                            choice == 1 ? "icons" : "titles");
        app_save_desktop();
    } else if (id == ID_PINNED && pantheon()) {
        if ((m->value != 0) == pinned_shown())
            return;
        settings_set_bool(app.desktop, "launcher", "show_pinned", m->value != 0);
        app_save_desktop();
    }
}

const struct page page_appearance = {
    .name = "Personalisation",
    .key = "personalisation",
    .aliases = "appearance|personalization",
    .keywords = "Appearance=Colours|Colours|Theme|Dark=Theme|Light=Theme|Automatic=Theme|"
                "Night=Theme|Light from|Dark from|Accent colour|Colour=Accent colour|"
                "Color=Accent colour|Size|Window size|Scale=Window size|Zoom=Window size|"
                "Bigger=Window size|Desktop layout|Pantheon=Desktop layout|"
                "Classic=Desktop layout|Taskbar=Desktop layout|Start menu=Desktop layout|"
                "Look=Desktop layout|Panel|Open apps|Icons only=Open apps|"
                "Icons and titles=Open apps|Window list=Open apps|Applications launcher|"
                "Pinned apps=Applications launcher|Start menu pins=Applications launcher",
    .icon = ICON_APPEARANCE,
    .view = view,
    .update = update,
};
