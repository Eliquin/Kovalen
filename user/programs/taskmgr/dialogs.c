/*
 * dialogs.c - the two boxes the Task Manager shows over its window:
 *
 *   "End spin?"        the confirmation before a program (or a program
 *                      and everything it started) is ended - ending is
 *                      final, whatever it had not saved is lost;
 *   Properties         everything known about one program: its file,
 *                      command line, folder, account, start time, CPU
 *                      time, memory (private and shared), threads,
 *                      handles. It follows the program while it is open:
 *                      the numbers change with every sample, and when the
 *                      program ends the box says so instead of vanishing.
 *
 *   "Stop sessionk?"   before stopping or restarting a service the boot or
 *                      the session rests on (critical, the session's, the
 *                      accounts'): initk does it at once;
 *   Add a startup app  a command line to type (startup_page.c checks it).
 *
 * All are modal: while one is open it takes every key and click, and the
 * window behind is dimmed (look_dim). Enter does the obvious thing (End /
 * Close), Esc cancels. The ending itself is main.c's (app_end_programs),
 * so the rules live in one place.
 *
 * Where the facts come from: the process table (SYS_PROCESS_LIST, via the
 * monitor) for what changes every second, and SYS_STATS' STATS_PROCESS
 * for the rest (path, command line, working folder, shared memory) -
 * asked when the box opens and again at each sample while it is open.
 */
#include "taskmgr.h"

enum dialog_kind { DIALOG_NONE, DIALOG_END, DIALOG_PROPERTIES, DIALOG_SERVICE, DIALOG_ADD };

#define END_LIST_MAX     PROCESS_LIST_MAX
#define DIALOG_END_W     460
#define PROPS_W          560
#define LINE_H           21
#define LABEL_W          150

static struct {
    enum dialog_kind kind;
    int      hover;                 /* 1 = main button, 2 = second, 0 none */
    /* End: what to end, children first (process_tree's order). */
    int64_t  pids[END_LIST_MAX];
    size_t   count;
    bool     tree;
    char     name[PROGRAM_NAME_MAX];
    /* Properties. */
    int64_t  pid;
    struct process_details details;
    bool     have_details;
    struct proc_row row;            /* the last row seen for it            */
    bool     gone;                  /* no longer in the process table      */
    /* Service. */
    enum service_action action;
    char     service[INIT_SERVICE_NAME_SIZE];
    uint8_t  service_flags;
    /* Add a startup app. */
    char     command[STARTUP_COMMAND_MAX];
    size_t   command_length;
    char     problem[160];          /* why the last try was refused         */
} dlg;

bool dialog_is_open(void)
{
    return dlg.kind != DIALOG_NONE;
}

void dialog_close(void)
{
    if (dlg.kind == DIALOG_NONE)
        return;
    dlg.kind = DIALOG_NONE;
    app_invalidate(DIRTY_ALL);
}

static const struct proc_row *row_of(int64_t pid)
{
    const struct monitor *m = &app.monitor;
    for (size_t i = 0; i < m->row_count; i++)
        if (m->rows[i].pid == pid)
            return &m->rows[i];
    return NULL;
}

/* ------------------------------------------------------------ End task -- */

void dialog_confirm_end(int64_t pid, bool tree)
{
    const struct proc_row *row = row_of(pid);
    if (row == NULL)
        return;
    if (row->finished) {
        app_message(false, "%s has already ended.", row->name);
        return;
    }
    const struct monitor *m = &app.monitor;
    if (tree) {
        dlg.count = process_tree(m->rows, m->row_count, pid, dlg.pids, END_LIST_MAX);
    } else {
        dlg.pids[0] = pid;
        dlg.count = 1;
    }
    if (dlg.count == 0)
        return;
    dlg.tree = tree && dlg.count > 1;
    strlcpy(dlg.name, row->name, sizeof dlg.name);
    dlg.kind = DIALOG_END;
    dlg.hover = 0;
    app_invalidate(DIRTY_ALL);
}

/* ------------------------------------------------------------ services -- */

void dialog_confirm_service(enum service_action a, const struct service_row *row)
{
    dlg.action = a;
    strlcpy(dlg.service, row->name, sizeof dlg.service);
    dlg.service_flags = row->flags;
    dlg.kind = DIALOG_SERVICE;
    dlg.hover = 0;
    app_invalidate(DIRTY_ALL);
}

void dialog_add_startup(void)
{
    dlg.command[0] = '\0';
    dlg.command_length = 0;
    dlg.problem[0] = '\0';
    dlg.kind = DIALOG_ADD;
    dlg.hover = 0;
    app_invalidate(DIRTY_ALL);
}

/* ---------------------------------------------------------- Properties -- */

static void fetch_details(void)
{
    dlg.have_details = process_details(dlg.pid, &dlg.details) == 0;
    if (dlg.have_details) {
        dlg.details.path[sizeof dlg.details.path - 1] = '\0';
        dlg.details.command_line[sizeof dlg.details.command_line - 1] = '\0';
        dlg.details.cwd[sizeof dlg.details.cwd - 1] = '\0';
    }
}

void dialog_properties(int64_t pid)
{
    const struct proc_row *row = row_of(pid);
    if (row == NULL)
        return;
    dlg.pid = pid;
    dlg.row = *row;
    dlg.gone = false;
    fetch_details();
    dlg.kind = DIALOG_PROPERTIES;
    dlg.hover = 0;
    app_invalidate(DIRTY_ALL);
}

void dialog_refresh(void)
{
    if (dlg.kind != DIALOG_PROPERTIES)
        return;
    const struct proc_row *row = row_of(dlg.pid);
    if (row == NULL) {
        dlg.gone = true;                /* keep the last facts on screen */
    } else {
        dlg.row = *row;
        struct process_details keep = dlg.details;
        bool had = dlg.have_details;
        fetch_details();
        if (!dlg.have_details && had) { /* ended between the two calls */
            dlg.details = keep;
            dlg.have_details = true;
        }
    }
    app_invalidate(DIRTY_ALL);
}

/* The facts as label / value pairs (for the box and for Copy). Returns
 * how many; each value is written into its own buffer in `values`. */
#define FACTS_MAX 20    /* every FACT below that can show at once */
struct fact {
    const char *label;
    char        value[PROCESS_DETAIL_TEXT_MAX];
};

static size_t collect_facts(struct fact *f)
{
    const struct proc_row *r = &dlg.row;
    const struct process_details *d = dlg.have_details ? &dlg.details : NULL;
    size_t n = 0;
    char a[48], b[48];
#define FACT(lbl, ...) do {                                                   \
        f[n].label = (lbl);                                                  \
        snprintf(f[n].value, sizeof f[n].value, __VA_ARGS__);                \
        n++;                                                                 \
    } while (0)

    FACT("Name", "%s", r->name);
    FACT("Process ID", "%ld", (long)r->pid);
    const struct proc_row *parent = r->parent_pid != 0 ? row_of(r->parent_pid) : NULL;
    if (r->parent_pid == 0)
        FACT("Started by", "the kernel (or its parent has ended)");
    else
        FACT("Started by", "%s (PID %ld)", parent != NULL ? parent->name : "a program",
             (long)r->parent_pid);
    if (dlg.gone) {
        FACT("Status", "Ended - no longer in the process list");
    } else {
        char status[80];
        format_status(r, status, sizeof status);
        FACT("Status", "%s%s", status,
             (r->flags & PROCESS_ENTRY_FOREGROUND) ? " - has the keyboard" : "");
    }
    FACT("User", "%s (uid %u)", r->user != NULL && r->user[0] ? r->user : "?", r->uid);
    FACT("File", "%s", d != NULL && d->path[0] ? d->path : "unknown");
    FACT("Command line", "%s%s", d != NULL ? d->command_line : "unknown",
         d != NULL && (d->flags & PROCESS_DETAIL_CUT) ? " ..." : "");
    if (d != NULL && (d->flags & PROCESS_DETAIL_CWD_HIDDEN))
        FACT("Working folder", "(another account's - only it and root may see)");
    else
        FACT("Working folder", "%s", d != NULL && d->cwd[0] ? d->cwd : "unknown");
    /* When: the clock time is now minus the program's age. */
    uint64_t now_ms = uptime_ms();
    uint64_t age_s = now_ms > r->start_ms ? (now_ms - r->start_ms) / 1000 : 0;
    int64_t now_unix = 0;
    unix_time(&now_unix);
    format_clock(now_unix - (int64_t)age_s, a, sizeof a);
    format_duration(age_s, b, sizeof b);
    FACT("Started", "%s (%s ago)", a, b);
    format_cpu_time(r->cpu_time_ms, a, sizeof a);
    format_permille(r->cpu_permille, b, sizeof b);
    FACT("CPU time", "%s  -  %s of the machine now", a, b);
    format_bytes(r->memory_bytes, a, sizeof a);
    FACT("Memory", "%s private (its code, stack and heap)", a);
    if (d != NULL) {
        format_bytes(d->shared_bytes, a, sizeof a);
        FACT("Shared memory", "%s (window pictures...); %lu memory regions in all", a,
             (unsigned long)d->regions);
    }
    if (d != NULL && !(d->flags & PROCESS_DETAIL_IO_HIDDEN)) {
        format_bytes(d->file_read_bytes, a, sizeof a);
        format_bytes(d->file_written_bytes, b, sizeof b);
        FACT("Files", "%s read, %s written", a, b);
        format_bytes(d->net_received_bytes, a, sizeof a);
        format_bytes(d->net_sent_bytes, b, sizeof b);
        FACT("Network", "%s received, %s sent", a, b);
    } else if (d != NULL) {
        FACT("Files, network", "%s", "another account's program: not shown");
    }
    FACT("Threads, handles", "%u thread%s, %u handle%s", r->threads, r->threads == 1 ? "" : "s",
         r->handles, r->handles == 1 ? "" : "s");
    if (d != NULL)
        FACT("Runs in", "%s; loaded from %s",
             (d->flags & PROCESS_DETAIL_TERMINAL) ? "a terminal window" : "the desktop/console",
             (d->flags & PROCESS_DETAIL_SYSTEM) ? "the boot image (/bin)" : "a disk");
    if (d != NULL && d->children > 0)
        FACT("Started programs", "%u still in the list", d->children);
#undef FACT
    return n;
}

size_t process_summary_text(int64_t pid, char *out, size_t size)
{
    /* The same facts as the Properties box, as plain text lines. Uses the
     * box's state, so it saves and restores it. */
    enum dialog_kind kind = dlg.kind;
    int64_t saved_pid = dlg.pid;
    struct proc_row saved_row = dlg.row;
    struct process_details saved_details = dlg.details;
    bool saved_have = dlg.have_details, saved_gone = dlg.gone;
    size_t used = 0;
    const struct proc_row *row = row_of(pid);
    if (row != NULL && size > 0) {
        dlg.pid = pid;
        dlg.row = *row;
        dlg.gone = false;
        fetch_details();
        static struct fact facts[FACTS_MAX];
        size_t n = collect_facts(facts);
        out[0] = '\0';
        for (size_t i = 0; i < n && used + 1 < size; i++)
            used += (size_t)snprintf(out + used, size - used, "%s: %s\n", facts[i].label,
                                     facts[i].value);
        if (used >= size)
            used = size - 1;
    }
    dlg.kind = kind;
    dlg.pid = saved_pid;
    dlg.row = saved_row;
    dlg.details = saved_details;
    dlg.have_details = saved_have;
    dlg.gone = saved_gone;
    return used;
}

/* ------------------------------------------------------------- layout -- */

struct dialog_rects {
    struct gfx_rect box, primary, secondary;
};

static int32_t end_height(void)
{
    return dlg.tree ? 250 : 190;
}

static size_t props_lines(void)
{
    static struct fact facts[FACTS_MAX];
    return collect_facts(facts);
}

static void dialog_layout(const struct layout *l, struct dialog_rects *d)
{
    int32_t w, h;
    if (dlg.kind == DIALOG_END) {
        w = DIALOG_END_W;
        h = end_height();
    } else if (dlg.kind == DIALOG_SERVICE) {
        w = DIALOG_END_W;
        h = 210;
    } else if (dlg.kind == DIALOG_ADD) {
        w = PROPS_W;
        h = 250;
    } else {
        w = PROPS_W;
        h = 70 + (int32_t)props_lines() * LINE_H + 64;
    }
    if (w > l->all.w - 32)
        w = l->all.w - 32;
    if (h > l->all.h - 16)
        h = l->all.h - 16;
    d->box = gfx_rect_make((l->all.w - w) / 2, (l->all.h - h) / 2, w, h);
    int32_t bw = (w - 24 * 2 - 8) / 2 < 150 ? (w - 24 * 2 - 8) / 2 : 150;
    d->secondary = gfx_rect_make(d->box.x + w - 24 - bw, d->box.y + h - 24 - 32, bw, 32);
    d->primary = gfx_rect_make(d->secondary.x - 8 - bw, d->secondary.y, bw, 32);
}

/* ------------------------------------------------------------ drawing -- */

static void draw_end(struct gfx_surface *s, const struct dialog_rects *d)
{
    char title[PROGRAM_NAME_MAX + 48];
    if (dlg.tree)
        snprintf(title, sizeof title, "End %s and what it started?", dlg.name);
    else
        snprintf(title, sizeof title, "End %s?", dlg.name);
    int32_t y = look_dialog(s, d->box, title);
    int64_t pid = dlg.pids[dlg.count - 1];  /* the root is last */
    char text[320];
    bool desktop = false, self = false;
    for (size_t i = 0; i < dlg.count; i++) {
        const struct proc_row *r = row_of(dlg.pids[i]);
        if (r != NULL && strcmp(r->name, "desktop") == 0)
            desktop = true;
        if (dlg.pids[i] == app.self_pid)
            self = true;
    }
    if (dlg.tree)
        snprintf(text, sizeof text, "%zu programs end at once, the ones it started first: "
                 "anything they have not saved is lost.%s%s", dlg.count,
                 desktop ? " The desktop starts again afterwards." : "",
                 self ? " The Task Manager is one of them: it closes last." : "");
    else if (pid == app.self_pid)
        snprintf(text, sizeof text, "This is the Task Manager itself (PID %ld). It will close.",
                 (long)pid);
    else if (desktop)
        snprintf(text, sizeof text, "The desktop (PID %ld) and all its windows close%s, then "
                 "the desktop starts again. Open programs lose unsaved work.",
                 (long)pid, wm_standalone() ? "" : " - this one too");
    else
        snprintf(text, sizeof text, "PID %ld ends at once. Anything it has not saved is lost.",
                 (long)pid);
    int32_t used = gfx_draw_text_wrapped(s, fonts.normal,
                                         gfx_rect_make(d->box.x + 24, y + 8, d->box.w - 48, 60),
                                         text, GFX_ALIGN_LEFT, COLOR_TEXT_2);
    if (dlg.tree) {
        /* The programs, by name: what exactly is about to end. */
        char list[240];
        size_t n = 0;
        list[0] = '\0';
        for (size_t i = 0; i < dlg.count && n + 1 < sizeof list; i++) {
            const struct proc_row *r = row_of(dlg.pids[i]);
            n += (size_t)snprintf(list + n, sizeof list - n, "%s%s (%ld)", i ? ", " : "",
                                  r != NULL ? r->name : "?", (long)dlg.pids[i]);
        }
        if (n >= sizeof list)
            strlcpy(list + sizeof list - 5, "...", 5);
        gfx_draw_text_wrapped(s, fonts.small,
                              gfx_rect_make(d->box.x + 24, y + 16 + used, d->box.w - 48,
                                            d->primary.y - (y + 16 + used) - 8),
                              list, GFX_ALIGN_LEFT, COLOR_TEXT_3);
    }
    look_button(s, d->primary, dlg.tree ? "End all" : "End process", LOOK_BUTTON_DANGER,
                dlg.hover == 1 ? LOOK_HOT : 0);
    look_button(s, d->secondary, "Cancel", LOOK_BUTTON_NORMAL, dlg.hover == 2 ? LOOK_HOT : 0);
}

static void draw_properties(struct gfx_surface *s, const struct dialog_rects *d)
{
    char title[PROGRAM_NAME_MAX + 24];
    snprintf(title, sizeof title, "%s - Properties", dlg.row.name);
    int32_t y = look_dialog(s, d->box, title) + 6;
    static struct fact facts[FACTS_MAX];
    size_t n = collect_facts(facts);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, gfx_rect_make(d->box.x, y, d->box.w,
                                                      d->primary.y - 8 - y));
    int32_t label_w = d->box.w > 420 ? LABEL_W : d->box.w / 3;
    for (size_t i = 0; i < n; i++) {
        int32_t ly = y + (int32_t)i * LINE_H;
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d->box.x + 24, ly, label_w, LINE_H),
                         facts[i].label, GFX_ALIGN_LEFT, COLOR_TEXT_2);
        gfx_draw_text_in(s, fonts.normal,
                         gfx_rect_make(d->box.x + 24 + label_w, ly, d->box.w - 48 - label_w,
                                       LINE_H),
                         facts[i].value, GFX_ALIGN_LEFT,
                         dlg.gone && i == 3 ? COLOR_DANGER : COLOR_TEXT);
    }
    s->clip = saved;
    look_button(s, d->primary, "Copy", LOOK_BUTTON_NORMAL, dlg.hover == 1 ? LOOK_HOT : 0);
    look_button(s, d->secondary, "Close", LOOK_BUTTON_PRIMARY, dlg.hover == 2 ? LOOK_HOT : 0);
}

static void draw_service(struct gfx_surface *s, const struct dialog_rects *d)
{
    const char *verb = service_action_verb(dlg.action);
    char title[INIT_SERVICE_NAME_SIZE + 24];
    snprintf(title, sizeof title, "%c%s %s?", verb[0] - 'a' + 'A', verb + 1, dlg.service);
    int32_t y = look_dialog(s, d->box, title);
    char text[360];
    if (dlg.service_flags & INIT_SERVICE_SESSION)
        snprintf(text, sizeof text, "%s runs the login screen and the desktop. Stopping it "
                 "ends the session: every open program closes and unsaved work is lost.",
                 dlg.service);
    else if (dlg.service_flags & INIT_SERVICE_ACCOUNTS)
        snprintf(text, sizeof text, "%s checks every password. While it is not running "
                 "nobody can log in or unlock the screen.", dlg.service);
    else
        snprintf(text, sizeof text, "%s is critical: if it can't come back, the system opens "
                 "the rescue console.", dlg.service);
    gfx_draw_text_wrapped(s, fonts.normal,
                          gfx_rect_make(d->box.x + 24, y + 8, d->box.w - 48,
                                        d->primary.y - y - 16),
                          text, GFX_ALIGN_LEFT, COLOR_TEXT_2);
    char label[24];
    snprintf(label, sizeof label, "%c%s", verb[0] - 'a' + 'A', verb + 1);
    look_button(s, d->primary, label, LOOK_BUTTON_DANGER, dlg.hover == 1 ? LOOK_HOT : 0);
    look_button(s, d->secondary, "Cancel", LOOK_BUTTON_NORMAL, dlg.hover == 2 ? LOOK_HOT : 0);
}

static void draw_add(struct gfx_surface *s, const struct dialog_rects *d)
{
    int32_t y = look_dialog(s, d->box, "Add a startup app");
    gfx_draw_text_wrapped(s, fonts.normal,
                          gfx_rect_make(d->box.x + 24, y + 4, d->box.w - 48, 40),
                          "The program and its arguments, as in a terminal: \"notepad "
                          "/home/you/todo.txt\". Only programs Kovalen trusts can start.",
                          GFX_ALIGN_LEFT, COLOR_TEXT_2);
    struct gfx_rect field = gfx_rect_make(d->box.x + 24, y + 52, d->box.w - 48, LOOK_FIELD_H);
    look_field(s, field, dlg.command, dlg.command_length, dlg.command_length,
               dlg.command_length, "notepad", LOOK_FOCUS);
    if (dlg.problem[0] != '\0')
        gfx_draw_text_wrapped(s, fonts.normal,
                              gfx_rect_make(d->box.x + 24, field.y + field.h + 8,
                                            d->box.w - 48, d->primary.y - field.y - field.h - 12),
                              dlg.problem, GFX_ALIGN_LEFT, COLOR_DANGER);
    look_button(s, d->primary, "Add", LOOK_BUTTON_PRIMARY, dlg.hover == 1 ? LOOK_HOT : 0);
    look_button(s, d->secondary, "Cancel", LOOK_BUTTON_NORMAL, dlg.hover == 2 ? LOOK_HOT : 0);
}

void dialog_draw(struct gfx_surface *s, const struct layout *l)
{
    if (dlg.kind == DIALOG_NONE)
        return;
    gfx_reset_clip(s);
    look_dim(s, l->all);
    struct dialog_rects d;
    dialog_layout(l, &d);
    if (dlg.kind == DIALOG_END)
        draw_end(s, &d);
    else if (dlg.kind == DIALOG_SERVICE)
        draw_service(s, &d);
    else if (dlg.kind == DIALOG_ADD)
        draw_add(s, &d);
    else
        draw_properties(s, &d);
}

/* -------------------------------------------------------------- input -- */

static void copy_properties(void)
{
    static char text[2048];
    size_t length = process_summary_text(dlg.pid, text, sizeof text);
    if (length == 0) {
        /* Gone from the list: copy what the box still shows. */
        static struct fact facts[FACTS_MAX];
        size_t n = collect_facts(facts);
        for (size_t i = 0; i < n && length + 1 < sizeof text; i++)
            length += (size_t)snprintf(text + length, sizeof text - length, "%s: %s\n",
                                       facts[i].label, facts[i].value);
        if (length >= sizeof text)
            length = sizeof text - 1;
    }
    int err = clipboard_put_text(text, length);
    if (err < 0)
        app_message(true, "Could not copy: %s.", error_name(-err));
    else
        app_message(false, "The properties of %s were copied.", dlg.row.name);
}

static void primary(void)
{
    if (dlg.kind == DIALOG_END) {
        dlg.kind = DIALOG_NONE;
        app_invalidate(DIRTY_ALL);
        app_end_programs(dlg.pids, dlg.count, dlg.name);
    } else if (dlg.kind == DIALOG_SERVICE) {
        dlg.kind = DIALOG_NONE;
        app_invalidate(DIRTY_ALL);
        services_send(dlg.action, dlg.service);
    } else if (dlg.kind == DIALOG_ADD) {
        char why[sizeof dlg.problem];
        if (startup_add_command(dlg.command, why, sizeof why) == 0) {
            dlg.kind = DIALOG_NONE;
        } else {
            snprintf(dlg.problem, sizeof dlg.problem, "Can't add it: %s.", why);
        }
        app_invalidate(DIRTY_ALL);
    } else {
        copy_properties();
    }
}

void dialog_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    bool ctrl = (e->modifiers & MOD_CTRL) != 0;
    if (dlg.kind == DIALOG_ADD && e->key != KEY_ESCAPE && e->key != KEY_ENTER &&
        e->key != KEY_KP_ENTER) {
        /* The text field: plain ASCII (program names and paths), one byte
         * per character so Backspace is trivially right. */
        if (e->key == KEY_BACKSPACE) {
            if (dlg.command_length > 0)
                dlg.command[--dlg.command_length] = '\0';
        } else if (e->codepoint >= 0x20 && e->codepoint < 0x7F &&
                   !(e->modifiers & (MOD_CTRL | MOD_ALT)) &&
                   dlg.command_length + 1 < sizeof dlg.command) {
            dlg.command[dlg.command_length++] = (char)e->codepoint;
            dlg.command[dlg.command_length] = '\0';
        } else {
            return;
        }
        dlg.problem[0] = '\0';
        app_invalidate(DIRTY_ALL);
        return;
    }
    switch (e->key) {
    case KEY_ESCAPE:
        dialog_close();
        return;
    case KEY_ENTER:
    case KEY_KP_ENTER:
        if (dlg.kind == DIALOG_END || dlg.kind == DIALOG_SERVICE || dlg.kind == DIALOG_ADD)
            primary();
        else
            dialog_close();
        return;
    case KEY_C:
        if (ctrl && dlg.kind == DIALOG_PROPERTIES)
            copy_properties();
        return;
    default:
        return;                         /* the dialog takes every key */
    }
}

void dialog_pointer(const struct layout *l, const struct input_event *e)
{
    struct dialog_rects d;
    dialog_layout(l, &d);
    int hover = gfx_rect_contains(d.primary, e->x, e->y) ? 1
              : gfx_rect_contains(d.secondary, e->x, e->y) ? 2 : 0;
    if (hover != dlg.hover) {
        dlg.hover = hover;
        app_invalidate(DIRTY_ALL);
    }
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    if (!pressed)
        return;
    if (hover == 1)
        primary();
    else if (hover == 2)
        dialog_close();
}
