/*
 * ui.c - the Kondensar window through the toolkit (kui, TK7): the state
 * (struct app, main.c) becomes an element tree each frame.
 *
 *   tool bar   kui buttons: Open..., Extract selection/all..., Test,
 *              Create... (Extract the primary one while an archive is
 *              open); one that can't be used now is disabled
 *   header     Name, Size, Packed, Modified (caption grey)
 *   the tree   a kui list of several-at-once rows (KUI_MULTI): each item
 *              at its folder's level (18-point indents), a chevron
 *              (KUI_DISCLOSURE) for a folder that holds something, the
 *              folder or page icon (a painter), the name in the warning
 *              colour with what is wrong with it, the sizes and the date
 *   status     the archive's summary, or what just happened
 *   sheets     kui dialogs: a message, a prompt (a field, Choose...), the
 *              dry run's "Extract?" (its lines a list), the progress
 *              (kui_progress), "already there" (a check box), Create (a
 *              list of what goes in, two fields, the format, the level)
 *
 * The list scrolls, moves the current row and chooses rows itself (Up,
 * Down, Page Up/Down, Home, End, Shift and Ctrl with them, Space, Ctrl+A,
 * the clicks); it tells main.c what changed (kz_update) and main.c keeps
 * the tree's `selected` marks. The toolkit's meaning tree names every
 * element, so a screen reader or an agent sees the same window.
 */
#include "kzapp.h"
#include "kui_textgrow.h"

#define SHEET_W     520
#define CREATE_W    580
#define SHEET_PAD   22
#define LINE_H      20          /* a line in a sheet's list                */
#define DATE_W      140         /* the Modified column                     */
#define NUMBER_W    96          /* Size and Packed                         */

/* ------------------------------------------------------------ fields -- */

void field_set(struct field *f, const char *text)
{
    f->length = strlcpy(f->text, text, sizeof f->text);
    if (f->length >= sizeof f->text)
        f->length = sizeof f->text - 1;
}

void field_take(struct field *f, const char *text, size_t length)
{
    if (text == NULL)
        length = 0;
    if (length > sizeof f->text - 1) {
        length = sizeof f->text - 1;
        /* don't cut a character in two: back to its first byte */
        while (length > 0 && ((uint8_t)text[length] & 0xC0) == 0x80)
            length--;
    }
    if (length > 0)
        memcpy(f->text, text, length);
    f->text[length] = '\0';
    f->length = length;
}

/* -------------------------------------------------------------- tools -- */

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

void level_text(const struct create_form *c, char *out, size_t size)
{
    if (c->format == KZ_FORMAT_TAR)
        strlcpy(out, "Level: none (tar)", size);
    else
        snprintf(out, size, "Level: %d%s", c->level,
                 c->level == 0 ? " (store)" : c->level == 9 ? " (smallest)" : "");
}

/* The Size, Packed and Modified columns: NUMBER_W and DATE_W at 100%
 * text, wider by what their words grow at a bigger text size (K583:
 * at 150% they ran together). Worked out once a view (kz_view). */
static int32_t number_w = NUMBER_W, date_w = DATE_W;

static void column_widths(kui_ui *ui)
{
    char date[40];
    format_date(1798761540, date, sizeof date);    /* 31 December 2026, 23:59 */
    number_w = kui_text_grown(ui, KUI_F_BODY, "1023.9 MB", NUMBER_W);
    date_w = kui_text_grown(ui, KUI_F_BODY, date, DATE_W);
}

/* The width of `text` in font f at the window's text size (points). */
static int32_t text_w(kui_ui *ui, enum kui_font_token f, const char *text)
{
    return gfx_text_width(kui_theme_font(kui_get_theme(ui), f, 100), text);
}

/* A button as wide as look_button_width made it: the label and 16 a
 * side. */
static int32_t button_w(kui_ui *ui, const char *label)
{
    return text_w(ui, KUI_F_BODY, label) + 32;
}

static void tool_bar(kui_ui *ui)
{
    static const char *const names[TOOL_COUNT] = {
        "Open an archive", "Extract", "Test the archive", "Create an archive" };
    static const uint32_t keys[TOOL_COUNT] = { 'o', 'e', 't', 'n' };
    kui_stack(ui, KUI_KEY("toolbar"), .width = KUI_GROW, .height = KUI_FIXED(TOOLBAR_H),
              .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
        kui_column(ui, .width = KUI_GROW, .height = KUI_GROW) {
            kui_box(ui, .width = KUI_GROW, .height = KUI_GROW);
            kui_separator(ui);
        }
        kui_row(ui, KUI_KEY("tools"), .width = KUI_GROW, .height = KUI_GROW,
                .pad = { .left = 12 }, .gap = 8, .align_y = KUI_CENTER) {
            for (int t = 0; t < TOOL_COUNT; t++) {
                int32_t w = button_w(ui, tool_label((enum tool)t));
                if (t == TOOL_EXTRACT) {        /* as wide as its longer label */
                    int32_t wide = button_w(ui, "Extract selection...");
                    w = w > wide ? w : wide;
                }
                bool primary = t == TOOL_EXTRACT && app.archive != NULL;
                kui_button(ui, tool_label((enum tool)t), .key = kui_key_n("tool", (uint64_t)t),
                           .msg = MSG_TOOL, .value = t, .width = KUI_FIXED(w),
                           .height = KUI_FIXED(LOOK_BUTTON_H),
                           .variant = primary ? KUI_BUTTON_PRIMARY : KUI_BUTTON_NORMAL,
                           .flags = tool_enabled((enum tool)t) ? 0 : KUI_DISABLED,
                           .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, keys[t]), .name = names[t]);
            }
        }
    }
}

/* ------------------------------------------------------------ header -- */

static void header(kui_ui *ui, bool show_date)
{
    kui_stack(ui, KUI_KEY("header"), .width = KUI_GROW, .height = KUI_FIXED(HEADER_H),
              .background = KUI_TOKEN(KUI_C_WINDOW)) {
        kui_column(ui, .width = KUI_GROW, .height = KUI_GROW) {
            kui_box(ui, .width = KUI_GROW, .height = KUI_GROW);
            kui_separator(ui);
        }
        kui_row(ui, KUI_KEY("titles"), .width = KUI_GROW, .height = KUI_GROW,
                .pad = { .left = 12, .right = 12 + LOOK_SCROLLBAR_SIZE }) {
            kui_text(ui, "Name", .width = KUI_GROW, .height = KUI_GROW,
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
            kui_text(ui, "Size", .width = KUI_FIXED(number_w), .height = KUI_GROW,
                     .text_align = KUI_END, .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
            kui_text(ui, "Packed", .width = KUI_FIXED(number_w), .height = KUI_GROW,
                     .text_align = KUI_END, .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
            if (show_date)
                kui_text(ui, "Modified", .width = KUI_FIXED(date_w), .height = KUI_GROW,
                         .pad = { .left = 20 }, .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
    }
}

/* ------------------------------------------------------------- icons -- */

/* A folder or a page, 14 x 14 points in the middle of r, with an amber
 * dot when the entry won't be extracted as it is. The colours are the
 * icons' own (the same in both themes), as the window always drew them.
 * user: bit 0 a folder, bit 1 the dot. */
static void paint_icon(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale)
{
    unsigned kind = (unsigned)(uintptr_t)user;
#define PT(v) ((int32_t)((int64_t)(v) * (int64_t)scale / 100))
    int32_t x = r.x + (r.w - PT(14)) / 2, y = r.y + (r.h - PT(14)) / 2;
    if (kind & 1) {
        gfx_fill_round_rect(s, gfx_rect_make(x, y + PT(1), PT(7), PT(4)), PT(1),
                            gfx_rgb(0xD8, 0x96, 0x2A));
        gfx_fill_round_rect(s, gfx_rect_make(x, y + PT(3), PT(14), PT(10)), PT(2),
                            gfx_rgb(0xF6, 0xB2, 0x32));
    } else {
        gfx_fill_round_rect(s, gfx_rect_make(x + PT(2), y, PT(11), PT(14)), PT(2),
                            gfx_rgb(0xE8, 0xEC, 0xF2));
        for (int i = 0; i < 3; i++)
            gfx_draw_hline(s, x + PT(4), y + PT(4 + i * 3), PT(7), gfx_rgb(0xA0, 0xAA, 0xBA));
    }
    if (kind & 2)
        gfx_fill_circle(s, (float)(x + PT(12)), (float)(y + PT(11)), 3.5f * (float)scale / 100.0f,
                        kui_theme_color(theme, KUI_C_WARNING));
#undef PT
}

static const struct kui_painter icons[4] = {
    { .paint = paint_icon, .user = (void *)0 }, { .paint = paint_icon, .user = (void *)1 },
    { .paint = paint_icon, .user = (void *)2 }, { .paint = paint_icon, .user = (void *)3 },
};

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

/* ------------------------------------------------------------ the tree -- */

/* No archive: two lines a little above the list's middle (24 points),
 * centred over the rows' width, as the window always drew them. */
static void empty_list(kui_ui *ui, int32_t list_h)
{
    int32_t above = list_h / 2 - 24;
    kui_column(ui, KUI_KEY("empty"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = { .right = LOOK_SCROLLBAR_SIZE }, .background = KUI_TOKEN(KUI_C_EDITOR)) {
        kui_box(ui, .height = KUI_FIXED(above > 0 ? above : 0));
        kui_text(ui, app.job != NULL ? "Opening..." : "No archive open", KUI_KEY("line1"),
                 .width = KUI_GROW, .height = KUI_FIXED(24), .text_align = KUI_CENTER,
                 .font = KUI_FONT(KUI_F_SUBTITLE), .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_box(ui, .height = KUI_FIXED(4));
        kui_text(ui, "Open a .zip, .tar, .tar.gz or .gz archive, or create one.",
                 KUI_KEY("line2"), .width = KUI_GROW, .height = KUI_FIXED(20),
                 .text_align = KUI_CENTER, .color = KUI_TOKEN(KUI_C_TEXT_3));
    }
}

static void tree_list(kui_ui *ui, bool show_date)
{
    bool packed_known = kz_archive_format(app.archive) == KZ_FORMAT_ZIP ||
                        kz_archive_format(app.archive) == KZ_FORMAT_TAR;
    size_t rows = app.tree.row_count < ROWS_MAX ? app.tree.row_count : ROWS_MAX;
    struct kui_range in;
    /* the rows end where they always did, before the old scroll bar's
     * room (the toolkit's thin bar shows inside the list) */
    kui_row(ui, KUI_KEY("rows"), .width = KUI_GROW, .height = KUI_GROW,
            .pad = { .right = LOOK_SCROLLBAR_SIZE }, .background = KUI_TOKEN(KUI_C_EDITOR))
    kui_list(ui, in, KUI_KEY("list"), .width = KUI_GROW, .height = KUI_GROW,
             .count = (uint32_t)rows, .item_height = ROW_H, .value = (int32_t)app.focus,
             .flags = KUI_MULTI, .msg = MSG_ROW, .background = KUI_TOKEN(KUI_C_EDITOR),
             .name = "Contents")
        for (uint32_t i = in.first; i < in.first + in.count && i < rows; i++) {
            const struct tree_node *nd = &app.tree.nodes[app.tree.rows[i]];
            bool warn = (nd->flags & (KZ_ENTRY_UNSAFE | KZ_ENTRY_ENCRYPTED |
                                      KZ_ENTRY_UNSUPPORTED)) ||
                        nd->type == KZ_ENTRY_SYMLINK || nd->type == KZ_ENTRY_HARDLINK;
            char name[FILE_NAME_MAX + 48], size[40], packed[40], date[40];
            int length = nd->name_length > FILE_NAME_MAX - 1 ? FILE_NAME_MAX - 1
                                                              : (int)nd->name_length;
            snprintf(name, sizeof name, "%.*s%s", length, nd->name, marks_of(nd));
            format_size(nd->size, size, sizeof size);
            if (packed_known)
                format_size(nd->packed, packed, sizeof packed);
            else
                strlcpy(packed, "-", sizeof packed);
            date[0] = '\0';
            if (!nd->folder)
                format_date(nd->modified, date, sizeof date);
            uint8_t level = nd->depth < 255 ? (uint8_t)nd->depth : 255;
            kui_item(ui, KUI_KEY_N("row", i), .value = (int32_t)i, .level = level,
                     .checked = nd->selected, .align_y = KUI_CENTER,
                     .pad = { .left = 12, .right = 12 }, .name = name) {
                if (nd->folder && nd->first_child >= 0)
                    kui_disclosure(ui, KUI_KEY("fold"), .checked = nd->expanded,
                                   .msg = MSG_FOLD + i, .width = KUI_FIXED(18),
                                   .height = KUI_FIXED(ROW_H),
                                   .name = nd->expanded ? "Close the folder" : "Open the folder");
                else
                    kui_box(ui, .width = KUI_FIXED(18), .height = KUI_FIXED(ROW_H));
                kui_custom(ui, KUI_KEY("icon"), .width = KUI_FIXED(14), .height = KUI_GROW,
                           .painter = &icons[(nd->folder ? 1 : 0) | (warn ? 2 : 0)]);
                kui_box(ui, .width = KUI_FIXED(8), .height = KUI_FIXED(ROW_H));
                kui_text(ui, name, KUI_KEY("name"), .width = KUI_GROW, .height = KUI_GROW,
                         .pad = { .right = 8 },
                         .color = KUI_TOKEN(warn ? KUI_C_WARNING : KUI_C_TEXT));
                kui_text(ui, size, KUI_KEY("size"), .width = KUI_FIXED(number_w),
                         .height = KUI_GROW, .text_align = KUI_END,
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
                kui_text(ui, packed, KUI_KEY("packed"), .width = KUI_FIXED(number_w),
                         .height = KUI_GROW, .text_align = KUI_END,
                         .color = KUI_TOKEN(KUI_C_TEXT_3));
                if (show_date)
                    kui_text(ui, date, KUI_KEY("date"), .width = KUI_FIXED(date_w),
                             .height = KUI_GROW, .text_align = KUI_END,
                             .color = KUI_TOKEN(KUI_C_TEXT_3));
            }
        }
}

kui_id kz_list_id(void)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    id = kui_child_id(id, kui_key("kondensar"));
    id = kui_child_id(id, kui_key("rows"));
    return kui_child_id(id, kui_key("list"));
}

/* ------------------------------------------------------------ status -- */

static void status_line(kui_ui *ui)
{
    char text[sizeof app.status + FILE_NAME_MAX];
    enum kui_color_token color = KUI_C_TEXT_2;
    if (app.status[0] != '\0') {
        strlcpy(text, app.status, sizeof text);
        color = app.status_error ? KUI_C_DANGER : KUI_C_TEXT_2;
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
    kui_stack(ui, KUI_KEY("status"), .width = KUI_GROW, .height = KUI_FIXED(STATUS_H),
              .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
        kui_column(ui, .width = KUI_GROW, .height = KUI_GROW)
            kui_separator(ui);
        kui_row(ui, .width = KUI_GROW, .height = KUI_GROW, .pad = { .left = 12, .right = 12 })
            kui_text(ui, text, KUI_KEY("text"), .width = KUI_GROW, .height = KUI_GROW,
                     .color = KUI_TOKEN(color), .name = "Status");
    }
}

/* ------------------------------------------------------------ sheets -- */

static enum kui_color_token line_color(enum summary_kind kind)
{
    switch (kind) {
    case SUM_REFUSED: return KUI_C_DANGER;
    case SUM_SKIPPED: return KUI_C_WARNING;
    case SUM_EXISTS:  return KUI_C_TEXT;
    default:          return KUI_C_TEXT_2;
    }
}

static const enum kz_format formats[4] = { KZ_FORMAT_ZIP, KZ_FORMAT_TAR, KZ_FORMAT_TAR_GZ,
                                           KZ_FORMAT_GZIP };
static const char *const format_labels[4] = { "zip", "tar", "tar.gz", "gz" };

static void progress_text(char *counts, size_t size, unsigned percent)
{
    const struct job_view *v = &app.view;
    char done[32], total[32];
    format_size(v->progress.done_bytes, done, sizeof done);
    format_size(v->progress.total_bytes, total, sizeof total);
    if (v->cancel)
        strlcpy(counts, "Cancelling: nothing half-written is left behind...", size);
    else if (v->progress.total_bytes > 0)
        snprintf(counts, size, "%u%%  -  %s of %s, %lu of %lu entries", percent, done, total,
                 (unsigned long)v->progress.done_entries,
                 (unsigned long)v->progress.total_entries);
    else
        snprintf(counts, size, "%s  -  %lu entries, %s", phase_text(v->progress.phase),
                 (unsigned long)v->progress.done_entries, done);
}

/* The most lines "Extract?" lists (the summary keeps fewer anyway). */
#define DRY_LINES_MAX 100000u

/* The part of a sheet between its text and its buttons. body_height
 * below must stay what this lays out. */
static void sheet_body(kui_ui *ui)
{
    struct sheet *sh = &app.sheet;
    switch (sh->kind) {
    case SHEET_PROMPT:
        kui_row(ui, KUI_KEY("path"), .width = KUI_GROW, .height = KUI_FIXED(LOOK_FIELD_H),
                .gap = 8) {
            kui_field(ui, sh->field.text, KUI_KEY("field"), .msg = MSG_FIELD,
                      .max_length = FILE_PATH_MAX - 1, .width = KUI_GROW,
                      .height = KUI_FIXED(LOOK_FIELD_H), .name = sh->title);
            if (sh->purpose == FOR_EXTRACT_TO)
                kui_button(ui, "Choose...", KUI_KEY("choose"), .msg = MSG_CHOOSE,
                           .width = KUI_FIXED(button_w(ui, "Choose...")),
                           .height = KUI_FIXED(LOOK_BUTTON_H), .name = "Choose a folder");
        }
        kui_box(ui, .height = KUI_FIXED(18));
        break;
    case SHEET_DRY_RUN:
        if (app.summary.line_count > 0) {
            uint32_t n = app.summary.line_count < DRY_LINES_MAX
                         ? (uint32_t)app.summary.line_count : DRY_LINES_MAX;
            int32_t shown = n < 8 ? (int32_t)n : 8;
            struct kui_range in;
            kui_list(ui, in, KUI_KEY("lines"), .width = KUI_GROW,
                     .height = KUI_FIXED(shown * LINE_H + 8), .count = n,
                     .item_height = LINE_H, .value = (int32_t)sh->line, .msg = MSG_LINES,
                     .background = KUI_TOKEN(KUI_C_EDITOR), .radius = LOOK_RADIUS,
                     .pad = { .top = 4, .bottom = 4 }, .name = "What would happen")
                for (uint32_t i = in.first; i < in.first + in.count && i < n; i++) {
                    const struct summary_line *line = &app.summary.lines[i];
                    kui_item(ui, KUI_KEY_N("line", i), .value = (int32_t)i,
                             .checked = (long)i == sh->line, .pad = { .left = 8, .right = 8 })
                        kui_text(ui, line->text, .width = KUI_GROW, .height = KUI_GROW,
                                 .font = KUI_FONT(KUI_F_CAPTION),
                                 .color = KUI_TOKEN(line_color(line->kind)));
                }
            kui_box(ui, .height = KUI_FIXED(16));
        } else {
            kui_box(ui, .height = KUI_FIXED(6));
        }
        break;
    case SHEET_PROGRESS: {
        const struct job_view *v = &app.view;
        unsigned percent = progress_percent(&v->progress);
        char counts[160];
        progress_text(counts, sizeof counts, percent);
        kui_text(ui, v->current[0] ? v->current : phase_text(v->progress.phase),
                 KUI_KEY("current"), .width = KUI_GROW, .height = KUI_FIXED(20));
        kui_box(ui, .height = KUI_FIXED(10));
        kui_progress(ui, KUI_KEY("bar"), .width = KUI_GROW, .height = KUI_FIXED(8),
                     .value = (int32_t)percent, .min = 0, .max = 100, .name = "Progress");
        kui_box(ui, .height = KUI_FIXED(10));
        kui_text(ui, counts, KUI_KEY("counts"), .width = KUI_GROW, .height = KUI_FIXED(18),
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
        kui_box(ui, .height = KUI_FIXED(18));
        break;
    }
    case SHEET_EXISTS:
        kui_checkbox(ui, "Do the same for every file that is already there", KUI_KEY("all"),
                     .checked = sh->for_all, .msg = MSG_FOR_ALL, .height = KUI_FIXED(24));
        kui_box(ui, .height = KUI_FIXED(16));
        break;
    case SHEET_CREATE: {
        struct create_form *c = &app.create;
        kui_text(ui, "What goes in", .width = KUI_GROW, .height = KUI_FIXED(18),
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
        kui_box(ui, .height = KUI_FIXED(4));
        if (c->count == 0) {
            kui_row(ui, KUI_KEY("none"), .width = KUI_GROW, .height = KUI_FIXED(5 * LINE_H + 8),
                    .background = KUI_TOKEN(KUI_C_EDITOR), .radius = LOOK_RADIUS,
                    .pad = { .left = 10, .top = 6 }, .align_y = KUI_START)
                kui_text(ui, "Nothing yet: type a file or folder below and press Add.",
                         .width = KUI_GROW, .height = KUI_FIXED(LINE_H),
                         .color = KUI_TOKEN(KUI_C_TEXT_3));
        } else {
            struct kui_range in;
            kui_list(ui, in, KUI_KEY("sources"), .width = KUI_GROW,
                     .height = KUI_FIXED(5 * LINE_H + 8), .count = (uint32_t)c->count,
                     .item_height = LINE_H, .value = (int32_t)c->selected, .msg = MSG_SOURCE,
                     .background = KUI_TOKEN(KUI_C_EDITOR), .radius = LOOK_RADIUS,
                     .pad = { .top = 4, .bottom = 4 }, .name = "What goes in")
                for (uint32_t i = in.first; i < in.first + in.count && i < c->count; i++)
                    kui_item(ui, KUI_KEY_N("source", i), .value = (int32_t)i,
                             .checked = (long)i == c->selected, .align_y = KUI_CENTER,
                             .pad = { .left = 8, .right = 4 }, .name = c->sources[i]) {
                        kui_text(ui, c->sources[i], .width = KUI_GROW, .height = KUI_GROW);
                        kui_button(ui, "x", KUI_KEY("remove"), .msg = MSG_REMOVE,
                                   .value = (int32_t)i, .variant = KUI_BUTTON_TOOL,
                                   .width = KUI_FIXED(24), .height = KUI_FIXED(LINE_H),
                                   .name = "Take it out");
                    }
        }
        kui_box(ui, .height = KUI_FIXED(8));
        kui_row(ui, KUI_KEY("adding"), .width = KUI_GROW, .height = KUI_FIXED(LOOK_FIELD_H),
                .gap = 8) {
            kui_field(ui, c->add.text, KUI_KEY("add"), .msg = MSG_ADD_FIELD,
                      .max_length = FILE_PATH_MAX - 1, .width = KUI_GROW,
                      .height = KUI_FIXED(LOOK_FIELD_H), .placeholder = "A file or folder to add",
                      .name = "A file or folder to add");
            kui_button(ui, "Add", KUI_KEY("addbutton"), .msg = MSG_ADD,
                       .width = KUI_FIXED(button_w(ui, "Add")), .height = KUI_FIXED(LOOK_BUTTON_H),
                       .flags = c->add.length == 0 ? KUI_DISABLED : 0);
        }
        kui_box(ui, .height = KUI_FIXED(14));
        kui_text(ui, "The archive", .width = KUI_GROW, .height = KUI_FIXED(18),
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
        kui_box(ui, .height = KUI_FIXED(4));
        kui_field(ui, c->path.text, KUI_KEY("archive"), .msg = MSG_FIELD,
                  .max_length = FILE_PATH_MAX - 1, .width = KUI_GROW,
                  .height = KUI_FIXED(LOOK_FIELD_H), .placeholder = "/home/you/Archive.zip",
                  .name = "The archive");
        kui_box(ui, .height = KUI_FIXED(14));
        kui_row(ui, KUI_KEY("format"), .width = KUI_GROW, .height = KUI_FIXED(LOOK_BUTTON_H),
                .gap = 6, .align_y = KUI_CENTER) {
            kui_text(ui, "Format", .width = KUI_FIXED(64), .height = KUI_GROW,
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
            for (int i = 0; i < 4; i++)
                kui_button(ui, format_labels[i], .key = kui_key_n("f", (uint64_t)i),
                           .msg = MSG_FORMAT, .value = i,
                           .width = KUI_FIXED(button_w(ui, format_labels[i])),
                           .height = KUI_FIXED(LOOK_BUTTON_H),
                           .variant = c->format == formats[i] ? KUI_BUTTON_PRIMARY
                                                               : KUI_BUTTON_NORMAL,
                           .shortcut = KUI_SHORTCUT(KUI_MOD_ALT, (uint32_t)('1' + i)));
        }
        kui_box(ui, .height = KUI_FIXED(12));
        char level[48];
        level_text(c, level, sizeof level);
        kui_row(ui, KUI_KEY("level"), .width = KUI_GROW, .height = KUI_FIXED(28),
                .align_y = KUI_CENTER) {
            kui_text(ui, level, .width = KUI_FIXED(140), .height = KUI_GROW,
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
            kui_slider(ui, KUI_KEY("slider"), .msg = MSG_LEVEL, .value = c->level, .min = 0,
                       .max = 9, .step = 1, .width = KUI_GROW, .height = KUI_FIXED(28),
                       .flags = c->format == KZ_FORMAT_TAR ? KUI_DISABLED : 0,
                       .name = "Compression level");
        }
        kui_box(ui, .height = KUI_FIXED(18));
        break;
    }
    default:
        kui_box(ui, .height = KUI_FIXED(6));
        break;
    }
}

/* The height of a sheet's middle part (points), as sheet_body lays it. */
static int32_t body_height(void)
{
    switch (app.sheet.kind) {
    case SHEET_PROMPT:   return LOOK_FIELD_H + 18;
    case SHEET_DRY_RUN: {
        if (app.summary.line_count == 0)
            return 6;
        int32_t shown = app.summary.line_count < 8 ? (int32_t)app.summary.line_count : 8;
        return shown * LINE_H + 8 + 16;
    }
    case SHEET_PROGRESS: return 20 + 10 + 8 + 10 + 18 + 18;
    case SHEET_EXISTS:   return 24 + 16;
    case SHEET_CREATE:   return 18 + 4 + 5 * LINE_H + 8 + 8 + LOOK_FIELD_H + 14 + 18 + 4 +
                                LOOK_FIELD_H + 14 + LOOK_BUTTON_H + 12 + 28 + 18;
    default:             return 6;
    }
}

static void sheet(kui_ui *ui, int32_t width, int32_t height)
{
    struct sheet *sh = &app.sheet;
    if (sh->kind == SHEET_NONE)
        return;
    int32_t w = sh->kind == SHEET_CREATE ? CREATE_W : SHEET_W;
    if (w > width - 24)
        w = width - 24;
    int32_t inner = w - 2 * SHEET_PAD;
    const struct gfx_font *body = kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100);
    int32_t text_h = 0;
    if (sh->text[0] != '\0' && inner > 0) {
        text_h = gfx_text_wrapped_height(body, sh->text, inner);
        int32_t most = sh->kind == SHEET_DRY_RUN ? 120 : 260;
        if (text_h > most)
            text_h = most;
    }
    /* The text where the sheets always had it: 18 (pad), the title's line
     * in look's medium font, 12. The dialog's own title line is the
     * theme's subtitle font: the difference goes above the content. Then
     * the text and 14, the body, the buttons and 22 under them. */
    int32_t old_title = look_font(LOOK_FONT_MEDIUM)->line_height;
    int32_t kui_title = kui_theme_font(kui_get_theme(ui), KUI_F_SUBTITLE, 100)->line_height;
    int32_t above = old_title > kui_title ? old_title - kui_title : 0;
    int32_t h = 18 + old_title + 12 + (text_h > 0 ? text_h + 14 : 0) + body_height() +
                LOOK_BUTTON_H + SHEET_PAD;
    if (h > height - 24)
        h = height - 24;
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("sheet", sh->generation), .msg = MSG_SHEET,
                              .width = KUI_FIXED(w), .height = KUI_FIXED(h),
                              .pad = { .left = SHEET_PAD, .top = 18, .right = SHEET_PAD,
                                       .bottom = SHEET_PAD }),
                    sh->title);
    kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = { .top = (uint16_t)above }) {
        if (text_h > 0) {
            kui_text(ui, sh->text, KUI_KEY("text"), .width = KUI_GROW,
                     .height = KUI_FIXED(text_h), .flags = KUI_WRAP,
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
            kui_box(ui, .height = KUI_FIXED(14));
        }
        sheet_body(ui);
        kui_box(ui, .height = KUI_GROW);
        kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(LOOK_BUTTON_H),
                .gap = 8, .align_x = KUI_END) {
            for (int i = 0; i < sh->button_count; i++) {
                int32_t bw = button_w(ui, sh->buttons[i]);
                if (bw < 88)
                    bw = 88;
                uint8_t style = i == sh->default_button
                    ? (sh->danger ? KUI_BUTTON_DANGER : KUI_BUTTON_PRIMARY) : KUI_BUTTON_NORMAL;
                kui_button(ui, sh->buttons[i], .key = kui_key_n("button", (uint64_t)i),
                           .msg = MSG_BUTTON, .value = i, .variant = style,
                           .width = KUI_FIXED(bw), .height = KUI_FIXED(LOOK_BUTTON_H),
                           .flags = (sh->button_off[i] ? KUI_DISABLED : 0) |
                                    (sh->button_person[i] ? KUI_PERSON_ONLY : 0));
            }
        }
    }
    kui_close(ui);
}

/* ------------------------------------------------------------ the view -- */

void kz_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    int32_t w, h;
    kui_frame_points(ui, &w, &h);
    kui_command(ui, KUI_KEY("quit"), .name = "Quit", .msg = MSG_CLOSE,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'q'));
    kui_command(ui, KUI_KEY("close"), .name = "Close the window", .msg = MSG_CLOSE,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'w'));
    column_widths(ui);
    bool show_date = w >= 640 + (number_w - NUMBER_W) * 2 + (date_w - DATE_W);
    kui_column(ui, KUI_KEY("kondensar"), .width = KUI_FIXED(w), .height = KUI_FIXED(h),
               .background = KUI_TOKEN(KUI_C_WINDOW)) {
        tool_bar(ui);
        header(ui, show_date);
        if (app.archive == NULL)
            empty_list(ui, h - TOOLBAR_H - HEADER_H - STATUS_H);
        else
            tree_list(ui, show_date);
        status_line(ui);
    }
    sheet(ui, w, h);
}
