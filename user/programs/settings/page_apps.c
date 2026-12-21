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
 * system's root dialog (TK5c, rootwork.c): the desktop shows it, it takes
 * root's password - this page never sees it - and the kernel runs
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
    ID_UNINSTALL = 1, ID_STORAGE,
    ID_DELETE_DATA = 10, ID_CANCEL, ID_OK,
};

#define APPS_SHOWN   64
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
    app_redraw();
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
    int deleted = 0;
    job.result = finished ? uninstall_verdict(text, length, job.name, &deleted)
                          : UNINSTALL_FAILED;
    job.over = true;
    if (job.result == UNINSTALL_DONE) {
        if (!job.delete_data)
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
        controls.focus_id = -1;
        app_toast(job.result != UNINSTALL_DONE, "%s", job.message);
    } else {
        snprintf(sheet.error, sizeof sheet.error, "%s", job.message);
        control_focus(ID_CANCEL, 0);
    }
    app_redraw();
}

/* Root's dialog answered (rootwork.c): 0 when `settings --uninstall-app`
 * ran as root and said it worked. Its own words were in the dialog. */
static void root_done(int status)
{
    sheet.working = false;
    reload();
    if (status == 0) {
        if (job.delete_data)
            app_toast(false, "%s was uninstalled, and everyone's data of it deleted.",
                      job.title);
        else
            app_toast(false, "%s was uninstalled. People's data of it is kept in ~/AppData/%s.",
                      job.title, job.name);
        sheet.open = false;
        controls.focus_id = -1;
    } else {
        snprintf(sheet.error, sizeof sheet.error, "%s", root_work_text(status));
        control_focus(ID_CANCEL, 0);
    }
    app_redraw();
}

/* Start `uninstall` for job.name as root; 0 or the error (job.message
 * says it). */
static int start_job(void)
{
    char command[96];
    if (!uninstall_command(job.name, job.delete_data, is_root(), command, sizeof command)) {
        snprintf(job.message, sizeof job.message, "\"%s\" is not an app's name.", job.name);
        return -EINVAL;
    }
    job.over = false;
    int err = shell_run(command, NULL, NULL, NULL, job_done);
    if (err < 0)
        snprintf(job.message, sizeof job.message, "A shell could not be started: %s.",
                 error_name(err));
    return err;
}

/* ------------------------------------------------------------- sheets -- */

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
    control_focus(ID_CANCEL, 0);
    app_redraw();
}

static void close_sheet(void)
{
    if (sheet.working)
        return;                         /* let the shell or the dialog finish */
    sheet.open = false;
    controls.focus_id = -1;
    app_redraw();
}

static bool sheet_open(void)
{
    return sheet.open;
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
    if (is_root()) {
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
    app_redraw();
}

static void draw_sheet(struct gfx_surface *s, struct gfx_rect panel)
{
    /* Drawn twice: once to measure the height (into an empty clip), then
     * for real in a box that fits (as Users' sheets). */
    for (int pass = 0; pass < 2; pass++) {
        static int32_t height = 300;
        int count_before = controls.count;
        struct gfx_rect saved = s->clip;
        struct gfx_rect box;
        if (pass == 0) {
            s->clip = gfx_rect_make(0, 0, 0, 0);
            box = gfx_rect_make(panel.x + (panel.w - 440) / 2, panel.y, 440, height);
            if (box.w > panel.w - 24)
                box.w = panel.w - 24;
        } else {
            box = draw_sheet_box(s, panel, 440, height, "Uninstall App");
        }
        int32_t x = box.x + 22, w = box.w - 44;
        int32_t y = box.y + 54;
        char text[320];
        const struct app_row *r = find_row(sheet.name);
        snprintf(text, sizeof text, "Uninstall %s%s%s? The app is removed for everyone on "
                 "this computer.", sheet.title, r != NULL && r->version[0] ? " " : "",
                 r != NULL ? r->version : "");
        y += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x, y, w, 80), text,
                                   GFX_ALIGN_LEFT, COLOR_TEXT) + 14;

        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x, y, w - 60, 24),
                         "Also delete everyone's data of it", GFX_ALIGN_LEFT, COLOR_TEXT);
        ui_switch(s, x + w, y + 12, ID_DELETE_DATA, sheet.delete_data, !sheet.working);
        y += 30;
        snprintf(text, sizeof text, sheet.delete_data
                 ? "Every account's ~/AppData/%s and everything in it is deleted too."
                 : "People's data of it, in ~/AppData/%s, is kept: installing it again "
                   "finds it there.", sheet.name);
        y = draw_note(s, x - 2, y, w + 4, text) + 12;

        if (sheet.running) {
            snprintf(text, sizeof text, "%s is open right now. It keeps running until it is "
                     "closed, but can't be started again, and files of its folder may be "
                     "gone for it.", sheet.title);
            int32_t h = gfx_text_wrapped_height(fonts.normal, text, w - 36) + 16;
            struct gfx_rect warn = gfx_rect_make(x, y, w, h);
            gfx_fill_round_rect(s, warn, 8, gfx_rgba(0xF0, 0xB4, 0x3C, 0x26));
            gfx_draw_round_rect(s, warn, 8, 1, gfx_rgba(0xF0, 0xB4, 0x3C, 0x80));
            gfx_fill_circle(s, (float)(x + 16), (float)(y + 17), 7.0f, COLOR_WARNING);
            gfx_draw_text_in(s, fonts.bold, gfx_rect_make(x + 9, y + 10, 14, 14), "!",
                             GFX_ALIGN_CENTER, gfx_rgb(0x30, 0x20, 0x00));
            gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x + 32, y + 8, w - 36, h),
                                  text, GFX_ALIGN_LEFT, COLOR_TEXT);
            y += h + 12;
        }

        if (!is_root())
            y = draw_note(s, x - 2, y, w + 4, "Only the administrator may remove apps: the "
                          "system asks for root's password in a window of its own.") + 12;

        if (sheet.error[0] != '\0') {
            y += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x, y, w, 60), sheet.error,
                                       GFX_ALIGN_LEFT, COLOR_DANGER) + 10;
        }
        const char *label = sheet.working ? "Working..." : "Uninstall";
        int32_t ok_w = button_width(label) + 8, cancel_w = button_width("Cancel") + 8;
        int32_t right = box.x + box.w - 22;
        ui_button(s, gfx_rect_make(right - ok_w, y, ok_w, 32), ID_OK, 0, label, BUTTON_DANGER,
                  !sheet.working);
        ui_button(s, gfx_rect_make(right - ok_w - 10 - cancel_w, y, cancel_w, 32), ID_CANCEL, 0,
                  "Cancel", BUTTON_NORMAL, !sheet.working);
        if (sheet.working) {
            draw_spinner(s, (float)(right - ok_w - 10 - cancel_w - 22), (float)y + 16.0f, 9.0f);
            app_animate();
        }
        y += 32 + 20;
        s->clip = saved;
        if (pass == 0) {
            height = y - box.y;
            controls.count = count_before;  /* the measuring pass adds none */
        }
    }
}

/* The sheet has no field: its buttons and the switch take keys in
 * main.c, as everywhere. */
static bool key(const struct input_event *e)
{
    (void)e;
    return false;
}

/* --------------------------------------------------------------- page -- */

/* A small tile for an app: a rounded square in a colour of its name,
 * with its initial. */
static void draw_app_tile(struct gfx_surface *s, int32_t x, int32_t y, int32_t size,
                          const char *title)
{
    static const uint32_t colors[] = {
        0xFF2D7DD2, 0xFF8E5CD6, 0xFFD6714B, 0xFF3FA56B, 0xFFC94B8A, 0xFF4BA3B8, 0xFFB89A3B,
    };
    uint32_t hash = 2166136261u;
    for (const char *p = title; *p != '\0'; p++)
        hash = (hash ^ (uint8_t)*p) * 16777619u;
    gfx_fill_round_rect(s, gfx_rect_make(x, y, size, size), size / 4,
                        colors[hash % (sizeof colors / sizeof colors[0])]);
    char initial[2] = { title[0] >= 'a' && title[0] <= 'z' ? (char)(title[0] - 32) : title[0],
                        0 };
    gfx_draw_text_in(s, fonts.bold, gfx_rect_make(x, y, size, size), initial, GFX_ALIGN_CENTER,
                     gfx_rgb(0xFF, 0xFF, 0xFF));
}

#define APP_ROW_H 56

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    char text[200];

    y = draw_heading(s, x, y, w, "Installed apps");
    if (list_status == -ENODEV) {
        struct gfx_rect card = gfx_rect_make(x, y, w, ROW_H + 8);
        draw_card(s, card);
        int32_t bw = button_width("Storage...");
        draw_row(s, gfx_rect_make(x, y + 4, w - bw - 24, ROW_H), "No apps here",
                 "Apps go next to your files, and they are not kept on this stick.", NULL);
        ui_button(s, gfx_rect_make(x + w - bw - 14, y + (card.h - 30) / 2, bw, 30), ID_STORAGE,
                  0, "Storage...", BUTTON_NORMAL, true);
        y += card.h + 12;
        y = draw_note(s, x, y, w, "Settings > Storage > \"Keep your files on this stick\" sets "
                      "that up; then apps can be installed.");
    } else if (list_status < 0) {
        struct gfx_rect card = gfx_rect_make(x, y, w, ROW_H);
        draw_card(s, card);
        snprintf(text, sizeof text, "%s", error_name((int)list_status));
        draw_row(s, card, "The list of apps could not be read", text, NULL);
        y += card.h + 12;
    } else if (row_count == 0) {
        struct gfx_rect card = gfx_rect_make(x, y, w, ROW_H + 8);
        draw_card(s, card);
        draw_row(s, gfx_rect_make(x, y + 4, w, ROW_H), "No apps installed",
                 "To install one, open its .kapp file in Files and choose Install.", NULL);
        y += card.h + 12;
    } else {
        struct gfx_rect card = gfx_rect_make(x, y, w, row_count * APP_ROW_H);
        draw_card(s, card);
        int32_t bw = button_width("Uninstall...");
        for (int i = 0; i < row_count; i++) {
            const struct app_row *r = &rows[i];
            int32_t ry = y + i * APP_ROW_H;
            if (i > 0)
                draw_separator(s, x + 60, ry, w - 74);
            draw_app_tile(s, x + 16, ry + (APP_ROW_H - 32) / 2, 32, r->title);
            char size[24] = "";
            if (r->size_known)
                format_size(r->size, size, sizeof size);
            snprintf(text, sizeof text, "%s%s%s \xC2\xB7 %s%s%s%s", r->name,
                     r->version[0] ? " " : "", r->version,
                     r->size_known ? size : "adding up...", " \xC2\xB7 ", r->path,
                     r->running ? " \xC2\xB7 open now" : "");
            draw_row(s, gfx_rect_make(x + 48, ry, w - 48 - bw - 24, APP_ROW_H), r->title, text,
                     NULL);
            ui_button(s, gfx_rect_make(x + w - bw - 14, ry + (APP_ROW_H - 30) / 2, bw, 30),
                      ID_UNINSTALL, i, "Uninstall...", BUTTON_NORMAL,
                      !shell_busy() && !root_work_busy());
        }
        y += card.h + 12;
        if (size_next < row_count)
            app_animate();              /* "adding up..." becomes a size  */
    }

    y = draw_note(s, x, y, w, "Uninstalling removes an app for everyone (the system asks for "
                  "root's password unless you are root). People's data of it, in ~/AppData, is kept "
                  "unless you choose to delete it.");
    y = draw_note(s, x, y + 6, w, "In the Terminal: 'apps' lists them, 'install FILE.kapp' "
                  "adds one and 'uninstall NAME' removes one (as root, or with sudo).");
    return y - area.y;
}

static void activate(int id, int value)
{
    switch (id) {
    case ID_UNINSTALL:
        if (value >= 0 && value < row_count && !shell_busy() && !root_work_busy())
            open_sheet(&rows[value]);
        break;
    case ID_STORAGE:
        app_show_page("storage");
        break;
    case ID_DELETE_DATA:
        if (!sheet.working)
            sheet.delete_data = !sheet.delete_data;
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
    app_redraw();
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
                "AppData=Installed apps",
    .icon = ICON_APPS,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .key_press = key,
    .tick = tick,
    .work = work,
    .sheet_open = sheet_open,
    .draw_sheet = draw_sheet,
    .close_sheet = close_sheet,
};
