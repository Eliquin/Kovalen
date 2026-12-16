/*
 * page_appearance.c - Appearance: the desktop's layout.
 *
 * Two settings of the desktop (domain "desktop", res/defaults/desktop.conf):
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

enum { ID_STYLE = 1, ID_WINDOW_LIST, ID_PINNED };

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

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    bool is_pantheon = pantheon();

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

static void activate(int id, int value)
{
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
    .keywords = "Desktop layout|Pantheon=Desktop layout|Classic=Desktop layout|"
                "Taskbar=Desktop layout|Start menu=Desktop layout|Look=Desktop layout|"
                "Panel|Open apps|Icons only=Open apps|Icons and titles=Open apps|"
                "Window list=Open apps|Applications launcher|Pinned apps=Applications launcher|"
                "Start menu pins=Applications launcher",
    .icon = ICON_APPEARANCE,
    .enter = enter,
    .draw = draw,
    .activate = activate,
};
