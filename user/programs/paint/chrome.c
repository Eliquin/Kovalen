/*
 * chrome.c - the menu bar with its menus, and the status bar.
 *
 * The menus (File, Edit, View, Image) list the same COMMANDS the tool
 * bar and the keyboard reach (enum command, paint.h); main.c runs them.
 * Like Notepad's, they are drawn in the desktop's flat dark look
 * (look/look.h): the titles are pills in a dark bar, the menus rounded
 * flyouts. While a menu is open it gets the input: arrows move, Enter
 * chooses, a letter picks the first item starting with it, Esc closes.
 *
 * The status bar shows, from the left: a hint for what is under the
 * pointer (or a passing message), the pointer's position on the picture,
 * the selection's size, the picture's size, its size on disk - and the
 * zoom: its value, a minus button, a slider and a plus button.
 */
#include "paint.h"

/* ---------------------------------------------------------------- menus -- */

struct menu_item {
    const char  *label;                 /* NULL: a separator               */
    const char  *shortcut;
    enum command command;
};

#define RECENT_LABEL 64
static const struct menu_item file_fixed[] = {
    { "New",                "Ctrl+N",       CMD_NEW },
    { "Open...",            "Ctrl+O",       CMD_OPEN },
    { "Save",               "Ctrl+S",       CMD_SAVE },
    { "Save as...",         "Ctrl+Shift+S", CMD_SAVE_AS },
    { NULL,                 NULL,           CMD_NONE },
    { "Properties...",      "Ctrl+E",       CMD_PROPERTIES },
};
#define FILE_FIXED (int)(sizeof file_fixed / sizeof file_fixed[0])
#define FILE_ITEMS (FILE_FIXED + 1 + RECENT_MAX + 2)
static struct menu_item file_items[FILE_ITEMS];
static char recent_labels[RECENT_MAX][RECENT_LABEL];

static const struct menu_item edit_items[] = {
    { "Undo",                   "Ctrl+Z",   CMD_UNDO },
    { "Redo",                   "Ctrl+Y",   CMD_REDO },
    { NULL,                     NULL,       CMD_NONE },
    { "Cut",                    "Ctrl+X",   CMD_CUT },
    { "Copy",                   "Ctrl+C",   CMD_COPY },
    { "Paste",                  "Ctrl+V",   CMD_PASTE },
    { "Delete",                 "Del",      CMD_DELETE },
    { NULL,                     NULL,       CMD_NONE },
    { "Select all",             "Ctrl+A",   CMD_SELECT_ALL },
    { "Invert selection",       NULL,       CMD_INVERT_SELECTION },
    { "Transparent selection",  NULL,       CMD_TRANSPARENT },
};

static const struct menu_item view_items[] = {
    { "Zoom in",            "Ctrl++",       CMD_ZOOM_IN },
    { "Zoom out",           "Ctrl+-",       CMD_ZOOM_OUT },
    { "100%",               "Ctrl+0",       CMD_ZOOM_100 },
    { "Fit to window",      "Ctrl+9",       CMD_ZOOM_FIT },
    { NULL,                 NULL,           CMD_NONE },
    { "Pixel grid",         "Ctrl+G",       CMD_GRID },
    { "Status bar",         NULL,           CMD_STATUS_BAR },
    { NULL,                 NULL,           CMD_NONE },
    { "Full screen",        "F11",          CMD_FULL_SCREEN },
};

static const struct menu_item image_items[] = {
    { "Crop",                       "Ctrl+Shift+X", CMD_CROP },
    { "Resize and skew...",         "Ctrl+W",       CMD_RESIZE },
    { NULL,                         NULL,           CMD_NONE },
    { "Rotate right 90\xC2\xB0",    NULL,           CMD_ROTATE_RIGHT },
    { "Rotate left 90\xC2\xB0",     NULL,           CMD_ROTATE_LEFT },
    { "Rotate 180\xC2\xB0",         NULL,           CMD_ROTATE_180 },
    { "Flip vertical",              NULL,           CMD_FLIP_VERTICAL },
    { "Flip horizontal",            NULL,           CMD_FLIP_HORIZONTAL },
    { NULL,                         NULL,           CMD_NONE },
    { "Edit colours...",            NULL,           CMD_EDIT_COLORS },
    { "Swap colours 1 and 2",       "X",            CMD_SWAP_COLORS },
};

static struct {
    const char             *title;
    const struct menu_item *items;
    int                     count;
} menus[MENU_COUNT] = {
    { "File", file_items, 0 },
    { "Edit", edit_items, (int)(sizeof edit_items / sizeof edit_items[0]) },
    { "View", view_items, (int)(sizeof view_items / sizeof view_items[0]) },
    { "Image", image_items, (int)(sizeof image_items / sizeof image_items[0]) },
};

void menu_set_recent(const char *const *paths, size_t count)
{
    int n = 0;
    for (int i = 0; i < FILE_FIXED; i++)
        file_items[n++] = file_fixed[i];
    if (count > RECENT_MAX)
        count = RECENT_MAX;
    if (count > 0) {
        file_items[n++] = (struct menu_item){ NULL, NULL, CMD_NONE };
        for (size_t i = 0; i < count; i++) {
            const char *p = paths[i];
            size_t length = strlen(p);
            if (length > RECENT_LABEL - 8)
                snprintf(recent_labels[i], RECENT_LABEL, "%lu  ...%s", (unsigned long)i + 1,
                         p + length - (RECENT_LABEL - 11));
            else
                snprintf(recent_labels[i], RECENT_LABEL, "%lu  %s", (unsigned long)i + 1, p);
            file_items[n++] = (struct menu_item){ recent_labels[i], "",
                                                  (enum command)(CMD_RECENT_FIRST + (int)i) };
        }
    }
    file_items[n++] = (struct menu_item){ NULL, NULL, CMD_NONE };
    file_items[n++] = (struct menu_item){ "Exit", "Ctrl+Q", CMD_EXIT };
    menus[0].count = n;
}

bool command_enabled(enum command c)
{
    bool busy = app.hist.open && app.hist.live;     /* something is being edited */
    switch (c) {
    case CMD_UNDO:   return history_can_undo(&app.hist) || busy;
    case CMD_REDO:   return history_can_redo(&app.hist) && !busy;
    case CMD_CUT:
    case CMD_COPY:
    case CMD_DELETE:
    case CMD_CROP:   return tools_has_selection();
    case CMD_PASTE:  return paste_available();
    default:         return c != CMD_NONE;
    }
}

bool command_checked(enum command c)
{
    switch (c) {
    case CMD_GRID:          return app.grid;
    case CMD_STATUS_BAR:    return app.status_bar;
    case CMD_FULL_SCREEN:   return app.full_screen;
    case CMD_TRANSPARENT:   return app.transparent_selection;
    case CMD_SELECT_RECT_TOOL: return app.tool == TOOL_SELECT_RECT;
    case CMD_SELECT_FREE_TOOL: return app.tool == TOOL_SELECT_FREE;
    default:                return false;
    }
}

/* "Undo Pencil" - the menus name what undo and redo would do. */
static const char *item_label(const struct menu_item *it)
{
    static char label[48];
    if (it->command == CMD_UNDO && history_can_undo(&app.hist)) {
        snprintf(label, sizeof label, "Undo %s", history_undo_name(&app.hist));
        return label;
    }
    if (it->command == CMD_REDO && history_can_redo(&app.hist)) {
        snprintf(label, sizeof label, "Redo %s", history_redo_name(&app.hist));
        return label;
    }
    return it->label;
}

static struct gfx_rect menu_title_rect(int menu)
{
    int32_t x = 6;
    for (int i = 0; i < menu; i++)
        x += gfx_text_width(fonts.ui, menus[i].title) + 24;
    return gfx_rect_make(x, 4, gfx_text_width(fonts.ui, menus[menu].title) + 24, MENU_BAR_H - 8);
}

int menu_title_at(int32_t x, int32_t y)
{
    for (int i = 0; i < MENU_COUNT; i++)
        if (gfx_rect_contains(menu_title_rect(i), x, y))
            return i;
    return -1;
}

static struct gfx_rect menu_popup_rect(int menu)
{
    int32_t label_w = 0, shortcut_w = 0, h = 2 * LOOK_MENU_PAD;
    for (int i = 0; i < menus[menu].count; i++) {
        const struct menu_item *it = &menus[menu].items[i];
        if (it->label == NULL) {
            h += LOOK_MENU_SEPARATOR;
            continue;
        }
        h += LOOK_MENU_ROW;
        int32_t a = gfx_text_width(fonts.ui, it->label) + (it->command == CMD_UNDO ||
                                                          it->command == CMD_REDO ? 90 : 0);
        int32_t b = it->shortcut ? gfx_text_width(fonts.ui, it->shortcut) : 0;
        if (a > label_w) label_w = a;
        if (b > shortcut_w) shortcut_w = b;
    }
    int32_t w = LOOK_MENU_INDENT + label_w + 48 + shortcut_w + 14;
    if (w < 200)
        w = 200;
    struct gfx_rect title = menu_title_rect(menu);
    int32_t x = title.x;
    if (x + w > app.view.width - 4)
        x = app.view.width - 4 - w;
    if (x < 0)
        x = 0;
    return gfx_rect_make(x, MENU_BAR_H + 2, w, h);
}

static struct gfx_rect menu_extent(int menu)
{
    return look_flyout_extent(menu_popup_rect(menu));
}

static int32_t item_y(int menu, int index)
{
    int32_t y = menu_popup_rect(menu).y + LOOK_MENU_PAD;
    for (int i = 0; i < index; i++)
        y += menus[menu].items[i].label == NULL ? LOOK_MENU_SEPARATOR : LOOK_MENU_ROW;
    return y;
}

static int item_at(int32_t x, int32_t y)
{
    int menu = app.menu_open;
    if (menu < 0 || !gfx_rect_contains(menu_popup_rect(menu), x, y))
        return -1;
    for (int i = 0; i < menus[menu].count; i++) {
        const struct menu_item *it = &menus[menu].items[i];
        int32_t top = item_y(menu, i);
        int32_t h = it->label == NULL ? LOOK_MENU_SEPARATOR : LOOK_MENU_ROW;
        if (y >= top && y < top + h)
            return it->label != NULL && command_enabled(it->command) ? i : -1;
    }
    return -1;
}

void menu_open(int menu, bool select_first)
{
    toolbar_popup_close();
    if (app.menu_open >= 0)
        view_damage(menu_extent(app.menu_open));
    app.menu_open = menu;
    app.menu_hover = -1;
    if (select_first)
        for (int i = 0; i < menus[menu].count; i++)
            if (menus[menu].items[i].label != NULL &&
                command_enabled(menus[menu].items[i].command)) {
                app.menu_hover = i;
                break;
            }
    view_damage(menu_extent(menu));
    view_damage(app.view.menu_bar);
}

void menu_close(void)
{
    if (app.menu_open < 0)
        return;
    view_damage(menu_extent(app.menu_open));
    view_damage(app.view.menu_bar);
    app.menu_open = -1;
    app.menu_hover = -1;
}

static enum command choose(void)
{
    int menu = app.menu_open, i = app.menu_hover;
    if (menu < 0 || i < 0)
        return CMD_NONE;
    enum command c = menus[menu].items[i].command;
    menu_close();
    return command_enabled(c) ? c : CMD_NONE;
}

enum command menu_key(const struct input_event *e)
{
    int menu = app.menu_open;
    if (menu < 0)
        return CMD_NONE;
    int count = menus[menu].count;
    switch (e->key) {
    case KEY_UP:
    case KEY_DOWN: {
        int step = e->key == KEY_DOWN ? 1 : -1, i = app.menu_hover;
        for (int tries = 0; tries < count; tries++) {
            i = i < 0 ? (step > 0 ? 0 : count - 1) : (i + step + count) % count;
            if (menus[menu].items[i].label != NULL &&
                command_enabled(menus[menu].items[i].command))
                break;
        }
        app.menu_hover = i;
        view_damage(menu_popup_rect(menu));
        return CMD_NONE;
    }
    case KEY_LEFT:
    case KEY_RIGHT:
        menu_open((menu + (e->key == KEY_RIGHT ? 1 : MENU_COUNT - 1)) % MENU_COUNT, true);
        return CMD_NONE;
    case KEY_ENTER:
    case KEY_KP_ENTER:
    case KEY_SPACE:
        return choose();
    case KEY_ESCAPE:
    case KEY_F10:
        menu_close();
        return CMD_NONE;
    default:
        break;
    }
    uint32_t c = e->codepoint | 0x20;
    if (c >= 'a' && c <= 'z')
        for (int i = 0; i < count; i++) {
            const struct menu_item *it = &menus[menu].items[i];
            if (it->label != NULL && ((uint32_t)it->label[0] | 0x20) == c &&
                command_enabled(it->command)) {
                app.menu_hover = i;
                return choose();
            }
        }
    return CMD_NONE;
}

enum command menu_pointer(const struct input_event *e, bool *consumed)
{
    *consumed = false;
    int menu = app.menu_open;
    if (menu < 0)
        return CMD_NONE;
    *consumed = true;
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool released = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    int title = menu_title_at(e->x, e->y);
    if (title >= 0) {
        if (pressed && title == menu)
            menu_close();
        else if (title != menu)
            menu_open(title, false);
        return CMD_NONE;
    }
    int hit = item_at(e->x, e->y);
    if (hit != app.menu_hover) {
        app.menu_hover = hit;
        view_damage(menu_popup_rect(menu));
    }
    if (released && hit >= 0)
        return choose();
    if (pressed && !gfx_rect_contains(menu_popup_rect(menu), e->x, e->y)) {
        menu_close();
        *consumed = false;                  /* the click also acts below */
    }
    return CMD_NONE;
}

void menu_bar_paint(struct gfx_surface *s, struct gfx_rect clip)
{
    struct gfx_rect bar = app.view.menu_bar;
    if (!gfx_rect_overlaps(bar, clip))
        return;
    look_menu_bar(s, bar);
    for (int i = 0; i < MENU_COUNT; i++) {
        unsigned flags = app.menu_open == i ? LOOK_ON
                       : app.menu_bar_hover == i && !dialog_open() ? LOOK_HOT : 0;
        look_menu_title(s, menu_title_rect(i), menus[i].title, flags);
    }
    /* The picture's name, quietly on the right (full screen from the
     * console there is no title bar to show it). */
    char title[FILE_PATH_MAX + 32];
    snprintf(title, sizeof title, "%s%s", history_modified(&app.hist) ? "*" : "",
             app.path[0] ? app.path : "Untitled");
    int32_t x = menu_title_rect(MENU_COUNT - 1).x + menu_title_rect(MENU_COUNT - 1).w + 24;
    gfx_draw_text_in(s, fonts.ui, gfx_rect_make(x, bar.y, bar.w - x - 12, bar.h - 1), title,
                     GFX_ALIGN_RIGHT, LOOK_TEXT_3);
}

void menu_popup_paint(struct gfx_surface *s, struct gfx_rect clip)
{
    int menu = app.menu_open;
    if (menu < 0 || !gfx_rect_overlaps(menu_extent(menu), clip))
        return;
    struct gfx_rect r = menu_popup_rect(menu);
    look_menu(s, r);
    for (int i = 0; i < menus[menu].count; i++) {
        const struct menu_item *it = &menus[menu].items[i];
        int32_t y = item_y(menu, i);
        if (it->label == NULL) {
            look_menu_separator(s, r.x, y, r.w);
            continue;
        }
        bool enabled = command_enabled(it->command);
        unsigned flags = (!enabled ? LOOK_OFF : i == app.menu_hover ? LOOK_HOT : 0) |
                         (command_checked(it->command) ? LOOK_ON : 0);
        look_menu_item(s, gfx_rect_make(r.x, y, r.w, LOOK_MENU_ROW), item_label(it),
                       it->shortcut, flags);
    }
}

/* ----------------------------------------------------------- status bar -- */

/*
 * The zoom slider: the left half covers 12.5% to 100%, the right half
 * 100% to 800% - so 100% sits in the middle and each half has room.
 */
uint32_t zoom_to_permille(int32_t zoom)
{
    if (zoom <= ZOOM_ONE)
        return (uint32_t)((zoom - ZOOM_MIN) * 500 / (ZOOM_ONE - ZOOM_MIN));
    return (uint32_t)(500 + (zoom - ZOOM_ONE) * 500 / (ZOOM_MAX - ZOOM_ONE));
}

int32_t zoom_from_permille(uint32_t permille)
{
    if (permille > 1000)
        permille = 1000;
    if (permille <= 500)
        return ZOOM_MIN + (int32_t)((permille * (ZOOM_ONE - ZOOM_MIN) + 250) / 500);
    return ZOOM_ONE + (int32_t)(((permille - 500) * (ZOOM_MAX - ZOOM_ONE) + 250) / 500);
}

#define ZOOM_BUTTON 22
#define ZOOM_SLIDER 120

struct gfx_rect status_zoom_button(int which)
{
    struct gfx_rect bar = app.view.status;
    int32_t right = bar.x + bar.w - 8;
    int32_t x = which == 1 ? right - ZOOM_BUTTON : right - 2 * ZOOM_BUTTON - ZOOM_SLIDER - 8;
    return gfx_rect_make(x, bar.y + (bar.h - ZOOM_BUTTON) / 2, ZOOM_BUTTON, ZOOM_BUTTON);
}

struct gfx_rect status_zoom_slider(void)
{
    struct gfx_rect minus = status_zoom_button(0);
    return gfx_rect_make(minus.x + ZOOM_BUTTON + 4, app.view.status.y + 2, ZOOM_SLIDER,
                         app.view.status.h - 4);
}

/* 1234567 -> "1.2 MB". */
static void human_size(uint64_t n, char *out, size_t size)
{
    if (n < 1024)
        snprintf(out, size, "%lu bytes", (unsigned long)n);
    else if (n < 1024 * 1024)
        snprintf(out, size, "%lu.%lu KB", (unsigned long)(n / 1024),
                 (unsigned long)(n % 1024 * 10 / 1024));
    else
        snprintf(out, size, "%lu.%lu MB", (unsigned long)(n >> 20),
                 (unsigned long)((n & 0xFFFFF) * 10 >> 20));
}

void status_paint(struct gfx_surface *s, struct gfx_rect clip)
{
    struct gfx_rect bar = app.view.status;
    if (!gfx_rect_overlaps(bar, clip))
        return;
    gfx_fill_rect(s, bar, LOOK_TOOLBAR);
    gfx_draw_hline(s, bar.x, bar.y, bar.w, gfx_rgba(0x00, 0x00, 0x00, 0x60));

    /* The zoom controls, right. */
    char zoom[16];
    int32_t z = app.view.zoom;
    if (z % ZOOM_ONE == 0 || (z * 100) % ZOOM_ONE == 0)
        snprintf(zoom, sizeof zoom, "%d%%", (int)(z * 100 / ZOOM_ONE));
    else
        snprintf(zoom, sizeof zoom, "%d.%d%%", (int)(z * 100 / ZOOM_ONE),
                 (int)(z * 1000 / ZOOM_ONE % 10));
    struct gfx_rect minus = status_zoom_button(0), plus = status_zoom_button(1);
    look_button(s, minus, "\xE2\x88\x92", LOOK_BUTTON_FLAT, 0);
    look_button(s, plus, "+", LOOK_BUTTON_FLAT, 0);
    look_slider(s, status_zoom_slider(), zoom_to_permille(z), app.drag == DRAG_ZOOM_SLIDER ?
                                                               LOOK_DOWN : 0);
    int32_t right = minus.x - 6;
    gfx_draw_text_in(s, fonts.ui, gfx_rect_make(right - 56, bar.y + 1, 52, bar.h - 1), zoom,
                     GFX_ALIGN_RIGHT, LOOK_TEXT);
    right -= 64;

    /* The facts, right to left. */
    char pos[40] = "", sel[40] = "", size[48], file[40] = "";
    if (app.mouse_in_canvas)
        snprintf(pos, sizeof pos, "%d, %dpx", (int)view_to_canvas_x(app.mouse_x),
                 (int)view_to_canvas_y(app.mouse_y));
    struct gfx_rect sr = tools_selection_rect();
    if (app.drag == DRAG_MARQUEE)
        sr = gfx_rect_make(0, 0, 0, 0);     /* (the marquee shows below) */
    if (!gfx_rect_empty(sr))
        snprintf(sel, sizeof sel, "Selection %d \xC3\x97 %dpx", (int)sr.w, (int)sr.h);
    if (app.drag == DRAG_CANVAS)
        snprintf(size, sizeof size, "New size %d \xC3\x97 %dpx", (int)app.canvas_w,
                 (int)app.canvas_h);
    else
        snprintf(size, sizeof size, "%d \xC3\x97 %dpx", (int)app.img.width, (int)app.img.height);
    if (app.file_size > 0) {
        char h[24];
        human_size(app.file_size, h, sizeof h);
        snprintf(file, sizeof file, "Size on disk: %s", h);
    }
    const char *parts[] = { file, size, sel, pos };
    const int32_t minimum[] = { 150, 140, 150, 100 };
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        int32_t w = gfx_text_width(fonts.ui, parts[i]) + 20;
        if (w < minimum[i])
            w = minimum[i];
        if (right - w < bar.w / 4)
            break;                          /* a narrow window: drop the rest */
        look_separator_v(s, right, bar.y + 6, bar.h - 12);
        gfx_draw_text_in(s, fonts.ui, gfx_rect_make(right - w + 10, bar.y + 1, w - 14, bar.h - 1),
                         parts[i], GFX_ALIGN_LEFT, LOOK_TEXT_2);
        right -= w;
    }

    /* Left: a passing message, the hint under the pointer, or nothing. */
    const char *left = app.status;
    uint32_t color = app.status_is_error ? COLOR_ERROR : LOOK_TEXT;
    if (left[0] == '\0') {
        left = toolbar_hint();
        color = LOOK_TEXT_3;
    }
    if (left != NULL)
        gfx_draw_text_in(s, fonts.ui,
                         gfx_rect_make(bar.x + 12, bar.y + 1, right - bar.x - 16, bar.h - 1),
                         left, GFX_ALIGN_LEFT, color);
}
