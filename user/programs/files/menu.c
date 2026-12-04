/*
 * menu.c - the right-click (context) menu, drawn inside our own window.
 *
 *     +---------------------------------+
 *     |  Open                    Enter  |    the default action in bold
 *     |---------------------------------|
 *     |  Cut                    Ctrl+X  |
 *     |  Copy                   Ctrl+C  |    greyed out: can't be done here
 *     |  ...                            |
 *     |  Properties          Alt+Enter  |
 *     +---------------------------------+
 *
 * Like the dialogs (dialog.c), it lives inside the window rather than
 * in a window of its own: that works the same full screen (standalone),
 * and the menu can never outlive or get lost behind its window. It opens
 * where the pointer is, moved left / up as needed to stay inside.
 *
 * While it is open it takes all input: the pointer highlights, a click
 * (left or right button, released over an item) chooses, a click
 * anywhere else just closes it - that click does nothing else, so
 * clicking away is always safe. Keys: Up / Down, Home / End, Enter,
 * Esc, and the first letter of an item.
 */
#include "files.h"

#define ITEM_H       24
#define SEPARATOR_H  7
#define GUTTER       28         /* where Windows puts the item icons     */
#define SIDE_PAD     4
#define MIN_W        190
#define MAX_ITEMS    16

static struct {
    bool              open;
    struct menu_item  items[MAX_ITEMS];
    int               count;
    int               hot;              /* highlighted item, -1: none    */
    menu_chosen       chosen;
    int32_t           x, y;             /* where it was asked to open    */
} menu;

bool menu_is_open(void)
{
    return menu.open;
}

void menu_close(void)
{
    if (!menu.open)
        return;
    menu.open = false;
    invalidate(DIRTY_ALL);
}

void menu_show(int32_t x, int32_t y, const struct menu_item *items, int count,
               menu_chosen chosen)
{
    if (count > MAX_ITEMS)
        count = MAX_ITEMS;
    memcpy(menu.items, items, (size_t)count * sizeof *items);
    menu.count = count;
    menu.chosen = chosen;
    menu.hot = -1;
    menu.x = x;
    menu.y = y;
    menu.open = true;
    invalidate(DIRTY_ALL);
}

/* ------------------------------------------------------------ layout -- */

static int32_t item_height(int i)
{
    return menu.items[i].label == NULL ? SEPARATOR_H : ITEM_H;
}

static struct gfx_rect menu_rect(const struct gfx_surface *s)
{
    int32_t w = MIN_W, h = 2 * SIDE_PAD;
    for (int i = 0; i < menu.count; i++) {
        h += item_height(i);
        if (menu.items[i].label == NULL)
            continue;
        const struct gfx_font *f = menu.items[i].bold ? fonts.bold : fonts.normal;
        int32_t need = GUTTER + gfx_text_width(f, menu.items[i].label) + 40 + 16;
        if (menu.items[i].shortcut != NULL)
            need += gfx_text_width(fonts.normal, menu.items[i].shortcut);
        if (need > w)
            w = need;
    }
    /* Keep it inside the window: open left of / above the pointer when
     * there is no room to the right / below (as Windows does). */
    int32_t x = menu.x, y = menu.y;
    if (x + w > s->width)
        x = x - w >= 0 ? x - w : s->width - w;
    if (y + h > s->height)
        y = y - h >= 0 ? y - h : s->height - h;
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    return gfx_rect_make(x, y, w, h);
}

static struct gfx_rect item_rect(struct gfx_rect r, int index)
{
    int32_t y = r.y + SIDE_PAD;
    for (int i = 0; i < index; i++)
        y += item_height(i);
    return gfx_rect_make(r.x + SIDE_PAD, y, r.w - 2 * SIDE_PAD, item_height(index));
}

static int item_at(const struct gfx_surface *s, int32_t x, int32_t y)
{
    struct gfx_rect r = menu_rect(s);
    for (int i = 0; i < menu.count; i++)
        if (menu.items[i].label != NULL && gfx_rect_contains(item_rect(r, i), x, y))
            return i;
    return -1;
}

/* ----------------------------------------------------------- drawing -- */

void menu_draw(struct gfx_surface *s)
{
    if (!menu.open)
        return;
    gfx_reset_clip(s);
    struct gfx_rect r = menu_rect(s);
    struct gfx_rect shadow = r;
    shadow.x += 2;
    shadow.y += 2;
    gfx_draw_shadow(s, shadow, 2, 6, gfx_rgba(0, 0, 0, 0x60));
    /* Windows 7: light grey, a white gutter edge, a grey frame. */
    gfx_fill_rect(s, r, gfx_rgb(0xF5, 0xF5, 0xF5));
    gfx_draw_vline(s, r.x + GUTTER, r.y + 2, r.h - 4, gfx_rgb(0xE2, 0xE3, 0xE3));
    gfx_draw_vline(s, r.x + GUTTER + 1, r.y + 2, r.h - 4, gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_rect(s, r, 1, gfx_rgb(0x97, 0x97, 0x97));
    for (int i = 0; i < menu.count; i++) {
        struct gfx_rect ir = item_rect(r, i);
        const struct menu_item *it = &menu.items[i];
        if (it->label == NULL) {
            gfx_draw_hline(s, ir.x + GUTTER, ir.y + 3, ir.w - GUTTER - 2,
                           gfx_rgb(0xE0, 0xE0, 0xE0));
            gfx_draw_hline(s, ir.x + GUTTER, ir.y + 4, ir.w - GUTTER - 2,
                           gfx_rgb(0xFF, 0xFF, 0xFF));
            continue;
        }
        if (i == menu.hot)
            draw_highlight(s, ir, it->enabled, true);
        uint32_t ink = it->enabled ? COLOR_TEXT : COLOR_DISABLED;
        const struct gfx_font *f = it->bold ? fonts.bold : fonts.normal;
        gfx_draw_text_in(s, f, gfx_rect_make(ir.x + GUTTER + 8, ir.y, ir.w - GUTTER - 16,
                                             ir.h),
                         it->label, GFX_ALIGN_LEFT, ink);
        if (it->shortcut != NULL)
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(ir.x, ir.y, ir.w - 12, ir.h),
                             it->shortcut, GFX_ALIGN_RIGHT,
                             it->enabled ? COLOR_GREY_TEXT : COLOR_DISABLED);
    }
}

/* ------------------------------------------------------------- input -- */

static void set_hot(int i)
{
    if (i != menu.hot) {
        menu.hot = i;
        invalidate(DIRTY_ALL);
    }
}

static void choose(int i)
{
    if (i < 0 || i >= menu.count || menu.items[i].label == NULL || !menu.items[i].enabled)
        return;
    int action = menu.items[i].action;
    menu_chosen chosen = menu.chosen;
    menu_close();                       /* first: the action may open a dialog */
    if (chosen != NULL)
        chosen(action);
}

/* The next item that can be chosen from `from`, going `direction`. */
static int step(int from, int direction)
{
    int i = from;
    for (int tries = 0; tries < menu.count; tries++) {
        i = (i + direction + menu.count) % menu.count;
        if (menu.items[i].label != NULL && menu.items[i].enabled)
            return i;
    }
    return from;
}

void menu_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    switch (e->key) {
    case KEY_ESCAPE:
    case KEY_MENU:
        menu_close();
        return;
    case KEY_UP:
        set_hot(step(menu.hot < 0 ? 0 : menu.hot, -1));
        return;
    case KEY_DOWN:
        set_hot(step(menu.hot < 0 ? menu.count - 1 : menu.hot, 1));
        return;
    case KEY_HOME:
        set_hot(step(menu.count - 1, 1));
        return;
    case KEY_END:
        set_hot(step(0, -1));
        return;
    case KEY_ENTER:
    case KEY_KP_ENTER:
    case KEY_SPACE:
        choose(menu.hot);
        return;
    default:
        break;
    }
    if (e->codepoint == 0 || (e->modifiers & (MOD_CTRL | MOD_LEFT_ALT)))
        return;
    /* A letter: the first enabled item starting with it. */
    char c = (char)(e->codepoint | 0x20);
    for (int i = 0; i < menu.count; i++)
        if (menu.items[i].label != NULL && menu.items[i].enabled &&
            (menu.items[i].label[0] | 0x20) == c) {
            choose(i);
            return;
        }
}

void menu_pointer(const struct input_event *e)
{
    struct gfx_surface *s = wm_window_surface(ui.window);
    int i = item_at(s, e->x, e->y);
    set_hot(i >= 0 && menu.items[i].enabled ? i : -1);
    bool pressed = (e->changed & e->buttons & (BUTTON_LEFT | BUTTON_RIGHT)) != 0;
    bool released = (e->changed & ~e->buttons & (BUTTON_LEFT | BUTTON_RIGHT)) != 0;
    bool inside = gfx_rect_contains(menu_rect(s), e->x, e->y);
    if (pressed && !inside)
        menu_close();                   /* clicking away: only closes */
    else if (released && i >= 0)
        choose(i);
}
