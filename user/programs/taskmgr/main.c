/*
 * taskmgr - the Task Manager: see what is running, how the machine's
 * resources are used and what is free, and end a program that misbehaves.
 *
 *   taskmgr              open it (a window on the desktop; the whole
 *                        screen from the console)
 *   taskmgr --selftest [--golden-out DIR]
 *                        check its arithmetic, its window and its
 *                        reference pictures without a window (saved to
 *                        DIR); exit code = number of failed checks (the
 *                        kernel tests run it)
 *   taskmgr --kernel-threads
 *                        the kernel's threads as the Processes page shows
 *                        them under its "Kernel" line, as text (K145)
 *   taskmgr --json       what the window would show - processors, memory,
 *                        every program with its CPU, memory and traffic,
 *                        disks, adapters - as JSON for programs and agents
 *                        (json.c; docs/AI.md 3.1)
 *   taskmgr --services   the Services page's list, as text
 *   taskmgr --service start|stop|restart NAME
 *                        what the page's buttons do, without a window
 *
 * PAGES (the rail on the left; Ctrl+Tab / Ctrl+Shift+Tab, Ctrl+1 ... 5)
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
 *                 and describing the window take.
 * Ctrl+N (or Run new task) starts a program, as you, from a command line.
 * F5 updates now (also when paused). Ctrl+Q or Alt+F4 quits; from the
 * console also Esc, or the X at the top.
 *
 * ON kui (TK7)
 * The window is a kui app (user/kui, docs/TOOLKIT.md): `app` is the
 * state, taskmgr_view (view.c) describes the window from it, and update
 * (here) changes it for each message - a click, a key no element used, a
 * timer, a task's answer. kui keeps what is between frames (scroll
 * positions, the keyboard's place, the hover), draws only what changed,
 * and gives people and agents the same meaning tree (every control is
 * named). AGENTS may look, search, sort, open menus and fill in a box
 * for the person to read; what ends, stops, slows, closes, starts or
 * persists something is the person's own (audit 17): End and the service
 * actions (their confirmations), Run and Add a startup app, Suspend,
 * Resume, the priorities and Close window (action_person_only), and every
 * change on the Startup page - KUI_PERSON_ONLY on the control, and
 * refused again in update for anything but the person. The kernel's own
 * agent rules (agent_may_touch) don't see an agent behind the Task
 * Manager, the person's program, so the window keeps them.
 *
 * THE UI THREAD NEVER BLOCKS
 * Everything is measured at the update speed (sample.c; once a second by
 * default) from a kui timer. initk, which may take seconds to answer, is
 * asked by a kui task (services.c). While the window is minimized
 * sampling goes on, so the graphs have no gap when it comes back. Paused,
 * nothing runs until F5.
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
 * IN SCENES (the pictures and the window's self-test) nothing is asked of
 * the system: the made-up pids may be real ones on the machine running
 * the test, so what an action would do is written down instead
 * (app.scene_log) and the self-test reads it.
 */
#include "taskmgr.h"
#include "golden.h"

struct app app;

#define MESSAGE_MS        5000      /* how long a line of feedback stays   */
#define SOON_MS           150       /* re-measure this soon after an End   */
#define FIRST_SAMPLE_MS   1000      /* the first rates need two samples     */
#define REAP_MS           2000      /* look at the children we started      */
#define STARTUP_POLL_MS   2000      /* the Startup page re-reads its file   */
#define WINDOW_W_DEFAULT  980
#define WINDOW_H_DEFAULT  660
#define SCENE_UPTIME_MS   3723000   /* scene.c's machine: up 1 h 2 min 3 s  */
#define SCENE_UNIX_TIME   1798761600 /* 2027-01-01 00:00:00 UTC            */

/* ---------------------------------------------------------------- clock -- */

uint64_t app_now_ms(void)
{
    return app.scene ? SCENE_UPTIME_MS : uptime_ms();
}

int64_t app_unix_time(void)
{
    if (app.scene)
        return SCENE_UNIX_TIME;
    int64_t t = 0;
    return unix_time(&t) < 0 ? 0 : t;
}

/* ------------------------------------------------------- what a scene did -- */

/* Write down what an action would have asked of the system (scenes). */
static void scene_note(const char *format, ...) PRINTF_FORMAT(1, 2);
static void scene_note(const char *format, ...)
{
    size_t n = strlen(app.scene_log);
    if (n + 2 >= sizeof app.scene_log)
        return;
    if (n > 0)
        app.scene_log[n++] = ';';
    va_list args;
    va_start(args, format);
    vsnprintf(app.scene_log + n, sizeof app.scene_log - n, format, args);
    va_end(args);
}

static int sys_process_end(int64_t pid)
{
    if (app.scene) {
        scene_note("end %ld", (long)pid);
        return 0;
    }
    return process_end(pid);
}

static int sys_suspend(int64_t pid, bool suspend)
{
    if (app.scene) {
        scene_note("%s %ld", suspend ? "suspend" : "resume", (long)pid);
        return 0;
    }
    return suspend ? process_suspend(pid) : process_resume(pid);
}

static int sys_priority(int64_t pid, unsigned priority)
{
    if (app.scene) {
        scene_note("priority %ld %u", (long)pid, priority);
        return 0;
    }
    return sched_set_priority(pid, priority);
}

static int sys_memory_band(int64_t pid, unsigned band)
{
    if (app.scene) {
        scene_note("band %ld %u", (long)pid, band);
        return 0;
    }
    int64_t r = process_memory_band(pid, band);
    return r < 0 ? (int)r : 0;
}

int app_clipboard_put(const char *text, size_t length)
{
    if (app.scene) {
        scene_note("copy %.*s", (int)(length > 40 ? 40 : length), text);
        return 0;
    }
    return clipboard_put_text(text, length);
}

static int sys_window_control(uint32_t window, uint32_t action)
{
    if (app.scene) {
        scene_note("window %u %u", window, action);
        return 0;
    }
    return wm_window_control(window, action);
}

static int64_t sys_spawn_files(const char *folder)
{
    if (app.scene) {
        scene_note("files %s", folder);
        return 0;
    }
    const char *argv[2] = { "files", folder };
    return spawn("files", argv, 2);
}

/* ------------------------------------------------------------- timers -- */

/* The sample timer repeats at the update speed; `sample_every` is the
 * interval it runs at now (0: a one-off, or none). */
static uint32_t sample_every;
static kui_id focus_wanted;         /* app_focus_later's element, 0 none   */
static int focus_tries;             /* frames left to wait for it          */

static void timer_stop(int *id)
{
    if (*id > 0 && app.kui != NULL)
        kui_timer_stop(app.kui, *id);
    *id = 0;
}

static int timer_start(uint32_t msg, uint32_t ms, bool repeat)
{
    if (app.kui == NULL || app.scene)
        return 0;
    int id = kui_timer_start(app.kui, msg, ms, repeat);
    return id > 0 ? id : 0;         /* none left: it is only later        */
}

/* Sample at the speed from now on (paused: not at all). */
static void sampling_rhythm(void)
{
    timer_stop(&app.sample_timer);
    sample_every = (uint32_t)speed_interval_ms(app.speed);
    if (sample_every > 0)
        app.sample_timer = timer_start(MSG_SAMPLE, sample_every, true);
}

/* Each program's traffic costs a call per program per sample: asked only
 * while the Disk or Network column shows (or the table sorts by one). */
static bool traffic_wanted(void)
{
    uint32_t traffic = COLUMN_BIT(COLUMN_DISK) | COLUMN_BIT(COLUMN_NETWORK);
    return (app.columns & traffic) != 0 || app.sort_key == COLUMN_DISK ||
           app.sort_key == COLUMN_NETWORK;
}

/* The same for the memory band (K835): it can change every second (the
 * app in front), so it is asked every sample, but only while it shows. */
static bool band_wanted(void)
{
    return (app.columns & COLUMN_BIT(COLUMN_BAND)) != 0 || app.sort_key == COLUMN_BAND;
}

static void take_sample(void)
{
    app.monitor.want_io = traffic_wanted();
    app.monitor.want_band = band_wanted();
    if (!app.scene)
        monitor_sample(&app.monitor);
    processes_refresh_view();
    performance_refresh_items();
    dialog_refresh();
}

void app_sample_now(void)
{
    take_sample();
    if (app.page == PAGE_SERVICES)
        services_refresh_now();
    else if (app.page == PAGE_STARTUP && !app.scene)
        startup_page_load();
    sampling_rhythm();                  /* the next one an interval from now */
}

void app_sample_soon(void)
{
    if (app.soon_timer == 0)
        app.soon_timer = timer_start(MSG_SOON, SOON_MS, false);
}

void app_message(bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(app.message, sizeof app.message, format, args);
    va_end(args);
    app.message_error = error;
    timer_stop(&app.message_timer);
    app.message_timer = timer_start(MSG_MESSAGE_END, MESSAGE_MS, false);
}

/* Give the keyboard to `id`: now if it is laid out, else after the frame
 * that adds it (a new dialog's button, the table after a search). */
void app_focus_later(kui_id id)
{
    if (app.kui == NULL || id == 0)
        return;
    int r = kui_act(kui_app_ui(app.kui), id, KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
    if (r != -ENOENT) {
        focus_wanted = 0;
        return;
    }
    focus_wanted = id;
    focus_tries = 4;
    /* A timer comes after the frame being described is laid out (a
     * headless app may tick it before: then it tries a few times more). */
    if (kui_timer_start(app.kui, MSG_FOCUS_LATER, 1, false) < 0)
        focus_wanted = 0;
}

static void focus_now(void)
{
    if (focus_wanted == 0 || app.kui == NULL)
        return;
    int r = kui_act(kui_app_ui(app.kui), focus_wanted, KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
    if (r == -ENOENT && --focus_tries > 0 &&
        kui_timer_start(app.kui, MSG_FOCUS_LATER, 1, false) > 0)
        return;                         /* not laid out yet: next frame */
    focus_wanted = 0;
}

/* ------------------------------------------------------------- pages -- */

void app_set_page(enum page page)
{
    if (page >= PAGE_COUNT || page == app.page)
        return;
    app.page = page;
    app.graph.id = GRAPH_NONE;
    app_close_menu();
    services_set_active(page == PAGE_SERVICES);
    timer_stop(&app.startup_timer);
    if (page == PAGE_STARTUP && !app.scene) {
        startup_page_load();
        app.startup_timer = timer_start(MSG_STARTUP_POLL, STARTUP_POLL_MS, true);
    }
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
    if (speed != SPEED_PAUSED)
        take_sample();                  /* the new rhythm starts now */
    sampling_rhythm();
}

void app_toggle_column(enum column c)
{
    if (c == COLUMN_NAME || c >= COLUMN_COUNT)
        return;                         /* Name always shows */
    bool before = traffic_wanted();
    app.columns ^= COLUMN_BIT(c);
    app.columns |= COLUMN_BIT(COLUMN_NAME);
    if (!before && traffic_wanted())
        app_sample_soon();              /* the counters' baseline at once */
}

void app_reset_columns(void)
{
    app.columns = columns_default();
    memset(app.column_widths, 0, sizeof app.column_widths);     /* K538 */
}

void app_set_grouped(bool grouped)
{
    if (grouped == app.grouped)
        return;
    app.grouped = grouped;
    processes_refresh_view();
}

void app_open_menu(enum menu_kind kind, int32_t x, int32_t y)
{
    app.menu = kind;
    app.submenu = SUBMENU_NONE;
    app.menu_x = x;
    app.menu_y = y;
    app.menu_generation++;              /* a new layer: kui starts it afresh */
}

void app_close_menu(void)
{
    app.menu = MENU_NONE;
    app.submenu = SUBMENU_NONE;
}

/* ------------------------------------------------------------- actions -- */

/* Programs we started (Files, for Open file location; Run new task): their
 * exit codes are collected so they don't stay in the table as "ended"
 * forever. */
#define CHILDREN_MAX 32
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
    if (child_count == 0)
        timer_stop(&app.reap_timer);
}

/* Keep a child we started, for reap_children. False if there's no room:
 * it still runs, its line just stays "ended" once it ends. */
static bool keep_child(int64_t pid)
{
    if (pid <= 0)
        return true;
    if (child_count == CHILDREN_MAX)
        return false;
    children[child_count++] = pid;
    if (app.reap_timer == 0)
        app.reap_timer = timer_start(MSG_REAP, REAP_MS, true);
    return true;
}

/*
 * The selected program's window, from the desktop's window list (K121):
 * the first one that is the program's own (not one of the desktop's
 * dialogs), or 0. The list only holds windows we may act on (protocol.h:
 * the same user, or root). Asked at most every half second - the view
 * asks at each frame - and at once after an action.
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
    if (app.scene || app.standalone)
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
    c->is_init = (row->flags & PROCESS_ENTRY_INIT) != 0;
    c->is_service = (row->flags & PROCESS_ENTRY_SERVICE) != 0;
    c->priority = (uint8_t)PROCESS_ENTRY_PRIORITY(row->flags);
    c->we_are_root = app.our_uid_known && app.our_uid == 0;
    c->not_ours = !c->we_are_root && (!app.our_uid_known || row->uid != app.our_uid);
    /* Is it the Task Manager or one of its ancestors? Walk up from us
     * (bounded by the table: a loop in made-up parents ends too). */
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
    c->can_launch = !app.standalone;
}

static void copy_text(const char *what, const char *text)
{
    int err = app_clipboard_put(text, strlen(text));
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
    int64_t pid = sys_spawn_files(folder);
    if (pid < 0) {
        app_message(true, "Files could not be started: %s.", error_name((int)pid));
        return;
    }
    keep_child(pid);
    app_message(false, "Opened %s in Files.", folder);
}

int64_t app_run_command(const char *command, char *why, size_t size)
{
    if (app.root_task) {                /* the kernel would refuse it too */
        snprintf(why, size, "Run new task is " ROOT_TASK_NOT_HERE);
        return -EPERM;
    }
    static struct startup_entry e;      /* 4 KiB of words: not on the stack */
    memset(&e, 0, sizeof e);
    char reason[160];
    if (startup_parse_command(command, &e, reason, sizeof reason) < 0) {
        snprintf(why, size, "%s", reason);
        return -EINVAL;
    }
    char path[STARTUP_PROGRAM_MAX + 8];
    startup_program_path(e.program, path, sizeof path);
    const char *argv[1 + STARTUP_ARGS_MAX];
    argv[0] = e.program;
    for (uint32_t a = 0; a < e.argument_count && a < STARTUP_ARGS_MAX; a++)
        argv[1 + a] = e.arguments[a];
    size_t argc = 1 + (e.argument_count < STARTUP_ARGS_MAX ? e.argument_count
                                                           : STARTUP_ARGS_MAX);
    if (app.scene) {
        scene_note("run %s", path);
        return 0;
    }
    /* The kernel's rules first, for a clear answer (it checks again at
     * spawn; this never replaces that). */
    int err = security_check_exec(path);
    if (err == -ENOENT) {
        snprintf(why, size, "there is no program %s", path);
        return err;
    }
    if (err == -EUNTRUSTED) {
        snprintf(why, size, "%s is not in a trusted place (the security service's rule)",
                 path);
        return err;
    }
    if (err < 0) {
        snprintf(why, size, "%s: %s", path, error_name(err));
        return err;
    }
    reap_children();
    if (child_count == CHILDREN_MAX) {
        /* No room to collect its exit: it would stay a zombie until Task
         * Manager ends. Refused, as for Files (open_in_files). */
        snprintf(why, size, "too many programs started from here are still running");
        return -EBUSY;
    }
    int64_t pid = spawn(path, argv, argc);
    if (pid < 0) {
        snprintf(why, size, "%s could not be started: %s", path, error_name((int)pid));
        return pid;
    }
    keep_child(pid);                    /* room checked above */
    app.selected_pid = pid;             /* the new line is chosen when it shows */
    app_sample_soon();
    return pid;
}

int app_run_command_as_root(const char *command, char *why, size_t size)
{
    if (app.root_task) {
        snprintf(why, size, "Run new task is " ROOT_TASK_NOT_HERE);
        return -EPERM;
    }
    static struct startup_entry e;      /* 4 KiB of words: not on the stack */
    memset(&e, 0, sizeof e);
    /* The rules (the allow-list, the arguments, the text shown) are the
     * dialog's and the kernel's to apply, not ours: a refused command
     * goes to the dialog, which shows the rule and hands it to the kernel
     * for the security log (K539 final review) - a refusal here would
     * never reach the log. What stays here is reading the line the way
     * Run does (startup_parse_command: quotes, names, the session's own
     * programs), a dialog already asking, and a line too long to send. */
    char reason[160];
    if (startup_parse_command(command, &e, reason, sizeof reason) < 0) {
        snprintf(why, size, "%s", reason);
        return -EINVAL;
    }
    if (app.root_request > 0) {
        snprintf(why, size, "the root dialog is already asking for another task");
        return -EBUSY;
    }
    /* The program by its full path: what the dialog shows and the kernel
     * judges is exactly what was typed, resolved the way Run does it. */
    char path[STARTUP_PROGRAM_MAX + 8];
    startup_program_path(e.program, path, sizeof path);
    strlcpy(e.program, path, sizeof e.program);
    char text[STARTUP_COMMAND_MAX];
    startup_command_text(&e, text, sizeof text);
    if (strlen(text) >= sizeof text - 1 || strlen(text) >= FILE_PATH_MAX) {
        snprintf(why, size, "the command line is too long for the root dialog");
        return -ENAMETOOLONG;
    }
    if (app.scene) {
        scene_note("run as root %s", text);
        strlcpy(app.root_command, text, sizeof app.root_command);
        app.root_request = 1;
        return 1;
    }
    int request = kui_ask_root(app.kui, MSG_ROOT_RUN, WM_ROOT_RUN_PROGRAM, text, false);
    if (request == -ENOSYS) {
        snprintf(why, size, "the root dialog needs the desktop (Task Manager has the whole "
                 "screen)");
        return request;
    }
    if (request < 0) {
        snprintf(why, size, "the root dialog can't be asked: %s", error_name(request));
        return request;
    }
    strlcpy(app.root_command, text, sizeof app.root_command);
    app.root_request = request;
    return request;
}

void app_root_run_answer(int status)
{
    const char *what = app.root_command[0] != '\0' ? app.root_command : "the task";
    app.root_request = 0;
    switch (status) {
    case 0: {
        /* A command-line tool's output goes nowhere: said plainly. */
        char name[STARTUP_PROGRAM_MAX];
        const char *space = strchr(what, ' ');
        size_t n = space != NULL ? (size_t)(space - what) : strlen(what);
        const char *first = what;
        if (strncmp(first, "/bin/", 5) == 0 && n > 5) {
            first += 5;
            n -= 5;
        }
        if (n >= sizeof name)
            n = sizeof name - 1;
        memcpy(name, first, n);
        name[n] = '\0';
        if (login_root_program_is_tool(name))
            app_message(false, "Started %s as root. %s", name, LOGIN_ROOT_TOOL_NOTE);
        else
            app_message(false, "Started %s as root.", what);
        app_sample_soon();
        break;
    }
    case -ECANCELED:
        app_message(false, "Not started: the administrator's password was not given.");
        break;
    case -EPERM:
        app_message(true, "Not started as root: the root dialog refused it and said which "
                    "rule (it is in the security log too).");
        break;
    case -EAGAIN:
        app_message(true, "Not started: wait a moment before asking for the root dialog "
                    "again.");
        break;
    case -EBUSY:
        app_message(true, "Not started: another root dialog is open.");
        break;
    default:
        app_message(true, "Not started as root: %s.", error_name(status));
        break;
    }
    app.root_command[0] = '\0';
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
        int err = sys_window_control(c.window, close ? WM_ACTION_CLOSE : WM_ACTION_ACTIVATE);
        windows_forget();
        if (err < 0)
            app_message(true, "%s (PID %ld): %s failed: %s.", row->name, (long)row->pid,
                        close ? "closing its window" : "switching to it", error_name(-err));
        else if (close)
            app_message(false, "Asked %s (PID %ld) to close its window. It may ask to save "
                               "first; if it doesn't respond, use End process.",
                        row->name, (long)row->pid);
        app_sample_soon();
        break;
    }
    case ACT_GO_TO_SERVICE:
        /* initk's services are named as their programs (docs/SERVICES.md);
         * the Services page selects it by that name once its list is in. */
        strlcpy(app.service_selected, row->name, sizeof app.service_selected);
        app_set_page(PAGE_SERVICES);
        app_message(false, "%s is a system service: Stop and Restart here go through initk.",
                    row->name);
        break;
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
        int err = n > 0 ? app_clipboard_put(details, n) : -ESRCH;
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
        int err = sys_suspend(row->pid, suspend);
        if (err < 0)
            app_message(true, "%s (PID %ld) could not be %s: %s.", row->name, (long)row->pid,
                        suspend ? "suspended" : "resumed", error_name(-err));
        else
            app_message(false, suspend ? "%s (PID %ld) is suspended: it uses no processor "
                                         "time until you resume it."
                                       : "%s (PID %ld) runs again.",
                        row->name, (long)row->pid);
        app_sample_soon();
        break;
    }
    case ACT_PRIORITY_IDLE:
    case ACT_PRIORITY_LOW:
    case ACT_PRIORITY_NORMAL:
    case ACT_PRIORITY_HIGH: {
        unsigned priority = (unsigned)(action - ACT_PRIORITY_IDLE);
        int err = sys_priority(row->pid, priority);
        if (err < 0)
            app_message(true, "The priority of %s could not be changed: %s.", row->name,
                        error_name(-err));
        else
            app_message(false, "%s (PID %ld) now runs at %s priority.", row->name,
                        (long)row->pid, priority_name(priority));
        app_sample_soon();
        break;
    }
    case ACT_COUNT:
        break;
    }
}

void app_band_context(const struct proc_row *row, bool known, unsigned band, bool by_agent,
                      struct band_context *c)
{
    memset(c, 0, sizeof *c);
    bool root = app.our_uid_known && app.our_uid == 0;
    c->known = known;
    c->finished = row->finished;
    c->not_ours = !root && (!app.our_uid_known || row->uid != app.our_uid);
    c->by_agent = by_agent;
    c->now = (uint8_t)band;
}

bool app_move_band(const struct proc_row *row, bool known, unsigned band, unsigned target,
                   bool by_agent)
{
    struct band_context c;
    app_band_context(row, known, band, by_agent, &c);
    char why[192];
    if (!band_move_allowed(&c, target, why, sizeof why)) {
        app_message(false, "%s (PID %ld) stays in %s: %s.", row->name, (long)row->pid,
                    known ? band_name(band) : "its band", why);
        return false;
    }
    /* pid 0 would mean "the caller" to the kernel: never ask for a row
     * without a real pid (the kernel's list has none, but check). */
    int err = row->pid > 0 ? sys_memory_band(row->pid, target) : -ESRCH;
    if (err < 0) {
        band_error_text(err, target, why, sizeof why);
        /* The reason first: the message line holds 200 bytes, and a
         * long name is what may be cut, never the rule. */
        app_message(true, "Not moved to %s: %s (%s, PID %ld).", band_name(target), why,
                    row->name, (long)row->pid);
        app_sample_soon();
        return false;
    }
    app_message(false, target == MEMORY_BAND_BACKGROUND
                           ? "%s (PID %ld) is in Background now: if memory runs out, it is "
                             "among the first programs ended."
                           : "%s (PID %ld) is in Apps now: if memory runs out, it is ended "
                             "only after the Background programs.",
                row->name, (long)row->pid);
    app_sample_soon();
    return true;
}

/* The kernel said -EPERM to ending `pid` (process_end has five rules):
 * say the one the window can tell from its row, never a guess (audit 17
 * L1). The rules it can't see (process 1, the services, another user's)
 * are greyed out before (action_allowed); what is left is the foreground
 * rule, or a row that changed meanwhile. */
static void end_refused_text(int64_t pid, const char *name)
{
    const struct proc_row *row = NULL;
    for (size_t k = 0; k < app.monitor.row_count; k++)
        if (app.monitor.rows[k].pid == pid)
            row = &app.monitor.rows[k];
    bool root = app.our_uid_known && app.our_uid == 0;
    if (row != NULL && (row->flags & PROCESS_ENTRY_INIT))
        app_message(true, "PID %ld can't be ended: it is process 1 (initk), which runs the "
                    "system.", (long)pid);
    else if (row != NULL && (row->flags & PROCESS_ENTRY_SERVICE))
        app_message(true, "%s (PID %ld) can't be ended here: it is a system service; initk "
                    "stops it (the Services page).", row->name, (long)pid);
    else if (row != NULL && !root && (!app.our_uid_known || row->uid != app.our_uid))
        app_message(true, "%s (PID %ld) can't be ended: it belongs to another user, and only "
                    "root may end it.", row->name, (long)pid);
    else
        app_message(true, "%s can't be ended from here: the kernel lets a program end others "
                    "only while it is the one in front, or the ones it started.", name);
}

void app_end_programs(const int64_t *pids, size_t count, const char *name)
{
    if (count == 0)
        return;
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
        int r = sys_process_end(pids[i]);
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
        end_refused_text(failed_pid, name);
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
    if (self && first_error == 0) {
        if (app.scene)
            scene_note("quit");
        else
            app_quit();                 /* ending ourselves: just close */
    }
    app_sample_soon();
}

/* ----------------------------------------------------------- settings -- */

/*
 * Task Manager's settings (settings.h; explained in
 * res/defaults/taskmgr.conf). It opens the way it was left:
 *   view.page          processes | performance | services | startup | settings
 *   view.graph         the Performance view: cpu, memory, disk:NAME,
 *                      net:NAME, sound
 *   view.cpu           overall | cores
 *   view.navigation    the left rail with labels (true) or icons only
 *   view.speed         fast | normal | slow | paused
 *   processes.columns  the columns shown: [name, pid, status, ...]
 *   processes.widths   the columns the person sized by dragging their
 *                      headings' edges: [cpu:90, name:240] (K538)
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

static struct settings *prefs;          /* NULL: the defaults, nothing saved */
static int32_t window_w = WINDOW_W_DEFAULT, window_h = WINDOW_H_DEFAULT;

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

static unsigned folded_groups(struct settings *s)
{
    const char *folded[GROUP_COUNT];
    size_t f = settings_get_list(s, "processes", "collapsed", folded, GROUP_COUNT);
    unsigned bits = 0;
    for (size_t i = 0; i < f; i++)
        for (int g = 0; g < GROUP_COUNT; g++)
            if (strcmp(folded[i], group_key((enum proc_group)g)) == 0)
                bits |= 1u << g;
    return bits;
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
    const char *width_words[COLUMN_COUNT];
    size_t widths = settings_get_list(s, "processes", "widths", width_words, COLUMN_COUNT);
    columns_widths_from_words(width_words, widths, app.column_widths);
    app.sort_descending = settings_get_bool(s, "processes", "descending", false);
    app.grouped = settings_get_bool(s, "processes", "grouped", true);
    app.collapsed = folded_groups(s);
    window_w = (int32_t)settings_get_int_in(s, "window", "width", WINDOW_W_DEFAULT, 480, 4096);
    window_h = (int32_t)settings_get_int_in(s, "window", "height", WINDOW_H_DEFAULT, 320, 4096);
}

/* Write what changed (a word setting only if it differs: the user's file
 * keeps just their choices). A failure only loses the memory of it. */
static void set_word(struct settings *s, const char *section, const char *key,
                     const char *const *words, int count, int value)
{
    if (setting_choice(s, section, key, words, count, -1) != value)
        settings_set_string(s, section, key, words[value]);
}

/* The window's size now, in points (kept for the next start). */
static void remember_size(void)
{
    if (app.kui == NULL)
        return;
    kui_ui *ui = kui_app_ui(app.kui);
    struct gfx_rect r;
    if (!kui_rect_of(ui, app_root_id(), &r))
        return;
    uint32_t scale = kui_scale(ui) != 0 ? kui_scale(ui) : 100;
    int32_t w = (int32_t)((int64_t)r.w * 100 / scale), h = (int32_t)((int64_t)r.h * 100 / scale);
    if (w > 0 && h > 0) {
        window_w = w;
        window_h = h;
    }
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
    if (folded_groups(s) != app.collapsed) {
        const char *folded[GROUP_COUNT];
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
    /* The dragged widths (K538): written only when they changed. */
    const char *width_words[COLUMN_COUNT];
    size_t width_n = settings_get_list(s, "processes", "widths", width_words, COLUMN_COUNT);
    int32_t saved_widths[COLUMN_COUNT];
    columns_widths_from_words(width_words, width_n, saved_widths);
    if (memcmp(saved_widths, app.column_widths, sizeof saved_widths) != 0) {
        char texts[COLUMN_COUNT][24];
        const char *items[COLUMN_COUNT];
        size_t n = columns_widths_to_words(app.column_widths, texts, COLUMN_COUNT);
        for (size_t i = 0; i < n; i++)
            items[i] = texts[i];
        if (n == 0)
            settings_remove(s, "processes", "widths");
        else
            settings_set_list(s, "processes", "widths", items, n);
    }
    if (window_w != settings_get_int(s, "window", "width", WINDOW_W_DEFAULT))
        settings_set_int(s, "window", "width", window_w);
    if (window_h != settings_get_int(s, "window", "height", WINDOW_H_DEFAULT))
        settings_set_int(s, "window", "height", window_h);
    if (settings_dirty(s)) {
        int err = settings_save(s);
        if (err < 0)
            printf("taskmgr: the settings could not be saved: %s\n", error_name(err));
    }
}

void app_quit(void)
{
    if (app.kui == NULL)
        return;
    if (!app.scene) {
        remember_size();
        save_settings(prefs);
    } else {
        scene_note("quit");
    }
    kui_quit(app.kui, 0);
}

/* ---------------------------------------------------------------- keys -- */

static void filter_changed(void)
{
    app_set_page(PAGE_PROCESSES);       /* the search is for programs */
    processes_refresh_view();
}

/* The search box's text: only printable ASCII is kept (program names are
 * ASCII; the filter compares bytes). */
static void set_filter(const char *text, size_t length)
{
    char clean[FILTER_MAX];
    size_t n = 0;
    for (size_t i = 0; i < length && n + 1 < sizeof clean; i++)
        if ((unsigned char)text[i] >= 0x20 && (unsigned char)text[i] < 0x7F)
            clean[n++] = text[i];
    clean[n] = '\0';
    if (strcmp(clean, app.filter) == 0)
        return;
    memcpy(app.filter, clean, n + 1);
    filter_changed();
}

/* The Menu key / Shift+F10 with the keyboard on no list: the page's
 * menu, where the keyboard's subject is. */
static void open_keyboard_menu(void)
{
    kui_ui *ui = kui_app_ui(app.kui);
    struct gfx_rect r;
    if (app.page == PAGE_PROCESSES) {
        const struct proc_row *row = processes_selected();
        kui_id list = processes_list_id();
        if (row != NULL &&
            kui_rect_of(ui, kui_child_id(list, kui_key_n("pid", (uint64_t)row->pid)), &r)) {
            app_open_menu(MENU_PROCESS, r.x + 24, r.y + r.h);
            return;
        }
        if (!kui_rect_of(ui, list, &r))
            r = gfx_rect_make(0, 0, 0, 0);
        app_open_menu(row != NULL ? MENU_PROCESS : MENU_COLUMNS, r.x + 24, r.y);
    } else if (app.page == PAGE_PERFORMANCE) {
        static const char *const page[] = { "tm", "body", "content", "page" };
        if (!kui_rect_of(ui, view_id(page, 4), &r))
            r = gfx_rect_make(0, 0, 0, 0);
        app_open_menu(MENU_GRAPH, r.x + r.w / 2, r.y + r.h / 3);
    }
}

static void keys(const struct kui_msg *m)
{
    if (m->what == KUI_WHAT_TEXT) {
        /* Type to search, as in Windows: a letter or digit starts a search
         * of the programs (not on the Services and Startup apps pages,
         * not while a dialog is open). */
        if (dialog_open_kind() != DIALOG_NONE || app.page == PAGE_SERVICES ||
            app.page == PAGE_STARTUP || m->text == NULL || m->text_len == 0)
            return;
        char text[FILTER_MAX];
        size_t n = strlen(app.filter);
        memcpy(text, app.filter, n);
        for (uint32_t i = 0; i < m->text_len && n + 1 < sizeof text; i++)
            text[n++] = m->text[i];
        set_filter(text, n);
        app_focus_later(view_search_id());
        return;
    }
    if (m->what != KUI_WHAT_KEY)
        return;
    int32_t key = (int32_t)m->value;
    uint32_t mods = (uint32_t)m->last;
    bool ctrl = (mods & KUI_MOD_CTRL) != 0;
    bool alt = (mods & KUI_MOD_ALT) != 0;
    bool shift = (mods & KUI_MOD_SHIFT) != 0;

    if (alt && key == KUI_KEY_F4) {
        app_quit();
        return;
    }
    if (dialog_open_kind() != DIALOG_NONE || app.menu != MENU_NONE)
        return;                         /* their keys are kui's */
    if (key == KUI_KEY_MENU || (shift && key == KUI_KEY_F10)) {
        open_keyboard_menu();
        return;
    }
    if (ctrl && key == KUI_KEY_TAB) {   /* Ctrl+Tab / Ctrl+Shift+Tab: next page */
        app_set_page((enum page)((app.page + (shift ? PAGE_COUNT - 1 : 1)) % PAGE_COUNT));
        return;
    }
    if (ctrl && !shift && !alt && key >= '1' && key < '1' + PAGE_COUNT) {
        app_set_page((enum page)(key - '1'));
        return;
    }
    bool used = false;
    switch (app.page) {
    case PAGE_PROCESSES:   used = processes_key(key, mods); break;
    case PAGE_PERFORMANCE: used = performance_key(key, mods); break;
    case PAGE_SERVICES:    used = services_key(key, mods); break;
    case PAGE_STARTUP:     used = startup_key(key, mods); break;
    case PAGE_SETTINGS:    break;
    case PAGE_COUNT:       break;
    }
    if (used)
        return;
    if (key == KUI_KEY_ESCAPE && mods == 0) {
        if (app.filter[0] != '\0')
            set_filter("", 0);
        else if (app.standalone)
            app_quit();                 /* from the console, Esc leaves */
    }
}

/* The window's commands: their keys work wherever the keyboard is, and
 * agents find them in the meaning tree (kui_command). */
void commands_view(kui_ui *ui)
{
    kui_command(ui, KUI_KEY("refresh"), .name = "Update now", .msg = MSG_REFRESH,
                .shortcut = KUI_SHORTCUT(0, KUI_KEY_F5));
    kui_command(ui, KUI_KEY("find"), .name = "Search the programs", .msg = MSG_FIND,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'f'));
    kui_command(ui, KUI_KEY("run"), .name = "Run new task", .msg = MSG_RUN_TASK,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'n'));
    kui_command(ui, KUI_KEY("quit"), .name = "Close the Task Manager", .msg = MSG_QUIT,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'q'));
    if (app.page == PAGE_PROCESSES)
        kui_command(ui, KUI_KEY("properties"), .name = "Properties of the selected program",
                    .msg = MSG_PROPERTIES,
                    .shortcut = KUI_SHORTCUT(KUI_MOD_ALT, KUI_KEY_ENTER));
}

/* -------------------------------------------------------------- update -- */

static void update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)a;
    (void)state;
    (void)user;
    switch (m->msg) {
    case MSG_CLOSE:
    case MSG_QUIT:
        app_quit();
        return;
    case MSG_KEYS:
        keys(m);
        return;
    case MSG_SAMPLE:
        if (m->value != app.sample_timer)   /* a stopped timer's last one */
            return;
        take_sample();
        if (sample_every == 0)          /* the one-off first: now the rhythm */
            sampling_rhythm();
        return;
    case MSG_SOON:
        app.soon_timer = 0;
        take_sample();
        return;
    case MSG_MESSAGE_END:
        if (m->value == app.message_timer) {
            app.message_timer = 0;
            app.message[0] = '\0';
        }
        return;
    case MSG_MESSAGE_CLOSE:
        timer_stop(&app.message_timer);
        app.message[0] = '\0';
        return;
    case MSG_REAP:
        reap_children();
        return;
    case MSG_STARTUP_POLL:
        if (app.page == PAGE_STARTUP)
            startup_page_poll();
        return;
    case MSG_FOCUS_LATER:
        focus_now();
        return;
    case MSG_FIND:
        app_focus_later(view_search_id());
        return;
    case MSG_RUN_TASK:
        if (app.root_task)
            app_message(true, "Run new task is " ROOT_TASK_NOT_HERE ".");
        else if (dialog_open_kind() == DIALOG_NONE)
            dialog_run_task();
        return;
    case MSG_PROPERTIES:
        if (app.page == PAGE_PROCESSES)
            app_do_action(ACT_PROPERTIES);
        return;
    case MSG_SEARCH:
        if (m->text != NULL)
            set_filter(m->text, m->text_len);
        else if (m->text_len == 0)
            set_filter("", 0);
        if (m->value == KUI_EDIT_SUBMIT)
            app_focus_later(processes_list_id());   /* on to the table */
        return;
    case MSG_NAV_MENU:
        app.nav_expanded = !app.nav_expanded;
        return;
    case MSG_END_TASK:
        app_do_action(ACT_END_TASK);
        return;
    case MSG_ROOT_RUN:
        /* The root dialog's answer (kui: KUI_WHAT_CHOSEN, .last the
         * request, .value the status); only ours, from kui itself. */
        if (m->what == KUI_WHAT_CHOSEN && m->source == KUI_SOURCE_PROGRAM &&
            app.root_request > 0 && m->last == app.root_request)
            app_root_run_answer((int)m->value);
        return;
    case MSG_BODY_SIZE:
        if (m->what == KUI_WHAT_SIZE) {
            uint32_t scale = kui_scale(kui_app_ui(app.kui));
            if (scale == 0)
                scale = 100;
            app.body_w = (int32_t)(m->value * 100 / scale);
            app.body_h = (int32_t)(m->last * 100 / scale);
        }
        return;
    default:
        break;
    }
    if (m->msg >= MSG_PAGE_0 && m->msg < MSG_PAGE_0 + PAGE_COUNT) {
        app_set_page((enum page)(m->msg - MSG_PAGE_0));
        return;
    }
    if (menus_update(m) || dialog_update(m) || processes_update(m) || performance_update(m) ||
        services_update(m) || startup_update(m) || settings_update(m))
        return;
}

/* --------------------------------------------------------------- the app -- */

/* The cards of the Performance page: kui's list item with the corners
 * of today's cards (8 points) and the accent's tint when chosen. */
static const struct kui_setter perf_card[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 8),
};

static int setup(kui_app *a, void *user)
{
    (void)user;
    app.kui = a;
    kui_ui *ui = kui_app_ui(a);
    int r = view_templates(ui);
    if (r < 0)
        return r;
    r = kui_class_add(ui, "perf-card", perf_card, sizeof perf_card / sizeof perf_card[0]);
    if (r < 0)
        return r;
    if (!app.scene) {
        /* The first rates need a second sample: it comes after a second,
         * whatever the speed (even paused, the first numbers are real). */
        app.sample_timer = timer_start(MSG_SAMPLE, FIRST_SAMPLE_MS, false);
        sample_every = 0;
        services_set_active(app.page == PAGE_SERVICES);
        if (app.page == PAGE_STARTUP) {
            startup_page_load();
            app.startup_timer = timer_start(MSG_STARTUP_POLL, STARTUP_POLL_MS, true);
        }
    }
    return 0;
}

struct kui_app_def taskmgr_app_def(int32_t width, int32_t height)
{
    return (struct kui_app_def){
        .size = sizeof(struct kui_app_def), .title = "Task Manager", .icon = "taskmgr",
        .width = width, .height = height, .resizable = true,
        .view = taskmgr_view, .update = update, .close_msg = MSG_CLOSE, .keys_msg = MSG_KEYS,
        .setup = setup, .max_elements = 8192,
    };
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
    if (argc == 2 && strcmp(argv[1], "--json") == 0)
        return taskmgr_json_cli();
    if ((argc == 2 && strcmp(argv[1], "--services") == 0) ||
        (argc == 4 && strcmp(argv[1], "--service") == 0)) {
        int code = services_cli(argc, argv);
        if (code != 2)
            return code;
    }
    if (argc > 1) {
        printf("usage: taskmgr              open the Task Manager\n"
               "       taskmgr --selftest [--golden-out DIR]\n"
               "                            check its calculations, its window and its\n"
               "                            pictures\n"
               "       taskmgr --kernel-threads   the kernel's threads (as on the "
               "Processes page)\n"
               "       taskmgr --json       what the Task Manager sees, for programs and "
               "agents\n"
               "       taskmgr --services   list the services (as the Services page)\n"
               "       taskmgr --service start|stop|restart NAME\n");
        return 2;
    }

    memset(&app, 0, sizeof app);
    app.self_pid = getpid();
    app.root_task = process_is_root_task() != 0;
    app.standalone = wm_standalone();
    app.focus_header = -1;
    struct account_entry me;
    if (identity(&me) == 0) {
        app.our_uid = me.uid;
        app.our_uid_known = true;
    } else {
        app.our_uid = UINT32_MAX;       /* nothing is "yours" */
    }
    prefs = settings_open("taskmgr");   /* NULL: the defaults */
    load_settings(prefs);
    monitor_identify_cpu(&app.monitor);
    monitor_load_accounts();
    take_sample();                      /* the list at once; % after a second */

    struct kui_app_def def = taskmgr_app_def(window_w, window_h);
    int code = kui_run_app(&def);
    if (code < 0 && (window_w != WINDOW_W_DEFAULT || window_h != WINDOW_H_DEFAULT)) {
        def = taskmgr_app_def(WINDOW_W_DEFAULT, WINDOW_H_DEFAULT);
        code = kui_run_app(&def);       /* a remembered size the screen refuses */
    }
    app.kui = NULL;                     /* freed by kui_run_app */
    services_set_active(false);
    settings_close(prefs);
    prefs = NULL;
    if (code < 0) {
        printf("taskmgr: can't open a window: %s\n", error_name(code));
        return 1;
    }
    return code;
}
