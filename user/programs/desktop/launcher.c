/*
 * launcher.c - the Pantheon layout's Applications launcher, as in
 * ByteShell's: a dark flyout under the panel's Applications button.
 *
 *   +------------------------------------------------+
 *   |  ( Q  Search apps                           )  |
 *   |                                                |
 *   |   [icon]    [icon]    [icon]    [icon]  [icon]  |
 *   |   Files    Notepad  Calculator  Terminal  ...    |
 *   |                                                |
 *   +------------------------------------------------+
 *
 * Every program in the catalog, as a grid of big icons. Typing searches
 * at once (names and descriptions); the arrows move through the grid,
 * Enter starts the chosen one, Esc clears the search or closes. When
 * nothing matches, Enter runs what was typed as a command - the Run box
 * without opening it.
 */
#include "desktop.h"

#define LAUNCHER_W  600
#define LAUNCHER_H  540
#define TILE_W      110
#define TILE_H      104
#define SEARCH_H    36
#define MARGIN      18

static struct {
    struct text_box search;
    int             shown[64];          /* apps[] indexes that match       */
    int             count;
    int             hover;              /* tile under the pointer, or -1   */
    int             pressed;
    int             selected;           /* tile under the keyboard          */
} lc;

static struct gfx_rect search_rect(void)
{
    struct gfx_rect p = popup.rect;
    return gfx_rect_make(p.x + MARGIN, p.y + MARGIN, p.w - 2 * MARGIN, SEARCH_H);
}

static int columns(void)
{
    int c = (popup.rect.w - 2 * MARGIN) / TILE_W;
    return c > 0 ? c : 1;
}

static struct gfx_rect tile_rect(int i)
{
    struct gfx_rect p = popup.rect;
    int c = columns();
    int32_t lead = p.x + (p.w - c * TILE_W) / 2;
    int32_t top = p.y + MARGIN + SEARCH_H + 16;
    return gfx_rect_make(lead + (i % c) * TILE_W, top + (i / c) * TILE_H, TILE_W, TILE_H);
}

/* The apps that match the search (all of them for no search). */
static void filter(void)
{
    lc.count = 0;
    int fit = ((popup.rect.h - MARGIN - SEARCH_H - 16 - 8) / TILE_H) * columns();
    for (int i = 0; i < app_count && lc.count < (int)(sizeof lc.shown / sizeof lc.shown[0]) &&
                    lc.count < fit; i++) {
        const struct app *a = &apps[i];
        if (lc.search.length > 0 && !text_contains(a->name, lc.search.text) &&
            !text_contains(a->description, lc.search.text) &&
            (a->program == NULL || !text_contains(a->program, lc.search.text)))
            continue;
        lc.shown[lc.count++] = i;
    }
    lc.hover = -1;
    lc.pressed = -1;
    lc.selected = lc.count > 0 ? 0 : -1;
    if (lc.search.length == 0)
        lc.selected = -1;           /* nothing chosen until the arrows are used */
}

static void draw_search(struct gfx_surface *s)
{
    struct gfx_rect r = search_rect();
    gfx_fill_round_rect(s, r, 8, gfx_rgba(0, 0, 0, 0x40));
    gfx_draw_round_rect(s, r, 8, 1, gfx_rgba(0x80, 0x80, 0x80, 0x60));
    /* A magnifier. */
    float cx = (float)r.x + 20.0f, cy = (float)r.y + (float)r.h / 2.0f - 1.0f;
    gfx_draw_circle(s, cx, cy, 5.5f, 1.6f, FLAT_TEXT_DIM);
    gfx_draw_line_smooth(s, cx + 4.0f, cy + 4.0f, cx + 8.0f, cy + 8.0f, 1.8f, FLAT_TEXT_DIM);

    int32_t tx = r.x + 38;
    struct gfx_rect text = gfx_rect_make(tx, r.y, r.w - 48, r.h);
    if (lc.search.length == 0) {
        gfx_draw_text_in(s, desktop.font, text, "Search apps", GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
        gfx_draw_vline(s, tx, r.y + 9, r.h - 18, FLAT_TEXT);
        return;
    }
    gfx_draw_text_in(s, desktop.font, text, lc.search.text, GFX_ALIGN_LEFT, FLAT_TEXT);
    int32_t cursor = tx + gfx_text_width_n(desktop.font, lc.search.text, lc.search.cursor);
    if (cursor < r.x + r.w - 10)
        gfx_draw_vline(s, cursor, r.y + 9, r.h - 18, FLAT_TEXT);
}

static void launcher_draw(struct gfx_surface *s)
{
    draw_popup_shadow(s, popup.rect, 10);
    draw_flyout(s, popup.rect, 10);
    draw_search(s);

    for (int i = 0; i < lc.count; i++) {
        const struct app *a = &apps[lc.shown[i]];
        struct gfx_rect t = tile_rect(i);
        struct gfx_rect cell = gfx_rect_inset(t, 4);
        if (i == lc.hover || i == lc.selected)
            draw_flat_hover(s, cell, 8, i == lc.pressed);
        const struct icon *icon = icon_get(a->icon);
        gfx_blend(s, t.x + (t.w - 48) / 2, t.y + 14, &icon->large, gfx_surface_rect(&icon->large),
                  255);
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(cell.x + 4, t.y + 68, cell.w - 8, 20),
                         a->name, GFX_ALIGN_CENTER, FLAT_TEXT);
    }
    if (lc.count == 0) {
        struct gfx_rect p = popup.rect;
        int32_t y = p.y + MARGIN + SEARCH_H + 40;
        char text[TEXT_MAX + 40];
        snprintf(text, sizeof text, "No apps match \"%s\"", lc.search.text);
        gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(p.x + 20, y, p.w - 40, 22), text,
                         GFX_ALIGN_CENTER, FLAT_TEXT);
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(p.x + 20, y + 24, p.w - 40, 20),
                         "Press Enter to run it as a command", GFX_ALIGN_CENTER, FLAT_TEXT_DIM);
    }
}

static void launch(int i)
{
    if (i < 0 || i >= lc.count)
        return;
    int app = lc.shown[i];
    popup_close();
    app_launch(app, NULL);
}

static int tile_at(int32_t x, int32_t y)
{
    for (int i = 0; i < lc.count; i++)
        if (gfx_rect_contains(gfx_rect_inset(tile_rect(i), 4), x, y))
            return i;
    return -1;
}

static bool launcher_pointer(const struct input_event *e)
{
    int i = tile_at(e->x, e->y);
    bool down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (i != lc.hover) {
        lc.hover = i;
        damage(popup.rect);
    }
    if (down) {
        lc.pressed = i;
        damage(popup.rect);
    } else if (up) {
        int was = lc.pressed;
        lc.pressed = -1;
        damage(popup.rect);
        if (i >= 0 && i == was)
            launch(i);
    }
    return true;
}

static bool launcher_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    int c = columns();
    int s = lc.selected;
    switch (e->key) {
    case KEY_ESCAPE:
        if (lc.search.length > 0) {
            text_box_clear(&lc.search);
            filter();
            damage(popup.rect);
        } else {
            popup_close();
        }
        return true;
    case KEY_ENTER: case KEY_KP_ENTER:
        if (lc.count == 0 && lc.search.length > 0) {
            char command[TEXT_MAX];
            strlcpy(command, lc.search.text, sizeof command);
            popup_close();
            if (program_launch(command) < 0) {
                char text[TEXT_MAX + 64];
                snprintf(text, sizeof text, "\"%s\" couldn't be started.", command);
                message_box("Applications", text, "info");
            }
        } else {
            launch(s < 0 ? 0 : s);
        }
        return true;
    case KEY_RIGHT: s = s < 0 ? 0 : s + 1; break;
    case KEY_LEFT:  s = s < 0 ? 0 : s - 1; break;
    case KEY_DOWN:  s = s < 0 ? 0 : s + c; break;
    case KEY_UP:    s = s < 0 ? 0 : s - c; break;
    default:
        if (text_box_key(&lc.search, e)) {
            filter();
            damage(popup.rect);
        }
        return true;
    }
    if (lc.count == 0)
        return true;
    if (s < 0) s = 0;
    if (s >= lc.count) s = lc.count - 1;
    if (s != lc.selected) {
        lc.selected = s;
        damage(popup.rect);
    }
    return true;
}

static void launcher_closed(void)
{
    damage(bar_rect());
}

void launcher_toggle(void)
{
    if (popup.kind == POPUP_LAUNCHER) {
        popup_close();
        return;
    }
    int32_t w = LAUNCHER_W < desktop.width - 8 ? LAUNCHER_W : desktop.width - 8;
    /* Tall enough for the whole catalog (at most LAUNCHER_H), and that
     * size while searching too: the box doesn't jump as results go. */
    int c = (w - 2 * MARGIN) / TILE_W;
    if (c < 1)
        c = 1;
    int rows = (app_count + c - 1) / c;
    int32_t h = MARGIN + SEARCH_H + 16 + rows * TILE_H + 12;
    if (h > LAUNCHER_H)
        h = LAUNCHER_H;
    if (h > desktop.work.h - 8)
        h = desktop.work.h - 8;
    struct popup p = {
        .kind = POPUP_LAUNCHER,
        .rect = gfx_rect_make(4, desktop.work.y + 4, w, h),
        .draw = launcher_draw,
        .pointer = launcher_pointer,
        .key = launcher_key,
        .closed = launcher_closed,
    };
    popup_open(&p);
    text_box_clear(&lc.search);
    filter();
    damage(bar_rect());
}
