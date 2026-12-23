/*
 * ui.c - how the Kondensar window looks, and what is where: the tool bar,
 * the tree of entries with its columns, the status line, and the sheets
 * (message, prompt, "Extract?", progress, "already there", Create).
 *
 * Everything is drawn in the desktop's Pantheon look (look/look.h). One
 * layout function per part says where things are; drawing and hit
 * testing both use it, so a click always lands on what was drawn there.
 * The whole window is drawn again when anything changed: it is small,
 * and a list draws only the rows that show.
 */
#include "kzapp.h"

#define PAD         22          /* inside a sheet                          */
#define SHEET_W     520
#define CREATE_W    580
#define LINE_H      20          /* a line in a sheet's list                */
#define BAR_H       8

static const struct gfx_font *normal(void) { return look_font(LOOK_FONT_NORMAL); }
static const struct gfx_font *small(void)  { return look_font(LOOK_FONT_SMALL); }

/* ------------------------------------------------------------ fields -- */

void field_set(struct field *f, const char *text)
{
    f->length = strlcpy(f->text, text, sizeof f->text);
    if (f->length >= sizeof f->text)
        f->length = sizeof f->text - 1;
    f->cursor = f->length;
    f->anchor = 0;                      /* all selected: typing replaces it */
}

static size_t step_back(const struct field *f, size_t at)
{
    if (at == 0)
        return 0;
    at--;
    while (at > 0 && ((uint8_t)f->text[at] & 0xC0) == 0x80)
        at--;
    return at;
}

static size_t step_forward(const struct field *f, size_t at)
{
    if (at >= f->length)
        return f->length;
    at++;
    while (at < f->length && ((uint8_t)f->text[at] & 0xC0) == 0x80)
        at++;
    return at;
}

static void delete_range(struct field *f, size_t from, size_t to)
{
    if (to <= from)
        return;
    memmove(f->text + from, f->text + to, f->length - to + 1);
    f->length -= to - from;
    f->cursor = f->anchor = from;
}

static void delete_selection(struct field *f)
{
    size_t a = f->cursor < f->anchor ? f->cursor : f->anchor;
    size_t b = f->cursor < f->anchor ? f->anchor : f->cursor;
    delete_range(f, a, b);
}

bool field_key(struct field *f, const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return false;
    bool shift = e->modifiers & MOD_SHIFT, ctrl = e->modifiers & MOD_CTRL;
    switch (e->key) {
    case KEY_LEFT:
        f->cursor = !shift && f->cursor != f->anchor
                    ? (f->cursor < f->anchor ? f->cursor : f->anchor) : step_back(f, f->cursor);
        if (!shift)
            f->anchor = f->cursor;
        return true;
    case KEY_RIGHT:
        f->cursor = !shift && f->cursor != f->anchor
                    ? (f->cursor > f->anchor ? f->cursor : f->anchor)
                    : step_forward(f, f->cursor);
        if (!shift)
            f->anchor = f->cursor;
        return true;
    case KEY_HOME:
        f->cursor = 0;
        if (!shift)
            f->anchor = 0;
        return true;
    case KEY_END:
        f->cursor = f->length;
        if (!shift)
            f->anchor = f->length;
        return true;
    case KEY_BACKSPACE:
        if (f->cursor != f->anchor)
            delete_selection(f);
        else
            delete_range(f, step_back(f, f->cursor), f->cursor);
        return true;
    case KEY_DELETE:
        if (f->cursor != f->anchor)
            delete_selection(f);
        else
            delete_range(f, f->cursor, step_forward(f, f->cursor));
        return true;
    default:
        break;
    }
    if (ctrl && e->key == KEY_A) {
        f->anchor = 0;
        f->cursor = f->length;
        return true;
    }
    if (ctrl || (e->modifiers & MOD_LEFT_ALT) || e->codepoint < 0x20 || e->codepoint == 0x7F)
        return false;
    char bytes[8];
    size_t n = 0;
    if (e->accent != 0)
        n += gfx_utf8_encode(e->accent, bytes);
    n += gfx_utf8_encode(e->codepoint, bytes + n);
    delete_selection(f);
    if (f->length + n >= sizeof f->text)
        return true;
    memmove(f->text + f->cursor + n, f->text + f->cursor, f->length - f->cursor + 1);
    memcpy(f->text + f->cursor, bytes, n);
    f->length += n;
    f->cursor += n;
    f->anchor = f->cursor;
    return true;
}

/* ------------------------------------------------------------ layout -- */

const char *tool_label(enum tool t)
{
    switch (t) {
    case TOOL_OPEN:    return "Open...";
    case TOOL_EXTRACT: return tree_selected_count(&app.tree) > 0 ? "Extract selection..."
                                                                  : "Extract all...";
    case TOOL_TEST:    return "Test";
    case TOOL_CREATE:  return "Create...";
    default:           return "";
    }
}

bool tool_enabled(enum tool t)
{
    if (app.job != NULL || app.sheet.kind != SHEET_NONE)
        return false;
    if (t == TOOL_EXTRACT || t == TOOL_TEST)
        return app.archive != NULL;
    return true;
}

void layout_compute(struct layout *l, int32_t width, int32_t height)
{
    memset(l, 0, sizeof *l);
    l->toolbar = gfx_rect_make(0, 0, width, TOOLBAR_H);
    int32_t x = 12;
    for (int t = 0; t < TOOL_COUNT; t++) {
        int32_t w = look_button_width(tool_label((enum tool)t));
        if (t == TOOL_EXTRACT) {
            int32_t wide = look_button_width("Extract selection...");
            w = w > wide ? w : wide;
        }
        l->tools[t] = gfx_rect_make(x, (TOOLBAR_H - LOOK_BUTTON_H) / 2, w, LOOK_BUTTON_H);
        x += w + 8;
    }
    l->header = gfx_rect_make(0, TOOLBAR_H, width, HEADER_H);
    int32_t list_h = height - TOOLBAR_H - HEADER_H - STATUS_H;
    l->list = gfx_rect_make(0, TOOLBAR_H + HEADER_H, width - LOOK_SCROLLBAR_SIZE,
                            list_h > 0 ? list_h : 0);
    l->scrollbar = gfx_rect_make(width - LOOK_SCROLLBAR_SIZE, l->list.y, LOOK_SCROLLBAR_SIZE,
                                 l->list.h);
    l->status = gfx_rect_make(0, height - STATUS_H, width, STATUS_H);
    /* Columns, right to left: Modified (if there is room), Packed, Size. */
    l->show_date = width >= 640;
    int32_t right = l->list.w - 12;
    if (l->show_date) {
        l->date_x = right;
        right -= 140;
    }
    l->packed_x = right;
    l->size_x = right - 96;
    l->name_x = 12;
}

long visible_rows(const struct layout *l)
{
    return l->list.h / ROW_H;
}

struct look_scrollbar list_scrollbar(const struct layout *l)
{
    struct look_scrollbar sb;
    memset(&sb, 0, sizeof sb);
    sb.rect = l->scrollbar;
    sb.vertical = true;
    sb.total = (int64_t)app.tree.row_count;
    sb.visible = visible_rows(l);
    sb.position = app.top;
    if (app.hover.kind == HIT_SCROLL_THUMB || app.dragging_thumb)
        sb.hot = LOOK_SCROLL_THUMB;
    sb.pressed = app.dragging_thumb;
    return sb;
}

/* Where an expander chevron is on a row. */
static struct gfx_rect expander_rect(const struct layout *l, long row)
{
    const struct tree_node *nd = &app.tree.nodes[app.tree.rows[row]];
    int32_t y = l->list.y + (int32_t)(row - app.top) * ROW_H;
    return gfx_rect_make(l->name_x + nd->depth * INDENT, y, 16, ROW_H);
}

/* ----------------------------------------------------------- the sheets -- */

struct sheet_layout {
    struct gfx_rect box, text, field, list, check, bar, current, counts;
    struct gfx_rect buttons[SHEET_BUTTONS];
    /* CREATE */
    struct gfx_rect sources, add_field, add_button, path_field, formats[4], level;
    int32_t label_sources, label_path, label_format, label_level;
    int32_t top;                    /* below the title                    */
};

static const enum kz_format formats[4] = { KZ_FORMAT_ZIP, KZ_FORMAT_TAR, KZ_FORMAT_TAR_GZ,
                                           KZ_FORMAT_GZIP };
static const char *const format_labels[4] = { "zip", "tar", "tar.gz", "gz" };

long ui_sheet_list_rows(void)
{
    return app.sheet.kind == SHEET_CREATE ? 5 : 8;
}

static void sheet_layout(const struct gfx_surface *s, struct sheet_layout *L)
{
    memset(L, 0, sizeof *L);
    const struct sheet *sh = &app.sheet;
    int32_t w = sh->kind == SHEET_CREATE ? CREATE_W : SHEET_W;
    if (w > s->width - 24)
        w = s->width - 24;
    int32_t inner = w - 2 * PAD;
    int32_t top = 18 + look_font(LOOK_FONT_MEDIUM)->line_height + 12;
    int32_t y = top;
    L->top = top;
    if (sh->text[0] != '\0') {
        int32_t th = gfx_text_wrapped_height(normal(), sh->text, inner);
        int32_t max_text = sh->kind == SHEET_DRY_RUN ? 120 : 260;
        if (th > max_text)
            th = max_text;
        L->text = gfx_rect_make(PAD, y, inner, th);
        y += th + 14;
    }
    switch (sh->kind) {
    case SHEET_PROMPT:
        L->field = gfx_rect_make(PAD, y, inner, LOOK_FIELD_H);
        y += LOOK_FIELD_H + 18;
        break;
    case SHEET_DRY_RUN:
        if (app.summary.line_count > 0) {
            long rows = (long)app.summary.line_count < ui_sheet_list_rows()
                        ? (long)app.summary.line_count : ui_sheet_list_rows();
            L->list = gfx_rect_make(PAD, y, inner, (int32_t)rows * LINE_H + 8);
            y += L->list.h + 16;
        }
        break;
    case SHEET_PROGRESS:
        L->current = gfx_rect_make(PAD, y, inner, normal()->line_height);
        y += normal()->line_height + 10;
        L->bar = gfx_rect_make(PAD, y, inner, BAR_H);
        y += BAR_H + 10;
        L->counts = gfx_rect_make(PAD, y, inner, small()->line_height);
        y += small()->line_height + 18;
        break;
    case SHEET_EXISTS:
        L->check = gfx_rect_make(PAD, y, inner, 24);
        y += 24 + 16;
        break;
    case SHEET_CREATE: {
        L->label_sources = y;
        y += small()->line_height + 4;
        L->sources = gfx_rect_make(PAD, y, inner, (int32_t)ui_sheet_list_rows() * LINE_H + 8);
        y += L->sources.h + 8;
        int32_t add_w = look_button_width("Add");
        L->add_field = gfx_rect_make(PAD, y, inner - add_w - 8, LOOK_FIELD_H);
        L->add_button = gfx_rect_make(PAD + inner - add_w, y, add_w, LOOK_BUTTON_H);
        y += LOOK_FIELD_H + 14;
        L->label_path = y;
        y += small()->line_height + 4;
        L->path_field = gfx_rect_make(PAD, y, inner, LOOK_FIELD_H);
        y += LOOK_FIELD_H + 14;
        L->label_format = y;
        int32_t fx = PAD + 70;
        for (int i = 0; i < 4; i++) {
            int32_t bw = look_button_width(format_labels[i]);
            L->formats[i] = gfx_rect_make(fx, y, bw, LOOK_BUTTON_H);
            fx += bw + 6;
        }
        y += LOOK_BUTTON_H + 12;
        L->label_level = y;
        L->level = gfx_rect_make(PAD + 140, y, inner - 140, 28);
        y += 28 + 18;
        break;
    }
    default:
        y += 6;
        break;
    }
    /* The buttons, right-aligned along the bottom. */
    int32_t bx = w - PAD;
    for (int i = sh->button_count - 1; i >= 0; i--) {
        int32_t bw = look_button_width(sh->buttons[i]);
        if (bw < 88)
            bw = 88;
        bx -= bw;
        L->buttons[i] = gfx_rect_make(bx, y, bw, LOOK_BUTTON_H);
        bx -= 8;
    }
    y += LOOK_BUTTON_H + PAD;
    if (y > s->height - 24)
        y = s->height - 24;
    L->box = gfx_rect_make((s->width - w) / 2, (s->height - y) / 2, w, y);
    if (L->box.y < 12)
        L->box.y = 12;
    /* Everything above was relative to the box: move it there. */
    struct gfx_rect *all[] = { &L->text, &L->field, &L->list, &L->check, &L->bar, &L->current,
                               &L->counts, &L->sources, &L->add_field, &L->add_button,
                               &L->path_field, &L->level, &L->buttons[0], &L->buttons[1],
                               &L->buttons[2], &L->buttons[3], &L->formats[0], &L->formats[1],
                               &L->formats[2], &L->formats[3] };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
        if (all[i]->w == 0 && all[i]->h == 0)
            continue;
        all[i]->x += L->box.x;
        all[i]->y += L->box.y;
    }
    L->label_sources += L->box.y;
    L->label_path += L->box.y;
    L->label_format += L->box.y;
    L->label_level += L->box.y;
    L->top += L->box.y;
}

struct gfx_rect ui_level_rect(void)
{
    struct sheet_layout L;
    sheet_layout(wm_window_surface(app.window), &L);
    return L.level;
}

/* ------------------------------------------------------------ hit test -- */

static struct hit make_hit(enum hit_kind kind, long index)
{
    struct hit h = { kind, index };
    return h;
}

static struct hit sheet_hit(const struct gfx_surface *s, int32_t x, int32_t y)
{
    struct sheet_layout L;
    sheet_layout(s, &L);
    const struct sheet *sh = &app.sheet;
    for (int i = 0; i < sh->button_count; i++)
        if (gfx_rect_contains(L.buttons[i], x, y))
            return make_hit(HIT_BUTTON, i);
    if (sh->kind == SHEET_PROMPT && gfx_rect_contains(L.field, x, y))
        return make_hit(HIT_FIELD, 0);
    if (sh->kind == SHEET_EXISTS && gfx_rect_contains(L.check, x, y))
        return make_hit(HIT_CHECK, 0);
    if (sh->kind == SHEET_DRY_RUN && gfx_rect_contains(L.list, x, y))
        return make_hit(HIT_SHEET_LIST, 0);
    if (sh->kind == SHEET_CREATE) {
        if (gfx_rect_contains(L.path_field, x, y))
            return make_hit(HIT_FIELD, 0);
        if (gfx_rect_contains(L.add_field, x, y))
            return make_hit(HIT_ADD_FIELD, 0);
        if (gfx_rect_contains(L.add_button, x, y))
            return make_hit(HIT_ADD_BUTTON, 0);
        for (int i = 0; i < 4; i++)
            if (gfx_rect_contains(L.formats[i], x, y))
                return make_hit(HIT_FORMAT, i);
        if (gfx_rect_contains(L.level, x, y))
            return make_hit(HIT_LEVEL, 0);
        if (gfx_rect_contains(L.sources, x, y)) {
            long row = sh->scroll + (y - L.sources.y - 4) / LINE_H;
            if (row < 0 || row >= (long)app.create.count)
                return make_hit(HIT_SHEET_LIST, 0);
            if (x >= L.sources.x + L.sources.w - 28)
                return make_hit(HIT_SOURCE_REMOVE, row);
            return make_hit(HIT_SOURCE, row);
        }
    }
    if (gfx_rect_contains(L.box, x, y))
        return make_hit(HIT_SHEET, 0);
    return make_hit(HIT_NONE, 0);
}

struct hit ui_hit(int32_t x, int32_t y)
{
    struct gfx_surface *s = wm_window_surface(app.window);
    if (app.sheet.kind != SHEET_NONE)
        return sheet_hit(s, x, y);
    struct layout l;
    layout_compute(&l, s->width, s->height);
    for (int t = 0; t < TOOL_COUNT; t++)
        if (gfx_rect_contains(l.tools[t], x, y))
            return make_hit(HIT_TOOL, t);
    if (gfx_rect_contains(l.scrollbar, x, y)) {
        struct look_scrollbar sb = list_scrollbar(&l);
        enum look_scroll_part part = look_scrollbar_hit(&sb, x, y);
        if (part == LOOK_SCROLL_THUMB)
            return make_hit(HIT_SCROLL_THUMB, 0);
        if (part != LOOK_SCROLL_NONE)
            return make_hit(HIT_SCROLL_TRACK, part);
    }
    if (gfx_rect_contains(l.list, x, y)) {
        long row = app.top + (y - l.list.y) / ROW_H;
        if (row >= (long)app.tree.row_count)
            return make_hit(HIT_LIST, 0);
        const struct tree_node *nd = &app.tree.nodes[app.tree.rows[row]];
        if (nd->folder && gfx_rect_contains(expander_rect(&l, row), x, y))
            return make_hit(HIT_EXPANDER, row);
        return make_hit(HIT_ROW, row);
    }
    return make_hit(HIT_NONE, 0);
}

/* ------------------------------------------------------------- drawing -- */

static bool hovering(enum hit_kind kind, long index)
{
    return app.hover.kind == kind && app.hover.index == index;
}

static bool pressing(enum hit_kind kind, long index)
{
    return app.pressed.kind == kind && app.pressed.index == index && hovering(kind, index);
}

static void draw_toolbar(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, l->toolbar, LOOK_TOOLBAR);
    for (int t = 0; t < TOOL_COUNT; t++) {
        unsigned flags = tool_enabled((enum tool)t) ? 0 : LOOK_OFF;
        if (hovering(HIT_TOOL, t))
            flags |= LOOK_HOT;
        if (pressing(HIT_TOOL, t))
            flags |= LOOK_DOWN;
        look_button(s, l->tools[t], tool_label((enum tool)t),
                    t == TOOL_EXTRACT && app.archive != NULL ? LOOK_BUTTON_PRIMARY
                                                             : LOOK_BUTTON_NORMAL, flags);
    }
    look_separator(s, 0, TOOLBAR_H - 1, l->toolbar.w);
}

static void draw_number(struct gfx_surface *s, int32_t right, int32_t y, const char *text,
                        uint32_t color)
{
    int32_t w = gfx_text_width(normal(), text);
    gfx_draw_text(s, normal(), right - w, y, text, color);
}

static void draw_header(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, l->header, LOOK_WINDOW);
    int32_t y = l->header.y + (HEADER_H - small()->line_height) / 2;
    gfx_draw_text(s, small(), l->name_x, y, "Name", LOOK_TEXT_3);
    int32_t w = gfx_text_width(small(), "Size");
    gfx_draw_text(s, small(), l->size_x - w, y, "Size", LOOK_TEXT_3);
    w = gfx_text_width(small(), "Packed");
    gfx_draw_text(s, small(), l->packed_x - w, y, "Packed", LOOK_TEXT_3);
    if (l->show_date)
        gfx_draw_text(s, small(), l->date_x - 120, y, "Modified", LOOK_TEXT_3);
    look_separator(s, 0, l->header.y + HEADER_H - 1, l->header.w);
}

/* A folder or a page, 14 x 14 at (x, y). */
static void draw_icon(struct gfx_surface *s, int32_t x, int32_t y, bool folder, bool warn)
{
    if (folder) {
        gfx_fill_round_rect(s, gfx_rect_make(x, y + 1, 7, 4), 1, gfx_rgb(0xD8, 0x96, 0x2A));
        gfx_fill_round_rect(s, gfx_rect_make(x, y + 3, 14, 10), 2, gfx_rgb(0xF6, 0xB2, 0x32));
    } else {
        gfx_fill_round_rect(s, gfx_rect_make(x + 2, y, 11, 14), 2, gfx_rgb(0xE8, 0xEC, 0xF2));
        for (int i = 0; i < 3; i++)
            gfx_draw_hline(s, x + 4, y + 4 + i * 3, 7, gfx_rgb(0xA0, 0xAA, 0xBA));
    }
    if (warn)
        gfx_fill_circle(s, (float)x + 12.0f, (float)y + 11.0f, 3.5f, LOOK_WARNING);
}

static const char *marks_of(const struct tree_node *nd)
{
    if (nd->flags & KZ_ENTRY_UNSAFE)
        return nd->folder ? "  (holds unsafe names)" : "  (unsafe name: never extracted)";
    if (nd->flags & KZ_ENTRY_ENCRYPTED)
        return "  (encrypted)";
    if (nd->flags & KZ_ENTRY_UNSUPPORTED)
        return "  (not supported)";
    if (nd->type == KZ_ENTRY_SYMLINK || nd->type == KZ_ENTRY_HARDLINK)
        return "  (link: never extracted)";
    if (nd->type == KZ_ENTRY_OTHER)
        return "  (special file: skipped)";
    return "";
}

static void draw_list(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, gfx_rect_make(0, l->list.y, s->width, l->list.h), LOOK_EDITOR);
    if (app.archive == NULL) {
        const char *line1 = app.job != NULL ? "Opening..." : "No archive open";
        const char *line2 = "Open a .zip, .tar, .tar.gz or .gz archive, or create one.";
        int32_t cy = l->list.y + l->list.h / 2 - 24;
        gfx_draw_text_in(s, look_font(LOOK_FONT_MEDIUM), gfx_rect_make(0, cy, l->list.w, 24),
                         line1, GFX_ALIGN_CENTER, LOOK_TEXT_2);
        gfx_draw_text_in(s, normal(), gfx_rect_make(0, cy + 28, l->list.w, 20), line2,
                         GFX_ALIGN_CENTER, LOOK_TEXT_3);
        return;
    }
    gfx_set_clip(s, l->list);
    bool packed_known = kz_archive_format(app.archive) == KZ_FORMAT_ZIP ||
                        kz_archive_format(app.archive) == KZ_FORMAT_TAR;
    long rows = visible_rows(l) + 1;
    for (long i = 0; i < rows; i++) {
        long row = app.top + i;
        if (row >= (long)app.tree.row_count)
            break;
        const struct tree_node *nd = &app.tree.nodes[app.tree.rows[row]];
        struct gfx_rect r = gfx_rect_make(0, l->list.y + (int32_t)i * ROW_H, l->list.w, ROW_H);
        if (nd->selected)
            gfx_fill_rect(s, r, app.focused ? LOOK_SELECTION : LOOK_SELECTION_DIM);
        else if (hovering(HIT_ROW, row) || hovering(HIT_EXPANDER, row))
            gfx_fill_rect(s, r, LOOK_HOVER);
        if (row == app.focus && app.focused)
            gfx_draw_rect(s, gfx_rect_inset(r, 1), 1, gfx_rgba(0x2D, 0x7D, 0xD2, 0xC0));
        int32_t x = l->name_x + nd->depth * INDENT;
        int32_t ty = r.y + (ROW_H - normal()->line_height) / 2;
        if (nd->folder && nd->first_child >= 0)
            look_chevron(s, (float)x + 7.0f, (float)r.y + ROW_H / 2.0f, nd->expanded ? 1 : 3,
                         hovering(HIT_EXPANDER, row) ? LOOK_TEXT : LOOK_TEXT_2);
        bool warn = (nd->flags & (KZ_ENTRY_UNSAFE | KZ_ENTRY_ENCRYPTED | KZ_ENTRY_UNSUPPORTED)) ||
                    nd->type == KZ_ENTRY_SYMLINK || nd->type == KZ_ENTRY_HARDLINK;
        draw_icon(s, x + 18, r.y + (ROW_H - 14) / 2, nd->folder, warn);
        char name[FILE_NAME_MAX + 48];
        snprintf(name, sizeof name, "%.*s%s", (int)(nd->name_length > FILE_NAME_MAX - 1
                                                      ? FILE_NAME_MAX - 1 : nd->name_length),
                 nd->name, marks_of(nd));
        int32_t name_w = l->size_x - 90 - (x + 40);
        gfx_draw_text_fit(s, normal(), x + 40, ty, name, name_w > 40 ? name_w : 40,
                          warn ? LOOK_WARNING : LOOK_TEXT);
        char text[40];
        format_size(nd->size, text, sizeof text);
        draw_number(s, l->size_x, ty, text, LOOK_TEXT_2);
        if (packed_known)
            format_size(nd->packed, text, sizeof text);
        else
            strlcpy(text, "-", sizeof text);
        draw_number(s, l->packed_x, ty, text, LOOK_TEXT_3);
        if (l->show_date && !nd->folder) {
            format_date(nd->modified, text, sizeof text);
            draw_number(s, l->date_x, ty, text, LOOK_TEXT_3);
        }
    }
    gfx_reset_clip(s);
    struct look_scrollbar sb = list_scrollbar(l);
    look_scrollbar_draw(s, &sb);
}

static void draw_status(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, l->status, LOOK_TOOLBAR);
    look_separator(s, 0, l->status.y, l->status.w);
    char text[sizeof app.status + FILE_NAME_MAX];
    uint32_t color = LOOK_TEXT_2;
    if (app.status[0] != '\0') {
        strlcpy(text, app.status, sizeof text);
        color = app.status_error ? LOOK_DANGER : LOOK_TEXT_2;
    } else if (app.archive != NULL) {
        char size[32], packed[32];
        format_size(app.tree.size, size, sizeof size);
        format_size(app.tree.packed, packed, sizeof packed);
        enum kz_format f = kz_archive_format(app.archive);
        bool known = f == KZ_FORMAT_ZIP || f == KZ_FORMAT_TAR;
        snprintf(text, sizeof text, "%s  -  %s, %lu %s in %lu %s, %s%s%s%s", path_last(app.path),
                 kz_format_name(f), (unsigned long)app.tree.files,
                 app.tree.files == 1 ? "file" : "files", (unsigned long)app.tree.folders,
                 app.tree.folders == 1 ? "folder" : "folders", size, known ? " (" : "",
                 known ? packed : "", known ? " packed)" : "");
        size_t selected = tree_selected_count(&app.tree);
        if (selected > 0) {
            size_t n = strlen(text);
            snprintf(text + n, sizeof text - n, ";  %lu selected", (unsigned long)selected);
        }
    } else {
        strlcpy(text, "Kondensar: zip, tar, tar.gz and gzip archives", sizeof text);
    }
    gfx_draw_text_fit(s, normal(), 12, l->status.y + (STATUS_H - normal()->line_height) / 2,
                      text, l->status.w - 24, color);
}

static unsigned button_flags(int i)
{
    const struct sheet *sh = &app.sheet;
    unsigned flags = sh->button_off[i] ? LOOK_OFF : 0;
    if (hovering(HIT_BUTTON, i))
        flags |= LOOK_HOT;
    if (pressing(HIT_BUTTON, i))
        flags |= LOOK_DOWN;
    return flags;
}

static void draw_field(struct gfx_surface *s, struct gfx_rect r, const struct field *f,
                       bool focused, const char *placeholder)
{
    look_field(s, r, f->text, f->length, f->cursor, f->anchor, placeholder,
               focused ? LOOK_FOCUS : 0);
}

static uint32_t line_color(enum summary_kind kind)
{
    switch (kind) {
    case SUM_REFUSED: return LOOK_DANGER;
    case SUM_SKIPPED: return LOOK_WARNING;
    case SUM_EXISTS:  return LOOK_TEXT;
    default:          return LOOK_TEXT_2;
    }
}

static void draw_sheet(struct gfx_surface *s)
{
    struct sheet *sh = &app.sheet;
    struct sheet_layout L;
    sheet_layout(s, &L);
    look_dim(s, gfx_surface_rect(s));
    look_dialog(s, L.box, sh->title);
    if (sh->text[0] != '\0') {
        gfx_set_clip(s, L.text);
        gfx_draw_text_wrapped(s, normal(), L.text, sh->text, GFX_ALIGN_LEFT, LOOK_TEXT_2);
        gfx_reset_clip(s);
    }
    switch (sh->kind) {
    case SHEET_PROMPT:
        draw_field(s, L.field, &sh->field, true, NULL);
        break;
    case SHEET_DRY_RUN:
        if (L.list.h > 0) {
            gfx_fill_round_rect(s, L.list, LOOK_RADIUS, LOOK_EDITOR);
            gfx_set_clip(s, gfx_rect_inset(L.list, 2));
            for (long i = 0; i < ui_sheet_list_rows(); i++) {
                long k = sh->scroll + i;
                if (k >= (long)app.summary.line_count)
                    break;
                const struct summary_line *line = &app.summary.lines[k];
                gfx_draw_text_fit(s, small(), L.list.x + 8, L.list.y + 4 + (int32_t)i * LINE_H,
                                  line->text, L.list.w - 16, line_color(line->kind));
            }
            gfx_reset_clip(s);
        }
        break;
    case SHEET_PROGRESS: {
        const struct job_view *v = &app.view;
        gfx_draw_text_fit(s, normal(), L.current.x, L.current.y,
                          v->current[0] ? v->current : phase_text(v->progress.phase),
                          L.current.w, LOOK_TEXT);
        unsigned percent = progress_percent(&v->progress);
        gfx_fill_round_rect(s, L.bar, BAR_H / 2, gfx_rgba(0xFF, 0xFF, 0xFF, 0x30));
        int32_t fill = (int32_t)((int64_t)L.bar.w * percent / 100);
        if (fill > 0)
            gfx_fill_round_rect(s, gfx_rect_make(L.bar.x, L.bar.y, fill < BAR_H ? BAR_H : fill,
                                                 BAR_H), BAR_H / 2, LOOK_ACCENT);
        char done[32], total[32], counts[160];
        format_size(v->progress.done_bytes, done, sizeof done);
        format_size(v->progress.total_bytes, total, sizeof total);
        if (v->cancel)
            strlcpy(counts, "Cancelling: nothing half-written is left behind...", sizeof counts);
        else if (v->progress.total_bytes > 0)
            snprintf(counts, sizeof counts, "%u%%  -  %s of %s, %lu of %lu entries", percent, done,
                     total, (unsigned long)v->progress.done_entries,
                     (unsigned long)v->progress.total_entries);
        else
            snprintf(counts, sizeof counts, "%s  -  %lu entries, %s", phase_text(v->progress.phase),
                     (unsigned long)v->progress.done_entries, done);
        gfx_draw_text_fit(s, small(), L.counts.x, L.counts.y, counts, L.counts.w, LOOK_TEXT_3);
        break;
    }
    case SHEET_EXISTS: {
        struct gfx_rect box = gfx_rect_make(L.check.x, L.check.y + 3, 18, 18);
        gfx_fill_round_rect(s, box, 4, sh->for_all ? LOOK_ACCENT : LOOK_FIELD);
        gfx_draw_round_rect(s, box, 4, 1, sh->for_all ? LOOK_ACCENT : LOOK_FIELD_BORDER);
        if (sh->for_all)
            look_check(s, (float)box.x + 9.0f, (float)box.y + 9.0f, LOOK_TEXT);
        gfx_draw_text(s, normal(), box.x + 28, L.check.y + (24 - normal()->line_height) / 2,
                      "Do the same for every file that is already there",
                      hovering(HIT_CHECK, 0) ? LOOK_TEXT : LOOK_TEXT_2);
        break;
    }
    case SHEET_CREATE: {
        struct create_form *c = &app.create;
        gfx_draw_text(s, small(), L.sources.x, L.label_sources, "What goes in", LOOK_TEXT_3);
        gfx_fill_round_rect(s, L.sources, LOOK_RADIUS, LOOK_EDITOR);
        gfx_set_clip(s, gfx_rect_inset(L.sources, 2));
        if (c->count == 0)
            gfx_draw_text(s, normal(), L.sources.x + 10, L.sources.y + 6,
                          "Nothing yet: type a file or folder below and press Add.", LOOK_TEXT_3);
        for (long i = 0; i < ui_sheet_list_rows(); i++) {
            long k = sh->scroll + i;
            if (k >= (long)c->count)
                break;
            struct gfx_rect row = gfx_rect_make(L.sources.x + 2, L.sources.y + 4 + (int32_t)i *
                                                LINE_H, L.sources.w - 4, LINE_H);
            if (k == c->selected)
                gfx_fill_rect(s, row, LOOK_SELECTION_DIM);
            else if (hovering(HIT_SOURCE, k) || hovering(HIT_SOURCE_REMOVE, k))
                gfx_fill_rect(s, row, LOOK_HOVER);
            gfx_draw_text_fit(s, normal(), row.x + 8, row.y + 1, c->sources[k], row.w - 44,
                              LOOK_TEXT);
            gfx_draw_text(s, normal(), row.x + row.w - 20, row.y + 1, "x",
                          hovering(HIT_SOURCE_REMOVE, k) ? LOOK_DANGER : LOOK_TEXT_3);
        }
        gfx_reset_clip(s);
        draw_field(s, L.add_field, &c->add, c->focus == 1, "A file or folder to add");
        unsigned flags = (hovering(HIT_ADD_BUTTON, 0) ? LOOK_HOT : 0) |
                         (pressing(HIT_ADD_BUTTON, 0) ? LOOK_DOWN : 0) |
                         (c->add.length == 0 ? LOOK_OFF : 0);
        look_button(s, L.add_button, "Add", LOOK_BUTTON_NORMAL, flags);
        gfx_draw_text(s, small(), L.path_field.x, L.label_path, "The archive", LOOK_TEXT_3);
        draw_field(s, L.path_field, &c->path, c->focus == 0, "/home/you/Archive.zip");
        gfx_draw_text(s, normal(), L.path_field.x, L.label_format + 6, "Format", LOOK_TEXT_2);
        for (int i = 0; i < 4; i++) {
            unsigned f = (hovering(HIT_FORMAT, i) ? LOOK_HOT : 0);
            look_button(s, L.formats[i], format_labels[i],
                        c->format == formats[i] ? LOOK_BUTTON_PRIMARY : LOOK_BUTTON_NORMAL, f);
        }
        char level[48];
        bool stores = c->format == KZ_FORMAT_TAR;
        snprintf(level, sizeof level, stores ? "Level: none (tar)" : "Level: %d%s", c->level,
                 c->level == 0 ? " (store)" : c->level == 9 ? " (smallest)" : "");
        gfx_draw_text(s, normal(), L.path_field.x, L.label_level + 4, level, LOOK_TEXT_2);
        look_slider(s, L.level, (uint32_t)(c->level * 1000 / 9),
                    (stores ? LOOK_OFF : 0) | (hovering(HIT_LEVEL, 0) ? LOOK_HOT : 0) |
                    (app.dragging_level ? LOOK_DOWN : 0));
        break;
    }
    default:
        break;
    }
    for (int i = 0; i < sh->button_count; i++) {
        enum look_button_style style = i == sh->default_button
            ? (sh->danger ? LOOK_BUTTON_DANGER : LOOK_BUTTON_PRIMARY) : LOOK_BUTTON_NORMAL;
        look_button(s, L.buttons[i], sh->buttons[i], style, button_flags(i));
    }
}

void ui_draw(void)
{
    if (app.window == NULL || !app.visible)
        return;
    ui_paint(wm_window_surface(app.window));
    wm_window_present(app.window, NULL, 0);
}

void ui_paint(struct gfx_surface *s)
{
    struct layout l;
    layout_compute(&l, s->width, s->height);
    gfx_clear(s, LOOK_WINDOW);
    draw_toolbar(s, &l);
    draw_header(s, &l);
    draw_list(s, &l);
    draw_status(s, &l);
    if (app.sheet.kind != SHEET_NONE)
        draw_sheet(s);
}
