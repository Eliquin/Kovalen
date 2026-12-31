/*
 * page_desktop_icons.c - Personalisation > Desktop icons: how the icons
 * on the wallpaper are laid out (K1023, the owner's request of 30
 * December 2026: "a user to be able to choose the desktop icon size, the
 * distance from the left (or right) margin of the screen, the distance
 * from the top or bottom of the screen, the gap between the desktop
 * icons ... auto arrange or free arrange").
 *
 * WHAT IT SETS ([desktop-icons] in desktop.conf, desk_icons.h - the same
 * code the desktop reads them with, so the two can't disagree)
 *   the size            Small, Medium, Large, Extra large (32, 48, 64,
 *                       96 px at 100 %; the system scale multiplies it)
 *   where they start    the corner: top left, top right, bottom left,
 *                       bottom right; the first column stands at that
 *                       side, the first row at that edge
 *   the distances       from that side's and that edge's screen edge
 *                       (0-200 px), and between columns and rows
 *                       (0-100 px): the same for the second, third ...
 *                       column and row, a uniform grid
 *   the arrangement     Auto arrange (they always flow into the grid in
 *                       the sort order) or placed by the person, with
 *                       "Align icons to grid" (they snap to the nearest
 *                       cell) or not (they stay at the very pixel)
 *   Reset               every one of these back to Kovalen's layout (the
 *                       one of before this page: nothing changes for a
 *                       person who never opens it); the places the icons
 *                       stand in are kept
 * The preview at the top draws this screen with the panel where it is
 * and the grid's cells as they fall (desk_grid_make, the desktop's own
 * sum), and says how many icons fit. The desktop follows within two
 * seconds; its right-click View menu has the size and the two switches.
 *
 * THE PERSON AND AGENTS (docs/AI.md 3.1). Every control is named, and
 * the page's state is plain to read in the meaning tree (each control's
 * value, and the "Room on this screen" row). The size, the corner and
 * the distances are appearance, as the theme and the accent colour are:
 * an assistant the person let into Settings may change them, and the
 * person sees it at once and can undo it here. The arrangement switches
 * and Reset are the person's alone (KUI_PERSON_ONLY, and update() refuses
 * an agent's message again): Auto arrange and Align to grid move every
 * icon the person placed, and those places can't be brought back.
 */
#include "settingsapp.h"
#include "desk_icons.h"
#include "panel_items.h"

enum { ID_SIZE = 1, ID_START, ID_MARGIN_X, ID_MARGIN_Y, ID_GAP_X, ID_GAP_Y, ID_AUTO,
       ID_SNAP, ID_RESET };

#define CLASSIC_TASKBAR_H 40            /* desktop.h's TASKBAR_HEIGHT     */
#define PREVIEW_W         300

static void current(struct desk_icon_prefs *p)
{
    desk_icon_prefs_load(app.desktop, p);       /* NULL reads as the defaults */
}

/* The screen the preview and the count are for (a made-up one headless). */
static void screen_size(int32_t *w, int32_t *h)
{
    *w = app.screen_w > 0 ? app.screen_w : 1280;
    *h = app.screen_h > 0 ? app.screen_h : 720;
}

/* The work area the desktop gives the icons (layout.c, panel.c): the
 * screen less the Pantheon panel at its edge, or less the Classic
 * taskbar; an auto-hiding panel takes nothing. */
static void work_area_of(int32_t sw, int32_t sh, int32_t *x, int32_t *y, int32_t *w,
                         int32_t *h, enum panel_edge *edge, int32_t *thickness)
{
    *x = *y = 0;
    *w = sw;
    *h = sh;
    *edge = PANEL_EDGE_BOTTOM;
    *thickness = CLASSIC_TASKBAR_H;
    if (strcmp(settings_get_string(app.desktop, "layout", "style", "pantheon"), "classic") == 0) {
        *h = sh - CLASSIC_TASKBAR_H;
        return;
    }
    struct panel_shape s;
    panel_shape_read(&s, settings_get_string(app.desktop, "panel", "position", "top"),
                     settings_get_int(app.desktop, "panel", "height", PANEL_HEIGHT_DEFAULT),
                     settings_get_int(app.desktop, "panel", "width", PANEL_WIDTH_DEFAULT),
                     true, settings_get_bool(app.desktop, "panel", "autohide", false),
                     settings_get_int(app.desktop, "panel", "gap", PANEL_GAP_DEFAULT));
    *edge = s.edge;
    *thickness = panel_shape_thickness(&s);
    if (s.autohide)
        return;
    switch (s.edge) {
    case PANEL_EDGE_BOTTOM: *h = sh - *thickness; break;
    case PANEL_EDGE_LEFT:   *x = *thickness; *w = sw - *thickness; break;
    case PANEL_EDGE_RIGHT:  *w = sw - *thickness; break;
    default:                *y = *thickness; *h = sh - *thickness; break;
    }
}

/* The grid the desktop makes for `p` on this screen now. */
static void grid_for(const struct desk_icon_prefs *p, struct desk_grid *g)
{
    int32_t sw, sh, x, y, w, h, thickness;
    enum panel_edge edge;
    screen_size(&sw, &sh);
    work_area_of(sw, sh, &x, &y, &w, &h, &edge, &thickness);
    struct system_prefs sp;
    app_system_prefs(&sp);
    uint32_t scale = system_prefs_scale(sp.scale);
    /* The names' font as the desktop takes it (K1024, icons.c
     * label_font), so the room counted here is the desktop's. */
    const struct gfx_font *f = gfx_font_get(GFX_FONT_SANS, desk_label_px(p->size, scale));
    desk_grid_make(g, p, x, y, w, h, scale, 2 * f->line_height + 2);
}

/* The preview: the screen at a small scale - the plain wallpaper, the
 * panel or taskbar where it is, every cell of the grid faint and the
 * first ones (as many as a few icons) drawn as icons with their names. */
static void paint_preview(void *user, struct gfx_surface *s, struct gfx_rect r,
                          const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    (void)theme;
    (void)scale;
    struct desk_icon_prefs p;
    current(&p);
    int32_t sw, sh, ax, ay, aw, ah, thickness;
    enum panel_edge edge;
    screen_size(&sw, &sh);
    work_area_of(sw, sh, &ax, &ay, &aw, &ah, &edge, &thickness);
    struct desk_grid g;
    grid_for(&p, &g);
    struct gfx_rect saved = s->clip;
    gfx_fill_round_rect(s, r, 6, gfx_rgb(0x15, 0x15, 0x15));
    struct gfx_rect screen = gfx_rect_inset(r, 4);
    gfx_set_clip(s, gfx_rect_intersect(saved, screen));
    gfx_fill_gradient(s, screen, gfx_rgb(0x1B, 0x5A, 0x9C), gfx_rgb(0x0A, 0x24, 0x48),
                      GFX_VERTICAL);
    /* screen pixels to preview pixels: (v * screen.w / sw) */
#define PX(v) ((int32_t)((int64_t)(v) * screen.w / sw))
#define PY(v) ((int32_t)((int64_t)(v) * screen.h / sh))
    bool classic = strcmp(settings_get_string(app.desktop, "layout", "style", "pantheon"),
                          "classic") == 0;
    uint32_t bar = classic ? gfx_rgba(0x16, 0x26, 0x3A, 0xE8) : gfx_rgba(0x14, 0x14, 0x14, 0xE8);
    int32_t t = thickness;
    struct gfx_rect panel = edge == PANEL_EDGE_BOTTOM ? gfx_rect_make(0, sh - t, sw, t)
                          : edge == PANEL_EDGE_LEFT   ? gfx_rect_make(0, 0, t, sh)
                          : edge == PANEL_EDGE_RIGHT  ? gfx_rect_make(sw - t, 0, t, sh)
                                                      : gfx_rect_make(0, 0, sw, t);
    struct gfx_rect bar_r = gfx_rect_make(screen.x + PX(panel.x), screen.y + PY(panel.y),
                                          PX(panel.w) > 2 ? PX(panel.w) : 2,
                                          PY(panel.h) > 2 ? PY(panel.h) : 2);
    gfx_fill_rect(s, bar_r, bar);
    /* The cells (at most a few thousand tiny boxes). */
    int32_t shown = 0;
    for (int32_t c = 0; c < g.columns; c++)
        for (int32_t row = 0; row < g.rows; row++) {
            int32_t x, y;
            desk_grid_cell_screen(&g, c, row, &x, &y);
            struct gfx_rect cell = gfx_rect_make(screen.x + PX(x), screen.y + PY(y),
                                                 PX(g.cell_w) > 1 ? PX(g.cell_w) : 1,
                                                 PY(g.cell_h) > 1 ? PY(g.cell_h) : 1);
            bool icon = shown < 9;
            shown++;
            if (!icon) {
                gfx_fill_rect(s, cell, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
                continue;
            }
            int32_t ix = x + (g.cell_w - g.icon) / 2, iy = y + g.pad_top;
            struct gfx_rect pic = gfx_rect_make(screen.x + PX(ix), screen.y + PY(iy),
                                                PX(g.icon) > 2 ? PX(g.icon) : 2,
                                                PY(g.icon) > 2 ? PY(g.icon) : 2);
            gfx_fill_round_rect(s, pic, 2, gfx_rgba(0xF2, 0xC8, 0x5A, 0xF0));
            int32_t lw = PX(g.cell_w * 2 / 3) > 2 ? PX(g.cell_w * 2 / 3) : 2;
            gfx_fill_rect(s, gfx_rect_make(screen.x + PX(x + g.cell_w / 6),
                                           screen.y + PY(y + g.label_top + 4), lw,
                                           PY(6) > 1 ? PY(6) : 1),
                          gfx_rgba(0xFF, 0xFF, 0xFF, 0xB0));
        }
#undef PX
#undef PY
    s->clip = saved;
}

static struct kui_painter preview_painter = { .paint = paint_preview };

/* What changes the picture: the choices, the screen, the panel, the scale. */
static uint64_t preview_version(const struct desk_icon_prefs *p, const struct desk_grid *g)
{
    uint64_t h = 0xCBF29CE484222325ull;
    const int64_t parts[] = { p->size, p->start, p->margin_x, p->margin_y, p->gap_x, p->gap_y,
                              g->area_x, g->area_y, g->area_w, g->area_h, g->scale,
                              app.screen_w, app.screen_h,
                              strcmp(settings_get_string(app.desktop, "layout", "style",
                                                         "pantheon"), "classic") == 0 };
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        h ^= (uint64_t)parts[i];
        h *= 0x100000001B3ull;
    }
    return h | 1;
}

/* The words for a margin's row: the side the icons start from. */
static const char *side_word(const struct desk_icon_prefs *p)
{
    return desk_start_right(p->start) ? "right" : "left";
}

static const char *edge_word(const struct desk_icon_prefs *p)
{
    return desk_start_bottom(p->start) ? "bottom" : "top";
}

static void view(kui_ui *ui)
{
    struct desk_icon_prefs p;
    current(&p);
    struct desk_grid g;
    grid_for(&p, &g);
    bool can_save = app.desktop != NULL;
    uint32_t off = can_save ? 0 : KUI_DISABLED;
    uint32_t person = KUI_PERSON_ONLY | off;
    bool automatic = p.arrange == DESK_ARRANGE_AUTO;

    static const char *const corners[DESK_STARTS] = { "top left", "top right", "bottom left",
                                                      "bottom right" };
    char line[160];
    snprintf(line, sizeof line, "%s icons from the %s, %s", desk_icon_size_title(p.size),
             corners[p.start], automatic ? "arranged automatically"
             : p.snap ? "placed by you on the grid" : "placed by you anywhere");
    part_hero(ui, ICON_APPEARANCE, "Desktop icons", line, DOT_NONE);

    /* The preview and what fits. */
    int32_t sw, sh;
    screen_size(&sw, &sh);
    int32_t ph = (int32_t)((int64_t)(PREVIEW_W - 8) * sh / sw) + 8;
    preview_painter.version = preview_version(&p, &g);
    char room[96];
    snprintf(room, sizeof room, "%d columns, %d rows: room for %d icons", (int)g.columns,
             (int)g.rows, (int)(g.columns * g.rows));
    char sizes[96];
    snprintf(sizes, sizeof sizes, "Each icon %d px, its cell %d x %d px (at %u %% scale)",
             (int)g.icon, (int)g.cell_w, (int)g.cell_h, (unsigned)g.scale);
    kui_row(ui, .key = part_anchor_key("Preview"), .width = KUI_GROW, .gap = 20,
            .align_y = KUI_CENTER, .background = KUI_TOKEN(KUI_C_CARD),
            .border = KUI_TOKEN(KUI_C_CARD_BORDER), .radius = 8,
            .pad = { .left = 16, .right = 16, .top = 16, .bottom = 16 }, .name = "Preview") {
        kui_custom(ui, .painter = &preview_painter, .width = KUI_FIXED(PREVIEW_W),
                   .height = KUI_FIXED(ph), .name = "Preview of the desktop icons' grid");
        kui_column(ui, .width = KUI_GROW, .gap = 6) {
            kui_text(ui, "Room on this screen", .font = KUI_FONT(KUI_F_SUBTITLE));
            kui_text(ui, room, .key = kui_key("room"), .name = "Room on this screen",
                     .flags = KUI_WRAP, .width = KUI_GROW);
            kui_text(ui, sizes, .key = kui_key("sizes"), .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_3), .flags = KUI_WRAP, .width = KUI_GROW);
        }
    }

    part_heading(ui, "Icons");
    part_card_open(ui, "icons");
    part_row_open(ui, "Icon size", "The pictures grow with the system's size too");
    kui_segmented(ui, .key = kui_key("ctl"), .name = "Icon size", .flags = off) {
        for (int i = 0; i < DESK_ICON_SIZES; i++)
            kui_segment(ui, desk_icon_size_title((enum desk_icon_size)i),
                        KUI_KEY_N("s", (uint64_t)i),
                        .checked = i == (int)p.size, .msg = PMC(ID_SIZE, i), .flags = off);
    }
    part_close(ui);
    part_line(ui);
    part_row_open(ui, "Start from", "The corner the first icon stands in; the columns go "
                                    "towards the other side");
    kui_segmented(ui, .key = kui_key("ctl"), .name = "Start from", .flags = off) {
        for (int i = 0; i < DESK_STARTS; i++)
            kui_segment(ui, desk_icon_start_title((enum desk_icon_start)i),
                        KUI_KEY_N("c", (uint64_t)i), .checked = i == (int)p.start,
                        .msg = PMC(ID_START, i), .flags = off);
    }
    part_close(ui);
    part_close(ui);

    part_heading(ui, "Distances");
    part_card_open(ui, "distances");
    char label[64], name[64];
    snprintf(label, sizeof label, "From the %s edge", side_word(&p));
    snprintf(name, sizeof name, "Distance from the %s edge", side_word(&p));
    part_row_open(ui, label, "Pixels from the screen's edge to the first column, 0 to 200; "
                             "the panel is not counted");
    kui_spinbox(ui, .key = kui_key("ctl"), .name = name, .value = p.margin_x, .min = 0,
                .max = DESK_MARGIN_MAX, .step = 2, .msg = PM(ID_MARGIN_X), .flags = off);
    part_close(ui);
    part_line(ui);
    snprintf(label, sizeof label, "From the %s edge", edge_word(&p));
    snprintf(name, sizeof name, "Distance from the %s edge", edge_word(&p));
    part_row_open(ui, label, "Pixels from the screen's edge to the first row, 0 to 200");
    kui_spinbox(ui, .key = kui_key("ctl"), .name = name, .value = p.margin_y, .min = 0,
                .max = DESK_MARGIN_MAX, .step = 2, .msg = PM(ID_MARGIN_Y), .flags = off);
    part_close(ui);
    part_line(ui);
    part_row_open(ui, "Gap between columns", "Pixels, 0 to 100; the same between every two");
    kui_spinbox(ui, .key = kui_key("ctl"), .name = "Gap between columns", .value = p.gap_x,
                .min = 0, .max = DESK_GAP_MAX, .step = 1, .msg = PM(ID_GAP_X), .flags = off);
    part_close(ui);
    part_line(ui);
    part_row_open(ui, "Gap between rows", "Pixels, 0 to 100; the same between every two");
    kui_spinbox(ui, .key = kui_key("ctl"), .name = "Gap between rows", .value = p.gap_y,
                .min = 0, .max = DESK_GAP_MAX, .step = 1, .msg = PM(ID_GAP_Y), .flags = off);
    part_close(ui);
    part_close(ui);

    part_heading(ui, "Arrangement");
    part_card_open(ui, "arrangement");
    part_row_open(ui, "Auto arrange icons", "They always fill the grid in the sort order. Off, "
                                            "you put each one where you want it");
    kui_switch(ui, "", .key = kui_key("ctl"), .name = "Auto arrange icons",
               .checked = automatic, .msg = PM(ID_AUTO), .flags = person);
    part_close(ui);
    part_line(ui);
    part_row_open(ui, "Align icons to grid",
                  automatic ? "Auto arrange keeps them on the grid"
                            : "An icon you drop snaps to the nearest place of the grid. Off, "
                              "it stays exactly where you drop it");
    kui_switch(ui, "", .key = kui_key("ctl"), .name = "Align icons to grid",
               .checked = automatic || p.snap, .msg = PM(ID_SNAP),
               .flags = person | (automatic ? KUI_DISABLED : 0));
    part_close(ui);
    part_close(ui);

    part_heading(ui, "Start again");
    part_card_open(ui, "reset");
    part_row_open(ui, "Usual layout", "Medium icons from the top left, 10 px in, no gaps, "
                                      "placed by you on the grid; where they stand is kept");
    kui_button(ui, "Reset", .key = kui_key("ctl"), .name = "Reset the desktop icons' layout",
               .msg = PM(ID_RESET), .flags = person);
    part_close(ui);
    part_close(ui);
    part_note(ui, "The desktop follows within two seconds. Right-click the desktop and open "
                  "View for the size and the two switches. An assistant may change the size, "
                  "the corner and the distances; only you can change the arrangement or "
                  "reset it, as those move the icons you placed.");
}

/* Write the choices and save; the desktop follows. */
static void save(const struct desk_icon_prefs *p)
{
    if (desk_icon_prefs_write(app.desktop, p) < 0) {
        app_toast(true, "The desktop icons' layout could not be written.");
        return;
    }
    app_save_desktop();
}

static void update(int id, int choice, const struct kui_msg *m)
{
    if (app.desktop == NULL)
        return;
    bool persons = id == ID_AUTO || id == ID_SNAP || id == ID_RESET;
    if (persons && m->source != KUI_SOURCE_PERSON) {
        /* (kui refuses an agent's press first: KUI_PERSON_ONLY) */
        app_toast(true, "Only the person can change how the icons are arranged.");
        return;
    }
    struct desk_icon_prefs p, was;
    current(&p);
    was = p;
    int64_t v = m->value;
    switch (id) {
    case ID_SIZE:
        if (choice >= 0 && choice < DESK_ICON_SIZES)
            p.size = (enum desk_icon_size)choice;
        break;
    case ID_START:
        if (choice >= 0 && choice < DESK_STARTS)
            p.start = (enum desk_icon_start)choice;
        break;
    case ID_MARGIN_X: p.margin_x = desk_margin_clamp(v); break;
    case ID_MARGIN_Y: p.margin_y = desk_margin_clamp(v); break;
    case ID_GAP_X:    p.gap_x = desk_gap_clamp(v); break;
    case ID_GAP_Y:    p.gap_y = desk_gap_clamp(v); break;
    case ID_AUTO:     p.arrange = v != 0 ? DESK_ARRANGE_AUTO : DESK_ARRANGE_FREE; break;
    case ID_SNAP:
        if (p.arrange == DESK_ARRANGE_AUTO)
            return;                     /* greyed: a stale click */
        p.snap = v != 0;
        break;
    case ID_RESET:
        if (desk_icon_prefs_reset(app.desktop) < 0) {
            app_toast(true, "The desktop icons' layout could not be reset.");
            return;
        }
        if (app_save_desktop())
            app_toast(false, "The desktop icons are back to the usual layout.");
        return;
    default:
        return;
    }
    if (!desk_icon_prefs_same(&p, &was))
        save(&p);
}

const struct page page_desktop_icons = {
    .name = "Desktop icons",
    .key = "personalisation/desktop-icons",
    .aliases = "desktop-icons|icons|desktop",
    .keywords = "Icon size=Icons|Big icons=Icons|Small icons=Icons|Large icons=Icons|"
                "Start from=Icons|Right side=Icons|Bottom=Icons|Corner=Icons|"
                "Margin=Distances|Distance=Distances|Edge=Distances|Spacing=Distances|"
                "Gap=Distances|Icon spacing=Distances|Auto arrange=Arrangement|"
                "Align to grid=Arrangement|Snap=Arrangement|Free placement=Arrangement|"
                "Arrange icons=Arrangement|Reset icons=Start again|Grid=Preview",
    .icon = ICON_APPEARANCE,
    .view = view,
    .update = update,
};
