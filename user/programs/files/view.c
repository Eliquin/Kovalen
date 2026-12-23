/*
 * view.c - how the explorer's window is laid out and drawn.
 *
 *   +--------------+-------------------------------------------------------+
 *   |              | (<)(>)(^) [ Home > projects ]   [Search  ] [=|::] (≡) |  toolbar
 *   |  Home        +-------------------------------------------------------+
 *   |  Recent      |  Name                    Modified          Type  Size |  header
 *   |  Starred     |  [] drafts               2026-12-03 14:05  Folder     |
 *   |  Trash       |  [] notes.txt         *  2026-12-04 09:12  Text  2 KB |  rows
 *   |  ----------  |                                                     | |
 *   |  DRIVES      |                                                     |#|  scrollbar
 *   |  [] System   |                                                     | |
 *   |     ====---  |                                                       |
 *   |  [] Local    +-------------------------------------------------------+
 *   |     =====--  |  12 items, 3 selected (1.4 MB)           12.3 GB free |  status
 *   +--------------+-------------------------------------------------------+
 *
 * The sidebar runs the whole height of the window, like Pear OS's and
 * elementary's; the toolbar and the status bar belong to the right-hand
 * side. In the icon view there is no header, and the rows are rows of
 * icons ("lines": ui.top counts lines, not items). The Computer page
 * draws cards, one per volume, instead of the list.
 *
 * THE LAYOUT is computed from the window's size every time it is needed
 * (layout_compute is a handful of additions): there is no stored layout
 * to get out of date after a resize. The path bar's buttons
 * ("breadcrumbs") are worked out at the same time, from the path shown.
 *
 * DRAWING ONLY WHAT CHANGED
 * Changes are recorded as dirty regions (toolbar, sidebar, list, status
 * bar) or, for the list, single items: moving the selection with an
 * arrow key dirties two rows, not the whole list. view_flush() repaints
 * just those, and presents just their rectangles. Repainting the list
 * costs only the items on screen - a few dozen - whether the folder
 * holds ten entries or ten thousand: nothing here walks the whole
 * listing.
 */
#include "files.h"

#define PLACES_TOP     10   /* space above the first place               */
#define DRIVES_HEAD_H  38   /* separator + "Drives"                      */
#define NAV_BUTTON     32   /* the round Back / Forward / Up buttons     */
#define TOOL_H         32   /* path bar, search field, toggles           */
#define SEARCH_W       190
#define MAX_DIRTY_ROWS 16

static unsigned dirty;
static long dirty_rows[MAX_DIRTY_ROWS];
static int dirty_row_count;

struct crumb crumbs[MAX_CRUMBS];
int crumb_count;

/* ------------------------------------------------------------ labels -- */

const char *command_label(enum command c)
{
    static const char *const labels[CMD_COUNT] = {
        [CMD_OPEN] = "Open", [CMD_OPEN_NOTEPAD] = "Notepad",
        [CMD_OPEN_IMGVIEW] = "Photos", [CMD_OPEN_PAINT] = "Paint",
        [CMD_OPEN_MUSIC] = "Music", [CMD_OPEN_VIDEO] = "Video Player",
        [CMD_OPEN_WINDOW] = "Open in new window",
        [CMD_OPEN_LOCATION] = "Open containing folder", [CMD_NEW_FOLDER] = "New folder",
        [CMD_NEW_FILE] = "New text file", [CMD_CUT] = "Cut", [CMD_COPY] = "Copy",
        [CMD_PASTE] = "Paste", [CMD_RENAME] = "Rename...", [CMD_TRASH] = "Move to Trash",
        [CMD_DELETE] = "Delete permanently", [CMD_RESTORE] = "Restore",
        [CMD_EMPTY_TRASH] = "Empty Trash", [CMD_STAR] = "Star",
        [CMD_COPY_PATH] = "Copy path", [CMD_SELECT_ALL] = "Select all",
        [CMD_REFRESH] = "Refresh", [CMD_PROPERTIES] = "Properties",
        [CMD_TERMINAL] = "Open terminal here", [CMD_VIEW_LIST] = "List",
        [CMD_VIEW_ICONS] = "Icons", [CMD_SORT_NAME] = "Name", [CMD_SORT_DATE] = "Date modified",
        [CMD_SORT_TYPE] = "Type", [CMD_SORT_SIZE] = "Size",
        [CMD_SORT_DESCENDING] = "Reversed order",
        [CMD_INVERT_SELECTION] = "Invert selection",
        [CMD_EXTRACT_HERE] = "Extract here", [CMD_EXTRACT_TO] = "Extract to...",
        [CMD_INSTALL_APP] = "Install",
        [CMD_COMPRESS] = "Compress...",
    };
    return c < CMD_COUNT && labels[c] != NULL ? labels[c] : "";
}

/* ------------------------------------------------------- breadcrumbs -- */

static void add_crumb(const char *label, const char *target, int glyph)
{
    if (crumb_count >= MAX_CRUMBS)
        return;
    struct crumb *c = &crumbs[crumb_count++];
    memset(c, 0, sizeof *c);
    strlcpy(c->label, label, sizeof c->label);
    strlcpy(c->target, target, sizeof c->target);
    c->glyph = (int8_t)glyph;
}

/* Where the path starts, then one crumb per folder below it. */
static void make_crumbs(void)
{
    crumb_count = 0;
    switch (ui.mode) {
    case MODE_RECENT:   add_crumb("Recent", TAG_RECENT, GLYPH_RECENT); return;
    case MODE_STARRED:  add_crumb("Starred", TAG_STARRED, GLYPH_STAR); return;
    case MODE_COMPUTER: add_crumb("Computer", TAG_COMPUTER, GLYPH_COMPUTER); return;
    case MODE_FOLDER:   break;
    }
    const char *path = ui.list.path;
    if (path[0] != '/')
        return;
    const char *base;
    if (ui.trash_files[0] != '\0' && path_is_within(path, ui.trash_files)) {
        base = ui.trash_files;
        add_crumb("Trash", base, GLYPH_TRASH);
    } else if (ui.home[0] != '\0' && path_is_within(path, ui.home)) {
        base = ui.home;
        add_crumb("Home", base, GLYPH_HOME);
    } else {
        /* The volume the path is on: the longest mount folder above it. */
        int best = -1;
        size_t best_length = 0;
        for (int i = 0; i < ui.volume_count; i++) {
            if (ui.volumes[i].offline)
                continue;                       /* no folder: path "" */
            size_t n = strlen(ui.volumes[i].path);
            if (path_is_within(path, ui.volumes[i].path) && (best < 0 || n > best_length)) {
                best = i;
                best_length = n;
            }
        }
        if (best < 0) {
            base = "/";
            add_crumb("/", "/", GLYPH_COMPUTER);
        } else {
            base = ui.volumes[best].path;
            add_crumb(ui.volumes[best].name, base, volume_glyph(ui.volumes[best].kind));
        }
    }
    /* The folders below `base`, one at a time. */
    size_t at = strlen(base);
    if (strcmp(base, "/") == 0)
        at = 0;
    while (path[at] == '/') {
        size_t start = at + 1, end = start;
        while (path[end] != '\0' && path[end] != '/')
            end++;
        if (end == start)
            break;
        char label[FILE_NAME_MAX], target[FILE_PATH_MAX];
        snprintf(label, sizeof label, "%.*s", (int)(end - start), path + start);
        snprintf(target, sizeof target, "%.*s", (int)end, path);
        add_crumb(label, target, -1);
        at = end;
    }
}

#define CRUMB_PAD   10      /* inside a crumb, left and right               */
#define CRUMB_GAP   14      /* the chevron between two crumbs               */

static int32_t crumb_width(const struct crumb *c, bool last)
{
    const struct gfx_font *f = last ? fonts.bold : fonts.normal;
    int32_t w = gfx_text_width(f, c->label) + 2 * CRUMB_PAD;
    if (c->glyph >= 0)
        w += 22;
    return w > 180 ? 180 : w;
}

/* Place the crumbs in the path bar; leading ones are left out (empty
 * rectangles) when they don't all fit. */
static void place_crumbs(struct gfx_rect bar)
{
    make_crumbs();
    int first = 0;
    for (;;) {
        int32_t total = 0;
        for (int i = first; i < crumb_count; i++)
            total += crumb_width(&crumbs[i], i == crumb_count - 1) + (i > first ? CRUMB_GAP : 0);
        if (total <= bar.w - 8 || first >= crumb_count - 1)
            break;
        first++;
    }
    int32_t x = bar.x + 4;
    for (int i = 0; i < crumb_count; i++) {
        if (i < first) {
            crumbs[i].rect = gfx_rect_make(0, 0, 0, 0);
            continue;
        }
        int32_t w = crumb_width(&crumbs[i], i == crumb_count - 1);
        if (x + w > bar.x + bar.w - 4)
            w = bar.x + bar.w - 4 - x;
        crumbs[i].rect = gfx_rect_make(x, bar.y + 3, w > 0 ? w : 0, bar.h - 6);
        x += w + CRUMB_GAP;
    }
}

/* ------------------------------------------------------------ layout -- */

void layout_compute(struct layout *l, int32_t width, int32_t height)
{
    memset(l, 0, sizeof *l);
    int32_t w = width, h = height;
    int32_t cx = 0;
    if (w >= 600) {
        l->sidebar = gfx_rect_make(0, 0, SIDEBAR_W, h);
        cx = SIDEBAR_W + 1;
    }
    int32_t cw = w - cx;
    l->toolbar = gfx_rect_make(cx, 0, cw, TOOLBAR_H);
    int32_t y = (TOOLBAR_H - NAV_BUTTON) / 2;
    l->back = gfx_rect_make(cx + 10, y, NAV_BUTTON, NAV_BUTTON);
    l->forward = gfx_rect_make(cx + 10 + NAV_BUTTON + 2, y, NAV_BUTTON, NAV_BUTTON);
    l->up = gfx_rect_make(cx + 10 + 2 * (NAV_BUTTON + 2), y, NAV_BUTTON, NAV_BUTTON);

    int32_t ty = (TOOLBAR_H - TOOL_H) / 2;
    int32_t right = w - 10;
    if (files_standalone()) {
        /* Full screen there is no title bar: our own close button. */
        l->close = gfx_rect_make(right - NAV_BUTTON, y, NAV_BUTTON, NAV_BUTTON);
        right = l->close.x - 6;
    }
    l->menu_button = gfx_rect_make(right - NAV_BUTTON, y, NAV_BUTTON, NAV_BUTTON);
    right = l->menu_button.x - 6;
    l->view_icons = gfx_rect_make(right - 36, ty, 36, TOOL_H);
    l->view_list = gfx_rect_make(right - 72, ty, 36, TOOL_H);
    right = l->view_list.x - 8;
    int32_t path_x = l->up.x + NAV_BUTTON + 10;
    int32_t search_w = SEARCH_W;
    if (right - path_x - search_w < 200)
        search_w = right - path_x - 200;
    if (search_w >= 110) {
        l->search = gfx_rect_make(right - search_w, ty, search_w, TOOL_H);
        right = l->search.x - 8;
    }
    l->pathbar = gfx_rect_make(path_x, ty, right - path_x > 40 ? right - path_x : 40, TOOL_H);
    place_crumbs(l->pathbar);

    l->status = gfx_rect_make(cx, h - STATUS_H, cw, STATUS_H);
    int32_t top = TOOLBAR_H + 1;
    int32_t body_h = h - top - STATUS_H - 1;
    if (body_h < 0)
        body_h = 0;
    l->content = gfx_rect_make(cx, top, cw, body_h);
    if (ui.icons && ui.mode != MODE_COMPUTER) {
        l->header = gfx_rect_make(cx, top, 0, 0);
        l->rows = gfx_rect_make(cx + 8, top + 8, cw - SCROLLBAR_W - 12, body_h - 8);
        l->line_h = CELL_H;
        l->columns = l->rows.w / CELL_W > 0 ? l->rows.w / CELL_W : 1;
    } else {
        l->header = gfx_rect_make(cx + 8, top + 4, cw - SCROLLBAR_W - 12, HEADER_H);
        l->rows = gfx_rect_make(cx + 8, top + 4 + HEADER_H, cw - SCROLLBAR_W - 12,
                                body_h - 4 - HEADER_H);
        l->line_h = ROW_H;
        l->columns = 1;
    }
    if (l->rows.h < 0)
        l->rows.h = 0;
    l->scrollbar = gfx_rect_make(cx + cw - SCROLLBAR_W - 2, l->rows.y, SCROLLBAR_W, l->rows.h);

    /* Columns: the fixed ones are dropped, right to left in importance,
     * when the list is too narrow; the name takes what is left. */
    int32_t fixed[COL_COUNT] = { 0, 140, 150, 90 };
    int32_t avail = l->header.w;
    if (avail - fixed[COL_DATE] - fixed[COL_TYPE] - fixed[COL_SIZE] < 180)
        fixed[COL_DATE] = 0;
    if (avail - fixed[COL_TYPE] - fixed[COL_SIZE] < 180)
        fixed[COL_TYPE] = 0;
    if (avail - fixed[COL_SIZE] < 140)
        fixed[COL_SIZE] = 0;
    l->col_w[COL_NAME] = avail - fixed[COL_DATE] - fixed[COL_TYPE] - fixed[COL_SIZE];
    int32_t x = l->header.x;
    for (int c = 0; c < COL_COUNT; c++) {
        if (c != COL_NAME)
            l->col_w[c] = fixed[c];
        l->col_x[c] = x;
        x += l->col_w[c];
    }

    /* The sidebar's rows. */
    y = PLACES_TOP;
    for (int i = 0; i < ui.place_count; i++) {
        int32_t ph = ui.places[i].kind == PLACE_DRIVES ? DRIVES_HEAD_H
                   : ui.places[i].kind == PLACE_DRIVE  ? DRIVE_H : PLACE_H;
        l->place_y[i] = y;
        l->place_h[i] = ph;
        y += ph + (ui.places[i].kind == PLACE_DRIVE ? 2 : 0);
    }
}

struct gfx_surface *view_surface(void)
{
    if (ui.scene_surface != NULL)
        return ui.scene_surface;
    return ui.window != NULL ? wm_window_surface(ui.window) : NULL;
}

static void current_layout(struct layout *l)
{
    struct gfx_surface *s = view_surface();
    if (s == NULL) {                    /* stepped aside for a program */
        layout_compute(l, 0, 0);
        return;
    }
    layout_compute(l, s->width, s->height);
}

long visible_rows(const struct layout *l)
{
    long n = l->line_h > 0 ? l->rows.h / l->line_h : 0;
    return n > 0 ? n : 1;
}

long total_lines(const struct layout *l)
{
    long count = (long)ui.list.count;
    return (count + l->columns - 1) / l->columns;
}

struct gfx_rect item_rect(const struct layout *l, long index)
{
    long line = index / l->columns, column = index % l->columns;
    int32_t y = l->rows.y + (int32_t)(line - ui.top) * l->line_h;
    if (l->columns == 1)
        return gfx_rect_make(l->rows.x, y, l->rows.w, l->line_h);
    int32_t cell_w = l->rows.w / l->columns;
    return gfx_rect_make(l->rows.x + (int32_t)column * cell_w, y, cell_w, l->line_h);
}

static int cards_per_line(const struct layout *l)
{
    int n = (l->content.w - 40 + 16) / (CARD_W + 16);
    return n > 0 ? n : 1;
}

struct gfx_rect card_rect(const struct layout *l, int i)
{
    int per = cards_per_line(l);
    int32_t w = (l->content.w - 40 - (per - 1) * 16) / per;
    return gfx_rect_make(l->content.x + 20 + (i % per) * (w + 16),
                         l->content.y + 56 + (i / per) * (CARD_H + 16), w, CARD_H);
}

/* The scrollbar's thumb: as tall as the visible share of the list (at
 * least 24 pixels, so it can be grabbed), placed by the scroll position. */
struct gfx_rect scroll_thumb(const struct layout *l)
{
    struct gfx_rect track = l->scrollbar;
    long count = total_lines(l), shown = visible_rows(l);
    if (ui.mode == MODE_COMPUTER || count <= shown || track.h <= 0)
        return gfx_rect_make(track.x, track.y, 0, 0);
    int32_t h = (int32_t)((int64_t)track.h * shown / count);
    if (h < 24)
        h = 24;
    if (h > track.h)
        h = track.h;
    long max_top = count - shown;
    int32_t y = track.y + (int32_t)((int64_t)(track.h - h) * ui.top / max_top);
    return gfx_rect_make(track.x + 3, y, track.w - 6, h);
}

/* ---------------------------------------------------- scrolling help -- */

void list_scroll_to(long top)
{
    struct layout l;
    current_layout(&l);
    long max_top = total_lines(&l) - visible_rows(&l);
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
    long line = index / l.columns;
    long shown = visible_rows(&l);
    if (line < ui.top)
        list_scroll_to(line);
    else if (line >= ui.top + shown)
        list_scroll_to(line - shown + 1);
}

/* ------------------------------------------------------- hit testing -- */

static struct gfx_rect place_rect(const struct layout *l, int i)
{
    return gfx_rect_make(l->sidebar.x + 8, l->place_y[i], l->sidebar.w - 16, l->place_h[i]);
}

/* Does sidebar place `i` get an eject button? Only USB drives do (like
 * GNOME Files and Pear OS): a fixed disk is unmounted from its menu. */
static bool has_eject_button(int i)
{
    const struct place *p = &ui.places[i];
    return p->kind == PLACE_DRIVE && p->volume >= 0 && p->volume < ui.volume_count &&
           drive_action_for(&ui.volumes[p->volume], ui.is_root) == DRIVE_EJECT;
}

/* The eject button: a small round button at the right end of the row. */
static struct gfx_rect eject_rect(const struct layout *l, int i)
{
    struct gfx_rect row = place_rect(l, i);
    return gfx_rect_make(row.x + row.w - 30, row.y + (row.h - 26) / 2, 26, 26);
}

struct hit hit_test(int32_t x, int32_t y)
{
    struct layout l;
    current_layout(&l);
    struct hit h = { HIT_NONE, 0 };
    if (gfx_rect_contains(l.sidebar, x, y)) {
        for (int i = 0; i < ui.place_count; i++) {
            struct gfx_rect r = place_rect(&l, i);
            if (ui.places[i].kind == PLACE_DRIVES) {
                r.y += 12;
                r.h -= 12;
            }
            if (gfx_rect_contains(r, x, y)) {
                h.kind = has_eject_button(i) && gfx_rect_contains(eject_rect(&l, i), x, y)
                         ? HIT_EJECT : HIT_PLACE;
                h.index = i;
            }
        }
        return h;
    }
    if (gfx_rect_contains(l.toolbar, x, y)) {
        if (gfx_rect_contains(l.back, x, y))
            h.kind = HIT_BACK;
        else if (gfx_rect_contains(l.forward, x, y))
            h.kind = HIT_FORWARD;
        else if (gfx_rect_contains(l.up, x, y))
            h.kind = HIT_UP;
        else if (gfx_rect_contains(l.search, x, y)) {
            h.kind = ui.search.length > 0 && x >= l.search.x + l.search.w - 28 ? HIT_SEARCH_CLEAR
                                                                              : HIT_SEARCH;
        } else if (gfx_rect_contains(l.view_list, x, y))
            h.kind = HIT_VIEW_LIST;
        else if (gfx_rect_contains(l.view_icons, x, y))
            h.kind = HIT_VIEW_ICONS;
        else if (gfx_rect_contains(l.menu_button, x, y))
            h.kind = HIT_MENU_BUTTON;
        else if (!gfx_rect_empty(l.close) && gfx_rect_contains(l.close, x, y))
            h.kind = HIT_CLOSE;
        else if (gfx_rect_contains(l.pathbar, x, y)) {
            h.kind = HIT_PATHBAR;
            if (!ui.address_focused)
                for (int i = 0; i < crumb_count; i++)
                    if (gfx_rect_contains(crumbs[i].rect, x, y)) {
                        h.kind = HIT_CRUMB;
                        h.index = i;
                    }
        }
        return h;
    }
    if (ui.mode == MODE_COMPUTER) {
        if (!gfx_rect_contains(l.content, x, y))
            return h;
        for (int i = 0; i < ui.volume_count; i++)
            if (gfx_rect_contains(card_rect(&l, i), x, y)) {
                h.kind = HIT_CARD;
                h.index = i;
                return h;
            }
        h.kind = HIT_LIST_EMPTY;
        return h;
    }
    if (!gfx_rect_empty(l.header) && gfx_rect_contains(l.header, x, y)) {
        for (int c = 0; c < COL_COUNT; c++)
            if (l.col_w[c] > 0 && x >= l.col_x[c] && x < l.col_x[c] + l.col_w[c]) {
                h.kind = HIT_HEADER;
                h.index = c;
            }
    } else if (gfx_rect_contains(l.scrollbar, x, y) && !gfx_rect_empty(scroll_thumb(&l))) {
        struct gfx_rect thumb = scroll_thumb(&l);
        if (y >= thumb.y && y < thumb.y + thumb.h) {
            h.kind = HIT_SCROLL_THUMB;
        } else {
            h.kind = HIT_SCROLL_TRACK;
            h.index = y < thumb.y ? -1 : 1;
        }
    } else if (gfx_rect_contains(l.rows, x, y)) {
        long line = ui.top + (y - l.rows.y) / l.line_h;
        int32_t cell_w = l.columns > 1 ? l.rows.w / l.columns : l.rows.w;
        long column = l.columns > 1 ? (x - l.rows.x) / cell_w : 0;
        long index = line * l.columns + column;
        h.kind = HIT_LIST_EMPTY;
        if (column < l.columns && index < (long)ui.list.count) {
            /* In the icon view only the icon and its name count, not
             * the empty space around them (that starts a fresh click). */
            struct gfx_rect r = item_rect(&l, index);
            if (l.columns == 1 || gfx_rect_contains(gfx_rect_inset(r, -4), x, y)) {
                h.kind = HIT_ROW;
                h.index = (int)index;
            }
        }
    } else if (gfx_rect_contains(l.content, x, y)) {
        h.kind = HIT_LIST_EMPTY;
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

int current_place(void)
{
    enum place_kind want;
    switch (ui.mode) {
    case MODE_RECENT:   want = PLACE_RECENT; break;
    case MODE_STARRED:  want = PLACE_STARRED; break;
    case MODE_COMPUTER: want = PLACE_DRIVES; break;
    case MODE_FOLDER:
    default:
        want = PLACE_DRIVE;
        break;
    }
    if (ui.mode == MODE_FOLDER) {
        if (ui.in_trash)
            want = PLACE_TRASH;
        else
            for (int i = 0; i < ui.place_count; i++)
                if ((ui.places[i].kind == PLACE_BOOKMARK ||
                     ui.places[i].kind == PLACE_DESKTOP) &&
                    strcmp(ui.places[i].path, ui.list.path) == 0)
                    return i;
        if (want == PLACE_DRIVE && ui.home[0] != '\0' && path_is_within(ui.list.path, ui.home))
            want = PLACE_HOME;
    }
    for (int i = 0; i < ui.place_count; i++) {
        if (ui.places[i].kind != want)
            continue;
        if (want != PLACE_DRIVE || ui.places[i].volume == ui.volume)
            return i;
    }
    return -1;
}

/* ----------------------------------------------------------- drawing -- */

static void draw_toolbar_button(struct gfx_surface *s, struct gfx_rect r, enum hit_kind kind,
                                enum glyph g, bool enabled)
{
    draw_flat_button(s, r, r.h / 2, enabled && hovering(kind, 0), enabled && pressing(kind, 0));
    draw_glyph(s, g, (float)r.x + (float)r.w / 2.0f, (float)r.y + (float)r.h / 2.0f, 18.0f,
               enabled ? COLOR_TEXT : COLOR_DISABLED);
}

static void draw_pathbar(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect r = l->pathbar;
    gfx_fill_round_rect(s, r, 8, COLOR_FIELD);
    if (ui.address_focused) {
        gfx_draw_round_rect(s, r, 8, 2, COLOR_ACCENT);
        field_draw_text(s, gfx_rect_make(r.x + 12, r.y, r.w - 24, r.h), &ui.address, &ui.address_scroll, true);
        return;
    }
    gfx_draw_round_rect(s, r, 8, 1, hovering(HIT_PATHBAR, 0) ? gfx_rgba(0xA0, 0xA0, 0xA0, 0x80)
                                                            : COLOR_FIELD_BORDER);
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, gfx_rect_inset(r, -2)));
    for (int i = 0; i < crumb_count; i++) {
        struct crumb *c = &crumbs[i];
        if (gfx_rect_empty(c->rect))
            continue;
        bool last = i == crumb_count - 1;
        if (hovering(HIT_CRUMB, i))
            gfx_fill_round_rect(s, c->rect, 6, pressing(HIT_CRUMB, i) ? COLOR_PRESSED
                                                                      : COLOR_HOVER);
        int32_t tx = c->rect.x + CRUMB_PAD;
        uint32_t ink = last ? COLOR_TEXT : COLOR_GREY_TEXT;
        if (c->glyph >= 0) {
            draw_glyph(s, (enum glyph)c->glyph, (float)tx + 8.0f,
                       (float)c->rect.y + (float)c->rect.h / 2.0f, 16.0f, ink);
            tx += 22;
        }
        gfx_draw_text_in(s, last ? fonts.bold : fonts.normal,
                         gfx_rect_make(tx, c->rect.y, c->rect.x + c->rect.w - tx - CRUMB_PAD + 4,
                                       c->rect.h),
                         c->label, GFX_ALIGN_LEFT, ink);
        if (!last)
            draw_glyph(s, GLYPH_CHEVRON, (float)(c->rect.x + c->rect.w) + CRUMB_GAP / 2.0f,
                       (float)c->rect.y + (float)c->rect.h / 2.0f, 12.0f, COLOR_FAINT_TEXT);
    }
    s->clip = saved;
}

static void draw_search(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect r = l->search;
    if (gfx_rect_empty(r))
        return;
    gfx_fill_round_rect(s, r, 8, COLOR_FIELD);
    gfx_draw_round_rect(s, r, 8, ui.search_focused ? 2 : 1,
                        ui.search_focused ? COLOR_ACCENT
                        : hovering(HIT_SEARCH, 0) ? gfx_rgba(0xA0, 0xA0, 0xA0, 0x80)
                                                  : COLOR_FIELD_BORDER);
    draw_glyph(s, GLYPH_SEARCH, (float)r.x + 17.0f, (float)r.y + (float)r.h / 2.0f, 15.0f,
               COLOR_FAINT_TEXT);
    struct gfx_rect inner = gfx_rect_make(r.x + 30, r.y, r.w - 30 - 28, r.h);
    if (ui.search.length == 0 && !ui.search_focused) {
        gfx_draw_text_in(s, fonts.normal, inner, "Search", GFX_ALIGN_LEFT, COLOR_FAINT_TEXT);
        return;
    }
    field_draw_text(s, inner, &ui.search, &ui.search_scroll, ui.search_focused);
    if (ui.search.length > 0) {
        float cx = (float)(r.x + r.w - 15), cy = (float)r.y + (float)r.h / 2.0f;
        gfx_fill_circle(s, cx, cy, 8.0f, hovering(HIT_SEARCH_CLEAR, 0)
                                             ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x50)
                                             : gfx_rgba(0xFF, 0xFF, 0xFF, 0x30));
        draw_glyph(s, GLYPH_CLOSE, cx, cy, 10.0f, COLOR_TEXT);
    }
}

static void draw_toolbar(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, l->toolbar, COLOR_TOOLBAR);
    gfx_draw_hline(s, l->toolbar.x, l->toolbar.y + l->toolbar.h, l->toolbar.w, COLOR_LINE);
    draw_toolbar_button(s, l->back, HIT_BACK, GLYPH_BACK, history_can(-1));
    draw_toolbar_button(s, l->forward, HIT_FORWARD, GLYPH_FORWARD, history_can(1));
    draw_toolbar_button(s, l->up, HIT_UP, GLYPH_UP,
                        ui.mode == MODE_FOLDER && !path_is_root(ui.list.path) &&
                        strcmp(ui.list.path, ui.trash_files) != 0);
    draw_pathbar(s, l);
    draw_search(s, l);

    /* The view switch: two halves of one rounded box. */
    struct gfx_rect both = gfx_rect_union(l->view_list, l->view_icons);
    gfx_fill_round_rect(s, both, 8, COLOR_FIELD);
    gfx_draw_round_rect(s, both, 8, 1, COLOR_FIELD_BORDER);
    struct gfx_rect on = ui.icons ? l->view_icons : l->view_list;
    gfx_fill_round_rect(s, gfx_rect_inset(on, -3), 6, COLOR_PRESSED);
    if (hovering(HIT_VIEW_LIST, 0) && ui.icons)
        gfx_fill_round_rect(s, gfx_rect_inset(l->view_list, -3), 6, COLOR_HOVER);
    if (hovering(HIT_VIEW_ICONS, 0) && !ui.icons)
        gfx_fill_round_rect(s, gfx_rect_inset(l->view_icons, -3), 6, COLOR_HOVER);
    draw_glyph(s, GLYPH_LIST, (float)l->view_list.x + 18.0f,
               (float)l->view_list.y + (float)l->view_list.h / 2.0f, 16.0f,
               ui.icons ? COLOR_GREY_TEXT : COLOR_TEXT);
    draw_glyph(s, GLYPH_GRID, (float)l->view_icons.x + 18.0f,
               (float)l->view_icons.y + (float)l->view_icons.h / 2.0f, 16.0f,
               ui.icons ? COLOR_TEXT : COLOR_GREY_TEXT);

    draw_toolbar_button(s, l->menu_button, HIT_MENU_BUTTON, GLYPH_MENU, true);
    if (!gfx_rect_empty(l->close))
        draw_toolbar_button(s, l->close, HIT_CLOSE, GLYPH_CLOSE, true);
}

static void draw_sidebar(struct gfx_surface *s, const struct layout *l)
{
    if (gfx_rect_empty(l->sidebar))
        return;
    struct gfx_rect r = l->sidebar;
    gfx_fill_rect(s, r, COLOR_SIDEBAR);
    gfx_draw_vline(s, r.x + r.w, r.y, r.h, COLOR_LINE);
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, r));
    int here = current_place();
    for (int i = 0; i < ui.place_count; i++) {
        const struct place *p = &ui.places[i];
        struct gfx_rect row = place_rect(l, i);
        if (row.y >= r.y + r.h)
            break;
        if (p->kind == PLACE_DRIVES) {
            /* A thin line, then the heading (it opens the Computer page). */
            gfx_draw_hline(s, row.x + 4, row.y + 6, row.w - 8, COLOR_SEPARATOR);
            struct gfx_rect head = gfx_rect_make(row.x, row.y + 12, row.w, row.h - 12);
            if (i == here)
                gfx_fill_round_rect(s, head, 6, COLOR_PILL);
            else if (hovering(HIT_PLACE, i))
                gfx_fill_round_rect(s, head, 6, COLOR_HOVER);
            gfx_draw_text_in(s, fonts.bold, gfx_rect_make(head.x + 12, head.y, head.w - 24,
                                                          head.h),
                             "Drives", GFX_ALIGN_LEFT, COLOR_FAINT_TEXT);
            draw_glyph(s, GLYPH_CHEVRON, (float)(head.x + head.w - 14),
                       (float)head.y + (float)head.h / 2.0f, 11.0f,
                       hovering(HIT_PLACE, i) ? COLOR_GREY_TEXT : gfx_rgb(0x60, 0x60, 0x60));
            continue;
        }
        if (i == here)
            gfx_fill_round_rect(s, row, 7, COLOR_PILL);
        else if (hovering(HIT_PLACE, i) || hovering(HIT_EJECT, i))
            gfx_fill_round_rect(s, row, 7, pressing(HIT_PLACE, i) ? COLOR_PRESSED
                                                                  : COLOR_HOVER);
        if (ui.drop.kind == HIT_PLACE && ui.drop.index == i)
            gfx_draw_round_rect(s, row, 7, 2, COLOR_ACCENT_HOVER);   /* a drop goes here */
        enum glyph g = GLYPH_FOLDER;
        switch ((enum place_kind)p->kind) {
        case PLACE_HOME:     g = GLYPH_HOME; break;
        case PLACE_RECENT:   g = GLYPH_RECENT; break;
        case PLACE_STARRED:  g = GLYPH_STAR; break;
        case PLACE_TRASH:    g = ui.trash_full ? GLYPH_TRASH_FULL : GLYPH_TRASH; break;
        case PLACE_BOOKMARK: g = GLYPH_FOLDER; break;
        case PLACE_DESKTOP:  g = GLYPH_FOLDER; break;
        case PLACE_DRIVE:    g = volume_glyph(ui.volumes[p->volume].kind); break;
        case PLACE_DRIVES:   break;
        }
        uint32_t ink = i == here ? COLOR_TEXT : COLOR_GREY_TEXT;
        int32_t tx = row.x + 38, tw = row.x + row.w - tx - 8;
        if (p->kind != PLACE_DRIVE) {
            draw_glyph(s, g, (float)row.x + 19.0f, (float)row.y + (float)row.h / 2.0f, 18.0f,
                       ink);
            gfx_draw_text_fit(s, fonts.normal, tx, row.y + (row.h - fonts.normal->line_height) / 2,
                              p->label, tw, i == here ? COLOR_TEXT : gfx_rgb(0xE6, 0xE6, 0xE6));
            continue;
        }
        /* A drive: its name, and under it a slim bar of how full it is -
         * or, for one that is not mounted, greyed, and says so. */
        const struct volume *v = &ui.volumes[p->volume];
        if (v->offline) {
            draw_glyph(s, g, (float)row.x + 19.0f, (float)row.y + 17.0f, 18.0f, COLOR_DISABLED);
            gfx_draw_text_fit(s, fonts.normal, tx, row.y + 6, p->label, tw, COLOR_FAINT_TEXT);
            gfx_draw_text_fit(s, fonts.small, tx, row.y + 24,
                              v->ejected ? "Ejected" : "Not mounted", tw, COLOR_DISABLED);
            continue;
        }
        if (has_eject_button(i)) {
            struct gfx_rect b = eject_rect(l, i);
            bool hot = hovering(HIT_EJECT, i);
            draw_flat_button(s, b, b.h / 2, hot, pressing(HIT_EJECT, i));
            draw_glyph(s, GLYPH_EJECT, (float)b.x + (float)b.w / 2.0f,
                       (float)b.y + (float)b.h / 2.0f, 14.0f, hot ? COLOR_TEXT : COLOR_GREY_TEXT);
            tw = b.x - tx - 2;
        }
        draw_glyph(s, g, (float)row.x + 19.0f, (float)row.y + 17.0f, 18.0f, ink);
        gfx_draw_text_fit(s, fonts.normal, tx, row.y + 8, p->label, tw,
                          i == here ? COLOR_TEXT : gfx_rgb(0xE6, 0xE6, 0xE6));
        if (v->fs.total_bytes > 0)
            draw_volume_bar(s, gfx_rect_make(tx, row.y + 29, tw - 4, 4), &v->fs);
    }
    s->clip = saved;
}

/* An offline drive's second line: "usb0p1  ·  FAT32  ·  7.5 GB". */
static void offline_detail(const struct volume *v, char *out, size_t size)
{
    char bytes[32] = "";
    if (v->bytes > 0)
        format_bytes_short(v->bytes, bytes, sizeof bytes);
    snprintf(out, size, "%s  \xC2\xB7  %s%s%s", v->device, v->fs_kind,
             bytes[0] != '\0' ? "  \xC2\xB7  " : "", bytes);
}

/* "12.3 GB free of 32 GB" beside the drive under the pointer; "Eject"
 * over the eject button; how to mount a drive that is not mounted. */
static void draw_drive_tooltip(struct gfx_surface *s, const struct layout *l)
{
    if ((ui.hover.kind != HIT_PLACE && ui.hover.kind != HIT_EJECT) ||
        ui.hover.index >= ui.place_count ||
        ui.places[ui.hover.index].kind != PLACE_DRIVE || menu_is_open() || dialog_open())
        return;
    const struct volume *v = &ui.volumes[ui.places[ui.hover.index].volume];
    char line1[96], line2[96];
    if (ui.hover.kind == HIT_EJECT) {
        strlcpy(line1, "Eject", sizeof line1);
        snprintf(line2, sizeof line2, "Safely remove %s", v->name);
    } else if (v->offline) {
        snprintf(line1, sizeof line1, "%s - click to mount", v->ejected ? "Ejected"
                                                                        : "Not mounted");
        offline_detail(v, line2, sizeof line2);
    } else {
        volume_usage_text(&v->fs, line1, sizeof line1);
        snprintf(line2, sizeof line2, "%s  \xC2\xB7  %s", v->path, v->fs.type);
    }
    int32_t w = gfx_text_width(fonts.bold, line1);
    int32_t w2 = gfx_text_width(fonts.small, line2);
    w = (w > w2 ? w : w2) + 24;
    int32_t h = fonts.bold->line_height + fonts.small->line_height + 18;
    struct gfx_rect row = place_rect(l, ui.hover.index);
    struct gfx_rect r = gfx_rect_make(l->sidebar.x + l->sidebar.w - 4,
                                      row.y + (row.h - h) / 2, w, h);
    draw_flyout(s, r, 8);
    gfx_draw_text(s, fonts.bold, r.x + 12, r.y + 8, line1, COLOR_TEXT);
    gfx_draw_text(s, fonts.small, r.x + 12, r.y + 10 + fonts.bold->line_height, line2,
                  COLOR_FAINT_TEXT);
}

/* The third column's heading and text: the type - or, in the Trash,
 * where it came from; in Recent and Starred, the folder it is in. */
static const char *third_column_title(void)
{
    if (ui.in_trash)
        return "Original location";
    if (ui.list.virtual_view)
        return "Location";
    return "Type";
}

/*
 * In the Trash, the "Original location" of an item is in a file of its
 * own (trash.c): reading it for every row at every repaint (a hover, an
 * arrow key) would read a file per row each time. So the answers are
 * kept here, by name, in a small table - the rows on screen fit easily -
 * and forgotten when the listing changes.
 */
#define ORIGIN_SLOTS 64
static struct {
    bool valid;
    char name[FILE_NAME_MAX];
    char folder[FILE_PATH_MAX];
} origins[ORIGIN_SLOTS];

void view_listing_changed(void)
{
    for (int i = 0; i < ORIGIN_SLOTS; i++)
        origins[i].valid = false;
}

static void trash_origin_folder(const char *name, char *out, size_t size)
{
    uint32_t h = 2166136261u;                   /* FNV-1a */
    for (const char *c = name; *c != '\0'; c++)
        h = (h ^ (uint8_t)*c) * 16777619u;
    unsigned slot = h % ORIGIN_SLOTS;
    if (!origins[slot].valid || strcmp(origins[slot].name, name) != 0) {
        char origin[FILE_PATH_MAX];
        origins[slot].valid = true;
        strlcpy(origins[slot].name, name, sizeof origins[slot].name);
        if (trash_origin(ui.trash, name, origin) == 0)
            path_parent(origin, origins[slot].folder);
        else
            origins[slot].folder[0] = '\0';
    }
    strlcpy(out, origins[slot].folder, size);
}

static void third_column_text(const struct item *it, char *out, size_t size)
{
    char path[FILE_PATH_MAX];
    if (ui.in_trash) {
        if (strcmp(ui.list.path, ui.trash_files) == 0)
            trash_origin_folder(item_name(&ui.list, it), out, size);
        else
            strlcpy(out, "", size);
        return;
    }
    if (ui.list.virtual_view && item_path(&ui.list, it, path) == 0) {
        char parent[FILE_PATH_MAX];
        path_parent(path, parent);
        strlcpy(out, parent, size);
        return;
    }
    item_type_text(&ui.list, it, out, size);
}

static void draw_selection_pill(struct gfx_surface *s, struct gfx_rect band, long index,
                                const struct item *it, int32_t radius)
{
    bool has_keyboard = ui.focused && !ui.address_focused && !ui.search_focused &&
                        !dialog_open();
    if (it->selected)
        gfx_fill_round_rect(s, band, radius, has_keyboard ? COLOR_SELECTION
                                                          : COLOR_SELECTION_DIM);
    else if (hovering(HIT_ROW, (int)index))
        gfx_fill_round_rect(s, band, radius, COLOR_HOVER);
    if (index == ui.focus && has_keyboard && !it->selected)
        gfx_draw_round_rect(s, band, radius, 1, gfx_rgba(0x2D, 0x7D, 0xD2, 0xC0));
    /* The folder a drop would go into. */
    if (ui.drop.kind == HIT_ROW && ui.drop.index == index) {
        gfx_fill_round_rect(s, band, radius, COLOR_HOVER);
        gfx_draw_round_rect(s, band, radius, 2, COLOR_ACCENT_HOVER);
    }
}

/* One row of the list view. */
static void draw_row(struct gfx_surface *s, const struct layout *l, long index)
{
    struct gfx_rect row = item_rect(l, index);
    const struct item *it = &ui.list.items[index];
    struct gfx_rect band = gfx_rect_make(row.x, row.y + 1, row.w, row.h - 2);
    draw_selection_pill(s, band, index, it, 6);

    char path[FILE_PATH_MAX];
    const char *name = item_name(&ui.list, it);
    bool hidden = (it->attributes & FILE_ATTR_HIDDEN) != 0 || name[0] == '.';
    uint32_t text = hidden ? COLOR_FAINT_TEXT : COLOR_TEXT;
    uint32_t grey = it->selected ? gfx_rgb(0xE0, 0xE8, 0xF4) : COLOR_GREY_TEXT;
    int32_t ty = row.y + (ROW_H - fonts.normal->line_height) / 2;
    const struct gfx_surface *ic = icon(icon_for_kind((enum item_kind)it->kind));
    gfx_blend(s, l->col_x[COL_NAME] + 10, row.y + (ROW_H - ICON_SIZE) / 2, ic,
              gfx_surface_rect(ic), hidden ? 140 : 255);
    int32_t name_w = l->col_w[COL_NAME] - ICON_SIZE - 28;
    bool starred = item_path(&ui.list, it, path) == 0 && is_starred(path);
    if (starred)
        name_w -= 18;
    gfx_draw_text_fit(s, fonts.normal, l->col_x[COL_NAME] + 10 + ICON_SIZE + 10, ty, name,
                      name_w, text);
    if (starred) {
        int32_t after = l->col_x[COL_NAME] + 10 + ICON_SIZE + 10 +
                        gfx_text_width(fonts.normal, name);
        int32_t limit = l->col_x[COL_NAME] + l->col_w[COL_NAME] - 14;
        draw_glyph(s, GLYPH_STAR_FILLED, (float)(after < limit - 6 ? after + 12 : limit),
                   (float)row.y + (float)ROW_H / 2.0f, 12.0f, COLOR_STAR);
    }
    char buffer[FILE_PATH_MAX];
    if (l->col_w[COL_DATE] > 0) {
        format_date(it->modified, buffer, sizeof buffer);
        gfx_draw_text_fit(s, fonts.normal, l->col_x[COL_DATE] + 8, ty, buffer,
                          l->col_w[COL_DATE] - 16, grey);
    }
    if (l->col_w[COL_TYPE] > 0) {
        third_column_text(it, buffer, sizeof buffer);
        gfx_draw_text_fit(s, fonts.normal, l->col_x[COL_TYPE] + 8, ty, buffer,
                          l->col_w[COL_TYPE] - 16, grey);
    }
    if (l->col_w[COL_SIZE] > 0 && it->kind != KIND_FOLDER) {
        format_size(it->size, buffer, sizeof buffer);
        gfx_draw_text_in(s, fonts.normal,
                         gfx_rect_make(l->col_x[COL_SIZE], row.y, l->col_w[COL_SIZE] - 12, ROW_H),
                         buffer, GFX_ALIGN_RIGHT, grey);
    }
}

/* One icon of the icon view: the picture, and its name under it (two
 * lines at most). */
static void draw_cell(struct gfx_surface *s, const struct layout *l, long index)
{
    struct gfx_rect cell = item_rect(l, index);
    const struct item *it = &ui.list.items[index];
    struct gfx_rect band = gfx_rect_inset(cell, -4);
    draw_selection_pill(s, band, index, it, 8);
    const char *name = item_name(&ui.list, it);
    bool hidden = (it->attributes & FILE_ATTR_HIDDEN) != 0 || name[0] == '.';
    const struct gfx_surface *ic = icon_big(icon_for_kind((enum item_kind)it->kind));
    gfx_blend(s, cell.x + (cell.w - ICON_BIG) / 2, cell.y + 10, ic, gfx_surface_rect(ic),
              hidden ? 140 : 255);
    char path[FILE_PATH_MAX];
    if (item_path(&ui.list, it, path) == 0 && is_starred(path))
        draw_glyph(s, GLYPH_STAR_FILLED, (float)(cell.x + (cell.w + ICON_BIG) / 2 - 2),
                   (float)cell.y + 14.0f, 13.0f, COLOR_STAR);
    struct gfx_rect text = gfx_rect_make(cell.x + 8, cell.y + 10 + ICON_BIG + 6, cell.w - 16,
                                         2 * fonts.normal->line_height);
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, text));
    if (gfx_text_width(fonts.normal, name) <= text.w)
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(text.x, text.y, text.w,
                                                        fonts.normal->line_height),
                         name, GFX_ALIGN_CENTER, hidden ? COLOR_FAINT_TEXT : COLOR_TEXT);
    else
        gfx_draw_text_wrapped(s, fonts.normal, text, name, GFX_ALIGN_CENTER,
                              hidden ? COLOR_FAINT_TEXT : COLOR_TEXT);
    s->clip = saved;
}

/* Item `index`, in whichever view (clipped to the list; its background
 * painted first, so it can be drawn alone). */
static void draw_item(struct gfx_surface *s, const struct layout *l, long index)
{
    struct gfx_rect r = gfx_rect_intersect(item_rect(l, index), l->rows);
    if (gfx_rect_empty(r))
        return;
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, r));
    gfx_fill_rect(s, r, COLOR_CONTENT);
    if (index >= 0 && index < (long)ui.list.count) {
        if (l->columns == 1)
            draw_row(s, l, index);
        else
            draw_cell(s, l, index);
    }
    s->clip = saved;
}

static void draw_header(struct gfx_surface *s, const struct layout *l)
{
    static const enum sort_key keys[COL_COUNT] = { SORT_NAME, SORT_DATE, SORT_TYPE, SORT_SIZE };
    const char *titles[COL_COUNT] = { "Name", "Modified", third_column_title(), "Size" };
    struct gfx_rect h = l->header;
    bool sortable = ui.mode != MODE_RECENT;
    for (int c = 0; c < COL_COUNT; c++) {
        if (l->col_w[c] <= 0)
            continue;
        struct gfx_rect cell = gfx_rect_make(l->col_x[c], h.y + 2, l->col_w[c], h.h - 4);
        if (hovering(HIT_HEADER, c) && sortable)
            gfx_fill_round_rect(s, cell, 6, COLOR_HOVER);
        bool sorted = sortable && ui.sort == keys[c];
        int32_t tw = gfx_text_width(fonts.bold, titles[c]);
        int32_t tx = c == COL_SIZE ? cell.x + cell.w - 12 - tw : cell.x + 10;
        gfx_draw_text_in(s, fonts.bold, gfx_rect_make(tx, cell.y, cell.w - 20, cell.h), titles[c],
                         GFX_ALIGN_LEFT, sorted ? COLOR_TEXT : COLOR_FAINT_TEXT);
        if (sorted) {
            float ax = c == COL_SIZE ? (float)tx - 10.0f : (float)(tx + tw) + 10.0f;
            draw_glyph(s, ui.descending ? GLYPH_SORT_DOWN : GLYPH_SORT_UP, ax,
                       (float)cell.y + (float)cell.h / 2.0f, 12.0f, COLOR_GREY_TEXT);
        }
    }
    gfx_draw_hline(s, h.x, h.y + h.h - 1, h.w, COLOR_SEPARATOR);
}

static void draw_scrollbar(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect thumb = scroll_thumb(l);
    if (gfx_rect_empty(thumb))
        return;
    bool active = ui.dragging_thumb || hovering(HIT_SCROLL_THUMB, 0);
    if (!active) {
        thumb.x += 1;
        thumb.w -= 2;
    }
    gfx_fill_round_rect(s, thumb, thumb.w / 2, active ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x70)
                                                      : gfx_rgba(0xFF, 0xFF, 0xFF, 0x38));
}

/* A big faint glyph and a sentence, for an empty folder or page. */
static void draw_empty_note(struct gfx_surface *s, const struct layout *l)
{
    enum glyph g = GLYPH_FOLDER;
    const char *title = "This folder is empty", *hint = "";
    char text[FIELD_MAX + 40];
    if (ui.search.length > 0) {
        g = GLYPH_SEARCH;
        snprintf(text, sizeof text, "Nothing here matches \"%s\"", ui.search.text);
        title = text;
        hint = "Esc in the search field shows everything again.";
    } else if (ui.mode == MODE_RECENT) {
        g = GLYPH_RECENT;
        title = "No recent files";
        hint = "Files you open in Files or Notepad show up here.";
    } else if (ui.mode == MODE_STARRED) {
        g = GLYPH_STAR;
        title = "Nothing starred yet";
        hint = "Right-click a file or folder and choose Star to find it here.";
    } else if (ui.in_trash) {
        g = GLYPH_TRASH;
        title = "The Trash is empty";
        hint = "What you delete waits here until you empty the Trash.";
    }
    int32_t cy = l->rows.y + l->rows.h / 3;
    draw_glyph(s, g, (float)l->content.x + (float)l->content.w / 2.0f, (float)cy, 56.0f,
               gfx_rgb(0x55, 0x55, 0x58));
    gfx_draw_text_in(s, fonts.medium, gfx_rect_make(l->content.x + 20, cy + 40,
                                                    l->content.w - 40, 24),
                     title, GFX_ALIGN_CENTER, COLOR_GREY_TEXT);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(l->content.x + 20, cy + 66,
                                                    l->content.w - 40, 20),
                     hint, GFX_ALIGN_CENTER, COLOR_FAINT_TEXT);
}

/* The Computer page: a card per volume, with a bar and the numbers. */
static void draw_computer(struct gfx_surface *s, const struct layout *l)
{
    gfx_draw_text(s, fonts.medium, l->content.x + 22, l->content.y + 20, "Drives", COLOR_TEXT);
    for (int i = 0; i < ui.volume_count; i++) {
        const struct volume *v = &ui.volumes[i];
        struct gfx_rect r = card_rect(l, i);
        if (r.y >= l->content.y + l->content.h)
            break;
        bool hot = hovering(HIT_CARD, i);
        gfx_fill_round_rect(s, r, 10, hot ? gfx_rgb(0x3A, 0x3A, 0x3C) : COLOR_CARD);
        bool focused = i == ui.card_focus && ui.focused && !ui.address_focused &&
                       !ui.search_focused;
        gfx_draw_round_rect(s, r, 10, focused ? 2 : 1,
                            focused ? COLOR_ACCENT : COLOR_CARD_BORDER);
        float gx = (float)r.x + 34.0f, gy = (float)r.y + 34.0f;
        gfx_fill_circle(s, gx, gy, 21.0f, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
        draw_glyph(s, volume_glyph(v->kind), gx, gy, 26.0f,
                   v->offline ? COLOR_DISABLED : COLOR_TEXT);
        int32_t tx = r.x + 66, tw = r.w - 66 - 16;
        if (v->offline) {
            /* Not mounted: greyed, no bar; Enter / double-click mounts it. */
            gfx_draw_text_fit(s, fonts.bold, tx, r.y + 16, v->name, tw, COLOR_FAINT_TEXT);
            char detail[128];
            offline_detail(v, detail, sizeof detail);
            gfx_draw_text_fit(s, fonts.small, tx, r.y + 18 + fonts.bold->line_height, detail,
                              tw, COLOR_DISABLED);
            gfx_draw_text_fit(s, fonts.small, tx, r.y + 68,
                              v->ejected ? "Ejected - open to mount it again"
                                         : "Not mounted - open to mount it",
                              tw, COLOR_GREY_TEXT);
            continue;
        }
        gfx_draw_text_fit(s, fonts.bold, tx, r.y + 16, v->name, tw, COLOR_TEXT);
        char detail[128];
        snprintf(detail, sizeof detail, "%s  \xC2\xB7  %s  \xC2\xB7  %s",
                 volume_kind_text(v->kind), v->path, v->fs.type);   /* read-only: below */
        gfx_draw_text_fit(s, fonts.small, tx, r.y + 18 + fonts.bold->line_height, detail, tw,
                          COLOR_FAINT_TEXT);
        if (v->fs.total_bytes > 0)
            draw_volume_bar(s, gfx_rect_make(tx, r.y + 56, tw, 6), &v->fs);
        char usage[96];
        volume_usage_text(&v->fs, usage, sizeof usage);
        gfx_draw_text_fit(s, fonts.small, tx, r.y + 68, usage, tw, COLOR_GREY_TEXT);
    }
    if (ui.volume_count == 0)
        gfx_draw_text(s, fonts.normal, l->content.x + 22, l->content.y + 60,
                      "No volumes could be read.", COLOR_GREY_TEXT);
}

static void draw_list(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, l->content));
    gfx_fill_rect(s, l->content, COLOR_CONTENT);
    if (ui.mode == MODE_COMPUTER) {
        draw_computer(s, l);
        s->clip = saved;
        return;
    }
    if (!gfx_rect_empty(l->header))
        draw_header(s, l);
    long last = (ui.top + visible_rows(l) + 1) * l->columns;  /* + the part-visible line */
    for (long i = ui.top * l->columns; i < last && i < (long)ui.list.count; i++)
        draw_item(s, l, i);
    if (ui.list.count == 0)
        draw_empty_note(s, l);
    draw_scrollbar(s, l);
    s->clip = saved;
}

static void draw_status(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect r = l->status;
    gfx_fill_rect(s, r, COLOR_TOOLBAR);
    gfx_draw_hline(s, r.x, r.y - 1, r.w, COLOR_LINE);

    /* On the right: the volume's free space, with a little bar. */
    char right[96] = "";
    int32_t bar_w = 0;
    if (ui.mode == MODE_FOLDER && ui.volume >= 0 && ui.volume < ui.volume_count) {
        const struct fs_info *fs = &ui.volumes[ui.volume].fs;
        if (fs->read_only) {
            strlcpy(right, "Read-only", sizeof right);
        } else if (fs->total_bytes > 0) {
            char free_text[32];
            format_bytes_short(fs->free_bytes, free_text, sizeof free_text);
            snprintf(right, sizeof right, "%s free", free_text);
            bar_w = 56;
        }
    }
    int32_t right_w = gfx_text_width(fonts.normal, right);
    int32_t rx = r.x + r.w - 14 - right_w;
    if (right[0] != '\0') {
        if (strcmp(right, "Read-only") == 0)
            draw_glyph(s, GLYPH_LOCK, (float)rx - 12.0f, (float)r.y + (float)r.h / 2.0f, 13.0f,
                       COLOR_FAINT_TEXT);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(rx, r.y, right_w, r.h), right,
                         GFX_ALIGN_LEFT, COLOR_FAINT_TEXT);
        if (bar_w > 0) {
            const struct fs_info *fs = &ui.volumes[ui.volume].fs;
            draw_usage_bar(s, gfx_rect_make(rx - bar_w - 10, r.y + r.h / 2 - 2, bar_w, 4),
                           usage_permille(fs->total_bytes, fs->free_bytes));
            rx -= bar_w + 10;
        }
    }

    struct gfx_rect left = gfx_rect_make(r.x + 14, r.y, rx - r.x - 30, r.h);
    char text[200];
    uint32_t color = COLOR_GREY_TEXT;
    if (ui.status[0] != '\0') {
        strlcpy(text, ui.status, sizeof text);
        color = ui.status_is_error ? COLOR_ERROR : COLOR_TEXT;
    } else if (ui.mode == MODE_COMPUTER) {
        snprintf(text, sizeof text, "%d volume%s", ui.volume_count,
                 ui.volume_count == 1 ? "" : "s");
    } else {
        size_t n = ui.list.count;
        size_t k = (size_t)snprintf(text, sizeof text, "%lu item%s", (unsigned long)n,
                                    n == 1 ? "" : "s");
        if (ui.selected > 0 && k < sizeof text) {
            /* The size counts the selected FILES (a folder's size would
             * need walking all of it). */
            k += (size_t)snprintf(text + k, sizeof text - k, ", %lu selected",
                                  (unsigned long)ui.selected);
            if (ui.selected_bytes > 0 && k < sizeof text) {
                char size[32];
                format_size(ui.selected_bytes, size, sizeof size);
                snprintf(text + k, sizeof text - k, " (%s)", size);
            }
        }
        if (ui.search.length > 0 && strlen(text) + 24 < sizeof text)
            strlcpy(text + strlen(text), "  \xC2\xB7  filtered", sizeof text - strlen(text));
    }
    gfx_draw_text_in(s, fonts.normal, left, text, GFX_ALIGN_LEFT, color);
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

/* Everything, over whatever was there: a dialog dims it all, a menu or
 * a tooltip lies over it all. */
static void draw_all(struct gfx_surface *s, const struct layout *l)
{
    if (gfx_rect_empty(l->sidebar))
        gfx_clear(s, COLOR_CONTENT);
    draw_sidebar(s, l);
    draw_toolbar(s, l);
    draw_list(s, l);
    draw_status(s, l);
    draw_drive_tooltip(s, l);
    menu_draw(s);
    dialog_draw(s);
}

void files_picture(struct gfx_surface *s)
{
    struct layout l;
    layout_compute(&l, s->width, s->height);
    gfx_reset_clip(s);
    draw_all(s, &l);
    dirty = 0;
    dirty_row_count = 0;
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

    /* A dialog dims everything, a menu or a tooltip lies over everything:
     * whatever changed, repaint it all (the window is a few hundred
     * thousand pixels - a millisecond or two). */
    bool tooltip = ui.hover.kind == HIT_PLACE;
    if (dialog_open() || menu_is_open() || tooltip || dirty == DIRTY_ALL) {
        draw_all(s, &l);
        dirty = 0;
        dirty_row_count = 0;
        wm_window_present(ui.window, NULL, 0);
        return;
    }

    struct gfx_rect rects[4 + MAX_DIRTY_ROWS];
    size_t count = 0;
    if (dirty & DIRTY_NAV) {
        draw_toolbar(s, &l);
        rects[count++] = gfx_rect_make(l.toolbar.x, 0, l.toolbar.w, TOOLBAR_H + 1);
    }
    if ((dirty & DIRTY_PLACES) && !gfx_rect_empty(l.sidebar)) {
        draw_sidebar(s, &l);
        rects[count++] = gfx_rect_make(l.sidebar.x, l.sidebar.y, l.sidebar.w + 1, l.sidebar.h);
    }
    if (dirty & DIRTY_LIST) {
        draw_list(s, &l);
        rects[count++] = l.content;
    } else {
        for (int i = 0; i < dirty_row_count; i++) {
            struct gfx_rect r = gfx_rect_intersect(item_rect(&l, dirty_rows[i]), l.rows);
            if (gfx_rect_empty(r) || ui.mode == MODE_COMPUTER)
                continue;               /* scrolled away: nothing to show */
            draw_item(s, &l, dirty_rows[i]);
            rects[count++] = r;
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
