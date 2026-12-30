/*
 * page_trash.c - Storage > Trash: what the Trash holds and how long it
 * keeps it (as Windows' Storage Sense and the Recycle Bin's properties).
 *
 * WHAT IT SHOWS. How many items are in the person's Trash and how much
 * space they take (every file inside the folders counted), an "Open
 * Trash" button (Files, on the Trash), the auto-delete choice and Empty
 * Trash.
 *
 * NEVER WAITING ON A DISK. The size is a walk of ~/.Trash/files: WALK_STEP
 * entries per step of the event loop (work()), into a second set of
 * numbers that replaces the shown one only when the walk is over, so a
 * Trash of a million files never freezes the window. Folders deeper than
 * WALK_DEPTH and entries past WALK_ENTRIES_MAX are left out, and the page
 * says "at least" then. Walked again every REFRESH_MS while shown.
 *
 * AUTO-DELETE ([files] trash_auto_delete, system_prefs.h). Never, after
 * 1 hour, 24 hours, 7 days or 30 days in the Trash, by each item's note
 * (DeletionDate). transferk carries it out (docs/TRANSFERS.md section 17):
 * every 5 minutes it makes one journaled Empty-Trash job of what is older,
 * so a power cut midway resumes, and Transfers shows it like any job.
 *
 * WHEN THE DISK IS LOW, AND A SIZE LIMIT (K895; [files] trash_when_low,
 * trash_max_size). As Windows' Storage Sense and the Recycle Bin's
 * maximum size: when the Trash's disk has less free space than 5, 10 or
 * 20 per cent of it, or the Trash holds more than 1, 5, 10 or 50 GB, the
 * items moved there longest ago are deleted for good until it is back
 * (transferk, at the same looks; one journaled job, each item logged).
 * Only items whose date in the Trash is known. Both off by default.
 *
 * EMPTY TRASH. After the person's yes in a dialog that says how many
 * items and how much space, the items go to transferk as Empty-Trash jobs
 * (the Trash has one writer, transferk: docs/TRANSFERS.md 14). Connecting
 * may take a moment, so it is asked on a thread of its own; the page
 * shows it is working and says what happened. Run as administrator (the
 * root dialog), it is refused: transferk serves only the person.
 *
 * THE PERSON'S ALONE (person_only). An agent can read every number in
 * the meaning tree but neither empty the Trash nor change how long it
 * keeps things, when the disk is low or how big it may grow - each
 * deletes files for good (docs/AI.md 3.1).
 */
#include "settingsapp.h"
#include "fileops/fileops.h"
#include "transfer/client.h"

enum { ID_OPEN = 1, ID_AGE, ID_EMPTY, ID_EMPTY_YES, ID_CANCEL, ID_LOW, ID_MAX };

#define REFRESH_MS        5000
#define WALK_STEP         128           /* entries per step                 */
#define WALK_DEPTH        24            /* folders open at once             */
#define WALK_ENTRIES_MAX  1000000u      /* a walk's whole budget            */
#define EMPTY_BATCH       1024u         /* items per Empty-Trash job        */

/* The numbers, as shown and as being walked. */
struct trash_numbers {
    uint64_t items;                     /* directly in files/               */
    uint64_t files;                     /* every file, inside folders too   */
    uint64_t bytes;
    bool     partial;                   /* too deep or too many: "at least" */
};

static char trash_root[FILE_PATH_MAX], trash_files[FILE_PATH_MAX];
static bool have_trash;
static struct trash_numbers shown, walking;
static bool walked;                     /* a walk has finished once         */
static bool walk_running;
static int walk_dirs[WALK_DEPTH];
static char walk_path[WALK_DEPTH][FILE_PATH_MAX];
static int walk_depth;
static uint32_t walk_entries;
static uint64_t next_walk;
static const char *service_name;       /* the selftest's transferk, or NULL */

/* Empty Trash on a thread: connecting to transferk may wait. */
static struct {
    bool     asking;                    /* the dialog is open               */
    bool     running;
    int      done;                      /* atomic: the thread has finished  */
    thread_t thread;
    char     root[FILE_PATH_MAX];       /* the thread's copies              */
    int      result;                    /* items asked for, or an error     */
    uint32_t refused_rule;
} empty;

void trash_page_use(const char *service, const char *trash)
{
    service_name = service;
    if (trash != NULL) {
        have_trash = strlcpy(trash_root, trash, sizeof trash_root) < sizeof trash_root &&
                     trash_files_folder(trash_root, trash_files) == 0;
    } else {
        have_trash = trash_folder(trash_root) == 0 &&
                     trash_files_folder(trash_root, trash_files) == 0;
    }
    walked = false;
    walk_running = false;
}

static void walk_close_all(void)
{
    while (walk_depth > 0)
        handle_close(walk_dirs[--walk_depth]);
}

static void walk_start(void)
{
    if (walk_running)
        return;
    if (trash_root[0] == '\0')
        trash_page_use(service_name, NULL);
    memset(&walking, 0, sizeof walking);
    walk_entries = 0;
    walk_depth = 0;
    if (!have_trash) {
        shown = walking;
        walked = true;
        next_walk = uptime_ms() + REFRESH_MS;
        return;
    }
    int dir = file_open(trash_files, FILE_READ | FILE_DIRECTORY);
    if (dir < 0) {
        /* No files folder yet: an empty Trash (made on the first use). */
        shown = walking;
        walked = true;
        next_walk = uptime_ms() + REFRESH_MS;
        return;
    }
    walk_dirs[0] = dir;
    strlcpy(walk_path[0], trash_files, sizeof walk_path[0]);
    walk_depth = 1;
    walk_running = true;
    app_work_soon();
}

static void walk_finish(void)
{
    walk_close_all();
    walk_running = false;
    shown = walking;
    walked = true;
    next_walk = uptime_ms() + REFRESH_MS;
    app_redraw();
}

/* One step: up to WALK_STEP entries, going into folders (a link is not
 * followed: dir_read gives its own type, and only FILE_TYPE_DIR opens). */
static uint64_t work(uint64_t now)
{
    if (!walk_running)
        return UINT64_MAX;
    for (int n = 0; n < WALK_STEP; n++) {
        if (walk_depth == 0) {
            walk_finish();
            return UINT64_MAX;
        }
        if (walk_entries >= WALK_ENTRIES_MAX) {
            walking.partial = true;
            walk_finish();
            return UINT64_MAX;
        }
        struct file_entry e;
        int top = walk_depth - 1;
        int r = dir_read(walk_dirs[top], &e);
        if (r != 1) {
            if (r < 0)
                walking.partial = true;         /* a folder that can't be read */
            handle_close(walk_dirs[top]);
            walk_depth--;
            continue;
        }
        walk_entries++;
        if (top == 0)
            walking.items++;
        if (e.type != FILE_TYPE_DIR) {
            walking.files++;
            walking.bytes += e.size;
            continue;
        }
        if (walk_depth >= WALK_DEPTH) {
            walking.partial = true;
            continue;
        }
        char path[FILE_PATH_MAX];
        if (path_join(walk_path[top], e.name, path) < 0) {
            walking.partial = true;
            continue;
        }
        int dir = file_open(path, FILE_READ | FILE_DIRECTORY);
        if (dir < 0) {
            walking.partial = true;
            continue;
        }
        walk_dirs[walk_depth] = dir;
        strlcpy(walk_path[walk_depth], path, sizeof walk_path[walk_depth]);
        walk_depth++;
    }
    return now;
}

/* ------------------------------------------------------- Empty Trash -- */

/* The thread: every item of the Trash's files folder, in jobs of at most
 * EMPTY_BATCH items. The items asked for, or a negative errno. */
static int empty_thread(void *arg)
{
    (void)arg;
    int result = 0;
    char files[FILE_PATH_MAX];
    char (*paths)[FILE_PATH_MAX] = NULL;
    const char **list = NULL;
    struct tc_client c;
    bool connected = false;
    int dir = -1;
    if (trash_files_folder(empty.root, files) < 0) {
        result = -ENOENT;
        goto out;
    }
    paths = calloc(EMPTY_BATCH, FILE_PATH_MAX);
    list = calloc(EMPTY_BATCH, sizeof *list);
    if (paths == NULL || list == NULL) {
        result = -ENOMEM;
        goto out;
    }
    int err = service_name != NULL ? tc_connect_name(&c, service_name) : tc_connect(&c);
    if (err < 0) {
        result = err;
        goto out;
    }
    connected = true;
    dir = file_open(files, FILE_READ | FILE_DIRECTORY);
    if (dir < 0) {
        result = dir == -ENOENT ? 0 : dir;
        goto out;
    }
    for (;;) {
        uint32_t n = 0;
        struct file_entry e;
        int r;
        while (n < EMPTY_BATCH && (r = dir_read(dir, &e)) == 1)
            if (path_join(files, e.name, paths[n]) == 0)
                list[n] = paths[n], n++;
        if (n == 0)
            break;
        uint64_t job;
        struct tx_reply reply;
        memset(&reply, 0, sizeof reply);
        err = tc_job_new(&c, TJ_DELETE, TJ_ASK, TJ_TRASH, NULL, list, n, &job, &reply);
        if (err < 0) {
            empty.refused_rule = reply.rule;
            result = result > 0 ? result : err;
            break;
        }
        result += (int)n;
        if (n < EMPTY_BATCH)
            break;
    }
out:
    if (dir >= 0)
        handle_close(dir);
    if (connected)
        tc_close(&c);
    free(list);
    free(paths);
    empty.result = result;
    __atomic_store_n(&empty.done, 1, __ATOMIC_RELEASE);
    return 0;
}

static void empty_start(void)
{
    empty.asking = false;
    if (app_root_task()) {
        app_toast(true, "Emptying the Trash is " ROOT_TASK_NOT_HERE);
        return;
    }
    if (empty.running || !have_trash)
        return;
    strlcpy(empty.root, trash_root, sizeof empty.root);
    empty.result = 0;
    empty.refused_rule = 0;
    empty.done = 0;
    int err = thread_create(&empty.thread, empty_thread, NULL);
    if (err < 0) {
        app_toast(true, "The Trash can't be emptied now: %s.", error_name(err));
        return;
    }
    empty.running = true;
}

/* The thread has finished: say what happened. */
static bool empty_check(void)
{
    if (!empty.running || !__atomic_load_n(&empty.done, __ATOMIC_ACQUIRE))
        return false;
    thread_join(empty.thread, NULL);
    empty.running = false;
    int r = empty.result;
    if (r > 0)
        app_toast(false, "Deleting %d item%s for good: Transfers shows the progress.", r,
                  r == 1 ? "" : "s");
    else if (r == 0)
        app_toast(false, "The Trash is already empty.");
    else if (r == -EAGAIN)
        app_toast(true, "The transfer service is starting: try again in a moment.");
    else
        app_toast(true, "The Trash can't be emptied: %s.", error_name(r));
    next_walk = 0;                      /* look again at once */
    return true;
}

/* -------------------------------------------------------------- page -- */

static void enter(void)
{
    walk_start();
}

static bool tick(void)
{
    bool changed = empty_check();
    if (!walk_running && uptime_ms() >= next_walk)
        walk_start();
    return changed;
}

static void leave(void)
{
    empty.asking = false;
}

/* "1,234 items, 3.2 MB" (with "at least" when the walk stopped short). */
static void numbers_text(const struct trash_numbers *n, char *out, size_t size)
{
    char count[32], bytes[32];
    format_count(n->items, count, sizeof count);
    size_words(n->bytes, bytes, sizeof bytes);
    snprintf(out, size, "%s%s item%s, %s", n->partial ? "At least " : "", count,
             n->items == 1 ? "" : "s", bytes);
}

static void view_dialog(kui_ui *ui)
{
    kui_dialog_open(ui, KUI_P(.flags = PAGE_DIALOG_FLAGS, .key = kui_key("empty"),
                              .msg = PM(ID_CANCEL), .width = KUI_FIXED(420), .gap = 10),
                    "Empty Trash");
    char text[200], numbers[96];
    numbers_text(&shown, numbers, sizeof numbers);
    snprintf(text, sizeof text, "Delete everything in the Trash for good (%s)? This can't be "
             "undone.", numbers);
    kui_text(ui, text, .key = kui_key("question"), .flags = KUI_WRAP, .width = KUI_GROW);
    kui_row(ui, .key = kui_key("buttons"), .width = KUI_GROW, .gap = 8, .align_x = KUI_END,
            .align_y = KUI_CENTER) {
        kui_button(ui, "Cancel", .key = kui_key("cancel"), .msg = PM(ID_CANCEL));
        kui_button(ui, "Empty Trash", .key = kui_key("ok"), .msg = PM(ID_EMPTY_YES),
                   .variant = KUI_BUTTON_DANGER);
    }
    kui_close(ui);
}

static void view(kui_ui *ui)
{
    char line[160];
    if (!have_trash && walked) {
        part_hero(ui, ICON_TRASH, "Trash", "This account has no Trash (no home folder)",
                  DOT_GREY);
        return;
    }
    if (!walked)
        snprintf(line, sizeof line, "Counting what the Trash holds...");
    else if (shown.items == 0)
        snprintf(line, sizeof line, "Empty");
    else
        numbers_text(&shown, line, sizeof line);
    part_hero(ui, ICON_TRASH, "Trash", line, walked && shown.items > 0 ? DOT_GOOD : DOT_GREY);

    part_heading(ui, "What it holds");
    part_card_open(ui, "holds");
    char items[64], files[64], bytes[64];
    format_count(shown.items, items, sizeof items);
    format_count(shown.files, files, sizeof files);
    size_words(shown.bytes, bytes, sizeof bytes);
    if (shown.partial) {
        snprintf(line, sizeof line, "At least %s", bytes);
        part_value(ui, "Space used", "Some folders were too deep or too many to count",
                   walked ? line : "...");
    } else {
        part_value(ui, "Space used", "Every file in the Trash, inside folders too",
                   walked ? bytes : "...");
    }
    part_line(ui);
    snprintf(line, sizeof line, "%s (%s file%s)", items, files, shown.files == 1 ? "" : "s");
    part_value(ui, "Items", "What you moved there: a folder counts once",
               walked ? line : "...");
    part_line(ui);
    bool can_open = !wm_standalone() && !app_root_task();
    part_action(ui, "Open Trash", app_root_task() ? "Files is " ROOT_TASK_NOT_HERE
                                                  : "Restore or delete single items in Files",
                "Open Trash", ID_OPEN, 0, PART_NORMAL, can_open);
    part_line(ui);
    const char *why = empty.running ? "Asking the transfer service..."
                      : app_root_task() ? "Emptying is " ROOT_TASK_NOT_HERE
                      : "Delete everything in the Trash for good, after you say yes";
    part_action(ui, "Empty Trash", why, empty.running ? "Working..." : "Empty Trash...",
                ID_EMPTY, 0, PART_DANGER,
                walked && shown.items > 0 && !empty.running && !app_root_task());
    part_close(ui);

    part_heading(ui, "Auto-delete");
    part_card_open(ui, "auto");
    struct system_prefs p;
    app_system_prefs(&p);
    static const char *const ages[SYSTEM_TRASH_AGE_COUNT] = {
        "Never", "1 hour", "24 hours", "7 days", "30 days"
    };
    char detail[200];
    if (p.trash_auto_delete == SYSTEM_TRASH_NEVER)
        snprintf(detail, sizeof detail, "Items stay until you empty the Trash");
    else
        snprintf(detail, sizeof detail, "Items in the Trash longer than %s are deleted for "
                 "good (checked every 5 minutes; Transfers shows it)",
                 ages[p.trash_auto_delete]);
    part_choices(ui, "Delete items in the Trash after", detail, ID_AGE, ages,
                 SYSTEM_TRASH_AGE_COUNT, p.trash_auto_delete, true);
    part_line(ui);
    static const char *const lows[SYSTEM_TRASH_LOW_COUNT] = { "Never", "5 %", "10 %", "20 %" };
    if (p.trash_when_low == SYSTEM_TRASH_LOW_NEVER)
        snprintf(detail, sizeof detail, "The Trash is never emptied because the disk is full");
    else
        snprintf(detail, sizeof detail, "When the disk has less than %u %% free, the oldest "
                 "items in the Trash are deleted for good until it has that much again",
                 system_trash_low_percent[p.trash_when_low]);
    part_choices(ui, "Empty when free space is under", detail, ID_LOW, lows,
                 SYSTEM_TRASH_LOW_COUNT, p.trash_when_low, true);
    part_line(ui);
    static const char *const sizes[SYSTEM_TRASH_MAX_COUNT] = {
        "No limit", "1 GB", "5 GB", "10 GB", "50 GB"
    };
    if (p.trash_max_size == SYSTEM_TRASH_MAX_NONE)
        snprintf(detail, sizeof detail, "The Trash may grow as big as the disk allows");
    else
        snprintf(detail, sizeof detail, "Past %s, the oldest items in the Trash are deleted for "
                 "good until it is under again", sizes[p.trash_max_size]);
    part_choices(ui, "Keep the Trash under", detail, ID_MAX, sizes, SYSTEM_TRASH_MAX_COUNT,
                 p.trash_max_size, true);
    part_close(ui);
    part_note(ui, "The age counts from when each item was moved to the Trash; the oldest go "
                  "first. Items moved there while the clock wasn't known, or by another system, "
                  "are never deleted by themselves. The Transfers window shows each deletion, "
                  "and the log names every item.");

    if (empty.asking)
        view_dialog(ui);
}

static void update(int id, int value, const struct kui_msg *m)
{
    (void)m;
    switch (id) {
    case ID_OPEN:
        if (have_trash && app_launch_with("/bin/files", trash_files))
            app_toast(false, "Files opens the Trash in a window of its own.");
        break;
    case ID_AGE:
        if (value >= 0 && value < SYSTEM_TRASH_AGE_COUNT) {
            struct system_prefs p;
            app_system_prefs(&p);
            if (p.trash_auto_delete != value) {
                p.trash_auto_delete = (uint8_t)value;
                app_save_system(&p);
            }
        }
        break;
    case ID_LOW:
        if (value >= 0 && value < SYSTEM_TRASH_LOW_COUNT) {
            struct system_prefs p;
            app_system_prefs(&p);
            if (p.trash_when_low != value) {
                p.trash_when_low = (uint8_t)value;
                app_save_system(&p);
            }
        }
        break;
    case ID_MAX:
        if (value >= 0 && value < SYSTEM_TRASH_MAX_COUNT) {
            struct system_prefs p;
            app_system_prefs(&p);
            if (p.trash_max_size != value) {
                p.trash_max_size = (uint8_t)value;
                app_save_system(&p);
            }
        }
        break;
    case ID_EMPTY:
        if (walked && shown.items > 0 && !empty.running)
            empty.asking = true;
        break;
    case ID_EMPTY_YES:
        if (empty.asking)
            empty_start();
        break;
    case ID_CANCEL:
        empty.asking = false;
        break;
    default:
        break;
    }
}

/* For the selftest: the numbers shown, whether a walk or an Empty is
 * still going, and the dialog. */
bool trash_page_state(uint64_t *items, uint64_t *files, uint64_t *bytes, bool *busy)
{
    *items = shown.items;
    *files = shown.files;
    *bytes = shown.bytes;
    *busy = walk_running || empty.running || !walked;
    return empty.asking;
}

const struct page page_trash = {
    .name = "Trash",
    .key = "storage/trash",
    .aliases = "trash|bin|recycle-bin|recyclebin",
    .keywords = "Space used|Trash size=Space used|Items|Open Trash|Auto-delete|"
                "Delete items in the Trash after|Storage sense=Auto-delete|"
                "Empty when free space is under|Low disk space=Empty when free space is under|"
                "Keep the Trash under|Trash size limit=Keep the Trash under|"
                "Recycle bin=Empty Trash|Empty Trash|Delete for good=Empty Trash",
    .icon = ICON_TRASH,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
    .work = work,
    .leave = leave,
    .person_only = true,
};
