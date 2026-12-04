/*
 * chrome.c - everything around the text: the menu bar and its menus, the
 * status bar, and the dialogs (message boxes and the "type a path" box).
 *
 * The word "chrome" is the usual name for the parts of a window that
 * aren't its content. These pieces draw from the application state
 * (struct app, notepad.h) and turn input into ANSWERS - "the user chose
 * Save as", "button 1 was pressed" - that main.c acts on. They never
 * change the document themselves.
 *
 * Dialogs are drawn INSIDE the window, over the dimmed editor, and are
 * modal: while one is open, all input goes to it. That works the same on
 * the desktop and full screen from the console, where there is no window
 * manager to open a second window with.
 */
#include "notepad.h"

/* ---------------------------------------------------------------- menus -- */

#define MENU_ROW        22
#define MENU_SEPARATOR  7
#define MENU_PAD        3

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
};

static struct {
    const char             *title;
    const struct menu_item *items;
    int                     count;
} menus[MENU_COUNT] = {
    { "File", file_items, 0 },          /* filled by menu_set_recent()    */
    { "Edit", edit_items, (int)(sizeof edit_items / sizeof edit_items[0]) },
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
    case CMD_PASTE:  return clipboard_has(CLIPBOARD_TEXT) && !doc->read_only;
    default:         return c != CMD_NONE;
    }
}

struct gfx_rect menu_title_rect(int menu)
{
    int32_t x = 4;
    for (int i = 0; i < menu; i++)
        x += gfx_text_width(fonts.ui, menus[i].title) + 18;
    return gfx_rect_make(x, 2, gfx_text_width(fonts.ui, menus[menu].title) + 18, MENU_BAR_H - 4);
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
    int32_t w = 34 + label_w + 36 + shortcut_w + 16;
    if (w < 180)
        w = 180;
    struct gfx_rect title = menu_title_rect(menu);
    int32_t x = title.x;
    /* Keep it inside the window. */
    if (x + w > app.view.width)
        x = app.view.width - w;
    if (x < 0)
        x = 0;
    return gfx_rect_make(x, MENU_BAR_H - 1, w, h);
}

struct gfx_rect menu_extent(int menu)
{
    struct gfx_rect r = menu_popup_rect(menu);
    return gfx_rect_make(r.x - 12, r.y - 12, r.w + 24, r.h + 26);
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
    gfx_fill_gradient(s, bar, gfx_rgb(0xFD, 0xFE, 0xFF), gfx_rgb(0xE6, 0xEC, 0xF4), GFX_VERTICAL);
    gfx_draw_hline(s, 0, bar.y + bar.h - 1, bar.w, gfx_rgb(0xB6, 0xBC, 0xCC));
    for (int i = 0; i < MENU_COUNT; i++) {
        struct gfx_rect r = menu_title_rect(i);
        if (app.menu_open == i) {
            fill_round_gradient(s, r, 2, gfx_rgb(0xE5, 0xF4, 0xFC), gfx_rgb(0xC4, 0xE5, 0xF6));
            gfx_draw_round_rect(s, r, 2, 1, gfx_rgb(0x56, 0x8D, 0xB6));
        } else if (app.menu_bar_hover == i && app.dialog.kind == DIALOG_NONE) {
            draw_hover(s, r);
        }
        gfx_draw_text_in(s, fonts.ui, r, menus[i].title, GFX_ALIGN_CENTER, COLOR_TEXT);
    }
    /* Full screen there is no title bar: say what is being edited here. */
    if (wm_standalone()) {
        char title[FILE_PATH_MAX + 32];
        snprintf(title, sizeof title, "%s%s - Notepad", doc_modified(&app.doc) ? "*" : "",
                 app.doc.path[0] ? app.doc.path : "Untitled");
        int32_t x = menu_title_rect(MENU_COUNT - 1).x + menu_title_rect(MENU_COUNT - 1).w + 24;
        gfx_draw_text_in(s, fonts.ui, gfx_rect_make(x, bar.y, bar.w - x - 10, bar.h - 1), title,
                         GFX_ALIGN_RIGHT, COLOR_TEXT_GREY);
    }
}

void menu_popup_paint(struct gfx_surface *s)
{
    int menu = app.menu_open;
    if (menu < 0 || gfx_rect_empty(gfx_rect_intersect(menu_extent(menu), s->clip)))
        return;
    struct gfx_rect r = menu_popup_rect(menu);
    struct gfx_rect shadow = r;
    shadow.y += 2;
    gfx_draw_shadow(s, shadow, 0, 8, gfx_rgba(0, 0, 0, 0x60));
    gfx_fill_rect(s, r, gfx_rgb(0xF0, 0xF0, 0xF0));
    gfx_draw_rect(s, r, 1, gfx_rgb(0x97, 0x97, 0x97));
    /* The classic icon column on the left, set off by a line. */
    gfx_draw_vline(s, r.x + 28, r.y + 2, r.h - 4, gfx_rgb(0xE2, 0xE3, 0xE3));
    gfx_draw_vline(s, r.x + 29, r.y + 2, r.h - 4, gfx_rgb(0xFF, 0xFF, 0xFF));
    for (int i = 0; i < menus[menu].count; i++) {
        const struct menu_item *it = &menus[menu].items[i];
        int32_t y = item_y(menu, i);
        if (it->label == NULL) {
            gfx_draw_hline(s, r.x + 30, y + 3, r.w - 33, gfx_rgb(0xE0, 0xE0, 0xE0));
            gfx_draw_hline(s, r.x + 30, y + 4, r.w - 33, gfx_rgb(0xFF, 0xFF, 0xFF));
            continue;
        }
        bool enabled = command_enabled(it->command);
        struct gfx_rect row = gfx_rect_make(r.x + MENU_PAD, y, r.w - 2 * MENU_PAD, MENU_ROW);
        if (i == app.menu_hover && enabled)
            draw_hover(s, row);
        uint32_t color = enabled ? COLOR_TEXT : COLOR_DISABLED;
        gfx_draw_text_in(s, fonts.ui, gfx_rect_make(r.x + 34, y, r.w - 44, MENU_ROW), it->label,
                         GFX_ALIGN_LEFT, color);
        gfx_draw_text_in(s, fonts.ui, gfx_rect_make(r.x + 34, y, r.w - 34 - 14, MENU_ROW),
                         it->shortcut, GFX_ALIGN_RIGHT,
                         enabled ? COLOR_TEXT_GREY : COLOR_DISABLED);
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
    gfx_fill_rect(s, bar, COLOR_WINDOW);
    gfx_draw_hline(s, bar.x, bar.y, bar.w, gfx_rgb(0xD7, 0xD7, 0xD7));

    /* Right to left: position, size, line endings, encoding. */
    char position[64], size[48], bytes[32];
    size_t line = tb_line_of(&doc->text, doc->caret);
    snprintf(position, sizeof position, "Ln %lu, Col %lu", (unsigned long)line + 1,
             (unsigned long)doc_column(doc, doc->caret) + 1);
    if (doc_has_selection(doc)) {
        size_t n = doc_sel_end(doc) - doc_sel_start(doc);
        size_t used = strlen(position);
        snprintf(position + used, sizeof position - used, "  (%lu selected)", (unsigned long)n);
    }
    group_digits(doc_file_size(doc), bytes, sizeof bytes);
    snprintf(size, sizeof size, "%s byte%s", bytes, doc_file_size(doc) == 1 ? "" : "s");
    const char *eol = doc->eol == EOL_CRLF ? "Windows (CRLF)"
                    : doc->eol == EOL_MIXED ? "Mixed (CRLF/LF)" : "Unix (LF)";
    const char *encoding = doc->binary ? "Binary" : doc->bom ? "UTF-8 with BOM" : "UTF-8";
    const char *parts[] = { position, size, eol, encoding };
    const int32_t minimum[] = { 150, 96, 110, 104 };
    int32_t right = bar.x + bar.w - 4;
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        int32_t w = gfx_text_width(fonts.ui, parts[i]) + 20;
        if (w < minimum[i])
            w = minimum[i];
        if (right - w < bar.w / 3)
            break;                          /* a narrow window: drop the rest */
        gfx_draw_text_in(s, fonts.ui, gfx_rect_make(right - w + 10, bar.y + 1, w - 20, bar.h - 1),
                         parts[i], GFX_ALIGN_LEFT, COLOR_TEXT);
        gfx_draw_vline(s, right - w, bar.y + 4, bar.h - 8, gfx_rgb(0xC8, 0xC8, 0xC8));
        right -= w;
    }

    /* Left: a passing message, else the document's state. */
    const char *left = app.status;
    uint32_t color = app.status_is_error ? COLOR_ERROR : COLOR_TEXT;
    if (left[0] == '\0') {
        color = COLOR_TEXT_GREY;
        left = doc->read_only ? "Read-only" : doc_modified(doc) ? "Modified" : "";
    }
    gfx_draw_text_in(s, fonts.ui, gfx_rect_make(bar.x + 8, bar.y + 1, right - bar.x - 16, bar.h - 1),
                     left, GFX_ALIGN_LEFT, color);
}

/* -------------------------------------------------------------- dialogs -- */

#define DIALOG_CAPTION 28
#define DIALOG_PAD     16
#define DIALOG_FOOTER  46
#define BUTTON_W       88
#define BUTTON_H       26
#define BUTTON_GAP     8
#define ICON_SIZE      32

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
    field_set(&d->field, value);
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

static int32_t message_text_width(const struct dialog *d)
{
    return d->rect.w - 3 * DIALOG_PAD - ICON_SIZE;
}

void dialog_layout(void)
{
    struct dialog *d = &app.dialog;
    int32_t w = 460;
    if (w > app.view.width - 16)
        w = app.view.width - 16;
    d->rect.w = w;
    int32_t body;
    if (d->kind == DIALOG_PROMPT) {
        /* Label, field, then room for an error of up to two lines. */
        body = DIALOG_PAD + 20 + 26 + 6 + 2 * fonts.ui->line_height + 8;
    } else {
        int32_t text_h = gfx_text_wrapped_height(fonts.ui, d->text, message_text_width(d));
        body = 2 * DIALOG_PAD + (text_h > ICON_SIZE ? text_h : ICON_SIZE);
    }
    d->rect.h = DIALOG_CAPTION + body + DIALOG_FOOTER;
    d->rect.x = (app.view.width - d->rect.w) / 2;
    d->rect.y = (app.view.height - d->rect.h) / 2;
    if (d->rect.y < 4)
        d->rect.y = 4;
}

static struct gfx_rect button_rect(int i)
{
    const struct dialog *d = &app.dialog;
    int32_t total = d->button_count * BUTTON_W + (d->button_count - 1) * BUTTON_GAP;
    int32_t x = d->rect.x + d->rect.w - DIALOG_PAD - total + i * (BUTTON_W + BUTTON_GAP);
    int32_t y = d->rect.y + d->rect.h - DIALOG_FOOTER + (DIALOG_FOOTER - BUTTON_H) / 2;
    return gfx_rect_make(x, y, BUTTON_W, BUTTON_H);
}

static struct gfx_rect field_rect(void)
{
    const struct dialog *d = &app.dialog;
    return gfx_rect_make(d->rect.x + DIALOG_PAD, d->rect.y + DIALOG_CAPTION + DIALOG_PAD + 20,
                         d->rect.w - 2 * DIALOG_PAD, 26);
}

static void damage_dialog(void)
{
    view_damage(&app.view, gfx_rect_inset(app.dialog.rect, 16));
}

/* A round coloured badge with a symbol: what kind of message this is. */
static void paint_icon(struct gfx_surface *s, int32_t x, int32_t y, enum dialog_icon icon)
{
    uint32_t color;
    const char *symbol;
    switch (icon) {
    case ICON_WARNING:  color = gfx_rgb(0xE8, 0xA3, 0x17); symbol = "!"; break;
    case ICON_ERROR:    color = gfx_rgb(0xD9, 0x34, 0x2B); symbol = "\xC3\x97"; break;   /* × */
    case ICON_QUESTION: color = gfx_rgb(0x2E, 0x7B, 0xD6); symbol = "?"; break;
    default:            color = gfx_rgb(0x2E, 0x7B, 0xD6); symbol = "i"; break;
    }
    float c = ICON_SIZE / 2.0f;
    gfx_fill_circle(s, (float)x + c, (float)y + c + 1.0f, c, gfx_rgba(0, 0, 0, 0x30));
    gfx_fill_circle(s, (float)x + c, (float)y + c, c - 0.5f, color);
    gfx_draw_circle(s, (float)x + c, (float)y + c, c - 2.0f, 1.0f, gfx_rgba(255, 255, 255, 0x60));
    gfx_draw_text_in(s, gfx_font_get(GFX_FONT_SANS_BOLD, 20),
                     gfx_rect_make(x, y, ICON_SIZE, ICON_SIZE), symbol, GFX_ALIGN_CENTER,
                     gfx_rgb(0xFF, 0xFF, 0xFF));
}

void dialog_paint(struct gfx_surface *s)
{
    const struct dialog *d = &app.dialog;
    if (d->kind == DIALOG_NONE)
        return;
    /* The editor behind is dimmed (painted under us, this frame). */
    gfx_fill_rect(s, gfx_rect_make(0, 0, app.view.width, app.view.height),
                  gfx_rgba(0x10, 0x18, 0x28, 0x50));
    struct gfx_rect r = d->rect;
    if (gfx_rect_empty(gfx_rect_intersect(gfx_rect_inset(r, 16), s->clip)))
        return;
    gfx_draw_shadow(s, r, 5, 12, gfx_rgba(0, 0, 0, 0x80));
    gfx_fill_round_rect(s, r, 5, COLOR_PAPER);

    /* Caption. */
    struct gfx_rect caption = gfx_rect_make(r.x, r.y, r.w, DIALOG_CAPTION);
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, caption));
    fill_round_gradient(s, gfx_rect_make(r.x, r.y, r.w, DIALOG_CAPTION + 8), 5,
                        gfx_rgb(0xE9, 0xF1, 0xFB), gfx_rgb(0xC6, 0xD8, 0xEE));
    s->clip = saved;
    gfx_draw_hline(s, r.x, r.y + DIALOG_CAPTION, r.w, gfx_rgb(0xA9, 0xBD, 0xD6));
    gfx_draw_text_in(s, fonts.ui_bold, gfx_rect_make(r.x + 12, r.y, r.w - 24, DIALOG_CAPTION),
                     d->title, GFX_ALIGN_LEFT, COLOR_TEXT);

    /* Footer with the buttons. */
    struct gfx_rect footer = gfx_rect_make(r.x + 1, r.y + r.h - DIALOG_FOOTER, r.w - 2,
                                           DIALOG_FOOTER - 1);
    gfx_set_clip(s, gfx_rect_intersect(saved, footer));
    gfx_fill_round_rect(s, gfx_rect_make(footer.x, footer.y - 10, footer.w, footer.h + 10), 4,
                        COLOR_WINDOW);
    s->clip = saved;
    gfx_draw_hline(s, footer.x, footer.y, footer.w, gfx_rgb(0xDF, 0xDF, 0xDF));
    for (int i = 0; i < d->button_count; i++)
        draw_button(s, button_rect(i), d->buttons[i], d->hover == i,
                    d->pressed == i && d->hover == i, i == d->focus);
    gfx_draw_round_rect(s, r, 5, 1, gfx_rgb(0x6B, 0x83, 0xA3));

    /* Body. */
    int32_t top = r.y + DIALOG_CAPTION + DIALOG_PAD;
    if (d->kind == DIALOG_PROMPT) {
        gfx_draw_text_in(s, fonts.ui, gfx_rect_make(r.x + DIALOG_PAD, top, r.w - 2 * DIALOG_PAD, 18),
                         d->text, GFX_ALIGN_LEFT, COLOR_TEXT);
        struct gfx_rect field = field_rect();
        field_draw(s, field, &d->field, true);
        if (d->error[0] != '\0')
            gfx_draw_text_wrapped(s, fonts.ui,
                                  gfx_rect_make(field.x, field.y + field.h + 6, field.w,
                                                2 * fonts.ui->line_height),
                                  d->error, GFX_ALIGN_LEFT, COLOR_ERROR);
    } else {
        paint_icon(s, r.x + DIALOG_PAD, top, d->icon);
        int32_t x = r.x + 2 * DIALOG_PAD + ICON_SIZE;
        int32_t text_h = gfx_text_wrapped_height(fonts.ui, d->text, message_text_width(d));
        int32_t y = text_h < ICON_SIZE ? top + (ICON_SIZE - text_h) / 2 : top;
        gfx_draw_text_wrapped(s, fonts.ui, gfx_rect_make(x, y, message_text_width(d), text_h + 4),
                              d->text, GFX_ALIGN_LEFT, COLOR_TEXT);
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
        if (field_key(&d->field, e)) {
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
            field_click(&d->field, field_rect(), e->x, (e->modifiers & MOD_SHIFT) != 0);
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
        field_click(&d->field, field_rect(), e->x, true);   /* drag-select */
        damage_dialog();
    }
    return -1;
}
