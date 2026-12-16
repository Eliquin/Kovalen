/*
 * disks - see and change the disks: partition, format, resize, check,
 * mount.
 *
 *   disks                     open it (a window on the desktop; the whole
 *                             screen from the console)
 *   disks --selftest [DISK]   check its logic without a window (and with
 *                             DISK, a scratch disk, the kernel's jobs end
 *                             to end); exit code = failed checks
 *
 * THE WINDOW
 *   left     the disks: an icon for the bus, the model, the size, a lock
 *            when it is read-only (and why, in the header)
 *   top      the actions for what is selected; one that can't be done now
 *            is greyed out, and pointing at it says why (status bar)
 *   right    the disk's header, a proportional map of its partitions
 *            (free space hatched, the selection outlined), and a table
 *
 * KEYS
 *   Up/Down        the disk list or the partitions (whichever has focus)
 *   Left/Right     the partitions        Tab   switch between the two
 *   Enter, Menu, Shift+F10   the actions for the selection (a menu)
 *   Del  delete    Ctrl+N  create    F2  properties    F5  look again
 *   Esc  close a menu or dialog (from the console: quit)    Ctrl+Q  quit
 *
 * SAFETY (the kernel decides; see abi/disk.h)
 * Every change is a JOB the kernel checks against the disk as it is at
 * that moment and then runs in the background. The app's part: it says
 * exactly what will be lost before anything is started, asks for the
 * partition's name to be typed for another system's partition (and the
 * disk's name to erase a whole disk), sends what it SAW (expect_start /
 * expect_sectors) so a disk that changed meanwhile is refused instead of
 * hit in the wrong place, and shows the kernel's answer in words.
 *
 * NEVER FROZEN, ONLY WHAT CHANGED IS DRAWN
 * The loop waits for input at most 100 ms (a job running) or 500 ms;
 * looking at the disks only copies the kernel's description. Each part
 * of the window - toolbar, disk list, main area, status bar - is redrawn
 * only when something in it changed (app_dirty), and only that part is
 * presented. A menu or a dialog lies over everything, so while one is
 * open a change redraws all.
 */
#include "disks.h"
#include "golden.h"

/* -------------------------------------------------------------- sizes -- */

#define TOOLBAR_H      48
#define SIDEBAR_W      250
#define STATUS_H       28
#define DISK_ROW_H     58
#define HEADER_H       76
#define BANNER_H       34
#define MAP_H          64
#define ROW_H          30
#define MESSAGE_MS     10000
#define POLL_MS        500
#define JOB_POLL_MS    100
#define WINDOW_W       1020
#define WINDOW_H       660
#define MIN_SEGMENT    46
#define DIALOG_W       500

#define DIRTY_TOOLBAR  (1u << 0)
#define DIRTY_LIST     (1u << 1)
#define DIRTY_MAIN     (1u << 2)
#define DIRTY_STATUS   (1u << 3)
#define DIRTY_ALL      0xFu

/* --------------------------------------------------------------- state -- */

enum focus { FOCUS_DISKS, FOCUS_PARTS };
enum dialog_kind { DLG_NONE, DLG_CONFIRM, DLG_CREATE, DLG_RESIZE, DLG_EDIT, DLG_NEW_TABLE };

#define FIELD_MAX 4
struct field {
    const char *label;
    char        text[80];
    size_t      max;                /* bytes allowed (< sizeof text)        */
    bool        typed_name;         /* the "type the name" field            */
};

/* Things in a dialog that take a click or the keyboard focus. */
enum control {
    CTL_NONE, CTL_OK, CTL_CANCEL, CTL_FORMAT, CTL_MOUNT, CTL_TYPE, CTL_GPT, CTL_MBR,
    CTL_FIELD0,                     /* + field index                        */
};

struct dialog {
    enum dialog_kind kind;
    enum action action;
    char   title[96];
    char   body[1024];
    char   hint[160];               /* under the fields (ranges, ...)       */
    char   error[160];              /* what's wrong with what was typed     */
    struct field fields[FIELD_MAX];
    int    field_count;
    int    focus;                   /* an enum control                      */
    int    hover;
    bool   format, mount;           /* CREATE's switches                     */
    bool   show_switches;
    bool   show_type;
    int    type_index, type_count, type_original;
    bool   gpt;                     /* NEW_TABLE's choice                    */
    bool   view_only;               /* Properties that may only be looked at:
                                       no OK button, Cancel says "Close"  */
    const char *typed;              /* the name to type, or NULL             */
    char   typed_buf[DISK_NAME_MAX];
    /* What it applies to, as seen when it opened. */
    struct disk_request req;
    uint64_t min_sectors, max_sectors;
    bool   same_size_ok;            /* RESIZE: an ext4 volume smaller than its
                                       partition grows to fill it          */
};

static struct {
    struct wm_window *window;
    bool     visible, quit;
    bool     root;
    bool     standalone;            /* no desktop: our own title and close  */

    struct disk_status status;
    bool     have_status;
    struct disk_info disks[DISK_MAX];
    size_t   disk_count;
    int      disk;                  /* selected disk (index), -1             */
    char     disk_name[DISK_NAME_MAX];
    struct disk_layout layout;
    bool     have_layout;
    struct item items[ITEM_MAX];    /* table rows (with extended containers) */
    size_t   item_count;
    int      item;                  /* selected row, -1                      */
    uint64_t item_start;            /* ... remembered by where it starts     */
    int      table_scroll;

    enum focus focus;
    int      hover_disk, hover_item, hover_map, hover_tool;
    int      hover_unwritten;       /* ACT_RETRY_WRITES / _DISCARD_WRITES, -1 */
    bool     hover_close;
    char     hint[200];             /* why the pointed-at action is greyed   */

    /* The job running (started by us). */
    uint64_t job_id;
    struct disk_job job;
    bool     job_active;

    char     message[300];
    bool     message_error;
    uint64_t message_until;

    /* The context menu. */
    bool     menu_open;
    int32_t  menu_x, menu_y;
    enum action menu_items[ACT_COUNT];
    int      menu_count, menu_hover;

    struct dialog dlg;
} app;

static unsigned dirty = DIRTY_ALL;
static void app_dirty(unsigned what) { dirty |= what; }

/* ------------------------------------------------------------- layout -- */

struct layout {
    struct gfx_rect all, toolbar, close, sidebar, main, status;
    struct gfx_rect tools[ACT_COUNT];   /* empty: not on the toolbar        */
    bool   tool_labels;
    struct gfx_rect header, message, banners, map, table;
    int    banner_count;
    /* The unwritten-data banner's two buttons (empty: no such banner). */
    struct gfx_rect retry, discard;
};

/* What the toolbar offers, left to right. Mount / Unmount share a place. */
static const enum action toolbar[] = {
    ACT_CREATE, ACT_DELETE, ACT_FORMAT, ACT_RESIZE, ACT_MERGE, ACT_CHECK, ACT_MOUNT,
    ACT_EDIT, ACT_NEW_TABLE,
};
#define TOOL_COUNT (sizeof toolbar / sizeof toolbar[0])

static const struct disk_part *selected_part(void);

/* Mount or Unmount: what the shared button does now. */
static enum action mount_action(void)
{
    const struct disk_part *p = selected_part();
    return p != NULL && (p->flags & DPART_MOUNTED) ? ACT_UNMOUNT : ACT_MOUNT;
}

static int banner_count(void)
{
    int n = 0;
    if (!app.root)
        n++;
    if (app.have_layout && (app.layout.info.flags & DISK_READ_ONLY))
        n++;
    if (app.have_layout && (app.layout.info.flags & DISK_UNWRITTEN))
        n++;
    if (app.have_layout && app.layout.info.state != DISK_STATE_OK)
        n++;
    return n;
}

static void layout_compute(const struct gfx_surface *s, struct layout *l)
{
    int32_t w = s->width, h = s->height;
    memset(l, 0, sizeof *l);
    l->all = gfx_rect_make(0, 0, w, h);
    l->toolbar = gfx_rect_make(0, 0, w, TOOLBAR_H);
    l->close = app.standalone ? gfx_rect_make(w - 46, 0, 46, 40) : gfx_rect_make(0, 0, 0, 0);
    int32_t body_h = h - TOOLBAR_H - STATUS_H;
    if (body_h < 0)
        body_h = 0;
    int32_t side = w >= 720 ? SIDEBAR_W : 200;
    l->sidebar = gfx_rect_make(0, TOOLBAR_H, side, body_h);
    l->main = gfx_rect_make(side, TOOLBAR_H, w - side > 0 ? w - side : 0, body_h);
    l->status = gfx_rect_make(0, h - STATUS_H, w, STATUS_H);

    /* Toolbar buttons: with labels if they all fit, else icons only. */
    int32_t x0 = app.standalone ? 120 : 10;
    int32_t right = (l->close.w ? l->close.x : w) - 10;
    int32_t needed = 0;
    for (size_t i = 0; i < TOOL_COUNT; i++)
        needed += gfx_text_width(fonts.normal, action_names[toolbar[i]]) + 40 + 4;
    l->tool_labels = x0 + needed <= right;
    int32_t x = x0;
    for (size_t i = 0; i < TOOL_COUNT; i++) {
        enum action a = toolbar[i];
        int32_t bw = l->tool_labels ? gfx_text_width(fonts.normal, action_names[a]) + 40 : 36;
        if (a == ACT_MOUNT) {           /* as wide as the longer of the two */
            int32_t other = gfx_text_width(fonts.normal, action_names[ACT_UNMOUNT]) + 40;
            if (l->tool_labels && other > bw)
                bw = other;
        }
        if (x + bw > right)
            break;
        l->tools[a] = gfx_rect_make(x, 8, bw, 32);
        x += bw + 4;
    }

    /* The main area, top to bottom. */
    struct gfx_rect m = l->main;
    int32_t y = m.y + 8;
    l->header = gfx_rect_make(m.x + 20, y, m.w - 40, HEADER_H);
    y += HEADER_H;
    l->banner_count = banner_count();
    l->banners = gfx_rect_make(m.x + 16, y, m.w - 32, l->banner_count * (BANNER_H + 6));
    if (app.have_layout && (app.layout.info.flags & DISK_UNWRITTEN)) {
        /* Its place among the banners (draw_main's order), the buttons at
         * its right end: Discard last, Retry writes before it. */
        int index = (!app.root ? 1 : 0) + ((app.layout.info.flags & DISK_READ_ONLY) ? 1 : 0);
        int32_t by = y + index * (BANNER_H + 6) + (BANNER_H - 26) / 2;
        int32_t right = l->banners.x + l->banners.w - 6;
        int32_t dw = look_button_width(action_names[ACT_DISCARD_WRITES]);
        int32_t rw = look_button_width(action_names[ACT_RETRY_WRITES]);
        l->discard = gfx_rect_make(right - dw, by, dw, 26);
        l->retry = gfx_rect_make(right - dw - 6 - rw, by, rw, 26);
    }
    y += l->banners.h;
    if (app.message[0]) {
        l->message = gfx_rect_make(m.x + 16, y, m.w - 32, 40);
        y += 46;
    }
    l->map = gfx_rect_make(m.x + 20, y + 4, m.w - 40, MAP_H);
    y += MAP_H + 20;
    int32_t table_h = m.y + m.h - y - 8;
    l->table = gfx_rect_make(m.x + 12, y, m.w - 24, table_h > 0 ? table_h : 0);
}

/* ------------------------------------------------------- the selection -- */

static const struct disk_part *selected_part(void)
{
    if (!app.have_layout || app.item < 0 || (size_t)app.item >= app.item_count)
        return NULL;
    const struct item *it = &app.items[app.item];
    return it->kind == ITEM_PART ? &app.layout.parts[it->index] : NULL;
}

static struct context current_context(void)
{
    struct context c;
    c.layout = app.have_layout ? &app.layout : NULL;
    c.item = app.have_layout && app.item >= 0 && (size_t)app.item < app.item_count
           ? &app.items[app.item] : NULL;
    c.root = app.root;
    c.job_running = app.job_active || (app.have_status && app.status.job != 0);
    return c;
}

static bool allowed(enum action a, char *why, size_t size)
{
    struct context c = current_context();
    return action_allowed(&c, a, why, size);
}

static void select_item(int index)
{
    if (index < 0 || (size_t)index >= app.item_count)
        index = app.item_count > 0 ? 0 : -1;
    app.item = index;
    app.item_start = index >= 0 ? app.items[index].start : 0;
    app_dirty(DIRTY_MAIN | DIRTY_TOOLBAR);
}

/* ------------------------------------------------------- the kernel's -- */

static void message(bool error, const char *format, ...) PRINTF_FORMAT(2, 3);
static void message(bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(app.message, sizeof app.message, format, args);
    va_end(args);
    app.message_error = error;
    app.message_until = uptime_ms() + MESSAGE_MS;
    app_dirty(DIRTY_ALL);
}

/* Read the selected disk's layout again; keep the selection by start. */
static void load_layout(void)
{
    bool had = app.have_layout;
    app.have_layout = false;
    app.item_count = 0;
    if (app.disk < 0)
        return;
    if (disk_layout(app.disk_name, &app.layout) < 0)
        return;
    app.have_layout = true;
    app.item_count = layout_items(&app.layout, false, app.items, ITEM_MAX);
    int keep = -1;
    for (size_t i = 0; i < app.item_count; i++)
        if (had && app.items[i].start == app.item_start && keep < 0)
            keep = (int)i;
    if (keep < 0 && app.item_count > 0)
        keep = 0;
    app.item = keep;
    if (keep >= 0)
        app.item_start = app.items[keep].start;
    if (app.table_scroll > (int)app.item_count)
        app.table_scroll = 0;
}

/* Read the list of disks; keep the selected one by name. */
static void load_disks(void)
{
    long n = disk_list(app.disks, DISK_MAX);
    app.disk_count = n < 0 ? 0 : (size_t)n > DISK_MAX ? DISK_MAX : (size_t)n;
    int found = -1;
    for (size_t i = 0; i < app.disk_count; i++)
        if (strcmp(app.disks[i].name, app.disk_name) == 0)
            found = (int)i;
    if (found < 0 && app.disk_count > 0) {
        found = 0;
        app.item_start = 0;
    }
    app.disk = found;
    if (found >= 0)
        strlcpy(app.disk_name, app.disks[found].name, sizeof app.disk_name);
    else
        app.disk_name[0] = '\0';
    load_layout();
    app_dirty(DIRTY_ALL);
}

/* Cheap: has anything changed? Then read it all again. */
static void poll_status(void)
{
    struct disk_status st;
    if (disk_status(&st) < 0)
        return;
    bool changed = !app.have_status || st.serial != app.status.serial;
    bool job_changed = !app.have_status || st.job != app.status.job;
    app.status = st;
    app.have_status = true;
    if (changed)
        load_disks();
    else if (job_changed)
        app_dirty(DIRTY_TOOLBAR | DIRTY_STATUS);
}

static void choose_disk(int index)
{
    if (index < 0 || (size_t)index >= app.disk_count || index == app.disk)
        return;
    app.disk = index;
    strlcpy(app.disk_name, app.disks[index].name, sizeof app.disk_name);
    app.item_start = 0;
    app.have_layout = false;
    app.table_scroll = 0;
    load_layout();
    app_dirty(DIRTY_ALL);
}

/* ---------------------------------------------------------------- jobs -- */

static void start_job(struct disk_request *req)
{
    long id = disk_start(req);
    if (id < 0) {
        message(true, "%s", req->reply[0] ? req->reply : error_name((int)-id));
        return;
    }
    app.job_id = (uint64_t)id;
    app.job_active = true;
    memset(&app.job, 0, sizeof app.job);
    strlcpy(app.job.phase, "Starting", sizeof app.job.phase);
    app_dirty(DIRTY_TOOLBAR | DIRTY_STATUS);
}

static void poll_job(void)
{
    if (!app.job_active)
        return;
    struct disk_job j;
    int err = disk_job(app.job_id, &j);
    if (err < 0) {
        app.job_active = false;
        message(true, "The disk operation's result was lost (%s).", error_name(-err));
        return;
    }
    bool moved = j.progress != app.job.progress || strcmp(j.phase, app.job.phase) != 0;
    app.job = j;
    if (moved)
        app_dirty(DIRTY_STATUS);
    if (j.state < DISK_JOB_DONE)
        return;
    app.job_active = false;
    bool ok = j.state == DISK_JOB_DONE;
    message(!ok, "%s", j.message[0] ? j.message : ok ? "Done." : "It failed.");
    /* A toast, for when the window is behind another one. */
    wm_notify(ok ? "Disks: done" : j.state == DISK_JOB_CANCELLED ? "Disks: stopped"
                                                                  : "Disks: failed",
              j.message, "disk");
    poll_status();
    load_disks();
}

static void cancel_job(void)
{
    if (!app.job_active)
        return;
    int err = disk_cancel(app.job_id);
    if (err == -EBUSY)
        message(false, "This step can't be stopped safely; it will finish shortly.");
    else if (err < 0 && err != -ENOENT)
        message(true, "It could not be stopped (%s).", error_name(-err));
}

/* A request for the selection, with what the app saw. */
static struct disk_request request_for(uint32_t op)
{
    struct disk_request r;
    memset(&r, 0, sizeof r);
    r.op = op;
    strlcpy(r.disk, app.disk_name, sizeof r.disk);
    const struct disk_part *p = selected_part();
    if (p != NULL) {
        r.number = p->number;
        if (!(p->flags & DPART_WHOLE_DISK)) {
            r.expect_start = p->start;
            r.expect_sectors = p->sectors;
        }
    }
    return r;
}

/* ------------------------------------------------------------- dialogs -- */

static void dlg_close(void)
{
    memset(&app.dlg, 0, sizeof app.dlg);
    app_dirty(DIRTY_ALL);
}

static struct field *dlg_field(struct dialog *d, const char *label, const char *text,
                               size_t max)
{
    if (d->field_count >= FIELD_MAX)
        return NULL;
    struct field *f = &d->fields[d->field_count++];
    f->label = label;
    strlcpy(f->text, text, sizeof f->text);
    f->max = max < sizeof f->text - 1 ? max : sizeof f->text - 1;
    return f;
}

static void dlg_add_typed(struct dialog *d, const char *name)
{
    if (name == NULL)
        return;
    strlcpy(d->typed_buf, name, sizeof d->typed_buf);
    d->typed = d->typed_buf;
    struct field *f = dlg_field(d, "Type its name to confirm", "", DISK_NAME_MAX - 1);
    if (f != NULL)
        f->typed_name = true;
}

/* Is what was typed enough to press OK? */
static bool dlg_ready(const struct dialog *d)
{
    for (int i = 0; i < d->field_count; i++)
        if (d->fields[i].typed_name && strcmp(d->fields[i].text, d->typed) != 0)
            return false;
    return true;
}

/* Text about mounted volumes the job will unmount first. */
static void unmount_note(const struct disk_part *only, char *out, size_t size)
{
    out[0] = '\0';
    size_t used = 0;
    for (uint32_t i = 0; i < app.layout.info.partition_count && i < DISK_PART_MAX; i++) {
        const struct disk_part *p = &app.layout.parts[i];
        if (!(p->flags & DPART_MOUNTED) || (only != NULL && p != only))
            continue;
        used += snprintf(out + used, size > used ? size - used : 0,
                         "%s%s (at %s)", used ? ", " : " First unmounted: ", p->device,
                         p->mount);
        if (used >= size)
            break;
    }
    if (used > 0 && used + 2 < size)
        strlcpy(out + used, ".", size - used);
}

static const struct disk_part *other_for_merge(void)
{
    struct context c = current_context();
    return merge_partner(&app.layout, c.item);
}

/* strlcpy at the end of what `out` already holds. */
static void append(char *out, const char *text, size_t size)
{
    size_t used = strlen(out);
    if (used + 1 < size)
        strlcpy(out + used, text, size - used);
}

/* Everything known about a partition, one fact a line: what Properties
 * shows (also when nothing in it may change). */
static void describe_part(const struct disk_part *p, char *out, size_t size)
{
    bool gpt = app.layout.info.table == DISK_TABLE_GPT;
    char total[24], where[24], line[160];
    format_size(p->sectors * DISK_SECTOR, total, sizeof total);
    format_size(p->start * DISK_SECTOR, where, sizeof where);
    out[0] = '\0';
#define ADD(...) do { snprintf(line, sizeof line, __VA_ARGS__); \
                      append(out, line, size); } while (0)
    if (p->flags & DPART_WHOLE_DISK)
        ADD("The whole disk %s (no partition table).\n", app.disk_name);
    else
        ADD("Partition %u on %s%s.\n", p->number, app.disk_name,
            p->flags & DPART_LOGICAL ? " (logical)" : p->flags & DPART_EXTENDED
                                     ? " (extended: it holds the logical ones)" : "");
    ADD("Size: %s (%llu sectors), starting at %s (sector %llu).\n", total,
        (unsigned long long)p->sectors, where, (unsigned long long)p->start);
    ADD("Type: %s", p->type_name[0] ? p->type_name : "unknown");
    if (!gpt && !(p->flags & DPART_WHOLE_DISK))
        ADD(" (0x%02X%s)", p->mbr_type, p->flags & DPART_ACTIVE ? ", bootable" : "");
    ADD(".\n");
    if (p->fs != DISK_FS_NONE || p->label[0]) {
        ADD("File system: %s", fs_name(p->fs));
        if (p->label[0])
            ADD(", label \"%s\"", p->label);
        if (p->cluster_size)
            ADD(", %u-byte clusters", p->cluster_size);
        ADD(".\n");
    }
    if ((p->flags & DPART_FREE_KNOWN) && p->fs_bytes >= p->fs_free) {
        char used[24], free_text[24];
        format_size(p->fs_bytes - p->fs_free, used, sizeof used);
        format_size(p->fs_free, free_text, sizeof free_text);
        ADD("Used: %s, free: %s.\n", used, free_text);
    }
    if (gpt && p->name[0])
        ADD("Partition name: %s.\n", p->name);
    if (gpt && !(p->flags & DPART_WHOLE_DISK)) {
        const uint8_t *g = p->unique_guid;
        ADD("Partition GUID: %02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-"
            "%02X%02X%02X%02X%02X%02X.\n", g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6],
            g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    }
    if (p->mount[0])
        ADD("Mounted at %s%s.\n", p->mount, p->flags & DPART_SYSTEM ? " (holds /home)" : "");
    else
        ADD("Not mounted.\n");
    if (p->flags & DPART_FS_READ_ONLY)
        ADD("Kovalen only reads this file system.\n");
    if (p->flags & DPART_FS_DIRTY)
        ADD("Not unmounted cleanly: check and repair it.\n");
    if (p->flags & DPART_PROTECTED)
        ADD("Protected: %s.\n", p->why_protected[0] ? p->why_protected : "another system's");
#undef ADD
}

/* Open the dialog for `a` (already known to be allowed). */
static void open_dialog(enum action a)
{
    struct dialog *d = &app.dlg;
    memset(d, 0, sizeof *d);
    d->action = a;
    d->kind = DLG_CONFIRM;
    d->focus = CTL_OK;
    struct context c = current_context();
    const struct disk_part *p = context_part(&c);
    const struct disk_part *other = a == ACT_MERGE ? other_for_merge() : NULL;
    bool gpt = app.layout.info.table == DISK_TABLE_GPT;
    char size[24], note[200];
    loss_text(&c, a, other, d->body, sizeof d->body);
    const char *typed = typed_confirmation(&c, a, other);

    switch (a) {
    case ACT_CREATE: {
        const struct item *gap = c.item;
        d->kind = DLG_CREATE;
        d->req = request_for(DISK_OP_CREATE);
        d->req.start = gap->start;
        d->min_sectors = MIB_SECTORS;
        d->max_sectors = gap->sectors / MIB_SECTORS * MIB_SECTORS;
        format_size(d->max_sectors * DISK_SECTOR, size, sizeof size);
        snprintf(d->title, sizeof d->title, "Create a partition on %s", app.disk_name);
        snprintf(d->body, sizeof d->body, "In the free space at %lu MiB (%s free). Nothing "
                 "on the disk is changed but this space.",
                 (unsigned long)(gap->start / MIB_SECTORS), size);
        snprintf(d->hint, sizeof d->hint, "1 MiB to %s; e.g. 512, 2G, 10 GiB. FAT32 needs "
                 "at least 33 MiB.", size);
        char mib[24];
        snprintf(mib, sizeof mib, "%lu", (unsigned long)(d->max_sectors / MIB_SECTORS));
        dlg_field(d, "Size (MiB)", mib, 20);
        dlg_field(d, "Label (FAT32)", "DATA", 11);
        if (gpt)
            dlg_field(d, "Partition name", "", 36);
        d->show_switches = true;
        d->format = d->max_sectors >= FAT32_MIN_SECTORS;
        d->mount = true;
        d->show_type = true;
        d->type_count = gpt ? TYPE_CHOICES_GPT : TYPE_CHOICES_MBR;
        d->focus = CTL_FIELD0;
        break;
    }
    case ACT_DELETE:
        d->req = request_for(DISK_OP_DELETE);
        snprintf(d->title, sizeof d->title, "Delete %s?", p->device);
        break;
    case ACT_FORMAT:
        d->req = request_for(DISK_OP_FORMAT);
        snprintf(d->title, sizeof d->title, "Format %s as FAT32?", p->device);
        dlg_field(d, "Label", p->label[0] ? p->label : "DATA", 11);
        d->focus = CTL_FIELD0;
        break;
    case ACT_MERGE:
        d->req = request_for(DISK_OP_MERGE);
        d->req.number2 = other->number;
        snprintf(d->title, sizeof d->title, "Merge %s into %s?", other->device, p->device);
        break;
    case ACT_RESIZE: {
        d->kind = DLG_RESIZE;
        d->req = request_for(DISK_OP_RESIZE);
        uint64_t room = room_after(&app.layout, c.item);
        uint64_t end = p->start + p->sectors + room;
        end = end / MIB_SECTORS * MIB_SECTORS;
        uint64_t max = end > p->start ? end - p->start : p->sectors;
        if (p->fs_max_sectors != 0 && max > p->fs_max_sectors)
            max = (p->start + p->fs_max_sectors) / MIB_SECTORS * MIB_SECTORS - p->start;
        if (max < p->sectors)
            max = p->sectors;
        d->max_sectors = max;
        d->min_sectors = resize_min_sectors(p);
        d->same_size_ok = ext4_smaller_than_partition(p);
        char now[24], top[24];
        format_size(p->sectors * DISK_SECTOR, now, sizeof now);
        format_size(max * DISK_SECTOR, top, sizeof top);
        bool ext4 = p->fs == DISK_FS_EXT4;
        snprintf(d->title, sizeof d->title, ext4 ? "Grow %s" : "Resize %s", p->device);
        if (ext4 && d->same_size_ok && room == 0)
            snprintf(d->hint, sizeof d->hint, "Its ext4 volume is smaller than the partition "
                     "(%s): keep the size to make it fill it.", now);
        else if (ext4)
            snprintf(d->hint, sizeof d->hint, "Now %s; at most %s. ext4 only grows here: "
                     "Kovalen never shrinks it.", now, top);
        else
            snprintf(d->hint, sizeof d->hint, "Now %s; at most %s%s. Smaller only where "
                     "nothing is stored.", now, top,
                     room == 0 ? " (no free space follows it)" : "");
        char mib[24];
        snprintf(mib, sizeof mib, "%lu", (unsigned long)(max / MIB_SECTORS));
        dlg_field(d, "New size (MiB)", mib, 20);
        d->focus = CTL_FIELD0;
        break;
    }
    case ACT_REPAIR:
        d->req = request_for(DISK_OP_CHECK);
        d->req.flags = DISK_REQ_REPAIR;
        snprintf(d->title, sizeof d->title, "Check and repair %s?", p->device);
        break;
    case ACT_EDIT: {
        d->kind = DLG_EDIT;
        d->req = request_for(DISK_OP_SET);
        snprintf(d->title, sizeof d->title, "Properties of %s",
                 p->device[0] ? p->device : app.disk_name);
        char why[160];
        if (!properties_editable(&c, why, sizeof why)) {
            /* Only to look at: the facts, and why nothing can change. */
            d->view_only = true;
            describe_part(p, d->body, sizeof d->body);
            snprintf(d->hint, sizeof d->hint, "Nothing here can be changed now. %s.", why);
            d->focus = CTL_CANCEL;
            app.menu_open = false;
            app_dirty(DIRTY_ALL);
            return;
        }
        describe_part(p, d->body, sizeof d->body);
        if (p->fs == DISK_FS_FAT32)
            dlg_field(d, "Label (FAT32)", p->label, 11);
        if (gpt && !(p->flags & DPART_WHOLE_DISK))
            dlg_field(d, "Partition name", p->name, 36);
        bool table = !(p->flags & (DPART_WHOLE_DISK | DPART_LOGICAL)) &&
                     (app.layout.info.flags & DISK_EDITABLE);
        d->show_type = table;
        d->type_count = gpt ? TYPE_CHOICES_GPT : TYPE_CHOICES_MBR;
        d->type_original = -1;
        for (int i = 0; i < d->type_count; i++) {
            bool same = gpt ? memcmp(type_choices_gpt[i].guid, p->type_guid, 16) == 0
                            : type_choices_mbr[i].mbr_type == p->mbr_type;
            if (same && d->type_original < 0)
                d->type_original = i;
        }
        d->type_index = d->type_original;   /* -1: keep it as it is */
        if (p->flags & DPART_PROTECTED)
            append(d->body, "Changing its type needs its name typed.\n", sizeof d->body);
        if (p->flags & DPART_PROTECTED)
            dlg_add_typed(d, p->device);
        d->focus = d->field_count > 0 ? CTL_FIELD0 : CTL_OK;
        typed = NULL;
        break;
    }
    case ACT_NEW_TABLE:
        d->kind = DLG_NEW_TABLE;
        d->req = request_for(DISK_OP_NEW_TABLE);
        d->req.number = 0;
        d->req.expect_start = d->req.expect_sectors = 0;
        d->gpt = app.layout.info.table != DISK_TABLE_MBR;
        snprintf(d->title, sizeof d->title, "New partition table on %s?", app.disk_name);
        d->focus = CTL_GPT;
        break;
    case ACT_REPAIR_TABLE:
        d->req = request_for(DISK_OP_REPAIR_TABLE);
        snprintf(d->title, sizeof d->title, "Repair the partition table of %s?",
                 app.disk_name);
        snprintf(d->body, sizeof d->body, "%s The good copy is written over the damaged one; "
                 "no partition changes.", app.layout.info.note);
        break;
    case ACT_DISCARD_WRITES:
        d->req = request_for(DISK_OP_DISCARD_WRITES);
        d->req.number = 0;
        d->req.expect_start = d->req.expect_sectors = 0;
        snprintf(d->title, sizeof d->title, "Discard the unwritten data of %s?",
                 app.disk_name);
        break;
    default:
        d->kind = DLG_NONE;
        return;
    }
    /* Volumes in the way are unmounted first: say so. */
    bool whole_disk = a == ACT_CREATE || a == ACT_DELETE || a == ACT_RESIZE ||
                      a == ACT_MERGE || a == ACT_NEW_TABLE || a == ACT_REPAIR_TABLE ||
                      (a == ACT_EDIT && d->show_type);
    if (a == ACT_DISCARD_WRITES)
        note[0] = '\0';                 /* nothing is unmounted for it */
    else
        unmount_note(whole_disk ? NULL : p, note, sizeof note);
    if (note[0]) {
        size_t used = strlen(d->body);
        strlcpy(d->body + used, note, sizeof d->body - used);
        d->req.flags |= DISK_REQ_UNMOUNT_FIRST;
    }
    if (a == ACT_EDIT && note[0] == '\0' && p != NULL && (p->flags & DPART_MOUNTED))
        d->req.flags |= DISK_REQ_UNMOUNT_FIRST;
    if (typed != NULL)
        dlg_add_typed(d, typed);
    if (d->typed != NULL && d->kind == DLG_CONFIRM)
        d->focus = CTL_FIELD0;
    app.menu_open = false;
    app_dirty(DIRTY_ALL);
}

/* The OK button of the dialog: check what was typed, start the job. */
static void dlg_accept(void)
{
    struct dialog *d = &app.dlg;
    if (d->view_only) {
        dlg_close();
        return;
    }
    if (!dlg_ready(d)) {
        snprintf(d->error, sizeof d->error, "Type \"%s\" exactly to confirm.", d->typed);
        app_dirty(DIRTY_ALL);
        return;
    }
    struct disk_request r = d->req;
    bool gpt = app.layout.info.table == DISK_TABLE_GPT;
    if (d->typed != NULL)
        strlcpy(r.confirm, d->typed, sizeof r.confirm);
    switch (d->action) {
    case ACT_CREATE: {
        uint64_t sectors = parse_size(d->fields[0].text);
        if (sectors == 0 || sectors > d->max_sectors) {
            char max[24];
            format_size(d->max_sectors * DISK_SECTOR, max, sizeof max);
            snprintf(d->error, sizeof d->error, "The size must be a number of MiB from 1 "
                     "to %lu (%s).", (unsigned long)(d->max_sectors / MIB_SECTORS), max);
            app_dirty(DIRTY_ALL);
            return;
        }
        if (d->format && sectors < FAT32_MIN_SECTORS) {
            snprintf(d->error, sizeof d->error, "FAT32 needs at least 33 MiB; make it "
                     "bigger or switch formatting off.");
            app_dirty(DIRTY_ALL);
            return;
        }
        r.sectors = sectors;
        if (d->format) {
            r.flags |= DISK_REQ_FORMAT;
            strlcpy(r.label, d->fields[1].text, sizeof r.label);
            if (d->mount)
                r.flags |= DISK_REQ_MOUNT;
        }
        if (gpt && d->field_count > 2)
            strlcpy(r.name, d->fields[2].text, sizeof r.name);
        if (gpt)
            memcpy(r.type_guid, type_choices_gpt[d->type_index].guid, 16);
        else
            r.mbr_type = type_choices_mbr[d->type_index].mbr_type;
        break;
    }
    case ACT_FORMAT:
        strlcpy(r.label, d->fields[0].text, sizeof r.label);
        r.flags |= DISK_REQ_MOUNT;
        break;
    case ACT_RESIZE: {
        uint64_t sectors = parse_size(d->fields[0].text);
        if (sectors == 0 || sectors > d->max_sectors || sectors < d->min_sectors) {
            snprintf(d->error, sizeof d->error, "The size must be from %lu to %lu MiB.",
                     (unsigned long)(d->min_sectors / MIB_SECTORS),
                     (unsigned long)(d->max_sectors / MIB_SECTORS));
            app_dirty(DIRTY_ALL);
            return;
        }
        if (sectors == r.expect_sectors && !d->same_size_ok) {
            dlg_close();
            message(false, "That is its size already; nothing to do.");
            return;
        }
        r.sectors = sectors;
        break;
    }
    case ACT_EDIT: {
        const struct disk_part *p = selected_part();
        if (p == NULL) {
            dlg_close();
            return;
        }
        for (int i = 0; i < d->field_count; i++) {
            const struct field *f = &d->fields[i];
            if (f->typed_name)
                continue;
            if (strcmp(f->label, "Label (FAT32)") == 0 && strcmp(f->text, p->label) != 0) {
                r.flags |= DISK_REQ_SET_LABEL;
                strlcpy(r.label, f->text, sizeof r.label);
            } else if (strcmp(f->label, "Partition name") == 0 &&
                       strcmp(f->text, p->name) != 0) {
                r.flags |= DISK_REQ_SET_NAME;
                strlcpy(r.name, f->text, sizeof r.name);
            }
        }
        if (d->show_type && d->type_index >= 0 && d->type_index != d->type_original) {
            r.flags |= DISK_REQ_SET_TYPE;
            if (gpt)
                memcpy(r.type_guid, type_choices_gpt[d->type_index].guid, 16);
            else
                r.mbr_type = type_choices_mbr[d->type_index].mbr_type;
        }
        if (!(r.flags & (DISK_REQ_SET_LABEL | DISK_REQ_SET_NAME | DISK_REQ_SET_TYPE))) {
            dlg_close();
            return;
        }
        /* Only the table needs the whole disk unmounted. */
        if (!(r.flags & (DISK_REQ_SET_NAME | DISK_REQ_SET_TYPE)) &&
            !(p->flags & DPART_MOUNTED))
            r.flags &= ~DISK_REQ_UNMOUNT_FIRST;
        if (r.flags & (DISK_REQ_SET_NAME | DISK_REQ_SET_TYPE))
            for (uint32_t i = 0; i < app.layout.info.partition_count; i++)
                if (app.layout.parts[i].flags & DPART_MOUNTED)
                    r.flags |= DISK_REQ_UNMOUNT_FIRST;
        break;
    }
    case ACT_NEW_TABLE:
        r.table = d->gpt ? DISK_TABLE_GPT : DISK_TABLE_MBR;
        break;
    default:
        break;
    }
    dlg_close();
    start_job(&r);
}

/* Actions that need no dialog. */
static void run_action(enum action a)
{
    char why[160];
    app.menu_open = false;
    app_dirty(DIRTY_ALL);
    if (!allowed(a, why, sizeof why)) {
        message(true, "%s: %s.", action_names[a], why);
        return;
    }
    switch (a) {
    case ACT_CHECK: {
        struct disk_request r = request_for(DISK_OP_CHECK);
        start_job(&r);
        break;
    }
    case ACT_MOUNT: {
        struct disk_request r = request_for(DISK_OP_MOUNT);
        start_job(&r);
        break;
    }
    case ACT_UNMOUNT: {
        struct disk_request r = request_for(DISK_OP_UNMOUNT);
        start_job(&r);
        break;
    }
    case ACT_RETRY_WRITES: {            /* nothing is lost by trying */
        struct disk_request r = request_for(DISK_OP_RETRY_WRITES);
        r.number = 0;
        r.expect_start = r.expect_sectors = 0;
        start_job(&r);
        break;
    }
    default:
        open_dialog(a);
        break;
    }
}

/* ------------------------------------------------------ dialog layout -- */

struct dlg_layout {
    struct gfx_rect box, body, fields[FIELD_MAX], format, mount, type, gpt, mbr, hint, error,
                    ok, cancel;
};

static void dlg_layout_compute(const struct layout *l, struct dlg_layout *dl)
{
    const struct dialog *d = &app.dlg;
    memset(dl, 0, sizeof *dl);
    int32_t w = l->all.w - 32 < DIALOG_W ? l->all.w - 32 : DIALOG_W;
    int32_t inner = w - 48;
    int32_t body_h = d->body[0] ? gfx_text_wrapped_height(fonts.normal, d->body, inner) : 0;
    int32_t h = 56 + body_h + 12;
    if (d->kind == DLG_NEW_TABLE)
        h += 44;
    h += d->field_count * 58;
    if (d->show_type)
        h += 44;
    if (d->show_switches)
        h += 2 * 34;
    if (d->hint[0])
        h += gfx_text_wrapped_height(fonts.small, d->hint, inner) + 6;
    if (d->error[0])
        h += gfx_text_wrapped_height(fonts.normal, d->error, inner) + 8;
    h += 24 + 32 + 24;
    if (h > l->all.h - 16)
        h = l->all.h - 16;
    dl->box = gfx_rect_make((l->all.w - w) / 2, (l->all.h - h) / 2, w, h);
    int32_t x = dl->box.x + 24, y = dl->box.y + 56;
    dl->body = gfx_rect_make(x, y, inner, body_h);
    y += body_h + 12;
    if (d->kind == DLG_NEW_TABLE) {
        dl->gpt = gfx_rect_make(x, y, (inner - 8) / 2, 34);
        dl->mbr = gfx_rect_make(x + (inner - 8) / 2 + 8, y, (inner - 8) / 2, 34);
        y += 44;
    }
    for (int i = 0; i < d->field_count; i++) {
        dl->fields[i] = gfx_rect_make(x, y + 20, inner, LOOK_FIELD_H);
        y += 58;
    }
    if (d->show_type) {
        dl->type = gfx_rect_make(x, y + 4, inner, 32);
        y += 44;
    }
    if (d->show_switches) {
        dl->format = gfx_rect_make(x, y, inner, 30);
        dl->mount = gfx_rect_make(x, y + 34, inner, 30);
        y += 68;
    }
    if (d->hint[0]) {
        int32_t hh = gfx_text_wrapped_height(fonts.small, d->hint, inner);
        dl->hint = gfx_rect_make(x, y, inner, hh);
        y += hh + 6;
    }
    if (d->error[0]) {
        int32_t eh = gfx_text_wrapped_height(fonts.normal, d->error, inner);
        dl->error = gfx_rect_make(x, y, inner, eh);
    }
    int32_t bw = 140;
    dl->cancel = gfx_rect_make(dl->box.x + w - 24 - bw, dl->box.y + h - 24 - 32, bw, 32);
    dl->ok = d->view_only ? gfx_rect_make(0, 0, 0, 0)
                          : gfx_rect_make(dl->cancel.x - 8 - bw, dl->cancel.y, bw, 32);
}

static const char *ok_label(enum action a)
{
    switch (a) {
    case ACT_CREATE:       return "Create";
    case ACT_DELETE:       return "Delete";
    case ACT_FORMAT:       return "Format";
    case ACT_MERGE:        return "Merge";
    case ACT_RESIZE:       return "Resize";
    case ACT_REPAIR:       return "Repair";
    case ACT_EDIT:         return "Apply";
    case ACT_NEW_TABLE:    return "Erase disk";
    case ACT_REPAIR_TABLE: return "Repair";
    case ACT_DISCARD_WRITES: return "Discard";
    default:               return "OK";
    }
}

static void draw_toggle_row(struct gfx_surface *s, struct gfx_rect r, const char *label,
                            bool on, bool focused)
{
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x, r.y, r.w - 60, r.h), label,
                     GFX_ALIGN_LEFT, COLOR_TEXT);
    struct gfx_rect sw = look_switch(s, r.x + r.w, r.y + r.h / 2, on, focused ? LOOK_FOCUS : 0);
    (void)sw;
}

static void draw_dialog(struct gfx_surface *s, const struct layout *l)
{
    const struct dialog *d = &app.dlg;
    struct dlg_layout dl;
    dlg_layout_compute(l, &dl);
    look_dim(s, l->all);
    look_dialog(s, dl.box, d->title);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, dl.box);
    if (d->body[0])
        gfx_draw_text_wrapped(s, fonts.normal, dl.body, d->body, GFX_ALIGN_LEFT,
                              action_destroys(d->action) ? COLOR_TEXT : COLOR_TEXT_2);
    if (d->kind == DLG_NEW_TABLE) {
        look_button(s, dl.gpt, "GPT (recommended)", d->gpt ? LOOK_BUTTON_PRIMARY
                                                           : LOOK_BUTTON_NORMAL,
                    (d->hover == CTL_GPT ? LOOK_HOT : 0) | (d->focus == CTL_GPT ? LOOK_FOCUS : 0));
        look_button(s, dl.mbr, "MBR (older PCs)", !d->gpt ? LOOK_BUTTON_PRIMARY
                                                          : LOOK_BUTTON_NORMAL,
                    (d->hover == CTL_MBR ? LOOK_HOT : 0) | (d->focus == CTL_MBR ? LOOK_FOCUS : 0));
    }
    for (int i = 0; i < d->field_count; i++) {
        const struct field *f = &d->fields[i];
        struct gfx_rect r = dl.fields[i];
        char label[96];
        if (f->typed_name)
            snprintf(label, sizeof label, "Type \"%s\" to confirm", d->typed);
        else
            strlcpy(label, f->label, sizeof label);
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(r.x, r.y - 20, r.w, 18), label,
                         GFX_ALIGN_LEFT, f->typed_name ? COLOR_WARNING : COLOR_TEXT_2);
        size_t length = strlen(f->text);
        bool focused = d->focus == CTL_FIELD0 + i;
        look_field(s, r, f->text, length, length, length, NULL, focused ? LOOK_FOCUS : 0);
    }
    if (d->show_type) {
        const char *name = "Keep the current type";
        if (d->type_index >= 0)
            name = app.layout.info.table == DISK_TABLE_GPT ? type_choices_gpt[d->type_index].name
                                                           : type_choices_mbr[d->type_index].name;
        char text[96];
        snprintf(text, sizeof text, "Type: %s", name);
        uint32_t color = look_button(s, dl.type, NULL, LOOK_BUTTON_NORMAL,
                                     (d->hover == CTL_TYPE ? LOOK_HOT : 0) |
                                     (d->focus == CTL_TYPE ? LOOK_FOCUS : 0));
        gfx_draw_text_in(s, fonts.normal, gfx_rect_inset(dl.type, 12), text, GFX_ALIGN_LEFT,
                         color);
        look_chevron(s, (float)(dl.type.x + dl.type.w - 16), (float)(dl.type.y + 16), 3, color);
    }
    if (d->show_switches) {
        draw_toggle_row(s, dl.format, "Format it FAT32", d->format, d->focus == CTL_FORMAT);
        if (d->format)
            draw_toggle_row(s, dl.mount, "Mount it when done", d->mount, d->focus == CTL_MOUNT);
    }
    if (d->hint[0])
        gfx_draw_text_wrapped(s, fonts.small, dl.hint, d->hint, GFX_ALIGN_LEFT, COLOR_TEXT_3);
    if (d->error[0])
        gfx_draw_text_wrapped(s, fonts.normal, dl.error, d->error, GFX_ALIGN_LEFT,
                              COLOR_DANGER);
    bool ready = dlg_ready(d);
    enum look_button_style style = action_destroys(d->action) ? LOOK_BUTTON_DANGER
                                                              : LOOK_BUTTON_PRIMARY;
    if (!d->view_only)
        look_button(s, dl.ok, ok_label(d->action), style,
                    (ready ? 0 : LOOK_OFF) | (d->hover == CTL_OK ? LOOK_HOT : 0) |
                    (d->focus == CTL_OK ? LOOK_FOCUS : 0));
    look_button(s, dl.cancel, d->view_only ? "Close" : "Cancel",
                d->view_only ? LOOK_BUTTON_PRIMARY : LOOK_BUTTON_NORMAL,
                (d->hover == CTL_CANCEL ? LOOK_HOT : 0) |
                (d->focus == CTL_CANCEL ? LOOK_FOCUS : 0));
    s->clip = saved;
}

/* Tab order of the dialog's controls. */
static int dlg_controls(int *out)
{
    const struct dialog *d = &app.dlg;
    int n = 0;
    if (d->kind == DLG_NEW_TABLE) {
        out[n++] = CTL_GPT;
        out[n++] = CTL_MBR;
    }
    for (int i = 0; i < d->field_count; i++)
        out[n++] = CTL_FIELD0 + i;
    if (d->show_type)
        out[n++] = CTL_TYPE;
    if (d->show_switches) {
        out[n++] = CTL_FORMAT;
        if (d->format)
            out[n++] = CTL_MOUNT;
    }
    if (!d->view_only)
        out[n++] = CTL_OK;
    out[n++] = CTL_CANCEL;
    return n;
}

static void dlg_activate(int control)
{
    struct dialog *d = &app.dlg;
    switch (control) {
    case CTL_OK:     dlg_accept(); return;
    case CTL_CANCEL: dlg_close(); return;
    case CTL_FORMAT: d->format = !d->format; break;
    case CTL_MOUNT:  d->mount = !d->mount; break;
    case CTL_GPT:    d->gpt = true; break;
    case CTL_MBR:    d->gpt = false; break;
    case CTL_TYPE:
        d->type_index = d->type_index + 1 >= d->type_count ? (d->kind == DLG_EDIT ? -1 : 0)
                                                           : d->type_index + 1;
        if (d->kind == DLG_EDIT && d->type_index == d->type_original)
            d->type_index = d->type_index + 1 >= d->type_count ? -1 : d->type_index + 1;
        break;
    default:
        if (control >= CTL_FIELD0)
            d->focus = control;
        break;
    }
    d->error[0] = '\0';
    app_dirty(DIRTY_ALL);
}

static void dlg_key(const struct input_event *e)
{
    struct dialog *d = &app.dlg;
    bool shift = (e->modifiers & MOD_SHIFT) != 0;
    int order[16];
    int n = dlg_controls(order);
    if (e->key == KEY_ESCAPE) {
        dlg_close();
        return;
    }
    if (e->key == KEY_TAB) {
        int at = 0;
        for (int i = 0; i < n; i++)
            if (order[i] == d->focus)
                at = i;
        d->focus = order[(at + (shift ? n - 1 : 1)) % n];
        app_dirty(DIRTY_ALL);
        return;
    }
    if (d->focus >= CTL_FIELD0 && d->focus - CTL_FIELD0 < d->field_count) {
        struct field *f = &d->fields[d->focus - CTL_FIELD0];
        size_t length = strlen(f->text);
        if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
            dlg_accept();
            return;
        }
        if (e->key == KEY_BACKSPACE) {
            if (length > 0)
                f->text[length - 1] = '\0';
            d->error[0] = '\0';
            app_dirty(DIRTY_ALL);
            return;
        }
        /* Plain ASCII only: device names, labels and sizes are ASCII. */
        if (e->codepoint >= 0x20 && e->codepoint < 0x7F &&
            !(e->modifiers & (MOD_CTRL | MOD_ALT)) && length < f->max) {
            f->text[length] = (char)e->codepoint;
            f->text[length + 1] = '\0';
            d->error[0] = '\0';
            app_dirty(DIRTY_ALL);
        }
        return;
    }
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER || e->key == KEY_SPACE) {
        dlg_activate(d->focus);
        return;
    }
    if (e->key == KEY_LEFT || e->key == KEY_RIGHT) {
        if ((d->focus == CTL_OK || d->focus == CTL_CANCEL) && !d->view_only)
            d->focus = d->focus == CTL_OK ? CTL_CANCEL : CTL_OK;
        else if (d->focus == CTL_GPT || d->focus == CTL_MBR)
            d->focus = d->focus == CTL_GPT ? CTL_MBR : CTL_GPT;
        app_dirty(DIRTY_ALL);
    }
}

static void dlg_pointer(const struct layout *l, const struct input_event *e)
{
    struct dialog *d = &app.dlg;
    struct dlg_layout dl;
    dlg_layout_compute(l, &dl);
    int hover = CTL_NONE;
    if (gfx_rect_contains(dl.ok, e->x, e->y))
        hover = CTL_OK;
    else if (gfx_rect_contains(dl.cancel, e->x, e->y))
        hover = CTL_CANCEL;
    else if (d->show_switches && gfx_rect_contains(dl.format, e->x, e->y))
        hover = CTL_FORMAT;
    else if (d->show_switches && d->format && gfx_rect_contains(dl.mount, e->x, e->y))
        hover = CTL_MOUNT;
    else if (d->show_type && gfx_rect_contains(dl.type, e->x, e->y))
        hover = CTL_TYPE;
    else if (d->kind == DLG_NEW_TABLE && gfx_rect_contains(dl.gpt, e->x, e->y))
        hover = CTL_GPT;
    else if (d->kind == DLG_NEW_TABLE && gfx_rect_contains(dl.mbr, e->x, e->y))
        hover = CTL_MBR;
    for (int i = 0; i < d->field_count; i++)
        if (gfx_rect_contains(dl.fields[i], e->x, e->y))
            hover = CTL_FIELD0 + i;
    if (hover != d->hover) {
        d->hover = hover;
        app_dirty(DIRTY_ALL);
    }
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    if (!pressed)
        return;
    if (hover == CTL_NONE) {
        if (!gfx_rect_contains(dl.box, e->x, e->y))
            return;                     /* outside: modal, ignored */
        return;
    }
    if (hover >= CTL_FIELD0) {
        d->focus = hover;
        app_dirty(DIRTY_ALL);
        return;
    }
    if (hover != CTL_OK && hover != CTL_CANCEL)
        d->focus = hover;
    dlg_activate(hover);
}

/* ------------------------------------------------------- context menu -- */

static void open_menu(int32_t x, int32_t y)
{
    app.menu_count = 0;
    static const enum action order[] = {
        ACT_CREATE, ACT_MOUNT, ACT_UNMOUNT, ACT_CHECK, ACT_REPAIR, ACT_FORMAT, ACT_RESIZE,
        ACT_MERGE, ACT_EDIT, ACT_DELETE, ACT_NEW_TABLE, ACT_REPAIR_TABLE, ACT_RETRY_WRITES,
        ACT_DISCARD_WRITES,
    };
    const struct disk_part *p = selected_part();
    for (size_t i = 0; i < sizeof order / sizeof order[0]; i++) {
        enum action a = order[i];
        /* Only the one of Mount / Unmount that fits; repair table only
         * when it is damaged. */
        if (a == ACT_MOUNT && p != NULL && (p->flags & DPART_MOUNTED))
            continue;
        if (a == ACT_UNMOUNT && (p == NULL || !(p->flags & DPART_MOUNTED)))
            continue;
        if (a == ACT_REPAIR_TABLE && !allowed(a, NULL, 0))
            continue;
        if ((a == ACT_RETRY_WRITES || a == ACT_DISCARD_WRITES) &&
            !(app.layout.info.flags & DISK_UNWRITTEN))
            continue;
        app.menu_items[app.menu_count++] = a;
    }
    app.menu_x = x;
    app.menu_y = y;
    app.menu_hover = -1;
    for (int i = 0; i < app.menu_count && app.menu_hover < 0; i++)
        if (allowed(app.menu_items[i], NULL, 0))
            app.menu_hover = i;
    app.menu_open = true;
    app_dirty(DIRTY_ALL);
}

#define MENU_W 230
static struct gfx_rect menu_rect(const struct layout *l)
{
    int32_t h = app.menu_count * LOOK_MENU_ROW + 2 * LOOK_MENU_PAD;
    int32_t x = app.menu_x, y = app.menu_y;
    if (x + MENU_W > l->all.w - 4)
        x = l->all.w - 4 - MENU_W;
    if (y + h > l->all.h - 4)
        y = l->all.h - 4 - h;
    if (x < 4)
        x = 4;
    if (y < 4)
        y = 4;
    return gfx_rect_make(x, y, MENU_W, h);
}

static void draw_menu(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect r = menu_rect(l);
    look_menu(s, r);
    for (int i = 0; i < app.menu_count; i++) {
        enum action a = app.menu_items[i];
        struct gfx_rect row = gfx_rect_make(r.x + 4, r.y + LOOK_MENU_PAD + i * LOOK_MENU_ROW,
                                            r.w - 8, LOOK_MENU_ROW);
        bool ok = allowed(a, NULL, 0);
        const char *shortcut = a == ACT_DELETE ? "Del" : a == ACT_EDIT ? "F2"
                             : a == ACT_CREATE ? "Ctrl+N" : NULL;
        char label[48];
        snprintf(label, sizeof label, "%s%s",
                 a == ACT_RETRY_WRITES ? "Retry unwritten data"
                 : a == ACT_DISCARD_WRITES ? "Discard unwritten data" : action_names[a],
                 a == ACT_CREATE || a == ACT_DELETE || a == ACT_FORMAT || a == ACT_RESIZE ||
                 a == ACT_MERGE || a == ACT_REPAIR || a == ACT_EDIT || a == ACT_NEW_TABLE ||
                 a == ACT_REPAIR_TABLE || a == ACT_DISCARD_WRITES ? "..." : "");
        look_menu_item(s, row, label, shortcut,
                       (ok ? 0 : LOOK_OFF) | (i == app.menu_hover ? LOOK_HOT : 0));
        icon_action(s, row.x + 8, row.y + 6, 16, a, ok ? COLOR_TEXT_2 : LOOK_DISABLED);
    }
}

static void menu_hint(void)
{
    char why[160] = "";
    if (app.menu_open && app.menu_hover >= 0 && app.menu_hover < app.menu_count &&
        !allowed(app.menu_items[app.menu_hover], why, sizeof why))
        snprintf(app.hint, sizeof app.hint, "%s: %s", action_names[app.menu_items[app.menu_hover]],
                 why);
    else
        app.hint[0] = '\0';
    app_dirty(DIRTY_ALL);
}

static void menu_choose(int index)
{
    if (index < 0 || index >= app.menu_count)
        return;
    enum action a = app.menu_items[index];
    char why[160];
    if (!allowed(a, why, sizeof why)) {
        snprintf(app.hint, sizeof app.hint, "%s: %s", action_names[a], why);
        app_dirty(DIRTY_STATUS);
        return;
    }
    app.menu_open = false;
    run_action(a);
}

/* ------------------------------------------------------------- drawing -- */

static void draw_toolbar(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, l->toolbar, LOOK_TOOLBAR);
    gfx_draw_hline(s, 0, l->toolbar.y + l->toolbar.h - 1, l->toolbar.w, gfx_rgba(0, 0, 0, 0x60));
    if (app.standalone) {
        icon_bus(s, 14, 16, 16, DISK_BUS_SATA, COLOR_TEXT);
        gfx_draw_text_in(s, fonts.bold, gfx_rect_make(38, 0, 80, TOOLBAR_H), "Disks",
                         GFX_ALIGN_LEFT, COLOR_TEXT);
        if (app.hover_close)
            gfx_fill_rect(s, l->close, COLOR_DANGER);
        icon_close(s, l->close.x + 15, l->close.y + 12, 16, COLOR_TEXT);
    }
    for (size_t i = 0; i < TOOL_COUNT; i++) {
        enum action place = toolbar[i];
        struct gfx_rect r = l->tools[place];
        if (r.w == 0)
            continue;
        enum action a = place == ACT_MOUNT ? mount_action() : place;
        bool ok = allowed(a, NULL, 0);
        uint32_t color = look_button(s, r, NULL, LOOK_BUTTON_FLAT,
                                     (app.hover_tool == (int)place ? LOOK_HOT : 0) |
                                     (ok ? 0 : LOOK_OFF));
        if (!ok)
            color = LOOK_DISABLED;
        else if (action_destroys(a))
            color = gfx_rgb(0xF2, 0x8B, 0x8B);
        icon_action(s, r.x + 10, r.y + 8, 16, a, color);
        if (l->tool_labels)
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 32, r.y, r.w - 34, r.h),
                             a == ACT_NEW_TABLE ? "New table" : action_names[a],
                             GFX_ALIGN_LEFT, ok ? COLOR_TEXT : LOOK_DISABLED);
    }
}

static void draw_list(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect r = l->sidebar;
    gfx_fill_rect(s, r, LOOK_SIDEBAR);
    gfx_draw_vline(s, r.x + r.w - 1, r.y, r.h, gfx_rgba(0, 0, 0, 0x60));
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(r.x + 18, r.y + 8, r.w - 36, 20),
                     "DISKS", GFX_ALIGN_LEFT, COLOR_TEXT_3);
    if (app.disk_count == 0) {
        gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(r.x + 18, r.y + 40, r.w - 36, 80),
                              app.have_status ? "No disks found." : "Looking for disks...",
                              GFX_ALIGN_LEFT, COLOR_TEXT_2);
        return;
    }
    for (size_t i = 0; i < app.disk_count; i++) {
        const struct disk_info *d = &app.disks[i];
        struct gfx_rect row = gfx_rect_make(r.x + 8, r.y + 32 + (int32_t)i * (DISK_ROW_H + 4),
                                            r.w - 16, DISK_ROW_H);
        if (row.y + row.h > r.y + r.h)
            break;
        bool selected = (int)i == app.disk;
        look_nav_item(s, row, selected ? LOOK_ON : app.hover_disk == (int)i ? LOOK_HOT : 0);
        if (selected && app.focus == FOCUS_DISKS && !app.dlg.kind)
            look_focus_ring(s, row, LOOK_RADIUS);
        icon_bus(s, row.x + 12, row.y + (row.h - 24) / 2, 24, d->bus, COLOR_TEXT);
        int32_t tx = row.x + 46, tw = row.w - 46 - 30;
        gfx_draw_text_fit(s, fonts.bold, tx, row.y + 9,
                          d->model[0] ? d->model : d->name, tw, COLOR_TEXT);
        char size[24], line[64];
        format_size(d->sectors * DISK_SECTOR, size, sizeof size);
        snprintf(line, sizeof line, "%s  -  %s  -  %s", d->name, size, bus_name(d->bus));
        gfx_draw_text_fit(s, fonts.small, tx, row.y + 32, line, tw,
                          selected ? COLOR_TEXT : COLOR_TEXT_2);
        if (d->flags & DISK_READ_ONLY)
            icon_lock(s, row.x + row.w - 26, row.y + 10, 14, selected ? COLOR_TEXT
                                                                      : COLOR_WARNING);
        if (d->flags & DISK_BUSY)
            gfx_fill_circle(s, (float)(row.x + row.w - 19), (float)(row.y + 40), 3.0f,
                            COLOR_GOOD);
    }
}

static void draw_banner(struct gfx_surface *s, struct gfx_rect r, uint32_t color,
                        const char *text, bool lock)
{
    gfx_fill_round_rect(s, r, LOOK_CARD_RADIUS, gfx_with_alpha(color, 0x30));
    gfx_draw_round_rect(s, r, LOOK_CARD_RADIUS, 1, gfx_with_alpha(color, 0x90));
    if (lock)
        icon_lock(s, r.x + 12, r.y + (r.h - 14) / 2, 14, color);
    else
        icon_shield(s, r.x + 11, r.y + (r.h - 16) / 2, 16, color);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 36, r.y, r.w - 44, r.h), text,
                     GFX_ALIGN_LEFT, COLOR_TEXT);
}

static void draw_header(struct gfx_surface *s, const struct layout *l)
{
    const struct disk_info *d = &app.layout.info;
    struct gfx_rect h = l->header;
    icon_bus(s, h.x, h.y + 8, 40, d->bus, COLOR_TEXT);
    gfx_draw_text_fit(s, fonts.title, h.x + 56, h.y + 4, d->model[0] ? d->model : d->name,
                      h.w - 56, COLOR_TEXT);
    char size[24], line[200];
    format_size(d->sectors * DISK_SECTOR, size, sizeof size);
    snprintf(line, sizeof line, "%s  -  %s  -  %s  -  %s%s", d->name, size, bus_name(d->bus),
             table_name(d->table), d->flags & DISK_REMOVABLE ? "  -  removable" : "");
    gfx_draw_text_fit(s, fonts.normal, h.x + 56, h.y + 32, line, h.w - 56, COLOR_TEXT_2);
    if (d->table == DISK_TABLE_GPT) {
        const uint8_t *g = d->guid;     /* the usual text form (mixed-endian) */
        snprintf(line, sizeof line,
                 "Disk GUID %02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X"
                 "  -  %u of %u entries used", g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6],
                 g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15], d->used_entries,
                 d->max_entries);
    } else if (d->table == DISK_TABLE_MBR) {
        snprintf(line, sizeof line, "Disk signature %08X  -  %u of 4 primary entries used",
                 d->mbr_signature, d->used_entries);
    } else {
        line[0] = '\0';
    }
    gfx_draw_text_fit(s, fonts.small, h.x + 56, h.y + 54, line, h.w - 56, COLOR_TEXT_3);
}

static void draw_message(struct gfx_surface *s, struct gfx_rect r)
{
    uint32_t color = app.message_error ? COLOR_DANGER : COLOR_ACCENT;
    gfx_fill_round_rect(s, r, LOOK_CARD_RADIUS, gfx_with_alpha(color, 0x30));
    gfx_draw_round_rect(s, r, LOOK_CARD_RADIUS, 1, gfx_with_alpha(color, 0x90));
    look_badge(s, r.x + 10, r.y + (r.h - 18) / 2, 18,
               app.message_error ? LOOK_BADGE_ERROR : LOOK_BADGE_INFO);
    gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(r.x + 38, r.y + 4, r.w - 46, r.h - 6),
                          app.message, GFX_ALIGN_LEFT, COLOR_TEXT);
}

/* The map's segments for the current layout. */
struct segments {
    struct item items[ITEM_MAX];
    size_t  count;
    int32_t x[ITEM_MAX], w[ITEM_MAX];
};

static void map_segments(const struct layout *l, struct segments *sg)
{
    sg->count = layout_items(&app.layout, true, sg->items, ITEM_MAX);
    uint64_t sizes[ITEM_MAX];
    for (size_t i = 0; i < sg->count; i++)
        sizes[i] = sg->items[i].sectors;
    map_geometry(sizes, sg->count, l->map.w, MIN_SEGMENT, 3, sg->x, sg->w);
    for (size_t i = 0; i < sg->count; i++)
        sg->x[i] += l->map.x;
}

/* Which table row is this map item? */
static int row_of(const struct item *it)
{
    for (size_t i = 0; i < app.item_count; i++)
        if (app.items[i].kind == it->kind && app.items[i].index == it->index)
            return (int)i;
    return -1;
}

static void draw_map(struct gfx_surface *s, const struct layout *l)
{
    struct segments sg;
    map_segments(l, &sg);
    if (sg.count == 0) {
        struct gfx_rect r = l->map;
        draw_hatched(s, r, gfx_rgb(0x22, 0x22, 0x22), gfx_rgb(0x3A, 0x3A, 0x3A));
        const char *text = app.layout.info.table == DISK_TABLE_NONE
                         ? "Empty: no partition table. Create one to use the disk."
                         : app.layout.info.table == DISK_TABLE_UNKNOWN
                         ? "Contents not recognised." : "No partitions.";
        gfx_draw_text_in(s, fonts.normal, r, text, GFX_ALIGN_CENTER, COLOR_TEXT_2);
        return;
    }
    for (size_t i = 0; i < sg.count; i++) {
        const struct item *it = &sg.items[i];
        struct gfx_rect r = gfx_rect_make(sg.x[i], l->map.y, sg.w[i], l->map.h);
        int row = row_of(it);
        bool selected = row >= 0 && row == app.item;
        bool hot = row >= 0 && row == app.hover_map;
        char size[24];
        format_size(it->sectors * DISK_SECTOR, size, sizeof size);
        struct gfx_rect saved = s->clip;
        s->clip = gfx_rect_intersect(saved, r);
        if (it->kind == ITEM_GAP) {
            draw_hatched(s, r, gfx_rgb(0x22, 0x22, 0x22),
                         hot ? gfx_rgb(0x55, 0x55, 0x55) : gfx_rgb(0x3A, 0x3A, 0x3A));
            gfx_draw_text_in(s, fonts.small, gfx_rect_make(r.x + 6, r.y + 8, r.w - 12, 18),
                             "Free", GFX_ALIGN_LEFT, COLOR_TEXT_2);
            gfx_draw_text_in(s, fonts.small, gfx_rect_make(r.x + 6, r.y + 28, r.w - 12, 18),
                             size, GFX_ALIGN_LEFT, COLOR_TEXT_3);
        } else {
            const struct disk_part *p = &app.layout.parts[it->index];
            uint32_t color = part_color(p);
            gfx_fill_rect(s, r, gfx_mix(gfx_rgb(0x20, 0x20, 0x20), color, hot ? 0x70 : 0x58));
            gfx_fill_rect(s, gfx_rect_make(r.x, r.y, r.w, 5), color);
            /* How full: a lighter band from the left. */
            if ((p->flags & DPART_FREE_KNOWN) && p->fs_bytes > 0 && p->fs_bytes >= p->fs_free) {
                int32_t used = (int32_t)((p->fs_bytes - p->fs_free) * (uint64_t)r.w / p->fs_bytes);
                gfx_fill_rect(s, gfx_rect_make(r.x, r.y + r.h - 6, used, 6), color);
            }
            const char *title = p->label[0] ? p->label : p->name[0] ? p->name
                              : p->device[0] ? p->device : "Partition";
            gfx_draw_text_in(s, fonts.bold, gfx_rect_make(r.x + 6, r.y + 9, r.w - 12, 18),
                             title, GFX_ALIGN_LEFT, COLOR_TEXT);
            char line[64];
            snprintf(line, sizeof line, "%s %s", size,
                     p->fs != DISK_FS_NONE ? fs_name(p->fs) : "");
            gfx_draw_text_in(s, fonts.small, gfx_rect_make(r.x + 6, r.y + 30, r.w - 12, 16),
                             line, GFX_ALIGN_LEFT, COLOR_TEXT_2);
            if (p->flags & DPART_PROTECTED)
                icon_shield(s, r.x + r.w - 20, r.y + r.h - 24, 14, COLOR_TEXT);
            else if (p->flags & DPART_MOUNTED)
                gfx_fill_circle(s, (float)(r.x + r.w - 12), (float)(r.y + r.h - 16), 3.0f,
                                COLOR_GOOD);
        }
        s->clip = saved;
        if (selected) {
            gfx_draw_rect(s, gfx_rect_inset(r, -2), 2, COLOR_TEXT);
            if (app.focus == FOCUS_PARTS && !app.dlg.kind)
                gfx_draw_rect(s, gfx_rect_inset(r, -4), 1, COLOR_ACCENT);
        }
    }
}

/* The table's columns: header text and share of the width (in 1/100). */
static const struct { const char *title; int share; } columns[] = {
    { "Device", 12 }, { "Label / name", 17 }, { "Type", 19 }, { "File system", 11 },
    { "Size", 9 }, { "Used", 15 }, { "Mounted at", 17 },
};
#define COLUMN_COUNT (sizeof columns / sizeof columns[0])

static int visible_rows(const struct layout *l)
{
    int n = (l->table.h - ROW_H) / ROW_H;
    return n > 0 ? n : 0;
}

static void draw_table(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect t = l->table;
    if (t.h < ROW_H * 2)
        return;
    int32_t x[COLUMN_COUNT + 1];
    x[0] = t.x + 12;
    for (size_t c = 0; c < COLUMN_COUNT; c++)
        x[c + 1] = x[c] + (t.w - 24) * columns[c].share / 100;
    for (size_t c = 0; c < COLUMN_COUNT; c++)
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(x[c], t.y, x[c + 1] - x[c] - 8, ROW_H),
                         columns[c].title, GFX_ALIGN_LEFT, COLOR_TEXT_3);
    look_separator(s, t.x, t.y + ROW_H - 1, t.w);

    int rows = visible_rows(l);
    for (int v = 0; v < rows; v++) {
        int i = app.table_scroll + v;
        if (i >= (int)app.item_count)
            break;
        const struct item *it = &app.items[i];
        struct gfx_rect row = gfx_rect_make(t.x, t.y + ROW_H + v * ROW_H, t.w, ROW_H);
        if (i == app.item)
            gfx_fill_round_rect(s, row, 5, app.focus == FOCUS_PARTS
                                                ? gfx_rgba(0x2D, 0x7D, 0xD2, 0x70)
                                                : gfx_rgba(0xFF, 0xFF, 0xFF, 0x20));
        else if (i == app.hover_item)
            gfx_fill_round_rect(s, row, 5, LOOK_HOVER);
        char cell[COLUMN_COUNT][96];
        memset(cell, 0, sizeof cell);
        uint32_t color = COLOR_TEXT;
        char size[24];
        format_size(it->sectors * DISK_SECTOR, size, sizeof size);
        if (it->kind == ITEM_GAP) {
            strlcpy(cell[0], "-", sizeof cell[0]);
            strlcpy(cell[1], "Free space", sizeof cell[1]);
            strlcpy(cell[4], size, sizeof cell[4]);
            color = COLOR_TEXT_2;
        } else {
            const struct disk_part *p = &app.layout.parts[it->index];
            bool child = (p->flags & DPART_LOGICAL) != 0;
            snprintf(cell[0], sizeof cell[0], "%s%s", child ? "  " : "",
                     p->device[0] ? p->device : "-");
            if (p->label[0] && p->name[0])
                snprintf(cell[1], sizeof cell[1], "%s (%s)", p->label, p->name);
            else
                strlcpy(cell[1], p->label[0] ? p->label : p->name, sizeof cell[1]);
            strlcpy(cell[2], p->type_name, sizeof cell[2]);
            strlcpy(cell[3], p->flags & DPART_EXTENDED ? "" : fs_name(p->fs), sizeof cell[3]);
            strlcpy(cell[4], size, sizeof cell[4]);
            if ((p->flags & DPART_FREE_KNOWN) && p->fs_bytes >= p->fs_free) {
                char used[24];
                format_size(p->fs_bytes - p->fs_free, used, sizeof used);
                uint64_t pct = p->fs_bytes ? (p->fs_bytes - p->fs_free) * 100 / p->fs_bytes : 0;
                snprintf(cell[5], sizeof cell[5], "%s (%lu%%)", used, (unsigned long)pct);
            }
            strlcpy(cell[6], p->mount, sizeof cell[6]);
            if (p->flags & DPART_SYSTEM) {
                size_t n = strlen(cell[6]);
                strlcpy(cell[6] + n, " (/home)", sizeof cell[6] - n);
            }
            if (p->flags & DPART_FS_DIRTY) {
                size_t n = strlen(cell[3]);
                strlcpy(cell[3] + n, " (dirty)", sizeof cell[3] - n);
            }
        }
        for (size_t c = 0; c < COLUMN_COUNT; c++) {
            int32_t cx = x[c], cw = x[c + 1] - x[c] - 8;
            if (c == 0 && it->kind == ITEM_PART &&
                (app.layout.parts[it->index].flags & DPART_PROTECTED)) {
                icon_shield(s, cx, row.y + 8, 14, gfx_rgb(0xB9, 0x8C, 0xF0));
                cx += 18;
                cw -= 18;
            }
            gfx_draw_text_in(s, c == 0 ? fonts.bold : fonts.normal,
                             gfx_rect_make(cx, row.y, cw, ROW_H), cell[c], GFX_ALIGN_LEFT,
                             color);
        }
    }
    /* A note on the selected protected partition, under the rows. */
    const struct disk_part *p = selected_part();
    int shown = (int)app.item_count - app.table_scroll < rows ? (int)app.item_count -
                                                                 app.table_scroll : rows;
    int32_t y = t.y + ROW_H + shown * ROW_H + 8;
    if (p != NULL && (p->flags & DPART_PROTECTED) && y + 24 < t.y + t.h) {
        char text[160];
        snprintf(text, sizeof text, "%s is protected: %s. Deleting or formatting it needs its "
                 "name typed.", p->device, p->why_protected);
        icon_shield(s, t.x + 12, y + 4, 14, gfx_rgb(0xB9, 0x8C, 0xF0));
        gfx_draw_text_fit(s, fonts.normal, t.x + 34, y + 2, text, t.w - 40, COLOR_TEXT_2);
    }
    if ((int)app.item_count > rows) {
        struct look_scrollbar sb = {
            .rect = gfx_rect_make(t.x + t.w - LOOK_SCROLLBAR_SIZE, t.y + ROW_H,
                                  LOOK_SCROLLBAR_SIZE, rows * ROW_H),
            .vertical = true, .total = (int64_t)app.item_count, .visible = rows,
            .position = app.table_scroll,
        };
        look_scrollbar_draw(s, &sb);
    }
}

static void draw_main(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, l->main, LOOK_WINDOW);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, l->main);
    if (!app.have_layout) {
        gfx_draw_text_in(s, fonts.medium, l->main, app.disk_count ? "Reading the disk..."
                                                                  : "No disk selected",
                         GFX_ALIGN_CENTER, COLOR_TEXT_2);
        s->clip = saved;
        return;
    }
    draw_header(s, l);
    const struct disk_info *d = &app.layout.info;
    int32_t y = l->banners.y;
    if (!app.root) {
        draw_banner(s, gfx_rect_make(l->banners.x, y, l->banners.w, BANNER_H), COLOR_ACCENT,
                    "Only root can change disks. You can look; log in as root to change.",
                    true);
        y += BANNER_H + 6;
    }
    if (d->flags & DISK_READ_ONLY) {
        char text[120];
        snprintf(text, sizeof text, "Read-only: %s. Nothing on this disk can be changed.",
                 d->read_only_reason);
        draw_banner(s, gfx_rect_make(l->banners.x, y, l->banners.w, BANNER_H), COLOR_WARNING,
                    text, true);
        y += BANNER_H + 6;
    }
    if (d->flags & DISK_UNWRITTEN) {
        /* The data the disk refused, kept in memory: the person decides. */
        char kept[24], text[80];
        format_size(d->unwritten_bytes, kept, sizeof kept);
        snprintf(text, sizeof text, "Unwritten data: %s", kept);
        struct gfx_rect r = gfx_rect_make(l->banners.x, y, l->retry.x - 6 - l->banners.x,
                                          BANNER_H);
        draw_banner(s, gfx_rect_make(l->banners.x, y, l->banners.w, BANNER_H), COLOR_DANGER,
                    "", false);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 36, r.y, r.w - 44, r.h), text,
                         GFX_ALIGN_LEFT, COLOR_TEXT);
        bool retry_ok = allowed(ACT_RETRY_WRITES, NULL, 0);
        bool discard_ok = allowed(ACT_DISCARD_WRITES, NULL, 0);
        look_button(s, l->retry, action_names[ACT_RETRY_WRITES], LOOK_BUTTON_NORMAL,
                    (app.hover_unwritten == ACT_RETRY_WRITES ? LOOK_HOT : 0) |
                    (retry_ok ? 0 : LOOK_OFF));
        look_button(s, l->discard, action_names[ACT_DISCARD_WRITES], LOOK_BUTTON_DANGER,
                    (app.hover_unwritten == ACT_DISCARD_WRITES ? LOOK_HOT : 0) |
                    (discard_ok ? 0 : LOOK_OFF));
        y += BANNER_H + 6;
    }
    if (d->state != DISK_STATE_OK) {
        char text[200];
        snprintf(text, sizeof text, "%s%s", d->note[0] ? d->note : "The table is unusual",
                 d->state == DISK_STATE_PRIMARY_BAD || d->state == DISK_STATE_BACKUP_BAD
                     ? " - it can be repaired (right-click the disk)."
                     : " - it is shown, not changed.");
        draw_banner(s, gfx_rect_make(l->banners.x, y, l->banners.w, BANNER_H), COLOR_DANGER,
                    text, false);
    }
    if (l->message.w > 0)
        draw_message(s, l->message);
    draw_map(s, l);
    draw_table(s, l);
    s->clip = saved;
}

static void draw_status(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect r = l->status;
    gfx_fill_rect(s, r, LOOK_TOOLBAR);
    gfx_draw_hline(s, r.x, r.y, r.w, gfx_rgba(0, 0, 0, 0x60));
    bool job = app.job_active || (app.have_status && app.status.job != 0);
    int32_t text_w = r.w - 24;
    if (job) {
        /* Phase and progress, with a Stop for what can be stopped. */
        struct gfx_rect bar = gfx_rect_make(r.x + r.w - 260, r.y + 11, 180, 6);
        gfx_fill_round_rect(s, bar, 3, gfx_rgba(0xFF, 0xFF, 0xFF, 0x20));
        uint32_t permille = app.job_active ? app.job.progress : 0;
        gfx_fill_round_rect(s, gfx_rect_make(bar.x, bar.y, (int32_t)(bar.w * permille / 1000),
                                             bar.h), 3, COLOR_ACCENT);
        char pct[16];
        snprintf(pct, sizeof pct, "%u%%", permille / 10);
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(bar.x + bar.w + 8, r.y, 60, r.h), pct,
                         GFX_ALIGN_LEFT, COLOR_TEXT_2);
        text_w = bar.x - r.x - 24;
    }
    const char *text = app.hint[0] ? app.hint : NULL;
    char line[200];
    if (text == NULL && job) {
        snprintf(line, sizeof line, "%s%s%s%s",
                 app.job_active ? app.job.phase : "Another program is changing a disk",
                 app.job_active && app.job.device[0] ? " - " : "",
                 app.job_active ? app.job.device : "",
                 app.job_active && (app.job.flags & DISK_JOB_CAN_CANCEL)
                     ? "   (Esc stops it)" : "");
        text = line;
    }
    if (text == NULL) {
        size_t n = app.disk_count;
        snprintf(line, sizeof line, "%lu disk%s%s", (unsigned long)n, n == 1 ? "" : "s",
                 app.root ? "" : "  -  looking only (not root)");
        text = line;
    }
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(r.x + 12, r.y, text_w, r.h), text,
                     GFX_ALIGN_LEFT, app.hint[0] ? COLOR_WARNING : COLOR_TEXT_2);
}

/* Redraw and present whatever is dirty. */
static void flush(void)
{
    if (dirty == 0 || !app.visible || app.window == NULL)
        return;
    struct gfx_surface *s = wm_window_surface(app.window);
    if (s == NULL)
        return;
    struct layout l;
    layout_compute(s, &l);
    bool overlay = app.menu_open || app.dlg.kind != DLG_NONE;
    if (overlay)
        dirty = DIRTY_ALL;
    gfx_reset_clip(s);
    struct gfx_rect rects[4];
    size_t count = 0;
    if (dirty & DIRTY_TOOLBAR) {
        draw_toolbar(s, &l);
        rects[count++] = l.toolbar;
    }
    if (dirty & DIRTY_LIST) {
        draw_list(s, &l);
        rects[count++] = l.sidebar;
    }
    if (dirty & DIRTY_MAIN) {
        draw_main(s, &l);
        rects[count++] = l.main;
    }
    if (dirty & DIRTY_STATUS) {
        draw_status(s, &l);
        rects[count++] = l.status;
    }
    if (app.menu_open)
        draw_menu(s, &l);
    if (app.dlg.kind != DLG_NONE)
        draw_dialog(s, &l);
    int err = dirty == DIRTY_ALL ? wm_window_present(app.window, NULL, 0)
                                 : wm_window_present(app.window, rects, count);
    dirty = 0;
    if (err == -EPIPE)
        app.quit = true;
}

/* The whole window into `s`, with no window and no system calls: the
 * self-test's reference pictures (golden.h; PLAN.md TK1). The state is
 * replaced by the given disks and layout (row `item` selected), the way
 * poll_status and load_layout would fill it; the drawing is flush's. */
int disks_picture(struct gfx_surface *s, const struct disk_info *disks, size_t count,
                  const struct disk_layout *layout, int item)
{
    if (count > DISK_MAX || (count > 0 && disks == NULL))
        return -EINVAL;
    ui_init();
    memset(&app, 0, sizeof app);
    app.visible = true;
    app.root = true;
    app.disk = count > 0 ? 0 : -1;
    app.item = -1;
    app.hover_disk = app.hover_item = app.hover_map = app.hover_tool = -1;
    app.hover_unwritten = -1;
    app.focus = FOCUS_DISKS;
    if (count > 0)
        memcpy(app.disks, disks, count * sizeof *disks);
    app.disk_count = count;
    app.have_status = true;
    app.status.disks = (uint32_t)count;
    if (count > 0)
        strlcpy(app.disk_name, disks[0].name, sizeof app.disk_name);
    if (layout != NULL && count > 0) {
        app.layout = *layout;
        app.have_layout = true;
        app.item_count = layout_items(&app.layout, false, app.items, ITEM_MAX);
        if (item >= 0 && (size_t)item < app.item_count) {
            app.item = item;
            app.item_start = app.items[item].start;
        }
    }
    struct layout l;
    layout_compute(s, &l);
    gfx_reset_clip(s);
    draw_toolbar(s, &l);
    draw_list(s, &l);
    draw_main(s, &l);
    draw_status(s, &l);
    return 0;
}

/* --------------------------------------------------------------- input -- */

static void move_item(int delta)
{
    if (app.item_count == 0)
        return;
    int i = app.item < 0 ? 0 : app.item + delta;
    if (i < 0)
        i = 0;
    if (i >= (int)app.item_count)
        i = (int)app.item_count - 1;
    select_item(i);
}

static void keep_row_visible(const struct layout *l)
{
    int rows = visible_rows(l);
    if (rows <= 0 || app.item < 0)
        return;
    if (app.item < app.table_scroll)
        app.table_scroll = app.item;
    if (app.item >= app.table_scroll + rows)
        app.table_scroll = app.item - rows + 1;
}

/* Where the menu opens from the keyboard: under the selection. */
static void open_menu_at_selection(const struct layout *l)
{
    int32_t x = l->table.x + 40, y = l->table.y + ROW_H * 2;
    if (app.item >= 0) {
        int v = app.item - app.table_scroll;
        y = l->table.y + ROW_H + v * ROW_H + ROW_H;
    }
    open_menu(x, y);
}

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    bool ctrl = (e->modifiers & MOD_CTRL) != 0;
    bool alt = (e->modifiers & MOD_ALT) != 0;
    bool shift = (e->modifiers & MOD_SHIFT) != 0;
    if ((ctrl && e->key == KEY_Q) || (alt && e->key == KEY_F4)) {
        app.quit = true;
        return;
    }
    if (app.dlg.kind != DLG_NONE) {
        dlg_key(e);
        return;
    }
    struct gfx_surface *s = wm_window_surface(app.window);
    struct layout l;
    if (s != NULL)
        layout_compute(s, &l);
    else
        memset(&l, 0, sizeof l);
    if (app.menu_open) {
        switch (e->key) {
        case KEY_ESCAPE:
            app.menu_open = false;
            app.hint[0] = '\0';
            app_dirty(DIRTY_ALL);
            break;
        case KEY_UP:
        case KEY_DOWN: {
            int step = e->key == KEY_UP ? -1 : 1;
            int i = app.menu_hover < 0 ? 0 : app.menu_hover + step;
            if (i < 0)
                i = app.menu_count - 1;
            if (i >= app.menu_count)
                i = 0;
            app.menu_hover = i;
            menu_hint();
            break;
        }
        case KEY_ENTER:
        case KEY_KP_ENTER:
        case KEY_SPACE:
            menu_choose(app.menu_hover);
            break;
        default:
            break;
        }
        return;
    }
    switch (e->key) {
    case KEY_ESCAPE:
        if (app.job_active && (app.job.flags & DISK_JOB_CAN_CANCEL))
            cancel_job();
        else if (app.message[0]) {
            app.message[0] = '\0';
            app_dirty(DIRTY_ALL);
        } else if (wm_standalone())
            app.quit = true;
        return;
    case KEY_F5:
        disk_refresh();
        return;
    case KEY_TAB:
        app.focus = app.focus == FOCUS_DISKS ? FOCUS_PARTS : FOCUS_DISKS;
        app_dirty(DIRTY_LIST | DIRTY_MAIN);
        return;
    case KEY_UP:
    case KEY_DOWN:
        if (app.focus == FOCUS_DISKS)
            choose_disk(app.disk + (e->key == KEY_UP ? -1 : 1));
        else
            move_item(e->key == KEY_UP ? -1 : 1);
        keep_row_visible(&l);
        return;
    case KEY_LEFT:
    case KEY_RIGHT:
        app.focus = FOCUS_PARTS;
        move_item(e->key == KEY_LEFT ? -1 : 1);
        keep_row_visible(&l);
        app_dirty(DIRTY_LIST);
        return;
    case KEY_HOME:
    case KEY_END:
        if (app.focus == FOCUS_PARTS) {
            select_item(e->key == KEY_HOME ? 0 : (int)app.item_count - 1);
            keep_row_visible(&l);
        }
        return;
    case KEY_ENTER:
    case KEY_KP_ENTER:
    case KEY_MENU:
        open_menu_at_selection(&l);
        return;
    case KEY_F10:
        if (shift)
            open_menu_at_selection(&l);
        return;
    case KEY_DELETE:
        run_action(ACT_DELETE);
        return;
    case KEY_F2:
        run_action(ACT_EDIT);
        return;
    case KEY_N:
        if (ctrl)
            run_action(ACT_CREATE);
        return;
    default:
        return;
    }
}

/* The disk row under (x, y), or -1. */
static int disk_at(const struct layout *l, int32_t x, int32_t y)
{
    for (size_t i = 0; i < app.disk_count; i++) {
        struct gfx_rect row = gfx_rect_make(l->sidebar.x + 8,
                                            l->sidebar.y + 32 + (int32_t)i * (DISK_ROW_H + 4),
                                            l->sidebar.w - 16, DISK_ROW_H);
        if (gfx_rect_contains(row, x, y))
            return (int)i;
    }
    return -1;
}

/* The table row (index into items) under (x, y), or -1. */
static int table_row_at(const struct layout *l, int32_t x, int32_t y)
{
    if (!gfx_rect_contains(l->table, x, y) || y < l->table.y + ROW_H)
        return -1;
    int v = (y - l->table.y - ROW_H) / ROW_H;
    if (v >= visible_rows(l))
        return -1;
    int i = app.table_scroll + v;
    return i < (int)app.item_count ? i : -1;
}

/* The map segment under (x, y), as a table row, or -1. */
static int map_row_at(const struct layout *l, int32_t x, int32_t y)
{
    if (!app.have_layout || !gfx_rect_contains(l->map, x, y))
        return -1;
    struct segments sg;
    map_segments(l, &sg);
    for (size_t i = 0; i < sg.count; i++)
        if (x >= sg.x[i] && x < sg.x[i] + sg.w[i])
            return row_of(&sg.items[i]);
    return -1;
}

static void on_pointer(const struct input_event *e)
{
    struct gfx_surface *s = wm_window_surface(app.window);
    if (s == NULL)
        return;
    struct layout l;
    layout_compute(s, &l);
    bool left = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool right = (e->changed & BUTTON_RIGHT) && (e->buttons & BUTTON_RIGHT);

    if (app.dlg.kind != DLG_NONE) {
        dlg_pointer(&l, e);
        return;
    }
    if (app.menu_open) {
        struct gfx_rect r = menu_rect(&l);
        int hover = -1;
        if (gfx_rect_contains(r, e->x, e->y)) {
            int i = (e->y - r.y - LOOK_MENU_PAD) / LOOK_MENU_ROW;
            if (e->y >= r.y + LOOK_MENU_PAD && i >= 0 && i < app.menu_count)
                hover = i;
        }
        if (hover != app.menu_hover) {
            app.menu_hover = hover;
            menu_hint();
        }
        if (left || right) {
            if (hover >= 0)
                menu_choose(hover);
            else {
                app.menu_open = false;
                app.hint[0] = '\0';
                app_dirty(DIRTY_ALL);
            }
        }
        return;
    }

    /* Hover: toolbar (with the reason a button is greyed), list, map, table. */
    int tool = -1;
    for (size_t i = 0; i < TOOL_COUNT; i++)
        if (gfx_rect_contains(l.tools[toolbar[i]], e->x, e->y))
            tool = (int)toolbar[i];
    if (tool != app.hover_tool) {
        app.hover_tool = tool;
        char why[160];
        enum action a = tool == ACT_MOUNT ? mount_action() : (enum action)tool;
        if (tool >= 0 && !allowed(a, why, sizeof why))
            snprintf(app.hint, sizeof app.hint, "%s: %s", action_names[a], why);
        else
            app.hint[0] = '\0';
        app_dirty(DIRTY_TOOLBAR | DIRTY_STATUS);
    }
    int unwritten = gfx_rect_contains(l.retry, e->x, e->y) ? ACT_RETRY_WRITES
                  : gfx_rect_contains(l.discard, e->x, e->y) ? ACT_DISCARD_WRITES : -1;
    if (unwritten != app.hover_unwritten) {
        app.hover_unwritten = unwritten;
        char why[160];
        if (unwritten >= 0 && !allowed((enum action)unwritten, why, sizeof why))
            snprintf(app.hint, sizeof app.hint, "%s: %s", action_names[unwritten], why);
        else if (tool < 0)
            app.hint[0] = '\0';
        app_dirty(DIRTY_MAIN | DIRTY_STATUS);
    }
    bool close = gfx_rect_contains(l.close, e->x, e->y);
    if (close != app.hover_close) {
        app.hover_close = close;
        app_dirty(DIRTY_TOOLBAR);
    }
    int disk = disk_at(&l, e->x, e->y);
    if (disk != app.hover_disk) {
        app.hover_disk = disk;
        app_dirty(DIRTY_LIST);
    }
    int map = map_row_at(&l, e->x, e->y);
    int row = table_row_at(&l, e->x, e->y);
    if (map != app.hover_map || row != app.hover_item) {
        app.hover_map = map;
        app.hover_item = row;
        app_dirty(DIRTY_MAIN);
    }
    if (e->wheel != 0 && gfx_rect_contains(l.table, e->x, e->y)) {
        int rows = visible_rows(&l);
        int top = (int)app.item_count - rows;
        app.table_scroll -= e->wheel;
        if (app.table_scroll > top)
            app.table_scroll = top;
        if (app.table_scroll < 0)
            app.table_scroll = 0;
        app_dirty(DIRTY_MAIN);
    }
    if (!left && !right)
        return;
    if (close && left) {
        app.quit = true;
        return;
    }
    if (tool >= 0 && left) {
        enum action a = tool == ACT_MOUNT ? mount_action() : (enum action)tool;
        run_action(a);
        return;
    }
    if (unwritten >= 0 && left) {
        run_action((enum action)unwritten);
        return;
    }
    if (disk >= 0) {
        choose_disk(disk);
        app.focus = FOCUS_DISKS;
        app_dirty(DIRTY_LIST | DIRTY_MAIN);
        if (right)                      /* the disk's own actions */
            open_menu(e->x, e->y);
        return;
    }
    int pick = map >= 0 ? map : row;
    if (pick >= 0) {
        app.focus = FOCUS_PARTS;
        select_item(pick);
        app_dirty(DIRTY_LIST);
        if (right)
            open_menu(e->x, e->y);
    }
}

/* ---------------------------------------------------------------- main -- */

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        const char *disk = NULL;
        for (int i = 2; i < argc; i++)
            if (!golden_option(argc, argv, &i)) {
                if (disk != NULL) {
                    printf("usage: disks --selftest [--golden-out FOLDER] [DISK]\n");
                    return 2;
                }
                disk = argv[i];
            }
        return selftest_run(disk);
    }
    if (argc > 1) {
        printf("usage: disks                    open Disks\n"
               "       disks --selftest [--golden-out FOLDER] [DISK]\n"
               "                                check its logic (DISK: a scratch disk)\n");
        return 2;
    }
    ui_init();
    app.standalone = wm_standalone();
    struct account_entry me;
    app.root = identity(&me) == 0 && me.uid == 0;
    app.visible = true;
    app.disk = -1;
    app.item = -1;
    app.hover_disk = app.hover_item = app.hover_map = app.hover_tool = -1;
    app.hover_unwritten = -1;
    app.focus = FOCUS_DISKS;
    poll_status();

    int err = 0;
    app.window = wm_window_open("Disks", WINDOW_W, WINDOW_H, WM_FLAG_RESIZABLE, "disk", &err);
    if (app.window == NULL) {
        printf("disks: can't open a window: %s\n", error_name(err));
        return 1;
    }
    uint64_t next_poll = uptime_ms();
    uint64_t next_job = uptime_ms();
    int status = 0;
    while (!app.quit) {
        uint64_t now = uptime_ms();
        if (now >= next_poll) {
            poll_status();
            next_poll = now + (app.have_status && app.status.refreshing ? 100 : POLL_MS);
        }
        if (app.job_active && now >= next_job) {
            poll_job();
            next_job = now + JOB_POLL_MS;
        }
        if (app.message[0] && now >= app.message_until && !app.message_error) {
            app.message[0] = '\0';
            app_dirty(DIRTY_ALL);
        }
        flush();
        now = uptime_ms();
        uint64_t wake = next_poll;
        if (app.job_active && next_job < wake)
            wake = next_job;
        if (app.message[0] && !app.message_error && app.message_until < wake)
            wake = app.message_until;
        struct wm_event e;
        int r = wm_wait_event(&e, wake > now ? wake - now : 1);
        if (r < 0) {
            status = r;
            break;
        }
        if (r == 0)
            continue;
        switch (e.type) {
        case WM_EVENT_KEY:
            on_key(&e.input);
            break;
        case WM_EVENT_POINTER:
            on_pointer(&e.input);
            break;
        case WM_EVENT_RESIZE:
            app_dirty(DIRTY_ALL);
            break;
        case WM_EVENT_VISIBLE:
            app.visible = e.on;
            if (e.on)
                app_dirty(DIRTY_ALL);
            break;
        case WM_EVENT_CLOSE:
            app.quit = true;
            break;
        case WM_EVENT_TRAY:             /* no tray icons */
        case WM_EVENT_FRAME:            /* never asks for frames */
        case WM_EVENT_WINDOW_LIST:      /* nor watches the windows */
        case WM_EVENT_ATTENTION:     /* only for the secure screen */
        case WM_EVENT_TRAY_MENU:     /* no tray menus */
        case WM_EVENT_SUMMON:        /* only Search is summoned */
        case WM_EVENT_DRAG_ENTER:    /* takes no drops: not answering */
        case WM_EVENT_DRAG_OVER:     /* refuses them (protocol.h)     */
        case WM_EVENT_DRAG_LEAVE:
        case WM_EVENT_DROP:
        case WM_EVENT_DRAG_DONE:     /* and starts no drags */
            break;
        case WM_EVENT_GONE:
            status = -EPIPE;
            app.quit = true;
            break;
        case WM_EVENT_FOCUS:
            break;
        }
    }
    wm_window_close(app.window);
    if (status == -EPIPE && wm_standalone())
        printf("disks: the screen was taken back (Ctrl+Alt+Backspace)\n");
    return 0;
}
