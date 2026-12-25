/*
 * ui.c - what the Notepad window shows, described for Kovalen UI (kui)
 * each frame from the state in notepad.h, and the painter of the one
 * part kui has no element for: the text.
 *
 *   .------------------------------------------------------------------.
 *   |  File  Edit  Search  Format  View                                 |  menu bar
 *   |------------------------------------------------------------------|
 *   |  [ Find             ] Aa  W  Wrap   ^  v                       x  |  find bar
 *   |  [ Replace with     ] [Replace] [Replace all]                     |  (when open)
 *   |------------------------------------------------------------------|
 *   |  the text                                                       ||  the editor
 *   |  ...                                                            ||
 *   |------------------------------------------------------------------|
 *   |  Modified                  UTF-8 | Unix (LF) | 305 bytes | 100% | Ln 6, Col 7  |
 *   '------------------------------------------------------------------'
 *
 * THE EDITOR is one custom element (kui has no element for a document
 * of up to 1 GiB with Notepad's own undo: TOOLKIT.md 6d; a document
 * element in kui is addition 6 there, a design for the owner first). It
 * takes the keyboard raw (KUI_RAW_KEYS: every key reaches main.c as the
 * platform's event, so the editor's keys are exactly as before), follows
 * the pointer and both wheels (KUI_TRACK, KUI_SIDEWAYS_WHEEL) and hears
 * its size (KUI_TELL_SIZE). view.c paints it; the rectangles view.c marked as damaged go to kui as the
 * element's changed parts, so kui asks the painter for those alone -
 * typing a letter repaints one row.
 *
 * EVERYTHING ELSE is kui's own controls in the system's look
 * (DEFAULT_LOOK.md): the menu bar and its menus, the find bar's fields,
 * toggles and buttons, the status bar, and the dialogs (kui dims the
 * window behind them). They follow the person's theme, accent, text size
 * and scale.
 *
 * AGENTS (docs/AI.md 3.1; TOOLKIT.md section 9). Everything here is named
 * in the meaning tree. An agent reads the text through it: under the
 * editor, a group "Text shown" holds the rows on the screen as texts,
 * with where the caret is and what is selected (the screen's rows, not
 * the whole file: what the person sees, and no more). Exactly this an
 * agent may do (command_person_only says the rest, and main.c refuses an
 * agent's message for those again, whatever kui let through):
 * - move and look: Find, Find next/previous, Go to line, Select all,
 *   Select line, and the find bar's fields and options;
 * - change the text ONLY with the find bar's Replace and Replace all:
 *   each one undo step, and the status line says an agent did it;
 * - change how the window looks: Word wrap, zoom, Status bar, and the
 *   font's size in Format > Font (its dialog included). These are
 *   saved settings, view only - they never change the file's bytes, and
 *   the person sees them at once.
 * Everything else is KUI_PERSON_ONLY: the File menu and recent files,
 * Exit, Cut/Copy/Paste (the clipboard), Undo and Redo (they would take
 * back the person's own typing until nothing looks unsaved), Delete,
 * Indent/Unindent, Time/date, the line ending and encoding (they
 * change bytes silently), the typing settings (auto-indent, spaces for
 * tabs), and every question about the person's unsaved work (save,
 * don't save, reload, replace a file, discard a recovery). An agent
 * can't type into the text: the editor takes the person's keyboard raw.
 */
#include "notepad.h"
#include "clipboard.h"

#define FIND_BAR_H     38               /* points: one row of the find bar  */
#define FIND_FIELD_W   500             /* the fields at most; less in a narrow window */
#define FIND_REST_W    420             /* row 0 past its field: result, options, steps */
#define DIALOG_W       480
#define SHOWN_TEXT_MAX 400              /* bytes of a row agents get        */
#define ELLIPSIS       "\xE2\x80\xA6"    /* "…": a command that asks more    */

/* --------------------------------------------------------------- ids -- */

kui_id ui_root_id(void)
{
    return kui_child_id(0, kui_key("kui-root"));
}

static kui_id page_id(void)
{
    return kui_child_id(ui_root_id(), kui_key("notepad"));
}

kui_id ui_editor_id(void)
{
    return kui_child_id(kui_child_id(page_id(), kui_key("body")), kui_key("editor"));
}

static kui_id find_row_id(int row)
{
    return kui_child_id(kui_child_id(page_id(), kui_key("findbar")), kui_key_n("row", (uint64_t)row));
}

kui_id ui_find_field_id(void)
{
    return kui_child_id(find_row_id(0), kui_key("find"));
}

kui_id ui_with_field_id(void)
{
    return kui_child_id(find_row_id(1), kui_key("with"));
}

kui_id ui_menu_title_id(int menu)
{
    return kui_child_id(kui_child_id(page_id(), kui_key("menubar")),
                        kui_key_n("title", (uint64_t)menu));
}

static kui_id menu_layer_id(void)
{
    return kui_child_id(ui_root_id(), kui_key_n("menu", app.menu_generation));
}

kui_id ui_menu_item_id(enum command c)
{
    return kui_child_id(menu_layer_id(), kui_key_n("cmd", (uint64_t)c));
}

static kui_id context_layer_id(void)
{
    return kui_child_id(ui_root_id(), kui_key_n("context", app.menu_generation));
}

kui_id ui_context_item_id(enum command c)
{
    return kui_child_id(context_layer_id(), kui_key_n("cmd", (uint64_t)c));
}

kui_id ui_dialog_id(void)
{
    return kui_child_id(ui_root_id(), kui_key_n("dialog", app.dialog.generation));
}

kui_id ui_dialog_button_id(int index)
{
    return kui_child_id(kui_child_id(ui_dialog_id(), kui_key("buttons")),
                        kui_key_n("button", (uint64_t)index));
}

kui_id ui_font_dialog_id(void)
{
    return kui_child_id(ui_root_id(), kui_key_n("font", app.font.generation));
}

static kui_id font_part(const char *row, uint64_t key)
{
    return kui_child_id(kui_child_id(ui_font_dialog_id(), kui_key(row)), key);
}

kui_id ui_font_size_id(int32_t size)
{
    return kui_child_id(font_part("size", kui_key("sizes")), kui_key_n("size", (uint64_t)size));
}

kui_id ui_font_wrap_id(void)
{
    return kui_child_id(ui_font_dialog_id(), kui_key("wrap"));
}

kui_id ui_font_ok_id(void)
{
    return font_part("buttons", kui_key("ok"));
}

kui_id ui_dialog_field_id(void)
{
    return kui_child_id(ui_dialog_id(), kui_key("field"));
}

/* ------------------------------------------------------------- the menus -- */

struct menu_item {
    const char  *label;                 /* NULL: a separator line          */
    const char  *shortcut;
    enum command command;
};

static const struct menu_item file_items[] = {
    { "New",              "Ctrl+N",       CMD_NEW },
    { "Open" ELLIPSIS,          "Ctrl+O",       CMD_OPEN },
    { "Save",             "Ctrl+S",       CMD_SAVE },
    { "Save as" ELLIPSIS,       "Ctrl+Shift+S", CMD_SAVE_AS },
    { "Reload from disk", NULL,           CMD_RELOAD },
};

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
    { "Time/date",      "F5",           CMD_TIME_DATE },
};

static const struct menu_item search_items[] = {
    { "Find" ELLIPSIS,        "Ctrl+F",       CMD_FIND },
    { "Find next",      "F3",           CMD_FIND_NEXT },
    { "Find previous",  "Shift+F3",     CMD_FIND_PREVIOUS },
    { "Replace" ELLIPSIS,     "Ctrl+H",       CMD_REPLACE },
    { NULL,             NULL,           CMD_NONE },
    { "Go to line" ELLIPSIS,  "Ctrl+G",       CMD_GO_TO },
};

static const struct menu_item format_items[] = {
    { "Word wrap",      "Alt+Z",        CMD_WORD_WRAP },
    { "Font" ELLIPSIS,  NULL,           CMD_FONT },
    { NULL,             NULL,           CMD_NONE },
    { "Unix line endings (LF)",        NULL, CMD_EOL_LF },
    { "Windows line endings (CRLF)",   NULL, CMD_EOL_CRLF },
    { "Classic Mac line endings (CR)", NULL, CMD_EOL_CR },
    { NULL,             NULL,           CMD_NONE },
    { "Encoding: UTF-8",               NULL, CMD_ENC_UTF8 },
    { "Encoding: UTF-8 with BOM",      NULL, CMD_ENC_UTF8_BOM },
    { "Encoding: UTF-16 LE",           NULL, CMD_ENC_UTF16LE },
    { "Encoding: UTF-16 BE",           NULL, CMD_ENC_UTF16BE },
    { "Encoding: Windows-1252 (ANSI)", NULL, CMD_ENC_CP1252 },
    { NULL,             NULL,           CMD_NONE },
    { "Indent lines",   "Tab",          CMD_INDENT },
    { "Unindent lines", "Shift+Tab",    CMD_UNINDENT },
    { "Keep indentation on Enter", NULL, CMD_AUTO_INDENT },
    { "Tab key types spaces",      NULL, CMD_SPACES },
};

static const struct menu_item view_items[] = {
    { "Status bar",     NULL,           CMD_STATUS_BAR },
    { NULL,             NULL,           CMD_NONE },
    { "Zoom in",        "Ctrl++",       CMD_ZOOM_IN },
    { "Zoom out",       "Ctrl+-",       CMD_ZOOM_OUT },
    { "Reset zoom",     "Ctrl+0",       CMD_ZOOM_RESET },
};

#define ITEMS(a) a, sizeof a / sizeof a[0]
static const struct {
    const char             *title;      /* "&File": Alt+F opens it          */
    const struct menu_item *items;
    size_t                  count;
} menus[MENU_COUNT] = {
    { "&File", ITEMS(file_items) },
    { "&Edit", ITEMS(edit_items) },
    { "&Search", ITEMS(search_items) },
    { "F&ormat", ITEMS(format_items) },
    { "&View", ITEMS(view_items) },
};

/* What agents may not press (docs/AI.md 3.1: the person's files and
 * clipboard are the person's): everything in the File menu, and the
 * clipboard's commands. */
bool command_person_only(enum command c)
{
    switch (c) {
    /* the person's files, the window and the clipboard */
    case CMD_NEW: case CMD_OPEN: case CMD_SAVE: case CMD_SAVE_AS: case CMD_RELOAD:
    case CMD_EXIT: case CMD_CUT: case CMD_COPY: case CMD_PASTE:
    /* the person's text: undo and redo would take back (or bring back)
     * the person's own typing until nothing looks unsaved; the others
     * change the bytes without the find bar's "an agent replaced" line */
    case CMD_UNDO: case CMD_REDO: case CMD_DELETE: case CMD_INDENT: case CMD_UNINDENT:
    case CMD_TIME_DATE: case CMD_EOL_LF: case CMD_EOL_CRLF: case CMD_EOL_CR:
    case CMD_ENC_UTF8: case CMD_ENC_UTF8_BOM: case CMD_ENC_UTF16LE: case CMD_ENC_UTF16BE:
    case CMD_ENC_CP1252:
    /* how the person's typing works (saved settings) */
    case CMD_AUTO_INDENT: case CMD_SPACES:
        return true;
    default:
        return c >= CMD_RECENT_FIRST && c <= CMD_RECENT_LAST;
    }
}

/* "N  path" for the File menu; a path too long keeps its end after "…",
 * cut at the start of a character (never inside one). */
void recent_label(char *out, size_t size, size_t number, const char *path)
{
    if (size == 0)
        return;
    char head[24];
    int h = snprintf(head, sizeof head, "%zu  ", number);
    size_t head_len = h > 0 ? (size_t)h : 0;
    size_t length = strlen(path);
    if (head_len + length < size) {
        snprintf(out, size, "%s%s", head, path);
        return;
    }
    size_t room = size - 1 - head_len - (sizeof ELLIPSIS - 1);   /* bytes of the end */
    if (head_len + (sizeof ELLIPSIS - 1) >= size - 1) {
        snprintf(out, size, "%s", head);
        return;
    }
    const char *tail = path + length - room;
    while (*tail != '\0' && ((uint8_t)*tail & 0xC0) == 0x80)
        tail++;                         /* to the next character's start */
    snprintf(out, size, "%s" ELLIPSIS "%s", head, tail);
}

static void item(kui_ui *ui, const char *label, const char *shortcut, enum command c)
{
    uint32_t flags = (command_enabled(c) ? 0 : KUI_DISABLED) | (command_person_only(c) ? KUI_PERSON_ONLY : 0);
    kui_menu_item(ui, label, .key = kui_key_n("cmd", (uint64_t)c), .msg = MSG_COMMAND,
                  .value = (int32_t)c, .detail = shortcut, .checked = command_checked(c),
                  .flags = flags);
}

static void menu(kui_ui *ui)
{
    int m = app.menu_open;
    if (m < 0 || m >= MENU_COUNT)
        return;
    kui_menu(ui, .key = kui_key_n("menu", app.menu_generation), .anchor = ui_menu_title_id(m),
             .msg = MSG_MENU_CLOSE, .name = menus[m].title + (menus[m].title[0] == '&')) {
        for (size_t i = 0; i < menus[m].count; i++) {
            const struct menu_item *it = &menus[m].items[i];
            if (it->label == NULL)
                kui_menu_separator(ui);
            else
                item(ui, it->label, it->shortcut, it->command);
        }
        if (m == 0) {
            /* the recent files ("1  /disk/notes.txt"; a long path keeps
             * its end), then Exit */
            const char *const *paths;
            size_t n = app_recent(&paths);
            if (n > 0)
                kui_menu_separator(ui);
            for (size_t i = 0; i < n && i < RECENT_MAX; i++) {
                char label[RECENT_LABEL_MAX];
                recent_label(label, sizeof label, i + 1, paths[i]);
                item(ui, label, NULL, (enum command)(CMD_RECENT_FIRST + (int)i));
            }
            kui_menu_separator(ui);
            item(ui, "Exit", "Ctrl+Q", CMD_EXIT);
        }
    }
}

/* The edit menu of a right-click or the Menu key (Windows' Notepad has
 * the same): at the pointer, or under the caret. */
static void context_menu(kui_ui *ui)
{
    if (!app.context_open)
        return;
    kui_menu(ui, .key = kui_key_n("context", app.menu_generation), .msg = MSG_MENU_CLOSE,
             .placement = KUI_PLACE_AT, .at_x = app.context_x, .at_y = app.context_y,
             .name = "Edit") {
        item(ui, "Undo", "Ctrl+Z", CMD_UNDO);
        kui_menu_separator(ui);
        item(ui, "Cut", "Ctrl+X", CMD_CUT);
        item(ui, "Copy", "Ctrl+C", CMD_COPY);
        item(ui, "Paste", "Ctrl+V", CMD_PASTE);
        item(ui, "Delete", "Del", CMD_DELETE);
        kui_menu_separator(ui);
        item(ui, "Select all", "Ctrl+A", CMD_SELECT_ALL);
        kui_menu_separator(ui);
        item(ui, "Find" ELLIPSIS, "Ctrl+F", CMD_FIND);
    }
}

static void menu_bar(kui_ui *ui)
{
    kui_menubar(ui, KUI_KEY("menubar")) {
        for (int i = 0; i < MENU_COUNT; i++)
            kui_menu_title(ui, menus[i].title, .key = kui_key_n("title", (uint64_t)i),
                           .checked = app.menu_open == i, .msg = MSG_MENU_TITLE);
        /* Full screen there is no title bar: say what is being edited. */
        if (!app.scene && wm_standalone()) {
            char title[FILE_PATH_MAX + 32];
            snprintf(title, sizeof title, "%s%s - Notepad", doc_modified(&app.doc) ? "*" : "",
                     app.doc.path[0] ? app.doc.path : "Untitled");
            kui_text(ui, title, KUI_KEY("title"), .width = KUI_GROW, .align_x = KUI_END,
                     .pad = { .right = 8 }, .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
    }
}

/*
 * The window's commands: their shortcuts work while the keys are in the
 * find bar or a field (the editor reads its own keys raw), and agents see
 * them. What the menus also show needs no second label; Ctrl+Z, Ctrl+A
 * and the clipboard's keys are the fields' own there.
 */
static void commands(kui_ui *ui)
{
    static const struct { const char *name; uint32_t mods, key; enum command c; } list[] = {
        { "New",           KUI_MOD_CTRL,                 'n',         CMD_NEW },
        { "Open",          KUI_MOD_CTRL,                 'o',         CMD_OPEN },
        { "Save",          KUI_MOD_CTRL,                 's',         CMD_SAVE },
        { "Save as",       KUI_MOD_CTRL | KUI_MOD_SHIFT, 's',         CMD_SAVE_AS },
        { "Exit",          KUI_MOD_CTRL,                 'q',         CMD_EXIT },
        { "Find",          KUI_MOD_CTRL,                 'f',         CMD_FIND },
        { "Replace",       KUI_MOD_CTRL,                 'h',         CMD_REPLACE },
        { "Go to line",    KUI_MOD_CTRL,                 'g',         CMD_GO_TO },
        { "Find next",     0,                            KUI_KEY_F3,  CMD_FIND_NEXT },
        { "Find previous", KUI_MOD_SHIFT,                KUI_KEY_F3,  CMD_FIND_PREVIOUS },
        { "Word wrap",     KUI_MOD_ALT,                  'z',         CMD_WORD_WRAP },
        { "Zoom in",       KUI_MOD_CTRL,                 '=',         CMD_ZOOM_IN },
        { "Zoom out",      KUI_MOD_CTRL,                 '-',         CMD_ZOOM_OUT },
        { "Reset zoom",    KUI_MOD_CTRL,                 '0',         CMD_ZOOM_RESET },
        { "Time/date",     0,                            KUI_KEY_F5,  CMD_TIME_DATE },
    };
    kui_column(ui, KUI_KEY("commands"), .width = KUI_FIXED(0), .height = KUI_FIXED(0)) {
        for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) {
            enum command c = list[i].c;
            uint32_t flags = (command_enabled(c) ? 0 : KUI_DISABLED) |
                             (command_person_only(c) ? KUI_PERSON_ONLY : 0);
            kui_command(ui, .key = kui_key_n("cmd", (uint64_t)c), .name = list[i].name,
                        .shortcut = KUI_SHORTCUT(list[i].mods, list[i].key), .msg = MSG_COMMAND,
                        .value = (int32_t)c, .flags = flags);
        }
    }
}

/* ------------------------------------------------------------ find bar -- */

static void find_bar(kui_ui *ui)
{
    const struct find_bar *f = &app.find;
    if (!f->open)
        return;
    bool any = f->find_length > 0;
    bool writable = !app.doc.read_only;
    int32_t w = 0, h = 0;
    kui_frame_points(ui, &w, &h);
    int32_t field_w = w - FIND_REST_W;
    field_w = field_w > FIND_FIELD_W ? FIND_FIELD_W : field_w < 140 ? 140 : field_w;
    kui_column(ui, KUI_KEY("findbar"), .width = KUI_GROW, .background = KUI_TOKEN(KUI_C_TOOLBAR),
               .name = f->replace ? "Find and replace" : "Find") {
        kui_row(ui, KUI_KEY_N("row", 0), .width = KUI_GROW, .height = KUI_FIXED(FIND_BAR_H),
                .pad = { .left = 8, .right = 8 }, .gap = 6, .align_y = KUI_CENTER) {
            kui_field(ui, f->find, KUI_KEY("find"), .width = KUI_FIXED(field_w),
                      .msg = MSG_FIND_TEXT, .placeholder = "Find", .max_length = FIND_MAX,
                      .name = "Find");
            kui_text(ui, f->not_found && any ? "No results" : "", KUI_KEY("result"),
                     .width = KUI_FIXED(76), .color = KUI_TOKEN(KUI_C_WARNING));
            kui_tab(ui, "Aa", KUI_KEY("case"), .checked = f->match_case, .msg = MSG_FIND_CASE,
                    .height = KUI_FIXED(30), .name = "Match case", .tooltip = "Match case (Alt+C)");
            kui_tab(ui, "W", KUI_KEY("word"), .checked = f->whole_word, .msg = MSG_FIND_WORD,
                    .height = KUI_FIXED(30), .name = "Whole words",
                    .tooltip = "Whole words only (Alt+W)");
            kui_tab(ui, "Wrap", KUI_KEY("wrap"), .checked = f->wrap, .msg = MSG_FIND_WRAP,
                    .height = KUI_FIXED(30), .name = "Wrap around",
                    .tooltip = "Go on from the other end (Alt+R)");
            kui_box(ui, .width = KUI_GROW);
            kui_row(ui, KUI_KEY("steps"), .gap = 2) {
                kui_button(ui, "", KUI_KEY("previous"), .variant = KUI_BUTTON_ICON,
                           .mark = KUI_MARK_CHEVRON_UP, .width = KUI_FIXED(30),
                           .height = KUI_FIXED(30), .msg = MSG_FIND_PREVIOUS,
                           .name = "Find previous", .tooltip = "Find previous (Shift+F3)",
                           .flags = any ? 0 : KUI_DISABLED);
                kui_button(ui, "", KUI_KEY("next"), .variant = KUI_BUTTON_ICON,
                           .mark = KUI_MARK_CHEVRON_DOWN, .width = KUI_FIXED(30),
                           .height = KUI_FIXED(30), .msg = MSG_FIND_NEXT, .name = "Find next",
                           .tooltip = "Find next (F3)", .flags = any ? 0 : KUI_DISABLED);
            }
            kui_button(ui, "", KUI_KEY("close"), .variant = KUI_BUTTON_ICON,
                       .mark = KUI_MARK_CROSS, .width = KUI_FIXED(30), .height = KUI_FIXED(30),
                       .msg = MSG_FIND_CLOSE, .name = "Close the find bar",
                       .tooltip = "Close (Esc)");
        }
        if (f->replace)
            kui_row(ui, KUI_KEY_N("row", 1), .width = KUI_GROW, .height = KUI_FIXED(FIND_BAR_H),
                    .pad = { .left = 8, .right = 8, .bottom = 4 }, .gap = 6,
                    .align_y = KUI_CENTER) {
                kui_field(ui, f->with, KUI_KEY("with"), .width = KUI_FIXED(field_w),
                          .msg = MSG_WITH_TEXT, .placeholder = "Replace with",
                          .max_length = FIND_MAX, .name = "Replace with",
                          .flags = writable ? 0 : KUI_DISABLED);
                kui_box(ui, .width = KUI_FIXED(76));
                kui_button(ui, "Replace", KUI_KEY("one"), .msg = MSG_REPLACE_ONE,
                           .height = KUI_FIXED(30), .name = "Replace",
                           .tooltip = "Replace this match and find the next (Enter)",
                           .flags = writable && any ? 0 : KUI_DISABLED);
                kui_button(ui, "Replace all", KUI_KEY("all"), .msg = MSG_REPLACE_ALL,
                           .height = KUI_FIXED(30), .name = "Replace all",
                           .tooltip = "Replace every match: one step to undo (Ctrl+Enter)",
                           .flags = writable && any ? 0 : KUI_DISABLED);
            }
        kui_toolbar_line(ui);
    }
}

/* ------------------------------------------------------------ the text -- */

static void paint_editor(void *user, struct gfx_surface *s, struct gfx_rect r,
                         const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    (void)scale;
    app.painted++;
    struct view *v = &app.view;
    view_set_colors(v, theme);
    struct gfx_surface sub;
    gfx_surface_sub(s, r, &sub);
    if (sub.pixels == NULL)
        return;
    /* (laid out at another size than the view knows yet: the rest is
     * paper until the size message comes, a frame later) */
    if (r.w != v->width || r.h != v->height)
        gfx_fill_rect(&sub, sub.clip, v->paper);
    v->surface = &sub;
    view_paint_text(v, &app.doc, sub.clip);
    view_paint_scrollbars(v);
    v->surface = NULL;
}

static struct kui_painter editor_painter = { .paint = paint_editor };

/* The editor's damage since its painter last ran, as kui's changed parts:
 * kept across the frames described in between (kui may describe one
 * twice: a new size), so no part is lost. */
static void editor_changes(void)
{
    struct view *v = &app.view;
    if (app.damage_for != app.painted) {
        app.changed_count = 0;
        app.changed_all = false;
        app.damage_for = app.painted;
    }
    if (v->damage_count == 0)
        return;
    for (int i = 0; i < v->damage_count; i++) {
        struct gfx_rect d = v->damage[i];
        if (d.w >= v->width && d.h >= v->height) {
            app.changed_all = true;
        } else if (!app.changed_all) {
            int max = (int)(sizeof app.changed / sizeof app.changed[0]);
            if (app.changed_count < max)
                app.changed[app.changed_count++] = d;
            else
                app.changed[max - 1] = gfx_rect_union(app.changed[max - 1], d);
        }
    }
    v->damage_count = 0;
    app.editor_version++;
}

/* What the person sees of the text, for the meaning tree: the rows on
 * the screen, and where the caret is. Laid out at no size: it is meaning,
 * not pixels. */
static void text_shown(kui_ui *ui)
{
    enum { ROWS = 128 };
    static size_t starts[ROWS], ends[ROWS];
    const struct document *doc = &app.doc;
    int n = view_rows_shown(&app.view, doc, starts, ends, ROWS);
    kui_column(ui, KUI_KEY("shown"), .width = KUI_FIXED(0), .height = KUI_FIXED(0),
               .flags = KUI_CLIP, .name = "Text shown") {
        char where[160];
        size_t line = tb_line_of(&doc->text, doc->caret);
        size_t selected = doc_sel_end(doc) - doc_sel_start(doc);
        snprintf(where, sizeof where, "Caret at line %zu, column %zu of %zu lines; %zu byte%s "
                 "selected", line + 1, doc_column(doc, doc->caret) + 1, tb_lines(&doc->text),
                 selected, selected == 1 ? "" : "s");
        kui_text(ui, where, KUI_KEY("caret"), .name = where);
        for (int i = 0; i < n; i++) {
            char row[SHOWN_TEXT_MAX + 1];
            size_t length = ends[i] - starts[i];
            if (length > SHOWN_TEXT_MAX)
                length = SHOWN_TEXT_MAX;
            tb_copy(&doc->text, starts[i], length, row);
            row[length] = '\0';
            /* (a NUL in a binary file ends a C string: shown as a space) */
            for (size_t k = 0; k < length; k++)
                if (row[k] == '\0')
                    row[k] = ' ';
            kui_text_n(ui, KUI_P(.key = kui_key_n("row", (uint64_t)i)), row, length);
        }
    }
}

static void editor(kui_ui *ui)
{
    editor_changes();
    editor_painter.version = app.editor_version;
    char name[FILE_PATH_MAX + 32];
    snprintf(name, sizeof name, "Text of %s%s", doc_name(&app.doc),
             app.doc.read_only ? " (read-only)" : "");
    kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_custom(ui, KUI_KEY("editor"), .width = KUI_GROW, .height = KUI_GROW,
                   .painter = &editor_painter, .msg = MSG_EDITOR, .name = name,
                   .flags = KUI_FOCUSABLE | KUI_RAW_KEYS | KUI_TRACK | KUI_TELL_SIZE |
                            KUI_SIDEWAYS_WHEEL,
                   .cursor = KUI_CURSOR_TEXT,
                   .changed = app.changed_count > 0 && !app.changed_all ? app.changed : NULL,
                   .changed_count = app.changed_all ? 0 : (uint32_t)app.changed_count);
        text_shown(ui);
    }
}

/* ---------------------------------------------------------- status bar -- */

/* 1234567 -> "1,234,567". */
static void group_digits(uint64_t n, char *out, size_t size)
{
    char digits[32];
    size_t count = (size_t)snprintf(digits, sizeof digits, "%lu", (unsigned long)n);
    size_t o = 0;
    for (size_t i = 0; i < count && o + 2 < size; i++) {
        if (i > 0 && (count - i) % 3 == 0)
            out[o++] = ',';
        out[o++] = digits[i];
    }
    out[o] = '\0';
}

static void status_part(kui_ui *ui, const char *key, const char *text, int32_t min_w)
{
    kui_box(ui, .width = KUI_FIXED(1), .height = KUI_FIXED(16),
            .background = KUI_TOKEN(KUI_C_SEPARATOR));
    /* sized to the text, at least min_w points (so a column doesn't jump
     * by a pixel as the caret moves) */
    kui_text(ui, text, .key = kui_key(key), .width = KUI_FIT, .min_width = (uint16_t)min_w,
             .pad = { .right = 8 },
             .color = KUI_TOKEN(KUI_C_TEXT_2), .name = text);
}

/* The status bar's size. In UTF-8 it costs nothing (doc_file_size
 * counts); in UTF-16 or Windows-1252 it is a pass over the text, so it
 * is kept until the text, line ending or encoding change - and for a
 * big text (past 8 MiB) worked out again at most twice a second, the
 * number shown meanwhile being the last one. */
static uint64_t status_file_size(const struct document *doc)
{
    static uint64_t size, generation, at_ms;
    static enum line_ending eol;
    static enum text_encoding encoding = ENC_COUNT;
    static const struct document *of;
    if (doc->encoding == ENC_UTF8 || doc->encoding == ENC_UTF8_BOM)
        return doc_file_size(doc);
    uint64_t now = uptime_ms();
    bool stale = of != doc || generation != doc->generation || eol != doc->eol ||
                 encoding != doc->encoding;
    bool cheap = doc_length(doc) <= 8u * 1024 * 1024;
    if (stale && (cheap || encoding != doc->encoding || now - at_ms >= 500)) {
        size = doc_file_size(doc);
        of = doc;
        generation = doc->generation;
        eol = doc->eol;
        encoding = doc->encoding;
        at_ms = now;
    }
    return size;
}

static void status_bar(kui_ui *ui)
{
    if (!app.status_bar)
        return;
    const struct document *doc = &app.doc;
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
    snprintf(zoom, sizeof zoom, "%d%%", (int)(app.text_size * 100 / app.font_size));
    uint64_t file_size = status_file_size(doc);
    group_digits(file_size, bytes, sizeof bytes);
    snprintf(size, sizeof size, "%s byte%s", bytes, file_size == 1 ? "" : "s");
    const char *eol = doc->eol == EOL_CRLF ? "Windows (CRLF)"
                    : doc->eol == EOL_CR ? "Classic Mac (CR)"
                    : doc->eol == EOL_MIXED ? "Mixed line endings" : "Unix (LF)";
    const char *encoding = doc->binary ? "Binary" : encoding_name(doc->encoding);
    bool error;
    const char *left = app_status_text(&error);
    int32_t w = 0, h = 0;
    kui_frame_points(ui, &w, &h);
    kui_statusbar(ui, KUI_KEY("status"), .name = "Status") {
        kui_text(ui, left, KUI_KEY("message"), .width = KUI_GROW, .pad = { .left = 4 },
                 .color = KUI_TOKEN(error ? KUI_C_DANGER : app.status[0] ? KUI_C_TEXT
                                                                         : KUI_C_TEXT_3),
                 .name = left);
        /* Right to left in importance: a narrow window drops the encoding
         * first, then the line endings and the size. */
        if (w >= 640)
            status_part(ui, "encoding", encoding, 0);
        if (w >= 560)
            status_part(ui, "eol", eol, 100);
        if (w >= 460)
            status_part(ui, "size", size, 86);
        status_part(ui, "zoom", zoom, 52);
        status_part(ui, "position", position, 120);
    }
}

/* -------------------------------------------------------------- dialogs -- */

static void dialog(kui_ui *ui)
{
    const struct dialog *d = &app.dialog;
    if (d->kind == DIALOG_NONE)
        return;
    int32_t fw = 0, fh = 0;
    kui_frame_points(ui, &fw, &fh);
    int32_t w = DIALOG_W < fw - 16 ? DIALOG_W : fw - 16;
    if (w < 200)
        w = 200;
    bool message = d->kind == DIALOG_MESSAGE;
    int32_t text_w = w - 48 - (message ? 56 : 0);
    const struct gfx_font *body = kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100);
    int32_t text_h = body != NULL ? gfx_text_wrapped_height(body, d->text, text_w) : 40;
    int32_t error_h = d->error[0] != '\0' && body != NULL
                    ? gfx_text_wrapped_height(body, d->error, w - 48) : 0;
    int32_t h = message ? 18 + 24 + 8 + (text_h > 40 ? text_h : 40) + 24 + 32 + 24
                        : 18 + 24 + 12 + text_h + 8 + 32 + 8 + (error_h > 0 ? error_h : 18) +
                          16 + 32 + 24;
    if (h > fh - 16)
        h = fh - 16;
    static const enum kui_badge_style badges[] = {
        [ICON_INFO] = KUI_BADGE_INFO, [ICON_WARNING] = KUI_BADGE_WARNING,
        [ICON_ERROR] = KUI_BADGE_ERROR, [ICON_QUESTION] = KUI_BADGE_QUESTION,
    };
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("dialog", d->generation), .msg = MSG_DIALOG,
                              .width = KUI_FIXED(w), .height = KUI_FIXED(h), .name = d->title,
                              .flags = d->person_only ? KUI_PERSON_ONLY : 0,
                              .pad = { .left = 24, .top = 18, .right = 24, .bottom = 24 }),
                    d->title);
    if (message) {
        kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .gap = 16, .pad = { .top = 4 }) {
            kui_badge(ui, "", KUI_KEY("sign"), .variant = badges[d->icon],
                      .width = KUI_FIXED(40), .height = KUI_FIXED(40));
            kui_text(ui, d->text, KUI_KEY("text"), .width = KUI_GROW, .flags = KUI_WRAP,
                     .height = KUI_FIXED(text_h), .color = KUI_TOKEN(KUI_C_TEXT_2));
        }
    } else {
        kui_text(ui, d->text, KUI_KEY("text"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .height = KUI_FIXED(text_h), .color = KUI_TOKEN(KUI_C_TEXT_2),
                 .pad = { .top = 4 });
        kui_field(ui, d->field, KUI_KEY("field"), .width = KUI_GROW, .height = KUI_FIXED(32),
                  .msg = MSG_DIALOG_FIELD, .max_length = FIELD_MAX - 1, .name = d->text);
        kui_text(ui, d->error, KUI_KEY("error"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .height = KUI_FIXED(error_h > 0 ? error_h : 18),
                 .color = KUI_TOKEN(KUI_C_DANGER), .name = d->error);
    }
    kui_box(ui, .height = KUI_GROW);
    kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(32), .gap = 8,
            .align_x = KUI_END) {
        for (int i = 0; i < d->button_count; i++) {
            /* 96 points, or wider for a longer label (never cut short) */
            int32_t bw = body != NULL ? gfx_text_width(body, d->buttons[i]) + 32 : 96;
            kui_button(ui, d->buttons[i], .key = kui_key_n("button", (uint64_t)i),
                       .variant = i == d->focus ? KUI_BUTTON_PRIMARY : KUI_BUTTON_NORMAL,
                       .msg = MSG_DIALOG_BUTTON, .value = i,
                       .width = KUI_FIXED(bw > 96 ? bw : 96),
                       .height = KUI_FIXED(32));
        }
    }
    kui_close(ui);
}

/* ----------------------------------------------------------- the font -- */

#define FONT_SAMPLE "The quick brown fox jumps over the lazy dog. 0123456789 {}[]()"

/* The preview: the sample in the size chosen, as the text will show it
 * (the document's font, its colours, the window's scale). */
static void paint_sample(void *user, struct gfx_surface *s, struct gfx_rect r,
                         const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    int32_t pixels = (int32_t)(((int64_t)app.font.size * scale + 50) / 100);
    const struct gfx_font *f = gfx_font_exact(GFX_FONT_MONO, pixels);
    view_set_colors(&app.view, theme);
    struct gfx_surface clip;
    gfx_surface_sub(s, r, &clip);
    if (clip.pixels == NULL)
        return;
    gfx_fill_rect(&clip, clip.clip, app.view.paper);
    int32_t y = (r.h - f->line_height) / 2;
    gfx_draw_text(&clip, f, (int32_t)((8 * (int64_t)scale + 50) / 100), y > 0 ? y : 0,
                  FONT_SAMPLE, app.view.ink);
}

static struct kui_painter sample_painter = { .paint = paint_sample };

static void font_dialog(kui_ui *ui)
{
    const struct font_dialog *fd = &app.font;
    if (!fd->open)
        return;
    sample_painter.version = (uint64_t)fd->size;
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("font", fd->generation), .msg = MSG_FONT,
                              .width = KUI_FIXED(DIALOG_W), .height = KUI_FIXED(392),
                              .name = "Font", .gap = 10,
                              .pad = { .left = 24, .top = 18, .right = 24, .bottom = 24 }),
                    "Font");
    kui_row(ui, KUI_KEY("family"), .width = KUI_GROW, .gap = 16, .align_y = KUI_CENTER) {
        kui_text(ui, "Family", KUI_KEY("label"), .width = KUI_FIXED(64));
        kui_radio(ui, "Mono (JetBrains Mono)", KUI_KEY("mono"), .checked = true,
                  .name = "Family: Mono (JetBrains Mono)");
        kui_radio(ui, "Sans (Inter)", KUI_KEY("sans"), .flags = KUI_DISABLED,
                  .name = "Family: Sans (Inter), not available yet",
                  .tooltip = "Not yet: the editor lays text out in columns of one width");
    }
    kui_row(ui, KUI_KEY("style"), .width = KUI_GROW, .gap = 16, .align_y = KUI_CENTER) {
        kui_text(ui, "Style", KUI_KEY("label"), .width = KUI_FIXED(64));
        kui_radio(ui, "Regular", KUI_KEY("regular"), .checked = true, .name = "Style: Regular");
        kui_radio(ui, "Bold", KUI_KEY("bold"), .flags = KUI_DISABLED,
                  .name = "Style: Bold, not available for Mono",
                  .tooltip = "The font pack has no bold Mono");
    }
    kui_row(ui, KUI_KEY("size"), .width = KUI_GROW, .gap = 16, .align_y = KUI_CENTER) {
        kui_text(ui, "Size", KUI_KEY("label"), .width = KUI_FIXED(64));
        kui_segmented(ui, KUI_KEY("sizes"), .name = "Size") {
            for (int i = 0; i < ZOOM_STEPS; i++) {
                char label[8];
                snprintf(label, sizeof label, "%d", (int)zoom_sizes[i]);
                char name[24];
                snprintf(name, sizeof name, "Size %d", (int)zoom_sizes[i]);
                kui_segment(ui, label, .key = kui_key_n("size", (uint64_t)zoom_sizes[i]),
                            .checked = fd->size == zoom_sizes[i], .msg = MSG_FONT_SIZE,
                            .width = KUI_FIXED(48), .name = name);
            }
        }
    }
    kui_checkbox(ui, "Word wrap", KUI_KEY("wrap"), .checked = fd->wrap, .msg = MSG_FONT_WRAP,
                 .name = "Word wrap");
    kui_text(ui, "Preview", KUI_KEY("preview"), .color = KUI_TOKEN(KUI_C_TEXT_2));
    kui_custom(ui, KUI_KEY("sample"), .painter = &sample_painter, .width = KUI_GROW,
               .height = KUI_FIXED(56), .name = "Preview: " FONT_SAMPLE);
    kui_text(ui, "Sans, bold and other families come later: the editor keeps every letter "
                 "one column wide.", KUI_KEY("note"), .width = KUI_GROW, .flags = KUI_WRAP,
             .height = KUI_FIXED(36), .color = KUI_TOKEN(KUI_C_TEXT_3));
    kui_box(ui, .height = KUI_GROW);
    kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(32), .gap = 8,
            .align_x = KUI_END) {
        kui_button(ui, "OK", KUI_KEY("ok"), .variant = KUI_BUTTON_PRIMARY, .msg = MSG_FONT_OK,
                   .width = KUI_FIXED(96), .height = KUI_FIXED(32));
        kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = MSG_FONT_CANCEL,
                   .width = KUI_FIXED(96), .height = KUI_FIXED(32));
    }
    kui_close(ui);
}

/* ---------------------------------------------------------------- view -- */

void notepad_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    struct view *v = &app.view;
    /* The caret shows the keyboard is in the text: the window is the
     * active one and nothing else has the keys. */
    bool focused = app.window_active && kui_focused(ui) == ui_editor_id() &&
                   app.menu_open < 0 && app.dialog.kind == DIALOG_NONE && !app.font.open;
    /* With the keys in the find bar, the match it found keeps the
     * selection's own colour (it is what Enter and Replace act on). */
    kui_id in = kui_focused(ui);
    bool searching = !focused && app.window_active && app.find.open &&
                     app.menu_open < 0 && app.dialog.kind == DIALOG_NONE &&
                     (in == ui_find_field_id() || in == ui_with_field_id());
    if (focused != v->focused || searching != v->searching) {
        v->focused = focused;
        v->searching = searching;
        view_damage(v, v->text);        /* the caret and the selection's colour */
    }
    kui_column(ui, KUI_KEY("notepad"), .width = KUI_GROW, .height = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_EDITOR)) {
        menu_bar(ui);
        commands(ui);
        find_bar(ui);
        editor(ui);
        status_bar(ui);
    }
    menu(ui);
    context_menu(ui);
    font_dialog(ui);
    dialog(ui);
}
