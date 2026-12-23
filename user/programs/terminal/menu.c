/*
 * menu.c - the Terminal's right-click menu.
 *
 *     .---------------------------------------.
 *     |  Copy                   Ctrl+Shift+C  |   greyed out: nothing selected
 *     |  Paste                  Ctrl+Shift+V  |
 *     |  Select All             Ctrl+Shift+A  |
 *     |  -----------------------------------  |
 *     |  Find...                Ctrl+Shift+F  |
 *     |  Clear                                |
 *     |  -----------------------------------  |
 *     |  New Tab                Ctrl+Shift+T  |
 *     |  Open in Files                        |   the shell's folder
 *     |  -----------------------------------  |
 *     |  Bigger Text                  Ctrl+=  |
 *     |  Smaller Text                 Ctrl+-  |
 *     |  -----------------------------------  |
 *     |  Preferences...               Ctrl+,  |
 *     '---------------------------------------'
 *
 * Opened by the right button (unless Preferences say right-click copies
 * and pastes), the Menu key or Shift+F10. Like the Files app's menus it
 * lives INSIDE the window, drawn on top, so it can never get lost behind
 * it; it opens where the pointer is, moved to stay inside the window.
 *
 * While it is open it takes all input: the pointer lights items up, a
 * click on one (left or right button, on release) does it, a click
 * anywhere else just closes the menu. Keys: Up / Down, Home / End,
 * Enter, Esc, and the first letter of an item.
 */
#include "app.h"
#include "clipboard.h"

#define MENU_W     264
#define MAX_ITEMS  16

struct item {
    const char  *label;             /* NULL: a separator                    */
    const char  *shortcut;
    enum command command;
    bool         enabled;
};

static struct {
    bool        open;
    struct item items[MAX_ITEMS];
    int         count;
    int         hot;                /* -1: none                             */
    int32_t     x, y;
} menu;

bool menu_is_open(void)
{
    return menu.open;
}

void menu_close(void)
{
    if (menu.open) {
        menu.open = false;
        app.dirty_all = true;
    }
}

static void add(const char *label, const char *shortcut, enum command command, bool enabled)
{
    if (menu.count < MAX_ITEMS)
        menu.items[menu.count++] = (struct item){ label, shortcut, command, enabled };
}

void menu_open(int32_t x, int32_t y)
{
    struct tab *t = tabs_active(&app.tabs);
    menu.count = 0;
    add("Copy", "Ctrl+Shift+C", CMD_COPY, t != NULL && t->selected);
    add("Paste", "Ctrl+Shift+V", CMD_PASTE,
        t != NULL && !t->ended && t->shell >= 0 && clipboard_has(CLIPBOARD_TEXT));
    add("Select All", "Ctrl+Shift+A", CMD_SELECT_ALL, t != NULL);
    add(NULL, NULL, 0, false);
    add("Find\xE2\x80\xA6", "Ctrl+Shift+F", CMD_FIND, t != NULL);
    add("Clear", NULL, CMD_CLEAR, t != NULL);
    add(NULL, NULL, 0, false);
    add("New Tab", "Ctrl+Shift+T", CMD_NEW_TAB, app.tabs.count < TABS_MAX);
    /* Only when the shell told us its folder (it does at every prompt). */
    if (t != NULL && t->grid.cwd[0] == '/')
        add("Open in Files", NULL, CMD_OPEN_FILES, app.scene != NULL || !wm_standalone());
    add(NULL, NULL, 0, false);
    add("Bigger Text", "Ctrl+=", CMD_FONT_BIGGER, app.prefs.font_size < PREFS_FONT_LARGE);
    add("Smaller Text", "Ctrl+-", CMD_FONT_SMALLER, app.prefs.font_size > PREFS_FONT_SMALL);
    add(NULL, NULL, 0, false);
    add("Preferences\xE2\x80\xA6", "Ctrl+,", CMD_PREFERENCES, true);
    menu.hot = -1;
    menu.x = x;
    menu.y = y;
    menu.open = true;
    app.dirty_all = true;
}

/* ------------------------------------------------------------ layout -- */

static int32_t item_h(int i)
{
    return menu.items[i].label == NULL ? LOOK_MENU_SEPARATOR : LOOK_MENU_ROW;
}

static struct gfx_rect menu_rect(void)
{
    struct gfx_surface *s = app_surface();
    int32_t h = 2 * LOOK_MENU_PAD;
    for (int i = 0; i < menu.count; i++)
        h += item_h(i);
    int32_t x = menu.x, y = menu.y;
    if (x + MENU_W > s->width)
        x = x - MENU_W >= 0 ? x - MENU_W : s->width - MENU_W;
    if (y + h > s->height)
        y = y - h >= 0 ? y - h : s->height - h;
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    return gfx_rect_make(x, y, MENU_W, h);
}

static struct gfx_rect item_rect(struct gfx_rect m, int index)
{
    int32_t y = m.y + LOOK_MENU_PAD;
    for (int i = 0; i < index; i++)
        y += item_h(i);
    return gfx_rect_make(m.x, y, m.w, item_h(index));
}

static int item_at(int32_t x, int32_t y)
{
    struct gfx_rect m = menu_rect();
    if (!gfx_rect_contains(m, x, y))
        return -1;
    for (int i = 0; i < menu.count; i++)
        if (menu.items[i].label != NULL && gfx_rect_contains(item_rect(m, i), x, y))
            return i;
    return -1;
}

void menu_draw(struct gfx_surface *s)
{
    if (!menu.open)
        return;
    gfx_reset_clip(s);
    struct gfx_rect m = menu_rect();
    look_menu(s, m);
    for (int i = 0; i < menu.count; i++) {
        struct gfx_rect r = item_rect(m, i);
        const struct item *it = &menu.items[i];
        if (it->label == NULL) {
            look_menu_separator(s, r.x, r.y, r.w);
            continue;
        }
        unsigned flags = (i == menu.hot ? LOOK_HOT : 0) | (it->enabled ? 0 : LOOK_OFF);
        look_menu_item(s, r, it->label, it->shortcut, flags);
    }
}

/* ------------------------------------------------------------- input -- */

static void choose(int i)
{
    if (i < 0 || i >= menu.count || menu.items[i].label == NULL || !menu.items[i].enabled)
        return;
    enum command command = menu.items[i].command;
    menu_close();                       /* first: the command may open a dialog */
    app_command(command);
}

void menu_pointer(const struct input_event *e, int32_t x, int32_t y)
{
    int i = item_at(x, y);
    if (i != menu.hot) {
        menu.hot = i;
        app.dirty_all = true;
    }
    uint32_t down = e->changed & e->buttons;
    uint32_t up = e->changed & ~e->buttons;
    if (down & (BUTTON_LEFT | BUTTON_RIGHT | BUTTON_MIDDLE)) {
        if (i < 0)
            menu_close();               /* a click elsewhere only closes it */
        return;
    }
    /* A release over an item chooses it: after a click on it, or after
     * pressing the right button, moving to it and letting go. (The
     * release of the click that opened the menu is in its margin, where
     * the pointer was: no item.) */
    if ((up & (BUTTON_LEFT | BUTTON_RIGHT)) && i >= 0)
        choose(i);
}

/* The next item that can be chosen from `from`, going `direction`. */
static int step(int from, int direction)
{
    for (int n = 0; n < menu.count; n++) {
        from = (from + direction + menu.count) % menu.count;
        if (menu.items[from].label != NULL && menu.items[from].enabled)
            return from;
    }
    return -1;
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
    case KEY_DOWN:
        menu.hot = step(menu.hot < 0 ? -1 : menu.hot, 1);
        break;
    case KEY_UP:
        menu.hot = step(menu.hot < 0 ? 0 : menu.hot, -1);
        break;
    case KEY_HOME:
        menu.hot = step(-1, 1);
        break;
    case KEY_END:
        menu.hot = step(0, -1);
        break;
    case KEY_ENTER:
    case KEY_KP_ENTER:
    case KEY_SPACE:
        choose(menu.hot);
        return;
    default: {
        /* The first letter of an item. */
        uint32_t c = e->codepoint;
        if (c >= 'A' && c <= 'Z')
            c += 32;
        for (int i = 0; i < menu.count && c >= 'a' && c <= 'z'; i++) {
            const struct item *it = &menu.items[i];
            if (it->label != NULL && it->enabled && (uint32_t)(it->label[0] | 0x20) == c) {
                choose(i);
                return;
            }
        }
        return;
    }
    }
    app.dirty_all = true;
}
