/*
 * chrome.c - everything around the text: the menu bar and its menus, the
 * find bar, the status bar, and the dialogs (message boxes and the "type
 * a path" box).
 *
 * The word "chrome" is the usual name for the parts of a window that
 * aren't its content. These pieces draw from the application state
 * (struct app, notepad.h) and turn input into ANSWERS - "the user chose
 * Save as", "button 1 was pressed" - that main.c acts on. They never
 * change the document themselves.
 *
 * All of it is drawn in the desktop's dark, flat look with the shared
 * library look/look.h: a dark menu bar whose menus drop down as rounded
 * flyouts, a dark status bar, and dialogs as rounded dark boxes with the
 * default button in the accent colour.
 *
 * Dialogs are drawn INSIDE the window, over the dimmed editor, and are
 * modal: while one is open, all input goes to it. That works the same on
 * the desktop and full screen from the console, where there is no window
 * manager to open a second window with.
 */
#include "notepad.h"

/* ---------------------------------------------------------------- menus -- */

#define MENU_ROW        LOOK_MENU_ROW
#define MENU_SEPARATOR  LOOK_MENU_SEPARATOR
#define MENU_PAD        LOOK_MENU_PAD

struct menu_item {
    const char  *label;                 /* NULL: a separator line          */
    const char  *shortcut;
    enum command command;
};

/* The File menu: its fixed items, then (when there are any) a separator
 * and the recent files, then a separator and Exit. Rebuilt by
 * menu_set_recent(). */
static const struct menu_item file_fixed[] = {
    { "New",            "Ctrl+N",       CMD_NEW },
    { "Open...",        "Ctrl+O",       CMD_OPEN },
    { "Save",           "Ctrl+S",       CMD_SAVE },
    { "Save as...",     "Ctrl+Shift+S", CMD_SAVE_AS },
    { "Reload from disk", "",           CMD_RELOAD },
};
#define FILE_FIXED   (int)(sizeof file_fixed / sizeof file_fixed[0])
#define FILE_ITEMS   (FILE_FIXED + 1 + RECENT_MAX + 2)
#define RECENT_LABEL 64
static struct menu_item file_items[FILE_ITEMS];
static char recent_labels[RECENT_MAX][RECENT_LABEL];

static const struct menu_item edit_items[] = {
    { "Undo",           "Ctrl+Z",       CMD_UNDO },
    { "Redo",           "Ctrl+Y",       CMD_REDO },
    { NULL,             NULL,           CMD_NONE },
    { "Cut",            "Ctrl+X",       CMD_CUT },
    { "Copy",           "Ctrl+C",       CMD_COPY },
    { "Paste",          "Ctrl+V",       CMD_PASTE },
    { "Delete",         "Del",          CMD_DELETE },
    { NULL,             NULL,           CMD_NONE },
    { "Select all",     "Ctrl+A",       CMD_SELECT_ALL },
    { "Select line",    "Ctrl+L",       CMD_SELECT_LINE },
};

static const struct menu_item search_items[] = {
    { "Find...",        "Ctrl+F",       CMD_FIND },
    { "Find next",      "F3",           CMD_FIND_NEXT },
    { "Find previous",  "Shift+F3",     CMD_FIND_PREVIOUS },
    { "Replace...",     "Ctrl+H",       CMD_REPLACE },
    { NULL,             NULL,           CMD_NONE },
    { "Go to line...",  "Ctrl+G",       CMD_GO_TO },
};

static const struct menu_item format_items[] = {
    { "Unix line endings (LF)",       "", CMD_EOL_LF },
    { "Windows line endings (CRLF)",  "", CMD_EOL_CRLF },
    { "Classic Mac line endings (CR)", "", CMD_EOL_CR },
    { "Byte order mark",              "", CMD_BOM },
    { NULL,             NULL,           CMD_NONE },
    { "Indent lines",   "Tab",          CMD_INDENT },
    { "Unindent lines", "Shift+Tab",    CMD_UNINDENT },
    { "Keep indentation on Enter", "",  CMD_AUTO_INDENT },
    { "Tab key types spaces", "",       CMD_SPACES },
};

static const struct menu_item view_items[] = {
    { "Word wrap",      "Alt+Z",        CMD_WORD_WRAP },
    { NULL,             NULL,           CMD_NONE },
    { "Zoom in",        "Ctrl++",       CMD_ZOOM_IN },
    { "Zoom out",       "Ctrl+-",       CMD_ZOOM_OUT },
    { "Reset zoom",     "Ctrl+0",       CMD_ZOOM_RESET },
};

#define ITEMS(a) (const struct menu_item *)a, (int)(sizeof a / sizeof a[0])
static struct {
    const char             *title;
    const struct menu_item *items;
    int                     count;
} menus[MENU_COUNT] = {
    { "File", file_items, 0 },          /* filled by menu_set_recent()    */
    { "Edit", ITEMS(edit_items) },
    { "Search", ITEMS(search_items) },
    { "Format", ITEMS(format_items) },
    { "View", ITEMS(view_items) },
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
            /* "1  /disk/notes.txt"; a long path keeps its end. */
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
    const struct document *doc = &app.doc;
    switch (c) {
    case CMD_UNDO:   return doc_can_undo(doc) && !doc->read_only;
    case CMD_REDO:   return doc_can_redo(doc) && !doc->read_only;
    case CMD_CUT:
    case CMD_DELETE: return doc_has_selection(doc) && !doc->read_only;
    case CMD_COPY:   return doc_has_selection(doc);
    case CMD_PASTE:  return (app.scene || clipboard_has(CLIPBOARD_TEXT)) && !doc->read_only;
    case CMD_RELOAD: return doc->path[0] != '\0' && doc->disk.known;
    case CMD_FIND_NEXT:
    case CMD_FIND_PREVIOUS: return app.find.find.length > 0;
    case CMD_REPLACE:
    case CMD_INDENT:
    case CMD_UNINDENT:
    case CMD_EOL_LF:
    case CMD_EOL_CRLF:
    case CMD_EOL_CR:
    case CMD_BOM:    return !doc->read_only;
    case CMD_ZOOM_IN:  return app.text_size < zoom_sizes[ZOOM_STEPS - 1];
    case CMD_ZOOM_OUT: return app.text_size > zoom_sizes[0];
    default:         return c != CMD_NONE;
    }
}

/* Menu items that show a check mark when on. */
static bool command_checked(enum command c)
{
    const struct document *doc = &app.doc;
    switch (c) {
    case CMD_WORD_WRAP:   return app.view.wrap;
    case CMD_EOL_LF:      return doc->eol == EOL_LF;
    case CMD_EOL_CRLF:    return doc->eol == EOL_CRLF;
    case CMD_EOL_CR:      return doc->eol == EOL_CR;
    case CMD_BOM:         return doc->bom;
    case CMD_AUTO_INDENT: return app.auto_indent;
    case CMD_SPACES:      return app.insert_spaces;
    default:              return false;
    }
}

struct gfx_rect menu_title_rect(int menu)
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

struct gfx_rect menu_popup_rect(int menu)
{
    int32_t label_w = 0, shortcut_w = 0, h = 2 * MENU_PAD;
    for (int i = 0; i < menus[menu].count; i++) {
        const struct menu_item *it = &menus[menu].items[i];
        if (it->label == NULL) {
            h += MENU_SEPARATOR;
            continue;
        }
        h += MENU_ROW;
        int32_t a = gfx_text_width(fonts.ui, it->label);
        int32_t b = gfx_text_width(fonts.ui, it->shortcut);
        if (a > label_w) label_w = a;
        if (b > shortcut_w) shortcut_w = b;
    }
    int32_t w = LOOK_MENU_INDENT + label_w + 48 + shortcut_w + 14;
    if (w < 200)
        w = 200;
    struct gfx_rect title = menu_title_rect(menu);
    int32_t x = title.x;
    /* Keep it inside the window. */
    if (x + w > app.view.width - 4)
        x = app.view.width - 4 - w;
    if (x < 0)
        x = 0;
    return gfx_rect_make(x, MENU_BAR_H + 2, w, h);
}

struct gfx_rect menu_extent(int menu)
{
    return look_flyout_extent(menu_popup_rect(menu));
}

static int32_t item_y(int menu, int index)
{
    int32_t y = menu_popup_rect(menu).y + MENU_PAD;
    for (int i = 0; i < index; i++)
        y += menus[menu].items[i].label == NULL ? MENU_SEPARATOR : MENU_ROW;
    return y;
}

/* The enabled item under (x, y) in the open menu, or -1. */
static int item_at(int32_t x, int32_t y)
{
    int menu = app.menu_open;
    if (menu < 0 || !gfx_rect_contains(menu_popup_rect(menu), x, y))
        return -1;
    for (int i = 0; i < menus[menu].count; i++) {
        const struct menu_item *it = &menus[menu].items[i];
        int32_t top = item_y(menu, i);
        int32_t h = it->label == NULL ? MENU_SEPARATOR : MENU_ROW;
        if (y >= top && y < top + h)
            return it->label != NULL && command_enabled(it->command) ? i : -1;
    }
    return -1;
}

void menu_open(int menu, bool select_first)
{
    if (app.menu_open >= 0)
        view_damage(&app.view, menu_extent(app.menu_open));
    app.menu_open = menu;
    app.menu_hover = -1;
    if (select_first)
        for (int i = 0; i < menus[menu].count; i++)
            if (menus[menu].items[i].label != NULL && command_enabled(menus[menu].items[i].command)) {
                app.menu_hover = i;
                break;
            }
    view_damage(&app.view, menu_extent(menu));
    view_damage(&app.view, app.view.menu_bar);
}

void menu_close(void)
{
    if (app.menu_open < 0)
        return;
    view_damage(&app.view, menu_extent(app.menu_open));
    view_damage(&app.view, app.view.menu_bar);
    app.menu_open = -1;
    app.menu_hover = -1;
}

/* Choose the hovered item: its command, with the menu closed. */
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
        view_damage(&app.view, menu_popup_rect(menu));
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
    /* A letter: the first enabled item starting with it. */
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
            menu_close();                   /* a second click on the title */
        else if (title != menu)
            menu_open(title, false);        /* sliding along the bar */
        return CMD_NONE;
    }
    int hit = item_at(e->x, e->y);
    if (hit != app.menu_hover && (hit >= 0 || gfx_rect_contains(menu_popup_rect(menu), e->x, e->y) ||
                                  !(e->buttons & BUTTON_LEFT))) {
        app.menu_hover = hit;
        view_damage(&app.view, menu_popup_rect(menu));
    }
    if (released && hit >= 0)
        return choose();
    if (pressed && !gfx_rect_contains(menu_popup_rect(menu), e->x, e->y))
        menu_close();                       /* a click elsewhere: just close */
    return CMD_NONE;
}

void menu_bar_paint(struct gfx_surface *s)
{
    struct gfx_rect bar = app.view.menu_bar;
    if (gfx_rect_empty(gfx_rect_intersect(bar, s->clip)))
        return;
    look_menu_bar(s, bar);
    for (int i = 0; i < MENU_COUNT; i++) {
        unsigned flags = app.menu_open == i ? LOOK_ON
                       : app.menu_bar_hover == i && app.dialog.kind == DIALOG_NONE ? LOOK_HOT : 0;
        look_menu_title(s, menu_title_rect(i), menus[i].title, flags);
    }
    /* Full screen there is no title bar: say what is being edited here. */
    if (!app.scene && wm_standalone()) {
        char title[FILE_PATH_MAX + 32];
        snprintf(title, sizeof title, "%s%s - Notepad", doc_modified(&app.doc) ? "*" : "",
                 app.doc.path[0] ? app.doc.path : "Untitled");
        int32_t x = menu_title_rect(MENU_COUNT - 1).x + menu_title_rect(MENU_COUNT - 1).w + 24;
        gfx_draw_text_in(s, fonts.ui, gfx_rect_make(x, bar.y, bar.w - x - 12, bar.h - 1), title,
                         GFX_ALIGN_RIGHT, LOOK_TEXT_3);
    }
}

void menu_popup_paint(struct gfx_surface *s)
{
    int menu = app.menu_open;
    if (menu < 0 || gfx_rect_empty(gfx_rect_intersect(menu_extent(menu), s->clip)))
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
        unsigned flags = !enabled ? LOOK_OFF : i == app.menu_hover ? LOOK_HOT : 0;
        if (command_checked(it->command))
            flags |= LOOK_ON;
        look_menu_item(s, gfx_rect_make(r.x, y, r.w, MENU_ROW), it->label, it->shortcut, flags);
    }
}

/* ----------------------------------------------------------- status bar -- */

/* 1234567 -> "1,234,567". */
static void group_digits(uint64_t n, char *out, size_t size)
{
    char digits[32];
    size_t count = snprintf(digits, sizeof digits, "%lu", (unsigned long)n);
    size_t o = 0;
    for (size_t i = 0; i < count && o + 2 < size; i++) {
        if (i > 0 && (count - i) % 3 == 0)
            out[o++] = ',';
        out[o++] = digits[i];
    }
    out[o] = '\0';
}

void status_paint(struct gfx_surface *s)
{
    struct gfx_rect bar = app.view.status;
    if (gfx_rect_empty(gfx_rect_intersect(bar, s->clip)))
        return;
    const struct document *doc = &app.doc;
    gfx_fill_rect(s, bar, LOOK_TOOLBAR);
    gfx_draw_hline(s, bar.x, bar.y, bar.w, gfx_rgba(0x00, 0x00, 0x00, 0x60));

    /* Right to left: position, zoom, size, line endings, encoding. */
    char position[96], size[48], bytes[32], zoom[16], line_text[32], col_text[32];
    size_t line = tb_line_of(&doc->text, doc->caret);
    group_digits(line + 1, line_text, sizeof line_text);
    group_digits(doc_column(doc, doc->caret) + 1, col_text, sizeof col_text);
    snprintf(position, sizeof position, "Ln %s, Col %s", line_text, col_text);
    if (doc_has_selection(doc)) {
        char n[32];
        group_digits(doc_sel_end(doc) - doc_sel_start(doc), n, sizeof n);
        size_t used = strlen(position);
        snprintf(position + used, sizeof position - used, "  (%s selected)", n);
    }
    snprintf(zoom, sizeof zoom, "%d%%", (int)(app.text_size * 100 / ZOOM_DEFAULT_SIZE));
    group_digits(doc_file_size(doc), bytes, sizeof bytes);
    snprintf(size, sizeof size, "%s byte%s", bytes, doc_file_size(doc) == 1 ? "" : "s");
    const char *eol = doc->eol == EOL_CRLF ? "Windows (CRLF)"
                    : doc->eol == EOL_CR ? "Classic Mac (CR)"
                    : doc->eol == EOL_MIXED ? "Mixed line endings" : "Unix (LF)";
    const char *encoding = doc->binary ? "Binary" : doc->bom ? "UTF-8 with BOM" : "UTF-8";
    const char *parts[] = { position, zoom, size, eol, encoding };
    const int32_t minimum[] = { 150, 56, 96, 110, 104 };
    int32_t right = bar.x + bar.w - 4;
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        int32_t w = gfx_text_width(fonts.ui, parts[i]) + 20;
        if (w < minimum[i])
            w = minimum[i];
        if (right - w < bar.w / 3)
            break;                          /* a narrow window: drop the rest */
        gfx_draw_text_in(s, fonts.ui, gfx_rect_make(right - w + 10, bar.y + 1, w - 20, bar.h - 1),
                         parts[i], GFX_ALIGN_LEFT, LOOK_TEXT_2);
        look_separator_v(s, right - w, bar.y + 6, bar.h - 12);
        right -= w;
    }

    /* Left: a passing message, else the document's state. */
    const char *left = app.status;
    uint32_t color = app.status_is_error ? COLOR_ERROR : LOOK_TEXT;
    if (left[0] == '\0') {
        color = LOOK_TEXT_3;
        left = doc->read_only ? "Read-only"
             : doc->file_read_only ? (doc_modified(doc) ? "Modified - the file is read-only"
                                                        : "The file is read-only")
             : doc_modified(doc) ? "Modified" : "";
    }
    gfx_draw_text_in(s, fonts.ui,
                     gfx_rect_make(bar.x + 12, bar.y + 1, right - bar.x - 16, bar.h - 1),
                     left, GFX_ALIGN_LEFT, color);
}

/* ------------------------------------------------------------- find bar -- */

/*
 *   [ Find:  text to find_________ ] [Aa] [W] [Wrap] [<] [>] [x]
 *   [ Replace: replacement_________ ] [Replace] [Replace all]
 *
 * The toggles are lit when on: match case, whole words, wrap around.
 */
#define FIND_PAD     8
#define FIND_GAP     6
#define TOGGLE_W     40
#define ICON_W       32
#define REPLACE_W    84
#define REPLACE_ALL_W 100

struct gfx_rect find_part_rect(int part)
{
    struct gfx_rect bar = app.view.find;
    int32_t h = LOOK_FIELD_H, y1 = bar.y + (FIND_ROW_H - h) / 2, y2 = y1 + FIND_ROW_H;
    int32_t right = bar.x + bar.w - FIND_PAD;
    /* Row 1, from the right: close, next, previous, wrap, word, case. */
    int32_t x_close = right - ICON_W;
    int32_t x_next = x_close - FIND_GAP - ICON_W;
    int32_t x_prev = x_next - ICON_W;
    int32_t x_wrap = x_prev - FIND_GAP - TOGGLE_W - 8;
    int32_t x_word = x_wrap - TOGGLE_W;
    int32_t x_case = x_word - TOGGLE_W;
    int32_t field_w = x_case - FIND_GAP - (bar.x + FIND_PAD);
    if (field_w < 60)
        field_w = 60;
    switch (part) {
    case FIND_FIELD:        return gfx_rect_make(bar.x + FIND_PAD, y1, field_w, h);
    case FIND_TOGGLE_CASE:  return gfx_rect_make(x_case, y1, TOGGLE_W - 2, h);
    case FIND_TOGGLE_WORD:  return gfx_rect_make(x_word, y1, TOGGLE_W - 2, h);
    case FIND_TOGGLE_WRAP:  return gfx_rect_make(x_wrap, y1, TOGGLE_W + 6, h);
    case FIND_PREV:         return gfx_rect_make(x_prev, y1, ICON_W - 2, h);
    case FIND_NEXT:         return gfx_rect_make(x_next, y1, ICON_W - 2, h);
    case FIND_CLOSE:        return gfx_rect_make(x_close, y1, ICON_W, h);
    case REPLACE_FIELD:
        if (!app.find.replace)
            break;
        return gfx_rect_make(bar.x + FIND_PAD, y2, field_w, h);
    case FIND_REPLACE_ONE:
        if (!app.find.replace)
            break;
        return gfx_rect_make(x_case, y2, REPLACE_W, h);
    case FIND_REPLACE_ALL:
        if (!app.find.replace)
            break;
        return gfx_rect_make(x_case + REPLACE_W + FIND_GAP, y2, REPLACE_ALL_W, h);
    default:
        break;
    }
    return gfx_rect_make(0, 0, 0, 0);
}

int find_part_at(int32_t x, int32_t y)
{
    if (!app.find.open)
        return FIND_NONE;
    for (int part = 0; part < FIND_PARTS; part++)
        if (gfx_rect_contains(find_part_rect(part), x, y))
            return part;
    return FIND_NONE;
}

static unsigned part_flags(int part)
{
    const struct find_bar *f = &app.find;
    return (f->hover == part ? LOOK_HOT : 0) | (f->pressed == part && f->hover == part ? LOOK_DOWN : 0);
}

void find_bar_paint(struct gfx_surface *s)
{
    const struct find_bar *f = &app.find;
    struct gfx_rect bar = app.view.find;
    if (!f->open || gfx_rect_empty(gfx_rect_intersect(bar, s->clip)))
        return;
    gfx_fill_rect(s, bar, LOOK_TOOLBAR);
    gfx_draw_hline(s, bar.x, bar.y + bar.h - 1, bar.w, gfx_rgba(0x00, 0x00, 0x00, 0x60));

    struct gfx_rect field = find_part_rect(FIND_FIELD);
    look_edit_draw(s, field, &f->find, "Find", f->focus == FIND_FIELD ? LOOK_FOCUS : 0);
    if (f->not_found && f->find.length > 0)
        gfx_draw_rect(s, field, 1, COLOR_ERROR);
    static const struct { int part; const char *label; } toggles[] = {
        { FIND_TOGGLE_CASE, "Aa" }, { FIND_TOGGLE_WORD, "W" }, { FIND_TOGGLE_WRAP, "Wrap" },
    };
    const bool on[] = { f->match_case, f->whole_word, f->wrap };
    for (int i = 0; i < 3; i++)
        look_button(s, find_part_rect(toggles[i].part), toggles[i].label,
                    on[i] ? LOOK_BUTTON_PRIMARY : LOOK_BUTTON_FLAT, part_flags(toggles[i].part));
    struct gfx_rect prev = find_part_rect(FIND_PREV), next = find_part_rect(FIND_NEXT);
    struct gfx_rect close = find_part_rect(FIND_CLOSE);
    uint32_t c = look_button(s, prev, NULL, LOOK_BUTTON_FLAT, part_flags(FIND_PREV));
    look_chevron(s, prev.x + prev.w / 2.0f, prev.y + prev.h / 2.0f, 0, c == 0 ? LOOK_TEXT : c);
    c = look_button(s, next, NULL, LOOK_BUTTON_FLAT, part_flags(FIND_NEXT));
    look_chevron(s, next.x + next.w / 2.0f, next.y + next.h / 2.0f, 1, c == 0 ? LOOK_TEXT : c);
    look_button(s, close, "\xC3\x97", LOOK_BUTTON_FLAT, part_flags(FIND_CLOSE));

    if (f->replace) {
        look_edit_draw(s, find_part_rect(REPLACE_FIELD), &f->with, "Replace with",
                       f->focus == REPLACE_FIELD ? LOOK_FOCUS : 0);
        unsigned off = app.doc.read_only ? LOOK_OFF : 0;
        look_button(s, find_part_rect(FIND_REPLACE_ONE), "Replace", LOOK_BUTTON_NORMAL,
                    part_flags(FIND_REPLACE_ONE) | off);
        look_button(s, find_part_rect(FIND_REPLACE_ALL), "Replace all", LOOK_BUTTON_NORMAL,
                    part_flags(FIND_REPLACE_ALL) | off);
    }
}

/* -------------------------------------------------------------- dialogs -- */

/*
 *   +----------------------------------------------+
 *   |  (icon)  Title                               |   DIALOG_TOP above the title
 *   |          The message, wrapped...             |
 *   |                                              |
 *   |                       [ Cancel ] [   Save  ] |   DIALOG_FOOTER: the buttons
 *   +----------------------------------------------+
 *
 * A prompt has no icon: its title, a line of text, the field and room
 * for an error under it.
 */
#define DIALOG_PAD     22
#define DIALOG_TOP     20
#define DIALOG_FOOTER  70
#define BUTTON_W       96
#define BUTTON_H       LOOK_BUTTON_H
#define BUTTON_GAP     8
#define ICON_SIZE      40
#define SHADOW         24               /* how far the box's shadow reaches */

static void dialog_open_common(int purpose, const char *title, const char *text)
{
    struct dialog *d = &app.dialog;
    memset(d, 0, sizeof *d);
    d->purpose = purpose;
    d->hover = d->pressed = -1;
    strlcpy(d->title, title, sizeof d->title);
    strlcpy(d->text, text, sizeof d->text);
    menu_close();
}

void dialog_message(int purpose, enum dialog_icon icon, const char *title, const char *text,
                    const char *const *buttons, int count, int focus, int cancel)
{
    dialog_open_common(purpose, title, text);
    struct dialog *d = &app.dialog;
    d->kind = DIALOG_MESSAGE;
    d->icon = icon;
    if (count > DIALOG_BUTTONS)
        count = DIALOG_BUTTONS;
    for (int i = 0; i < count; i++)
        d->buttons[i] = buttons[i];
    d->button_count = count;
    d->focus = focus;
    d->cancel = cancel;
    dialog_layout();
    view_damage_all(&app.view);             /* everything behind gets dimmed */
}

void dialog_prompt(int purpose, const char *title, const char *text, const char *value)
{
    dialog_open_common(purpose, title, text);
    struct dialog *d = &app.dialog;
    d->kind = DIALOG_PROMPT;
    d->buttons[0] = "OK";
    d->buttons[1] = "Cancel";
    d->button_count = 2;
    d->focus = 0;
    d->cancel = 1;
    look_edit_init(&d->field, d->field_text, sizeof d->field_text, 0, value);
    look_edit_select(&d->field, 0, d->field.length);    /* typing replaces it */
    dialog_layout();
    view_damage_all(&app.view);
}

void dialog_close(void)
{
    if (app.dialog.kind == DIALOG_NONE)
        return;
    app.dialog.kind = DIALOG_NONE;
    view_damage_all(&app.view);
}

static const struct gfx_font *title_font(void)
{
    return look_font(LOOK_FONT_MEDIUM);
}

/* Where the title and the text start: right of the icon, if there is one. */
static int32_t text_x(const struct dialog *d)
{
    return d->rect.x + DIALOG_PAD + (d->kind == DIALOG_MESSAGE ? ICON_SIZE + 16 : 0);
}

static int32_t message_text_width(const struct dialog *d)
{
    return d->rect.x + d->rect.w - DIALOG_PAD - text_x(d);
}

void dialog_layout(void)
{
    struct dialog *d = &app.dialog;
    int32_t w = 480;
    if (w > app.view.width - 16)
        w = app.view.width - 16;
    d->rect.w = w;
    d->rect.x = (app.view.width - d->rect.w) / 2;
    int32_t title_h = title_font()->line_height;
    int32_t body;
    if (d->kind == DIALOG_PROMPT) {
        /* Title, label, field, then room for an error of up to two lines. */
        body = DIALOG_TOP + title_h + 12 + 20 + 6 + BUTTON_H + 6 + 2 * fonts.ui->line_height;
    } else {
        int32_t text_h = gfx_text_wrapped_height(fonts.ui, d->text, message_text_width(d));
        body = DIALOG_TOP + title_h + 8 + text_h;
        if (body < DIALOG_TOP + ICON_SIZE)
            body = DIALOG_TOP + ICON_SIZE;
    }
    d->rect.h = body + DIALOG_FOOTER;
    d->rect.y = (app.view.height - d->rect.h) / 2;
    if (d->rect.y < 4)
        d->rect.y = 4;
}

static struct gfx_rect button_rect(int i)
{
    const struct dialog *d = &app.dialog;
    int32_t total = d->button_count * BUTTON_W + (d->button_count - 1) * BUTTON_GAP;
    int32_t x = d->rect.x + d->rect.w - DIALOG_PAD - total + i * (BUTTON_W + BUTTON_GAP);
    int32_t y = d->rect.y + d->rect.h - DIALOG_PAD - BUTTON_H;
    return gfx_rect_make(x, y, BUTTON_W, BUTTON_H);
}

static struct gfx_rect field_rect(void)
{
    const struct dialog *d = &app.dialog;
    int32_t y = d->rect.y + DIALOG_TOP + title_font()->line_height + 12 + 20 + 6;
    return gfx_rect_make(d->rect.x + DIALOG_PAD, y, d->rect.w - 2 * DIALOG_PAD, BUTTON_H);
}

static void damage_dialog(void)
{
    view_damage(&app.view, gfx_rect_inset(app.dialog.rect, SHADOW));
}

void dialog_paint(struct gfx_surface *s)
{
    const struct dialog *d = &app.dialog;
    if (d->kind == DIALOG_NONE)
        return;
    /* The editor behind is dimmed (painted under us, this frame). */
    look_dim(s, gfx_rect_make(0, 0, app.view.width, app.view.height));
    struct gfx_rect r = d->rect;
    if (gfx_rect_empty(gfx_rect_intersect(gfx_rect_inset(r, SHADOW), s->clip)))
        return;
    look_dialog(s, r, NULL);

    /* The title, and under it the text (a prompt: what to type). */
    int32_t x = text_x(d), y = r.y + DIALOG_TOP;
    const struct gfx_font *tf = title_font();
    gfx_draw_text_fit(s, tf, x, y, d->title, r.x + r.w - DIALOG_PAD - x, LOOK_TEXT);
    y += tf->line_height;
    if (d->kind == DIALOG_PROMPT) {
        gfx_draw_text_in(s, fonts.ui, gfx_rect_make(x, y + 12, r.w - 2 * DIALOG_PAD, 20),
                         d->text, GFX_ALIGN_LEFT, LOOK_TEXT_2);
        struct gfx_rect field = field_rect();
        look_edit_draw(s, field, &d->field, NULL, LOOK_FOCUS);
        if (d->error[0] != '\0')
            gfx_draw_text_wrapped(s, fonts.ui,
                                  gfx_rect_make(field.x + 2, field.y + field.h + 6, field.w - 4,
                                                2 * fonts.ui->line_height),
                                  d->error, GFX_ALIGN_LEFT, COLOR_ERROR);
    } else {
        static const enum look_badge badges[] = {
            [ICON_INFO] = LOOK_BADGE_INFO, [ICON_WARNING] = LOOK_BADGE_WARNING,
            [ICON_ERROR] = LOOK_BADGE_ERROR, [ICON_QUESTION] = LOOK_BADGE_QUESTION,
        };
        look_badge(s, r.x + DIALOG_PAD, r.y + DIALOG_TOP, ICON_SIZE, badges[d->icon]);
        int32_t text_h = gfx_text_wrapped_height(fonts.ui, d->text, message_text_width(d));
        gfx_draw_text_wrapped(s, fonts.ui, gfx_rect_make(x, y + 8, message_text_width(d),
                                                         text_h + 4),
                              d->text, GFX_ALIGN_LEFT, LOOK_TEXT_2);
    }

    /* The buttons; the one Enter presses is the accent-coloured one. */
    for (int i = 0; i < d->button_count; i++) {
        unsigned flags = (d->hover == i ? LOOK_HOT : 0) |
                         (d->pressed == i && d->hover == i ? LOOK_DOWN : 0);
        look_button(s, button_rect(i), d->buttons[i],
                    i == d->focus ? LOOK_BUTTON_PRIMARY : LOOK_BUTTON_NORMAL, flags);
    }
}

int dialog_key(const struct input_event *e)
{
    struct dialog *d = &app.dialog;
    if (d->kind == DIALOG_NONE || e->action == KEY_ACTION_RELEASE)
        return -1;
    if (e->key == KEY_ESCAPE)
        return d->cancel;
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER)
        return d->focus;
    if (d->kind == DIALOG_PROMPT) {
        if (look_edit_key(&d->field, e)) {
            d->error[0] = '\0';             /* typing makes the old error moot */
            damage_dialog();
        }
        return -1;
    }
    /* Message box: move between the buttons, Space presses. */
    if (e->key == KEY_LEFT || e->key == KEY_RIGHT || e->key == KEY_TAB) {
        bool back = e->key == KEY_LEFT || (e->key == KEY_TAB && (e->modifiers & MOD_SHIFT));
        d->focus = (d->focus + (back ? d->button_count - 1 : 1)) % d->button_count;
        damage_dialog();
        return -1;
    }
    if (e->key == KEY_SPACE)
        return d->focus;
    /* The first letter of a button's label presses it (S = Save, D =
     * Don't save, C = Cancel, Y = Yes, N = No...). */
    uint32_t c = e->codepoint | 0x20;
    if (c >= 'a' && c <= 'z' && !(e->modifiers & (MOD_CTRL | MOD_ALT)))
        for (int i = 0; i < d->button_count; i++)
            if (((uint32_t)d->buttons[i][0] | 0x20) == c)
                return i;
    return -1;
}

int dialog_pointer(const struct input_event *e)
{
    struct dialog *d = &app.dialog;
    if (d->kind == DIALOG_NONE)
        return -1;
    int hit = -1;
    for (int i = 0; i < d->button_count; i++)
        if (gfx_rect_contains(button_rect(i), e->x, e->y))
            hit = i;
    if (hit != d->hover) {
        d->hover = hit;
        damage_dialog();
    }
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool released = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (pressed) {
        d->pressed = hit;
        if (hit >= 0)
            damage_dialog();
        if (d->kind == DIALOG_PROMPT && gfx_rect_contains(field_rect(), e->x, e->y)) {
            look_edit_click(&d->field, field_rect(), e->x, (e->modifiers & MOD_SHIFT) != 0);
            damage_dialog();
        }
    } else if (released) {
        int was = d->pressed;
        d->pressed = -1;
        damage_dialog();
        if (was >= 0 && was == hit)
            return hit;
    } else if ((e->buttons & BUTTON_LEFT) && d->kind == DIALOG_PROMPT && d->pressed < 0 &&
               gfx_rect_contains(gfx_rect_inset(field_rect(), 40), e->x, e->y)) {
        look_edit_click(&d->field, field_rect(), e->x, true);   /* drag-select */
        damage_dialog();
    }
    return -1;
}
