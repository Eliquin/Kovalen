/*
 * taskmgr - the Task Manager: see what is running, how the machine's
 * resources are used and what is free, and end a program that misbehaves.
 *
 *   taskmgr              open it (a window on the desktop; the whole
 *                        screen from the console)
 *   taskmgr --selftest [--golden-out DIR]
 *                        check its arithmetic and its reference pictures
 *                        without a window (saved to DIR); exit code =
 *                        number of failed checks (the kernel tests run it)
 *   taskmgr --kernel-threads
 *                        the kernel's threads as the Processes page shows
 *                        them under its "Kernel" line, as text (K145)
 *   taskmgr --services   the Services page's list, as text
 *   taskmgr --service start|stop|restart NAME
 *                        what the page's buttons do, without a window
 *
 * PAGES (the rail on the left; Tab / Shift+Tab, Ctrl+1 ... 5)
 *   Processes     every program, with the columns you choose (right-click
 *                 a heading). Click a heading to sort (again: reverse).
 *                 Up/Down, PgUp/PgDn, Home/End select. Right-click a
 *                 program, or press the Menu key or Shift+F10, for its
 *                 menu: End process, End process tree, Open file location,
 *                 Properties, Copy. Del ends it after a confirmation.
 *                 Type (or Ctrl+F) to search by name, PID or file.
 *                 In groups: yours, "Kovalen processes" (process 1, the
 *                 services, the system's accounts, the kernel), others'.
 *   Performance   CPU (overall or per processor), memory (with what it
 *                 is used for), each disk, each network adapter, sound.
 *   Services      initk's services: state, process, account, restarts,
 *                 why one failed; Start, Stop, Restart (initk's rules:
 *                 root only, never a protected one) - services.c.
 *   Startup apps  the programs started in your account after you log in:
 *                 enable, disable, add, remove - startup_page.c.
 *   Settings      update speed, graph mode, columns; how long a sample
 *                 and a redraw take.
 * F5 updates now (also when paused). Ctrl+Q or Alt+F4 quits; from the
 * console also Esc, or the X at the top.
 *
 * THE EVENT LOOP NEVER BLOCKS
 * Everything is measured at the update speed (sample.c; once a second by
 * default). The loop waits for input with wm_wait_event's TIMEOUT set to
 * "until the next sample", so it wakes for a key or a click at once and
 * for the sample on time - one thread, no busy waiting, nothing that can
 * make the window freeze. While the window is minimized nothing is drawn,
 * but sampling goes on, so the graphs have no gap when it comes back.
 * Paused, it waits for events only.
 *
 * DRAWING ONLY WHAT CHANGED
 * The window has three parts - the top bar, the navigation rail and the
 * page panel - and every change marks the part(s) it affects "dirty"
 * (app_invalidate). One flush per loop turn redraws and presents only
 * those: a sample redraws the page panel, hovering a rail item the rail.
 * A menu or a dialog lies over everything, so while one is open any
 * change redraws all of it. How long each redraw takes is measured
 * (Settings page, Diagnostics).
 *
 * ENDING A PROGRAM
 * SYS_PROCESS_END (the rules are in the kernel: src/proc/process.h,
 * process_end - e.g. only the program in front may end others, and the
 * session's login program can't be ended). Between the list and the click
 * the program may have ended by itself: the kernel then says -ESRCH and
 * we say "already ended" - never an error dialog for something that is
 * simply done. Ending the Task Manager itself just closes it, as in
 * Windows. A tree is ended children first (model.c, process_tree).
 *
 * WHAT IS LEFT OUT, AND WHY
 * "Switch to" a program's window and "End task" as a polite request to
 * close: the window manager's protocol has no way to ask another
 * program's window to come forward or to close (src/abi/wm.h), so End
 * task is the same as End process here. Priorities and suspending: the
 * scheduler has neither. Disk and network use per program: the kernel
 * doesn't count them per program.
 */
#include "taskmgr.h"
#include "golden.h"

struct app app;

#define TOP_HEIGHT     48
#define NAV_WIDE       200
#define NAV_NARROW     52
#define NAV_ITEM_H     36
#define MESSAGE_MS     5000
#define SOON_MS        150          /* re-measure this soon after an End */

static const char *const page_names[PAGE_COUNT] = {
    "Processes", "Performance", "Services", "Startup apps", "Settings",
};

/* ------------------------------------------------------------- layout -- */

static struct gfx_rect empty_rect(void)
{
    return gfx_rect_make(0, 0, 0, 0);
}

static bool message_active(void)
{
    return app.message[0] != '\0';
}

void layout_compute(const struct gfx_surface *s, struct layout *l)
{
    int32_t w = s->width, h = s->height;
    l->all = gfx_rect_make(0, 0, w, h);
    l->top = gfx_rect_make(0, 0, w, TOP_HEIGHT);
    l->close = wm_standalone() ? gfx_rect_make(w - 46, 0, 46, 40) : empty_rect();

    /* The rail: icons with labels when there is room and the user wants
     * them, icons only otherwise (as Windows collapses it). */
    l->nav_labels = app.nav_expanded && w >= 760;
    int32_t nav_w = l->nav_labels ? NAV_WIDE : NAV_NARROW;
    l->nav = gfx_rect_make(0, TOP_HEIGHT, nav_w, h - TOP_HEIGHT > 0 ? h - TOP_HEIGHT : 0);
    l->nav_menu = gfx_rect_make(6, TOP_HEIGHT + 2, l->nav_labels ? 40 : nav_w - 12, NAV_ITEM_H);
    for (int i = 0; i < PAGE_COUNT; i++)
        l->nav_items[i] = gfx_rect_make(6, TOP_HEIGHT + 46 + i * (NAV_ITEM_H + 4), nav_w - 12,
                                        NAV_ITEM_H);
    /* Settings sits at the bottom of the rail, as in Windows. */
    if (l->nav.h > 46 + PAGE_COUNT * (NAV_ITEM_H + 4) + NAV_ITEM_H)
        l->nav_items[PAGE_SETTINGS].y = h - NAV_ITEM_H - 10;

    /* The search box, centred in the top bar but clear of the title (when
     * standalone) and the close button. */
    int32_t search_w = w * 2 / 5;
    if (search_w > 420) search_w = 420;
    if (search_w < 160) search_w = 160;
    int32_t left = wm_standalone() ? 180 : nav_w + 8;
    int32_t right = (l->close.w > 0 ? l->close.x : w) - 12;
    int32_t x = (w - search_w) / 2;
    if (x < left)
        x = left;
    if (x + search_w > right)
        search_w = right - x;
    l->search = search_w >= 80 ? gfx_rect_make(x, 8, search_w, 32) : empty_rect();

    /* The page panel and what is in it. */
    l->content = gfx_rect_make(nav_w, TOP_HEIGHT, w - nav_w > 0 ? w - nav_w : 0, l->nav.h);
    l->header = gfx_rect_make(l->content.x + 24, l->content.y + 10, l->content.w - 40, 40);
    l->end_button = app.page == PAGE_PROCESSES
                  ? gfx_rect_make(l->header.x + l->header.w - 118, l->header.y + 4, 118, 32)
                  : empty_rect();
    /* "Updates paused" etc.: left of the button, if there is room. */
    int32_t label_right = l->end_button.w > 0 ? l->end_button.x - 12
                                              : l->header.x + l->header.w;
    l->speed_label = gfx_rect_make(label_right - 220, l->header.y, 220, l->header.h);
    if (l->speed_label.x < l->header.x + 200)
        l->speed_label = empty_rect();
    int32_t y = l->header.y + l->header.h + 4;
    if (message_active()) {
        l->message = gfx_rect_make(l->content.x + 16, y, l->content.w - 32, 36);
        y += 42;
    } else {
        l->message = empty_rect();
    }
    int32_t body_h = l->content.y + l->content.h - y - 4;
    l->body = gfx_rect_make(l->content.x + 8, y, l->content.w - 16 > 0 ? l->content.w - 16 : 0,
                            body_h > 0 ? body_h : 0);
}

/* -------------------------------------------------------------- state -- */

static unsigned dirty = DIRTY_ALL;
static bool resample_soon;          /* measure again shortly (after an End) */
static bool resample_now;           /* F5 */

void app_invalidate(unsigned what)
{
    dirty |= what;
}

void app_message(bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(app.message, sizeof app.message, format, args);
    va_end(args);
    app.message_error = error;
    app.message_until = uptime_ms() + MESSAGE_MS;
    app_invalidate(DIRTY_CONTENT);
}

void app_set_page(enum page page)
{
    if (page >= PAGE_COUNT || page == app.page)
        return;
    app.page = page;
    services_set_active(page == PAGE_SERVICES);
    if (page == PAGE_STARTUP)
        startup_page_load();
    app.hover_service = app.hover_service_button = -1;
    app.hover_startup = app.hover_startup_button = -1;
    app.hover_row = -1;
    app.hover_column = -1;
    app.hover_perf = -1;
    app.hover_toggle = -1;
    app.hover_setting = -1;
    app.graph.active = false;
    app.dragging_thumb = false;
    app_invalidate(DIRTY_NAV | DIRTY_CONTENT);
}

void app_set_speed(enum speed speed)
{
    if (speed >= SPEED_COUNT || speed == app.speed)
        return;
    app.speed = speed;
    static const char *const words[SPEED_COUNT] = {
        "twice a second", "every second", "every 4 seconds", "",
    };
    if (speed == SPEED_PAUSED)
        app_message(false, "Updates are paused. F5 updates once.");
    else
        app_message(false, "Updating %s.", words[speed]);
    resample_now = speed != SPEED_PAUSED;   /* the new rhythm starts now */
}

void app_toggle_column(enum column c)
{
    if (c == COLUMN_NAME || c >= COLUMN_COUNT)
        return;                         /* Name always shows */
    app.columns ^= COLUMN_BIT(c);
    app.columns |= COLUMN_BIT(COLUMN_NAME);
    app_invalidate(DIRTY_CONTENT);
}

void app_reset_columns(void)
{
    app.columns = columns_default();
    app_invalidate(DIRTY_CONTENT);
}

void app_sample_soon(void)
{
    resample_soon = true;
}

/* ------------------------------------------------------------- actions -- */

/* Programs we started (Files, for Open file location): their exit codes
 * are collected so they don't stay in the table as "ended" forever. */
#define CHILDREN_MAX 8
static int64_t children[CHILDREN_MAX];
static size_t child_count;

static void reap_children(void)
{
    for (size_t i = 0; i < child_count;) {
        int code = 0;
        if (wait_child_no_hang(children[i], &code) == -EAGAIN) {
            i++;                        /* still running */
            continue;
        }
        children[i] = children[--child_count];   /* done (or not ours) */
    }
}

/*
 * The selected program's window, from the desktop's window list (K121):
 * the first one that is the program's own (not one of the desktop's
 * dialogs), or 0. The list only holds windows we may act on (protocol.h:
 * the same user, or root). Asked at most every half second - the menu
 * and the toolbar ask often - and at once after an action.
 */
static struct wm_window_entry window_list[32];
static long window_count;
static uint64_t window_list_at;

static void windows_forget(void)
{
    window_list_at = 0;
}

static uint32_t window_of(int64_t pid)
{
    if (app.scene || wm_standalone())
        return 0;
    uint64_t now = uptime_ms();
    if (window_list_at == 0 || now - window_list_at >= 500) {
        window_count = wm_list_windows(window_list, sizeof window_list / sizeof window_list[0]);
        window_list_at = now;
    }
    for (long i = 0; i < window_count; i++)
        if (window_list[i].pid == pid && !(window_list[i].state & WM_STATE_DESKTOP))
            return window_list[i].id;
    return 0;
}

void app_action_context(struct action_context *c)
{
    memset(c, 0, sizeof *c);
    const struct proc_row *row = processes_selected();
    if (row == NULL)
        return;
    const struct monitor *m = &app.monitor;
    c->has_row = true;
    c->finished = row->finished;
    c->is_self = row->pid == app.self_pid;
    if (!row->finished)
        c->window = window_of(row->pid);
    for (size_t i = 0; i < m->row_count; i++)
        if (m->rows[i].parent_pid == row->pid && !m->rows[i].finished)
            c->running_children++;
    c->suspended = (row->flags & PROCESS_ENTRY_SUSPENDED) != 0;
    c->priority = (uint8_t)PROCESS_ENTRY_PRIORITY(row->flags);
    c->we_are_root = app.our_uid_known && app.our_uid == 0;
    c->not_ours = !c->we_are_root && (!app.our_uid_known || row->uid != app.our_uid);
    /* Is it the Task Manager or one of its ancestors? Walk up from us. */
    int64_t pid = app.self_pid;
    for (size_t depth = 0; pid > 0 && depth < m->row_count; depth++) {
        if (pid == row->pid && !c->is_self)
            c->is_ancestor = true;
        int64_t parent = 0;
        for (size_t i = 0; i < m->row_count; i++)
            if (m->rows[i].pid == pid)
                parent = m->rows[i].parent_pid;
        pid = parent;
    }
    c->has_path = row->extra != NULL && row->extra->path[0] != '\0';
    c->has_command_line = row->extra != NULL && row->extra->command_line[0] != '\0';
    c->can_launch = !wm_standalone();
}

static void copy_text(const char *what, const char *text)
{
    int err = clipboard_put_text(text, strlen(text));
    if (err < 0)
        app_message(true, "Could not copy the %s: %s.", what, error_name(-err));
    else
        app_message(false, "Copied the %s: %s", what, text);
}

/* Open Files on the folder the program's file is in. */
static void open_location(const struct proc_row *row)
{
    char folder[PROCESS_DETAIL_TEXT_MAX];
    strlcpy(folder, row->extra->path, sizeof folder);
    char *slash = strrchr(folder, '/');
    if (slash == NULL) {
        app_message(true, "%s's file (%s) is not in a folder.", row->name, folder);
        return;
    }
    if (slash == folder)
        slash[1] = '\0';                /* "/taskmgr" -> "/" */
    else
        *slash = '\0';
    reap_children();
    if (child_count == CHILDREN_MAX) {
        app_message(true, "Too many windows opened from here are still open.");
        return;
    }
    const char *argv[2] = { "files", folder };
    int64_t pid = spawn("files", argv, 2);
    if (pid < 0) {
        app_message(true, "Files could not be started: %s.", error_name((int)-pid));
        return;
    }
    children[child_count++] = pid;
    app_message(false, "Opened %s in Files.", folder);
}

void app_do_action(enum proc_action action)
{
    struct action_context c;
    app_action_context(&c);
    char why[96];
    if (!action_allowed(action, &c, why, sizeof why)) {
        app_message(false, "%s.", why);
        return;
    }
    const struct proc_row *row = processes_selected();
    if (row == NULL)
        return;
    char text[PROCESS_DETAIL_TEXT_MAX];
    switch (action) {
    case ACT_SWITCH_TO:
    case ACT_CLOSE_WINDOW: {
        bool close = action == ACT_CLOSE_WINDOW;
        int err = wm_window_control(c.window, close ? WM_ACTION_CLOSE : WM_ACTION_ACTIVATE);
        windows_forget();
        if (err < 0)
            app_message(true, "%s (PID %ld): %s failed: %s.", row->name, (long)row->pid,
                        close ? "closing its window" : "switching to it", error_name(-err));
        else if (close)
            app_message(false, "Asked %s (PID %ld) to close its window. It may ask to save "
                               "first; if it doesn't respond, use End process.",
                        row->name, (long)row->pid);
        resample_soon = true;
        break;
    }
    case ACT_END_TASK:      dialog_confirm_end(row->pid, false); break;
    case ACT_END_TREE:      dialog_confirm_end(row->pid, true); break;
    case ACT_OPEN_LOCATION: open_location(row); break;
    case ACT_PROPERTIES:    dialog_properties(row->pid); break;
    case ACT_COPY_PID:
        snprintf(text, sizeof text, "%ld", (long)row->pid);
        copy_text("PID", text);
        break;
    case ACT_COPY_NAME:     copy_text("name", row->name); break;
    case ACT_COPY_PATH:     copy_text("file's path", row->extra->path); break;
    case ACT_COPY_COMMAND:  copy_text("command line", row->extra->command_line); break;
    case ACT_COPY_DETAILS: {
        static char details[2048];
        size_t n = process_summary_text(row->pid, details, sizeof details);
        int err = n > 0 ? clipboard_put_text(details, n) : -ESRCH;
        if (err < 0)
            app_message(true, "Could not copy the details: %s.", error_name(-err));
        else
            app_message(false, "Copied the details of %s (PID %ld).", row->name,
                        (long)row->pid);
        break;
    }
    case ACT_SUSPEND:
    case ACT_RESUME: {
        bool suspend = action == ACT_SUSPEND;
        int err = suspend ? process_suspend(row->pid) : process_resume(row->pid);
        if (err < 0)
            app_message(true, "%s (PID %ld) could not be %s: %s.", row->name, (long)row->pid,
                        suspend ? "suspended" : "resumed", error_name(-err));
        else
            app_message(false, suspend ? "%s (PID %ld) is suspended: it uses no processor "
                                         "time until you resume it."
                                       : "%s (PID %ld) runs again.",
                        row->name, (long)row->pid);
        resample_soon = true;
        break;
    }
    case ACT_PRIORITY_IDLE:
    case ACT_PRIORITY_LOW:
    case ACT_PRIORITY_NORMAL:
    case ACT_PRIORITY_HIGH: {
        unsigned priority = (unsigned)(action - ACT_PRIORITY_IDLE);
        int err = sched_set_priority(row->pid, priority);
        if (err < 0)
            app_message(true, "The priority of %s could not be changed: %s.", row->name,
                        error_name(-err));
        else
            app_message(false, "%s (PID %ld) now runs at %s priority.", row->name,
                        (long)row->pid, priority_name(priority));
        resample_soon = true;
        break;
    }
    case ACT_COUNT:
        break;
    }
}

void app_end_programs(const int64_t *pids, size_t count, const char *name)
{
    /* Children first (the order process_tree gave); ourselves last. */
    size_t ended = 0, gone = 0;
    int first_error = 0;
    int64_t failed_pid = 0;
    bool desktop = false, self = false;
    for (size_t i = 0; i < count; i++) {
        if (pids[i] == app.self_pid) {
            self = true;
            continue;
        }
        for (size_t k = 0; k < app.monitor.row_count; k++)
            if (app.monitor.rows[k].pid == pids[i] &&
                strcmp(app.monitor.rows[k].name, "desktop") == 0)
                desktop = true;
        int r = process_end(pids[i]);
        if (r == 0) {
            ended++;
        } else if (r == -ESRCH) {
            gone++;
        } else if (first_error == 0) {
            first_error = r;
            failed_pid = pids[i];
        }
    }
    int64_t pid = pids[count - 1];
    if (first_error == -EPERM)
        app_message(true, "%s can't be ended from here: only the program you are using "
                    "(not one in the background) may end others, and the session's "
                    "own programs can't be ended.", name);
    else if (first_error == -EAGAIN)
        app_message(true, "PID %ld is still starting. Try again in a moment.", (long)failed_pid);
    else if (first_error != 0)
        app_message(true, "PID %ld could not be ended: %s.", (long)failed_pid,
                    error_name(-first_error));
    else if (count > 1)
        app_message(false, "%s and what it started were ended (%zu program%s%s).", name,
                    ended, ended == 1 ? "" : "s", gone > 0 ? ", some had already ended" : "");
    else if (gone > 0)
        app_message(false, "%s (PID %ld) has already ended.", name, (long)pid);
    else if (desktop)
        app_message(false, "The desktop (PID %ld) was ended; it will start again.", (long)pid);
    else if (!self)
        app_message(false, "%s (PID %ld) was ended.", name, (long)pid);
    if (self && first_error == 0)
        app.quit = true;                /* ending ourselves: just close */
    resample_soon = true;
}

/* --------------------------------------------------------------- menus -- */

/* Menu actions: the process actions as they are, then these. */
#define MENU_COLUMN       100       /* + column: show/hide it             */
#define MENU_RESET        199
#define MENU_OVERALL      200
#define MENU_PER_CORE     201
#define MENU_SPEED        210       /* + speed                            */
#define MENU_REFRESH      220
#define MENU_GROUPED      230

static void menu_chosen_action(int action)
{
    if (action >= 0 && action < ACT_COUNT) {
        app_do_action((enum proc_action)action);
    } else if (action >= MENU_COLUMN && action < MENU_COLUMN + COLUMN_COUNT) {
        app_toggle_column((enum column)(action - MENU_COLUMN));
    } else if (action == MENU_RESET) {
        app_reset_columns();
    } else if (action == MENU_OVERALL || action == MENU_PER_CORE) {
        app.cpu_per_core = action == MENU_PER_CORE;
        app_invalidate(DIRTY_CONTENT);
    } else if (action >= MENU_SPEED && action < MENU_SPEED + SPEED_COUNT) {
        app_set_speed((enum speed)(action - MENU_SPEED));
    } else if (action == MENU_REFRESH) {
        resample_now = true;
    } else if (action == MENU_GROUPED) {
        app.grouped = !app.grouped;
        processes_refresh_view();
        app_invalidate(DIRTY_CONTENT);
    }
}

/* An item for a process action, enabled or greyed out with the reason. */
static struct menu_item action_item(enum proc_action a, const char *label,
                                    const char *shortcut, const struct action_context *c)
{
    struct menu_item it = { .label = label, .shortcut = shortcut, .action = (int)a };
    it.enabled = action_allowed(a, c, it.why, sizeof it.why);
    return it;
}

void open_process_menu(int32_t x, int32_t y)
{
    struct action_context c;
    app_action_context(&c);
    if (!c.has_row)
        return;
    static struct menu_item copy[5];
    copy[0] = action_item(ACT_COPY_PID, "PID", NULL, &c);
    copy[1] = action_item(ACT_COPY_NAME, "Name", NULL, &c);
    copy[2] = action_item(ACT_COPY_PATH, "File path", NULL, &c);
    copy[3] = action_item(ACT_COPY_COMMAND, "Command line", NULL, &c);
    copy[4] = action_item(ACT_COPY_DETAILS, "All details", "Ctrl+C", &c);
    static const char *const priority_labels[4] = { "Idle", "Low", "Normal", "High" };
    static struct menu_item priorities[4];
    for (int p = 0; p < 4; p++) {
        priorities[p] = action_item((enum proc_action)(ACT_PRIORITY_IDLE + p),
                                    priority_labels[p], NULL, &c);
        priorities[p].checked = !c.finished && c.priority == p;
    }
    struct menu_item items[15];
    int n = 0;
    items[n++] = action_item(ACT_SWITCH_TO, "Switch to", NULL, &c);
    items[n++] = action_item(ACT_CLOSE_WINDOW, "Close window", NULL, &c);
    items[n++] = (struct menu_item){ .label = NULL };
    items[n] = action_item(ACT_END_TASK, c.is_self ? "Close Task Manager" : "End process",
                           "Del", &c);
    items[n++].danger = !c.is_self;
    items[n] = action_item(ACT_END_TREE, "End process tree", "Shift+Del", &c);
    items[n++].danger = true;
    items[n++] = (struct menu_item){ .label = NULL };
    items[n++] = c.suspended ? action_item(ACT_RESUME, "Resume", NULL, &c)
                             : action_item(ACT_SUSPEND, "Suspend", NULL, &c);
    items[n] = (struct menu_item){ .label = "Set priority", .enabled = !c.finished,
                                   .submenu = priorities, .submenu_count = 4 };
    if (c.finished)
        strlcpy(items[n].why, "It has already ended", sizeof items[n].why);
    n++;
    items[n++] = (struct menu_item){ .label = NULL };
    items[n++] = action_item(ACT_OPEN_LOCATION, "Open file location", NULL, &c);
    items[n] = action_item(ACT_PROPERTIES, "Properties", "Alt+Enter", &c);
    items[n++].bold = true;
    items[n++] = (struct menu_item){ .label = NULL };
    items[n++] = (struct menu_item){ .label = "Copy", .enabled = true, .submenu = copy,
                                     .submenu_count = 5 };
    menu_show(x, y, items, n, menu_chosen_action);
}

void open_column_menu(int32_t x, int32_t y)
{
    struct menu_item items[COLUMN_COUNT + 4];
    int n = 0;
    for (int c = 0; c < COLUMN_COUNT; c++) {
        items[n] = (struct menu_item){ .label = column_info[c].label,
                                       .action = MENU_COLUMN + c,
                                       .enabled = c != COLUMN_NAME,
                                       .checked = (app.columns & COLUMN_BIT(c)) != 0 ||
                                                  c == COLUMN_NAME };
        if (c == COLUMN_NAME)
            strlcpy(items[n].why, "The name is always shown", sizeof items[n].why);
        n++;
    }
    items[n++] = (struct menu_item){ .label = NULL };
    items[n++] = (struct menu_item){ .label = "Group by type", .action = MENU_GROUPED,
                                     .enabled = true, .checked = app.grouped };
    items[n++] = (struct menu_item){ .label = "Reset columns", .action = MENU_RESET,
                                     .enabled = app.columns != columns_default() };
    if (!items[n - 1].enabled)
        strlcpy(items[n - 1].why, "These are the usual columns", sizeof items[n - 1].why);
    menu_show(x, y, items, n, menu_chosen_action);
}

void open_graph_menu(int32_t x, int32_t y)
{
    static const char *const speed_names[SPEED_COUNT] = {
        "Fast (0.5 s)", "Normal (1 s)", "Slow (4 s)", "Paused",
    };
    static struct menu_item speeds[SPEED_COUNT];
    for (int s = 0; s < SPEED_COUNT; s++)
        speeds[s] = (struct menu_item){ .label = speed_names[s], .action = MENU_SPEED + s,
                                        .enabled = true, .checked = app.speed == (enum speed)s };
    struct menu_item items[6];
    int n = 0;
    bool cpu = app.perf_selected < app.perf_count &&
               app.perf_items[app.perf_selected].kind == PERF_CPU;
    if (cpu) {
        bool many = app.monitor.cpu_count > 1;
        items[n++] = (struct menu_item){ .label = "Overall utilization", .action = MENU_OVERALL,
                                         .enabled = true, .checked = !app.cpu_per_core };
        items[n] = (struct menu_item){ .label = "Logical processors", .action = MENU_PER_CORE,
                                       .enabled = many, .checked = app.cpu_per_core };
        if (!many)
            strlcpy(items[n].why, "This machine has one processor", sizeof items[n].why);
        n++;
        items[n++] = (struct menu_item){ .label = NULL };
    }
    items[n++] = (struct menu_item){ .label = "Update speed", .enabled = true,
                                     .submenu = speeds, .submenu_count = SPEED_COUNT };
    items[n++] = (struct menu_item){ .label = "Update now", .shortcut = "F5",
                                     .action = MENU_REFRESH, .enabled = true };
    menu_show(x, y, items, n, menu_chosen_action);
}

/* The Menu key / Shift+F10: the page's menu, where the keyboard is. */
static void open_keyboard_menu(void)
{
    struct gfx_surface *s = wm_window_surface(app.window);
    if (s == NULL)
        return;
    struct layout l;
    layout_compute(s, &l);
    int32_t x, y;
    if (app.page == PAGE_PROCESSES) {
        processes_menu_anchor(&l, &x, &y);
        if (processes_selected() != NULL)
            open_process_menu(x, y);
        else
            open_column_menu(x, y);
    } else if (app.page == PAGE_PERFORMANCE) {
        open_graph_menu(l.body.x + l.body.w / 2, l.body.y + l.body.h / 3);
    }
}

/* -------------------------------------------------------------- drawing -- */

static void draw_top(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, l->top, COLOR_BACKGROUND);
    if (wm_standalone()) {
        /* Without the desktop there is no title bar: draw our own title
         * and close button. */
        icon_app(s, 16, 15, 18, true);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(44, 0, 130, 46), "Task Manager",
                         GFX_ALIGN_LEFT, COLOR_TEXT);
        if (app.hover_close)
            gfx_fill_rect(s, l->close, COLOR_DANGER);
        icon_close(s, l->close.x + 15, l->close.y + 12, 16,
                   app.hover_close ? gfx_rgb(0xFF, 0xFF, 0xFF) : COLOR_TEXT);
    }
    if (l->search.w > 0) {
        struct gfx_rect r = l->search;
        bool focused = app.search_focused;
        /* The shared look's text field, with a magnifier. */
        gfx_fill_round_rect(s, r, LOOK_RADIUS, LOOK_FIELD);
        if (focused)
            gfx_draw_round_rect(s, r, LOOK_RADIUS, 2, COLOR_ACCENT);
        else
            gfx_draw_round_rect(s, r, LOOK_RADIUS, 1, app.hover_search
                                                          ? gfx_rgba(0xA0, 0xA0, 0xA0, 0x80)
                                                          : LOOK_FIELD_BORDER);
        icon_search(s, r.x + 12, r.y + (r.h - 16) / 2, 16, LOOK_TEXT_3);
        struct gfx_rect text = gfx_rect_make(r.x + 38, r.y, r.w - 46, r.h);
        if (app.filter[0] != '\0')
            gfx_draw_text_in(s, fonts.normal, text, app.filter, GFX_ALIGN_LEFT, COLOR_TEXT);
        else
            gfx_draw_text_in(s, fonts.normal, text, "Type a name, PID or file to search",
                             GFX_ALIGN_LEFT, LOOK_TEXT_3);
        if (focused) {                  /* the text cursor */
            int32_t cx = text.x + (app.filter[0] ? gfx_text_width(fonts.normal, app.filter) : 0);
            if (cx < text.x + text.w)
                gfx_draw_vline(s, cx + 1, r.y + 8, r.h - 16, COLOR_TEXT);
        }
    }
}

static void draw_nav(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, l->nav, COLOR_BACKGROUND);
    /* A darker edge between the rail and the page, as in Settings. */
    gfx_draw_vline(s, l->nav.x + l->nav.w - 1, l->nav.y, l->nav.h, gfx_rgba(0, 0, 0, 0x60));
    look_hover(s, l->nav_menu, LOOK_RADIUS, app.hover_nav == 0 ? LOOK_HOT : 0);
    icon_menu(s, l->nav_menu.x + 12, l->nav_menu.y + 10, 16, COLOR_TEXT);
    /* The pages are the rail's tabs: the one shown in the accent colour,
     * a pill under the pointer (look_nav_item). */
    for (int i = 0; i < PAGE_COUNT; i++) {
        struct gfx_rect r = l->nav_items[i];
        bool selected = app.page == (enum page)i;
        look_nav_item(s, r, selected ? LOOK_ON : app.hover_nav == 1 + i ? LOOK_HOT : 0);
        if (i == PAGE_PROCESSES)
            icon_processes(s, r.x + 12, r.y + 10, 16, COLOR_TEXT);
        else if (i == PAGE_PERFORMANCE)
            icon_performance(s, r.x + 12, r.y + 10, 16, COLOR_TEXT);
        else if (i == PAGE_SERVICES)
            icon_services(s, r.x + 12, r.y + 10, 16, COLOR_TEXT);
        else if (i == PAGE_STARTUP)
            icon_startup(s, r.x + 12, r.y + 10, 16, COLOR_TEXT);
        else
            icon_settings(s, r.x + 12, r.y + 10, 16, COLOR_TEXT);
        if (l->nav_labels)
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 44, r.y, r.w - 48, r.h),
                             page_names[i], GFX_ALIGN_LEFT, COLOR_TEXT);
    }
}

static void draw_message(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect r = l->message;
    gfx_fill_round_rect(s, r, LOOK_CARD_RADIUS, app.message_error
                                                    ? gfx_rgba(0xE5, 0x4B, 0x4B, 0x30)
                                                    : gfx_rgba(0x2D, 0x7D, 0xD2, 0x30));
    gfx_draw_round_rect(s, r, LOOK_CARD_RADIUS, 1, app.message_error
                                                       ? gfx_rgba(0xE5, 0x4B, 0x4B, 0x80)
                                                       : gfx_rgba(0x2D, 0x7D, 0xD2, 0x80));
    icon_info(s, r.x + 12, r.y + 10, 16, app.message_error);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 40, r.y, r.w - 50, r.h), app.message,
                     GFX_ALIGN_LEFT, COLOR_TEXT);
}

static void draw_content(struct gfx_surface *s, const struct layout *l)
{
    /* What shows through the panel's rounded corner is the background. */
    gfx_fill_rect(s, gfx_rect_make(l->content.x, l->content.y, 10, 10), COLOR_BACKGROUND);
    fill_top_left_rounded(s, l->content, 8, COLOR_PANEL, gfx_rgba(0, 0, 0, 0x60));
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, gfx_rect_inset(l->content, -1));

    gfx_draw_text_in(s, fonts.title, gfx_rect_make(l->header.x, l->header.y, 200, l->header.h),
                     page_names[app.page], GFX_ALIGN_LEFT, COLOR_TEXT);
    if (l->speed_label.w > 0 && (app.page == PAGE_PROCESSES || app.page == PAGE_PERFORMANCE)) {
        const char *text = app.speed == SPEED_PAUSED ? "Updates paused \xC2\xB7 F5 updates"
                         : app.speed == SPEED_FAST ? "Updating twice a second"
                         : app.speed == SPEED_SLOW ? "Updating every 4 seconds" : "";
        gfx_draw_text_in(s, fonts.normal, l->speed_label, text, GFX_ALIGN_RIGHT,
                         app.speed == SPEED_PAUSED ? LOOK_WARNING : COLOR_TEXT_3);
    }
    if (l->end_button.w > 0) {
        /* Enabled for a selected program that still runs. */
        struct action_context c;
        app_action_context(&c);
        bool enabled = action_allowed(ACT_END_TASK, &c, NULL, 0);
        struct gfx_rect b = l->end_button;
        uint32_t color = look_button(s, b, NULL, LOOK_BUTTON_NORMAL,
                                     (app.hover_end ? LOOK_HOT : 0) | (enabled ? 0 : LOOK_OFF));
        icon_end_task(s, b.x + 14, b.y + 8, 16, color);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(b.x + 40, b.y, b.w - 44, b.h),
                         "End task", GFX_ALIGN_LEFT, color);
    }
    if (message_active())
        draw_message(s, l);
    switch (app.page) {
    case PAGE_PROCESSES:   processes_draw(s, l); break;
    case PAGE_PERFORMANCE: performance_draw(s, l); break;
    case PAGE_SERVICES:    services_draw(s, l); break;
    case PAGE_STARTUP:     startup_draw(s, l); break;
    case PAGE_SETTINGS:    settings_draw(s, l); break;
    case PAGE_COUNT:       break;
    }
    s->clip = saved;
}

/* Redraw and present whatever is dirty. */
static void flush(void)
{
    if (dirty == 0 || !app.visible || app.window == NULL)
        return;
    struct gfx_surface *s = wm_window_surface(app.window);
    if (s == NULL)
        return;
    uint64_t start = monitor_micros();
    struct layout l;
    layout_compute(s, &l);
    if (dialog_is_open() || menu_is_open())
        dirty = DIRTY_ALL;              /* they lie over every part */
    gfx_reset_clip(s);
    struct gfx_rect rects[3];
    size_t count = 0;
    if (dirty & DIRTY_TOP) {
        draw_top(s, &l);
        rects[count++] = l.top;
    }
    if (dirty & DIRTY_NAV) {
        draw_nav(s, &l);
        rects[count++] = l.nav;
    }
    if (dirty & DIRTY_CONTENT) {
        draw_content(s, &l);
        rects[count++] = l.content;
    }
    dialog_draw(s, &l);
    menu_draw(s);
    int err = dirty == DIRTY_ALL ? wm_window_present(app.window, NULL, 0)
                                 : wm_window_present(app.window, rects, count);
    dirty = 0;
    uint64_t end = monitor_micros();
    app.draw_cost_us = start > 0 && end >= start ? end - start : 0;
    if (err == -EPIPE)
        app.quit = true;                /* the desktop or the screen is gone */
}

/* The whole window into `s` as flush draws it, from the state in `app`,
 * with a menu or a dialog over it if one is open: the reference pictures
 * (scene.c; golden.h). */
void taskmgr_picture(struct gfx_surface *s)
{
    struct layout l;
    layout_compute(s, &l);
    gfx_reset_clip(s);
    draw_top(s, &l);
    draw_nav(s, &l);
    draw_content(s, &l);
    dialog_draw(s, &l);
    menu_draw(s);
}

/* --------------------------------------------------------------- input -- */

static void set_filter_changed(void)
{
    app_set_page(PAGE_PROCESSES);       /* the search is for programs */
    app.scroll = 0;
    processes_refresh_view();
    app_invalidate(DIRTY_ALL);
}

/* Keys while the search box has the focus. True if used. */
static bool search_key(const struct input_event *e)
{
    size_t length = strlen(app.filter);
    switch (e->key) {
    case KEY_BACKSPACE:
        if (length > 0) {
            app.filter[length - 1] = '\0';
            set_filter_changed();
        }
        return true;
    case KEY_ESCAPE:
        if (length > 0) {
            app.filter[0] = '\0';
            set_filter_changed();
        } else {
            app.search_focused = false;
            app_invalidate(DIRTY_TOP);
        }
        return true;
    case KEY_ENTER:
    case KEY_KP_ENTER:
    case KEY_DOWN:
    case KEY_TAB:
        app.search_focused = false;     /* on to the table */
        app_invalidate(DIRTY_TOP);
        return true;
    default:
        break;
    }
    /* Only plain ASCII goes in: program names are ASCII, and one byte per
     * character keeps Backspace trivially right. */
    if (e->codepoint >= 0x20 && e->codepoint < 0x7F && !(e->modifiers & (MOD_CTRL | MOD_ALT))) {
        if (length + 1 < sizeof app.filter) {
            app.filter[length] = (char)e->codepoint;
            app.filter[length + 1] = '\0';
            set_filter_changed();
        }
        return true;
    }
    return false;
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
    if (menu_is_open()) {
        menu_key(e);
        return;
    }
    if (dialog_is_open()) {
        dialog_key(e);
        return;
    }
    if (e->key == KEY_F5) {
        resample_now = true;
        if (app.page == PAGE_SERVICES)
            services_refresh_now();
        else if (app.page == PAGE_STARTUP)
            startup_page_load();
        return;
    }
    if (e->key == KEY_MENU || (shift && e->key == KEY_F10)) {
        app.search_focused = false;
        app_invalidate(DIRTY_TOP);
        open_keyboard_menu();
        return;
    }
    if (ctrl && e->key == KEY_F) {
        app.search_focused = true;
        app_invalidate(DIRTY_TOP);
        return;
    }
    if (app.search_focused && search_key(e))
        return;
    if (e->key == KEY_TAB) {            /* Tab / Shift+Tab: next page */
        app_set_page((enum page)((app.page + (shift ? PAGE_COUNT - 1 : 1)) % PAGE_COUNT));
        return;
    }
    if (ctrl && (e->key == KEY_1 || e->key == KEY_2 || e->key == KEY_3 || e->key == KEY_4 ||
                 e->key == KEY_5)) {
        app_set_page(e->key == KEY_1 ? PAGE_PROCESSES
                   : e->key == KEY_2 ? PAGE_PERFORMANCE
                   : e->key == KEY_3 ? PAGE_SERVICES
                   : e->key == KEY_4 ? PAGE_STARTUP : PAGE_SETTINGS);
        return;
    }
    if (alt && (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) && app.page == PAGE_PROCESSES) {
        app_do_action(ACT_PROPERTIES);
        return;
    }
    bool used = false;
    switch (app.page) {
    case PAGE_PROCESSES:   used = processes_key(NULL, e); break;
    case PAGE_PERFORMANCE: used = performance_key(e); break;
    case PAGE_SERVICES:    used = services_key(e); break;
    case PAGE_STARTUP:     used = startup_key(e); break;
    case PAGE_SETTINGS:    used = settings_key(e); break;
    case PAGE_COUNT:       break;
    }
    if (used) {
        app_invalidate(DIRTY_CONTENT);
        return;
    }
    if (e->key == KEY_ESCAPE) {
        if (app.filter[0] != '\0') {
            app.filter[0] = '\0';
            set_filter_changed();
        } else if (wm_standalone()) {
            app.quit = true;            /* from the console, Esc leaves */
        }
        return;
    }
    /* Type to search, as in Windows: a letter or digit starts a search
     * (of programs: not on the Services and Startup apps pages). */
    if (!ctrl && !alt && e->codepoint > 0x20 && e->codepoint < 0x7F &&
        app.page != PAGE_SERVICES && app.page != PAGE_STARTUP) {
        app.search_focused = true;
        search_key(e);
    }
}

static void on_pointer(const struct input_event *e)
{
    struct gfx_surface *s = wm_window_surface(app.window);
    if (s == NULL)
        return;
    struct layout l;
    layout_compute(s, &l);
    if (menu_is_open()) {
        menu_pointer(e);
        return;
    }
    if (dialog_is_open()) {
        dialog_pointer(&l, e);
        return;
    }
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);

    /* Hover over the chrome. */
    int nav = gfx_rect_contains(l.nav_menu, e->x, e->y) ? 0 : -1;
    for (int i = 0; i < PAGE_COUNT; i++)
        if (gfx_rect_contains(l.nav_items[i], e->x, e->y))
            nav = 1 + i;
    if (nav != app.hover_nav) {
        app.hover_nav = nav;
        app_invalidate(DIRTY_NAV);
    }
    bool end = gfx_rect_contains(l.end_button, e->x, e->y);
    if (end != app.hover_end) {
        app.hover_end = end;
        app_invalidate(DIRTY_CONTENT);
    }
    bool close = gfx_rect_contains(l.close, e->x, e->y);
    bool search = gfx_rect_contains(l.search, e->x, e->y);
    if (close != app.hover_close || search != app.hover_search) {
        app.hover_close = close;
        app.hover_search = search;
        app_invalidate(DIRTY_TOP);
    }

    if (pressed) {
        if (close) {
            app.quit = true;
            return;
        }
        if (search != app.search_focused) {
            app.search_focused = search;
            app_invalidate(DIRTY_TOP);
        }
        if (nav == 0) {
            app.nav_expanded = !app.nav_expanded;
            app_invalidate(DIRTY_ALL);  /* everything moves */
            return;
        }
        if (nav > 0) {
            app_set_page((enum page)(nav - 1));
            return;
        }
        if (end) {
            app_do_action(ACT_END_TASK);
            return;
        }
    }

    /* The page itself (a drag or a hover continues even outside it, so
     * leaving clears the hover). */
    if (gfx_rect_contains(l.content, e->x, e->y) || app.dragging_thumb ||
        app.hover_row >= 0 || app.hover_column >= 0 || app.hover_perf >= 0 ||
        app.graph.active || app.hover_toggle >= 0 || app.hover_setting >= 0 ||
        app.hover_service >= 0 || app.hover_service_button >= 0 || app.hover_startup >= 0 ||
        app.hover_startup_button >= 0) {
        bool changed = false;
        switch (app.page) {
        case PAGE_PROCESSES:   changed = processes_pointer(&l, e); break;
        case PAGE_PERFORMANCE: changed = performance_pointer(&l, e); break;
        case PAGE_SERVICES:    changed = services_pointer(&l, e); break;
        case PAGE_STARTUP:     changed = startup_pointer(&l, e); break;
        case PAGE_SETTINGS:    changed = settings_pointer(&l, e); break;
        case PAGE_COUNT:       break;
        }
        if (changed)
            app_invalidate(DIRTY_CONTENT);
    }
}

/* ---------------------------------------------------------------- main -- */

static void take_sample(void)
{
    monitor_sample(&app.monitor);
    processes_refresh_view();
    performance_refresh_items();
    dialog_refresh();
    app_invalidate(DIRTY_CONTENT);
}

/* ----------------------------------------------------------- settings -- */

/*
 * Task Manager's settings (settings.h; explained in
 * res/defaults/taskmgr.conf). It opens the way it was left:
 *   view.page          processes | performance | settings
 *   view.graph         the Performance view: cpu, memory, disk:NAME,
 *                      net:NAME, sound
 *   view.cpu           overall | cores
 *   view.navigation    the left rail with labels (true) or icons only
 *   view.speed         fast | normal | slow | paused
 *   processes.columns  the columns shown: [name, pid, status, ...]
 *   processes.sort     a column's word
 *   processes.descending
 *   processes.grouped  in groups (yours / Kovalen processes / others')
 *   processes.collapsed the groups folded: [yours, kovalen, others]
 *   window.width/height
 */
static const char *const page_keys[PAGE_COUNT] = {
    "processes", "performance", "services", "startup", "settings",
};
static const char *const speed_keys[SPEED_COUNT] = { "fast", "normal", "slow", "paused" };
static const char *const cpu_keys[2] = { "overall", "cores" };

#define WINDOW_W_DEFAULT 980
#define WINDOW_H_DEFAULT 660

/* The index of the setting's word in `words`, or `fallback`. */
static int setting_choice(struct settings *s, const char *section, const char *key,
                          const char *const *words, int count, int fallback)
{
    const char *word = settings_get_string(s, section, key, "");
    for (int i = 0; i < count; i++)
        if (strcmp(word, words[i]) == 0)
            return i;
    return fallback;
}

static void load_settings(struct settings *s)
{
    app.page = (enum page)setting_choice(s, "view", "page", page_keys, PAGE_COUNT,
                                         PAGE_PROCESSES);
    performance_select_key(settings_get_string(s, "view", "graph", "cpu"));
    app.cpu_per_core = setting_choice(s, "view", "cpu", cpu_keys, 2, 0) == 1;
    app.nav_expanded = settings_get_bool(s, "view", "navigation", true);
    app.speed = (enum speed)setting_choice(s, "view", "speed", speed_keys, SPEED_COUNT,
                                           SPEED_NORMAL);
    const char *words[COLUMN_COUNT];
    size_t n = settings_get_list(s, "processes", "columns", words, COLUMN_COUNT);
    app.columns = n > 0 ? columns_from_words(words, n) : columns_default();
    const char *column_keys[COLUMN_COUNT];
    for (int c = 0; c < COLUMN_COUNT; c++)
        column_keys[c] = column_info[c].key;
    app.sort_key = (enum column)setting_choice(s, "processes", "sort", column_keys,
                                               COLUMN_COUNT, COLUMN_NAME);
    app.sort_descending = settings_get_bool(s, "processes", "descending", false);
    app.grouped = settings_get_bool(s, "processes", "grouped", true);
    const char *folded[GROUP_COUNT];
    size_t f = settings_get_list(s, "processes", "collapsed", folded, GROUP_COUNT);
    app.collapsed = 0;
    for (size_t i = 0; i < f; i++)
        for (int g = 0; g < GROUP_COUNT; g++)
            if (strcmp(folded[i], group_key((enum proc_group)g)) == 0)
                app.collapsed |= 1u << g;
}

/* Write what changed (a word setting only if it differs: the user's file
 * keeps just their choices). A failure only loses the memory of it. */
static void set_word(struct settings *s, const char *section, const char *key,
                     const char *const *words, int count, int value)
{
    if (setting_choice(s, section, key, words, count, -1) != value)
        settings_set_string(s, section, key, words[value]);
}

static void save_settings(struct settings *s)
{
    if (s == NULL)
        return;
    set_word(s, "view", "page", page_keys, PAGE_COUNT, (int)app.page);
    const char *graph = performance_item_key();
    if (strcmp(settings_get_string(s, "view", "graph", ""), graph) != 0)
        settings_set_string(s, "view", "graph", graph);
    set_word(s, "view", "cpu", cpu_keys, 2, app.cpu_per_core ? 1 : 0);
    set_word(s, "view", "speed", speed_keys, SPEED_COUNT, (int)app.speed);
    if (settings_get_bool(s, "view", "navigation", true) != app.nav_expanded)
        settings_set_bool(s, "view", "navigation", app.nav_expanded);
    const char *column_keys[COLUMN_COUNT];
    for (int c = 0; c < COLUMN_COUNT; c++)
        column_keys[c] = column_info[c].key;
    set_word(s, "processes", "sort", column_keys, COLUMN_COUNT, (int)app.sort_key);
    if (settings_get_bool(s, "processes", "descending", false) != app.sort_descending)
        settings_set_bool(s, "processes", "descending", app.sort_descending);
    if (settings_get_bool(s, "processes", "grouped", true) != app.grouped)
        settings_set_bool(s, "processes", "grouped", app.grouped);
    const char *folded[GROUP_COUNT];
    size_t was = settings_get_list(s, "processes", "collapsed", folded, GROUP_COUNT);
    unsigned old_folded = 0;
    for (size_t i = 0; i < was; i++)
        for (int g = 0; g < GROUP_COUNT; g++)
            if (strcmp(folded[i], group_key((enum proc_group)g)) == 0)
                old_folded |= 1u << g;
    if (old_folded != app.collapsed) {
        size_t n = 0;
        for (int g = 0; g < GROUP_COUNT; g++)
            if (app.collapsed & (1u << g))
                folded[n++] = group_key((enum proc_group)g);
        settings_set_list(s, "processes", "collapsed", folded, n);
    }
    const char *old[COLUMN_COUNT];
    size_t old_n = settings_get_list(s, "processes", "columns", old, COLUMN_COUNT);
    uint32_t saved = old_n > 0 ? columns_from_words(old, old_n) : columns_default();
    if (saved != app.columns) {
        const char *words[COLUMN_COUNT];
        size_t n = columns_to_words(app.columns, words, COLUMN_COUNT);
        settings_set_list(s, "processes", "columns", words, n);
    }
    const struct gfx_surface *surface = wm_window_surface(app.window);
    if (surface != NULL) {
        if (surface->width != settings_get_int(s, "window", "width", WINDOW_W_DEFAULT))
            settings_set_int(s, "window", "width", surface->width);
        if (surface->height != settings_get_int(s, "window", "height", WINDOW_H_DEFAULT))
            settings_set_int(s, "window", "height", surface->height);
    }
    if (settings_dirty(s))
        settings_save(s);
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return selftest_run();
    if (argc == 4 && strcmp(argv[1], "--selftest") == 0 && strcmp(argv[2], "--golden-out") == 0) {
        golden_set_output(argv[3]);
        return selftest_run();
    }
    if (argc == 2 && strcmp(argv[1], "--kernel-threads") == 0)
        return processes_kernel_threads_cli();
    if ((argc == 2 && strcmp(argv[1], "--services") == 0) ||
        (argc == 4 && strcmp(argv[1], "--service") == 0)) {
        int code = services_cli(argc, argv);
        if (code != 2)
            return code;
    }
    if (argc > 1) {
        printf("usage: taskmgr              open the Task Manager\n"
               "       taskmgr --selftest [--golden-out DIR]\n"
               "                            check its calculations and its pictures\n"
               "       taskmgr --kernel-threads   the kernel's threads (as on the "
               "Processes page)\n"
               "       taskmgr --services   list the services (as the Services page)\n"
               "       taskmgr --service start|stop|restart NAME\n");
        return 2;
    }

    ui_init();
    app.self_pid = getpid();
    app.visible = true;
    app.hover_row = app.hover_column = app.hover_perf = app.hover_nav = -1;
    app.hover_toggle = app.hover_setting = -1;
    app.hover_service = app.hover_service_button = -1;
    app.hover_startup = app.hover_startup_button = -1;
    app.focus_header = -1;
    struct account_entry me;
    if (identity(&me) == 0) {
        app.our_uid = me.uid;
        app.our_uid_known = true;
    } else {
        app.our_uid = UINT32_MAX;       /* nothing is "yours" */
    }
    struct settings *prefs = settings_open("taskmgr");     /* NULL: defaults */
    load_settings(prefs);
    monitor_identify_cpu(&app.monitor);
    monitor_load_accounts();
    take_sample();                      /* the list at once; % after a second */
    services_set_active(app.page == PAGE_SERVICES);

    int err = 0;
    int32_t width = (int32_t)settings_get_int_in(prefs, "window", "width", WINDOW_W_DEFAULT,
                                                 480, 4096);
    int32_t height = (int32_t)settings_get_int_in(prefs, "window", "height", WINDOW_H_DEFAULT,
                                                  320, 4096);
    app.window = wm_window_open("Task Manager", width, height, WM_FLAG_RESIZABLE, "taskmgr",
                                &err);
    if (app.window == NULL && (width != WINDOW_W_DEFAULT || height != WINDOW_H_DEFAULT))
        app.window = wm_window_open("Task Manager", WINDOW_W_DEFAULT, WINDOW_H_DEFAULT,
                                    WM_FLAG_RESIZABLE, "taskmgr", &err);
    if (app.window == NULL) {
        settings_close(prefs);
        printf("taskmgr: can't open a window: %s\n", error_name(err));
        return 1;
    }

    /* The first rates need a second sample: it comes after a second,
     * whatever the speed (even paused, the first numbers should be real). */
    uint64_t next_sample = uptime_ms() + 1000;
    int status = 0;
    while (!app.quit) {
        uint64_t now = uptime_ms();
        uint64_t interval = speed_interval_ms(app.speed);   /* 0: paused */
        if (resample_now)
            next_sample = now;              /* F5, or a new speed */
        else if (resample_soon && next_sample > now + SOON_MS)
            next_sample = now + SOON_MS;    /* see an End's result at once */
        else if (interval > 0 && next_sample > now + interval)
            next_sample = now + interval;   /* unpaused, or made faster */
        resample_now = resample_soon = false;
        if (now >= next_sample) {
            take_sample();
            if (interval == 0)
                next_sample = UINT64_MAX;   /* paused: only F5 */
            else if (next_sample + interval <= now)
                next_sample = now + interval;   /* we fell behind: re-align */
            else
                next_sample += interval;
        }
        if (message_active() && now >= app.message_until) {
            app.message[0] = '\0';
            app_invalidate(DIRTY_CONTENT);
        }
        if (child_count > 0)
            reap_children();
        if (services_poll() && app.page == PAGE_SERVICES)
            app_invalidate(DIRTY_CONTENT);
        flush();

        /* Sleep until the next sample, the message's end, or an event. */
        now = uptime_ms();
        uint64_t wake = next_sample;
        if (message_active() && app.message_until < wake)
            wake = app.message_until;
        if (child_count > 0 && now + 2000 < wake)
            wake = now + 2000;          /* look at our children now and then */
        /* The Services page: initk's answers come from the asker thread;
         * look for them often (a quarter of a second is "at once" for a
         * person, and costs nothing). The Startup apps page looks at its
         * file every 2 s. */
        if (app.page == PAGE_SERVICES && now + 250 < wake)
            wake = now + 250;
        if (app.page == PAGE_STARTUP && now + 2000 < wake)
            wake = now + 2000;
        uint64_t timeout = wake == UINT64_MAX ? TIMEOUT_FOREVER : wake > now ? wake - now : 1;
        struct wm_event e;
        int r = wm_wait_event(&e, timeout);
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
            menu_close();               /* it was placed for the old size */
            app_invalidate(DIRTY_ALL);
            break;
        case WM_EVENT_VISIBLE:
            app.visible = e.on;
            if (e.on)
                app_invalidate(DIRTY_ALL);
            break;
        case WM_EVENT_CLOSE:
            app.quit = true;
            break;
        case WM_EVENT_FRAME:        /* never asks for frames */
        case WM_EVENT_WINDOW_LIST:  /* nor watches the windows */
        case WM_EVENT_TRAY_MENU:     /* no tray menus */
        case WM_EVENT_SUMMON:        /* only Search is summoned */
        case WM_EVENT_DRAG_ENTER:    /* takes no drops: not answering */
        case WM_EVENT_DRAG_OVER:     /* refuses them (protocol.h)     */
        case WM_EVENT_DRAG_LEAVE:
        case WM_EVENT_DROP:
        case WM_EVENT_CHOSEN:        /* we ask for no files (wm_choose) */
        case WM_EVENT_SAVED:
        case WM_EVENT_SETTINGS:      /* not on kui yet (K483) */
        case WM_EVENT_DRAG_DONE:     /* and starts no drags */
        case WM_EVENT_ATTENTION:     /* only for the secure screen */
            break;
        case WM_EVENT_TRAY:     /* no tray icons */
            break;
        case WM_EVENT_GONE:
            status = -EPIPE;
            app.quit = true;
            break;
        case WM_EVENT_FOCUS:
            if (!e.on && menu_is_open())
                menu_close();           /* as menus do when you look away */
            break;
        }
    }
    if (status != -EPIPE)
        save_settings(prefs);
    settings_close(prefs);
    wm_window_close(app.window);
    if (status == -EPIPE && wm_standalone())
        printf("taskmgr: the screen was taken back (Ctrl+Alt+Backspace)\n");
    return 0;
}
