/*
 * menu.c - the right-click (context) menu, drawn inside our own window.
 *
 *     .--------------------------------.
 *     |  Open                    Enter |    the default action in bold
 *     |  Open with               >     |    a submenu
 *     |  ----------------------------  |
 *     |  Cut                    Ctrl+X |
 *     |  Copy                   Ctrl+C |    greyed out: can't be done here
 *     |  ...                           |
 *     |  Move to Trash          Delete |
 *     |  Properties          Alt+Enter |
 *     '--------------------------------'
 *
 * The look is the desktop's Pantheon flyout (desktop/ui.c): dark,
 * rounded, a hair border, a faint white pill under the pointer.
 *
 * Like the dialogs (dialog.c), it lives inside the window rather than
 * in a window of its own: that works the same full screen (standalone),
 * and the menu can never outlive or get lost behind its window. It opens
 * where the pointer is, moved left / up as needed to stay inside.
 *
 * SUBMENUS (one level): hovering an item with a submenu, or Right / Enter
 * on it, opens the submenu beside it; Left or Esc closes it again.
 *
 * While it is open it takes all input: the pointer highlights, a click
 * (left or right button, released over an item) chooses, a click
 * anywhere else just closes it - that click does nothing else, so
 * clicking away is always safe. Keys: Up / Down, Home / End, Enter,
 * Esc, Left / Right, and the first letter of an item.
 */
#include "files.h"

#define ITEM_H       28
#define SEPARATOR_H  9
#define PAD          6          /* inside the flyout's border            */
#define TEXT_X       30         /* labels start here (room for a check)  */
#define MIN_W        200
#define MAX_ITEMS    24

struct level {
    struct menu_item items[MAX_ITEMS];
    int              count;
    int              hot;               /* highlighted item, -1: none    */
};

static struct {
    bool          open;
    struct level  main, sub;
    int           sub_of;               /* main item whose submenu is open, -1 */
    menu_chosen   chosen;
    int32_t       x, y;                 /* where it was asked to open    */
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

static void fill_level(struct level *l, const struct menu_item *items, int count)
{
    if (count > MAX_ITEMS)
        count = MAX_ITEMS;
    memcpy(l->items, items, (size_t)count * sizeof *items);
    l->count = count;
    l->hot = -1;
}

void menu_show(int32_t x, int32_t y, const struct menu_item *items, int count,
               menu_chosen chosen)
{
    fill_level(&menu.main, items, count);
    menu.sub.count = 0;
    menu.sub_of = -1;
    menu.chosen = chosen;
    menu.x = x;
    menu.y = y;
    menu.open = true;
    invalidate(DIRTY_ALL);
}

/* ------------------------------------------------------------ layout -- */

static int32_t item_height(const struct level *l, int i)
{
    return l->items[i].label == NULL ? SEPARATOR_H : ITEM_H;
}

static int32_t level_width(const struct level *l)
{
    int32_t w = MIN_W;
    for (int i = 0; i < l->count; i++) {
        const struct menu_item *it = &l->items[i];
        if (it->label == NULL)
            continue;
        const struct gfx_font *f = it->bold ? fonts.bold : fonts.normal;
        int32_t need = TEXT_X + gfx_text_width(f, it->label) + 40 + 2 * PAD;
        if (it->shortcut != NULL)
            need += gfx_text_width(fonts.normal, it->shortcut);
        if (it->submenu != NULL)
            need += 16;
        if (need > w)
            w = need;
    }
    return w;
}

static int32_t level_height(const struct level *l)
{
    int32_t h = 2 * PAD;
    for (int i = 0; i < l->count; i++)
        h += item_height(l, i);
    return h;
}

/* Keep r inside the window: open left of / above (x, y) when there is no
 * room to the right / below (as every desktop does). */
static struct gfx_rect place(const struct gfx_surface *s, int32_t x, int32_t y, int32_t w,
                             int32_t h, int32_t flip_x)
{
    if (x + w > s->width)
        x = flip_x - w >= 0 ? flip_x - w : s->width - w;
    if (y + h > s->height)
        y = s->height - h;
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    return gfx_rect_make(x, y, w, h);
}

static struct gfx_rect main_rect(const struct gfx_surface *s)
{
    int32_t w = level_width(&menu.main), h = level_height(&menu.main);
    struct gfx_rect r = place(s, menu.x, menu.y, w, h, menu.x);
    /* Above the pointer, rather than squeezed against the bottom. */
    if (menu.y + h > s->height && menu.y - h >= 0)
        r.y = menu.y - h;
    return r;
}

static struct gfx_rect menu_item_rect(const struct level *l, struct gfx_rect r, int index)
{
    int32_t y = r.y + PAD;
    for (int i = 0; i < index; i++)
        y += item_height(l, i);
    return gfx_rect_make(r.x + PAD, y, r.w - 2 * PAD, item_height(l, index));
}

static struct gfx_rect sub_rect(const struct gfx_surface *s)
{
    struct gfx_rect m = main_rect(s);
    struct gfx_rect anchor = menu_item_rect(&menu.main, m, menu.sub_of);
    return place(s, m.x + m.w - 4, anchor.y - PAD, level_width(&menu.sub),
                 level_height(&menu.sub), m.x + 4);
}

static int item_at(const struct level *l, struct gfx_rect r, int32_t x, int32_t y)
{
    if (!gfx_rect_contains(r, x, y))
        return -1;
    for (int i = 0; i < l->count; i++)
        if (l->items[i].label != NULL && gfx_rect_contains(menu_item_rect(l, r, i), x, y))
            return i;
    return -1;
}

/* ----------------------------------------------------------- drawing -- */

static void draw_level(struct gfx_surface *s, const struct level *l, struct gfx_rect r,
                       int open_item)
{
    draw_flyout(s, r, 8);
    for (int i = 0; i < l->count; i++) {
        struct gfx_rect ir = menu_item_rect(l, r, i);
        const struct menu_item *it = &l->items[i];
        if (it->label == NULL) {
            gfx_draw_hline(s, ir.x + 8, ir.y + SEPARATOR_H / 2, ir.w - 16, COLOR_SEPARATOR);
            continue;
        }
        if ((i == l->hot || i == open_item) && it->enabled)
            gfx_fill_round_rect(s, ir, 5, i == l->hot ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x26)
                                                     : gfx_rgba(0xFF, 0xFF, 0xFF, 0x18));
        uint32_t ink = !it->enabled ? COLOR_DISABLED : it->danger ? COLOR_ERROR : COLOR_TEXT;
        if (it->checked)
            draw_glyph(s, GLYPH_CHECK, (float)ir.x + 14.0f, (float)ir.y + (float)ir.h / 2.0f,
                       13.0f, it->enabled ? COLOR_ACCENT_HOVER : COLOR_DISABLED);
        const struct gfx_font *f = it->bold ? fonts.bold : fonts.normal;
        gfx_draw_text_in(s, f, gfx_rect_make(ir.x + TEXT_X - PAD, ir.y, ir.w - TEXT_X, ir.h),
                         it->label, GFX_ALIGN_LEFT, ink);
        if (it->submenu != NULL)
            draw_glyph(s, GLYPH_CHEVRON, (float)(ir.x + ir.w - 12),
                       (float)ir.y + (float)ir.h / 2.0f, 12.0f,
                       it->enabled ? COLOR_GREY_TEXT : COLOR_DISABLED);
        else if (it->shortcut != NULL)
            gfx_draw_text_in(s, fonts.small, gfx_rect_make(ir.x, ir.y, ir.w - 10, ir.h),
                             it->shortcut, GFX_ALIGN_RIGHT,
                             it->enabled ? COLOR_FAINT_TEXT : COLOR_DISABLED);
    }
}

void menu_draw(struct gfx_surface *s)
{
    if (!menu.open)
        return;
    gfx_reset_clip(s);
    draw_level(s, &menu.main, main_rect(s), menu.sub_of);
    if (menu.sub_of >= 0)
        draw_level(s, &menu.sub, sub_rect(s), -1);
}

/* ------------------------------------------------------------- input -- */

static void set_hot(struct level *l, int i)
{
    if (i != l->hot) {
        l->hot = i;
        invalidate(DIRTY_ALL);
    }
}

static void open_sub(int i, bool select_first);

static void choose(struct level *l, int i)
{
    if (i < 0 || i >= l->count || l->items[i].label == NULL || !l->items[i].enabled)
        return;
    if (l == &menu.main && l->items[i].submenu != NULL) {
        open_sub(i, true);
        return;
    }
    int action = l->items[i].action;
    menu_chosen chosen = menu.chosen;
    menu_close();                       /* first: the action may open a dialog */
    if (chosen != NULL)
        chosen(action);
}

/* The next item that can be chosen from `from`, going `direction`. */
static int step(const struct level *l, int from, int direction)
{
    int i = from;
    for (int tries = 0; tries < l->count; tries++) {
        i = (i + direction + l->count) % l->count;
        if (l->items[i].label != NULL && l->items[i].enabled)
            return i;
    }
    return from;
}

static void close_sub(void)
{
    if (menu.sub_of >= 0) {
        menu.sub_of = -1;
        menu.sub.count = 0;
        invalidate(DIRTY_ALL);
    }
}

static void open_sub(int i, bool select_first)
{
    const struct menu_item *it = &menu.main.items[i];
    if (it->submenu == NULL || !it->enabled)
        return;
    if (menu.sub_of != i) {
        fill_level(&menu.sub, it->submenu, it->submenu_count);
        menu.sub_of = i;
    }
    if (select_first && menu.sub.hot < 0)
        menu.sub.hot = step(&menu.sub, menu.sub.count - 1, 1);
    invalidate(DIRTY_ALL);
}

void menu_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    bool in_sub = menu.sub_of >= 0 && menu.sub.hot >= 0;
    struct level *l = in_sub ? &menu.sub : &menu.main;
    switch (e->key) {
    case KEY_ESCAPE:
        if (in_sub || menu.sub_of >= 0)
            close_sub();
        else
            menu_close();
        return;
    case KEY_MENU:
        menu_close();
        return;
    case KEY_LEFT:
        close_sub();
        return;
    case KEY_RIGHT:
        if (!in_sub && menu.main.hot >= 0)
            open_sub(menu.main.hot, true);
        return;
    case KEY_UP:
        set_hot(l, step(l, l->hot < 0 ? 0 : l->hot, -1));
        if (!in_sub)
            close_sub();
        return;
    case KEY_DOWN:
        set_hot(l, step(l, l->hot < 0 ? l->count - 1 : l->hot, 1));
        if (!in_sub)
            close_sub();
        return;
    case KEY_HOME:
        set_hot(l, step(l, l->count - 1, 1));
        return;
    case KEY_END:
        set_hot(l, step(l, 0, -1));
        return;
    case KEY_ENTER:
    case KEY_KP_ENTER:
    case KEY_SPACE:
        if (l->hot < 0)                 /* nothing highlighted: the bold one */
            for (int i = 0; i < l->count && l->hot < 0; i++)
                if (l->items[i].label != NULL && l->items[i].bold && l->items[i].enabled)
                    l->hot = i;
        choose(l, l->hot);
        return;
    default:
        break;
    }
    if (e->codepoint == 0 || (e->modifiers & (MOD_CTRL | MOD_LEFT_ALT)))
        return;
    /* A letter: the item starting with it - chosen at once when it is
     * the only one, else the next one is highlighted (Enter chooses). */
    char c = (char)(e->codepoint | 0x20);
    int first = -1, next = -1, matches = 0;
    for (int i = 0; i < l->count; i++)
        if (l->items[i].label != NULL && l->items[i].enabled &&
            (l->items[i].label[0] | 0x20) == c) {
            matches++;
            if (first < 0)
                first = i;
            if (next < 0 && i > l->hot)
                next = i;
        }
    if (matches == 1) {
        set_hot(l, first);
        choose(l, first);
    } else if (matches > 1) {
        set_hot(l, next >= 0 ? next : first);
    }
}

void menu_pointer(const struct input_event *e)
{
    struct gfx_surface *s = wm_window_surface(ui.window);
    struct gfx_rect m = main_rect(s);
    struct gfx_rect sr = menu.sub_of >= 0 ? sub_rect(s) : gfx_rect_make(0, 0, 0, 0);
    bool in_sub = menu.sub_of >= 0 && gfx_rect_contains(sr, e->x, e->y);
    bool in_main = !in_sub && gfx_rect_contains(m, e->x, e->y);
    bool pressed = (e->changed & e->buttons & (BUTTON_LEFT | BUTTON_RIGHT)) != 0;
    bool released = (e->changed & ~e->buttons & (BUTTON_LEFT | BUTTON_RIGHT)) != 0;

    if (in_sub) {
        int i = item_at(&menu.sub, sr, e->x, e->y);
        set_hot(&menu.sub, i >= 0 && menu.sub.items[i].enabled ? i : -1);
        if (released && i >= 0)
            choose(&menu.sub, i);
        return;
    }
    if (menu.sub_of >= 0)
        set_hot(&menu.sub, -1);
    int i = in_main ? item_at(&menu.main, m, e->x, e->y) : -1;
    if (in_main) {
        set_hot(&menu.main, i >= 0 && menu.main.items[i].enabled ? i : -1);
        /* Hovering an item with a submenu opens it; another closes it. */
        if (i >= 0 && menu.main.items[i].submenu != NULL)
            open_sub(i, false);
        else if (i >= 0)
            close_sub();
    }
    if (pressed && !in_main)
        menu_close();                   /* clicking away: only closes */
    else if (released && i >= 0)
        choose(&menu.main, i);
}
