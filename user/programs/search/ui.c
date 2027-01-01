/*
 * ui.c - Search's main window on kui (TK7): the view of `app` (app.h),
 * described again after every message (main.c is the update). The
 * settings window's view is options.c's.
 *
 *   +-----------------------------------------------------------+
 *   | [ search box ......................................... ]  |
 *   | Name        |  Path             |  Size  |  Date modified  |
 *   | [i] notes.txt  /home/alice        2 KB    2026-12-01 ..   |
 *   | ...                                                       |
 *   | 1,234 objects       Indexed 2 hours ago - 98,765, 2.3 MB [*]|
 *   +-----------------------------------------------------------+
 *
 * The results are a kui list of fixed-height rows: only the rows in sight
 * are described. A row's name is a custom painter (the file or folder
 * icon, the name, and the part the search matched behind a band of the
 * accent); the other cells are text. The column headers sort, and the
 * splitters between them size the column before (a double-click fits
 * it). The rows' cells have the splitters' 8-point gap, so they line up.
 *
 * The view reads the index (app.cur), which may be the worker's while
 * it walks: main.c holds its lock for the whole view. Painters run later,
 * outside the lock, so each row's name is copied for its painter here.
 */
#include "app.h"

#define TOP_PAD      8
#define FIELD_H      30
#define HEADER_H     26
#define STATUS_H     26
#define SPLIT_W      8              /* a splitter's width: the cells' gap     */
#define BAR_ROOM     12             /* the list's scroll bar, right            */
#define ROWS_SHOWN   256            /* rows a frame can show (painter slots)   */

static kui_id page_id(void)
{
    return kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("search"));
}

kui_id ui_field_id(void)
{
    return kui_child_id(kui_child_id(page_id(), kui_key("top")), kui_key("query"));
}

kui_id ui_list_id(void)
{
    return kui_child_id(page_id(), kui_key("results"));
}

const char *const menu_labels[MENU_COUNT] = {
    "Open", "Open folder", "Copy full path", "Copy name", "Properties",
};
static const char *const menu_keys[MENU_COUNT] = {
    "Enter", "Ctrl+Enter", "Ctrl+Shift+C", NULL, NULL,
};

/* ------------------------------------------------------- the name cell -- */

struct name_cell {
    char   name[256];               /* the name (cut at a character)       */
    size_t hs, hl;                  /* the matched part, if hl > 0         */
    bool   dir;
};
static struct name_cell cells[ROWS_SHOWN];
static uint32_t cell_index[ROWS_SHOWN];
static struct kui_painter cell_painters[ROWS_SHOWN];

static void paint_name(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale)
{
    const struct name_cell *c = &cells[*(const uint32_t *)user];
    struct gfx_surface *icon = c->dir ? &app.icon_folder : &app.icon_file;
    int32_t size = kui_scaled(ICON_SIZE, scale);
    int32_t gap = kui_scaled(6, scale);
    /* the 16-pixel icon, centred in its scaled square */
    if (icon->pixels != NULL)
        gfx_blend(s, r.x + (size - ICON_SIZE) / 2, r.y + (r.h - ICON_SIZE) / 2, icon,
                  gfx_surface_rect(icon), 255);
    const struct gfx_font *font = kui_theme_font(theme, KUI_F_BODY, scale);
    int32_t nx = r.x + size + gap, nw = r.x + r.w - nx;
    if (nw <= 0 || font == NULL)
        return;
    if (c->hl > 0) {
        /* the matched part behind a band of the accent */
        int32_t a = gfx_text_width_n(font, c->name, c->hs);
        int32_t b = gfx_text_width_n(font, c->name + c->hs, c->hl);
        if (a < nw) {
            int32_t bw = a + b > nw ? nw - a : b;
            int32_t inset = kui_scaled(3, scale);
            uint32_t accent = kui_theme_color(theme, KUI_C_ACCENT);
            gfx_fill_rect(s, gfx_rect_make(nx + a, r.y + inset, bw, r.h - 2 * inset),
                          (accent & 0x00FFFFFFu) | 0x70000000u);
        }
    }
    int32_t ty = r.y + (r.h - font->line_height) / 2;
    gfx_draw_text_fit(s, font, nx, ty, c->name, nw, kui_theme_color(theme, KUI_C_TEXT));
}

/* FNV-1a over what the painter shows: it is redrawn when this changes. */
static uint64_t cell_version(const struct name_cell *c)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (const char *p = c->name; *p != '\0'; p++)
        h = (h ^ (uint8_t)*p) * 0x100000001B3ull;
    h = (h ^ c->hs) * 0x100000001B3ull;
    h = (h ^ c->hl) * 0x100000001B3ull;
    return (h ^ (c->dir ? 1u : 2u)) * 0x100000001B3ull;
}

/* --------------------------------------------------------- the parts -- */

static void top(kui_ui *ui)
{
    kui_column(ui, KUI_KEY("top"), .width = KUI_GROW,
               .pad = { .left = 10, .top = TOP_PAD, .right = 10, .bottom = TOP_PAD - 1 }) {
        kui_field(ui, app.text, KUI_KEY("query"), .variant = KUI_FIELD_SEARCH,
                  .width = KUI_GROW, .height = KUI_FIXED(FIELD_H), .msg = MSG_QUERY,
                  .max_length = QUERY_MAX - 1, .name = "Search",
                  .flags = KUI_PERSON_ONLY,     /* the person's query (audit 17 review M-2) */
                  .placeholder = "Search files and folders  (words, !not, a|b, *.txt, ext:png, path:)");
    }
    /* the list's width, for the columns (an invisible line) */
    static const struct kui_painter none = { 0 };
    kui_custom(ui, KUI_KEY("measure"), .width = KUI_GROW, .height = KUI_FIXED(1),
               .painter = &none, .msg = MSG_WIDTH, .flags = KUI_TELL_SIZE);
}

static void headers(kui_ui *ui)
{
    static const char *const titles[COL_COUNT] = { "Name", "Path", "Size", "Date modified" };
    const int32_t *w = app.prefs.widths;
    kui_row(ui, KUI_KEY("header"), .width = KUI_GROW, .height = KUI_FIXED(HEADER_H),
            .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
        for (int c = 0; c < COL_COUNT; c++) {
            bool sorted = app.prefs.sort == (enum column)c;
            kui_header(ui, titles[c], KUI_KEY_N("col", (uint64_t)c),
                       .width = KUI_FIXED(w[c]), .height = KUI_GROW, .checked = sorted,
                       .variant = sorted && app.prefs.descending ? 1 : 0,
                       .msg = MSG_SORT_0 + (uint32_t)c,
                       .text_align = c == COL_SIZE ? KUI_END : KUI_START);
            if (c + 1 < COL_COUNT)
                kui_splitter(ui, KUI_KEY_N("edge", (uint64_t)c), .width = KUI_FIXED(SPLIT_W),
                             .value = w[c], .min = column_min(c), .max = 4000,
                             .msg = MSG_EDGE_0 + (uint32_t)c,
                             .name = "Column width");
        }
        kui_box(ui, .width = KUI_GROW);
    }
    kui_separator(ui);
}

static void row(kui_ui *ui, uint32_t i, uint32_t slot)
{
    const struct index *ix = app.cur;
    uint32_t e = app.st.results[i];
    const struct entry *en = &ix->entries[e];
    const char *name = index_name(ix, e);

    struct name_cell *c = &cells[slot];
    size_t n = strlen(name);
    if (n >= sizeof c->name) {
        n = sizeof c->name - 1;
        while (n > 0 && ((unsigned char)name[n] & 0xC0) == 0x80)
            n--;
    }
    memcpy(c->name, name, n);
    c->name[n] = '\0';
    c->dir = entry_is_dir(en);
    c->hs = c->hl = 0;
    size_t hs, hl;
    if ((long)i != app.selected && query_highlight(&app.st.query, name, &hs, &hl) && hs < n) {
        c->hs = hs;
        c->hl = hs + hl <= n ? hl : n - hs;
    }
    cell_index[slot] = slot;
    cell_painters[slot] = (struct kui_painter){ .paint = paint_name, .user = &cell_index[slot],
                                                .version = cell_version(c) };

    char folder[SEARCH_PATH_MAX], size[32], date[32];
    if (!index_folder(ix, e, folder, sizeof folder))
        folder[0] = '\0';
    size[0] = '\0';
    if (!c->dir)
        search_format_size(en->size, size, sizeof size);
    search_format_date(en->modified, date, sizeof date);

    const int32_t *w = app.prefs.widths;
    kui_item(ui, .value = (int32_t)i, KUI_KEY_N("row", i), .checked = (long)i == app.selected,
             .gap = SPLIT_W, .align_y = KUI_CENTER, .name = c->name) {
        kui_custom(ui, KUI_KEY("name"), .width = KUI_FIXED(w[COL_NAME]), .height = KUI_GROW,
                   .pad = { .left = 6 }, .painter = &cell_painters[slot]);
        kui_text(ui, folder, KUI_KEY("path"), .width = KUI_FIXED(w[COL_PATH]),
                 .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_text(ui, size, KUI_KEY("size"), .width = KUI_FIXED(w[COL_SIZE]),
                 .text_align = KUI_END, .pad = { .right = 8 }, .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_text(ui, date, KUI_KEY("date"), .width = KUI_FIXED(w[COL_DATE]),
                 .color = KUI_TOKEN(KUI_C_TEXT_2));
    }
}

static void results(kui_ui *ui)
{
    size_t count = result_count();
    if (count == 0) {
        enum worker_phase now = app.viewing ? WORKER_WALKING : worker_phase();
        const char *msg = now == WORKER_LOADING ? "Loading the index..."
                        : now == WORKER_FINISHING ? "Putting the index in order..."
                        : !app.have && now != WORKER_IDLE ? "Looking..."
                        : "Nothing found";
        kui_column(ui, KUI_KEY("empty"), .width = KUI_GROW, .height = KUI_GROW,
                   .pad = { .top = 20 }, .background = KUI_TOKEN(KUI_C_EDITOR)) {
            kui_text(ui, msg, KUI_KEY("line"), .width = KUI_GROW, .height = KUI_FIXED(24),
                     .text_align = KUI_CENTER, .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
        return;
    }
    uint32_t total = count > UINT32_MAX - 1 ? UINT32_MAX - 1 : (uint32_t)count;
    struct kui_range in;
    kui_list(ui, in, KUI_KEY("results"), .width = KUI_GROW, .height = KUI_GROW, .count = total,
             .item_height = ROW_H, .value = (int32_t)app.selected, .msg = MSG_PICK,
             .background = KUI_TOKEN(KUI_C_EDITOR), .name = "Results",
             .flags = KUI_PERSON_ONLY)      /* opening runs programs (audit 17) */
        for (uint32_t i = in.first; i < in.first + in.count && i < total; i++)
            if (i - in.first < ROWS_SHOWN)
                row(ui, i, i - in.first);
}

static void status_bar(kui_ui *ui)
{
    char left[128], right[SEARCH_PATH_MAX + 160];
    status_left(left, sizeof left);
    status_right(right, sizeof right);
    kui_separator(ui);
    kui_row(ui, KUI_KEY("status"), .width = KUI_GROW, .height = KUI_FIXED(STATUS_H - 1),
            .pad = { .left = 10, .right = 6 }, .gap = 16, .align_y = KUI_CENTER,
            .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
        kui_text(ui, left, KUI_KEY("left"), .font = KUI_FONT(KUI_F_CAPTION),
                 .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_text(ui, right, KUI_KEY("right"), .width = KUI_GROW, .text_align = KUI_END,
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
        kui_button(ui, "", KUI_KEY("gear"), .variant = KUI_BUTTON_ICON,
                   .image = app.icon_gear.pixels != NULL ? &app.icon_gear : NULL,
                   .width = KUI_FIXED(26), .height = KUI_FIXED(STATUS_H - 4),
                   .msg = MSG_GEAR, .name = "Settings", .tooltip = "Settings (Ctrl+,)");
    }
}

static void menu(kui_ui *ui)
{
    if (!app.menu_open)
        return;
    kui_menu(ui, .key = kui_key_n("menu", app.menu_generation), .msg = MSG_MENU,
             .placement = KUI_PLACE_AT, .at_x = app.menu_x, .at_y = app.menu_y,
             .width = KUI_FIXED(280), .name = "Search", .flags = KUI_PERSON_ONLY) {
        for (int i = 0; i < MENU_COUNT; i++)
            kui_menu_item(ui, menu_labels[i], KUI_KEY_N("item", (uint64_t)i),
                          .msg = MSG_COMMAND, .value = i, .detail = menu_keys[i]);
    }
}

void search_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    kui_column(ui, KUI_KEY("search"), .width = KUI_GROW, .height = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_WINDOW)) {
        top(ui);
        headers(ui);
        results(ui);
        status_bar(ui);
    }
    menu(ui);
}
