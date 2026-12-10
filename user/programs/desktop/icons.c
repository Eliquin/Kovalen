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
 * THE GRID
 * The icons stand in columns from the top left of the work area (the
 * screen less the panel or the taskbar), top to bottom and then the next
 * column, sorted as Files sorts by name: folders first, then "file2"
 * before "file10". Positions are not saved - the grid is the order.
 * Icons that don't fit on the screen are not shown (Files shows them).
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
 *   Delete               to the Trash (fileops' trash_put, as Files)
 *   Ctrl+C / X / V, A    copy, cut, paste (the system clipboard, as
 *                        Files), select all
 *   arrows, Home, End    move the selection (Shift: extend it)
 *   Alt+Enter            Properties (`files --properties PATH`)
 *   right-click          an icon: Open, Cut, Copy, Rename, Delete,
 *                        Properties; the wallpaper: New folder, New text
 *                        file, Paste, and the desktop's own items (main.c)
 * New folder and New text file are made at once under a free name -
 * "New folder", "New folder (2)"... (fileops' free_destination) - and
 * the in-place rename starts on them.
 *
 * DRAG AND DROP (dnd.c carries it)
 * Icons are dragged off after a few pixels, to any window that takes
 * files (Files) or onto a folder icon. Dropping on the wallpaper puts
 * things into ~/Desktop, on a folder icon into that folder; copy or move
 * as fileops' drop_decide says (Windows' rules). The copy or move runs on
 * a thread of its own, so the screen never stops: a box with Cancel
 * appears when it takes more than a moment, and what went wrong is said
 * at the end, as Files says it.
 *
 * KEEPING UP
 * Every two seconds the folder's modification time is looked at (one
 * stat, as Files watches the folder it shows); a change reads the folder
 * again, keeping the selection by name. Everything done here reads it at
 * once.
 */
#include "desktop.h"
#include "fileops/fileops.h"
#include "look/edit.h"

#define CELL_W          86          /* one icon with its name             */
#define CELL_H          92
#define GRID_MARGIN     10
#define ICON_PX         48
#define LABEL_TOP       56          /* the name, below the picture        */
#define POLL_MS         2000        /* look at the folder this often      */
#define JOB_POLL_MS     100         /* ... at a running copy              */
#define JOB_BOX_MS      600         /* a copy this long gets its box      */
#define DOUBLE_CLICK_MS 500
#define DRAG_PIXELS     6           /* a press moved this far is a drag   */

static struct {
    bool            available;          /* there is a Desktop folder       */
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
} icons = { .focus = -1, .anchor = -1, .press_index = -1, .last_click_index = -1,
            .drop_index = -1 };

/* ------------------------------------------------------------- grid -- */

static struct gfx_rect grid_area(void)
{
    struct gfx_rect w = work_area();
    return gfx_rect_make(w.x + GRID_MARGIN, w.y + GRID_MARGIN, w.w - 2 * GRID_MARGIN,
                         w.h - 2 * GRID_MARGIN);
}

/* Column-major: index -> (column, row) with `rows` icons per column. */
static void grid_place(long index, long rows, long *column, long *row)
{
    if (rows < 1)
        rows = 1;
    *column = index / rows;
    *row = index % rows;
}

static long grid_rows(void)
{
    long rows = grid_area().h / CELL_H;
    return rows < 1 ? 1 : rows;
}

/* How many icons are shown (the ones that fit on the screen). */
static long shown_count(void)
{
    if (!icons.available)
        return 0;
    long columns = grid_area().w / CELL_W;
    long fit = (columns < 1 ? 1 : columns) * grid_rows();
    return (long)icons.list.count < fit ? (long)icons.list.count : fit;
}

static struct gfx_rect cell_rect(long index)
{
    struct gfx_rect a = grid_area();
    long column, row;
    grid_place(index, grid_rows(), &column, &row);
    return gfx_rect_make(a.x + (int32_t)column * CELL_W, a.y + (int32_t)row * CELL_H, CELL_W,
                         CELL_H);
}

/* The part of a cell that is "the icon": picture and name, a little in. */
static struct gfx_rect hit_rect(long index)
{
    return gfx_rect_inset(cell_rect(index), -3);
}

static struct gfx_rect rename_rect(long index)
{
    struct gfx_rect c = cell_rect(index);
    return gfx_rect_make(c.x - 12, c.y + LABEL_TOP, c.w + 24, desktop.font->line_height + 10);
}

/* All the cells in use (to repaint after a change). */
static struct gfx_rect grid_used(long count)
{
    if (count <= 0)
        return gfx_rect_make(0, 0, 0, 0);
    struct gfx_rect a = grid_area();
    long rows = grid_rows(), columns = (count + rows - 1) / rows;
    long tall = count < rows ? count : rows;
    return gfx_rect_make(a.x - 8, a.y - 8, (int32_t)columns * CELL_W + 16,
                         (int32_t)tall * CELL_H + 16);
}

static long icon_at(int32_t x, int32_t y)
{
    long n = shown_count();
    for (long i = 0; i < n; i++)
        if (gfx_rect_contains(hit_rect(i), x, y))
            return i;
    return -1;
}

static void damage_icon(long index)
{
    if (index >= 0 && index < shown_count())
        damage(gfx_rect_inset(cell_rect(index), 8));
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

/* Read the folder again, keeping the selection, the focus and a rename
 * by name. */
static void reload(void)
{
    if (!icons.available)
        return;
    long before = shown_count();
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
        listing_sort(&fresh, SORT_NAME, false);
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
    if (icons.renaming) {
        icons.rename_index = index_of(icons.rename_from);
        if (icons.rename_index < 0)
            icons.renaming = icons.rename_selecting = false;   /* it went away */
    }
    if (icons.select_after[0] != '\0') {
        long i = index_of(icons.select_after);
        if (i >= 0) {
            for (size_t k = 0; k < icons.list.count; k++)
                icons.list.items[k].selected = (long)k == i;
            icons.focus = icons.anchor = i;
            if (icons.rename_after && i < shown_count())
                rename_open(i);
        }
        icons.select_after[0] = '\0';
        icons.rename_after = false;
    }
    icons.drop_known = false;
    long after = shown_count();
    damage(grid_used(before > after ? before : after));
}

void icons_init(void)
{
    icons.available = desktop_folder(icons.folder, true) == 0;
    if (!icons.available) {
        listing_free(&icons.list);
        memset(&icons.list, 0, sizeof icons.list);
        return;
    }
    reload();
    icons.next_poll = desktop.now + POLL_MS;
}

bool icons_available(void)
{
    return icons.available;
}

/* ------------------------------------------------------- the background job -- */

/*
 * A copy or move into the Desktop folder (a drop, a paste) on a thread of
 * its own: fileops' copy_tree / move_tree with their reports, never
 * overwriting (free_destination names a copy "x (2)"). What could be
 * checked beforehand was checked on the main thread (drop_problem,
 * paste_problem); the thread only copies, and stops at the next file or
 * 64 KiB when `cancel` is set (the box closed).
 */
static struct {
    bool              running;
    thread_t          thread;
    char            (*paths)[FILE_PATH_MAX];
    size_t            count;
    char              dest[FILE_PATH_MAX];
    bool              move;
    struct op_report  report;
    volatile uint32_t cancel;
    volatile uint32_t finished;
    volatile uint32_t item;             /* the one being worked on          */
    uint64_t          started;
    uint32_t          box;              /* the progress box's window id     */
    uint64_t          clip_sequence;    /* a paste of Cut files: clear it    */
    bool              clip_clear;
} job;

static bool job_progress(void *context, const struct op_report *r, const char *verb,
                         const char *current)
{
    (void)context;
    (void)r;
    (void)verb;
    (void)current;
    return __atomic_load_n(&job.cancel, __ATOMIC_ACQUIRE) == 0;
}

static int job_thread(void *argument)
{
    (void)argument;
    struct op_context ctx = { job_progress, NULL, 0 };
    for (size_t i = 0; i < job.count && !job.report.cancelled; i++) {
        __atomic_store_n(&job.item, (uint32_t)i, __ATOMIC_RELEASE);
        if (__atomic_load_n(&job.cancel, __ATOMIC_ACQUIRE)) {
            job.report.cancelled = true;
            break;
        }
        const char *from = job.paths[i];
        char parent[FILE_PATH_MAX], target[FILE_PATH_MAX];
        path_parent(from, parent);
        struct file_info info;
        bool is_folder = file_stat(from, &info) == 0 && info.type == FILE_TYPE_DIR;
        int err = free_destination(job.dest, path_name(from), is_folder,
                                   strcmp(parent, job.dest) == 0, target);
        if (err < 0) {
            report_failure(&job.report, "find a free name for", from, err);
            continue;
        }
        if (strcmp(path_name(target), path_name(from)) != 0)
            job.report.renamed++;
        if (job.move)
            move_tree(from, target, &job.report, &ctx);
        else
            copy_tree(from, target, &job.report, &ctx);
    }
    __atomic_store_n(&job.finished, 1, __ATOMIC_RELEASE);
    return 0;
}

/* Start copying (or moving) `paths` into `dest`. They were checked. */
static void job_start(const char *const *paths, size_t count, const char *dest, bool move)
{
    if (job.running) {
        message_box("Desktop", "Another copy to the desktop is still going on. Try again "
                    "when it has finished.", "info");
        return;
    }
    memset(&job, 0, sizeof job);
    job.paths = malloc(count * FILE_PATH_MAX);
    if (job.paths == NULL) {
        message_box("Desktop", "There isn't enough memory to start the copy.", "info");
        return;
    }
    for (size_t i = 0; i < count; i++)
        strlcpy(job.paths[i], paths[i], FILE_PATH_MAX);
    job.count = count;
    strlcpy(job.dest, dest, sizeof job.dest);
    job.move = move;
    report_init(&job.report);
    job.started = desktop.now;
    if (thread_create(&job.thread, job_thread, NULL) < 0) {
        free(job.paths);
        job.paths = NULL;
        message_box("Desktop", "The copy couldn't be started (no thread for it). Try again, "
                    "or use Files.", "info");
        return;
    }
    job.running = true;
}

/* The copy finished: say how it went if anything went wrong. */
static void job_finish(void)
{
    thread_join(job.thread, NULL);
    job.running = false;
    if (job.box != 0)
        dialog_close_id(job.box);
    if (job.move && job.clip_clear && job.report.failures == 0 && !job.report.cancelled)
        clipboard_clear(job.clip_sequence);
    const struct op_report *r = &job.report;
    if (r->failures > 0 || r->cancelled) {
        char text[400];
        size_t n = (size_t)snprintf(text, sizeof text, "%s %u of %lu items %s.",
                                    r->cancelled ? "Cancelled:" : "Not everything went:",
                                    r->items, (unsigned long)job.count,
                                    job.move ? "were moved" : "were copied");
        for (int i = 0; i < REPORT_LINES && n < sizeof text; i++)
            if (r->lines[i][0] != '\0')
                n += (size_t)snprintf(text + n, sizeof text - n, "\n\n%s", r->lines[i]);
        message_box(job.move ? "Move" : "Copy", text, "info");
    }
    free(job.paths);
    job.paths = NULL;
    reload();
}

static void job_tick(void)
{
    if (!job.running)
        return;
    if (__atomic_load_n(&job.finished, __ATOMIC_ACQUIRE)) {
        job_finish();
        return;
    }
    char text[200];
    uint32_t item = __atomic_load_n(&job.item, __ATOMIC_ACQUIRE);
    snprintf(text, sizeof text, "%s %u of %lu: %s\n\nCancel stops after the file being %s.",
             job.move ? "Moving" : "Copying", item + 1, (unsigned long)job.count,
             path_name(job.paths[item < job.count ? item : 0]), job.move ? "moved" : "copied");
    if (job.box == 0 && desktop.now - job.started >= JOB_BOX_MS) {
        job.box = progress_box_open(job.move ? "Moving to the desktop" : "Copying to the desktop",
                                    text);
        if (job.box == 0)
            job.box = UINT32_MAX;       /* no box: no way to cancel either */
    } else if (job.box != 0 && job.box != UINT32_MAX) {
        if (window_find(job.box) == NULL) {
            __atomic_store_n(&job.cancel, 1, __ATOMIC_RELEASE);   /* closed: stop */
            job.box = UINT32_MAX;
        } else {
            progress_box_update(job.box, text);
        }
    }
}

uint64_t icons_tick(void)
{
    job_tick();
    if (!icons.available)
        return UINT64_MAX;
    if (desktop.now >= icons.next_poll) {
        icons.next_poll = desktop.now + POLL_MS;
        struct file_info info;
        int64_t now = 0;
        unix_time(&now);
        int err = file_stat(icons.folder, &info);
        /* Changed - or changed within the second it was read in, which
         * the time alone can't tell (seconds): read it again then. */
        if (err < 0 || info.modified != icons.modified ||
            (icons.modified == icons.read_at && now > icons.read_at))
            reload();
    }
    uint64_t wait = icons.next_poll - desktop.now;
    if (job.running && wait > JOB_POLL_MS)
        wait = JOB_POLL_MS;
    return wait;
}

/* ------------------------------------------------------------ drawing -- */

static void draw_label(struct gfx_surface *s, long index, struct gfx_rect cell)
{
    const struct gfx_font *font = desktop.font;
    const char *name = name_of(index);
    size_t length = strlen(name), next = 0;
    int32_t width = CELL_W - 6, y = cell.y + LABEL_TOP;
    for (int line = 0; line < 2 && length > 0; line++) {
        size_t n = line == 1 ? length : gfx_text_line(font, name, length, width, &next);
        if (line == 1 || n >= length) {
            /* The last line: what is left, cut with "..." if too long. */
            int32_t w = gfx_text_width_n(font, name, length);
            int32_t x = cell.x + (CELL_W - (w < width ? w : width)) / 2;
            char rest[FILE_NAME_MAX];
            strlcpy(rest, name, length + 1 < sizeof rest ? length + 1 : sizeof rest);
            gfx_draw_text_fit(s, font, x + 1, y + 1, rest, width, gfx_rgba(0, 0, 0, 0xC0));
            gfx_draw_text_fit(s, font, x, y, rest, width, TEXT_LIGHT);
            break;
        }
        int32_t w = gfx_text_width_n(font, name, n);
        int32_t x = cell.x + (CELL_W - w) / 2;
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

void icons_draw(struct gfx_surface *s)
{
    long n = shown_count();
    for (long i = 0; i < n; i++) {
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
        const struct icon *picture = icon_get(kind_icon_name((enum item_kind)it->kind));
        gfx_blend(s, cell.x + (CELL_W - ICON_PX) / 2, cell.y + 4, &picture->large,
                  gfx_surface_rect(&picture->large), 255);
        if (!icons.renaming || i != icons.rename_index)
            draw_label(s, i, cell);
    }
    /* The rename box last: it is wider than its cell, over the next ones. */
    if (icons.renaming && icons.rename_index >= 0 && icons.rename_index < n &&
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

static void select_range(long from, long to, bool add)
{
    if (from < 0)
        from = to;
    long lo = from < to ? from : to, hi = from < to ? to : from;
    for (long i = 0; i < (long)icons.list.count; i++) {
        bool on = (i >= lo && i <= hi) || (add && icons.list.items[i].selected);
        if (icons.list.items[i].selected != on) {
            icons.list.items[i].selected = on;
            damage_icon(i);
        }
    }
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
    if (it->kind == KIND_FOLDER) {
        const char *argv[] = { "files", path };
        err = program_launch_argv("files", argv, 2);
    } else {
        char program[FILE_PATH_MAX];
        open_program_for(path, (enum item_kind)it->kind, program);
        if (strcmp(program, path) == 0) {
            const char *argv[] = { name_of(index) };
            err = program_launch_argv(path, argv, 1);
        } else {
            const char *argv[] = { program, path };
            err = program_launch_argv(program, argv, 2);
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
    if (index < 0 || index >= shown_count())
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

/* Delete: to the Trash, as Files does. Desktop and Trash are both in the
 * home, so this is a rename each - done here, at once. */
static void trash_selected(void)
{
    size_t count;
    char (*paths)[FILE_PATH_MAX] = selected_paths(&count);
    if (paths == NULL)
        return;
    char trash[FILE_PATH_MAX];
    if (trash_folder(trash) < 0) {
        message_box("Delete", "There is no Trash (no home folder): use Files to delete.",
                    "info");
        free(paths);
        return;
    }
    struct op_report r;
    report_init(&r);
    for (size_t i = 0; i < count; i++)
        trash_put(trash, paths[i], NULL, 0, &r, NULL);
    free(paths);
    reload();
    if (r.failures > 0) {
        char text[400];
        size_t n = (size_t)snprintf(text, sizeof text, "Not everything could be moved to the "
                                    "Trash.");
        for (int i = 0; i < REPORT_LINES && n < sizeof text; i++)
            if (r.lines[i][0] != '\0')
                n += (size_t)snprintf(text + n, sizeof text - n, "\n\n%s", r.lines[i]);
        message_box("Delete", text, "info");
    }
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
    return icons.available && clipboard_has(CLIPBOARD_FILES);
}

/* Check `paths` for a copy (or move) into `dest` on this thread, then
 * start it on the job's. Refusals are said at once. */
static void transfer(const char *const *paths, size_t count, const char *dest, bool move,
                     const char *what)
{
    char why[REPORT_LINE_MAX];
    if (drop_problem(paths, count, dest, move ? DROP_MOVE : DROP_COPY, why, sizeof why) != NULL) {
        message_box(what, why, "info");
        return;
    }
    job_start(paths, count, dest, move);
}

void icons_paste(void)
{
    if (!icons.available)
        return;
    struct clipboard_files f;
    if (clipboard_get_files(&f) < 0 || f.count == 0)
        return;
    transfer((const char *const *)f.paths, f.count, icons.folder, f.cut, "Paste");
    if (job.running && f.cut) {
        job.clip_clear = true;          /* moved: off the clipboard after */
        job.clip_sequence = f.sequence;
    }
    clipboard_files_free(&f);
}

/* ------------------------------------------------------ the icon menu -- */

enum { IM_OPEN, IM_SEP1, IM_CUT, IM_COPY, IM_PASTE, IM_SEP2, IM_RENAME, IM_DELETE, IM_SEP3,
       IM_PROPERTIES, IM_COUNT };

static void icon_menu_chosen(int index, void *context)
{
    (void)context;
    switch (index) {
    case IM_OPEN:       open_selected(); break;
    case IM_CUT:        clipboard_set(true); break;
    case IM_COPY:       clipboard_set(false); break;
    case IM_PASTE:      icons_paste(); break;
    case IM_RENAME:     rename_start(icons.focus); break;
    case IM_DELETE:     trash_selected(); break;
    case IM_PROPERTIES: properties_of(icons.focus); break;
    default:            break;
    }
}

static void open_icon_menu(int32_t x, int32_t y)
{
    bool one = selected_count() == 1;
    /* Paste into a folder icon would need its own target; the menu pastes
     * onto the desktop, as the wallpaper's does. */
    struct menu_item items[IM_COUNT] = {
        [IM_OPEN]       = { "Open", false, true },
        [IM_SEP1]       = { NULL, false, false },
        [IM_CUT]        = { "Cut", false, false },
        [IM_COPY]       = { "Copy", false, false },
        [IM_PASTE]      = { "Paste", !icons_can_paste(), false },
        [IM_SEP2]       = { NULL, false, false },
        [IM_RENAME]     = { "Rename", !one, false },
        [IM_DELETE]     = { "Delete", false, false },
        [IM_SEP3]       = { NULL, false, false },
        [IM_PROPERTIES] = { "Properties", !one, false },
    };
    menu_open(x, y, false, items, IM_COUNT, icon_menu_chosen, NULL);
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
        dnd_start_internal(list, count, DROP_COPY | DROP_MOVE);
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
    long n = shown_count();
    for (long i = 0; i < n; i++) {
        struct gfx_rect c = cell_rect(i);
        struct gfx_rect body = gfx_rect_make(c.x + 10, c.y + 4, CELL_W - 20, CELL_H - 12);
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

/* Move the focus with an arrow: up/down within a column, left/right a
 * column over. */
static void move_focus(long to, bool extend)
{
    long n = shown_count();
    if (n == 0)
        return;
    if (to < 0)
        to = 0;
    if (to >= n)
        to = n - 1;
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
    long focus = icons.focus, rows = grid_rows();
    if (ctrl && !alt) {
        switch (e->key) {
        case KEY_A:
            select_range(0, shown_count() - 1, false);
            return shown_count() > 0;
        case KEY_C: clipboard_set(false); return true;
        case KEY_X: clipboard_set(true); return true;
        case KEY_V: icons_paste(); return true;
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
    case KEY_F2:
        if (focus >= 0 && icons.list.items[focus].selected && selected_count() == 1)
            rename_start(focus);
        return true;
    case KEY_DELETE:
        trash_selected();
        return true;
    case KEY_UP:    move_focus(focus < 0 ? 0 : focus - 1, shift); return true;
    case KEY_DOWN:  move_focus(focus < 0 ? 0 : focus + 1, shift); return true;
    case KEY_LEFT:  move_focus(focus < 0 ? 0 : focus - rows, shift); return true;
    case KEY_RIGHT: move_focus(focus < 0 ? 0 : focus + rows, shift); return true;
    case KEY_HOME:  move_focus(0, shift); return true;
    case KEY_END:   move_focus(shown_count() - 1, shift); return true;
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

uint32_t icons_drag_over(const char *const *paths, size_t count, int32_t x, int32_t y,
                         uint32_t modifiers, uint32_t allowed)
{
    if (!icons.available || job.running) {
        drop_highlight(-1);
        return 0;
    }
    char dest[FILE_PATH_MAX];
    long index = drop_target(paths, count, x, y, dest);
    drop_highlight(index);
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
    drop_target(paths, count, x, y, dest);
    /* Checked again now: things may have changed since the last move. */
    transfer(paths, count, dest, action == DROP_MOVE, action == DROP_MOVE ? "Move" : "Copy");
}

void icons_drag_done(bool dropped, uint32_t action)
{
    /* Moved away from here (or copied onto a folder icon here): read the
     * folder now rather than at the next look. */
    (void)action;
    if (dropped)
        reload();
}

/* ------------------------------------------------------- the self-test -- */

static int checks, failures;

#define CHECK(condition, ...)                                                \
    do {                                                                     \
        checks++;                                                            \
        if (!(condition)) {                                                  \
            failures++;                                                      \
            printf("desktop selftest: FAILED line %d: %s\n    ", __LINE__,   \
                   #condition);                                              \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
        }                                                                    \
    } while (0)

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

    /* The grid: column-major, rows per column. */
    long column, row;
    grid_place(0, 5, &column, &row);
    CHECK(column == 0 && row == 0, "first icon top left");
    grid_place(4, 5, &column, &row);
    CHECK(column == 0 && row == 4, "fifth at the bottom of column 0");
    grid_place(5, 5, &column, &row);
    CHECK(column == 1 && row == 0, "sixth starts column 1");
    grid_place(7, 0, &column, &row);
    CHECK(column == 7 && row == 0, "no room: one row");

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
 * New folder / New text file naming with collisions, the grid's order,
 * where a drop goes and what it does (fileops' rules, as the desktop
 * asks them), a drop on the Trash (always a move; what is refused), and
 * the rename box (200- and 255-byte names, the stem selected, Shift and
 * mouse selection, renames on disk) and the shared field's other uses
 * (look/edit.h: a static field, a path-long buffer, ASCII-only and
 * password fields). With `only` "trash-rename", just the last three
 * (src/proc/desktop_dnd_test.c runs that on its own too).
 * Prints one line per failure; the exit code is the number of failed
 * checks (capped at 100).
 */
int icons_selftest(const char *only)
{
    char root[FILE_PATH_MAX];
    snprintf(root, sizeof root, "/tmp/desktop-selftest-%lld", (long long)getpid());
    CHECK(dir_create(root) == 0, "made %s", root);
    if (only == NULL)
        selftest_basics(root);
    selftest_trash_drop(root);
    selftest_rename_box(root);
    selftest_look_edit();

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
