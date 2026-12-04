/*
 * view.c - how the explorer's window is laid out and drawn.
 *
 *   +--------------------------------------------------------------+
 *   | (<)(>) [^]  [ /disk/photos                               ]   |  nav bar
 *   | Open  New folder  Cut  Copy  Paste  Rename  Delete  Refresh  |  commands
 *   +-------------+------------------------------------------------+
 *   | Computer    | Name            Date modified   Type     Size |#|
 *   | bin         | [] holidays     2026-11-02 ...  File folder   |#|
 *   | disk        | [] beach.bmp    2026-11-02 ...  BMP image ... | |
 *   |  60 MB free | ...                                           | |
 *   +-------------+------------------------------------------------+
 *   | 12 items   3 selected, 1.4 MB                  60.2 MB free  |  status
 *   +--------------------------------------------------------------+
 *
 * THE LAYOUT is computed from the window's size every time it is needed
 * (layout_compute is a handful of additions): there is no stored layout
 * to get out of date after a resize.
 *
 * DRAWING ONLY WHAT CHANGED
 * Changes are recorded as dirty regions (nav bar, places, list, status
 * bar) or, for the list, single rows: moving the selection with an
 * arrow key dirties two rows, not the whole list. view_flush() repaints
 * just those, and presents just their rectangles. Repainting the list
 * costs only the rows on screen - a few dozen - whether the folder holds
 * ten entries or ten thousand: nothing here walks the whole listing.
 */
#include "files.h"

#define PLACES_TOP   8      /* space above the first place  */
#define MAX_DIRTY_ROWS 16

static unsigned dirty;
static long dirty_rows[MAX_DIRTY_ROWS];
static int dirty_row_count;

/* ------------------------------------------------------------ layout -- */

const char *command_label(enum command c)
{
    static const char *const labels[CMD_COUNT] = {
        "Open", "New folder", "Cut", "Copy", "Paste", "Rename", "Delete", "Refresh",
        "Properties",
    };
    return c < CMD_COUNT ? labels[c] : "";
}

void layout_compute(struct layout *l, int32_t width, int32_t height)
{
    memset(l, 0, sizeof *l);
    int32_t w = width, h = height;
    l->nav = gfx_rect_make(0, 0, w, NAV_H);
    l->back = gfx_rect_make(6, 6, 28, 28);
    l->forward = gfx_rect_make(36, 6, 28, 28);
    l->up = gfx_rect_make(70, 8, 24, 24);
    int32_t right = w - 8;
    if (wm_standalone()) {
        /* Full screen there is no title bar: our own close button. */
        l->close = gfx_rect_make(w - 32, 8, 24, 24);
        right = l->close.x - 6;
    }
    l->address = gfx_rect_make(102, 8, right - 102, 24);

    l->commands = gfx_rect_make(0, NAV_H, w, COMMAND_H);
    int32_t x = 6;
    for (int c = 0; c < CMD_COUNT; c++) {
        int32_t bw = gfx_text_width(fonts.normal, command_label((enum command)c)) + 20;
        if (x + bw > w - 6)
            break;                      /* doesn't fit: left out (empty) */
        l->command[c] = gfx_rect_make(x, NAV_H + 3, bw, COMMAND_H - 6);
        x += bw + 2;
    }

    int32_t top = NAV_H + COMMAND_H;
    int32_t body_h = h - top - STATUS_H;
    if (body_h < 0)
        body_h = 0;
    int32_t list_x = 0;
    if (w >= 560) {
        l->places = gfx_rect_make(0, top, PLACES_W, body_h);
        list_x = PLACES_W + 1;
    }
    l->list = gfx_rect_make(list_x, top, w - list_x, body_h);
    l->header = gfx_rect_make(list_x, top, l->list.w - SCROLLBAR_W, HEADER_H);
    l->rows = gfx_rect_make(list_x, top + HEADER_H, l->list.w - SCROLLBAR_W, body_h - HEADER_H);
    l->scrollbar = gfx_rect_make(list_x + l->list.w - SCROLLBAR_W, top + HEADER_H, SCROLLBAR_W,
                                 body_h - HEADER_H);
    l->status = gfx_rect_make(0, h - STATUS_H, w, STATUS_H);

    /* Columns: the fixed ones are dropped, right to left in importance,
     * when the list is too narrow; the name takes what is left. */
    int32_t fixed[COL_COUNT] = { 0, 128, 112, 84 };
    int32_t avail = l->header.w;
    if (avail - fixed[COL_DATE] - fixed[COL_TYPE] - fixed[COL_SIZE] < 160)
        fixed[COL_DATE] = 0;
    if (avail - fixed[COL_TYPE] - fixed[COL_SIZE] < 160)
        fixed[COL_TYPE] = 0;
    if (avail - fixed[COL_SIZE] < 120)
        fixed[COL_SIZE] = 0;
    l->col_w[COL_NAME] = avail - fixed[COL_DATE] - fixed[COL_TYPE] - fixed[COL_SIZE];
    x = list_x;
    for (int c = 0; c < COL_COUNT; c++) {
        if (c != COL_NAME)
            l->col_w[c] = fixed[c];
        l->col_x[c] = x;
        x += l->col_w[c];
    }
}

static void current_layout(struct layout *l)
{
    if (ui.window == NULL) {            /* stepped aside for a program */
        layout_compute(l, 0, 0);
        return;
    }
    struct gfx_surface *s = wm_window_surface(ui.window);
    layout_compute(l, s->width, s->height);
}

long visible_rows(const struct layout *l)
{
    long n = l->rows.h / ROW_H;
    return n > 0 ? n : 1;
}

/* The scrollbar's thumb: as tall as the visible share of the list (at
 * least 20 pixels, so it can be grabbed), placed by the scroll position. */
struct gfx_rect scroll_thumb(const struct layout *l)
{
    struct gfx_rect track = l->scrollbar;
    long count = (long)ui.list.count, shown = visible_rows(l);
    if (count <= shown || track.h <= 0)
        return gfx_rect_make(track.x, track.y, 0, 0);
    int32_t h = (int32_t)((int64_t)track.h * shown / count);
    if (h < 20)
        h = 20;
    if (h > track.h)
        h = track.h;
    long max_top = count - shown;
    int32_t y = track.y + (int32_t)((int64_t)(track.h - h) * ui.top / max_top);
    return gfx_rect_make(track.x + 2, y, track.w - 4, h);
}

/* ---------------------------------------------------- scrolling help -- */

void list_scroll_to(long top)
{
    struct layout l;
    current_layout(&l);
    long max_top = (long)ui.list.count - visible_rows(&l);
    if (top > max_top)
        top = max_top;
    if (top < 0)
        top = 0;
    if (top != ui.top) {
        ui.top = top;
        invalidate(DIRTY_LIST);
    }
}

void list_ensure_visible(long index)
{
    if (index < 0)
        return;
    struct layout l;
    current_layout(&l);
    long shown = visible_rows(&l);
    if (index < ui.top)
        list_scroll_to(index);
    else if (index >= ui.top + shown)
        list_scroll_to(index - shown + 1);
}

/* ------------------------------------------------------- hit testing -- */

struct hit hit_test(int32_t x, int32_t y)
{
    struct layout l;
    current_layout(&l);
    struct hit h = { HIT_NONE, 0 };
    if (gfx_rect_contains(l.back, x, y))
        h.kind = HIT_BACK;
    else if (gfx_rect_contains(l.forward, x, y))
        h.kind = HIT_FORWARD;
    else if (gfx_rect_contains(l.up, x, y))
        h.kind = HIT_UP;
    else if (gfx_rect_contains(l.address, x, y))
        h.kind = HIT_ADDRESS;
    else if (!gfx_rect_empty(l.close) && gfx_rect_contains(l.close, x, y))
        h.kind = HIT_CLOSE;
    else if (gfx_rect_contains(l.commands, x, y)) {
        for (int c = 0; c < CMD_COUNT; c++)
            if (gfx_rect_contains(l.command[c], x, y)) {
                h.kind = HIT_COMMAND;
                h.index = c;
            }
    } else if (gfx_rect_contains(l.places, x, y)) {
        int i = (y - l.places.y - PLACES_TOP) / PLACE_ROW_H;
        if (y >= l.places.y + PLACES_TOP && i < ui.place_count) {
            h.kind = HIT_PLACE;
            h.index = i;
        }
    } else if (gfx_rect_contains(l.header, x, y)) {
        for (int c = 0; c < COL_COUNT; c++)
            if (l.col_w[c] > 0 && x >= l.col_x[c] && x < l.col_x[c] + l.col_w[c]) {
                h.kind = HIT_HEADER;
                h.index = c;
            }
    } else if (gfx_rect_contains(l.scrollbar, x, y)) {
        struct gfx_rect thumb = scroll_thumb(&l);
        if (gfx_rect_empty(thumb))
            h.kind = HIT_NONE;
        else if (y >= thumb.y && y < thumb.y + thumb.h)
            h.kind = HIT_SCROLL_THUMB;
        else {
            h.kind = HIT_SCROLL_TRACK;
            h.index = y < thumb.y ? -1 : 1;
        }
    } else if (gfx_rect_contains(l.rows, x, y)) {
        long row = ui.top + (y - l.rows.y) / ROW_H;
        if (row < (long)ui.list.count) {
            h.kind = HIT_ROW;
            h.index = (int)row;
        } else {
            h.kind = HIT_LIST_EMPTY;
        }
    }
    return h;
}

static bool hovering(enum hit_kind kind, int index)
{
    return ui.hover.kind == kind && ui.hover.index == index;
}

static bool pressing(enum hit_kind kind, int index)
{
    return ui.pressed.kind == kind && ui.pressed.index == index && hovering(kind, index);
}

/* ----------------------------------------------------------- drawing -- */

static void draw_nav(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_gradient(s, l->nav, gfx_rgb(0xF5, 0xF9, 0xFD), gfx_rgb(0xDB, 0xE6, 0xF4),
                      GFX_VERTICAL);
    draw_round_nav_button(s, l->back, -1, history_can(-1), hovering(HIT_BACK, 0),
                          pressing(HIT_BACK, 0));
    draw_round_nav_button(s, l->forward, 1, history_can(1), hovering(HIT_FORWARD, 0),
                          pressing(HIT_FORWARD, 0));
    bool can_up = !path_is_root(ui.list.path);
    draw_flat_button(s, l->up, can_up && hovering(HIT_UP, 0), can_up && pressing(HIT_UP, 0));
    draw_arrow(s, l->up, 0, -1, can_up ? gfx_rgb(0x2D, 0x4E, 0x78) : COLOR_DISABLED);

    /* The address: the text field, with the folder's icon in front when
     * it isn't being edited. */
    field_draw(s, l->address, &ui.address, ui.address_focused);
    if (!gfx_rect_empty(l->close)) {
        draw_flat_button(s, l->close, hovering(HIT_CLOSE, 0), pressing(HIT_CLOSE, 0));
        float cx = (float)l->close.x + 12.0f, cy = (float)l->close.y + 12.0f;
        uint32_t c = gfx_rgb(0x40, 0x48, 0x58);
        gfx_draw_line_smooth(s, cx - 4.5f, cy - 4.5f, cx + 4.5f, cy + 4.5f, 1.6f, c);
        gfx_draw_line_smooth(s, cx - 4.5f, cy + 4.5f, cx + 4.5f, cy - 4.5f, 1.6f, c);
    }

    /* The command bar. */
    gfx_fill_gradient(s, l->commands, gfx_rgb(0xF4, 0xF8, 0xFD), gfx_rgb(0xDD, 0xE8, 0xF5),
                      GFX_VERTICAL);
    gfx_draw_hline(s, 0, l->commands.y, l->commands.w, gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_hline(s, 0, l->commands.y + l->commands.h - 1, l->commands.w,
                   gfx_rgb(0xA0, 0xAF, 0xC3));
    for (int c = 0; c < CMD_COUNT; c++) {
        if (gfx_rect_empty(l->command[c]))
            continue;
        bool enabled = command_enabled((enum command)c);
        draw_flat_button(s, l->command[c], enabled && hovering(HIT_COMMAND, c),
                         enabled && pressing(HIT_COMMAND, c));
        gfx_draw_text_in(s, fonts.normal, l->command[c], command_label((enum command)c),
                         GFX_ALIGN_CENTER, enabled ? COLOR_LINK : COLOR_DISABLED);
    }
}

/* Which place holds the current folder: the longest matching path. */
static int current_place(void)
{
    int best = -1;
    size_t best_length = 0;
    for (int i = 0; i < ui.place_count; i++) {
        size_t n = strlen(ui.places[i].path);
        if (path_is_within(ui.list.path, ui.places[i].path) && (best < 0 || n > best_length)) {
            best = i;
            best_length = n;
        }
    }
    return best;
}

static void draw_places(struct gfx_surface *s, const struct layout *l)
{
    if (gfx_rect_empty(l->places))
        return;
    struct gfx_rect r = l->places;
    gfx_fill_rect(s, r, gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_vline(s, r.x + r.w, r.y, r.h, gfx_rgb(0xD6, 0xE0, 0xEB));
    int here = current_place();
    for (int i = 0; i < ui.place_count; i++) {
        struct gfx_rect row = gfx_rect_make(r.x + 4, r.y + PLACES_TOP + i * PLACE_ROW_H,
                                            r.w - 8, PLACE_ROW_H - 2);
        if (row.y >= r.y + r.h)
            break;
        if (i == here)
            draw_highlight(s, row, true, true);
        else if (hovering(HIT_PLACE, i))
            draw_highlight(s, row, false, false);
        const struct gfx_surface *ic = icon(path_is_root(ui.places[i].path) ? ICON_FOLDER
                                                                            : ICON_DISK);
        gfx_blend(s, row.x + 6, row.y + (row.h - ICON_SIZE) / 2, ic, gfx_surface_rect(ic), 255);
        int32_t tx = row.x + 6 + ICON_SIZE + 8;
        int32_t tw = row.x + row.w - tx - 4;
        gfx_draw_text_fit(s, fonts.normal, tx, row.y + 3, ui.places[i].label, tw, COLOR_TEXT);
        gfx_draw_text_fit(s, fonts.small, tx, row.y + 3 + fonts.normal->line_height,
                          ui.places[i].detail, tw, COLOR_GREY_TEXT);
    }
}

/* One row of the details view, `index` in the listing. */
static void draw_row(struct gfx_surface *s, const struct layout *l, long index)
{
    long position = index - ui.top;
    struct gfx_rect row = gfx_rect_make(l->rows.x, l->rows.y + (int32_t)position * ROW_H,
                                        l->rows.w, ROW_H);
    if (position < 0 || row.y >= l->rows.y + l->rows.h)
        return;
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, gfx_rect_intersect(row, l->rows)));
    gfx_fill_rect(s, row, gfx_rgb(0xFF, 0xFF, 0xFF));
    if (index < 0 || index >= (long)ui.list.count) {
        s->clip = saved;
        return;
    }
    const struct item *it = &ui.list.items[index];
    struct gfx_rect band = gfx_rect_make(row.x + 2, row.y, row.w - 4, row.h - 1);
    bool list_has_keyboard = !ui.address_focused && !dialog_open();
    if (it->selected)
        draw_highlight(s, band, true, list_has_keyboard);
    else if (hovering(HIT_ROW, (int)index))
        draw_highlight(s, band, false, false);
    else if (index == ui.focus && list_has_keyboard)
        gfx_draw_round_rect(s, band, 3, 1, gfx_rgb(0xB8, 0xD6, 0xFB));

    const char *name = item_name(&ui.list, it);
    bool hidden = (it->attributes & FILE_ATTR_HIDDEN) != 0;
    uint32_t text = hidden ? COLOR_GREY_TEXT : COLOR_TEXT;
    int32_t ty = row.y + (ROW_H - fonts.normal->line_height) / 2;
    const struct gfx_surface *ic = icon(icon_for_kind((enum item_kind)it->kind));
    gfx_blend(s, l->col_x[COL_NAME] + 8, row.y + (ROW_H - ICON_SIZE) / 2, ic,
              gfx_surface_rect(ic), hidden ? 140 : 255);
    gfx_draw_text_fit(s, fonts.normal, l->col_x[COL_NAME] + 8 + ICON_SIZE + 6, ty, name,
                      l->col_w[COL_NAME] - ICON_SIZE - 22, text);
    char buffer[48];
    if (l->col_w[COL_DATE] > 0) {
        format_date(it->modified, buffer, sizeof buffer);
        gfx_draw_text_fit(s, fonts.normal, l->col_x[COL_DATE] + 6, ty, buffer,
                          l->col_w[COL_DATE] - 12, COLOR_GREY_TEXT);
    }
    if (l->col_w[COL_TYPE] > 0) {
        item_type_text(&ui.list, it, buffer, sizeof buffer);
        gfx_draw_text_fit(s, fonts.normal, l->col_x[COL_TYPE] + 6, ty, buffer,
                          l->col_w[COL_TYPE] - 12, COLOR_GREY_TEXT);
    }
    if (l->col_w[COL_SIZE] > 0 && it->kind != KIND_FOLDER) {
        format_size(it->size, buffer, sizeof buffer);
        gfx_draw_text_in(s, fonts.normal,
                         gfx_rect_make(l->col_x[COL_SIZE], row.y, l->col_w[COL_SIZE] - 10, ROW_H),
                         buffer, GFX_ALIGN_RIGHT, COLOR_GREY_TEXT);
    }
    s->clip = saved;
}

static void draw_header(struct gfx_surface *s, const struct layout *l)
{
    static const char *const titles[COL_COUNT] = { "Name", "Date modified", "Type", "Size" };
    static const enum sort_key keys[COL_COUNT] = { SORT_NAME, SORT_DATE, SORT_TYPE, SORT_SIZE };
    struct gfx_rect h = gfx_rect_make(l->list.x, l->list.y, l->list.w, HEADER_H);
    gfx_fill_gradient(s, h, gfx_rgb(0xFF, 0xFF, 0xFF), gfx_rgb(0xF3, 0xF5, 0xF8), GFX_VERTICAL);
    gfx_draw_hline(s, h.x, h.y + h.h - 1, h.w, gfx_rgb(0xD5, 0xD5, 0xD5));
    for (int c = 0; c < COL_COUNT; c++) {
        if (l->col_w[c] <= 0)
            continue;
        struct gfx_rect cell = gfx_rect_make(l->col_x[c], h.y, l->col_w[c], h.h - 1);
        if (hovering(HIT_HEADER, c))
            gfx_fill_gradient(s, cell, gfx_rgb(0xE3, 0xF0, 0xFC), gfx_rgb(0xD0, 0xE6, 0xFA),
                              GFX_VERTICAL);
        gfx_draw_vline(s, cell.x + cell.w - 1, cell.y + 3, cell.h - 6, gfx_rgb(0xE2, 0xE2, 0xE2));
        struct gfx_rect text = gfx_rect_make(cell.x + 8, cell.y, cell.w - 16, cell.h);
        gfx_draw_text_in(s, fonts.normal, text, titles[c],
                         c == COL_SIZE ? GFX_ALIGN_RIGHT : GFX_ALIGN_LEFT,
                         gfx_rgb(0x4C, 0x60, 0x7A));
        if (ui.sort == keys[c]) {
            /* The little sort arrow, centred on top like Windows 7. */
            float cx = (float)cell.x + (float)cell.w / 2.0f, y = (float)cell.y + 3.0f;
            float d = ui.descending ? 1.0f : -1.0f;
            uint32_t color = gfx_rgb(0x6F, 0x84, 0xA0);
            gfx_draw_line_smooth(s, cx - 3.5f, y + 2.0f - d * 1.5f, cx, y + 2.0f + d * 1.5f,
                                 1.2f, color);
            gfx_draw_line_smooth(s, cx, y + 2.0f + d * 1.5f, cx + 3.5f, y + 2.0f - d * 1.5f,
                                 1.2f, color);
        }
    }
}

static void draw_scrollbar(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect track = l->scrollbar;
    /* The corner next to the header belongs to the bar's column. */
    gfx_fill_rect(s, gfx_rect_make(track.x, l->list.y, track.w, HEADER_H),
                  gfx_rgb(0xF3, 0xF5, 0xF8));
    gfx_fill_rect(s, track, gfx_rgb(0xF0, 0xF0, 0xF0));
    gfx_draw_vline(s, track.x, track.y, track.h, gfx_rgb(0xE6, 0xE6, 0xE6));
    struct gfx_rect thumb = scroll_thumb(l);
    if (gfx_rect_empty(thumb))
        return;
    bool active = ui.dragging_thumb || hovering(HIT_SCROLL_THUMB, 0);
    fill_round_gradient(s, thumb, 3, active ? gfx_rgb(0xD9, 0xEB, 0xFA) : gfx_rgb(0xEC, 0xEC, 0xEC),
                        active ? gfx_rgb(0xB7, 0xD7, 0xF3) : gfx_rgb(0xD3, 0xD3, 0xD3));
    gfx_draw_round_rect(s, thumb, 3, 1, active ? gfx_rgb(0x3C, 0x7F, 0xB1)
                                               : gfx_rgb(0x9B, 0x9B, 0x9B));
    /* Grip lines in the middle, if there's room. */
    if (thumb.h > 16) {
        int32_t cy = thumb.y + thumb.h / 2;
        for (int i = -2; i <= 2; i += 2)
            gfx_draw_hline(s, thumb.x + 3, cy + i, thumb.w - 6, gfx_rgb(0x88, 0x88, 0x88));
    }
}

static void draw_list(struct gfx_surface *s, const struct layout *l)
{
    draw_header(s, l);
    gfx_fill_rect(s, l->rows, gfx_rgb(0xFF, 0xFF, 0xFF));
    long shown = visible_rows(l) + 1;           /* + the partly visible last row */
    for (long i = ui.top; i < ui.top + shown && i < (long)ui.list.count; i++)
        draw_row(s, l, i);
    if (ui.list.count == 0) {
        struct gfx_rect note = gfx_rect_make(l->rows.x, l->rows.y + 12, l->rows.w, 20);
        gfx_draw_text_in(s, fonts.normal, note, "This folder is empty.", GFX_ALIGN_CENTER,
                         COLOR_GREY_TEXT);
    }
    draw_scrollbar(s, l);
}

static void draw_status(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect r = l->status;
    gfx_fill_gradient(s, r, gfx_rgb(0xF6, 0xF9, 0xFC), gfx_rgb(0xE6, 0xEC, 0xF3), GFX_VERTICAL);
    gfx_draw_hline(s, r.x, r.y, r.w, gfx_rgb(0xC5, 0xCF, 0xDB));
    int32_t free_w = gfx_text_width(fonts.normal, ui.free_text);
    struct gfx_rect left = gfx_rect_make(r.x + 10, r.y, r.w - free_w - 30, r.h);
    char text[200];
    uint32_t color = COLOR_TEXT;
    if (ui.status[0] != '\0') {
        strlcpy(text, ui.status, sizeof text);
        if (ui.status_is_error)
            color = COLOR_ERROR;
    } else {
        size_t n = ui.list.count;
        if (ui.selected > 0) {
            /* The size counts the selected FILES (a folder's size would
             * need walking all of it). */
            char size[40] = "";
            if (ui.selected_bytes > 0) {
                strlcpy(size, ",  ", sizeof size);
                format_size(ui.selected_bytes, size + 3, sizeof size - 3);
            }
            snprintf(text, sizeof text, "%lu item%s       %lu selected%s", (unsigned long)n,
                     n == 1 ? "" : "s", (unsigned long)ui.selected, size);
        } else {
            snprintf(text, sizeof text, "%lu item%s", (unsigned long)n, n == 1 ? "" : "s");
        }
    }
    gfx_draw_text_in(s, fonts.normal, left, text, GFX_ALIGN_LEFT, color);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + r.w - free_w - 12, r.y, free_w, r.h),
                     ui.free_text, GFX_ALIGN_RIGHT, COLOR_GREY_TEXT);
}

/* ------------------------------------------------------------ damage -- */

void invalidate(unsigned regions)
{
    dirty |= regions;
}

void invalidate_row(long index)
{
    if (dirty & DIRTY_LIST)
        return;                         /* the whole list is redrawn anyway */
    for (int i = 0; i < dirty_row_count; i++)
        if (dirty_rows[i] == index)
            return;
    if (dirty_row_count == MAX_DIRTY_ROWS) {
        dirty |= DIRTY_LIST;            /* too many: simpler to redraw all */
        return;
    }
    dirty_rows[dirty_row_count++] = index;
}

void view_flush(void)
{
    if (ui.window == NULL || !ui.visible)
        return;                         /* minimized: draw when shown again */
    if (dirty == 0 && dirty_row_count == 0)
        return;
    struct gfx_surface *s = wm_window_surface(ui.window);
    struct layout l;
    layout_compute(&l, s->width, s->height);
    gfx_reset_clip(s);

    /* A dialog dims everything, a menu lies over everything: whatever
     * changed, repaint it all (the window is a few hundred thousand
     * pixels - a millisecond or two). */
    if (dialog_open() || menu_is_open() || dirty == DIRTY_ALL) {
        draw_nav(s, &l);
        draw_places(s, &l);
        draw_list(s, &l);
        draw_status(s, &l);
        menu_draw(s);
        dialog_draw(s);
        dirty = 0;
        dirty_row_count = 0;
        wm_window_present(ui.window, NULL, 0);
        return;
    }

    struct gfx_rect rects[4 + MAX_DIRTY_ROWS];
    size_t count = 0;
    if (dirty & DIRTY_NAV) {
        draw_nav(s, &l);
        rects[count++] = gfx_rect_make(0, 0, l.nav.w, NAV_H + COMMAND_H);
    }
    if ((dirty & DIRTY_PLACES) && !gfx_rect_empty(l.places)) {
        draw_places(s, &l);
        rects[count++] = gfx_rect_make(l.places.x, l.places.y, l.places.w + 1, l.places.h);
    }
    if (dirty & DIRTY_LIST) {
        draw_list(s, &l);
        rects[count++] = l.list;
    } else {
        for (int i = 0; i < dirty_row_count; i++) {
            long position = dirty_rows[i] - ui.top;
            if (position < 0 || position > visible_rows(&l))
                continue;               /* scrolled away: nothing to show */
            draw_row(s, &l, dirty_rows[i]);
            rects[count++] = gfx_rect_intersect(
                gfx_rect_make(l.rows.x, l.rows.y + (int32_t)position * ROW_H, l.rows.w, ROW_H),
                l.rows);
        }
    }
    if (dirty & DIRTY_STATUS) {
        draw_status(s, &l);
        rects[count++] = l.status;
    }
    dirty = 0;
    dirty_row_count = 0;
    if (count > 0)
        wm_window_present(ui.window, rects, count);
}
