/*
 * disks - see and change the disks: partition, format, resize, check,
 * mount.
 *
 *   disks                     open it (a window on the desktop; the whole
 *                             screen from the console)
 *   disks --selftest [DISK]   check its logic and its window without a
 *                             screen (and with DISK, a scratch disk, the
 *                             kernel's jobs end to end); exit code =
 *                             failed checks
 *
 * THE WINDOW (view.c, through the toolkit since TK4c)
 *   left     the disks: an icon for the bus, the model, the size, a lock
 *            when it is read-only (and why, in the header)
 *   top      the actions for what is selected; one that can't be done now
 *            is greyed out, and its tooltip says why
 *   right    the disk's header, a proportional map of its partitions
 *            (free space hatched, the selection outlined), and a table
 *
 * KEYS
 *   Tab            the next part of the window (tool bar, disks, map, table)
 *   Up/Down        the disk list or the table (whichever has the keys)
 *   Left/Right     the partitions (on the map, or wherever nothing else
 *                  takes them)
 *   Enter, Menu, Shift+F10, right-click   the actions for the selection
 *   Del  delete    Ctrl+N  create    F2  properties    F5  look again
 *   Esc  close a menu or dialog, stop a job that can be stopped, put the
 *        message away (from the console: quit)    Ctrl+Q  quit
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
 * NEVER FROZEN
 * Timers, not waiting: the disks are looked at every 500 ms (100 ms while
 * the kernel reads them again), a job every 100 ms while it runs; looking
 * only copies the kernel's description. The toolkit redraws only what
 * changed.
 */
#include "disks.h"
#include "golden.h"
#include <stddef.h>

#define MESSAGE_MS     10000
#define POLL_MS        500
#define REFRESH_POLL_MS 100
#define JOB_POLL_MS    100

/* --------------------------------------------------------------- state -- */

struct disks_app app;
static kui_app *the_app;                /* for the timers (NULL in pictures) */
static int poll_timer, poll_ms;

/* Mount or Unmount: what the shared button does now. */
static const struct disk_part *selected_part(void);
enum action disks_mount_action(void)
{
    const struct disk_part *p = selected_part();
    return p != NULL && (p->flags & DPART_MOUNTED) ? ACT_UNMOUNT : ACT_MOUNT;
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
    /* an answer stays until it is read: errors until Esc, the rest ten
     * seconds */
    if (app.message_timer > 0)
        kui_timer_stop(the_app, app.message_timer);
    app.message_timer = 0;
    if (!error && the_app != NULL) {
        int id = kui_timer_start(the_app, MSG_MESSAGE_GONE, MESSAGE_MS, false);
        app.message_timer = id > 0 ? id : 0;
    }
}

/* Read the selected disk's layout again; keep the selection by start. */
static void read_layout(void)
{
    bool had = app.have_layout;
    app.have_layout = false;
    app.item_count = 0;
    app.map_count = 0;
    app.layout_plug = 0;
    app.read_plug = 0;
    app.read_error = 0;
    if (app.disk < 0)
        return;
    /* The plug number before and after (review r3, finding 16): the same
     * twice, so the layout is that very disk's; a stick swapped while it
     * was read is read again at the next change (the status serial). */
    long plug = disk_plug(app.disk_name);
    if (plug <= 0)
        return;
    int err = disk_layout(app.disk_name, &app.layout);
    if (disk_plug(app.disk_name) != plug)
        return;
    app.read_plug = (uint64_t)plug;     /* that disk, whatever the layout said */
    if (err < 0) {
        app.read_error = err;
        return;
    }
    disk_clean_layout(&app.layout);
    app.layout_plug = (uint64_t)plug;
    app.have_layout = true;
    app.item_count = layout_items(&app.layout, false, app.items, ITEM_MAX);
    app.map_count = layout_items(&app.layout, true, app.map, ITEM_MAX);
    int keep = -1;
    for (size_t i = 0; i < app.item_count; i++)
        if (had && app.items[i].start == app.item_start && keep < 0)
            keep = (int)i;
    if (keep < 0 && app.item_count > 0)
        keep = 0;
    app.item = keep;
    if (keep >= 0)
        app.item_start = app.items[keep].start;
}

static void dlg_close(void);

/* Is the open dialog's disk still the very disk it was opened on? The
 * same name is not enough: a stick pulled and another pushed in gets the
 * old one's name (audit 17, D1). */
static bool dialog_disk_same(const struct dialog *d)
{
    return d->plug != 0 && app.have_layout && app.layout_plug == d->plug &&
           strcmp(d->req.disk, app.disk_name) == 0;
}

/* The dialog's disk is still there under its plug, but its layout
 * couldn't be read again (audit 17 review L-4, K1696: -ENOMEM, -EBUSY, a
 * slow stick's -EIO): not "the disk changed". The dialog stays, says so,
 * and OK waits for a read that works. */
static bool dialog_disk_unread(const struct dialog *d)
{
    return d->plug != 0 && !app.have_layout && app.read_error < 0 &&
           app.read_plug == d->plug && strcmp(d->req.disk, app.disk_name) == 0;
}

static const char unread_words[] = "Couldn't read the disk's layout again";

static void dialog_say_unread(struct dialog *d)
{
    snprintf(d->error, sizeof d->error, "%s: %s. OK waits until it can be read.",
             unread_words, error_name(app.read_error));
}

/* The dialog is about a disk that is no longer there under its name:
 * close it, start nothing, and say why. */
static void dialog_disk_changed(void)
{
    char name[DISK_NAME_MAX];
    strlcpy(name, app.dlg.req.disk, sizeof name);
    dlg_close();
    message(true, "%s changed while the dialog was open (it was unplugged, or another "
            "disk has its name now). Nothing was done; look at it again and choose.",
            name[0] ? name : "The disk");
}

void disks_layout_loaded(void)
{
    struct dialog *d = &app.dlg;
    if (d->kind == DLG_NONE)
        return;
    if (dialog_disk_unread(d)) {
        dialog_say_unread(d);
    } else if (!dialog_disk_same(d)) {
        dialog_disk_changed();
    } else if (strncmp(d->error, unread_words, sizeof unread_words - 1) == 0) {
        d->error[0] = '\0';            /* read again: OK works */
    }
}

static void load_layout(void)
{
    read_layout();
    disks_layout_loaded();
}

/* Read the list of disks; keep the selected one by name. */
static void load_disks(void)
{
    long n = disk_list(app.disks, DISK_MAX);
    app.disk_count = n < 0 ? 0 : (size_t)n > DISK_MAX ? DISK_MAX : (size_t)n;
    for (size_t i = 0; i < app.disk_count; i++)
        disk_clean_info(&app.disks[i]);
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
}

/* Cheap: has anything changed? Then read it all again. */
static void poll_status(void)
{
    struct disk_status st;
    if (disk_status(&st) < 0)
        return;
    bool changed = !app.have_status || st.serial != app.status.serial;
    app.status = st;
    app.have_status = true;
    if (changed)
        load_disks();
}

static void choose_disk(int index)
{
    if (index < 0 || (size_t)index >= app.disk_count || index == app.disk)
        return;
    app.disk = index;
    strlcpy(app.disk_name, app.disks[index].name, sizeof app.disk_name);
    app.item_start = 0;
    app.have_layout = false;
    load_layout();
}

/* ---------------------------------------------------------------- jobs -- */

/* Start `req` on the disk with plug number `plug`: the kernel refuses it
 * (-ESTALE) when another disk has the name by now. */
static void start_job_on(struct disk_request *req, long plug)
{
    req->disk[sizeof req->disk - 1] = '\0';
    long id = plug <= 0 ? (plug < 0 ? plug : -ENODEV) : disk_start_on(req, (uint64_t)plug);
    if (id < 0) {
        message(true, "%s", req->reply[0] ? req->reply : error_name((int)-id));
        return;
    }
    app.job_id = (uint64_t)id;
    app.job_active = true;
    memset(&app.job, 0, sizeof app.job);
    strlcpy(app.job.phase, "Starting", sizeof app.job.phase);
    /* how far? ten times a second until it ends */
    if (app.job_timer <= 0 && the_app != NULL) {
        int t = kui_timer_start(the_app, MSG_JOB, JOB_POLL_MS, true);
        app.job_timer = t > 0 ? t : 0;
    }
}

/* A job that needs no dialog: on that very disk (review r3, finding 16),
 * the one whose layout is on the screen as the person pressed. */
static void start_job(struct disk_request *req)
{
    req->disk[sizeof req->disk - 1] = '\0';
    long plug = app.have_layout && strcmp(req->disk, app.disk_name) == 0
              ? (long)app.layout_plug : disk_plug(req->disk);
    start_job_on(req, plug);
}

static void job_ended(void)
{
    app.job_active = false;
    if (app.job_timer > 0)
        kui_timer_stop(the_app, app.job_timer);
    app.job_timer = 0;
}

static void poll_job(void)
{
    if (!app.job_active)
        return;
    struct disk_job j;
    int err = disk_job(app.job_id, &j);
    if (err < 0) {
        job_ended();
        message(true, "The disk operation's result was lost (%s).", error_name(-err));
        return;
    }
    app.job = j;
    if (j.state < DISK_JOB_DONE)
        return;
    job_ended();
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
    uint32_t generation = app.dlg.generation;
    memset(&app.dlg, 0, sizeof app.dlg);
    app.dlg.generation = generation;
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
    uint32_t generation = d->generation + 1;
    memset(d, 0, sizeof *d);
    d->generation = generation;
    d->action = a;
    d->kind = DLG_CONFIRM;
    d->plug = app.have_layout ? app.layout_plug : 0;   /* the disk the person sees */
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
            app.menu_open = false;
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
    app.menu_open = false;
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
        return;
    }
    /* The disk the dialog was opened on, or nothing (audit 17, D1): the
     * poll closes the dialog when it sees the change, and this catches a
     * change it has not seen yet being read. */
    if (dialog_disk_unread(d)) {
        dialog_say_unread(d);
        return;
    }
    if (!dialog_disk_same(d)) {
        dialog_disk_changed();
        return;
    }
    long plug = (long)d->plug;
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
            return;
        }
        if (d->format && sectors < FAT32_MIN_SECTORS) {
            snprintf(d->error, sizeof d->error, "FAT32 needs at least 33 MiB; make it "
                     "bigger or switch formatting off.");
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
            for (uint32_t i = 0; i < app.layout.info.partition_count && i < DISK_PART_MAX; i++)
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
    start_job_on(&r, plug);
}

/* Actions that need no dialog. */
static void run_action(enum action a)
{
    char why[160];
    app.menu_open = false;
    if (a < 0 || a >= ACT_COUNT)
        return;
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

const char *disks_ok_label(enum action a)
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
    app.menu_generation++;              /* new keys: the keys start at its top */
    app.menu_open = true;
}

/* ----------------------------------------------------- what view.c asks -- */

struct context disks_context(void) { return current_context(); }
bool disks_allowed(enum action a, char *why, size_t size) { return allowed(a, why, size); }
const struct disk_part *disks_selected_part(void) { return selected_part(); }

bool disks_job_running(void)
{
    return app.job_active || (app.have_status && app.status.job != 0);
}

/* ------------------------------------------------------------- updates -- */

/* The type a click on the chooser steps to: the next one, round; editing,
 * "keep it" counts as one and the current type is skipped. */
static void dlg_type_step(struct dialog *d)
{
    d->type_index = d->type_index + 1 >= d->type_count ? (d->kind == DLG_EDIT ? -1 : 0)
                                                       : d->type_index + 1;
    if (d->kind == DLG_EDIT && d->type_index == d->type_original)
        d->type_index = d->type_index + 1 >= d->type_count ? -1 : d->type_index + 1;
}

/* Device names, labels and sizes are plain ASCII: nothing else is taken. */
static bool plain_ascii(const char *text, size_t length)
{
    for (size_t i = 0; i < length; i++)
        if ((unsigned char)text[i] < 0x20 || (unsigned char)text[i] >= 0x7F)
            return false;
    return true;
}

static void dialog_message(const struct kui_msg *m)
{
    struct dialog *d = &app.dlg;
    if (d->kind == DLG_NONE)
        return;
    switch (m->msg) {
    case MSG_DLG:
        if (m->what == KUI_WHAT_CLOSE)          /* Esc */
            dlg_close();
        return;
    case MSG_DLG_CANCEL:
        dlg_close();
        return;
    case MSG_DLG_OK:
        dlg_accept();
        return;
    case MSG_DLG_FORMAT: d->format = m->value != 0; break;
    case MSG_DLG_MOUNT:  d->mount = m->value != 0; break;
    case MSG_DLG_GPT:    d->gpt = true; break;
    case MSG_DLG_MBR:    d->gpt = false; break;
    case MSG_DLG_TYPE:
        if (d->show_type && d->type_count > 0)
            dlg_type_step(d);
        break;
    default: {
        uint32_t index = m->msg - MSG_DLG_FIELD;
        if (m->msg < MSG_DLG_FIELD || index >= (uint32_t)d->field_count)
            return;
        struct field *f = &d->fields[index];
        size_t n = m->text != NULL ? m->text_len : 0;
        if (n > f->max)
            n = f->max;
        if (!plain_ascii(m->text, n)) {
            snprintf(d->error, sizeof d->error, "Only plain letters, digits and signs "
                     "(ASCII) can be typed here.");
            return;
        }
        if (n > 0)
            memcpy(f->text, m->text, n);
        f->text[n] = '\0';
        d->error[0] = '\0';
        if (m->value == KUI_EDIT_SUBMIT)        /* Enter: as OK */
            dlg_accept();
        return;
    }
    }
    d->error[0] = '\0';
}

/* The window's id of an element: the keys from the root, the last a
 * numbered one (a list's item). */
static kui_id item_id(const char *const *path, size_t count, const char *name, uint64_t n)
{
    return kui_child_id(disks_id(path, count), kui_key_n(name, n));
}

/* The menu from the keyboard: under the selected row (as before TK4c). */
static void open_menu_at_selection(kui_ui *ui)
{
    static const char *const table[] = { "disks", "body", "main", "table" };
    static const char *const rows[] = { "disks", "body", "main", "table", "rows" };
    struct gfx_rect t = { 0 }, r;
    kui_rect_of(ui, disks_id(table, 4), &t);
    int32_t x = t.x + 40, y = t.y + ROW_H * 2;
    if (app.item >= 0 && kui_rect_of(ui, item_id(rows, 5, "row", (uint64_t)app.item), &r))
        y = r.y + r.h;
    open_menu(x, y);
}

static void key(kui_ui *ui, const struct kui_msg *m)
{
    if (m->what != KUI_WHAT_KEY)
        return;
    if ((m->value == KUI_KEY_F10 && m->last == KUI_MOD_SHIFT) ||
        (m->value == KUI_KEY_MENU && m->last == 0)) {
        open_menu_at_selection(ui);
        return;
    }
    if (m->last != 0)
        return;                         /* Ctrl, Alt: the commands' */
    switch (m->value) {
    case KUI_KEY_ESCAPE:
        if (app.job_active && (app.job.flags & DISK_JOB_CAN_CANCEL)) {
            cancel_job();
        } else if (app.message[0]) {
            app.message[0] = '\0';
            if (app.message_timer > 0)
                kui_timer_stop(the_app, app.message_timer);
            app.message_timer = 0;
        } else if (app.standalone) {
            kui_quit(the_app, 0);
        }
        break;
    case KUI_KEY_LEFT:
    case KUI_KEY_UP:
        if (app.item_count > 0)
            select_item(app.item <= 0 ? 0 : app.item - 1);
        break;
    case KUI_KEY_RIGHT:
    case KUI_KEY_DOWN:
        if (app.item_count > 0)
            select_item(app.item < 0 ? 0 : app.item + 1 < (int)app.item_count
                                                ? app.item + 1 : (int)app.item_count - 1);
        break;
    case KUI_KEY_HOME:
        select_item(0);
        break;
    case KUI_KEY_END:
        select_item((int)app.item_count - 1);
        break;
    case KUI_KEY_ENTER:
        open_menu_at_selection(ui);
        break;
    default:
        break;
    }
}

/* The table row a share of the map is (the map leaves out an extended
 * container, the table shows it). */
static int row_of_share(int64_t place)
{
    if (place < 0 || (uint64_t)place >= app.map_count)
        return -1;
    const struct item *it = &app.map[place];
    for (size_t i = 0; i < app.item_count; i++)
        if (app.items[i].kind == it->kind && app.items[i].index == it->index)
            return (int)i;
    return -1;
}

/* Look every POLL_MS, or every REFRESH_POLL_MS while the kernel reads the
 * disks again (F5, a disk plugged in). */
static void poll_pace(void)
{
    int want = app.have_status && app.status.refreshing ? REFRESH_POLL_MS : POLL_MS;
    if (the_app == NULL || want == poll_ms)
        return;
    if (poll_timer > 0)
        kui_timer_stop(the_app, poll_timer);
    int id = kui_timer_start(the_app, MSG_POLL, (uint32_t)want, true);
    poll_timer = id > 0 ? id : 0;
    poll_ms = id > 0 ? want : 0;
}

/* A fingerprint of everything the painters draw from: the whole state
 * but the version itself (the last field). Cheap next to a frame: a few
 * thousand words, once per message. */
static uint64_t state_print(void)
{
    const unsigned char *bytes = (const unsigned char *)&app;
    size_t n = offsetof(struct disks_app, version);
    uint64_t h = 0xCBF29CE484222325ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, bytes + i, 8);
        h = (h ^ w) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    for (; i < n; i++)
        h = (h ^ bytes[i]) * 0x100000001B3ull;
    return h;
}

static void update(kui_app *a, kui_ui *ui, const struct kui_msg *m);

/* kui's update. The painters draw again only when something they draw
 * from changed (audit 17, D3): an idle poll twice a second that finds
 * nothing new draws nothing. The person's choices (theme, scale) always
 * draw again. */
void disks_update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)state;
    (void)user;
    the_app = a;
    static uint64_t drawn;
    static bool have_drawn;
    update(a, kui_app_ui(a), m);
    uint64_t now = state_print();
    if (!have_drawn || now != drawn || m->msg == MSG_CHOICES)
        app.version++;
    drawn = now;                        /* the version is not in it */
    have_drawn = true;
}

/* The person's alone (audit 17, D4; docs/AI.md 3.1): starting any disk
 * job from a dialog, typing the name that confirms it, and the actions
 * that erase data. kui refuses an agent on these elements already
 * (KUI_PERSON_ONLY, and K539 in a root program); this is the second
 * lock, for a message that reaches update another way. */
static bool agent_refused(const struct kui_msg *m)
{
    if (m->source != KUI_SOURCE_AGENT)
        return false;
    const char *what = NULL;
    if (m->msg == MSG_DLG_OK && app.dlg.kind != DLG_NONE && !app.dlg.view_only)
        what = "confirm a change to a disk";
    else if (m->msg >= MSG_DLG_FIELD && m->msg - MSG_DLG_FIELD < (uint32_t)app.dlg.field_count &&
             app.dlg.fields[m->msg - MSG_DLG_FIELD].typed_name)
        what = "type the name that confirms a change to a disk";
    else if (m->msg == MSG_ACTION && m->value >= 0 && m->value < ACT_COUNT &&
             action_destroys((enum action)m->value))
        what = "start an action that erases data";
    if (what == NULL)
        return false;
    message(true, "An agent can't %s: only the person can (docs/AI.md 3.1).", what);
    return true;
}

static void update(kui_app *a, kui_ui *ui, const struct kui_msg *m)
{
    if (agent_refused(m))
        return;
    if (m->msg >= MSG_DLG) {
        dialog_message(m);
        return;
    }
    switch (m->msg) {
    case MSG_START: {                   /* after the first frame */
        static const char *const list[] = { "disks", "body", "side", "in", "list" };
        kui_act(ui, disks_id(list, 5), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
        break;
    }
    case MSG_KEYS:
        key(ui, m);
        break;
    case MSG_CLOSE:
    case MSG_QUIT:
        kui_quit(a, 0);
        break;
    case MSG_POLL:
        poll_status();
        poll_pace();
        break;
    case MSG_JOB:
        poll_job();
        break;
    case MSG_MESSAGE_GONE:
        if (m->value == app.message_timer && !app.message_error) {
            app.message[0] = '\0';
            app.message_timer = 0;
        }
        break;
    case MSG_REFRESH:
        disk_refresh();
        break;
    case MSG_ACTION:
        app.menu_open = false;
        if (m->value >= 0 && m->value < ACT_COUNT)
            run_action((enum action)m->value);
        break;
    case MSG_MENU:
        if (m->what == KUI_WHAT_CLOSE)
            app.menu_open = false;
        break;
    case MSG_DISK:
        if (m->value >= 0)
            choose_disk((int)m->value);
        if (m->what == KUI_WHAT_ACTIVATE)
            open_menu_at_selection(ui);
        else if (m->what == KUI_WHAT_MENU)  /* the disk's own actions */
            open_menu(m->x, m->y);
        break;
    case MSG_ROW:
        if (m->value >= 0 && m->value < (int64_t)app.item_count)
            select_item((int)m->value);
        if (m->what == KUI_WHAT_ACTIVATE)
            open_menu_at_selection(ui);
        else if (m->what == KUI_WHAT_MENU)
            open_menu(m->x, m->y);
        break;
    case MSG_PART: {
        int row = row_of_share(m->value);
        if (row >= 0)
            select_item(row);
        if (m->what == KUI_WHAT_MENU)
            open_menu(m->x, m->y);
        break;
    }
    default:
        break;
    }
}

/* Before the first frame: Disks' looks, the poll, and the keys to the
 * disk list once it exists. */
static int setup(kui_app *a, void *user)
{
    (void)user;
    the_app = a;
    int err = disks_templates(a);
    if (err < 0)
        return err;
    poll_ms = 0;
    poll_pace();
    if (poll_timer <= 0)
        return -E2BIG;
    return kui_post(a, MSG_START, 0);
}

/* ------------------------------------------------------------ pictures -- */

/* The state for the given disks and layout (row `item` selected), the
 * way poll_status and load_layout would fill it, with no system calls:
 * the reference pictures and the window self-test (selftest.c). */
int disks_fill(const struct disk_info *disks, size_t count, const struct disk_layout *layout,
               int item)
{
    if (count > DISK_MAX || (count > 0 && disks == NULL))
        return -EINVAL;
    memset(&app, 0, sizeof app);
    the_app = NULL;
    poll_timer = poll_ms = 0;
    app.root = true;
    app.disk = count > 0 ? 0 : -1;
    app.item = -1;
    if (count > 0)
        memcpy(app.disks, disks, count * sizeof *disks);
    for (size_t i = 0; i < count; i++)
        disk_clean_info(&app.disks[i]);
    app.disk_count = count;
    app.have_status = true;
    app.status.disks = (uint32_t)count;
    if (count > 0)
        strlcpy(app.disk_name, disks[0].name, sizeof app.disk_name);
    if (layout != NULL && count > 0) {
        app.layout = *layout;
        disk_clean_layout(&app.layout);
        app.have_layout = true;
        app.layout_plug = DISKS_FILL_PLUG;  /* made up: no disk has it */
        app.item_count = layout_items(&app.layout, false, app.items, ITEM_MAX);
        app.map_count = layout_items(&app.layout, true, app.map, ITEM_MAX);
        if (item >= 0 && (size_t)item < app.item_count) {
            app.item = item;
            app.item_start = app.items[item].start;
        }
    }
    return 0;
}

/* Disks' looks only: no poll (the state stays as disks_fill made it). */
int disks_picture_setup(kui_app *a, void *user)
{
    (void)user;
    return disks_templates(a);
}

/* The window into `s`, as kui_run would draw it, with no window: the
 * self-test's reference pictures (golden.h; PLAN.md TK1). The disk list
 * has the keys, as when Disks opens. `choices` (NULL: the defaults) are
 * the person's, followed as kui_run follows them (K481). */
int disks_picture(struct gfx_surface *s, const struct disk_info *disks, size_t count,
                  const struct disk_layout *layout, int item,
                  const struct kui_choices *choices)
{
    if (s == NULL)
        return -EINVAL;
    int r = disks_fill(disks, count, layout, item);
    if (r < 0)
        return r;
    struct kui_app_def def = { .size = sizeof def, .state = &app, .view = disks_view,
                               .update = disks_update, .setup = disks_picture_setup };
    kui_app *a = NULL;
    r = kui_app_create(&def, &a);
    if (r == 0 && choices != NULL && kui_app_follow(a, choices, kui_system_theme(choices->dark)) < 0)
        r = -EINVAL;
    if (r == 0)
        r = kui_app_frame(a, s->width, s->height);
    if (r == 0 && count > 0) {
        static const char *const list[] = { "disks", "body", "side", "in", "list" };
        kui_act(kui_app_ui(a), disks_id(list, 5), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
        struct kui_event none = { .size = sizeof none };
        kui_app_event(a, &none);
        r = kui_app_frame(a, s->width, s->height);
    }
    if (r == 0)
        kui_paint(kui_app_ui(a), s, true);
    kui_app_destroy(a);
    the_app = NULL;
    return r;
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
    app.standalone = wm_standalone();
    struct account_entry me;
    app.root = identity(&me) == 0 && me.uid == 0;
    app.disk = -1;
    app.item = -1;
    poll_status();
    struct kui_app_def def = {
        .size = sizeof def, .title = "Disks", .icon = "disk", .width = WINDOW_W,
        .height = WINDOW_H, .resizable = true, .state = &app, .view = disks_view,
        .update = disks_update, .keys_msg = MSG_KEYS, .close_msg = MSG_CLOSE, .setup = setup,
        .choices_msg = MSG_CHOICES,
    };
    int r = kui_run_app(&def);
    disks_view_free();
    if (r < 0) {
        printf("disks: can't open a window: %s\n", error_name(r));
        return 1;
    }
    return 0;
}
