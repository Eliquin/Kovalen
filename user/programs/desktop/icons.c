/*
 * icons.c - files on the desktop: the person's Desktop folder shown as
 * icons on the wallpaper.
 *
 * THE FOLDER
 * /home/NAME/Desktop (fileops' desktop_folder: the home Files calls Home
 * and the Trash lives in), made the first time a desktop starts for an
 * account that has none. An account without a home has no desktop icons
 * (the menu's New items are greyed). Names starting with '.' are hidden,
 * as in Files.
 *
 * THE GRID (places.c has the rules; desk_icons.h the maths, K1023)
 * The icons stand in the cells of a grid over the work area (the screen
 * less the panel or the taskbar), laid out by the person's choices in
 * desktop.conf [desktop-icons] (Settings > Personalisation > Desktop
 * icons, and the wallpaper menu's View): the size (small, medium, large,
 * extra large: 32/48/64/96 px, times the system scale), the corner they
 * start from, the distances from its two edges and the gaps between the
 * columns and the rows - the same between every two, so the second
 * column and the fifth row keep the distances. The defaults are the grid
 * of before: medium, from the top left, 10 px in, no gaps. They fill
 * columns from the start corner, sorted as Files sorts by name: folders
 * first, then "file2" before "file10".
 * Two ways, as on Windows:
 *   Auto arrange    the icons always fill the grid in the sort order
 *                   (the menu's Sort by), no places are saved; an icon
 *                   dragged onto the wallpaper takes the place in that
 *                   sequence nearest the drop and the rest shift along
 *                   (K1028, as Windows does) - the person's own order,
 *                   saved in desktop.conf ([icon-order] by = custom and
 *                   [icon-sequence], places.c) until a Sort by is chosen;
 *                   icons new since then follow, in name order;
 *   placed by you   (the default) an icon dragged onto the wallpaper
 *                   itself (not onto a folder icon or a window) MOVES
 *                   THERE - with "Align icons to grid" (the default)
 *                   snapped to the cell under it, without it exactly
 *                   where it was dropped ("@X,Y,NAME" in [icons], at
 *                   100 % scale from the start corner). Several selected
 *                   ones keep their places to each other. Every shown
 *                   icon's place is saved by name in [icons].
 * New icons take the free cells around the placed ones, and keep them.
 * Auto arrange on arranges; off again keeps the places they have then
 * (saved). Align on snaps every free icon to its nearest free cell. A
 * renamed icon keeps its place.
 * More icons than cells: the last cell says "N more" and opens the
 * folder in Files. A smaller screen or work area, another scale, size or
 * distance puts icons whose places are off it onto it (a free one pulled
 * in, or into the nearest free cell; never on another), without changing
 * what is saved - until the person moves something.
 * Pictures other than 48 px are scaled smoothly from the 48 px ones and
 * kept (K1027: bigger source pictures).
 * The pictures are the ones Files uses for the same kinds (folder,
 * picture, program, file: fileops' kind_icon_name).
 *
 * WHAT CAN BE DONE (as in Files, and with Files' code: user/fileops)
 *   click                select; Ctrl+click adds or removes one;
 *                        Shift+click selects from the last clicked one;
 *                        a drag on the empty wallpaper selects with a
 *                        rubber band (with Ctrl: adds to the selection)
 *   double click, Enter  open: a folder in Files, a file with its app
 *                        (fileops' open_program_for: Photos, Music,
 *                        Kondensar, Notepad; a program is run)
 *   F2                   rename in place (Enter or a click elsewhere
 *                        keeps it, Esc doesn't): the name without its
 *                        extension starts selected, as in Windows, and
 *                        the box edits like any one-line field - names up
 *                        to FILE_NAME_MAX - 1 bytes, Shift and the mouse
 *                        select, a click places the caret (look/edit.h,
 *                        the shared field editing; look_field draws it)
 *   Delete               to the Trash (a transferk Trash job, as Files)
 *   Ctrl+C / X / V, A    copy, cut, paste (the system clipboard, as
 *                        Files), select all
 *   arrows, Home, End    move the selection (Shift: extend it)
 *   Alt+Enter            Properties (`files --properties PATH`)
 *   right-click          an icon: Open, Cut, Copy, Rename, Delete,
 *                        Properties; the wallpaper: New folder, New text
 *                        file, Paste, View (the size, Auto arrange, Align
 *                        icons to grid, Icon layout... opens Settings),
 *                        and the desktop's own items (main.c)
 * New folder and New text file are made at once under a free name -
 * "New folder", "New folder (2)"... (fileops' free_destination) - and
 * the in-place rename starts on them.
 *
 * DRAG AND DROP (dnd.c carries it)
 * Icons are dragged off after a few pixels, to any window that takes
 * files (Files) or onto a folder icon; the desktop's own icons dropped on
 * the wallpaper are moved on it (above; with Ctrl held, copied as
 * Windows does). Files dropped on the wallpaper from elsewhere go into
 * ~/Desktop, on a folder icon into that folder; copy or move as fileops'
 * drop_decide says (Windows' rules). Each copy or move is a job of
 * jobs.c, done by transferk (TR4) and followed on a thread of its own, so
 * the screen never stops; one at a time, the rest waiting their turn -
 * none is refused. Each has its own box with Cancel when it takes more
 * than a moment (a waiting one says so; Cancel takes it off the list),
 * and what went wrong is said at its end, as Files says it; files that
 * wait for the person (a taken name, with "ask") open Transfers.
 *
 * KEEPING UP
 * Every two seconds the folder's modification time is looked at (one
 * stat, as Files watches the folder it shows); a change reads the folder
 * again, keeping the selection by name. Everything done here reads it at
 * once.
 */
#include "desktop.h"
#include "kui/kui.h"
#include "fileops/fileops.h"
#include "look/edit.h"

/* The cells' sizes, margins and gaps come from the person's choices
 * (K1023, desk_icons.h): icons.grid. The defaults are the grid of before
 * (86 x 92 cells, 10 px in, a 48 px picture). */
#define POLL_MS         2000        /* look at the folder this often      */
#define JOB_POLL_MS     100         /* ... at a running copy              */
#define JOB_BOX_MS      600         /* a copy this long gets its box      */
#define DOUBLE_CLICK_MS 500
#define DRAG_PIXELS     6           /* a press moved this far is a drag   */
/* The chosen order (icons_sort): by = name, date, type, size, or custom
 * (K1028: the person's own, from drags under Auto arrange). */
#define ICON_ORDER_SECTION "icon-order"

static struct {
    bool            available;          /* there is a Desktop folder       */
    bool            scene;              /* the shell scene's pretend folder */
    char            folder[FILE_PATH_MAX];
    struct listing  list;               /* sorted, dot-files left out      */
    int64_t         modified;           /* the folder's time when read     */
    int64_t         read_at;            /* when it was read (seconds)      */
    uint64_t        next_poll;
    long            focus, anchor;      /* the keyboard's item, Shift's    */
    /* A button held on the wallpaper. */
    bool            grabbing;
    long            press_index;        /* the icon pressed, or -1 (band)  */
    int32_t         press_x, press_y;
    bool            press_ctrl;
    struct gfx_rect band;               /* the rubber band, or empty       */
    bool           *band_before;        /* the selection when it started   */
    uint64_t        last_click;
    long            last_click_index;
    /* Renaming in place: the field (look/edit.h) edits `rename_text`. */
    bool            renaming;
    long            rename_index;
    char            rename_from[FILE_NAME_MAX];
    char            rename_text[FILE_NAME_MAX];
    struct look_edit box;
    bool            rename_selecting;   /* the button held in the box      */
    /* After the next read: select this name (and rename it). */
    char            select_after[FILE_NAME_MAX];
    bool            rename_after;
    /* A drag over the wallpaper. */
    long            drop_index;         /* the folder icon under it, or -1 */
    char            drop_dest[FILE_PATH_MAX];   /* the last decision's ... */
    uint32_t        drop_modifiers;
    uint32_t        drop_action;
    bool            drop_known;
    /* How they are laid out (K1023): the person's choices, and the grid
     * they make on the work area now. */
    struct desk_icon_prefs prefs;
    bool            prefs_read;
    struct desk_grid grid;
    const struct gfx_font *label_font;  /* the names' font in this grid    */
    /* Where each icon stands (places.c), in step with list.items. */
    struct icon_cell *cells;            /* column -1: not shown (no room)  */
    struct gfx_rect *at;                /* each shown one's box on screen  */
    long           *order;              /* the shown ones, reading order   */
    long            shown;              /* how many                        */
    bool            more;               /* the last cell says "N more"     */
    int32_t         columns, rows;      /* the grid they were placed in    */
    /* A drag of our own icons (they may be moved on the wallpaper). */
    bool            own_drag;
    long            drag_index;         /* the icon pressed                */
    char            drag_name[FILE_NAME_MAX];   /* ... its name            */
    int32_t         drag_x, drag_y;     /* where                           */
} icons = { .focus = -1, .anchor = -1, .press_index = -1, .last_click_index = -1,
            .drop_index = -1, .drag_index = -1 };

/* ------------------------------------------------------------- grid -- */

/* K1024: the names' font for the person's icon size at the system scale
 * now (desk_label_px: 13 px at the defaults, the desktop's UI font), and
 * the room two lines of it take under the picture. */
static const struct gfx_font *label_font(int32_t *label_h)
{
    const struct gfx_font *f =
        gfx_font_get(GFX_FONT_SANS, desk_label_px(icons.prefs.size, desktop.choices.scale));
    if (label_h != NULL)
        *label_h = 2 * f->line_height + 2;      /* 36 at 13 px: DESK_LABEL_H */
    return f;
}

/* The grid for the work area, the person's choices and the system
 * scale now. */
static void grid_now(struct desk_grid *g)
{
    struct gfx_rect w = work_area();
    int32_t label_h;
    (void)label_font(&label_h);
    desk_grid_make(g, &icons.prefs, w.x, w.y, w.w, w.h, desktop.choices.scale, label_h);
}

static struct gfx_rect cell_at(int32_t column, int32_t row)
{
    int32_t x, y;
    desk_grid_cell_screen(&icons.grid, column, row, &x, &y);
    return gfx_rect_make(x, y, icons.grid.cell_w, icons.grid.cell_h);
}

/* A box at a logical position (desk_icons.h) on the screen. */
static struct gfx_rect box_at(int32_t lx, int32_t ly)
{
    int32_t x, y;
    desk_grid_to_screen(&icons.grid, lx, ly, &x, &y);
    return gfx_rect_make(x, y, icons.grid.cell_w, icons.grid.cell_h);
}

/* Is icon `index` on the screen (in a cell)? */
static bool is_shown(long index)
{
    return icons.available && index >= 0 && index < (long)icons.list.count &&
           icons.cells != NULL && icons.at != NULL && icons.cells[index].column >= 0;
}

static struct gfx_rect cell_rect(long index)
{
    return icons.at[index];
}

/* The "N more" cell, the last one (bottom right from the start corner),
 * when not every icon fits. */
static struct gfx_rect more_rect(void)
{
    return cell_at(icons.columns - 1, icons.rows - 1);
}

/* The part of a cell that is "the icon": picture and name, a little in. */
static struct gfx_rect hit_rect(long index)
{
    return gfx_rect_inset(cell_rect(index), -3);
}

static struct gfx_rect rename_rect(long index)
{
    struct gfx_rect c = cell_rect(index);
    return gfx_rect_make(c.x - 12, c.y + icons.grid.label_top, c.w + 24,
                         desktop.font->line_height + 10);
}

/* All of the grid (to repaint after the icons moved): the work area, a
 * little beyond for the rename box and the selection. */
static struct gfx_rect grid_damage(void)
{
    return gfx_rect_inset(work_area(), -16);
}

static long icon_at(int32_t x, int32_t y)
{
    for (long k = 0; k < icons.shown; k++)
        if (gfx_rect_contains(hit_rect(icons.order[k]), x, y))
            return icons.order[k];
    return -1;
}

static void damage_icon(long index)
{
    if (is_shown(index))
        damage(gfx_rect_inset(cell_rect(index), 8));
}

/* Where icon `index` is in reading order (column by column), or -1. */
static long rank_of(long index)
{
    for (long k = 0; k < icons.shown; k++)
        if (icons.order[k] == index)
            return k;
    return -1;
}

/* --------------------------------------------------------- the folder -- */

static const char *name_of(long index)
{
    return item_name(&icons.list, &icons.list.items[index]);
}

static int path_of(long index, char *out)
{
    return path_join(icons.folder, name_of(index), out);
}

static bool not_hidden(const struct listing *l, const struct item *it, const void *context)
{
    (void)context;
    return item_name(l, it)[0] != '.';
}

static long index_of(const char *name)
{
    for (long i = 0; i < (long)icons.list.count; i++)
        if (strcmp(name_of(i), name) == 0)
            return i;
    return -1;
}

/* How much of `name` the rename box selects at the start: the name
 * without its extension ("notes" of "notes.txt"), all of a folder's. */
static size_t name_stem_length(const char *name, bool folder)
{
    const char *ext = name_extension(name);
    return folder || ext[0] == '\0' ? strlen(name) : (size_t)(ext - name) - 1;
}

/* The rename box's field on `buffer` with `name`, its stem selected. */
static void rename_field_start(struct look_edit *e, char *buffer, size_t size,
                               const char *name, bool folder)
{
    look_edit_init(e, buffer, size, size - 1, name);
    look_edit_select(e, 0, name_stem_length(e->text, folder));
}

/* Start renaming icon `index` in place. */
static void rename_open(long index)
{
    icons.renaming = true;
    icons.rename_selecting = false;
    icons.rename_index = index;
    strlcpy(icons.rename_from, name_of(index), sizeof icons.rename_from);
    if (icons.list.items[index].kind == KIND_SHORTCUT) {
        /* By the name it shows, all of it chosen; rename_commit puts the
         * hidden extension back on. */
        char shown[FILE_NAME_MAX];
        shortcut_display_name(icons.rename_from, shown, sizeof shown);
        rename_field_start(&icons.box, icons.rename_text, sizeof icons.rename_text, shown, true);
        return;
    }
    rename_field_start(&icons.box, icons.rename_text, sizeof icons.rename_text,
                       icons.rename_from, icons.list.items[index].kind == KIND_FOLDER);
}

static size_t selected_count(void)
{
    size_t n = 0;
    for (size_t i = 0; i < icons.list.count; i++)
        n += icons.list.items[i].selected;
    return n;
}

/* Every icon's name, in list order (pointers into the listing): for
 * places_store. NULL without memory. */
static const char **all_names(void)
{
    const char **names = malloc((icons.list.count + 1) * sizeof *names);
    for (size_t i = 0; names != NULL && i < icons.list.count; i++)
        names[i] = name_of((long)i);
    return names;
}

/* The reading order: by logical column (from the start side), then
 * along it from the start edge (K1023: a free icon by its nearest
 * column, then by where it stands). */
struct rank {
    long    index;
    int32_t column, ly, lx;
};

static int rank_compare(const void *a, const void *b)
{
    const struct rank *x = a, *y = b;
    if (x->column != y->column)
        return x->column < y->column ? -1 : 1;
    if (x->ly != y->ly)
        return x->ly < y->ly ? -1 : 1;
    if (x->lx != y->lx)
        return x->lx < y->lx ? -1 : 1;
    return x->index < y->index ? -1 : x->index > y->index;
}

/* Sort `n` ranks (a merge sort through `tmp`, n long: stable, n log n
 * for a desktop with thousands of icons; the library has no qsort). */
static void ranks_sort(struct rank *r, struct rank *tmp, size_t n)
{
    for (size_t width = 1; width < n; width *= 2) {
        for (size_t lo = 0; lo < n; lo += 2 * width) {
            size_t mid = lo + width < n ? lo + width : n;
            size_t hi = lo + 2 * width < n ? lo + 2 * width : n;
            size_t a = lo, b = mid, k = lo;
            while (a < mid && b < hi)
                tmp[k++] = rank_compare(&r[b], &r[a]) < 0 ? r[b++] : r[a++];
            while (a < mid)
                tmp[k++] = r[a++];
            while (b < hi)
                tmp[k++] = r[b++];
        }
        memcpy(r, tmp, n * sizeof *r);
    }
}

/* A shown icon's record from its logical position: the nearest cell (its
 * place in the reading order), and the pixel offset at 100 % unless it
 * stands exactly on that cell - then it is saved as the cell. */
static struct icon_cell cell_from_logical(int32_t lx, int32_t ly)
{
    int32_t column, row, cx, cy;
    desk_grid_nearest(&icons.grid, lx, ly, &column, &row);
    desk_grid_cell_logical(&icons.grid, column, row, &cx, &cy);
    struct icon_cell c = { .column = (int16_t)column, .row = (int16_t)row };
    if (cx != lx || cy != ly) {
        c.free = true;
        c.x = desk_grid_unscale(&icons.grid, lx);
        c.y = desk_grid_unscale(&icons.grid, ly);
    }
    return c;
}

/*
 * Free placement, "Align icons to grid" off (K1023; desk_place_free has
 * the rules): the icons with a wanted logical place (`has`, `wx`, `wy`)
 * in priority order (`order`, NULL: list order) where they want to be,
 * pulled onto the work area, moved to the nearest free cell if they
 * would overlap one placed before; the rest in the free cells. More
 * icons than room: the last cell says "N more". Fills `cells` and `at`;
 * false without memory (nothing shown then).
 */
static bool place_loose(const bool *has, const int32_t *wx, const int32_t *wy,
                        const size_t *order, size_t n, struct icon_cell *cells,
                        struct gfx_rect *at, bool *more)
{
    long total = (long)icons.grid.columns * icons.grid.rows;
    uint8_t *scratch = malloc((size_t)total + 1);
    int32_t *ox = malloc((n + 1) * sizeof *ox), *oy = malloc((n + 1) * sizeof *oy);
    bool *shown = malloc((n + 1) * sizeof *shown);
    bool ok = scratch != NULL && ox != NULL && oy != NULL && shown != NULL;
    *more = false;
    for (size_t i = 0; i < n; i++)
        cells[i] = (struct icon_cell){ .column = -1, .row = -1 };
    if (ok) {
        bool reserve = (long)n > total;
        size_t placed = desk_place_free(&icons.grid, has, wx, wy, order, n, reserve, scratch,
                                        ox, oy, shown);
        if (placed < n && !reserve)     /* no room for all: "N more" too   */
            placed = desk_place_free(&icons.grid, has, wx, wy, order, n, true, scratch, ox,
                                     oy, shown);
        *more = placed < n;
        for (size_t i = 0; i < n; i++)
            if (shown[i]) {
                cells[i] = cell_from_logical(ox[i], oy[i]);
                at[i] = box_at(ox[i], oy[i]);
            }
    }
    free(scratch);
    free(ox);
    free(oy);
    free(shown);
    return ok;
}

/* Every shown icon's logical position now. */
static void logical_of(long index, int32_t *lx, int32_t *ly)
{
    desk_grid_from_screen(&icons.grid, icons.at[index].x, icons.at[index].y, lx, ly);
}

/*
 * Put the icons in their places for the grid as it is now (places.c):
 * saved places first, the rest around them. Once anything has a saved
 * place, icons that have none yet are saved where they landed, so they
 * stay there when more come (`save_new`); saved places are never
 * changed here - an icon whose place is off a smaller grid stands
 * elsewhere for now and goes back when the grid is big enough again.
 * K1023: with "Auto arrange" every icon flows into the grid in the
 * listing's order (the chosen sort) and nothing is saved; with "Align
 * icons to grid" off they stand at their saved pixels (place_loose).
 */
static void relayout(bool save_new)
{
    damage(grid_damage());
    free(icons.cells);
    free(icons.order);
    free(icons.at);
    icons.cells = NULL;
    icons.order = NULL;
    icons.at = NULL;
    icons.shown = 0;
    icons.more = false;
    grid_now(&icons.grid);
    icons.label_font = label_font(NULL);
    icons.columns = icons.grid.columns;
    icons.rows = icons.grid.rows;
    size_t n = icons.list.count;
    struct place_want *want = malloc((n + 1) * sizeof *want);
    struct rank *ranks = malloc(2 * (n + 1) * sizeof *ranks);  /* and the sort's */
    bool *has = malloc((n + 1) * sizeof *has);
    int32_t *wx = malloc((n + 1) * sizeof *wx), *wy = malloc((n + 1) * sizeof *wy);
    icons.cells = malloc((n + 1) * sizeof *icons.cells);
    icons.order = malloc((n + 1) * sizeof *icons.order);
    icons.at = malloc((n + 1) * sizeof *icons.at);
    bool ok = want != NULL && ranks != NULL && has != NULL && wx != NULL && wy != NULL &&
              icons.cells != NULL && icons.order != NULL && icons.at != NULL;
    bool automatic = icons.prefs.arrange == DESK_ARRANGE_AUTO;
    bool loose = !automatic && !icons.prefs.snap;
    bool any_saved = false;
    for (size_t i = 0; ok && i < n; i++) {
        if (automatic)
            want[i] = (struct place_want){ 0 };
        else
            places_want(desktop.settings, name_of((long)i), &want[i]);
        any_saved |= want[i].saved;
        has[i] = want[i].saved;
        wx[i] = wy[i] = 0;
        if (want[i].saved && want[i].free) {
            /* a free place: its pixel (at this scale), or on the grid its
             * nearest cell */
            wx[i] = desk_grid_scale(&icons.grid, want[i].x);
            wy[i] = desk_grid_scale(&icons.grid, want[i].y);
            if (!loose)
                desk_grid_nearest(&icons.grid, wx[i], wy[i], &want[i].column, &want[i].row);
        } else if (want[i].saved) {
            desk_grid_cell_logical(&icons.grid, want[i].column, want[i].row, &wx[i], &wy[i]);
        }
    }
    if (ok && loose) {
        ok = place_loose(has, wx, wy, NULL, n, icons.cells, icons.at, &icons.more);
    } else if (ok) {
        places_arrange(want, n, icons.columns, icons.rows, icons.cells, &icons.more);
        for (size_t i = 0; i < n; i++)
            if (icons.cells[i].column >= 0)
                icons.at[i] = cell_at(icons.cells[i].column, icons.cells[i].row);
    }
    if (!ok) {
        free(icons.cells);              /* no memory: no icons for now    */
        free(icons.order);
        free(icons.at);
        icons.cells = NULL;
        icons.order = NULL;
        icons.at = NULL;
        icons.more = false;
    } else {
        long k = 0;
        for (size_t i = 0; i < n; i++)
            if (icons.cells[i].column >= 0) {
                ranks[k] = (struct rank){ .index = (long)i, .column = icons.cells[i].column };
                logical_of((long)i, &ranks[k].lx, &ranks[k].ly);
                k++;
            }
        ranks_sort(ranks, ranks + n + 1, (size_t)k);
        for (long j = 0; j < k; j++)
            icons.order[j] = ranks[j].index;
        icons.shown = k;
        bool unsaved = false;
        for (size_t i = 0; i < n; i++)
            unsaved |= !want[i].saved && icons.cells[i].column >= 0;
        if (save_new && !automatic && any_saved && unsaved) {
            const char **names = all_names();
            if (names != NULL)
                places_store(desktop.settings, names, icons.cells, n, false);
            free(names);
        }
    }
    free(want);
    free(ranks);
    free(has);
    free(wx);
    free(wy);
    if (icons.focus >= 0 && !is_shown(icons.focus))
        icons.focus = -1;
    if (icons.anchor >= 0 && !is_shown(icons.anchor))
        icons.anchor = -1;
}

/* Save every shown icon's cell in `cells` (the person moved some) and
 * put them there. */
static void store_and_relayout(const struct icon_cell *cells)
{
    const char **names = all_names();
    if (names != NULL)
        places_store(desktop.settings, names, cells, icons.list.count, true);
    free(names);                        /* a failure: kept until the end   */
    relayout(false);                    /* of the session, not saved       */
}

/* K1028: a listing (sorted by name) put into the person's own order:
 * the icons with a saved rank first, by rank, then the rest in the
 * order they have (name: icons new since the last drag go at the end).
 * No memory: left by name, shown all the same. */
static void sequence_apply(struct listing *l)
{
    if (l->count < 2 || desktop.settings == NULL)
        return;
    /* The reading order's sort, reused: the rank as the "column", the
     * listing's index breaking ties (stable). */
    struct rank *r = malloc(2 * l->count * sizeof *r);
    struct item *sorted = malloc(l->count * sizeof *sorted);
    if (r != NULL && sorted != NULL) {
        for (size_t i = 0; i < l->count; i++) {
            int32_t rank;
            bool has = sequence_rank(desktop.settings, item_name(l, &l->items[i]), &rank);
            r[i] = (struct rank){ .index = (long)i, .column = has ? rank : INT32_MAX };
        }
        ranks_sort(r, r + l->count, l->count);
        for (size_t i = 0; i < l->count; i++)
            sorted[i] = l->items[r[i].index];
        memcpy(l->items, sorted, l->count * sizeof *sorted);
    }
    free(r);
    free(sorted);
}

/* Read the folder again, keeping the selection, the focus and a rename
 * by name. */
static void reload(void)
{
    if (!icons.available)
        return;
    struct listing fresh;
    memset(&fresh, 0, sizeof fresh);
    struct file_info info;
    int err = file_stat(icons.folder, &info);
    if (err == 0)
        err = listing_load(&fresh, icons.folder);
    if (err < 0) {
        /* Gone, or unreadable for now: show nothing, look again later. */
        listing_free(&fresh);
        memset(&fresh, 0, sizeof fresh);
    } else {
        listing_keep(&fresh, not_hidden, NULL);
        /* Auto arrange (K1023) flows in the chosen order; placed icons
         * are kept by name, and new ones fill the gaps in name order. */
        enum sort_key by = icons.prefs.arrange == DESK_ARRANGE_AUTO ? icons_sort_key()
                                                                    : SORT_NAME;
        listing_sort(&fresh, by, by == SORT_DATE || by == SORT_SIZE);
        if (icons.prefs.arrange == DESK_ARRANGE_AUTO && icons_order_custom())
            sequence_apply(&fresh);     /* K1028: the person's own order   */
    }
    /* Carry the selection over by name. */
    for (size_t i = 0; i < fresh.count; i++) {
        long old = index_of(item_name(&fresh, &fresh.items[i]));
        fresh.items[i].selected = old >= 0 && icons.list.items[old].selected;
    }
    char focus_name[FILE_NAME_MAX] = "";
    if (icons.focus >= 0 && icons.focus < (long)icons.list.count)
        strlcpy(focus_name, name_of(icons.focus), sizeof focus_name);
    listing_free(&icons.list);
    icons.list = fresh;
    icons.modified = err == 0 ? info.modified : 0;
    icons.read_at = 0;
    unix_time(&icons.read_at);
    icons.focus = focus_name[0] != '\0' ? index_of(focus_name) : -1;
    if (icons.anchor >= (long)icons.list.count)
        icons.anchor = -1;
    /* The places: a folder that couldn't be read saves nothing. */
    relayout(err == 0);
    if (icons.renaming) {
        icons.rename_index = index_of(icons.rename_from);
        if (!is_shown(icons.rename_index))
            icons.renaming = icons.rename_selecting = false;   /* it went away */
    }
    if (icons.select_after[0] != '\0') {
        long i = index_of(icons.select_after);
        if (i >= 0) {
            for (size_t k = 0; k < icons.list.count; k++)
                icons.list.items[k].selected = (long)k == i;
            icons.focus = icons.anchor = is_shown(i) ? i : -1;
            if (icons.rename_after && is_shown(i))
                rename_open(i);
        }
        icons.select_after[0] = '\0';
        icons.rename_after = false;
    }
    icons.drop_known = false;
    if (icons.drag_index >= 0)          /* the indexes changed             */
        icons.drag_index = index_of(icons.drag_name);
}

/* The work area changed size (a screen of another size, the other
 * layout): the icons into the new grid. */
static void grid_check(void)
{
    struct desk_grid g;
    grid_now(&g);
    if (icons.available && !desk_grid_same(&g, &icons.grid))
        relayout(true);
}

/* Save the icons' places as they stand now (every shown one) and lay
 * them out again. */
static void store_current(void)
{
    size_t n = icons.list.count;
    struct icon_cell *cells = icons.cells != NULL ? malloc((n + 1) * sizeof *cells) : NULL;
    if (cells == NULL)
        return;
    memcpy(cells, icons.cells, n * sizeof *cells);
    store_and_relayout(cells);
    free(cells);
}

/*
 * K1023: use the person's layout choices `next` (from desktop.conf, or
 * the View menu). Switching is safe, as in Windows:
 *   to Auto arrange      the icons flow in the chosen sort order; their
 *                        saved places are left in the file, unused
 *   back to free         they stay where Auto arrange put them: those
 *                        places are saved (the old ones replaced)
 *   Align to grid on     every free icon snaps to its nearest cell (two
 *                        on one: the next free cell), and that is saved
 *   Align to grid off    they stay at their cells' pixels
 *   size, corner, margins, gaps (and the screen, the scale)
 *                        laid out again; a free icon off the work area
 *                        is pulled onto it, one that would overlap
 *                        another goes to the nearest free cell - shown
 *                        so, its saved place kept until the person moves
 *                        something (as for a smaller screen)
 */
static void prefs_apply(const struct desk_icon_prefs *next)
{
    struct desk_icon_prefs was = icons.prefs;
    icons.prefs = *next;
    icons.prefs_read = true;
    if (!icons.available)
        return;
    bool to_free = was.arrange == DESK_ARRANGE_AUTO && next->arrange == DESK_ARRANGE_FREE;
    bool to_auto = was.arrange == DESK_ARRANGE_FREE && next->arrange == DESK_ARRANGE_AUTO;
    bool snapping = next->arrange == DESK_ARRANGE_FREE && next->snap && !to_free &&
                    !(was.arrange == DESK_ARRANGE_FREE && was.snap);
    if (to_free && icons.cells != NULL && !icons.scene) {
        /* where Auto arrange put them, saved as the free places (the
         * listing is still in that order) */
        const char **names = all_names();
        if (names != NULL)
            places_store(desktop.settings, names, icons.cells, icons.list.count, true);
        free(names);
    }
    if (to_free || to_auto) {
        reload();                       /* the listing's order follows the mode */
        return;
    }
    relayout(true);
    if (snapping && !icons.scene)
        store_current();                /* snapped: that is where they are now */
}

void icons_settings_changed(void)
{
    struct desk_icon_prefs next;
    desk_icon_prefs_load(desktop.settings, &next);
    prefs_apply(&next);
}

const struct desk_icon_prefs *icons_prefs(void)
{
    if (!icons.prefs_read) {
        desk_icon_prefs_load(desktop.settings, &icons.prefs);
        icons.prefs_read = true;
    }
    return &icons.prefs;
}

/* The View menu's switches: written to desktop.conf and used at once
 * (a file that can't be saved: used for this session, and said). */
static void prefs_save_and_apply(const struct desk_icon_prefs *next)
{
    int err = desktop.settings == NULL ? -ENOENT : desk_icon_prefs_write(desktop.settings, next);
    if (err == 0)
        err = settings_save(desktop.settings);
    if (err < 0) {
        char text[160];
        snprintf(text, sizeof text, "The icons' layout couldn't be saved (%s): it is used "
                 "until you log off.", error_name(err));
        message_box("Desktop", text, "info");
    }
    prefs_apply(next);
}

void icons_set_arrange(bool automatic)
{
    struct desk_icon_prefs next = *icons_prefs();
    next.arrange = automatic ? DESK_ARRANGE_AUTO : DESK_ARRANGE_FREE;
    if (next.arrange != icons.prefs.arrange)
        prefs_save_and_apply(&next);
}

void icons_set_snap(bool snap)
{
    struct desk_icon_prefs next = *icons_prefs();
    next.snap = snap;
    if (next.snap != icons.prefs.snap)
        prefs_save_and_apply(&next);
}

void icons_set_size(enum desk_icon_size size)
{
    struct desk_icon_prefs next = *icons_prefs();
    if ((unsigned)size >= DESK_ICON_SIZES || size == next.size)
        return;
    next.size = size;
    prefs_save_and_apply(&next);
}

void icons_init(void)
{
    desk_icon_prefs_load(desktop.settings, &icons.prefs);
    icons.prefs_read = true;
    icons.available = desktop_folder(icons.folder, true) == 0;
    if (!icons.available) {
        listing_free(&icons.list);
        memset(&icons.list, 0, sizeof icons.list);
        free(icons.cells);
        free(icons.order);
        free(icons.at);
        icons.cells = NULL;
        icons.order = NULL;
        icons.at = NULL;
        icons.shown = 0;
        icons.more = false;
        return;
    }
    reload();
    icons.next_poll = desktop.now + POLL_MS;
}

/* The shell scene's pictures of the desktop menus: a Desktop folder with
 * nothing in it, so the menus show as they do for a person, whatever the
 * test machine's folders and clipboard hold. Off: back to none. */
void icons_scene(bool on)
{
    listing_free(&icons.list);
    memset(&icons.list, 0, sizeof icons.list);
    icons.shown = 0;
    icons.more = false;
    icons.scene = on;
    icons.available = on;
    strlcpy(icons.folder, on ? "/tmp/desktop-scene" : "", sizeof icons.folder);
}

/* The shell scene's pictures of the icons' layouts (K1023): the icons
 * of a real folder of the scene's own, laid out with desktop.settings's
 * choices; NULL: none again. */
void icons_scene_at(const char *folder)
{
    icons_scene(false);
    if (folder == NULL)
        return;
    strlcpy(icons.folder, folder, sizeof icons.folder);
    icons.available = true;
    desk_icon_prefs_load(desktop.settings, &icons.prefs);
    icons.prefs_read = true;
    reload();
}

const char *icons_folder(void)
{
    return icons.available ? icons.folder : NULL;
}

bool icons_available(void)
{
    return icons.available;
}

/* ------------------------------------------------------ the copies (jobs.c) -- */

/* A job finished: its box goes, and what went wrong is said (not for
 * one called off before it started: nothing happened). */
/* A job's words: its title, what was done, what it does, what it is. */
static const char *job_title(const struct desk_job *j)
{
    return j->trash ? "Delete" : j->move ? "Move" : "Copy";
}

static const char *job_done(const struct desk_job *j)
{
    return j->trash ? "went to the Trash" : j->move ? "were moved" : "were copied";
}

static const char *job_doing(const struct desk_job *j)
{
    return j->trash ? "Moving to the Trash" : j->move ? "Moving" : "Copying";
}

static void job_finish(struct desk_job *j)
{
    if (j->box != 0 && j->box != UINT32_MAX)
        dialog_close_id(j->box);
    if (j->move && !j->trash && j->clip_clear && j->report.failures == 0 && !j->report.cancelled &&
        j->waiting == 0 && !j->paused)
        clipboard_clear(j->clip_sequence);
    const struct op_report *r = &j->report;
    /* Some of it waits for the person (a taken name, a file that failed),
     * or the job paused: Transfers has it (TR4). */
    if ((j->waiting > 0 || j->paused) && r->failures == 0 && !r->cancelled) {
        char text[300];
        if (j->paused)
            snprintf(text, sizeof text, "The %s paused: %.120s.\n\nIt goes on from Transfers.",
                     j->trash ? "move to the Trash" : j->move ? "move" : "copy",
                     j->paused_why);
        else
            snprintf(text, sizeof text, "%u of %lu items %s; %u wait%s for you in Transfers "
                     "(a name that is taken, or a file that couldn't be done).", r->items,
                     (unsigned long)j->count, job_done(j),
                     j->waiting, j->waiting == 1 ? "s" : "");
        message_box(job_title(j), text, "info");
        transfers_open_window();
    } else if ((r->failures > 0 || r->cancelled) && j->started) {
        char text[400];
        size_t n = (size_t)snprintf(text, sizeof text, "%s %u of %lu items %s.",
                                    r->cancelled ? "Cancelled:" : "Not everything went:",
                                    r->items, (unsigned long)j->count, job_done(j));
        for (int i = 0; i < REPORT_LINES && n < sizeof text; i++)
            if (r->lines[i][0] != '\0')
                n += (size_t)snprintf(text + n, sizeof text - n, "\n\n%s", r->lines[i]);
        message_box(job_title(j), text, "info");
    }
    jobs_free(j);
    reload();
}

/* A job's box: what it does now, its bar and its counts (dialogs.c
 * draws them; progress_set makes the names safe to show).
 *   line    the action and the item worked on: the file or folder
 *           transferk names (jobs_current_name, from its TX_FILES list);
 *           while it can't be told (transferk is still listing the items,
 *           or the name wasn't on its first page), the first item given
 *           "and the rest" - what the person picked, never a guess at a
 *           file.
 *   bar     by bytes once transferk knows them all (`counted`: its walk
 *           is over), else by items; before that not known (an empty
 *           bar, said so), never a made-up share.
 *   detail  "3 of 12 items - 1.2 MB of 4.0 MB".
 * A waiting job says it waits, with an empty bar. */
struct job_box {
    char line[PROGRESS_LINE_MAX];
    char detail[160];
    struct progress_info info;
};

static void job_info(struct desk_job *j, struct job_box *b)
{
    b->info = (struct progress_info){ .line = b->line, .detail = b->detail, .permille = -1 };
    if (!j->started) {
        size_t ahead = jobs_waiting_before(j);
        snprintf(b->line, sizeof b->line, "Waiting for its turn");
        if (ahead == 0)
            snprintf(b->detail, sizeof b->detail, "Another copy to the desktop goes first");
        else
            snprintf(b->detail, sizeof b->detail, "Another copy goes first, and %lu more "
                     "wait%s", (unsigned long)ahead, ahead == 1 ? "s" : "");
        return;
    }
    char name[FILE_NAME_MAX];
    jobs_current_name(j, name, sizeof name);
    if (name[0] != '\0')
        snprintf(b->line, sizeof b->line, "%s %s", job_doing(j), name);
    else
        snprintf(b->line, sizeof b->line, "%s %s%s", job_doing(j), path_name(j->paths[0]),
                 j->count > 1 ? " and the rest" : "");
    uint32_t done = __atomic_load_n(&j->items_done, __ATOMIC_ACQUIRE);
    uint32_t total = __atomic_load_n(&j->items_total, __ATOMIC_ACQUIRE);
    uint64_t bytes = __atomic_load_n(&j->bytes_done, __ATOMIC_ACQUIRE);
    uint64_t bytes_total = __atomic_load_n(&j->bytes_total, __ATOMIC_ACQUIRE);
    bool counted = __atomic_load_n(&j->counted, __ATOMIC_ACQUIRE) != 0;
    /* Bytes alone are enough for the bar (one big file: its byte count
     * is known before any item ends). */
    if (!counted || (total == 0 && bytes_total == 0)) {
        snprintf(b->detail, sizeof b->detail, total == 0 ? "Getting the list of items ready"
                 : "Getting the list of items ready: %u so far", total);
        return;
    }
    if (done > total)
        done = total;                   /* (transferk's counts: never trusted past this) */
    if (bytes_total > 0) {
        if (bytes > bytes_total)
            bytes = bytes_total;
        /* (bytes * 1000 can't overflow below 2^54 bytes; above, by the share) */
        b->info.permille = bytes_total < (1ull << 54)
                           ? (int32_t)(bytes * 1000 / bytes_total)
                           : (int32_t)(bytes / (bytes_total / 1000));
        char have[32], all[32];
        format_size(bytes, have, sizeof have);
        format_size(bytes_total, all, sizeof all);
        if (total == 0)                 /* (no count yet: the bytes alone) */
            snprintf(b->detail, sizeof b->detail, "%s of %s", have, all);
        else
            snprintf(b->detail, sizeof b->detail, "%u of %u items - %s of %s", done, total,
                     have, all);
    } else {
        b->info.permille = (int32_t)((uint64_t)done * 1000 / total);
        snprintf(b->detail, sizeof b->detail, "%u of %u items", done, total);
    }
}

static const char *job_box_title(const struct desk_job *j)
{
    return j->trash ? "Moving to the Trash" : j->move ? "Moving to the desktop"
                                                     : "Copying to the desktop";
}

/* Finished jobs are handed back; each running or waiting job gets its box
 * once it has taken JOB_BOX_MS (a waiting one too, so that it can be
 * called off), kept up to date; closing the box (Cancel, X, Esc) cancels
 * the job. No room for a box (too many dialogs open): asked again at the
 * next tick. */
static void job_tick(void)
{
    struct desk_job *done;
    while ((done = jobs_poll()) != NULL)
        job_finish(done);
    for (struct desk_job *j = jobs_first(); j != NULL; j = j->next) {
        if (j->box == UINT32_MAX)
            continue;                   /* closed: it is stopping          */
        if (j->box == 0 && desktop.now - j->added < JOB_BOX_MS)
            continue;
        struct job_box b;
        job_info(j, &b);
        if (j->box == 0) {
            j->box = progress_box_open(job_box_title(j), &b.info);
        } else if (window_find(j->box) == NULL) {
            jobs_cancel(j);             /* closed: stop                    */
            j->box = UINT32_MAX;
        } else {
            progress_box_update(j->box, &b.info);
        }
    }
}

uint64_t icons_tick(void)
{
    job_tick();
    if (!icons.available)
        return jobs_busy() ? JOB_POLL_MS : UINT64_MAX;
    grid_check();
    if (desktop.now >= icons.next_poll) {
        icons.next_poll = desk_beat_after(POLL_MS); /* on the desktop's beat */
        struct file_info info;
        int64_t now = 0;
        unix_time(&now);
        int err = file_stat(icons.folder, &info);
        /* Changed - or perhaps changed within the seconds it was read
         * in, which the time alone can't tell: read it again then. */
        if (err < 0 || info.modified != icons.modified ||
            folder_time_unsure(icons.modified, icons.read_at, now))
            reload();
    }
    uint64_t wait = icons.next_poll - desktop.now;
    if (jobs_busy() && wait > JOB_POLL_MS)
        wait = JOB_POLL_MS;
    return wait;
}

/* ------------------------------------------------------------ drawing -- */

/*
 * An icon's picture at `px` (K1023): the 48 and 32 point ones as loaded
 * (app_icons.c makes them, the 32 by averaging), any other size scaled
 * once from the 48 one, smoothly, and kept - one entry per picture, all
 * dropped when the size changes. The pictures are 48 x 48 files today, so
 * Large and Extra large are enlarged from those (K1027: bigger source
 * pictures). Without memory: the 48 one, drawn centred.
 */
#define SIZED_MAX 48
static struct {
    const struct app_icon *icon;
    struct gfx_surface     picture;
} sized[SIZED_MAX];
static int sized_count;
static int32_t sized_px;

static void sized_drop(void)
{
    for (int i = 0; i < sized_count; i++)
        gfx_surface_free(&sized[i].picture);
    sized_count = 0;
}

static const struct gfx_surface *picture_at(const struct app_icon *a, int32_t px)
{
    if (px == a->large.width)
        return &a->large;
    if (px == a->medium.width)
        return &a->medium;
    if (px != sized_px) {
        sized_drop();
        sized_px = px;
    }
    for (int i = 0; i < sized_count; i++)
        if (sized[i].icon == a)
            return &sized[i].picture;
    if (sized_count == SIZED_MAX)
        sized_drop();                   /* (more kinds than this: start over) */
    struct gfx_surface *p = &sized[sized_count].picture;
    if (px < 1 || px > 512 || gfx_surface_alloc(p, px, px) < 0)
        return &a->large;
    gfx_blit_scaled(p, gfx_surface_rect(p), &a->large, gfx_surface_rect(&a->large),
                    GFX_SCALE_SMOOTH);
    sized[sized_count++].icon = a;
    return p;
}

/* Draw `picture` with its top left at (x, y) in a px-sized square (the
 * fallback 48 one centred in it). */
static void draw_picture(struct gfx_surface *s, const struct app_icon *a, int32_t x, int32_t y,
                         int32_t px, uint8_t alpha)
{
    const struct gfx_surface *p = picture_at(a, px);
    gfx_blend(s, x + (px - p->width) / 2, y + (px - p->height) / 2, p, gfx_surface_rect(p),
              alpha);
}

static void draw_label(struct gfx_surface *s, long index, struct gfx_rect cell)
{
    const struct gfx_font *font = icons.label_font != NULL ? icons.label_font : desktop.font;
    const char *name = name_of(index);
    char shown[FILE_NAME_MAX];
    if (icons.list.items[index].kind == KIND_SHORTCUT) {
        shortcut_display_name(name, shown, sizeof shown);  /* without ".kshortcut" */
        name = shown;
    }
    size_t length = strlen(name), next = 0;
    int32_t cell_w = icons.grid.cell_w;
    int32_t width = cell_w - 6, y = cell.y + icons.grid.label_top;
    for (int line = 0; line < 2 && length > 0; line++) {
        size_t n = line == 1 ? length : gfx_text_line(font, name, length, width, &next);
        if (line == 1 || n >= length) {
            /* The last line: what is left, cut with "..." if too long. */
            int32_t w = gfx_text_width_n(font, name, length);
            int32_t x = cell.x + (cell_w - (w < width ? w : width)) / 2;
            char rest[FILE_NAME_MAX];
            strlcpy(rest, name, length + 1 < sizeof rest ? length + 1 : sizeof rest);
            gfx_draw_text_fit(s, font, x + 1, y + 1, rest, width, gfx_rgba(0, 0, 0, 0xC0));
            gfx_draw_text_fit(s, font, x, y, rest, width, TEXT_LIGHT);
            break;
        }
        int32_t w = gfx_text_width_n(font, name, n);
        int32_t x = cell.x + (cell_w - w) / 2;
        gfx_draw_text_n(s, font, x + 1, y + 1, name, n, gfx_rgba(0, 0, 0, 0xC0));
        gfx_draw_text_n(s, font, x, y, name, n, TEXT_LIGHT);
        name += next;
        length -= next;
        y += font->line_height;
    }
}

/* The in-place rename: the shared one-line field (look_field draws it,
 * look_field_offset places clicks the same way), on a solid ground so it
 * reads on any wallpaper. */
static void draw_rename(struct gfx_surface *s, long index)
{
    struct gfx_rect r = rename_rect(index);
    gfx_fill_round_rect(s, r, LOOK_RADIUS, LOOK_EDITOR);
    look_edit_draw(s, r, &icons.box, NULL, LOOK_FOCUS);
}

/* "N more": the icons that don't fit, said in the last cell; a click
 * there opens the folder in Files. */
static void draw_more(struct gfx_surface *s)
{
    struct gfx_rect cell = more_rect();
    if (!gfx_rect_overlaps(gfx_rect_inset(cell, 8), s->clip))
        return;
    const struct desk_grid *g = &icons.grid;
    draw_picture(s, icon_get("folder"), cell.x + (g->cell_w - g->icon) / 2, cell.y + g->pad_top,
                 g->icon, 0xA0);
    char lines[2][40];
    snprintf(lines[0], sizeof lines[0], "%ld more",
             (long)icons.list.count - icons.shown);
    strlcpy(lines[1], "open in Files", sizeof lines[1]);
    int32_t y = cell.y + g->label_top;
    const struct gfx_font *font = icons.label_font != NULL ? icons.label_font : desktop.font;
    for (int i = 0; i < 2; i++, y += font->line_height) {
        int32_t w = gfx_text_width(font, lines[i]);
        int32_t x = cell.x + (g->cell_w - w) / 2;
        gfx_draw_text(s, font, x + 1, y + 1, lines[i], gfx_rgba(0, 0, 0, 0xC0));
        gfx_draw_text(s, font, x, y, lines[i], TEXT_LIGHT);
    }
}

static void open_in_files(void)
{
    const char *argv[] = { "files", icons.folder };
    if (program_launch_argv("files", argv, 2) < 0)
        message_box("Desktop", "Files couldn't be opened.", "info");
}

void icons_draw(struct gfx_surface *s)
{
    grid_check();                       /* the layout may have just changed */
    if (icons.more)
        draw_more(s);
    for (long k = 0; k < icons.shown; k++) {
        long i = icons.order[k];
        struct gfx_rect cell = cell_rect(i);
        if (!gfx_rect_overlaps(gfx_rect_inset(cell, 8), s->clip))
            continue;
        const struct item *it = &icons.list.items[i];
        struct gfx_rect inner = gfx_rect_inset(cell, -2);
        if (it->selected)
            gfx_fill_round_rect(s, inner, 4, gfx_rgba(0x2D, 0x7D, 0xD2, 0x90));
        if (i == icons.drop_index)
            gfx_fill_round_rect(s, inner, 4, gfx_rgba(0xFF, 0xFF, 0xFF, 0x50));
        if (i == icons.focus && window_active() == NULL && !it->selected)
            gfx_draw_round_rect(s, inner, 4, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x80));
        const struct desk_grid *g = &icons.grid;
        int32_t ix = cell.x + (g->cell_w - g->icon) / 2, iy = cell.y + g->pad_top;
        draw_picture(s, icon_get(kind_icon_name(item_icon_kind(it))), ix, iy, g->icon, 255);
        if (it->kind == KIND_SHORTCUT) {
            /* The shortcut mark, as Files shows it (fileops). */
            int32_t b = SHORTCUT_BADGE_PX(g->icon);
            shortcut_badge_draw(s, ix, iy + g->icon - b, b, look.accent);
        }
        if (!icons.renaming || i != icons.rename_index)
            draw_label(s, i, cell);
    }
    /* The rename box last: it is wider than its cell, over the next ones. */
    if (icons.renaming && is_shown(icons.rename_index) &&
        gfx_rect_overlaps(rename_rect(icons.rename_index), s->clip))
        draw_rename(s, icons.rename_index);
    if (!gfx_rect_empty(icons.band)) {
        gfx_fill_rect(s, icons.band, gfx_rgba(0x2D, 0x7D, 0xD2, 0x40));
        gfx_draw_round_rect(s, icons.band, 0, 1, gfx_rgba(0x5A, 0xA0, 0xF0, 0xE0));
    }
}

/* ---------------------------------------------------------- selection -- */

static void select_only(long index)
{
    for (size_t i = 0; i < icons.list.count; i++) {
        bool on = (long)i == index;
        if (icons.list.items[i].selected != on) {
            icons.list.items[i].selected = on;
            damage_icon((long)i);
        }
    }
    damage_icon(icons.focus);
    icons.focus = index;
    damage_icon(index);
}

/* Select the icons from `from` to `to` in reading order (column by
 * column, as they stand). */
static void select_range(long from, long to, bool add)
{
    long a = rank_of(from < 0 ? to : from), b = rank_of(to);
    bool *in = calloc(icons.list.count + 1, sizeof *in);
    if (b < 0 || in == NULL) {
        free(in);
        return;
    }
    if (a < 0)
        a = b;
    for (long k = a < b ? a : b; k <= (a < b ? b : a); k++)
        in[icons.order[k]] = true;
    for (long i = 0; i < (long)icons.list.count; i++) {
        bool on = in[i] || (add && icons.list.items[i].selected);
        if (icons.list.items[i].selected != on) {
            icons.list.items[i].selected = on;
            damage_icon(i);
        }
    }
    free(in);
    damage_icon(icons.focus);
    icons.focus = to;
    damage_icon(to);
}

/* The selected items' paths (malloc'd array of FILE_PATH_MAX each), or
 * NULL when none / no memory. */
static char (*selected_paths(size_t *count))[FILE_PATH_MAX]
{
    *count = selected_count();
    if (*count == 0)
        return NULL;
    char (*paths)[FILE_PATH_MAX] = malloc(*count * FILE_PATH_MAX);
    if (paths == NULL)
        return NULL;
    size_t n = 0;
    for (size_t i = 0; i < icons.list.count; i++)
        if (icons.list.items[i].selected && path_of((long)i, paths[n]) == 0)
            n++;
    *count = n;
    return paths;
}

/* ------------------------------------------------------------ actions -- */

static void open_index(long index)
{
    char path[FILE_PATH_MAX];
    if (index < 0 || path_of(index, path) < 0)
        return;
    int err;
    const struct item *it = &icons.list.items[index];
    enum item_kind kind = (enum item_kind)it->kind;
    if (kind == KIND_SHORTCUT) {
        /* Its target, opened as the target itself would be. */
        char target[FILE_PATH_MAX];
        target[0] = '\0';
        err = shortcut_resolve(path, target, &kind);
        if (err < 0) {
            char shown[FILE_NAME_MAX], text[FILE_NAME_MAX + FILE_PATH_MAX + 200];
            shortcut_display_name(name_of(index), shown, sizeof shown);
            if (err == -ENOENT)
                snprintf(text, sizeof text, "The shortcut \"%s\" leads to %s, which isn't "
                         "there any more. It may have been moved, renamed or deleted, or its "
                         "disk isn't connected. To remove the shortcut, select it and press "
                         "Delete.", shown, target);
            else
                snprintf(text, sizeof text, "\"%s\" isn't a shortcut Kovalen can read. It is "
                         "left as it is.", shown);
            message_box(err == -ENOENT ? "Shortcut target missing" : "Can't open shortcut",
                        text, "info");
            return;
        }
        strlcpy(path, target, sizeof path);
    }
    if (kind == KIND_FOLDER) {
        const char *argv[] = { "files", path };
        err = program_launch_argv("files", argv, 2);
    } else {
        /* the person's default app for the type (fileops' default_apps.c) */
        struct open_command cmd;
        open_command_for(path, kind, &cmd);
        if (cmd.runs_itself) {
            const char *argv[] = { path_name(path) };
            err = program_launch_argv(path, argv, 1);
        } else if (cmd.flag != NULL) {
            const char *argv[] = { cmd.program, cmd.flag, path };
            err = program_launch_argv(cmd.program, argv, 3);
        } else {
            const char *argv[] = { cmd.program, path };
            err = program_launch_argv(cmd.program, argv, 2);
        }
        if (err == 0 && cmd.fell_back) {
            const struct default_type_info *t = default_type_info(cmd.type);
            char text[200];
            snprintf(text, sizeof text, "Your default app for %s can't be used now, so it "
                     "was opened with %s. Settings > Apps > Default apps says why.",
                     t != NULL ? t->title : "this file",
                     t != NULL ? t->builtin_title : "Notepad");
            message_box("Default app", text, "info");
        }
    }
    if (err < 0) {
        char text[FILE_NAME_MAX + 80];
        snprintf(text, sizeof text, "\"%s\" couldn't be opened: %s.", name_of(index),
                 error_name(err));
        message_box("Open", text, "info");
    }
}

static void open_selected(void)
{
    int opened = 0;
    for (size_t i = 0; i < icons.list.count && opened < 8; i++)
        if (icons.list.items[i].selected) {
            open_index((long)i);
            opened++;                   /* eight windows at once is plenty */
        }
}

static void properties_of(long index)
{
    char path[FILE_PATH_MAX];
    if (index < 0 || path_of(index, path) < 0)
        return;
    const char *argv[] = { "files", "--properties", path };
    if (program_launch_argv("files", argv, 3) < 0)
        message_box("Properties", "The Properties window couldn't be opened.", "info");
}

/* Make "New folder" / "New text file.txt" in `dir` under the first free
 * name ("New folder (2)"...), as Files names them. 0 and its path, or an
 * error. Also used by the self-test. */
static int create_new_item(const char *dir, bool folder, char *out)
{
    const char *base = folder ? "New folder" : "New text file.txt";
    int err = free_destination(dir, base, folder, false, out);
    if (err < 0)
        return err;
    if (folder)
        return dir_create(out);
    /* EXCLUSIVE: a file that appeared meanwhile is never replaced. */
    int h = file_open(out, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
    return h < 0 ? h : handle_close(h);
}

void icons_new_item(bool folder)
{
    if (!icons.available)
        return;
    char path[FILE_PATH_MAX];
    int err = create_new_item(icons.folder, folder, path);
    if (err < 0) {
        char text[200];
        snprintf(text, sizeof text, "The new %s couldn't be made on the desktop: %s.",
                 folder ? "folder" : "file", error_name(err));
        message_box(folder ? "New folder" : "New text file", text, "info");
        return;
    }
    windows_focus_desktop();
    strlcpy(icons.select_after, path_name(path), sizeof icons.select_after);
    icons.rename_after = true;
    reload();
}

/* Remove spaces around a typed name (in place). */
static char *trim(char *text)
{
    while (*text == ' ')
        text++;
    size_t n = strlen(text);
    while (n > 0 && text[n - 1] == ' ')
        text[--n] = '\0';
    return text;
}

/* The same name but for upper and lower case (ASCII letters). */
static bool same_letters(const char *a, const char *b)
{
    for (;; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        char y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y)
            return false;
        if (x == '\0')
            return true;
    }
}

static void rename_start(long index)
{
    if (!is_shown(index))
        return;
    rename_open(index);
    damage(gfx_rect_inset(rename_rect(index), 8));
}

static void rename_stop(void)
{
    if (!icons.renaming)
        return;
    icons.renaming = icons.rename_selecting = false;
    damage(gfx_rect_inset(rename_rect(icons.rename_index), 8));
    damage_icon(icons.rename_index);
}

/* Rename `from_name` in `folder` to `name` (trimmed; "" or the same name
 * changes nothing). NULL when done, else why not. Also the self-test's. */
static const char *rename_in(const char *folder, const char *from_name, const char *name)
{
    if (name[0] == '\0' || strcmp(name, from_name) == 0)
        return NULL;
    const char *problem = name_problem(name);
    char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
    if (problem == NULL && (path_join(folder, from_name, from) < 0 ||
                            path_join(folder, name, to) < 0))
        problem = "That name makes the path too long.";
    struct file_info info;
    /* The same name in other letters ("notes" -> "Notes") is a rename on
     * FAT too; any other existing name is not replaced. */
    if (problem == NULL && file_lstat(to, &info) == 0 && !same_letters(name, from_name))
        problem = "There is already a file or folder with that name.";
    if (problem == NULL) {
        int err = file_rename(from, to);
        if (err < 0)
            problem = error_name(err);
    }
    return problem;
}

/* Keep the typed name. False (and still renaming) if it can't be used. */
static bool rename_commit(void)
{
    if (!icons.renaming)
        return true;
    char typed[FILE_NAME_MAX];
    strlcpy(typed, icons.box.text, sizeof typed);
    char *name = trim(typed);
    char with[FILE_NAME_MAX];
    /* A shortcut stays one: its hidden extension goes back on. */
    if (shortcut_rename_name(icons.rename_from, name, with, sizeof with) == 0)
        name = with;
    bool changes = name[0] != '\0' && strcmp(name, icons.rename_from) != 0;
    const char *problem = rename_in(icons.folder, icons.rename_from, name);
    if (problem != NULL) {
        char text[FILE_NAME_MAX + 200];
        snprintf(text, sizeof text, "\"%s\" couldn't be renamed: %s", icons.rename_from,
                 problem);
        icons.rename_selecting = false;
        message_box("Rename", text, "info");
        return false;
    }
    rename_stop();
    if (changes) {
        places_rename(desktop.settings, icons.rename_from, name);   /* it stays put */
        sequence_rename(desktop.settings, icons.rename_from, name); /* K1028: its rank too */
        strlcpy(icons.select_after, name, sizeof icons.select_after);
        reload();
    }
    return true;
}

/* A key in the rename box: Enter keeps the name, Esc doesn't, the rest
 * edits it as any one-line field (look/edit.h): typing replaces the
 * selection - at the start the name without its extension, as Windows
 * does - Shift+arrows select, Ctrl+A, C, X, V. */
static void rename_key(const struct input_event *e)
{
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
        rename_commit();
        return;
    }
    if (e->key == KEY_ESCAPE) {
        rename_stop();
        return;
    }
    if (look_edit_key(&icons.box, e))
        damage(gfx_rect_inset(rename_rect(icons.rename_index), 8));
}

/* Delete: to the Trash, as Files does - by transferk, the Trash's only
 * writer (two writers could pick one free name there: TR4 review). A
 * job of jobs.c, on a worker, started at once (transferk runs Trash jobs
 * beside a copy); the icons go when it ends (job_finish reloads). */
static void trash_selected(void)
{
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    const char **list = malloc(count * sizeof *list);
    struct desk_job *j = NULL;
    if (list != NULL) {
        for (size_t i = 0; i < count; i++)
            list[i] = paths[i];
        j = jobs_add_trash(list, count);
    }
    free(list);
    free(paths);
    if (j == NULL)
        message_box("Delete", "Not enough memory to move them to the Trash.", "info");
    else
        j->added = desktop.now;
}

static void clipboard_set(bool cut)
{
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    const char **list = malloc(count * sizeof *list);
    int err = -ENOMEM;
    if (list != NULL) {
        for (size_t i = 0; i < count; i++)
            list[i] = paths[i];
        err = clipboard_put_files(list, count, cut, NULL);
        free(list);
    }
    free(paths);
    if (err < 0)
        message_box(cut ? "Cut" : "Copy", "The selection couldn't be put on the clipboard.",
                    "info");
}

bool icons_can_paste(void)
{
    if (icons.scene)
        return true;                    /* the pictures don't hang on the clipboard */
    return icons.available && clipboard_has(CLIPBOARD_FILES);
}

/* Check `paths` for a copy (or move) into `dest` on this thread, then
 * make it a job (jobs.c: it starts at once, or waits its turn). Refusals
 * are said at once. The job, or NULL. */
static struct desk_job *transfer(const char *const *paths, size_t count, const char *dest,
                                 bool move, const char *what)
{
    char why[REPORT_LINE_MAX];
    if (drop_problem(paths, count, dest, move ? DROP_MOVE : DROP_COPY, why, sizeof why) != NULL) {
        message_box(what, why, "info");
        return NULL;
    }
    /* The person's choice for a name that is taken, read now (TR4). */
    bool rename = system_name_clash_load() == SYSTEM_CLASH_RENAME;
    struct desk_job *j = jobs_add(paths, count, dest, move, rename, system_verify_copies_load());
    if (j == NULL) {
        message_box(what, "There isn't enough memory to start the copy.", "info");
        return NULL;
    }
    j->added = desktop.now;
    return j;
}

void icons_paste(void)
{
    if (!icons.available)
        return;
    struct clipboard_files f;
    if (clipboard_get_files(&f) < 0 || f.count == 0)
        return;
    struct desk_job *j = transfer((const char *const *)f.paths, f.count, icons.folder, f.cut,
                                  "Paste");
    if (j != NULL && f.cut) {
        j->clip_clear = true;           /* moved: off the clipboard after */
        j->clip_sequence = f.sequence;
    }
    clipboard_files_free(&f);
}

/* "Create shortcut" on desktop icons: a shortcut to each, on the desktop
 * beside it ("Projects (2)" when the name is taken; fileops/shortcut.c).
 * A shortcut's shortcut leads to the same target - no chains. */
static void shortcuts_of_selected(void)
{
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    int first_error = 0;
    char made[FILE_PATH_MAX] = "";
    for (size_t i = 0; i < count; i++) {
        char target[FILE_PATH_MAX];
        strlcpy(target, paths[i], sizeof target);
        int err = 0;
        if (name_is_shortcut(path_name(target))) {
            struct shortcut sc;
            err = shortcut_read(target, &sc);
            if (err == 0)
                strlcpy(target, sc.target, sizeof target);
        }
        if (err == 0)
            err = shortcut_create(icons.folder, target, made, sizeof made);
        if (err < 0 && first_error == 0)
            first_error = err;
    }
    free(paths);
    if (made[0] != '\0') {
        strlcpy(icons.select_after, path_name(made), sizeof icons.select_after);
        reload();
    }
    if (first_error < 0) {
        char text[200];
        snprintf(text, sizeof text, "Not every shortcut could be made: %s.",
                 error_name(first_error));
        message_box("Create shortcut", text, "info");
    }
}

/* ------------------------------------------------------ the icon menu -- */

/* The right-click menu of the selected icons (the owner's design, 25
 * December 2026): a tool row (Cut, Copy, Paste into a folder, Rename,
 * Move to Trash), then Open, Open with, Compress, Copy path, Properties,
 * and the shortcut and terminal items. What `chosen` gets: */
enum { IM_NONE, IM_CUT, IM_COPY, IM_PASTE_INTO, IM_RENAME, IM_TRASH, IM_OPEN, IM_OPEN_WINDOW,
       IM_COMPRESS, IM_COPY_PATH, IM_PROPERTIES, IM_SHORTCUT, IM_TARGET, IM_TERMINAL,
       IM_WITH_DEFAULT, IM_CHOOSE_DEFAULT, IM_WITH = 100 };

/* Open with: the built-in programs that open this kind, as Files offers. */
static const char *const with_programs[] = { "notepad", "imgview", "paint", "music", "video" };
#define WITH_COUNT (sizeof with_programs / sizeof with_programs[0])
static bool with_fits(size_t k, enum item_kind kind)
{
    switch (k) {
    case 0:  return kind != KIND_FOLDER && kind != KIND_SHORTCUT;  /* Notepad: any file */
    case 1:
    case 2:  return kind == KIND_IMAGE;
    case 3:  return kind == KIND_AUDIO;
    case 4:  return kind == KIND_VIDEO && app_index_of(with_programs[k]) >= 0;
    default: return false;
    }
}

/* The selection's paths as text, one per line (Copy path). */
static void copy_paths(void)
{
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    char *text = malloc(count * FILE_PATH_MAX);
    int err = -ENOMEM;
    if (text != NULL) {
        size_t used = 0;
        for (size_t i = 0; i < count; i++) {
            size_t n = strlen(paths[i]);
            if (i > 0)
                text[used++] = '\n';
            memcpy(text + used, paths[i], n);
            used += n;
        }
        err = clipboard_put_text(text, used);
        free(text);
    }
    free(paths);
    if (err < 0)
        message_box("Copy path", "The paths couldn't be put on the clipboard.", "info");
}

/* Compress: Kondensar's window, with the selection (as Files starts it). */
static void compress_selected(void)
{
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    const char *argv[SPAWN_MAX_ARGS];
    size_t argc = 0, bytes = 0;
    argv[argc++] = KONDENSAR_APP;
    argv[argc++] = "--compress";
    bool fits = count + argc <= SPAWN_MAX_ARGS;
    for (size_t k = 0; k < count && fits; k++) {
        bytes += strlen(paths[k]) + 1;
        argv[argc++] = paths[k];
    }
    if (!fits || bytes + 64 >= SPAWN_MAX_ARG_BYTES)
        message_box("Compress", "That is more than the desktop can hand to Kondensar at once. "
                    "Select fewer items, or compress them in Files.", "info");
    else if (program_launch_argv(KONDENSAR_APP, argv, argc) < 0)
        message_box("Compress", "Kondensar couldn't be started.", "info");
    free(paths);
}

/* Open target location: Files, in the folder the shortcut's target is in. */
static void open_target_location(long index)
{
    char path[FILE_PATH_MAX], folder[FILE_PATH_MAX];
    struct shortcut sc;
    struct file_info info;
    if (index < 0 || path_of(index, path) < 0)
        return;
    if (shortcut_read(path, &sc) < 0) {
        message_box("Open target location", "That shortcut can't be read, or isn't in the "
                    "shortcut format.", "info");
        return;
    }
    if (file_stat(sc.target, &info) < 0) {
        message_box("Open target location", "The shortcut leads somewhere that isn't there "
                    "any more.", "info");
        return;
    }
    path_parent(sc.target, folder);
    const char *argv[] = { "files", folder };
    if (program_launch_argv("files", argv, 2) < 0)
        message_box("Open target location", "Files couldn't be started.", "info");
}

/* Paste into the one selected folder (the tool row's Paste on a folder). */
static void paste_into_focus(void)
{
    char dest[FILE_PATH_MAX];
    struct clipboard_files f;
    if (icons.focus < 0 || path_of(icons.focus, dest) < 0 ||
        clipboard_get_files(&f) < 0)
        return;
    if (f.count > 0) {
        struct desk_job *j = transfer((const char *const *)f.paths, f.count, dest, f.cut,
                                      "Paste");
        if (j != NULL && f.cut) {
            j->clip_clear = true;
            j->clip_sequence = f.sequence;
        }
    }
    clipboard_files_free(&f);
}

static void icon_menu_chosen(int id, void *context)
{
    (void)context;
    char path[FILE_PATH_MAX];
    if (id >= IM_WITH && id < IM_WITH + (int)WITH_COUNT) {
        if (icons.focus >= 0 && path_of(icons.focus, path) == 0) {
            const char *argv[] = { with_programs[id - IM_WITH], path };
            if (program_launch_argv(argv[0], argv, 2) < 0)
                message_box("Open with", "That program couldn't be started.", "info");
        }
        return;
    }
    switch (id) {
    case IM_CUT:        clipboard_set(true); break;
    case IM_COPY:       clipboard_set(false); break;
    case IM_PASTE_INTO: paste_into_focus(); break;
    case IM_RENAME:     rename_start(icons.focus); break;
    case IM_TRASH:      trash_selected(); break;
    case IM_OPEN:       open_selected(); break;
    case IM_OPEN_WINDOW:
        if (icons.focus >= 0 && path_of(icons.focus, path) == 0) {
            const char *argv[] = { "files", path };
            if (program_launch_argv("files", argv, 2) < 0)
                message_box("Open", "Files couldn't be started.", "info");
        }
        break;
    case IM_COMPRESS:   compress_selected(); break;
    case IM_COPY_PATH:  copy_paths(); break;
    case IM_PROPERTIES: properties_of(icons.focus); break;
    case IM_SHORTCUT:   shortcuts_of_selected(); break;
    case IM_TARGET:     open_target_location(icons.focus); break;
    case IM_WITH_DEFAULT:
        if (icons.focus >= 0)
            open_index(icons.focus);    /* opens with the default (open_command_for) */
        break;
    case IM_CHOOSE_DEFAULT: {
        const char *argv[] = { "settings", "apps/defaults" };
        if (program_launch_argv("settings", argv, 2) < 0)
            message_box("Open with", "Settings couldn't be started.", "info");
        break;
    }
    case IM_TERMINAL:
        if (icons.focus >= 0 && path_of(icons.focus, path) == 0)
            app_launch(app_index_of("terminal"), path);
        break;
    default:            break;
    }
}

static void open_icon_menu(int32_t x, int32_t y)
{
    bool one = selected_count() == 1;
    long f = icons.focus >= 0 && icons.list.items[icons.focus].selected ? icons.focus : -1;
    enum item_kind kind = f >= 0 ? (enum item_kind)icons.list.items[f].kind : KIND_FILE;
    bool folder = one && kind == KIND_FOLDER, shortcut = one && kind == KIND_SHORTCUT;
    struct menu_tool tools[5];
    int t = 0;
    tools[t++] = (struct menu_tool){ KUI_MARK_CUT, "Cut", false, IM_CUT };
    tools[t++] = (struct menu_tool){ KUI_MARK_COPY, "Copy", false, IM_COPY };
    if (folder)     /* Paste into this folder (the menu's own Paste is the wallpaper's) */
        tools[t++] = (struct menu_tool){ KUI_MARK_PASTE, "Paste into this folder",
                                         !clipboard_has(CLIPBOARD_FILES), IM_PASTE_INTO };
    tools[t++] = (struct menu_tool){ KUI_MARK_RENAME, "Rename", !one || f < 0, IM_RENAME };
    tools[t++] = (struct menu_tool){ KUI_MARK_TRASH, "Move to Trash", false, IM_TRASH };
    /* Open with: the person's default app for the type first (Settings >
     * Apps > Default apps; default_apps.c), the built-in programs that
     * open the kind, and a way to choose another default. */
    static struct menu_item with[WITH_COUNT + 2];
    static char default_label[96];
    int w = 0;
    char default_program[FILE_PATH_MAX] = "";
    if (one && f >= 0 && !folder && !shortcut) {
        char path[FILE_PATH_MAX];
        if (path_of(f, path) == 0) {
            struct open_command cmd;
            open_command_for(path, kind, &cmd);
            if (!cmd.runs_itself) {
                struct default_choice c;
                default_app_read(cmd.type, &c);
                if (cmd.fell_back)
                    c.kind = DC_BUILTIN;
                char title[64];
                default_choice_title(cmd.type, &c, title, sizeof title);
                snprintf(default_label, sizeof default_label, "%s (default)", title);
                strlcpy(default_program, cmd.program, sizeof default_program);
                int app = app_index_of(cmd.program);
                with[w++] = (struct menu_item){ .label = default_label,
                                                .icon = app >= 0 ? apps[app].icon : NULL,
                                                .id = IM_WITH_DEFAULT };
            }
        }
    }
    for (size_t k = 0; k < WITH_COUNT && one; k++)
        if (with_fits(k, kind) && strcmp(with_programs[k], default_program) != 0) {
            int app = app_index_of(with_programs[k]);
            with[w++] = (struct menu_item){ .label = app >= 0 ? apps[app].name : with_programs[k],
                                            .icon = app >= 0 ? apps[app].icon : NULL,
                                            .id = IM_WITH + (int)k };
        }
    struct menu_item items[16];
    int n = 0;
    items[n++] = (struct menu_item){ .label = "Open", .bold = true, .mark = KUI_MARK_OPEN,
                                     .keys = "Enter", .id = IM_OPEN };
    if (folder)
        items[n++] = (struct menu_item){ .label = "Open in new window", .mark = KUI_MARK_LIST,
                                         .id = IM_OPEN_WINDOW };
    else if (shortcut)
        items[n++] = (struct menu_item){ .label = "Open target location",
                                         .mark = KUI_MARK_FOLDER, .id = IM_TARGET };
    else if (w > 0) {
        with[w++] = (struct menu_item){ .label = "Choose the default app...",
                                        .id = IM_CHOOSE_DEFAULT };
        items[n++] = (struct menu_item){ .label = "Open with", .mark = KUI_MARK_LIST,
                                         .sub = with, .sub_count = w };
    }
    if (!shortcut)
        items[n++] = (struct menu_item){ .label = "Compress...", .mark = KUI_MARK_ARCHIVE,
                                         .id = IM_COMPRESS };
    items[n++] = (struct menu_item){ .label = "Copy path", .mark = KUI_MARK_PATH,
                                     .id = IM_COPY_PATH };
    items[n++] = (struct menu_item){ .label = "Properties", .mark = KUI_MARK_PROPERTIES,
                                     .keys = "Alt+Enter", .disabled = !one, .id = IM_PROPERTIES };
    if (folder) {
        items[n++] = (struct menu_item){ .label = NULL };
        items[n++] = (struct menu_item){ .label = "Open in Terminal", .mark = KUI_MARK_TERMINAL,
                                         .id = IM_TERMINAL };
    }
    if (!shortcut) {
        items[n++] = (struct menu_item){ .label = NULL };
        items[n++] = (struct menu_item){ .label = "Create shortcut", .mark = KUI_MARK_SHORTCUT,
                                         .disabled = !icons.available, .id = IM_SHORTCUT };
    }
    menu_open_tools(x, y, false, tools, t, items, n, icon_menu_chosen, NULL);
}

/* ------------------------------------------------------------- input -- */

bool icons_grabbing(void)
{
    return icons.grabbing || icons.rename_selecting;
}

/* Start dragging the selection (dnd.c): the wallpaper's own drag. */
static void start_drag(void)
{
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    const char **list = malloc(count * sizeof *list);
    if (list != NULL) {
        for (size_t i = 0; i < count; i++)
            list[i] = paths[i];
        /* Ours: dropped on the wallpaper, the icons move there. */
        icons.own_drag = dnd_start_internal(list, count, DROP_COPY | DROP_MOVE);
        free(list);
    }
    free(paths);
}

static void band_update(int32_t x, int32_t y)
{
    damage(gfx_rect_inset(icons.band, 2));
    int32_t x0 = icons.press_x < x ? icons.press_x : x;
    int32_t y0 = icons.press_y < y ? icons.press_y : y;
    int32_t x1 = icons.press_x > x ? icons.press_x : x;
    int32_t y1 = icons.press_y > y ? icons.press_y : y;
    icons.band = gfx_rect_make(x0, y0, x1 - x0 + 1, y1 - y0 + 1);
    damage(gfx_rect_inset(icons.band, 2));
    for (long k = 0; k < icons.shown; k++) {
        long i = icons.order[k];
        struct gfx_rect c = cell_rect(i);
        struct gfx_rect body = gfx_rect_make(c.x + 10, c.y + 4, c.w - 20, c.h - 12);
        bool on = gfx_rect_overlaps(body, icons.band) ||
                  (icons.band_before != NULL && icons.band_before[i]);
        if (icons.list.items[i].selected != on) {
            icons.list.items[i].selected = on;
            damage_icon(i);
        }
    }
}

static void release_grab(void)
{
    icons.grabbing = false;
    if (!gfx_rect_empty(icons.band))
        damage(gfx_rect_inset(icons.band, 2));
    icons.band = gfx_rect_make(0, 0, 0, 0);
    free(icons.band_before);
    icons.band_before = NULL;
}

bool icons_pointer(const struct input_event *e)
{
    if (!icons.available)
        return false;
    bool left_down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool left_up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool right_down = (e->changed & BUTTON_RIGHT) && (e->buttons & BUTTON_RIGHT);
    bool right_up = (e->changed & BUTTON_RIGHT) && !(e->buttons & BUTTON_RIGHT);
    bool ctrl = (desktop.modifiers & MOD_CTRL) != 0;
    bool shift = (desktop.modifiers & MOD_SHIFT) != 0;

    /* The button held in the rename box: dragging selects, as in any
     * one-line field. */
    if (icons.rename_selecting) {
        if (!icons.renaming || !(e->buttons & BUTTON_LEFT)) {
            icons.rename_selecting = false;
        } else {
            look_edit_click(&icons.box, rename_rect(icons.rename_index), e->x, true);
            damage(gfx_rect_inset(rename_rect(icons.rename_index), 8));
        }
        return true;
    }
    if (icons.grabbing) {
        int32_t dx = e->x - icons.press_x, dy = e->y - icons.press_y;
        bool far = dx * dx + dy * dy >= DRAG_PIXELS * DRAG_PIXELS;
        if (icons.press_index >= 0 && far && (e->buttons & BUTTON_LEFT)) {
            long index = icons.press_index;
            release_grab();
            if (!icons.list.items[index].selected)
                select_only(index);
            icons.drag_index = index;   /* where a move on the wallpaper  */
            strlcpy(icons.drag_name, name_of(index), sizeof icons.drag_name);
            icons.drag_x = icons.press_x;   /* is measured from            */
            icons.drag_y = icons.press_y;
            start_drag();               /* dnd.c has the pointer from now on */
            return true;
        }
        if (icons.press_index < 0 && (far || !gfx_rect_empty(icons.band)))
            band_update(e->x, e->y);
        if (left_up) {
            /* A click (no drag) on one of several selected: just it. */
            if (icons.press_index >= 0 && !far && !icons.press_ctrl && !shift &&
                selected_count() > 1)
                select_only(icons.press_index);
            release_grab();
        }
        return true;
    }

    long index = icon_at(e->x, e->y);
    if (left_down) {
        if (icons.renaming) {
            if (gfx_rect_contains(rename_rect(icons.rename_index), e->x, e->y)) {
                /* In the box: the caret goes there (Shift: the selection
                 * stretches to it), and a drag selects. */
                look_edit_click(&icons.box, rename_rect(icons.rename_index), e->x, shift);
                icons.rename_selecting = true;
                damage(gfx_rect_inset(rename_rect(icons.rename_index), 8));
                return true;
            }
            if (!rename_commit())
                return true;            /* a click elsewhere keeps the name */
        }
        windows_focus_desktop();
        if (index < 0 && icons.more && gfx_rect_contains(more_rect(), e->x, e->y)) {
            open_in_files();            /* "N more": they are all there    */
            return true;
        }
        icons.grabbing = true;
        icons.press_index = index;
        icons.press_x = e->x;
        icons.press_y = e->y;
        icons.press_ctrl = ctrl;
        icons.band = gfx_rect_make(0, 0, 0, 0);
        if (index >= 0) {
            bool twice = icons.last_click_index == index &&
                         desktop.now - icons.last_click < DOUBLE_CLICK_MS;
            icons.last_click = desktop.now;
            icons.last_click_index = twice ? -1 : index;
            if (ctrl) {
                icons.list.items[index].selected = !icons.list.items[index].selected;
                damage_icon(icons.focus);
                icons.focus = icons.anchor = index;
                damage_icon(index);
            } else if (shift) {
                select_range(icons.anchor, index, false);
            } else if (!icons.list.items[index].selected) {
                select_only(index);
                icons.anchor = index;
            } else {
                damage_icon(icons.focus);
                icons.focus = icons.anchor = index;
                damage_icon(index);
            }
            if (twice && !ctrl && !shift) {
                release_grab();
                open_selected();
            }
        } else {
            /* The empty wallpaper: a rubber band starts (Ctrl keeps what
             * is selected). */
            icons.last_click_index = -1;
            if (!ctrl)
                select_only(-1);
            icons.band_before = calloc(icons.list.count + 1, sizeof *icons.band_before);
            if (icons.band_before != NULL && ctrl)
                for (size_t i = 0; i < icons.list.count; i++)
                    icons.band_before[i] = icons.list.items[i].selected;
        }
        return true;
    }
    if (index < 0)
        return false;                   /* the wallpaper: the desktop's menu */
    if (right_down)
        return true;
    if (right_up) {
        if (icons.renaming && !rename_commit())
            return true;
        windows_focus_desktop();
        if (!icons.list.items[index].selected) {
            select_only(index);
            icons.anchor = index;
        } else {
            damage_icon(icons.focus);
            icons.focus = index;
        }
        open_icon_menu(e->x, e->y);
        return true;
    }
    return false;
}

/* The icon an arrow goes to from `from`: the nearest one that way
 * (dc, dr: one of them -1 or 1), straight on counting more than to the
 * side; `from` itself when there is none. With no focus, the first. */
static long icon_toward(long from, int dc, int dr)
{
    if (!is_shown(from))
        return icons.shown > 0 ? icons.order[0] : -1;
    /* On the screen, by the boxes' centres (K1023: free icons, and the
     * grid mirrored from another start corner, go the way the arrow
     * points). */
    long best = from;
    int64_t best_score = 0;
    struct gfx_rect f = icons.at[from];
    for (long k = 0; k < icons.shown; k++) {
        long i = icons.order[k];
        struct gfx_rect b = icons.at[i];
        int64_t ddc = (int64_t)b.x - f.x, ddr = (int64_t)b.y - f.y;
        int64_t along = dc != 0 ? ddc * dc : ddr * dr, across = dc != 0 ? ddr : ddc;
        if (along <= 0)
            continue;
        int64_t score = along * along + 4 * across * across;
        if (best == from || score < best_score) {
            best = i;
            best_score = score;
        }
    }
    return best;
}

/* Move the focus to icon `to` (Shift: select up to it). */
static void move_focus(long to, bool extend)
{
    if (!is_shown(to))
        return;
    if (extend) {
        select_range(icons.anchor < 0 ? to : icons.anchor, to, false);
    } else {
        select_only(to);
        icons.anchor = to;
    }
}


bool icons_key(const struct input_event *e)
{
    if (!icons.available || e->action == KEY_ACTION_RELEASE)
        return false;
    if (icons.renaming) {
        rename_key(e);
        return true;
    }
    bool ctrl = (e->modifiers & MOD_CTRL) != 0;
    bool shift = (e->modifiers & MOD_SHIFT) != 0;
    bool alt = (e->modifiers & MOD_ALT) != 0;
    long focus = icons.focus;
    long first = icons.shown > 0 ? icons.order[0] : -1;
    long last = icons.shown > 0 ? icons.order[icons.shown - 1] : -1;
    if (ctrl && !alt) {
        switch (e->key) {
        case KEY_A:
            select_range(first, last, false);
            return icons.shown > 0;
        case KEY_C: clipboard_set(false); return true;
        case KEY_X: clipboard_set(true); return true;
        case KEY_V: icons_paste(); return true;
        case KEY_N:                     /* Ctrl+Shift+N: a new folder (the menu says so) */
            if (!shift)
                return false;
            icons_new_item(true);
            return true;
        default:    return false;
        }
    }
    switch (e->key) {
    case KEY_ENTER:
    case KEY_KP_ENTER:
        if (alt)
            properties_of(focus);
        else if (!ctrl)
            open_selected();
        return true;
    case KEY_F5:                        /* Refresh (the menu says so) */
        icons_init();
        damage_all();
        return true;
    case KEY_F2:
        if (focus >= 0 && icons.list.items[focus].selected && selected_count() == 1)
            rename_start(focus);
        return true;
    case KEY_DELETE:
        trash_selected();
        return true;
    case KEY_UP:    move_focus(icon_toward(focus, 0, -1), shift); return true;
    case KEY_DOWN:  move_focus(icon_toward(focus, 0, 1), shift); return true;
    case KEY_LEFT:  move_focus(icon_toward(focus, -1, 0), shift); return true;
    case KEY_RIGHT: move_focus(icon_toward(focus, 1, 0), shift); return true;
    case KEY_HOME:  move_focus(first, shift); return true;
    case KEY_END:   move_focus(last, shift); return true;
    default:        return false;
    }
}

/* ------------------------------------------------- a drop on the wallpaper -- */

/* Where a drop at (x, y) goes: the folder icon there (not one of the
 * dragged things themselves), or the Desktop folder. -1 or the icon. */
static long drop_target(const char *const *paths, size_t count, int32_t x, int32_t y,
                        char *dest)
{
    long index = icon_at(x, y);
    if (index >= 0 && icons.list.items[index].kind == KIND_FOLDER &&
        path_of(index, dest) == 0) {
        bool dragged = false;
        for (size_t i = 0; i < count && !dragged; i++)
            dragged = strcmp(paths[i], dest) == 0;
        if (!dragged)
            return index;
    }
    strlcpy(dest, icons.folder, FILE_PATH_MAX);
    return -1;
}

static void drop_highlight(long index)
{
    if (index == icons.drop_index)
        return;
    damage_icon(icons.drop_index);
    icons.drop_index = index;
    damage_icon(index);
}

/* Is a drag of our own icons, with these keys, over the wallpaper (no
 * folder icon: index -1) a move of the icons on it? Ctrl makes it a copy,
 * as in Windows. With Auto arrange on it reorders them instead (K1028:
 * reorder_to). */
static bool is_reposition(long index, uint32_t modifiers)
{
    return icons.own_drag && index < 0 && !(modifiers & MOD_CTRL) && is_shown(icons.drag_index);
}

/* Free placement's drop (K1023, "Align icons to grid" off): every
 * selected icon moves by the same pixels as the pressed one; the others
 * stay where they are and keep priority, so a moved icon that would land
 * on one of them (or off the work area) goes to the nearest free cell
 * instead. Then every shown icon's place is saved. */
static void reposition_loose(long first, int32_t dlx, int32_t dly)
{
    size_t n = icons.list.count;
    bool *has = calloc(n + 1, sizeof *has), *moving = calloc(n + 1, sizeof *moving);
    int32_t *wx = malloc((n + 1) * sizeof *wx), *wy = malloc((n + 1) * sizeof *wy);
    size_t *order = malloc((n + 1) * sizeof *order);
    struct icon_cell *cells = malloc((n + 1) * sizeof *cells);
    struct gfx_rect *at = malloc((n + 1) * sizeof *at);
    bool more = false;
    if (has != NULL && moving != NULL && wx != NULL && wy != NULL && order != NULL &&
        cells != NULL && at != NULL) {
        size_t k = 0;
        for (size_t i = 0; i < n; i++) {
            moving[i] = is_shown((long)i) &&
                        (icons.list.items[i].selected || (long)i == first);
            has[i] = is_shown((long)i);
            wx[i] = wy[i] = 0;
            if (has[i]) {
                logical_of((long)i, &wx[i], &wy[i]);
                if (moving[i]) {
                    wx[i] += dlx;
                    wy[i] += dly;
                }
            }
            if (has[i] && !moving[i])
                order[k++] = i;         /* the ones staying first          */
        }
        order[k++] = (size_t)first;     /* then the pressed one            */
        for (size_t i = 0; i < n; i++)
            if (moving[i] && (long)i != first)
                order[k++] = i;
        for (size_t i = 0; i < n; i++)
            if (!has[i])
                order[k++] = i;         /* (not shown: no room, as before) */
        if (place_loose(has, wx, wy, order, n, cells, at, &more))
            store_and_relayout(cells);
    }
    free(has);
    free(moving);
    free(wx);
    free(wy);
    free(order);
    free(cells);
    free(at);
}

/* The icons dropped at (x, y): the one pressed goes to where it was
 * dropped (the grab's offset kept: where its picture was) - with "Align
 * icons to grid" on (the default) the cell nearest there, the other
 * selected ones keeping their places to it, snapped to the grid
 * (places_move) - and every shown icon's place is then saved. */
static void reposition(int32_t x, int32_t y)
{
    long first = icons.drag_index;
    size_t n = icons.list.count;
    struct gfx_rect from = cell_rect(first);
    int32_t lx, ly, was_x, was_y;
    desk_grid_from_screen(&icons.grid, from.x + (x - icons.drag_x), from.y + (y - icons.drag_y),
                          &lx, &ly);
    logical_of(first, &was_x, &was_y);
    if (!icons.prefs.snap) {
        reposition_loose(first, lx - was_x, ly - was_y);
        return;
    }
    int32_t column, row;
    desk_grid_nearest(&icons.grid, lx, ly, &column, &row);
    struct icon_cell *cells = malloc((n + 1) * sizeof *cells);
    bool *moving = calloc(n + 1, sizeof *moving);
    if (cells != NULL && moving != NULL) {
        memcpy(cells, icons.cells, n * sizeof *cells);
        for (size_t i = 0; i < n; i++)
            moving[i] = icons.list.items[i].selected && cells[i].column >= 0;
        moving[first] = true;
        if (places_move(cells, n, moving, (size_t)first, column - cells[first].column,
                        row - cells[first].row, icons.columns, icons.rows, icons.more))
            store_and_relayout(cells);
    }
    free(cells);
    free(moving);
}

/* K1028: Auto arrange's drop. The icons dropped at (x, y) - the one
 * pressed and the other selected ones, in their order - take the place
 * in the sequence (the reading order) of the cell nearest where the
 * pressed one's picture was dropped (the grab's offset kept, as for a
 * free drop); the rest shift along. The new sequence is the person's own
 * order: saved ([icon-order] by = custom, [icon-sequence]) and used. */
static void reorder_to(int32_t x, int32_t y)
{
    long first = icons.drag_index;
    size_t n = icons.list.count;
    struct gfx_rect from = cell_rect(first);
    int32_t lx, ly, column, row;
    desk_grid_from_screen(&icons.grid, from.x + (x - icons.drag_x), from.y + (y - icons.drag_y),
                          &lx, &ly);
    desk_grid_nearest(&icons.grid, lx, ly, &column, &row);
    /* Under Auto arrange icon i of the listing stands in cell i of the
     * reading order (none is saved anywhere), so the cell's number is
     * the place in the sequence; the "N more" cell or one past the last
     * icon means the end. */
    long target = (long)column * icons.rows + row;
    if (target >= icons.shown)
        target = icons.shown - 1;
    bool *moving = calloc(n + 1, sizeof *moving);
    size_t *order = malloc((n + 1) * sizeof *order);
    const char **names = malloc((n + 1) * sizeof *names);
    if (moving != NULL && order != NULL && names != NULL) {
        for (size_t i = 0; i < n; i++)
            moving[i] = icons.list.items[i].selected && is_shown((long)i);
        if (places_reorder(n, moving, (size_t)first, target, order)) {
            for (size_t i = 0; i < n; i++)
                names[i] = name_of((long)order[i]);
            int err = settings_set_string(desktop.settings, ICON_ORDER_SECTION, "by", "custom");
            if (err == 0)
                err = sequence_store(desktop.settings, names, n);
            if (err < 0) {
                /* Not kept (a full or read-only disk): shown so all the
                 * same until the folder is read again, and said. */
                notify("Desktop", "The icons' new order couldn't be saved.", "info");
            }
            /* The listing in its new order now, so it shows at once,
             * saved or not (a reread of a saved order sorts the same). */
            struct item *sorted = malloc(n * sizeof *sorted);
            if (sorted != NULL) {
                for (size_t i = 0; i < n; i++)
                    sorted[i] = icons.list.items[order[i]];
                memcpy(icons.list.items, sorted, n * sizeof *sorted);
                free(sorted);
                icons.focus = icons.anchor = -1;
                for (size_t i = 0; i < n; i++)
                    if (strcmp(name_of((long)i), icons.drag_name) == 0)
                        icons.focus = icons.anchor = (long)i;
                icons.drag_index = icons.focus;
                relayout(false);
            }
        }
    }
    free(moving);
    free(order);
    free(names);
}

uint32_t icons_drag_over(const char *const *paths, size_t count, int32_t x, int32_t y,
                         uint32_t modifiers, uint32_t allowed)
{
    if (!icons.available) {
        drop_highlight(-1);
        return 0;
    }
    char dest[FILE_PATH_MAX];
    long index = drop_target(paths, count, x, y, dest);
    drop_highlight(index);
    if (is_reposition(index, modifiers))   /* "Move": the icons, on the wallpaper */
        return allowed & DROP_MOVE;
    /* The decision stats the files: only again when something changed. */
    if (icons.drop_known && strcmp(dest, icons.drop_dest) == 0 &&
        modifiers == icons.drop_modifiers)
        return icons.drop_action;
    icons.drop_action = drop_decide(paths, count, dest, (modifiers & MOD_CTRL) != 0,
                                    (modifiers & MOD_SHIFT) != 0, allowed, NULL, 0);
    strlcpy(icons.drop_dest, dest, sizeof icons.drop_dest);
    icons.drop_modifiers = modifiers;
    icons.drop_known = true;
    return icons.drop_action;
}

void icons_drag_leave(void)
{
    drop_highlight(-1);
    icons.drop_known = false;
}

void icons_drop(const char *const *paths, size_t count, int32_t x, int32_t y, uint32_t action)
{
    if (!icons.available || (action != DROP_COPY && action != DROP_MOVE))
        return;
    char dest[FILE_PATH_MAX];
    long index = drop_target(paths, count, x, y, dest);
    if (action == DROP_MOVE && is_reposition(index, 0)) {   /* (Ctrl: a copy) */
        if (icons.prefs.arrange == DESK_ARRANGE_AUTO)
            reorder_to(x, y);           /* K1028: a new order              */
        else
            reposition(x, y);           /* no file moves: the icons do     */
        return;
    }
    /* Checked again now: things may have changed since the last move. */
    transfer(paths, count, dest, action == DROP_MOVE, action == DROP_MOVE ? "Move" : "Copy");
}

void icons_drag_done(bool dropped, uint32_t action)
{
    /* Moved away from here (or copied onto a folder icon here): read the
     * folder now rather than at the next look. */
    (void)action;
    icons.own_drag = false;
    icons.drag_index = -1;
    if (dropped)
        reload();
}

/* Sort by (the right-click menu): the icons laid out again in that order,
 * column by column, and their places saved; the order chosen is kept
 * ("icon-order" by = name, date, type or size) so the menu's dot is
 * right after a restart. Name and type go A to Z; date and size newest
 * and largest first, as people look for what they just saved. */
static const char *const sort_words[] = { "name", "date", "type", "size" };

bool icons_order_custom(void)
{
    const char *by = desktop.settings != NULL
                   ? settings_get_string(desktop.settings, ICON_ORDER_SECTION, "by", NULL) : NULL;
    return by != NULL && strcmp(by, "custom") == 0;
}

enum sort_key icons_sort_key(void)
{
    const char *by = desktop.settings != NULL
                   ? settings_get_string(desktop.settings, ICON_ORDER_SECTION, "by", NULL) : NULL;
    for (int k = SORT_NAME; by != NULL && k <= SORT_SIZE; k++)
        if (strcmp(by, sort_words[k]) == 0)
            return (enum sort_key)k;
    return SORT_NAME;
}

void icons_sort(enum sort_key key)
{
    if (!icons.available || (int)key < SORT_NAME || key > SORT_SIZE)
        return;
    bool saved = settings_set_string(desktop.settings, ICON_ORDER_SECTION, "by",
                                     sort_words[key]) == 0;
    /* K1028: a sort chosen replaces the person's own order. (Saved with
     * the key below; if the key can't be set, the order stays too.) */
    if (saved)
        (void)sequence_forget(desktop.settings);
    if (icons.prefs.arrange == DESK_ARRANGE_AUTO) {
        /* K1023: Auto arrange keeps the order itself; the places the person
         * had (unused while it is on) are left alone. */
        if (saved)
            desk_save_soon();           /* saving.c: off the screen's path */
        reload();
        return;
    }
    places_forget(desktop.settings);
    listing_sort(&icons.list, key, key == SORT_DATE || key == SORT_SIZE);
    relayout(false);
    store_current();                    /* kept: a refresh reads by name */
    if (saved)
        desk_save_soon();               /* saving.c: off the screen's path */
}

/* ------------------------------------------------------- the self-test -- */

static int checks, failures;

int selftest_failures(void)
{
    return failures;
}

void selftest_result(bool ok, const char *file, int line, const char *condition,
                     const char *format, ...)
{
    checks++;
    if (ok)
        return;
    failures++;
    const char *slash = strrchr(file, '/');
    printf("desktop selftest: FAILED %s line %d: %s\n    ", slash != NULL ? slash + 1 : file,
           line, condition);
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    printf("\n");
}

#define CHECK SELFTEST_CHECK

static bool exists(const char *dir, const char *name, uint32_t type)
{
    char path[FILE_PATH_MAX];
    struct file_info info;
    return path_join(dir, name, path) == 0 && file_lstat(path, &info) == 0 &&
           info.type == type;
}

/* A drop on the Trash (Files' sidebar place; the desktop has no Trash
 * icon), in `root`: always a move, refused in Delete's words for the
 * Trash and what is in it, volumes and read-only volumes. */
static void selftest_trash_drop(const char *root)
{
    char trash[FILE_PATH_MAX], trashed[FILE_PATH_MAX], file[FILE_PATH_MAX];
    char why[REPORT_LINE_MAX];
    path_join(root, ".Trash", trash);
    path_join(root, "Trash me.txt", file);
    int h = file_open(file, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
    CHECK(h >= 0, "made %s", file);
    if (h >= 0)
        handle_close(h);
    const char *one[] = { file };
    const uint32_t both = DROP_COPY | DROP_MOVE;
    CHECK(trash_drop_decide(one, 1, trash, both, why, sizeof why) == DROP_MOVE, "%s", why);
    CHECK(trash_drop_decide(one, 1, trash, DROP_COPY, why, sizeof why) == 0,
          "the source allows no move: %s", why);
    const char *trash_itself[] = { trash };
    CHECK(trash_drop_decide(trash_itself, 1, trash, both, why, sizeof why) == 0 &&
          strstr(why, "Trash itself") != NULL, "the Trash itself: %s", why);
    const char *volume[] = { "/tmp" };
    CHECK(trash_drop_decide(volume, 1, trash, both, why, sizeof why) == 0 &&
          strstr(why, "volumes") != NULL, "a volume: %s", why);
    struct fs_info fs;
    if (fs_info("/bin", &fs) == 0 && fs.read_only) {
        const char *read_only[] = { "/bin/desktop" };
        CHECK(trash_drop_decide(read_only, 1, trash, both, why, sizeof why) == 0 &&
              strstr(why, "read-only") != NULL, "a read-only volume: %s", why);
    }
    struct op_report r;
    report_init(&r);
    char trashed_name[FILE_NAME_MAX] = "";
    CHECK(trash_put(trash, file, trashed_name, sizeof trashed_name, &r, NULL) == 0 &&
          !exists(root, "Trash me.txt", FILE_TYPE_FILE), "moved to the Trash: %s",
          r.lines[0]);
    char trash_files[FILE_PATH_MAX];
    trash_files_folder(trash, trash_files);
    path_join(trash_files, trashed_name, trashed);
    const char *in_trash[] = { trashed };
    CHECK(trash_drop_decide(in_trash, 1, trash, both, why, sizeof why) == 0 &&
          strstr(why, "in the Trash already") != NULL, "already in the Trash: %s", why);
}

/* The rename box, in `root`: the shared field (look/edit.h) on a name
 * buffer of FILE_NAME_MAX bytes - a 200-byte name whole, its stem
 * selected, selecting with keys and the mouse - and renames on disk. */
static void selftest_rename_box(const char *root)
{
    char name200[201], buffer[FILE_NAME_MAX];
    memset(name200, 'n', 196);
    memcpy(name200 + 196, ".txt", 5);
    struct look_edit e;
    rename_field_start(&e, buffer, sizeof buffer, name200, false);
    CHECK(e.length == 200 && strcmp(buffer, name200) == 0, "a 200-byte name: %lu",
          (unsigned long)e.length);
    CHECK(e.anchor == 0 && e.cursor == 196, "its stem selected: %lu-%lu",
          (unsigned long)e.anchor, (unsigned long)e.cursor);
    struct input_event key = { .type = INPUT_EVENT_KEY, .action = KEY_ACTION_PRESS };
    key.codepoint = 'x';
    CHECK(look_edit_key(&e, &key) && strcmp(buffer, "x.txt") == 0 && e.cursor == 1,
          "typing replaces the stem, keeps the extension: %s", buffer);
    /* Selecting with Shift, then typing over the selection. */
    rename_field_start(&e, buffer, sizeof buffer, name200, false);
    key.codepoint = 0;
    key.key = KEY_END;
    look_edit_key(&e, &key);
    key.key = KEY_LEFT;
    key.modifiers = MOD_SHIFT;
    for (int i = 0; i < 4; i++)
        look_edit_key(&e, &key);
    CHECK(e.anchor == 200 && e.cursor == 196, "Shift+Left x4 selects \".txt\": %lu-%lu",
          (unsigned long)e.anchor, (unsigned long)e.cursor);
    key.key = KEY_RIGHT;
    key.modifiers = 0;
    look_edit_key(&e, &key);
    CHECK(e.anchor == 200 && e.cursor == 200, "Right goes to the selection's end");
    key.key = KEY_A;
    key.codepoint = 'a';
    key.modifiers = MOD_CTRL;
    look_edit_key(&e, &key);
    CHECK(e.anchor == 0 && e.cursor == 200, "Ctrl+A selects all");
    key.key = KEY_BACKSPACE;
    key.codepoint = 0;
    key.modifiers = 0;
    look_edit_key(&e, &key);
    CHECK(e.length == 0 && buffer[0] == '\0', "Backspace erases the selection");
    /* The most a name takes: FILE_NAME_MAX - 1 bytes, not one more. */
    char longest[FILE_NAME_MAX];
    memset(longest, 'l', sizeof longest - 1);
    longest[sizeof longest - 1] = '\0';
    rename_field_start(&e, buffer, sizeof buffer, longest, false);
    CHECK(e.length == FILE_NAME_MAX - 1 && e.anchor == 0 && e.cursor == e.length,
          "a 255-byte name, no extension: all selected");
    key.key = KEY_END;
    look_edit_key(&e, &key);
    key.key = KEY_L;
    key.codepoint = 'l';
    CHECK(!look_edit_key(&e, &key) && e.length == FILE_NAME_MAX - 1, "no 256th byte");
    /* A folder's whole name is selected, dots and all. */
    rename_field_start(&e, buffer, sizeof buffer, "my.photos", true);
    CHECK(e.anchor == 0 && e.cursor == 9, "a folder: all of it");
    /* The mouse: a click places the caret, a drag (extend) selects. */
    struct gfx_rect box = gfx_rect_make(100, 100, 110, 26);
    rename_field_start(&e, buffer, sizeof buffer, "ab.txt", false);
    look_edit_click(&e, box, box.x + box.w + 400, false);
    CHECK(e.cursor == 6 && e.anchor == 6, "a click past the end: the caret at the end");
    look_edit_click(&e, box, box.x - 50, true);
    CHECK(e.cursor == 0 && e.anchor == 6, "dragged to the start: all selected");
    look_edit_click(&e, box, box.x - 50, false);
    CHECK(e.cursor == 0 && e.anchor == 0, "a plain click: no selection");
    /* Renaming to and from 200-byte names (the old box stopped at 127). */
    char long_file[FILE_PATH_MAX];
    path_join(root, name200, long_file);
    int h = file_open(long_file, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
    CHECK(h >= 0, "made a file with a 200-byte name");
    if (h >= 0)
        handle_close(h);
    char other200[201];
    memcpy(other200, name200, sizeof other200);
    other200[0] = 'm';
    const char *problem = rename_in(root, name200, other200);
    CHECK(problem == NULL && exists(root, other200, FILE_TYPE_FILE) &&
          !exists(root, name200, FILE_TYPE_FILE), "renamed to another 200-byte name: %s",
          problem != NULL ? problem : "");
    char taken[FILE_PATH_MAX];
    path_join(root, "Taken", taken);
    CHECK(dir_create(taken) == 0, "made %s", taken);
    CHECK(rename_in(root, other200, "Taken") != NULL, "an existing name is refused");
    CHECK(rename_in(root, other200, "") == NULL && exists(root, other200, FILE_TYPE_FILE),
          "an empty name changes nothing");
    CHECK(rename_in(root, other200, "a:b") != NULL, "a name FAT can't keep is refused");
}

/* ------------------------------------------- the layout (K1023) -- */

/* Every shown icon wholly on `area`, and no two overlapping. */
static bool layout_sound(struct gfx_rect area)
{
    for (long k = 0; k < icons.shown; k++) {
        struct gfx_rect a = icons.at[icons.order[k]];
        if (a.x < area.x || a.y < area.y || a.x + a.w > area.x + area.w ||
            a.y + a.h > area.y + area.h)
            return false;
        for (long j = k + 1; j < icons.shown; j++)
            if (gfx_rect_overlaps(a, icons.at[icons.order[j]]))
                return false;
    }
    return true;
}

/* The k-th icon in reading order stands in the k-th cell. */
static bool layout_flows(void)
{
    for (long k = 0; k < icons.shown; k++) {
        struct gfx_rect c = cell_at((int32_t)(k / icons.rows), (int32_t)(k % icons.rows));
        struct gfx_rect a = icons.at[icons.order[k]];
        if (a.x != c.x || a.y != c.y)
            return false;
    }
    return true;
}

static void layout_use(const struct desk_icon_prefs *p)
{
    CHECK(desk_icon_prefs_write(desktop.settings, p) == 0 && settings_save(desktop.settings) == 0,
          "the layout written");
    icons_settings_changed();
}

/* Drop icon `index` with its box's top left moved by (dx, dy) on the
 * screen, as a drag on the wallpaper does. */
static void layout_drop(long index, int32_t dx, int32_t dy)
{
    for (size_t i = 0; i < icons.list.count; i++)
        icons.list.items[i].selected = false;
    struct gfx_rect a = icons.at[index];
    icons.drag_index = index;
    icons.drag_x = a.x + 5;
    icons.drag_y = a.y + 5;
    reposition(a.x + 5 + dx, a.y + 5 + dy);
    icons.drag_index = -1;
}

/* K1028's drop under Auto arrange, as dnd.c gives it: `name` pressed
 * (its picture grabbed 5 px in), dropped with the pointer at (x, y). The
 * answer the drag got over the wallpaper. `keep`: the selection as it is
 * (the pressed one added), else only the pressed one selected. */
static uint32_t layout_reorder_with(const char *name, int32_t x, int32_t y, bool keep)
{
    long index = index_of(name);
    if (!is_shown(index))
        return 0;
    for (size_t i = 0; i < icons.list.count && !keep; i++)
        icons.list.items[i].selected = false;
    icons.list.items[index].selected = true;
    struct gfx_rect a = icons.at[index];
    const char *none[] = { "x" };
    icons.own_drag = true;
    icons.drag_index = index;
    strlcpy(icons.drag_name, name, sizeof icons.drag_name);
    icons.drag_x = a.x + 5;
    icons.drag_y = a.y + 5;
    uint32_t answer = icons_drag_over(none, 1, x, y, 0, DROP_COPY | DROP_MOVE);
    icons_drop(none, 1, x, y, DROP_MOVE);
    icons.own_drag = false;
    icons.drag_index = -1;
    return answer;
}

static uint32_t layout_reorder(const char *name, int32_t x, int32_t y)
{
    return layout_reorder_with(name, x, y, false);
}

static uint32_t layout_reorder_keep(const char *name, int32_t x, int32_t y)
{
    return layout_reorder_with(name, x, y, true);
}

/* Do the shown icons stand in this reading order ("f01 f00 ...", the
 * names without ".txt")? */
static bool layout_sequence(const char *names)
{
    char want[FILE_NAME_MAX + 8];
    const char *p = names;
    for (long k = 0; k < icons.shown; k++) {
        size_t n = 0;
        while (p[n] != '\0' && p[n] != ' ')
            n++;
        if (n == 0 || n + 5 > sizeof want)
            return false;
        memcpy(want, p, n);
        strlcpy(want + n, ".txt", sizeof want - n);
        if (strcmp(name_of(icons.order[k]), want) != 0)
            return false;
        p += n;
        p += *p == ' ';
    }
    return *p == '\0';
}

static bool file_has(const char *path, const char *part)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    static char text[SETTINGS_FILE_MAX + 1];
    long n = file_read(h, text, SETTINGS_FILE_MAX);
    handle_close(h);
    if (n < 0)
        return false;
    text[n] = '\0';
    return strstr(text, part) != NULL;
}

/*
 * The icons laid out with the person's choices, on a folder and a
 * desktop.conf of the test's own: the defaults are the old grid; a large
 * grid from the top right with margins and gaps, several columns; the
 * panel at each edge; a free place kept to the pixel, saved and read
 * back; a drop onto another icon moved aside; a smaller screen and
 * another scale (on the area, nothing overlapping, the saved place kept);
 * Auto arrange and back (the places kept as they stand); Align to grid
 * turned on (snapped and saved); a drop under Auto arrange reordering
 * (K1028: kept, new icons at the end, a block of several, a sort chosen
 * ends it); and hostile values in the file.
 */
static void selftest_layout(const char *root)
{
    char desk[FILE_PATH_MAX], path[FILE_PATH_MAX];
    snprintf(desk, sizeof desk, "%s/Desk", root);
    CHECK(dir_create(desk) == 0, "made %s", desk);
    enum { FILES = 12 };
    for (int i = 0; i < FILES; i++) {
        snprintf(path, sizeof path, "%s/f%02d.txt", desk, i);
        int h = file_open(path, FILE_WRITE | FILE_CREATE);
        CHECK(h >= 0, "made %s", path);
        if (h >= 0)
            handle_close(h);
    }
    struct settings *was_settings = desktop.settings;
    struct gfx_rect was_work = desktop.work;
    uint16_t was_scale = desktop.choices.scale;
    desktop.settings = settings_open_in(root, "desktop");
    desktop.work = gfx_rect_make(0, 28, 1280, 692);
    desktop.choices.scale = 100;
    strlcpy(icons.folder, desk, sizeof icons.folder);
    icons.available = true;
    struct desk_icon_prefs p;
    desk_icon_prefs_default(&p);
    icons.prefs = p;
    reload();

    /* The defaults: the grid of before K1023. */
    CHECK(icons.shown == FILES && icons.columns == 14 && icons.rows == 7, "%ld in %d x %d",
          icons.shown, icons.columns, icons.rows);
    struct gfx_rect a0 = icons.at[icons.order[0]], a7 = icons.at[icons.order[7]];
    CHECK(a0.x == 10 && a0.y == 38 && a0.w == 86 && a0.h == 92 && a7.x == 96 && a7.y == 38,
          "the old cells: (%d,%d %dx%d) (%d,%d)", a0.x, a0.y, a0.w, a0.h, a7.x, a7.y);

    /* Large, from the top right, 40 in, 30 down, gaps 12 and 8: five rows,
     * the second and third columns the same distances on. */
    desk_icon_prefs_read(&p, "large", "top-right", 40, 30, 12, 8, "free", true);
    layout_use(&p);
    CHECK(icons.rows == 5 && icons.shown == FILES, "large: %d rows", icons.rows);
    bool uniform = true;
    for (long k = 0; k < icons.shown; k++) {
        struct gfx_rect a = icons.at[icons.order[k]];
        int32_t c = (int32_t)(k / 5), r = (int32_t)(k % 5);
        uniform &= a.x == 1280 - 40 - c * (102 + 12) - 102 && a.y == 28 + 30 + r * (108 + 8) &&
                   a.w == 102 && a.h == 108;
    }
    CHECK(uniform && layout_sound(desktop.work), "every column and row the same distance on");

    /* The panel at each edge (the work area the desktop gives), each
     * corner: on the area, the first icon in the corner. */
    static const struct { int32_t x, y, w, h; } areas[] = {
        { 0, 28, 1280, 692 }, { 0, 0, 1280, 692 }, { 56, 0, 1224, 720 }, { 0, 0, 1224, 720 } };
    for (size_t e = 0; e < sizeof areas / sizeof areas[0]; e++)
        for (int c = 0; c < DESK_STARTS; c++) {
            desktop.work = gfx_rect_make(areas[e].x, areas[e].y, areas[e].w, areas[e].h);
            desk_icon_prefs_read(&p, "small", desk_icon_start_name((enum desk_icon_start)c), 20,
                                 15, 6, 4, "free", true);
            layout_use(&p);
            struct gfx_rect f = icons.at[icons.order[0]];
            int32_t want_x = desk_start_right(p.start) ? desktop.work.x + desktop.work.w - 20 - f.w
                                                       : desktop.work.x + 20;
            int32_t want_y = desk_start_bottom(p.start) ? desktop.work.y + desktop.work.h - 15 - f.h
                                                        : desktop.work.y + 15;
            CHECK(layout_sound(desktop.work) && layout_flows() && f.x == want_x && f.y == want_y,
                  "panel %lu, corner %d: first at (%d,%d), wanted (%d,%d)", (unsigned long)e, c,
                  f.x, f.y, want_x, want_y);
        }
    desktop.work = gfx_rect_make(0, 28, 1280, 692);

    /* Free placement: dropped anywhere, it stays to the pixel - saved,
     * and read back after a restart. */
    desk_icon_prefs_read(&p, "medium", "top-left", 10, 10, 0, 0, "free", false);
    layout_use(&p);
    long f00 = index_of("f00.txt"), f01 = index_of("f01.txt");
    layout_drop(f00, 333, 211);
    struct gfx_rect moved = icons.at[f00];
    struct place_want w;
    places_want(desktop.settings, "f00.txt", &w);
    CHECK(moved.x == 10 + 333 && moved.y == 38 + 211 && w.saved && w.free && w.x == 343 &&
          w.y == 221, "dropped at (%d,%d), saved @%d,%d", moved.x, moved.y, (int)w.x, (int)w.y);
    places_want(desktop.settings, "f05.txt", &w);
    CHECK(w.saved && !w.free && w.column == 0 && w.row == 5, "the others saved in their cells");
    settings_close(desktop.settings);
    desktop.settings = settings_open_in(root, "desktop");
    icons_settings_changed();
    reload();
    f00 = index_of("f00.txt");
    CHECK(icons.at[f00].x == moved.x && icons.at[f00].y == moved.y && !icons.prefs.snap,
          "read back after a restart: (%d,%d)", icons.at[f00].x, icons.at[f00].y);

    /* Dropped onto another: the others keep their places, it goes to the
     * nearest free cell. */
    f01 = index_of("f01.txt");
    struct gfx_rect other = icons.at[f01];
    layout_drop(f01, moved.x - other.x + 20, moved.y - other.y + 10);
    CHECK(icons.at[f00].x == moved.x && icons.at[f00].y == moved.y &&
          !gfx_rect_overlaps(icons.at[f01], icons.at[f00]) && layout_sound(desktop.work),
          "a drop onto another: moved aside to (%d,%d)", icons.at[f01].x, icons.at[f01].y);

    /* A smaller screen: everything on it, nothing overlapping; the saved
     * place kept, and used again on the big screen. */
    desktop.work = gfx_rect_make(0, 28, 300, 360);
    grid_check();
    places_want(desktop.settings, "f00.txt", &w);
    CHECK(layout_sound(desktop.work) && w.free && w.x == 343 && w.y == 221,
          "a small screen: %ld shown on it, the place kept", icons.shown);
    CHECK(icons.more && icons.shown < FILES, "\"N more\" when they don't fit: %ld", icons.shown);
    desktop.work = gfx_rect_make(0, 28, 1280, 692);
    grid_check();
    CHECK(icons.at[f00].x == moved.x && icons.at[f00].y == moved.y, "back on the big screen");
    /* Another scale: the place scales with it. */
    desktop.choices.scale = 150;
    grid_check();
    CHECK(icons.at[f00].x == (343 * 3 + 1) / 2 && icons.at[f00].y == 28 + (221 * 3 + 1) / 2 &&
          layout_sound(desktop.work), "at 150 %%: (%d,%d)", icons.at[f00].x, icons.at[f00].y);
    desktop.choices.scale = 100;
    /* A bigger icon size: still nothing overlapping. */
    desk_icon_prefs_read(&p, "extra-large", "top-left", 10, 10, 0, 0, "free", false);
    layout_use(&p);
    CHECK(layout_sound(desktop.work), "extra large: nothing overlapping");
    /* K1024: the names grow with the picture and the scale - the font the
     * labels are drawn in is the one laid out for, its two lines the
     * room under the picture; at the defaults the old 13 px. */
    desktop.choices.scale = 200;
    grid_check();
    CHECK(icons.label_font != NULL && icons.label_font->size == 28 &&
          icons.grid.label_px == 28 &&
          icons.grid.cell_h - icons.grid.label_top == 2 * icons.label_font->line_height + 2 &&
          layout_sound(desktop.work), "extra large at 200 %%: names in %d px, %d px under",
          icons.label_font != NULL ? icons.label_font->size : -1,
          icons.grid.cell_h - icons.grid.label_top);
    desktop.choices.scale = 100;
    desk_icon_prefs_read(&p, "medium", "top-left", 10, 10, 0, 0, "free", false);
    layout_use(&p);                     /* (not snapped: the free place stays) */
    CHECK(icons.label_font != NULL && icons.label_font->size == 13 && icons.grid.cell_h == 92,
          "medium at 100 %%: names in 13 px, cells 92 high");

    /* Auto arrange: they flow in order, the old places stay in the file
     * unused. */
    desk_icon_prefs_read(&p, "medium", "top-left", 10, 10, 0, 0, "auto", false);
    layout_use(&p);
    CHECK(layout_flows() && layout_sound(desktop.work), "auto arrange: in order");
    places_want(desktop.settings, "f00.txt", &w);
    CHECK(w.free && w.x == 343, "the free place left in the file");
    /* K1028: a drop on the wallpaper reorders - the icon takes the place
     * nearest the drop, the rest shift along - and the person's own order
     * is kept (desktop.conf), across a reread and a restart. */
    struct gfx_rect cell5 = icons.at[index_of("f05.txt")];
    CHECK(layout_reorder("f00.txt", cell5.x + 20, cell5.y + 30) == DROP_MOVE,
          "a drop on the wallpaper is a move under auto arrange");
    CHECK(layout_sequence("f01 f02 f03 f04 f05 f00 f06 f07 f08 f09 f10 f11") &&
          icons.at[index_of("f00.txt")].x == cell5.x &&
          icons.at[index_of("f00.txt")].y == cell5.y && layout_sound(desktop.work),
          "f00 dropped on f05's cell takes it, the rest shift: at (%d,%d)",
          icons.at[index_of("f00.txt")].x, icons.at[index_of("f00.txt")].y);
    snprintf(path, sizeof path, "%s/desktop.conf", root);
    CHECK(icons_order_custom() && file_has(path, "custom") && file_has(path, "[icon-sequence]") &&
          file_has(path, "\"5,f00.txt\""), "the own order saved in desktop.conf");
    reload();
    CHECK(layout_sequence("f01 f02 f03 f04 f05 f00 f06 f07 f08 f09 f10 f11"), "kept on a reread");
    settings_close(desktop.settings);
    desktop.settings = settings_open_in(root, "desktop");
    icons_settings_changed();
    reload();
    CHECK(layout_sequence("f01 f02 f03 f04 f05 f00 f06 f07 f08 f09 f10 f11") &&
          icons.prefs.arrange == DESK_ARRANGE_AUTO, "kept after a restart");
    /* A new icon follows the ordered ones (in name order). */
    snprintf(path, sizeof path, "%s/a-new.txt", desk);
    int nh = file_open(path, FILE_WRITE | FILE_CREATE);
    CHECK(nh >= 0, "made %s", path);
    if (nh >= 0)
        handle_close(nh);
    reload();
    CHECK(layout_sequence("f01 f02 f03 f04 f05 f00 f06 f07 f08 f09 f10 f11 a-new"),
          "a new icon goes at the end");
    file_delete(path);
    reload();
    /* Several selected: they go as one block, the pressed one at the drop. */
    for (size_t i = 0; i < icons.list.count; i++)
        icons.list.items[i].selected = strcmp(name_of((long)i), "f10.txt") == 0 ||
                                       strcmp(name_of((long)i), "f11.txt") == 0;
    struct gfx_rect cell0 = icons.at[icons.order[0]];
    CHECK(layout_reorder_keep("f11.txt", cell0.x + 4, cell0.y + 4) == DROP_MOVE &&
          layout_sequence("f10 f11 f01 f02 f03 f04 f05 f00 f06 f07 f08 f09"),
          "two selected, f11 pressed onto the first cell: as a block, f11 as near as it goes");
    /* Dropped past the last icon: the end. */
    CHECK(layout_reorder("f10.txt", 1200, 650) == DROP_MOVE &&
          layout_sequence("f11 f01 f02 f03 f04 f05 f00 f06 f07 f08 f09 f10"),
          "dropped past the last icon: at the end");
    /* A renamed icon keeps its rank. */
    CHECK(sequence_rename(desktop.settings, "f00.txt", "g00.txt") == 0, "renamed");
    {
        int32_t rank = -1;
        CHECK(sequence_rank(desktop.settings, "g00.txt", &rank) && rank == 6 &&
              !sequence_rank(desktop.settings, "f00.txt", &rank), "the rank goes with the name");
        CHECK(sequence_rename(desktop.settings, "g00.txt", "f00.txt") == 0, "renamed back");
    }
    /* A sort chosen ends the own order. */
    icons_sort(SORT_NAME);
    CHECK(!icons_order_custom() && sequence_count(desktop.settings) == 0 &&
          layout_sequence("f00 f01 f02 f03 f04 f05 f06 f07 f08 f09 f10 f11"),
          "Sort by name: the own order forgotten, by name again");
    /* ... and back: they stay as auto arrange put them, saved so. */
    p.arrange = DESK_ARRANGE_FREE;
    layout_use(&p);
    places_want(desktop.settings, "f00.txt", &w);
    CHECK(layout_flows() && w.saved && !w.free && w.column == 0 && w.row == 0,
          "back to free: the places kept as they stood");

    /* Align to grid turned on: a free icon snaps to its nearest cell, and
     * that is saved. */
    layout_drop(index_of("f02.txt"), 400, 150);
    places_want(desktop.settings, "f02.txt", &w);
    CHECK(w.free, "f02 placed freely");
    p.snap = true;
    layout_use(&p);
    places_want(desktop.settings, "f02.txt", &w);
    struct gfx_rect snapped = icons.at[index_of("f02.txt")];
    int32_t c, r;
    int32_t lx, ly;
    desk_grid_from_screen(&icons.grid, snapped.x, snapped.y, &lx, &ly);
    desk_grid_nearest(&icons.grid, lx, ly, &c, &r);
    struct gfx_rect cell = cell_at(c, r);
    CHECK(w.saved && !w.free && snapped.x == cell.x && snapped.y == cell.y &&
          layout_sound(desktop.work), "snapped to (%d,%d) and saved as %d,%d", snapped.x,
          snapped.y, (int)w.column, (int)w.row);

    /* Hostile values written by hand: the defaults, or pulled into range. */
    settings_set_string(desktop.settings, DESK_ICONS_SECTION, "size", "enormous");
    settings_set_int(desktop.settings, DESK_ICONS_SECTION, "margin_x", -50);
    settings_set_int(desktop.settings, DESK_ICONS_SECTION, "gap_y", 1000000);
    settings_set_string(desktop.settings, DESK_ICONS_SECTION, "margin_y", "lots");
    settings_set_int(desktop.settings, DESK_ICONS_SECTION, "arrange", 7);
    settings_set_string(desktop.settings, DESK_ICONS_SECTION, "start", "../../etc");
    settings_save(desktop.settings);
    icons_settings_changed();
    CHECK(icons.prefs.size == DESK_ICON_MEDIUM && icons.prefs.margin_x == 0 &&
          icons.prefs.gap_y == DESK_GAP_MAX && icons.prefs.margin_y == DESK_MARGIN_DEFAULT &&
          icons.prefs.arrange == DESK_ARRANGE_FREE && icons.prefs.start == DESK_START_TOP_LEFT &&
          layout_sound(desktop.work), "hostile values: the defaults or in range");
    /* Damaged free entries: no place. */
    static const char *const bad[] = { "@-1,5,f03.txt", "@99999,1,f03.txt", "@1,2",
                                       "@,,f03.txt", "@1,2,f04.txt", "@@1,2,f03.txt",
                                       "@1,2,f03.txt\nx" };
    char key[PLACE_KEY_SIZE];
    uint64_t h = 0xCBF29CE484222325ull;
    for (const unsigned char *q = (const unsigned char *)"f03.txt"; *q != '\0'; q++) {
        h ^= *q;
        h *= 0x100000001B3ull;
    }
    snprintf(key, sizeof key, "p%016llx", (unsigned long long)h);
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        settings_set_string(desktop.settings, "icons", key, bad[i]);
        places_want(desktop.settings, "f03.txt", &w);
        CHECK(!w.saved, "a damaged free entry is no place: \"%s\"", bad[i]);
    }
    settings_set_string(desktop.settings, "icons", key, "@32767,32767,f03.txt");
    places_want(desktop.settings, "f03.txt", &w);
    CHECK(w.saved && w.free && w.x == 32767, "the farthest free place reads");
    relayout(false);
    CHECK(layout_sound(desktop.work), "and is pulled onto the screen");

    /* Back as it was. */
    settings_close(desktop.settings);
    desktop.settings = was_settings;
    desktop.work = was_work;
    desktop.choices.scale = was_scale;
    icons.available = false;
    listing_free(&icons.list);
    memset(&icons.list, 0, sizeof icons.list);
    icons.shown = 0;
    icons.more = false;
    desk_icon_prefs_default(&icons.prefs);
    snprintf(path, sizeof path, "%s/desktop.conf", root);
    file_delete(path);
}

/* The icons' own rules, in `root`: names, the grid, drops. */
static void selftest_basics(const char *root)
{
    char out[FILE_PATH_MAX], sub[FILE_PATH_MAX];

    /* New folder, New folder (2), (3); a file of the folder's name counts. */
    CHECK(create_new_item(root, true, out) == 0 && strcmp(path_name(out), "New folder") == 0,
          "first folder: %s", out);
    CHECK(create_new_item(root, true, out) == 0 &&
          strcmp(path_name(out), "New folder (2)") == 0, "second folder: %s", out);
    CHECK(create_new_item(root, true, out) == 0 &&
          strcmp(path_name(out), "New folder (3)") == 0, "third folder: %s", out);
    CHECK(exists(root, "New folder (2)", FILE_TYPE_DIR), "it is a folder");
    /* Text files: the number goes before the extension. */
    CHECK(create_new_item(root, false, out) == 0 &&
          strcmp(path_name(out), "New text file.txt") == 0, "first file: %s", out);
    CHECK(create_new_item(root, false, out) == 0 &&
          strcmp(path_name(out), "New text file (2).txt") == 0, "second file: %s", out);
    CHECK(exists(root, "New text file (2).txt", FILE_TYPE_FILE), "it is an empty file");
    /* A gap is filled: (2) gone, the next one is (2) again. */
    path_join(root, "New text file (2).txt", out);
    CHECK(file_delete(out) == 0, "removed (2)");
    CHECK(create_new_item(root, false, out) == 0 &&
          strcmp(path_name(out), "New text file (2).txt") == 0, "the gap: %s", out);
    /* A FILE called "New folder (4)" takes that name from folders too. */
    path_join(root, "New folder (4)", sub);
    int h = file_open(sub, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
    CHECK(h >= 0, "made a file %s", sub);
    if (h >= 0)
        handle_close(h);
    CHECK(create_new_item(root, true, out) == 0 &&
          strcmp(path_name(out), "New folder (5)") == 0, "past a file: %s", out);

    /* Drops, as the wallpaper decides them: same volume moves, Ctrl
     * copies, Shift moves, a folder never into itself. */
    char folder[FILE_PATH_MAX], inner[FILE_PATH_MAX], file[FILE_PATH_MAX];
    path_join(root, "New folder", folder);
    path_join(folder, "inner", inner);
    CHECK(dir_create(inner) == 0, "made %s", inner);
    path_join(root, "New text file.txt", file);
    const char *one[] = { file };
    CHECK(drop_decide(one, 1, folder, false, false, DROP_COPY | DROP_MOVE, NULL, 0) ==
          DROP_MOVE, "same volume: move");
    CHECK(drop_decide(one, 1, folder, true, false, DROP_COPY | DROP_MOVE, NULL, 0) ==
          DROP_COPY, "Ctrl: copy");
    CHECK(drop_decide(one, 1, folder, false, true, DROP_COPY, NULL, 0) == 0,
          "Shift but no move allowed: nothing");
    CHECK(drop_decide(one, 1, folder, false, false, DROP_COPY, NULL, 0) == DROP_COPY,
          "move not allowed: copy");
    const char *self[] = { folder };
    char why[REPORT_LINE_MAX];
    CHECK(drop_decide(self, 1, inner, false, false, DROP_COPY | DROP_MOVE, why, sizeof why) == 0,
          "a folder into its own folder");
    CHECK(drop_decide(self, 1, folder, true, false, DROP_COPY | DROP_MOVE, why, sizeof why) == 0,
          "a folder into itself");
    CHECK(drop_decide(one, 1, root, false, false, DROP_COPY | DROP_MOVE, why, sizeof why) == 0,
          "moving into the folder it is in: nothing to do");
    CHECK(drop_decide(one, 1, root, true, false, DROP_COPY | DROP_MOVE, why, sizeof why) ==
          DROP_COPY, "copying there is fine (\"- Copy\")");
}

/* The shared field's other uses (look/edit.h, look_field): a static
 * field (LOOK_EDIT_ON), a new text (look_edit_set), a path-long buffer
 * (Files, Notepad), Settings' ASCII-only and password fields, and a
 * click in a field an app draws itself (look_text_offset). */
static char edit_path_text[FILE_PATH_MAX];
static struct look_edit edit_path = LOOK_EDIT_ON(edit_path_text);

static void selftest_look_edit(void)
{
    struct input_event key = { .type = INPUT_EVENT_KEY, .action = KEY_ACTION_PRESS };
    /* A static field works without look_edit_init; its limit is the
     * buffer's: FILE_PATH_MAX - 1 bytes. */
    key.codepoint = 'p';
    CHECK(look_edit_key(&edit_path, &key) && strcmp(edit_path_text, "p") == 0 &&
          edit_path.cursor == 1, "a static field takes typing");
    char longest[FILE_PATH_MAX + 20];
    memset(longest, 'q', sizeof longest - 1);
    longest[sizeof longest - 1] = '\0';
    look_edit_set(&edit_path, longest);
    CHECK(edit_path.length == FILE_PATH_MAX - 1 && edit_path.cursor == edit_path.length &&
          edit_path.anchor == edit_path.length, "a path buffer: %lu bytes",
          (unsigned long)edit_path.length);
    CHECK(!look_edit_key(&edit_path, &key), "no byte past FILE_PATH_MAX - 1");
    /* A new text: cut before a character it can't hold whole; the field
     * may be given its own text; what it gave up is zeroed. */
    char small[8];
    struct look_edit e;
    look_edit_init(&e, small, sizeof small, 0, "");
    e.flags = LOOK_EDIT_ASCII;
    look_edit_set(&e, "abcde\xE2\x82\xAC");            /* "abcde" and a euro sign */
    CHECK(e.length == 5 && strcmp(small, "abcde") == 0 && e.flags == LOOK_EDIT_ASCII,
          "set: cut at a character, flags kept: %s", small);
    look_edit_set(&e, e.text + 2);
    CHECK(strcmp(small, "cde") == 0 && small[4] == 0 && small[5] == 0,
          "set from its own text: %s", small);
    key.key = KEY_BACKSPACE;
    key.codepoint = 0;
    look_edit_key(&e, &key);
    CHECK(e.length == 2 && small[2] == 0 && small[3] == 0, "Backspace zeroes what it took");
    /* ASCII only: an e acute is refused, '^' (a dead key's accent) and x
     * are typed, the accent of a non-ASCII one is not. */
    look_edit_set(&e, "");
    key.key = 0;
    key.codepoint = 0xE9;
    CHECK(!look_edit_key(&e, &key) && e.length == 0, "ASCII: no e acute");
    key.codepoint = 'x';
    key.accent = '^';
    CHECK(look_edit_key(&e, &key) && strcmp(small, "^x") == 0, "ASCII: ^ and x: %s", small);
    key.accent = 0xB4;                                 /* an acute accent, not ASCII */
    look_edit_key(&e, &key);
    CHECK(strcmp(small, "^xx") == 0, "ASCII: a non-ASCII accent left out: %s", small);
    key.accent = 0;
    /* Without the flag the same field takes UTF-8 (the accent too). */
    e.flags = 0;
    key.codepoint = 0xE9;
    CHECK(look_edit_key(&e, &key) && strcmp(small, "^xx\xC3\xA9") == 0, "UTF-8: e acute");
    /* A password: Ctrl+X doesn't cut (nothing is copied out). */
    look_edit_set(&e, "secret");
    e.flags = LOOK_EDIT_ASCII | LOOK_EDIT_SECRET;
    look_edit_select(&e, 0, e.length);
    key.key = KEY_X;
    key.codepoint = 'x';
    key.modifiers = MOD_CTRL;
    look_edit_key(&e, &key);
    CHECK(e.length == 6 && strcmp(small, "secret") == 0, "a password isn't cut: %s", small);
    key.modifiers = 0;
    /* A password's dots are 10 pixels a character: a click lands on a
     * character's edge by count, whatever its bytes. */
    struct gfx_rect box = gfx_rect_make(100, 100, 200, 30);
    const char *mixed = "\xC3\xA9\xE2\x82\xAC" "a";   /* e acute, euro, a: 2 + 3 + 1 bytes */
    CHECK(look_field_offset_flags(box, mixed, 6, 0, box.x + 10 + 11, LOOK_SECRET) == 2,
          "a click after the first dot");
    CHECK(look_field_offset_flags(box, mixed, 6, 0, box.x + 10 + 19, LOOK_SECRET) == 5,
          "a click after the second dot");
    CHECK(look_field_offset_flags(box, mixed, 6, 0, box.x + 500, LOOK_SECRET) == 6,
          "a click past the dots");
    /* A field an app draws itself (Files): the nearest character edge. */
    const struct gfx_font *font = look_font(LOOK_FONT_NORMAL);
    int32_t ab = gfx_text_width_n(font, "ab", 2);
    CHECK(look_text_offset(font, "abc", 3, -20) == 0, "left of the text: its start");
    CHECK(look_text_offset(font, "abc", 3, ab) == 2, "at a character edge: that edge");
    CHECK(look_text_offset(font, "abc", 3, 10000) == 3, "right of the text: its end");
}

/*
 * `desktop --selftest`: what the icons do, without a screen, in
 * /tmp/desktop-selftest-PID (removed at the end, also after failures):
 * New folder / New text file naming with collisions, where a drop goes
 * and what it does (fileops' rules, as the desktop asks them), a drop on
 * the Trash (always a move; what is refused), the rename box (200- and
 * 255-byte names, the stem selected, Shift and mouse selection, renames
 * on disk) and the shared field's other uses (look/edit.h), the grid's
 * places (selftest.c: saved places, collisions, moves, a smaller grid, "N
 * more", desktop.conf written and read back, free places; K1023's
 * layouts: every corner, the panel at each edge, free drops kept across a
 * restart, pulled onto a smaller screen, the modes switched, hostile
 * values)
 * and the copy queue (selftest.c: four at once, the rest waiting, Cancel,
 * the order they start and end in). `only` runs one part:
 * "trash-rename" (the Trash and the rename box), "places" or "jobs"
 * (src/proc/desktop_dnd_test.c runs them on their own too). Prints one
 * line per failure; the exit code is the number of failed checks (capped
 * at 100).
 */
/* The shortcut mark as the desktop draws it (fileops/shortcut_badge.c):
 * a white tile at the icon's bottom left, the accent arrow on it, and
 * nothing drawn outside it - at 48 pixels and at the smallest size. */
static void selftest_shortcut_badge(void)
{
    static uint32_t px[48 * 48];
    struct gfx_surface s;
    gfx_surface_init(&s, px, 48, 48, 48);
    gfx_clear(&s, gfx_rgb(0, 0, 0));
    int32_t b = SHORTCUT_BADGE_PX(48);
    CHECK(b == 18, "18 pixels on a 48-pixel icon: %d", (int)b);
    shortcut_badge_draw(&s, 0, 48 - b, b, gfx_rgb(0x2D, 0x7D, 0xD2));
    uint32_t tile = px[45 * 48 + 15], arrow = px[39 * 48 + 7], outside = px[10 * 48 + 30];
    CHECK((tile & 0xFFFFFF) == 0xFFFFFF, "the tile is white: %08x", tile);
    CHECK((arrow & 0xFF) > ((arrow >> 16) & 0xFF) + 60, "the arrow is in the accent: %08x",
          arrow);
    CHECK((outside & 0xFFFFFF) == 0, "nothing outside the mark: %08x", outside);
    bool inside = true;
    for (int y = 0; y < 48; y++)
        for (int x = 0; x < 48; x++)
            if ((x >= b || y < 48 - b) && (px[y * 48 + x] & 0xFFFFFF) != 0)
                inside = false;
    CHECK(inside, "the mark stays in its %d-pixel square", (int)b);
    /* The smallest (a 16-pixel list icon), and a corner that is clipped. */
    static uint32_t small[16 * 16];
    gfx_surface_init(&s, small, 16, 16, 16);
    gfx_clear(&s, 0);
    b = SHORTCUT_BADGE_PX(16);
    shortcut_badge_draw(&s, 0, 16 - b, b, gfx_rgb(0x2D, 0x7D, 0xD2));
    shortcut_badge_draw(&s, -4, 12, b, gfx_rgb(0x2D, 0x7D, 0xD2));
    CHECK(b == 6 && (small[15 * 16 + 1] & 0xFFFFFF) != 0, "a 6-pixel mark on 16 pixels");
}

/* What a job's box says (job_info) for known progress: the line from
 * transferk's current name or, without one, the first item "and the
 * rest"; the bar by bytes, by items without bytes, not known while
 * transferk still lists the items; counts past the whole held to it;
 * a waiting job; and each box's title. */
static void selftest_job_box(void)
{
    static char paths[2][FILE_PATH_MAX] = { "/home/a/Desktop/photos", "/home/a/notes.txt" };
    struct desk_job j = { .started = true, .paths = paths, .count = 2 };
    struct job_box b;
    job_info(&j, &b);
    CHECK(strcmp(b.line, "Copying photos and the rest") == 0 && b.info.permille == -1 &&
          strcmp(b.detail, "Getting the list of items ready") == 0,
          "listing, no name yet: \"%s\" / \"%s\" / %d", b.line, b.detail, (int)b.info.permille);
    j.items_total = 40;
    job_info(&j, &b);
    CHECK(b.info.permille == -1 && strstr(b.detail, "40 so far") != NULL,
          "still listing: no share, the count so far (%s)", b.detail);
    /* Bytes known, no item count (one big file, as transferk once sent
     * it): the bar goes by bytes, no "0 of 0 items" (owner, Legion). */
    j.items_total = 0;
    j.counted = 1;
    j.bytes_total = 1000;
    j.bytes_done = 205;
    job_info(&j, &b);
    CHECK(b.info.permille == 205 && strstr(b.detail, "items") == NULL &&
              strstr(b.detail, " of ") != NULL,
          "bytes without an item count: %d, %s", (int)b.info.permille, b.detail);
    j.items_total = 40;
    j.items_done = 10;
    j.bytes_total = 4000000;
    j.bytes_done = 2000000;
    strlcpy(j.current, "IMG_0042.jpg", sizeof j.current);
    job_info(&j, &b);
    CHECK(strcmp(b.line, "Copying IMG_0042.jpg") == 0 && b.info.permille == 500 &&
          strncmp(b.detail, "10 of 40 items - ", 17) == 0,
          "by bytes, transferk's name: \"%s\" / \"%s\" / %d", b.line, b.detail,
          (int)b.info.permille);
    j.bytes_total = 0;
    job_info(&j, &b);
    CHECK(b.info.permille == 250 && strcmp(b.detail, "10 of 40 items") == 0,
          "no bytes: by items (%d, %s)", (int)b.info.permille, b.detail);
    j.items_done = 90;
    j.bytes_total = 10;
    j.bytes_done = 1u << 30;
    job_info(&j, &b);
    CHECK(b.info.permille == 1000 && strncmp(b.detail, "40 of 40 items", 14) == 0,
          "counts past the whole held to it (%d, %s)", (int)b.info.permille, b.detail);
    j.bytes_total = 1ull << 60;
    j.bytes_done = 1ull << 59;
    job_info(&j, &b);
    CHECK(b.info.permille == 500, "huge sizes don't overflow: %d", (int)b.info.permille);
    j.move = true;
    j.trash = true;
    job_info(&j, &b);
    CHECK(strcmp(b.line, "Moving to the Trash IMG_0042.jpg") == 0 &&
          strcmp(job_box_title(&j), "Moving to the Trash") == 0,
          "a Delete's box: \"%s\", \"%s\"", b.line, job_box_title(&j));
    j.trash = false;
    CHECK(strcmp(job_box_title(&j), "Moving to the desktop") == 0, "a move's title");
    j.move = false;
    CHECK(strcmp(job_box_title(&j), "Copying to the desktop") == 0, "a copy's title");
    j.started = false;
    job_info(&j, &b);
    CHECK(strcmp(b.line, "Waiting for its turn") == 0 && b.info.permille == -1,
          "waiting: says so, no share");
}

int icons_selftest(const char *only)
{
    char root[FILE_PATH_MAX];
    snprintf(root, sizeof root, "/tmp/desktop-selftest-%lld", (long long)getpid());
    CHECK(dir_create(root) == 0, "made %s", root);
    bool all = only == NULL;
    if (all)
        selftest_basics(root);
    if (all || strcmp(only, "trash-rename") == 0) {
        selftest_trash_drop(root);
        selftest_rename_box(root);
        selftest_look_edit();
    }
    if (all || strcmp(only, "places") == 0) {
        places_selftest(root);
        selftest_layout(root);
    }
    if (all || strcmp(only, "jobs") == 0) {
        selftest_job_box();
        jobs_selftest(root);
    }
    if (all) {
        micpill_selftest();
        selftest_shortcut_badge();
        notify_selftest(root);
    }

    /* Cleaning up, whatever happened. */
    struct op_report r;
    report_init(&r);
    delete_tree(root, &r, NULL);
    struct file_info info;
    CHECK(file_lstat(root, &info) == -ENOENT, "removed %s", root);
    if (failures == 0)
        printf("desktop selftest: all %d checks passed\n", checks);
    return failures > 100 ? 100 : failures;
}
