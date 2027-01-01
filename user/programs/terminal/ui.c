/*
 * ui.c - what the Terminal window shows, described for Kovalen UI (kui)
 * each frame from the state in app.h, and the painters of the parts kui
 * has no element for: the text, the tabs and the scroll bar.
 *
 *   .------------------------------------------------------------------.
 *   |  [ docs       x ] [ /       x ]  +                                 |  tab strip
 *   |------------------------------------------------------------------|
 *   |  alice@kovalen> ls                                              ||  text and
 *   |  ...                                                            ||  scroll bar
 *   |------------------------------------------------------------------|
 *   |  [ find...        ]  3 of 12   Aa  ^  v                       x  |  find bar
 *   '------------------------------------------------------------------'
 *
 * THE TEXT is one custom element. It takes the keyboard raw (the shell
 * gets the kernel's key events), follows the pointer and hears its size;
 * main.c does all of that. Its painter draws only the rows that changed:
 * view_update (view.c) works them out here, while the frame is described,
 * and they go to kui as the element's changed parts, so kui asks the
 * painter for those bands alone - typing a key draws one row.
 *
 * THE TABS are custom elements with names (the meaning tree reads them),
 * drawn as before: the active one cut out of the text's own background,
 * the others lit under the pointer, each with its x. The "+" is a kui
 * icon button. The scroll bar is look's, on the text's background.
 *
 * THE FIND BAR, the menu and Preferences are kui's own controls in the
 * system's look (DEFAULT_LOOK.md); the scheme previews are painted.
 *
 * Sizes are points (kui scales them), except the text: its cells are
 * the font's pixels.
 */
#include "app.h"
#include "clipboard.h"

#define STRIP_LEFT   6              /* points                               */
#define TAB_Y        4
#define TAB_H        30
#define FIND_COUNT_W 104
#define PREFS_W      560
#define PREFS_MARGIN 22
#define ROW_H        38
#define CARD_W       118
#define CARD_H       62

/* --------------------------------------------------------------- ids -- */

static kui_id page_id(void)
{
    return kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("terminal"));
}

static kui_id body_id(void)
{
    return kui_child_id(page_id(), kui_key("body"));
}

kui_id ui_text_id(void)
{
    return kui_child_id(body_id(), kui_key("text"));
}

kui_id ui_scroll_id(void)
{
    return kui_child_id(body_id(), kui_key("scroll"));
}

kui_id ui_find_field_id(void)
{
    return kui_child_id(kui_child_id(page_id(), kui_key("findbar")), kui_key("find"));
}

kui_id ui_tab_id(int index)
{
    kui_id strip = kui_child_id(page_id(), kui_key("strip"));
    return kui_child_id(strip, kui_key_n("tab", (uint64_t)index));
}

/* Points to pixels and back at the window's scale. */
static int32_t points(int32_t pixels)
{
    uint32_t scale = app.scale > 0 ? app.scale : 100;
    return (int32_t)((int64_t)pixels * 100 / scale);
}

/* The window's width in points (the text area's and the scroll bar's);
 * before the first layout, a typical one. */
static int32_t window_points_w(void)
{
    return app.area_w > 0 ? points(app.area_w) + SCROLLBAR_W : 720;
}

static int32_t window_points_h(void)
{
    struct tab *t = tabs_active(&app.tabs);
    int32_t bar = t != NULL && t->find_open ? FIND_BAR_H : 0;
    return app.area_h > 0 ? points(app.area_h) + TAB_STRIP_H + bar : 540;
}

/* ----------------------------------------------------------- the text -- */

static void paint_text(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    (void)theme;
    (void)scale;
    app.painted++;
    if (tabs_active(&app.tabs) == NULL) {
        gfx_fill_rect(s, r, 0xFF000000u | app.view.scheme->background);
        return;
    }
    view_paint(&app.view, s, r);
    if (app.flashing)                   /* the bell */
        gfx_fill_rect(s, r, gfx_rgba(0xFF, 0xFF, 0xFF, 0x30));
}

static struct kui_painter text_painter = { .paint = paint_text };

/* What changed in the text since its painter last ran: kept across the
 * frames described in between (kui may describe one twice: a new size),
 * so no band is lost. */
static void text_changes(struct tab *t)
{
    if (app.bands_for != app.painted) {
        app.band_count = 0;
        app.bands_all = false;
        app.bands_for = app.painted;
    }
    if (t == NULL || app.area_w <= 0 || app.area_h <= 0)
        return;
    struct gfx_rect bands[BANDS_MAX];
    bool all = false;
    size_t n = view_update(&app.view, gfx_rect_make(0, 0, app.area_w, app.area_h), t,
                           app_view_top(t), bands, BANDS_MAX, &all);
    if (all) {
        app.bands_all = true;           /* no parts: all of it, until painted */
        app.text_version++;
        return;
    }
    for (size_t i = 0; i < n; i++) {
        if (app.band_count < BANDS_MAX)
            app.bands[app.band_count++] = bands[i];
        else
            app.bands[BANDS_MAX - 1] = gfx_rect_union(app.bands[BANDS_MAX - 1], bands[i]);
    }
    if (n > 0)
        app.text_version++;
}

/* --------------------------------------------------------- scroll bar -- */

void ui_update_scrollbar(int32_t h)
{
    struct tab *t = tabs_active(&app.tabs);
    struct kui_scrollbar *sb = &app.scrollbar;
    sb->size = sizeof *sb;
    if (t == NULL || h <= 0) {
        sb->rect = gfx_rect_make(0, 0, 0, 0);
        sb->dragging = false;
        sb->hot = KUI_SCROLLBAR_NONE;
        return;
    }
    const struct grid *g = &t->grid;
    sb->rect = gfx_rect_make(0, 0, kui_scaled(SCROLLBAR_W, app.scale > 0 ? app.scale : 100), h);
    sb->across = false;
    uint64_t history = grid_top(g) - grid_oldest(g);
    sb->total = (int64_t)(history + (uint64_t)g->rows);
    sb->visible = g->rows;
    sb->page = g->rows > 1 ? g->rows - 1 : 1;   /* a page keeps a line, as PgUp does */
    uint64_t back = t->back > history ? history : t->back;
    sb->position = (int64_t)(history - back);
}

/* kui's bar (1.4), on the terminal's own ground. Its colours come from
 * the system theme that matches the ground - the dark one on a dark
 * scheme, the light one on a light scheme - so the thumb shows whichever
 * theme the person chose for the windows. */
static void paint_scrollbar(void *user, struct gfx_surface *s, struct gfx_rect r,
                            const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    uint32_t ground = app.view.scheme->background;
    gfx_fill_rect(s, r, 0xFF000000u | ground);
    if (gfx_rect_empty(app.scrollbar.rect))
        return;
    uint32_t luma = ((ground >> 16 & 0xFF) * 299 + (ground >> 8 & 0xFF) * 587 +
                     (ground & 0xFF) * 114) / 1000;
    bool dark_ground = luma < 128;
    bool dark_theme = (kui_theme_color(theme, KUI_C_WINDOW) & 0xFFFFFF) < 0x808080;
    const struct kui_theme *bar = dark_ground == dark_theme ? theme
                                                            : kui_system_theme(dark_ground);
    kui_scrollbar_paint(s, &app.scrollbar, r.x, r.y, bar, scale);
}

static struct kui_painter scroll_painter = { .paint = paint_scrollbar };

/* ------------------------------------------------------------ the tabs -- */

/* The x's square, in a tab w x h pixels (the label's band is the top
 * TAB_H points). */
static struct gfx_rect close_rect(int32_t w, uint32_t scale)
{
    int32_t size = kui_scaled(CLOSE_POINTS, scale), band = kui_scaled(TAB_H, scale);
    return gfx_rect_make(w - size - kui_scaled(6, scale), (band - size) / 2, size, size);
}

bool ui_tab_close_at(int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void)h;
    return gfx_rect_contains(close_rect(w, app.scale > 0 ? app.scale : 100), x, y);
}

static int tab_index_of[TABS_MAX];

static void cross(struct gfx_surface *s, struct gfx_rect r, uint32_t color, uint32_t scale)
{
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    float d = 4.0f * (float)scale / 100.0f, line = 1.5f * (float)scale / 100.0f;
    gfx_draw_line_smooth(s, cx - d, cy - d, cx + d, cy + d, line, color);
    gfx_draw_line_smooth(s, cx - d, cy + d, cx + d, cy - d, line, color);
}

static void paint_tab(void *user, struct gfx_surface *s, struct gfx_rect r,
                      const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    int i = *(const int *)user;
    if (i < 0 || i >= app.tabs.count)
        return;
    const struct tab *t = app.tabs.tabs[i];
    bool active = i == app.tabs.active;
    int32_t radius = kui_scaled(7, scale), band = kui_scaled(TAB_H, scale);
    struct gfx_rect face = gfx_rect_make(r.x, r.y, r.w, band);
    if (active) {
        /* Cut out of the page below: the text's background, joined to it
         * (the rounded corners only at the top). */
        gfx_fill_round_rect(s, gfx_rect_make(r.x, r.y, r.w, r.h + radius), radius,
                            0xFF000000u | app.view.scheme->background);
    } else {
        if (state & (KUI_ST_HOT | KUI_ST_PRESSED))
            gfx_fill_round_rect(s, face, radius,
                                kui_theme_color(theme, (state & KUI_ST_PRESSED) ? KUI_C_PRESSED
                                                                               : KUI_C_HOVER));
        /* Hairlines between inactive tabs. */
        if (i + 1 < app.tabs.count && i + 1 != app.tabs.active)
            gfx_fill_rect(s, gfx_rect_make(r.x + r.w + kui_scaled(1, scale) - 1,
                                           r.y + kui_scaled(8, scale), 1,
                                           band - kui_scaled(16, scale)),
                          kui_theme_color(theme, KUI_C_SEPARATOR));
    }
    bool hovered = app.tab_hot == i;
    bool show_close = active || hovered;
    int32_t close = kui_scaled(CLOSE_POINTS, scale);
    int32_t right = show_close ? close + kui_scaled(10, scale) : kui_scaled(8, scale);
    char label[64];
    tab_label(t, label, sizeof label);
    struct gfx_rect text = gfx_rect_make(r.x + kui_scaled(10, scale), r.y,
                                         r.w - kui_scaled(10, scale) - right, band);
    if (show_close)
        text.x += close / 2;            /* keep it centred between the edges */
    const struct gfx_font *f = kui_theme_font(theme, active && !t->ended ? KUI_F_STRONG
                                                                         : KUI_F_BODY, scale);
    uint32_t ink = t->ended ? kui_theme_color(theme, KUI_C_TEXT_3)
                 : kui_theme_color(theme, active ? KUI_C_TEXT : KUI_C_TEXT_2);
    if (text.w > 0)
        gfx_draw_text_in(s, f, text, label, GFX_ALIGN_CENTER, ink);
    if (show_close) {
        struct gfx_rect x = close_rect(r.w, scale);
        x.x += r.x;
        x.y += r.y;
        if (hovered && app.tab_close_hot)
            gfx_fill_round_rect(s, x, close / 2,
                                kui_theme_color(theme, app.tab_pressed == i ? KUI_C_PRESSED
                                                                            : KUI_C_HOVER));
        cross(s, x, kui_theme_color(theme, active ? KUI_C_TEXT_2 : KUI_C_TEXT_3), scale);
    }
}

static struct kui_painter tab_painters[TABS_MAX];

/* What a tab's picture depends on, hashed (FNV-1a): it is redrawn when
 * any of it changes. */
static uint64_t tab_version(int i, const char *label)
{
    uint64_t h = 0xcbf29ce484222325ull;
#define MIX(v) (h = (h ^ (uint64_t)(v)) * 0x100000001b3ull)
    for (const char *c = label; *c != '\0'; c++)
        MIX((unsigned char)*c);
    MIX(i == app.tabs.active);
    MIX(i + 1 == app.tabs.active);
    MIX(i + 1 < app.tabs.count);
    MIX(app.tabs.tabs[i]->ended);
    MIX(app.tab_hot == i);
    MIX(app.tab_hot == i && app.tab_close_hot);
    MIX(app.tab_pressed == i);
    MIX(app.view.scheme->background);
#undef MIX
    return h;
}

static void strip(kui_ui *ui)
{
    int count = app.tabs.count > 0 ? app.tabs.count : 1;
    int32_t room = window_points_w() - STRIP_LEFT - NEW_TAB_POINTS - 12;
    int32_t w = room / count;
    w = w > TAB_POINTS_MAX ? TAB_POINTS_MAX : w < TAB_POINTS_MIN ? TAB_POINTS_MIN : w;
    kui_row(ui, KUI_KEY("strip"), .width = KUI_GROW, .height = KUI_FIXED(TAB_STRIP_H),
            .pad = { .left = STRIP_LEFT, .top = TAB_Y }, .gap = 2,
            .background = KUI_TOKEN(KUI_C_TOOLBAR), .name = "Tabs") {
        for (int i = 0; i < app.tabs.count; i++) {
            char label[64];
            tab_label(app.tabs.tabs[i], label, sizeof label);
            tab_index_of[i] = i;
            tab_painters[i] = (struct kui_painter){ .paint_state = paint_tab,
                                                    .user = &tab_index_of[i],
                                                    .version = tab_version(i, label) };
            kui_custom(ui, KUI_KEY_N("tab", (uint64_t)i), .width = KUI_FIXED(w - 2),
                       .height = KUI_FIXED(TAB_STRIP_H - TAB_Y), .painter = &tab_painters[i],
                       .msg = MSG_TAB, .value = i, .flags = KUI_TRACK, .name = label,
                       .checked = i == app.tabs.active,
                       .tooltip = app.tabs.tabs[i]->grid.cwd[0] == '/'
                                      ? app.tabs.tabs[i]->grid.cwd : NULL);
        }
        kui_box(ui, .width = KUI_FIXED(2), .height = KUI_FIXED(TAB_H));
        kui_button(ui, "", KUI_KEY("new"), .variant = KUI_BUTTON_ICON, .mark = KUI_MARK_PLUS,
                   .width = KUI_FIXED(NEW_TAB_POINTS), .height = KUI_FIXED(TAB_H),
                   .msg = MSG_NEW_TAB, .name = "New tab", .tooltip = "New tab (Ctrl+Shift+T)",
                   .flags = app.tabs.count >= TABS_MAX ? KUI_DISABLED : 0);
        static const struct kui_painter none = { 0 };
        kui_custom(ui, KUI_KEY("empty"), .width = KUI_GROW, .height = KUI_GROW, .painter = &none,
                   .msg = MSG_STRIP, .flags = KUI_TRACK);
    }
}

/* ------------------------------------------------------------ find bar -- */

static void find_bar(kui_ui *ui, struct tab *t)
{
    char count[48];
    const char *query = t->find.query;
    bool warn = false;
    if (query[0] == '\0') {
        count[0] = '\0';
    } else if (t->find.count == 0) {
        strlcpy(count, "No matches", sizeof count);
        warn = true;
    } else if (t->find.current >= 0) {
        snprintf(count, sizeof count, "%ld of %zu%s", t->find.current + 1, t->find.count,
                 t->find.more ? "+" : "");
    } else {
        snprintf(count, sizeof count, "%zu%s found", t->find.count, t->find.more ? "+" : "");
    }
    int32_t field_w = window_points_w() - 280;
    field_w = field_w > 300 ? 300 : field_w < 120 ? 120 : field_w;
    bool any = t->find.count > 0;
    kui_separator(ui);
    kui_row(ui, KUI_KEY("findbar"), .width = KUI_GROW, .height = KUI_FIXED(FIND_BAR_H - 1),
            .pad = { .left = 10, .right = 10 }, .gap = 8, .align_y = KUI_CENTER,
            .background = KUI_TOKEN(KUI_C_TOOLBAR), .name = "Find") {
        /* one field for every tab: it shows the shown tab's query (kui
         * takes the program's text when it changes) */
        kui_field(ui, query, KUI_KEY("find"), .width = KUI_FIXED(field_w), .msg = MSG_FIND_TEXT,
                  .placeholder = "Find in the scrollback", .max_length = FIND_QUERY_MAX - 1,
                  .name = "Find");
        kui_text(ui, count, KUI_KEY("count"), .width = KUI_FIXED(FIND_COUNT_W),
                 .color = KUI_TOKEN(warn ? KUI_C_WARNING : KUI_C_TEXT_2));
        kui_tab(ui, "Aa", KUI_KEY("case"), .checked = t->find.match_case, .msg = MSG_FIND_CASE,
                .height = KUI_FIXED(30), .name = "Match case",
                .tooltip = "Match case");
        kui_row(ui, KUI_KEY("steps"), .gap = 2) {
            kui_button(ui, "", KUI_KEY("up"), .variant = KUI_BUTTON_ICON,
                       .mark = KUI_MARK_CHEVRON_UP, .width = KUI_FIXED(30),
                       .height = KUI_FIXED(30), .msg = MSG_FIND_UP, .name = "Previous match",
                       .tooltip = "The match above (Enter)", .flags = any ? 0 : KUI_DISABLED);
            kui_button(ui, "", KUI_KEY("down"), .variant = KUI_BUTTON_ICON,
                       .mark = KUI_MARK_CHEVRON_DOWN, .width = KUI_FIXED(30),
                       .height = KUI_FIXED(30), .msg = MSG_FIND_DOWN, .name = "Next match",
                       .tooltip = "The match below", .flags = any ? 0 : KUI_DISABLED);
        }
        kui_box(ui, .width = KUI_GROW);
        kui_button(ui, "", KUI_KEY("close"), .variant = KUI_BUTTON_ICON, .mark = KUI_MARK_CROSS,
                   .width = KUI_FIXED(30), .height = KUI_FIXED(30), .msg = MSG_FIND_CLOSE,
                   .name = "Close the find bar", .tooltip = "Close (Esc)");
    }
}

/* -------------------------------------------------------------- notice -- */

static void notice(kui_ui *ui)
{
    if (app.notice[0] == '\0' || app.area_w <= 0)
        return;
    const struct gfx_font *f = kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100);
    int32_t w = gfx_text_width(f, app.notice) + 32;
    int32_t room = points(app.area_w) - 20;
    if (w > room)
        w = room;
    int32_t x = (points(app.area_w) - w) / 2;
    int32_t y = TAB_STRIP_H + points(app.area_h) - 52;
    kui_layer(ui, KUI_KEY("notice"), .variant = KUI_LAYER_TOOLTIP, .placement = KUI_PLACE_AT,
              .at_x = kui_px(ui, x), .at_y = kui_px(ui, y), .width = KUI_FIXED(w),
              .height = KUI_FIXED(36), .align_x = KUI_CENTER,
              .align_y = KUI_CENTER) {
        kui_text(ui, app.notice, KUI_KEY("text"), .name = "Notice");
    }
}

/* ---------------------------------------------------------------- menu -- */

static void menu(kui_ui *ui)
{
    if (!app.menu_open)
        return;
    struct tab *t = tabs_active(&app.tabs);
    struct item { const char *label, *shortcut; enum command command; bool enabled; };
    struct item items[16];
    int n = 0;
#define ADD(l, s, c, e) (items[n++] = (struct item){ (l), (s), (c), (e) })
    ADD("Copy", "Ctrl+Shift+C", CMD_COPY, t != NULL && t->selected);
    ADD("Paste", "Ctrl+Shift+V", CMD_PASTE,
        t != NULL && !t->ended && t->shell >= 0 && (app.scene || clipboard_has(CLIPBOARD_TEXT)));
    ADD("Select All", "Ctrl+Shift+A", CMD_SELECT_ALL, t != NULL);
    ADD(NULL, NULL, 0, false);
    ADD("Find\xE2\x80\xA6", "Ctrl+Shift+F", CMD_FIND, t != NULL);
    ADD("Clear", NULL, CMD_CLEAR, t != NULL);
    ADD(NULL, NULL, 0, false);
    ADD("New Tab", "Ctrl+Shift+T", CMD_NEW_TAB, app.tabs.count < TABS_MAX);
    /* Only when the shell told us its folder (it does at every prompt). */
    if (t != NULL && t->grid.cwd[0] == '/')
        ADD("Open in Files", NULL, CMD_OPEN_FILES, app.scene || !wm_standalone());
    ADD(NULL, NULL, 0, false);
    ADD("Bigger Text", "Ctrl+=", CMD_FONT_BIGGER, app.prefs.font_size < PREFS_FONT_LARGE);
    ADD("Smaller Text", "Ctrl+-", CMD_FONT_SMALLER, app.prefs.font_size > PREFS_FONT_SMALL);
    ADD(NULL, NULL, 0, false);
    ADD("Preferences\xE2\x80\xA6", "Ctrl+,", CMD_PREFERENCES, true);
#undef ADD
    kui_menu(ui, .key = kui_key_n("menu", app.menu_generation), .msg = MSG_MENU,
             .placement = KUI_PLACE_AT, .at_x = app.menu_x, .at_y = app.menu_y,
             .width = KUI_FIXED(264), .name = "Terminal", .flags = KUI_PERSON_ONLY) {
        for (int i = 0; i < n; i++) {
            if (items[i].label == NULL) {
                kui_menu_separator(ui);
                continue;
            }
            kui_menu_item(ui, items[i].label, .key = kui_key_n("item", (uint64_t)items[i].command),
                          .msg = MSG_COMMAND, .value = (int32_t)items[i].command,
                          .detail = items[i].shortcut,
                          .flags = items[i].enabled ? 0 : KUI_DISABLED);
        }
    }
}

/* --------------------------------------------------------- preferences -- */

/* A scheme's preview: its background, a prompt and some coloured text. */
static void paint_card(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    int i = *(const int *)user;
    const struct scheme *sc = &schemes[i];
    bool on = i == scheme_index(app.prefs.scheme);
    int32_t radius = kui_scaled(8, scale);
    gfx_fill_round_rect(s, r, radius, 0xFF000000u | sc->background);
    if (on)
        gfx_draw_round_rect(s, r, radius, kui_scaled(2, scale) > 1 ? kui_scaled(2, scale) : 2,
                            kui_theme_color(theme, KUI_C_ACCENT));
    else
        gfx_draw_round_rect(s, r, radius, 1,
                            kui_theme_color(theme, (state & KUI_ST_HOT) ? KUI_C_TEXT_3
                                                                        : KUI_C_CARD_BORDER));
    /* (the focus ring is kui's) */
    const struct gfx_font *mono = gfx_font_get(GFX_FONT_MONO, kui_scaled(14, scale));
    int32_t x = r.x + kui_scaled(10, scale), y = r.y + kui_scaled(8, scale);
    x = gfx_draw_text(s, mono, x, y, "you", 0xFF000000u | sc->colors[10]);
    x = gfx_draw_text(s, mono, x, y, "> ", 0xFF000000u | sc->colors[10]);
    gfx_draw_text(s, mono, x, y, "ls", 0xFF000000u | sc->foreground);
    y += mono->line_height + kui_scaled(2, scale);
    x = gfx_draw_text(s, mono, r.x + kui_scaled(10, scale), y, "docs ",
                      0xFF000000u | sc->colors[12]);
    gfx_draw_text(s, mono, x, y, "a.txt", 0xFF000000u | sc->foreground);
    /* The bright colours (9-15), as little bars. */
    for (int k = 0; k < 7; k++)
        gfx_fill_rect(s, gfx_rect_make(r.x + kui_scaled(10 + k * 14, scale),
                                       r.y + r.h - kui_scaled(12, scale), kui_scaled(11, scale),
                                       kui_scaled(5, scale)),
                      0xFF000000u | sc->colors[9 + k]);
}

static int card_index_of[SCHEME_COUNT];
static struct kui_painter card_painters[SCHEME_COUNT];

/* One row: its label at the left, its control(s) at the right; the
 * caller adds the control and closes the row (kui_close). */
static void row_open(kui_ui *ui, const char *key, const char *label, bool off)
{
    kui_open(ui, KUI_ROW, KUI_P(.key = kui_key(key), .width = KUI_GROW,
                                .height = KUI_FIXED(ROW_H), .align_y = KUI_CENTER, .gap = 4));
    kui_text(ui, label, KUI_KEY("label"), .width = KUI_GROW,
             .color = KUI_TOKEN(off ? KUI_C_DISABLED : KUI_C_TEXT));
}

/* Segments: each one's message is base + its index. */
static void choices(kui_ui *ui, uint32_t base, const char *const *labels, int n, int current)
{
    kui_segmented(ui, KUI_KEY("choices")) {
        for (int i = 0; i < n; i++)
            kui_segment(ui, labels[i], KUI_KEY_N("c", (uint64_t)i), .msg = base + (uint32_t)i,
                        .checked = i == current);
    }
}

static void preferences(kui_ui *ui)
{
    if (!app.prefs_open)
        return;
    const struct prefs *p = &app.prefs;
    int32_t h = 64 + 24 + CARD_H + 30 + 9 * ROW_H + 8 + 32 + PREFS_MARGIN;
    int32_t w = PREFS_W < window_points_w() - 16 ? PREFS_W : window_points_w() - 16;
    /* Too short for them all: the settings scroll, and room is kept on
     * the right for the scroll bar, so it never covers a switch. */
    int32_t bar = 0;
    if (h > window_points_h() - 16) {
        h = window_points_h() - 16;
        bar = 12;
    }
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("prefs", app.prefs_generation), .msg = MSG_PREFS,
                              .width = KUI_FIXED(w), .height = KUI_FIXED(h),
                              .pad = { .left = PREFS_MARGIN, .top = 18, .right = PREFS_MARGIN,
                                       .bottom = PREFS_MARGIN },
                              .flags = KUI_PERSON_ONLY),
                    "Preferences");
    kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .height = KUI_GROW, .gap = 0) {
        /* The settings scroll when the window is too short for them all
         * (audit 17: the paste row made them taller than a 540-point
         * window); Close stays in view below. */
        kui_scroll(ui, KUI_KEY("settings"), .width = KUI_GROW, .height = KUI_GROW, .gap = 0,
                   .pad = { .right = (uint16_t)bar }) {
            kui_text(ui, "Colours", KUI_KEY("colours"), .width = KUI_GROW, .height = KUI_FIXED(24));
            int32_t gap = (w - 2 * PREFS_MARGIN - bar - SCHEME_COUNT * CARD_W) / (SCHEME_COUNT - 1);
            if (gap < 4)
                gap = 4;
            int current = scheme_index(p->scheme);
            kui_row(ui, KUI_KEY("schemes"), .width = KUI_GROW, .gap = (uint16_t)gap) {
                for (int i = 0; i < SCHEME_COUNT; i++) {
                    card_index_of[i] = i;
                    card_painters[i] = (struct kui_painter){ .paint_state = paint_card,
                                                             .user = &card_index_of[i],
                                                             .version = (uint64_t)(current + 1) };
                    kui_column(ui, KUI_KEY_N("scheme", (uint64_t)i), .gap = 4) {
                        kui_custom(ui, KUI_KEY("card"), .width = KUI_FIXED(CARD_W),
                                   .height = KUI_FIXED(CARD_H), .painter = &card_painters[i],
                                   .msg = MSG_SCHEME_0 + (uint32_t)i, .flags = KUI_FOCUSABLE,
                                   .name = schemes[i].name, .checked = i == current);
                        kui_text(ui, schemes[i].name, KUI_KEY("name"), .width = KUI_FIXED(CARD_W),
                                 .text_align = KUI_CENTER,
                                 .font = KUI_FONT(i == current ? KUI_F_STRONG : KUI_F_CAPTION),
                                 .color = KUI_TOKEN(i == current ? KUI_C_TEXT : KUI_C_TEXT_2));
                    }
                }
            }
            kui_box(ui, .height = KUI_FIXED(8));

            static const char *const sizes[] = { "14", "16" };
            row_open(ui, "size", "Text size", false);
                choices(ui, MSG_FONT_0, sizes, 2, p->font_size == PREFS_FONT_LARGE);
            kui_close(ui);

            /* in enum cursor_shape's order */
            static const char *const shapes[] = { "Block", "Bar", "Underline" };
            row_open(ui, "cursor", "Cursor", false);
                choices(ui, MSG_CURSOR_0, shapes, 3, (int)p->cursor);
            kui_close(ui);

            row_open(ui, "blink", "Cursor blinks", false);
                kui_switch(ui, "", KUI_KEY("on"), .checked = p->cursor_blink, .msg = MSG_PREF_BLINK,
                           .name = "Cursor blinks");
            kui_close(ui);

            static const char *const lengths[] = { "1000", "2000", "5000", "10000" };
            int length_index = 0;
            for (int i = 0; i < PREFS_SCROLLBACK_CHOICES; i++)
                if (prefs_scrollback_choices[i] == p->scrollback)
                    length_index = i;
            row_open(ui, "scrollback", "Scrollback (lines per tab)", false);
                choices(ui, MSG_SCROLLBACK_0, lengths, PREFS_SCROLLBACK_CHOICES, length_index);
            kui_close(ui);

            row_open(ui, "flash", "Bell flashes the window", false);
                kui_switch(ui, "", KUI_KEY("on"), .checked = p->bell_flash, .msg = MSG_PREF_FLASH,
                           .name = "Bell flashes the window");
            kui_close(ui);

            row_open(ui, "sound",
                     app.has_audio ? "Bell plays a sound" : "Bell plays a sound (no sound device)",
                     !app.has_audio);
                kui_switch(ui, "", KUI_KEY("on"), .checked = p->bell_sound && app.has_audio,
                           .msg = MSG_PREF_SOUND, .name = "Bell plays a sound",
                           .flags = app.has_audio ? 0 : KUI_DISABLED,
                           .tooltip = app.has_audio ? NULL : "There is no sound device.");
            kui_close(ui);

            row_open(ui, "copy", "Copy text as soon as it is selected", false);
                kui_switch(ui, "", KUI_KEY("on"), .checked = p->copy_on_select,
                           .msg = MSG_PREF_COPY_SELECT,
                           .name = "Copy text as soon as it is selected");
            kui_close(ui);

            row_open(ui, "paste", "Ask before pasting several lines or a lot of text", false);
                kui_switch(ui, "", KUI_KEY("on"), .checked = p->paste_warning,
                           .msg = MSG_PREF_PASTE_ASK,
                           .name = "Ask before pasting several lines or a lot of text");
            kui_close(ui);

            /* in enum right_click's order */
            static const char *const clicks[] = { "Menu", "Copy & Paste" };
            row_open(ui, "right", "Right-click", false);
                choices(ui, MSG_CLICK_0, clicks, 2, (int)p->right_click);
            kui_close(ui);
        }

        kui_box(ui, .height = KUI_FIXED(8));
        kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW) {
            kui_box(ui, .width = KUI_GROW);
            kui_button(ui, "Close", KUI_KEY("close"), .variant = KUI_BUTTON_PRIMARY,
                       .msg = MSG_PREFS);
        }
    }
    kui_close(ui);
}

/* ------------------------------------------------------ paste question -- */

/* Audit 17 F3: text with several lines, or a lot of it, is asked about
 * before it reaches the shell (each line runs as a command as it
 * arrives), as Windows Terminal does. It shows how much and the first
 * lines; Paste is the person's alone, Cancel and Esc anyone's. */
static void paste_question(kui_ui *ui)
{
    if (app.paste_tab == NULL || app.paste_text == NULL)
        return;
    static char preview[PASTE_PREVIEW_LINES * (PASTE_PREVIEW_COLUMNS + 4) + 1];
    paste_preview(app.paste_text, app.paste_length, preview, sizeof preview);
    char size[32], what[200];
    if (app.paste_length < 1024)
        snprintf(size, sizeof size, "%zu bytes", app.paste_length);
    else
        snprintf(size, sizeof size, "%zu KB", (app.paste_length + 1023) / 1024);
    if (app.paste_lines > 1)
        snprintf(what, sizeof what, "This text has %u lines (%s). Each line runs as a command "
                 "as soon as it reaches the shell.", (unsigned)app.paste_lines, size);
    else
        snprintf(what, sizeof what, "This is a lot of text (%s). It goes to the shell as if "
                 "typed.", size);
    int32_t w = 480 < window_points_w() - 16 ? 480 : window_points_w() - 16;
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("paste", app.paste_generation),
                              .msg = MSG_PASTE_NO, .width = KUI_FIXED(w),
                              .pad = { .left = PREFS_MARGIN, .top = 18, .right = PREFS_MARGIN,
                                       .bottom = PREFS_MARGIN },
                              .flags = KUI_PERSON_ONLY),
                    "Paste into the shell?");
    kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .gap = 10) {
        kui_text(ui, what, KUI_KEY("what"), .width = KUI_GROW, .flags = KUI_WRAP);
        kui_text(ui, preview, KUI_KEY("preview"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_2),
                 .name = "The text's first lines");
        if (app.paste_lines > PASTE_PREVIEW_LINES) {
            char more[64];
            snprintf(more, sizeof more, "... and %u more lines.",
                     (unsigned)(app.paste_lines - PASTE_PREVIEW_LINES));
            kui_text(ui, more, KUI_KEY("more"), .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
        kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .gap = 8) {
            kui_box(ui, .width = KUI_GROW);
            kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = MSG_PASTE_NO);
            kui_button(ui, "Paste", KUI_KEY("yes"), .variant = KUI_BUTTON_PRIMARY,
                       .msg = MSG_PASTE_YES, .flags = KUI_PERSON_ONLY);
        }
    }
    kui_close(ui);
}

kui_id ui_paste_yes_id(void)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    id = kui_child_id(id, kui_key_n("paste", app.paste_generation));
    id = kui_child_id(id, kui_key("content"));
    id = kui_child_id(id, kui_key("buttons"));
    return kui_child_id(id, kui_key("yes"));
}

/* ---------------------------------------------------------------- view -- */

static bool same_colors(const struct scheme *a, const struct scheme *b)
{
    return memcmp(a->colors, b->colors, sizeof a->colors) == 0 &&
           a->foreground == b->foreground && a->background == b->background &&
           a->cursor == b->cursor && a->selection == b->selection && a->match == b->match &&
           a->match_current == b->match_current && a->selection_text == b->selection_text;
}

/* High contrast (TK9, K582): while the person has it on, the text's
 * ground, default text, cursor, selection and find marks are the theme's
 * tokens (scheme_for_contrast); off, the chosen scheme is back. Only a
 * real change redraws the text (view_set_scheme forgets what is shown). */
static void follow_contrast(kui_ui *ui)
{
    const struct scheme *chosen = scheme_find(app.prefs.scheme);
    if (!kui_high_contrast(ui)) {
        if (app.view.scheme != chosen)
            view_set_scheme(&app.view, chosen);
        return;
    }
    struct scheme want;
    scheme_for_contrast(chosen, kui_get_theme(ui), &want);
    if (app.view.scheme == &app.contrast && same_colors(&want, &app.contrast))
        return;
    app.contrast = want;
    view_set_scheme(&app.view, &app.contrast);
}

void terminal_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    app.scale = kui_scale(ui);
    follow_contrast(ui);
    struct tab *t = tabs_active(&app.tabs);
    /* The cursor shows the keyboard is here: the window is the active one
     * and the text has the keys (not the find field, not a pop-up). */
    app.view.focused = app.focused && kui_focused(ui) == ui_text_id() && !app.menu_open &&
                       !app.prefs_open;
    text_changes(t);
    ui_update_scrollbar(app.area_h);
    text_painter.version = app.text_version;
    scroll_painter.version = (uint64_t)app.scrollbar.position * 1000003u ^
                             (uint64_t)app.scrollbar.total * 7919u ^
                             (uint64_t)app.scrollbar.hot << 1 ^ (uint64_t)app.scrollbar.dragging ^
                             (uint64_t)app.view.scheme->background << 20;

    /* The person's alone, all of it (audit 17 F4; app.h). */
    kui_column(ui, KUI_KEY("terminal"), .width = KUI_GROW, .height = KUI_GROW,
               .flags = KUI_PERSON_ONLY) {
        strip(ui);
        kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW) {
            kui_custom(ui, KUI_KEY("text"), .width = KUI_GROW, .height = KUI_GROW,
                       .painter = &text_painter, .msg = MSG_TEXT, .name = "Terminal",
                       .flags = KUI_FOCUSABLE | KUI_RAW_KEYS | KUI_TRACK | KUI_TELL_SIZE,
                       .cursor = KUI_CURSOR_TEXT,
                       .changed = app.band_count > 0 && !app.bands_all ? app.bands : NULL,
                       .changed_count = app.bands_all ? 0 : app.band_count);
            kui_custom(ui, KUI_KEY("scroll"), .width = KUI_FIXED(SCROLLBAR_W),
                       .height = KUI_GROW, .painter = &scroll_painter, .msg = MSG_SCROLL,
                       .flags = KUI_TRACK, .name = "Scroll back");
        }
        if (t != NULL && t->find_open)
            find_bar(ui, t);
    }
    notice(ui);
    menu(ui);
    preferences(ui);
    paste_question(ui);
}
