/*
 * chrome.c - everything in the Terminal's window that is not the text:
 * the tab strip, the find bar, the scroll bar and the short notices.
 *
 *   .------------------------------------------------------------------.
 *   |  [ docs       x ] [ /       x ]  +                                 |  tab strip
 *   |------------------------------------------------------------------|
 *   |  alice@learnos> ls                                              ||  text and
 *   |  ...                                                            ||  scroll bar
 *   |------------------------------------------------------------------|
 *   |  [ find...        ]  3 of 12   Aa  ^  v                       x  |  find bar
 *   '------------------------------------------------------------------'
 *
 * Flat, in the look of the other apps (look/look.h): the strip and the
 * bar are the tool-bar grey; the active tab is cut out of the text's own
 * background, so it reads as the front of the page below it; the rest
 * light up with the faint pill under the pointer.
 *
 * The same functions give the rectangles for drawing and for hit-testing
 * (chrome_hit), so a click always lands on what was drawn there.
 */
#include "app.h"

#define TAB_H        30
#define TAB_Y        4
#define TAB_MAX_W    220
#define TAB_MIN_W    56
#define STRIP_LEFT   6
#define CLOSE_SIZE   20
#define BUTTON_SIZE  30

static struct gfx_surface *surface(void)
{
    return wm_window_surface(app.window);
}

/* ----------------------------------------------------------- layout -- */

static int32_t tab_width(void)
{
    int32_t room = surface()->width - STRIP_LEFT - BUTTON_SIZE - 12;
    int count = app.tabs.count > 0 ? app.tabs.count : 1;
    int32_t w = room / count;
    return w > TAB_MAX_W ? TAB_MAX_W : w < TAB_MIN_W ? TAB_MIN_W : w;
}

struct gfx_rect chrome_tab_rect(int index)
{
    int32_t w = tab_width();
    return gfx_rect_make(STRIP_LEFT + index * w, TAB_Y, w - 2, TAB_H);
}

struct gfx_rect chrome_tab_close_rect(int index)
{
    struct gfx_rect t = chrome_tab_rect(index);
    return gfx_rect_make(t.x + t.w - CLOSE_SIZE - 6, t.y + (t.h - CLOSE_SIZE) / 2, CLOSE_SIZE,
                         CLOSE_SIZE);
}

struct gfx_rect chrome_new_tab_rect(void)
{
    int32_t x = STRIP_LEFT + app.tabs.count * tab_width() + 2;
    return gfx_rect_make(x, TAB_Y, BUTTON_SIZE, TAB_H);
}

struct gfx_rect chrome_find_bar(void)
{
    struct gfx_surface *s = surface();
    return gfx_rect_make(0, s->height - FIND_BAR_H, s->width, FIND_BAR_H);
}

struct gfx_rect chrome_find_field(void)
{
    struct gfx_rect bar = chrome_find_bar();
    int32_t w = bar.w - 280;
    w = w > 300 ? 300 : w < 120 ? 120 : w;
    return gfx_rect_make(10, bar.y + (bar.h - LOOK_FIELD_H) / 2, w, LOOK_FIELD_H);
}

/* The count ("3 of 12") goes between the field and the buttons. */
#define COUNT_W 104

struct gfx_rect chrome_find_case(void)
{
    struct gfx_rect f = chrome_find_field();
    return gfx_rect_make(f.x + f.w + 8 + COUNT_W, f.y, 40, BUTTON_SIZE);
}

struct gfx_rect chrome_find_up(void)
{
    struct gfx_rect c = chrome_find_case();
    return gfx_rect_make(c.x + c.w + 6, c.y, BUTTON_SIZE, BUTTON_SIZE);
}

struct gfx_rect chrome_find_down(void)
{
    struct gfx_rect u = chrome_find_up();
    return gfx_rect_make(u.x + u.w + 2, u.y, BUTTON_SIZE, BUTTON_SIZE);
}

struct gfx_rect chrome_find_close(void)
{
    struct gfx_rect bar = chrome_find_bar();
    return gfx_rect_make(bar.w - 10 - BUTTON_SIZE, bar.y + (bar.h - BUTTON_SIZE) / 2,
                         BUTTON_SIZE, BUTTON_SIZE);
}

static bool find_bar_shown(void)
{
    struct tab *t = tabs_active(&app.tabs);
    return t != NULL && t->find_open;
}

enum hot chrome_hit(int32_t x, int32_t y, int *index)
{
    *index = -1;
    if (y < TAB_STRIP_H) {
        for (int i = 0; i < app.tabs.count; i++) {
            if (gfx_rect_contains(chrome_tab_close_rect(i), x, y)) {
                *index = i;
                return HOT_TAB_CLOSE;
            }
            if (gfx_rect_contains(chrome_tab_rect(i), x, y)) {
                *index = i;
                return HOT_TAB;
            }
        }
        if (gfx_rect_contains(chrome_new_tab_rect(), x, y))
            return HOT_NEW_TAB;
        return HOT_STRIP;
    }
    if (find_bar_shown() && gfx_rect_contains(chrome_find_bar(), x, y)) {
        if (gfx_rect_contains(chrome_find_field(), x, y))
            return HOT_FIND_FIELD;
        if (gfx_rect_contains(chrome_find_case(), x, y))
            return HOT_FIND_CASE;
        if (gfx_rect_contains(chrome_find_up(), x, y))
            return HOT_FIND_UP;
        if (gfx_rect_contains(chrome_find_down(), x, y))
            return HOT_FIND_DOWN;
        if (gfx_rect_contains(chrome_find_close(), x, y))
            return HOT_FIND_CLOSE;
        return HOT_NONE;
    }
    if (!gfx_rect_empty(app.scrollbar.rect) && gfx_rect_contains(app.scrollbar.rect, x, y))
        return HOT_SCROLLBAR;
    return HOT_TEXT;
}

static unsigned flags_for(enum hot what, int index)
{
    unsigned flags = 0;
    if (app.hot == what && app.hot_index == index)
        flags |= LOOK_HOT;
    if (app.pressed == what && app.pressed_index == index)
        flags |= LOOK_DOWN;
    return flags;
}

/* -------------------------------------------------------- small icons -- */

static void draw_x(struct gfx_surface *s, struct gfx_rect r, uint32_t color)
{
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f, d = 4.0f;
    gfx_draw_line_smooth(s, cx - d, cy - d, cx + d, cy + d, 1.5f, color);
    gfx_draw_line_smooth(s, cx - d, cy + d, cx + d, cy - d, 1.5f, color);
}

static void draw_plus(struct gfx_surface *s, struct gfx_rect r, uint32_t color)
{
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f, d = 6.0f;
    gfx_draw_line_smooth(s, cx - d, cy, cx + d, cy, 1.6f, color);
    gfx_draw_line_smooth(s, cx, cy - d, cx, cy + d, 1.6f, color);
}

/* ------------------------------------------------------- the strip -- */

void chrome_draw_tabs(struct gfx_surface *s)
{
    struct gfx_rect strip = gfx_rect_make(0, 0, s->width, TAB_STRIP_H);
    gfx_set_clip(s, strip);
    gfx_fill_rect(s, strip, LOOK_TOOLBAR);
    uint32_t page = 0xFF000000u | app.view.scheme->background;
    const struct gfx_font *normal = look_font(LOOK_FONT_NORMAL);
    const struct gfx_font *bold = look_font(LOOK_FONT_BOLD);
    for (int i = 0; i < app.tabs.count; i++) {
        const struct tab *t = app.tabs.tabs[i];
        struct gfx_rect r = chrome_tab_rect(i);
        bool active = i == app.tabs.active;
        unsigned flags = flags_for(HOT_TAB, i);
        if (active) {
            /* Cut out of the page below: the text's background, joined to
             * it (the rounded corners only at the top). */
            gfx_fill_round_rect(s, gfx_rect_make(r.x, r.y, r.w, r.h + 12), 7, page);
        } else {
            look_hover(s, r, 7, flags);
            /* Hairlines between inactive tabs. */
            bool next_active = i + 1 == app.tabs.active;
            if (i + 1 < app.tabs.count && !next_active)
                look_separator_v(s, r.x + r.w + 1, r.y + 8, r.h - 16);
        }
        bool hovered = (app.hot == HOT_TAB || app.hot == HOT_TAB_CLOSE) && app.hot_index == i;
        bool show_close = active || hovered;
        int32_t right = show_close ? CLOSE_SIZE + 10 : 8;
        char label[64];
        tab_label(t, label, sizeof label);
        struct gfx_rect text = gfx_rect_make(r.x + 10, r.y, r.w - 10 - right, r.h);
        if (show_close)
            text.x += CLOSE_SIZE / 2;   /* keep it centred between the edges */
        if (text.w > 0 && t->ended)
            gfx_draw_text_in(s, normal, text, label, GFX_ALIGN_CENTER, LOOK_TEXT_3);
        else if (text.w > 0)
            gfx_draw_text_in(s, active ? bold : normal, text, label, GFX_ALIGN_CENTER,
                             active ? LOOK_TEXT : LOOK_TEXT_2);
        if (show_close) {
            struct gfx_rect x = chrome_tab_close_rect(i);
            look_hover(s, x, CLOSE_SIZE / 2, flags_for(HOT_TAB_CLOSE, i));
            draw_x(s, x, active ? LOOK_TEXT_2 : LOOK_TEXT_3);
        }
    }
    struct gfx_rect plus = chrome_new_tab_rect();
    unsigned plus_flags = flags_for(HOT_NEW_TAB, -1);
    if (app.tabs.count >= TABS_MAX)
        plus_flags = LOOK_OFF;
    look_hover(s, plus, 7, plus_flags);
    draw_plus(s, plus, plus_flags & LOOK_OFF ? LOOK_DISABLED : LOOK_TEXT_2);
    gfx_reset_clip(s);
}

/* --------------------------------------------------------- find bar -- */

void chrome_draw_find(struct gfx_surface *s)
{
    struct tab *t = tabs_active(&app.tabs);
    if (t == NULL || !t->find_open)
        return;
    struct gfx_rect bar = chrome_find_bar();
    gfx_set_clip(s, bar);
    gfx_fill_rect(s, bar, LOOK_TOOLBAR);
    look_separator(s, 0, bar.y, bar.w);

    const char *query = t->find.query;
    size_t length = strlen(query);
    look_field(s, chrome_find_field(), query, length, t->find_cursor, t->find_anchor,
               "Find in the scrollback", app.find_focus && app.focused ? LOOK_FOCUS : 0);

    char count[48];
    uint32_t ink = LOOK_TEXT_2;
    if (length == 0)
        count[0] = '\0';
    else if (t->find.count == 0) {
        strlcpy(count, "No matches", sizeof count);
        ink = LOOK_WARNING;
    } else if (t->find.current >= 0)
        snprintf(count, sizeof count, "%ld of %zu%s", t->find.current + 1, t->find.count,
                 t->find.more ? "+" : "");
    else
        snprintf(count, sizeof count, "%zu%s found", t->find.count, t->find.more ? "+" : "");
    struct gfx_rect f = chrome_find_field();
    gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL),
                     gfx_rect_make(f.x + f.w + 8, bar.y, COUNT_W, bar.h), count, GFX_ALIGN_LEFT,
                     ink);

    /* "Aa": match case, lit when on. */
    struct gfx_rect c = chrome_find_case();
    unsigned case_flags = flags_for(HOT_FIND_CASE, -1) | (t->find.match_case ? LOOK_ON : 0);
    look_tab(s, c, "Aa", case_flags);
    bool any = t->find.count > 0;
    struct gfx_rect up = chrome_find_up(), down = chrome_find_down();
    unsigned up_flags = any ? flags_for(HOT_FIND_UP, -1) : LOOK_OFF;
    unsigned down_flags = any ? flags_for(HOT_FIND_DOWN, -1) : LOOK_OFF;
    look_hover(s, up, 7, up_flags);
    look_hover(s, down, 7, down_flags);
    look_chevron(s, (float)up.x + (float)up.w / 2.0f, (float)up.y + (float)up.h / 2.0f, 0,
                 any ? LOOK_TEXT : LOOK_DISABLED);
    look_chevron(s, (float)down.x + (float)down.w / 2.0f, (float)down.y + (float)down.h / 2.0f,
                 1, any ? LOOK_TEXT : LOOK_DISABLED);
    struct gfx_rect x = chrome_find_close();
    look_hover(s, x, BUTTON_SIZE / 2, flags_for(HOT_FIND_CLOSE, -1));
    draw_x(s, x, LOOK_TEXT_2);
    gfx_reset_clip(s);
}

/* ------------------------------------------------------- scroll bar -- */

void chrome_update_scrollbar(void)
{
    struct tab *t = tabs_active(&app.tabs);
    struct gfx_rect area = app_text_area();
    struct look_scrollbar *sb = &app.scrollbar;
    if (t == NULL) {
        sb->rect = gfx_rect_make(0, 0, 0, 0);
        return;
    }
    const struct grid *g = &t->grid;
    sb->rect = gfx_rect_make(area.x + area.w, area.y, SCROLLBAR_W, area.h);
    sb->vertical = true;
    uint64_t history = grid_top(g) - grid_oldest(g);
    sb->total = (int64_t)(history + (uint64_t)g->rows);
    sb->visible = g->rows;
    uint64_t back = t->back > history ? history : t->back;
    sb->position = (int64_t)(history - back);
}

void chrome_draw_scrollbar(struct gfx_surface *s)
{
    struct look_scrollbar *sb = &app.scrollbar;
    if (gfx_rect_empty(sb->rect))
        return;
    gfx_set_clip(s, sb->rect);
    gfx_fill_rect(s, sb->rect, 0xFF000000u | app.view.scheme->background);
    sb->pressed = app.pressed == HOT_SCROLLBAR;
    if (app.hot != HOT_SCROLLBAR && !sb->pressed)
        sb->hot = LOOK_SCROLL_NONE;
    look_scrollbar_draw(s, sb);
    gfx_reset_clip(s);
}

/* ---------------------------------------------------------- notices -- */

void chrome_draw_notice(struct gfx_surface *s)
{
    if (app.notice[0] == '\0' || uptime_ms() >= app.notice_until)
        return;
    const struct gfx_font *f = look_font(LOOK_FONT_NORMAL);
    struct gfx_rect area = app_text_area();
    int32_t w = gfx_text_width(f, app.notice) + 32;
    if (w > area.w - 20)
        w = area.w - 20;
    struct gfx_rect r = gfx_rect_make(area.x + (area.w - w) / 2, area.y + area.h - 52, w, 36);
    gfx_reset_clip(s);
    look_flyout(s, r, 10);
    gfx_draw_text_in(s, f, gfx_rect_inset(r, -12), app.notice, GFX_ALIGN_CENTER, LOOK_TEXT);
}
