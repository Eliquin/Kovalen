/*
 * page_apps.c - Apps: the installed apps, and uninstalling one.
 *
 * WHAT A PROGRAM CAN SEE
 *   SECURITY_APP_LIST  the installed apps (anyone): name, folder
 *                      (/InstalledApps/NAME), program; -ENODEV where
 *                      apps can't be installed (files not kept on the
 *                      stick). The same list `apps` prints and the
 *                      desktop's menu shows (security/apps.c).
 *   app.conf           each app's title and version (appconf.h, read as
 *                      strictly as the installer and the desktop read it)
 *   the folder         its size: added up in the background, ONE APP PER
 *                      STEP of the event loop (work()), so a big app
 *                      never holds up the window
 *   SYS_PROCESS_LIST   whether a program of the app is running now
 *
 * WHAT ONLY ROOT CAN DO
 * Removing an app is `uninstall NAME` (Kondensar's program,
 * user/programs/kondensar/install.c), which only root may run: the kernel
 * refuses SECURITY_APP_REMOVE to anyone else. Root's Settings runs
 * `uninstall NAME --yes [--delete-data]` in a hidden shell (shell.c),
 * exactly what root could do in the Terminal. Anyone else asks the
 * system's root dialog (TK5c, rootwork.c): the desktop shows it, root's
 * password is typed on the kernel's secure screen (K1400) - this page
 * never sees it - and the kernel runs
 * `settings --uninstall-app NAME [--delete-data]` as root, which is
 * apps_uninstall_cli below, the same shell path. The page hears only
 * whether it worked, and looks at the list again.
 *
 * AN APP THAT IS RUNNING
 * The kernel lets an app be removed while it runs: its folder is renamed
 * aside and deleted, and a running program keeps the file it was started
 * from (it is open, and nobody may write it, K90) until it ends; a file
 * that can't be deleted while open is deleted at the next start
 * (security/apps.c, recover). The app can't be started again, and files
 * of its folder it opens later may be gone. The sheet says so when a
 * program of the app is open; nothing is ended for you.
 */
#include "settingsapp.h"
#include "security.h"

enum {
    ID_UNINSTALL = 1, ID_STORAGE, ID_STARTUP, ID_FILTER,
    ID_DELETE_DATA, ID_CANCEL, ID_OK,
};

#define APPS_SHOWN   SECURITY_APPS_MAX   /* every app the kernel can list */
#define LOOK_MS      3000           /* the list looked at again          */
#define SIZE_DEPTH   12             /* folders deep, when adding up      */

static struct account_entry me;
static bool have_me;
static struct app_row rows[APPS_SHOWN];
static char gens[APPS_SHOWN][24];   /* which install each row is         */
static int row_count;
static long list_status;            /* 0, -ENODEV (no place), an error   */
static int size_next;               /* the next row whose size is added  */
static uint64_t next_look;

static struct {
    bool              open;
    char              name[APPCONF_NAME_MAX + 1];   /* by name: the list   */
    char              title[APPCONF_TITLE_MAX + 1]; /* may change under it */
    bool              delete_data;
    bool              running;
    char              error[200];
    bool              working;          /* the shell or root's dialog is on it */
} sheet;

/* The job's result (job_done), for the window and for --uninstall-app. */
static struct {
    bool                  cli;          /* no window: just remember        */
    char                  name[APPCONF_NAME_MAX + 1];
    char                  title[APPCONF_TITLE_MAX + 1];
    bool                  delete_data;
    bool                  over;
    enum uninstall_result result;
    char                  message[240];
} job;

static bool is_root(void)
{
    return have_me && me.uid == 0;
}

/* ------------------------------------------------------------ the list -- */

static bool read_conf(const char *folder, struct appconf *conf)
{
    static char text[APPCONF_MAX + 1];
    char path[FILE_PATH_MAX];
    if ((size_t)snprintf(path, sizeof path, "%s/app.conf", folder) >= sizeof path)
        return false;
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    long n = file_read(h, text, sizeof text);
    handle_close(h);
    return n >= 0 && (size_t)n <= APPCONF_MAX &&
           appconf_parse(text, (size_t)n, conf, NULL, 0) == 0;
}

/* Which rows have a program running now (not a system program of the
 * same name: those run from /bin). */
static bool mark_running(void)
{
    static struct process_entry list[PROCESS_LIST_MAX];
    long n = process_list(list, PROCESS_LIST_MAX);
    bool changed = false;
    for (int i = 0; i < row_count; i++) {
        bool running = false;
        const char *base = program_base(rows[i].program);
        for (long j = 0; j < n && !running; j++)
            running = list[j].state == PROCESS_ENTRY_RUNNING &&
                      !(list[j].flags & PROCESS_ENTRY_SYSTEM) &&
                      strcmp(list[j].name, base) == 0;
        changed |= running != rows[i].running;
        rows[i].running = running;
    }
    return changed;
}

/* Read the kernel's list (and each app.conf) again. Sizes already added
 * up stay for the same install. True if anything changed. */
static bool reload(void)
{
    have_me = identity(&me) == 0;
    static struct security_app list[APPS_SHOWN];
    long n = security_apps(list, APPS_SHOWN);
    long status = n < 0 ? n : 0;
    if (n < 0)
        n = 0;
    if (n > APPS_SHOWN)
        n = APPS_SHOWN;
    bool same = status == list_status && n == row_count;
    for (long i = 0; same && i < n; i++) {
        bool found = false;
        for (int j = 0; j < row_count && !found; j++)
            found = strcmp(rows[j].name, list[i].name) == 0 && strcmp(gens[j], list[i].gen) == 0;
        same = found;
    }
    if (same)
        return mark_running();

    static struct app_row fresh[APPS_SHOWN];
    static char fresh_gens[APPS_SHOWN][24];
    for (long i = 0; i < n; i++) {
        struct app_row *r = &fresh[i];
        memset(r, 0, sizeof *r);
        snprintf(r->name, sizeof r->name, "%s", list[i].name);
        snprintf(r->program, sizeof r->program, "%s", list[i].program);
        snprintf(r->path, sizeof r->path, "%s", list[i].path);
        struct appconf conf;
        if (read_conf(list[i].path, &conf) && strcmp(conf.name, list[i].name) == 0) {
            snprintf(r->title, sizeof r->title, "%s", conf.title);
            snprintf(r->version, sizeof r->version, "%s", conf.version);
        } else {
            snprintf(r->title, sizeof r->title, "%s", list[i].name);
        }
        snprintf(fresh_gens[i], sizeof fresh_gens[i], "%s", list[i].gen);
        for (int j = 0; j < row_count; j++)
            if (strcmp(rows[j].name, r->name) == 0 && strcmp(gens[j], list[i].gen) == 0) {
                r->size = rows[j].size;
                r->size_known = rows[j].size_known;
            }
    }
    /* Sorted by title; each row's install found again by its name. */
    app_rows_sort(fresh, (int)n);
    for (long i = 0; i < n; i++)
        for (long j = 0; j < n; j++)
            if (strcmp(fresh[i].name, list[j].name) == 0)
                snprintf(gens[i], sizeof gens[i], "%s", fresh_gens[j]);
    memcpy(rows, fresh, (size_t)n * sizeof rows[0]);
    row_count = (int)n;
    list_status = status;
    size_next = 0;
    mark_running();
    app_work_soon();
    return true;
}

static void enter(void)
{
    reload();
    next_look = uptime_ms() + LOOK_MS;
}

/* Once a second while shown: every few seconds, has an app been
 * installed or removed meanwhile (Files' Install, the Terminal)? */
static bool tick(void)
{
    if (uptime_ms() < next_look)
        return false;
    next_look = uptime_ms() + LOOK_MS;
    return reload();
}

/* The bytes of everything under `path` (links not followed). */
static uint64_t folder_size(const char *path, int depth)
{
    if (depth > SIZE_DEPTH)
        return 0;
    int dir = file_open(path, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW);
    if (dir < 0)
        return 0;
    uint64_t total = 0;
    struct file_entry entry;
    while (dir_read(dir, &entry) == 1) {
        if (entry.type == FILE_TYPE_DIR) {
            char child[FILE_PATH_MAX];
            if ((size_t)snprintf(child, sizeof child, "%s/%s", path, entry.name) < sizeof child)
                total += folder_size(child, depth + 1);
        } else if (entry.type == FILE_TYPE_FILE) {
            total += entry.size;
        }
    }
    handle_close(dir);
    return total;
}

/* One step: one app's size. */
static uint64_t work(uint64_t now)
{
    while (size_next < row_count && rows[size_next].size_known)
        size_next++;
    if (size_next >= row_count)
        return UINT64_MAX;
    struct app_row *r = &rows[size_next++];
    r->size = folder_size(r->path, 0);
    r->size_known = true;
    return now;
}

static const struct app_row *find_row(const char *name)
{
    for (int i = 0; i < row_count; i++)
        if (strcmp(rows[i].name, name) == 0)
            return &rows[i];
    return NULL;
}

/* ------------------------------------------------------------ the job -- */

/* The shell's answer to `uninstall`: what happened, in words. */
static void job_done(bool finished, const char *answer)
{
    size_t length;
    const char *text = shell_output(&length);
    int deleted = 0, kept = 0;
    job.result = finished ? uninstall_verdict(text, length, job.name, &deleted, &kept)
                          : UNINSTALL_FAILED;
    job.over = true;
    if (job.result == UNINSTALL_DONE) {
        if (job.delete_data && kept > 0)
            snprintf(job.message, sizeof job.message,
                     "%s was uninstalled; its data in %d home%s deleted, but %d home%s "
                     "kept some (a link in the way, or it couldn't be deleted).", job.title,
                     deleted, deleted == 1 ? "" : "s", kept, kept == 1 ? "" : "s");
        else if (!job.delete_data)
            snprintf(job.message, sizeof job.message,
                     "%s was uninstalled. People's data of it is kept in ~/AppData/%s.",
                     job.title, job.name);
        else if (deleted > 0)
            snprintf(job.message, sizeof job.message,
                     "%s was uninstalled, and its data in %d home%s deleted.", job.title,
                     deleted, deleted == 1 ? "" : "s");
        else
            snprintf(job.message, sizeof job.message,
                     "%s was uninstalled; nobody had data of it.", job.title);
    } else if (job.result == UNINSTALL_TOO_MANY_TRIES || job.result == UNINSTALL_FAILED) {
        /* The shell's own words say most (the wait, the reason). */
        if (!finished || answer[0] == '\0')
            snprintf(job.message, sizeof job.message, "%s",
                     answer[0] != '\0' ? answer : uninstall_result_text(job.result));
        else
            snprintf(job.message, sizeof job.message, "Not uninstalled: %s", answer);
    } else {
        snprintf(job.message, sizeof job.message, "%s", uninstall_result_text(job.result));
    }
    if (job.cli)
        return;

    sheet.working = false;
    reload();
    if (job.result == UNINSTALL_DONE || job.result == UNINSTALL_NO_APP ||
        job.result == UNINSTALL_NO_PLACE) {
        /* Done, or nothing left to try here: back to the (new) list. */
        sheet.open = false;
        app_toast(job.result != UNINSTALL_DONE, "%s", job.message);
    } else {
        snprintf(sheet.error, sizeof sheet.error, "%s", job.message);
    }
}

/* Root's dialog answered (rootwork.c): 0 when `settings --uninstall-app`
 * ran as root and said it worked. Its own words were in the dialog. */
static void root_done(int status)
{
    sheet.working = false;
    reload();
    if (status == 0) {
        if (job.delete_data)
            app_toast(false, "%s was uninstalled, and its data deleted where it could be "
                      "(the dialog said anything kept).", job.title);
        else
            app_toast(false, "%s was uninstalled. People's data of it is kept in ~/AppData/%s.",
                      job.title, job.name);
        sheet.open = false;
    } else {
        snprintf(sheet.error, sizeof sheet.error, "%s", root_work_text(status));
    }
}

/* Start `uninstall` for job.name as root; 0 or the error (job.message
 * says it). */
static int start_job(void)
{
    char command[96];
    if (!uninstall_command(job.name, job.delete_data, command, sizeof command)) {
        snprintf(job.message, sizeof job.message, "\"%s\" is not an app's name.", job.name);
        return -EINVAL;
    }
    job.over = false;
    int err = shell_run(command, job_done);
    if (err < 0)
        snprintf(job.message, sizeof job.message, "A shell could not be started: %s.",
                 error_name(err));
    return err;
}

/* ------------------------------------------------------------- dialog -- */

static void open_sheet(const struct app_row *r)
{
    snprintf(sheet.name, sizeof sheet.name, "%s", r->name);
    snprintf(sheet.title, sizeof sheet.title, "%s", r->title);
    mark_running();
    sheet.running = r->running;
    sheet.delete_data = false;
    sheet.error[0] = '\0';
    sheet.working = false;
    sheet.open = true;
}

static void close_sheet(void)
{
    if (sheet.working)
        return;                         /* let the shell or the dialog finish */
    sheet.open = false;
}

static void submit(void)
{
    if (sheet.working || shell_busy() || root_work_busy())
        return;
    job.cli = false;
    snprintf(job.name, sizeof job.name, "%s", sheet.name);
    snprintf(job.title, sizeof job.title, "%s", sheet.title);
    job.delete_data = sheet.delete_data;
    int err;
    /* Root runs the command itself, in the hidden shell; a root task (run
     * as administrator) may start no shell (the kernel refuses it: the
     * root dialog's rules), so it asks the dialog, as anyone else does. */
    if (is_root() && !app_root_task()) {
        err = start_job();
        if (err < 0)
            snprintf(sheet.error, sizeof sheet.error, "%s", job.message);
    } else {
        err = root_work_ask(WM_ROOT_UNINSTALL_APP, job.name, job.delete_data, root_done);
        if (err < 0)
            snprintf(sheet.error, sizeof sheet.error, "%s", root_work_text(err));
    }
    if (err == 0) {
        sheet.working = true;
        sheet.error[0] = '\0';
    }
}

static void view_sheet(kui_ui *ui)
{
    if (!sheet.open)
        return;
    kui_dialog_open(ui, KUI_P(.flags = PAGE_DIALOG_FLAGS, .key = kui_key("uninstall"), .msg = PM(ID_CANCEL),
                              .width = KUI_FIXED(440), .gap = 10), "Uninstall App");
    char text[320];
    const struct app_row *r = find_row(sheet.name);
    snprintf(text, sizeof text, "Uninstall %s%s%s? The app is removed for everyone on this "
             "computer.", sheet.title, r != NULL && r->version[0] ? " " : "",
             r != NULL ? r->version : "");
    kui_text(ui, text, .key = kui_key("question"), .flags = KUI_WRAP, .width = KUI_GROW);
    kui_row(ui, .key = kui_key("data"), .width = KUI_GROW, .align_y = KUI_CENTER) {
        kui_text(ui, "Also delete everyone's data of it", .width = KUI_GROW);
        kui_switch(ui, "", .key = kui_key("switch"), .name = "Also delete everyone's data",
                   .checked = sheet.delete_data, .msg = PM(ID_DELETE_DATA),
                   .flags = sheet.working ? KUI_DISABLED : 0);
    }
    snprintf(text, sizeof text, sheet.delete_data
             ? "Every account's ~/AppData/%s and everything in it is deleted too."
             : "People's data of it, in ~/AppData/%s, is kept: installing it again finds it "
               "there.", sheet.name);
    kui_text(ui, text, .key = kui_key("data-note"), .flags = KUI_WRAP, .width = KUI_GROW,
             .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
    if (sheet.running) {
        snprintf(text, sizeof text, "%s is open right now. It keeps running until it is "
                 "closed, but can't be started again, and files of its folder may be gone "
                 "for it.", sheet.title);
        part_status(ui, text, DOT_WARNING);
    }
    if (!is_root())
        kui_text(ui, "Only the administrator may remove apps: the system asks for root's "
                     "password in a window of its own.", .key = kui_key("root-note"),
                 .flags = KUI_WRAP, .width = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
                 .color = KUI_TOKEN(KUI_C_TEXT_3));
    if (sheet.error[0] != '\0')
        part_status(ui, sheet.error, DOT_DANGER);
    kui_row(ui, .key = kui_key("buttons"), .width = KUI_GROW, .gap = 8, .align_x = KUI_END,
            .align_y = KUI_CENTER) {
        if (sheet.working)
            kui_spinner(ui, .key = kui_key("busy"), .name = "Working");
        kui_button(ui, "Cancel", .key = kui_key("cancel"), .msg = PM(ID_CANCEL),
                   .flags = sheet.working ? KUI_DISABLED : 0);
        kui_button(ui, sheet.working ? "Working..." : "Uninstall", .key = kui_key("ok"),
                   .msg = PM(ID_OK), .variant = KUI_BUTTON_DANGER,
                   .flags = sheet.working ? KUI_DISABLED : 0);
    }
    kui_close(ui);
}

/* --------------------------------------------------------------- page -- */

/* A small tile for an app: a rounded square in a colour of its name,
 * with its initial (a painter; user: the row). */
static uint32_t title_hash(const char *title)
{
    uint32_t hash = 2166136261u;
    for (const char *p = title; *p != '\0'; p++)
        hash = (hash ^ (uint8_t)*p) * 16777619u;
    return hash;
}

static void paint_tile(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale)
{
    (void)theme;
    (void)scale;
    static const uint32_t colors[] = {
        0xFF2D7DD2, 0xFF8E5CD6, 0xFFD6714B, 0xFF3FA56B, 0xFFC94B8A, 0xFF4BA3B8, 0xFFB89A3B,
    };
    const char *title = user;
    int32_t size = r.w < r.h ? r.w : r.h;
    struct gfx_rect tile = gfx_rect_make(r.x + (r.w - size) / 2, r.y + (r.h - size) / 2, size,
                                         size);
    gfx_fill_round_rect(s, tile, size / 4,
                        colors[title_hash(title) % (sizeof colors / sizeof colors[0])]);
    char initial[2] = { title[0] >= 'a' && title[0] <= 'z' ? (char)(title[0] - 32) : title[0],
                        0 };
    gfx_draw_text_in(s, fonts.bold, tile, initial, GFX_ALIGN_CENTER, gfx_rgb(0xFF, 0xFF, 0xFF));
}

static struct kui_painter tile_painters[APPS_SHOWN];
static char filter[48];             /* the search box over the list      */

/* Does the row match the search box (its title or name, ignoring case)? */
static bool matches(const struct app_row *r)
{
    if (filter[0] == '\0')
        return true;
    const char *fields[] = { r->title, r->name };
    size_t n = strlen(filter);
    for (int f = 0; f < 2; f++)
        for (const char *p = fields[f]; *p != '\0'; p++) {
            size_t k = 0;
            while (k < n && p[k] != '\0' && (p[k] | 0x20) == (filter[k] | 0x20))
                k++;
            if (k == n)
                return true;
        }
    return false;
}

static void view(kui_ui *ui)
{
    char text[200];
    part_heading(ui, "Installed apps");
    if (list_status == -ENODEV) {
        part_card_open(ui, "none");
        part_action(ui, "No apps here",
                    "Apps go next to your files, and they are not kept on this stick.",
                    "Storage...", ID_STORAGE, 0, PART_NORMAL, true);
        part_close(ui);
        part_note(ui, "Settings > Storage > \"Keep files on this stick\" sets that up; then "
                      "apps can be installed.");
    } else if (list_status < 0) {
        part_card_open(ui, "error");
        part_value(ui, "The list of apps could not be read", error_name((int)list_status),
                   NULL);
        part_close(ui);
    } else if (row_count == 0) {
        part_card_open(ui, "none");
        part_value(ui, "No apps installed",
                   "To install one, open its .kapp file in Files and choose Install.", NULL);
        part_close(ui);
    } else {
        uint64_t total = 0;
        bool all_known = true;
        for (int i = 0; i < row_count; i++) {
            total += rows[i].size;
            all_known &= rows[i].size_known;
        }
        char size[24];
        size_words(total, size, sizeof size);
        snprintf(text, sizeof text, "%d app%s%s%s", row_count, row_count == 1 ? "" : "s",
                 all_known ? ", " : "", all_known ? size : "");
        kui_row(ui, .key = kui_key("tools"), .width = KUI_GROW, .gap = 10,
                .align_y = KUI_CENTER) {
            kui_field(ui, filter, .key = kui_key("filter"), .variant = KUI_FIELD_SEARCH,
                      .placeholder = "Search apps", .name = "Search apps",
                      .msg = PM(ID_FILTER), .max_length = sizeof filter - 1,
                      .width = KUI_FIXED(240));
            kui_box(ui, .width = KUI_GROW);
            kui_text(ui, text, .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
        part_card_open(ui, "apps");
        int shown = 0;
        for (int i = 0; i < row_count; i++) {
            const struct app_row *r = &rows[i];
            if (!matches(r))
                continue;
            if (shown++ > 0)
                part_line(ui);
            char sz[24] = "";
            if (r->size_known)
                size_words(r->size, sz, sizeof sz);
            snprintf(text, sizeof text, "%s%s%s, %s, %s%s", r->name, r->version[0] ? " " : "",
                     r->version, r->size_known ? sz : "adding up...", r->path,
                     r->running ? ", open now" : "");
            struct kui_painter *tp = &tile_painters[i];
            tp->paint = paint_tile;
            tp->user = rows[i].title;
            tp->version = title_hash(r->title) | 1;
            /* keyed by the app's name: a removed app takes only its row */
            kui_row(ui, KUI_KEY_N("app", title_hash(r->name)), .width = KUI_GROW, .gap = 12,
                    .min_height = 56, .align_y = KUI_CENTER,
                    .pad = { .left = 14, .right = 14, .top = 6, .bottom = 6 },
                    .name = r->title) {
                kui_custom(ui, .painter = tp, .width = KUI_FIXED(32), .height = KUI_FIXED(32),
                           .name = r->title);
                kui_column(ui, .width = KUI_GROW, .gap = 2) {
                    kui_text(ui, r->title, .flags = KUI_WRAP, .width = KUI_GROW);
                    kui_text(ui, text, .font = KUI_FONT(KUI_F_CAPTION),
                             .color = KUI_TOKEN(KUI_C_TEXT_3), .flags = KUI_WRAP,
                             .width = KUI_GROW);
                }
                kui_button(ui, "Uninstall...", .key = kui_key("ctl"),
                           .msg = PMC(ID_UNINSTALL, i),
                           .flags = !shell_busy() && !root_work_busy() ? 0 : KUI_DISABLED);
            }
        }
        if (shown == 0)
            part_value(ui, "No app matches", filter, NULL);
        part_close(ui);
    }
    part_card_open(ui, "startup");
    part_action(ui, "Startup apps", "Programs that start when you log in", "Open", ID_STARTUP,
                0, PART_NORMAL, true);
    part_close(ui);
    part_note(ui, "Uninstalling removes an app for everyone (the system asks for root's "
                  "password unless you are root). People's data of it, in ~/AppData, is kept "
                  "unless you choose to delete it. In the Terminal: 'apps' lists them, "
                  "'install FILE.kapp' adds one and 'uninstall NAME' removes one (as root, or "
                  "with sudo).");
    view_sheet(ui);
}

static void update(int id, int value, const struct kui_msg *m)
{
    switch (id) {
    case ID_UNINSTALL:
        if (value >= 0 && value < row_count && !shell_busy() && !root_work_busy())
            open_sheet(&rows[value]);
        break;
    case ID_STORAGE:
        app_show_page("storage");
        break;
    case ID_STARTUP:
        app_show_page("apps/startup");
        break;
    case ID_FILTER:
        part_text(m, filter, sizeof filter);
        break;
    case ID_DELETE_DATA:
        if (!sheet.working)
            sheet.delete_data = m->value != 0;
        break;
    case ID_CANCEL:
        close_sheet();
        break;
    case ID_OK:
        submit();
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------ without a window -- */

int apps_uninstall_cli(int argc, char **argv)
{
    const char *name = NULL;
    bool data = false;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--delete-data") == 0)
            data = true;
        else if (name == NULL && argv[i][0] != '-')
            name = argv[i];
        else
            name = NULL, argc = 0;
    }
    if (name == NULL) {
        printf("usage: settings --uninstall-app NAME [--delete-data]\n");
        return 2;
    }
    have_me = identity(&me) == 0;
    if (!is_root()) {
        /* No window to ask root's password in, and it is never taken
         * from a command line or a file. */
        printf("settings: only root removes apps here; Settings > Apps asks the system's "
               "root dialog\n");
        return 3;
    }
    memset(&job, 0, sizeof job);
    job.cli = true;
    snprintf(job.name, sizeof job.name, "%s", name);
    snprintf(job.title, sizeof job.title, "%s", name);
    job.delete_data = data;
    /* The title, as the page would say it. */
    reload();
    const struct app_row *r = find_row(name);
    if (r != NULL)
        snprintf(job.title, sizeof job.title, "%s", r->title);
    if (start_job() < 0) {
        printf("settings: %s\n", job.message);
        return 1;
    }
    while (shell_busy()) {
        shell_poll();
        if (shell_busy())
            sleep_ms(10);
    }
    printf("%s\n", job.message);
    switch (job.result) {
    case UNINSTALL_DONE:     return 0;
    case UNINSTALL_NO_APP:   return 7;
    case UNINSTALL_NO_PLACE: return 4;
    case UNINSTALL_NOT_ROOT: return 3;
    default:                 return 1;
    }
}

const struct page page_apps = {
    .name = "Apps",
    .key = "apps",
    .keywords = "Installed apps|Uninstall=Installed apps|Remove app=Installed apps|"
                "Delete app=Installed apps|Applications=Installed apps|"
                "Programs=Installed apps|kapp=Installed apps|Install=Installed apps|"
                "AppData=Installed apps|Search apps=Installed apps|Startup apps",
    .icon = ICON_APPS,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
    .work = work,    .person_only = true,
};
