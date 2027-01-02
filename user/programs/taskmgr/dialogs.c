/*
 * dialogs.c - the boxes the Task Manager shows over its window:
 *
 *   "End spin?"        the confirmation before a program (or a program
 *                      and everything it started) is ended - ending is
 *                      final, whatever it had not saved is lost;
 *   Properties         everything known about one program: its file,
 *                      command line, folder, account, start time, CPU
 *                      time, memory (private and shared), threads,
 *                      handles, its memory band (K835) with a button to
 *                      move it between Apps and Background. It follows
 *                      the program while it is open:
 *                      the numbers change with every sample, and when the
 *                      program ends the box says so instead of vanishing.
 *
 *   "Stop sessionk?"   before stopping or restarting a service the boot or
 *                      the session rests on (critical, the session's, the
 *                      accounts'): initk does it at once;
 *   Add a startup app  a command line to type (startup_page.c checks it);
 *                      an agent may fill it in for the person, but Add
 *                      (and Run below) acts only on a command the person
 *                      was shown: an agent's change not drawn yet refuses
 *                      the press (audit 17 review M-3, K1693);
 *   Run new task       a command line to start now, as the person (main.c's
 *                      app_run_command checks it, then the kernel). Its Run
 *                      button is the person's only: starting programs is
 *                      not something an agent does through this window
 *                      (docs/AGENTS.md: its own grants say what it may run).
 *                      "Create this task with administrative privileges"
 *                      (K539, as Windows 11's box) sends it to the
 *                      system's root dialog instead (app_run_command_as_
 *                      root): the person types root's password on the
 *                      kernel's secure screen (K1400), never here; only the boot image's own /bin programs. The
 *                      box is the person's only too.
 *
 * They are kui dialogs: modal, the window behind dimmed, the keyboard in
 * the box (Tab between its controls), Esc cancels. Enter does the obvious
 * thing: End / Stop (the first button has the keys), Add (Enter in the
 * field), Close (the Properties box starts on Close). The ending itself
 * is main.c's (app_end_programs), so the rules live in one place, and the
 * buttons that end or stop something are the person's only
 * (KUI_PERSON_ONLY): an agent can open the box and read it, never press
 * End for them.
 *
 * Where the facts come from: the process table (SYS_PROCESS_LIST, via the
 * monitor) for what changes every second, and SYS_STATS' STATS_PROCESS
 * for the rest (path, command line, working folder, shared memory) -
 * asked when the box opens and again at each sample while it is open.
 */
#include "taskmgr.h"

#define END_LIST_MAX     PROCESS_LIST_MAX
#define DIALOG_END_W     460
#define PROPS_W          560
#define LINE_H           21
#define LABEL_W          150
#define FACTS_MAX        20             /* every fact that can show at once */
#define BAND_ROW_H       40             /* the memory band's control         */

/* What the facts are about: one program, as last seen. */
struct subject {
    int64_t  pid;
    struct proc_row row;            /* the last row seen for it            */
    struct process_details details;
    bool     have_details;
    bool     gone;                  /* no longer in the process table      */
};

struct fact {
    const char *label;
    char        value[PROCESS_DETAIL_TEXT_MAX];
};

static struct {
    enum dialog_kind kind;
    uint32_t generation;            /* a new box is a new layer             */
    /* End: what to end, children first (process_tree's order). */
    int64_t  pids[END_LIST_MAX];
    size_t   count;
    bool     tree;
    char     name[PROGRAM_NAME_MAX];
    /* Properties. */
    struct subject subject;
    /* Service. */
    enum service_action action;
    char     service[INIT_SERVICE_NAME_SIZE];
    uint8_t  service_flags;
    /* Add a startup app. */
    char     command[STARTUP_COMMAND_MAX];
    char     problem[160];          /* why the last try was refused         */
    /* Run new task: "Create this task with administrative privileges"
     * (K539) - through the system's root dialog. */
    bool     as_root;
    /* Audit 17 review M-3 (K1693): an agent changed the command since the
     * box was last drawn. The person's Add or Run then acts on text they
     * never saw: refused until a frame shows it (add_box, run_box). */
    bool     agent_text_unseen;
} dlg;

const char *dialog_command(void)
{
    return dlg.command;
}

const char *dialog_problem(void)
{
    return dlg.problem;
}

void dialog_problem_clear(void)
{
    dlg.problem[0] = '\0';
}

enum dialog_kind dialog_open_kind(void)
{
    return dlg.kind;
}

void dialog_close(void)
{
    dlg.kind = DIALOG_NONE;
}

static kui_id dialog_id(void)
{
    return kui_child_id(app_root_id(), kui_key_n("dialog", dlg.generation));
}

kui_id dialog_default_id(void);

static void opened(enum dialog_kind kind)
{
    dlg.kind = kind;
    dlg.generation++;
    app_close_menu();
    if (kind == DIALOG_PROPERTIES)
        app_focus_later(dialog_default_id());   /* Enter closes it */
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
    opened(DIALOG_END);
}

/* ------------------------------------------------------------ services -- */

void dialog_confirm_service(enum service_action a, const struct service_row *row)
{
    dlg.action = a;
    strlcpy(dlg.service, row->name, sizeof dlg.service);
    dlg.service_flags = row->flags;
    opened(DIALOG_SERVICE);
}

void dialog_add_startup(void)
{
    dlg.command[0] = '\0';
    dlg.problem[0] = '\0';
    dlg.agent_text_unseen = false;
    opened(DIALOG_ADD);
}

void dialog_run_task(void)
{
    /* The last command stays typed, as Windows' box remembers it: running
     * the same program again is one Enter. */
    if (dlg.kind == DIALOG_RUN)
        return;
    dlg.problem[0] = '\0';
    dlg.as_root = false;                /* as root is chosen each time (K539) */
    opened(DIALOG_RUN);
}

/* ---------------------------------------------------------- Properties -- */

static void fetch_details(struct subject *s)
{
    if (app.scene) {
        /* A made-up pid: never the kernel's. What the scene's row says,
         * as the kernel would say it (its file in /bin, its band), so
         * the box and its memory band control can be tested. */
        memset(&s->details, 0, sizeof s->details);
        s->details.pid = s->pid;
        s->details.parent_pid = s->row.parent_pid;
        s->details.uid = s->row.uid;
        snprintf(s->details.path, sizeof s->details.path, "/bin/%s", s->row.name);
        strlcpy(s->details.command_line, s->row.name, sizeof s->details.command_line);
        s->details.flags = (s->row.finished ? PROCESS_DETAIL_FINISHED : 0) |
                           ((uint32_t)(s->row.band & 3u) << PROCESS_DETAIL_BAND_SHIFT);
        s->have_details = s->row.band_known;
        return;
    }
    s->have_details = process_details(s->pid, &s->details) == 0;
    if (s->have_details) {
        /* The kernel's strings, ended here whatever it sent. */
        s->details.path[sizeof s->details.path - 1] = '\0';
        s->details.command_line[sizeof s->details.command_line - 1] = '\0';
        s->details.cwd[sizeof s->details.cwd - 1] = '\0';
    }
}

/* A subject for pid as it is now; false if it is not in the table. */
static bool subject_of(int64_t pid, struct subject *s)
{
    const struct proc_row *row = row_of(pid);
    if (row == NULL)
        return false;
    memset(s, 0, sizeof *s);
    s->pid = pid;
    s->row = *row;
    fetch_details(s);
    return true;
}

void dialog_properties(int64_t pid)
{
    if (!subject_of(pid, &dlg.subject))
        return;
    opened(DIALOG_PROPERTIES);
}

void dialog_refresh(void)
{
    if (dlg.kind != DIALOG_PROPERTIES)
        return;
    struct subject *s = &dlg.subject;
    const struct proc_row *row = row_of(s->pid);
    if (row == NULL) {
        s->gone = true;                 /* keep the last facts on screen */
        return;
    }
    s->row = *row;
    struct process_details keep = s->details;
    bool had = s->have_details;
    fetch_details(s);
    if (!s->have_details && had) {      /* ended between the two calls */
        s->details = keep;
        s->have_details = true;
    }
}

/* The facts as label / value pairs (for the box and for Copy). Returns
 * how many (at most FACTS_MAX). */
static size_t collect_facts(const struct subject *s, struct fact *f)
{
    const struct proc_row *r = &s->row;
    const struct process_details *d = s->have_details ? &s->details : NULL;
    size_t n = 0;
    char a[48], b[48];
#define FACT(lbl, ...) do {                                                   \
        if (n < FACTS_MAX) {                                                 \
            f[n].label = (lbl);                                              \
            snprintf(f[n].value, sizeof f[n].value, __VA_ARGS__);            \
            n++;                                                             \
        }                                                                    \
    } while (0)

    FACT("Name", "%s", r->name);
    FACT("Process ID", "%ld", (long)r->pid);
    const struct proc_row *parent = r->parent_pid != 0 ? row_of(r->parent_pid) : NULL;
    if (r->parent_pid == 0)
        FACT("Started by", "the kernel (or its parent has ended)");
    else
        FACT("Started by", "%s (PID %ld)", parent != NULL ? parent->name : "a program",
             (long)r->parent_pid);
    if (s->gone) {
        FACT("Status", "Ended - no longer in the process list");
    } else {
        char status[80];
        format_status(r, status, sizeof status);
        FACT("Status", "%s%s", status,
             (r->flags & PROCESS_ENTRY_FOREGROUND) ? " - has the keyboard" : "");
    }
    FACT("User", "%s (uid %u)", r->user != NULL && r->user[0] ? r->user : "?", r->uid);
    if (d != NULL && (d->flags & PROCESS_DETAIL_COMMAND_HIDDEN)) {
        /* Another account's program (K965): the kernel keeps these. */
        FACT("File", "(another account's - only it and root may see)");
        FACT("Command line", "(another account's - only it and root may see)");
    } else {
        FACT("File", "%s", d != NULL && d->path[0] ? d->path : "unknown");
        FACT("Command line", "%s%s", d != NULL ? d->command_line : "unknown",
             d != NULL && (d->flags & PROCESS_DETAIL_CUT) ? " ..." : "");
    }
    if (d != NULL && (d->flags & PROCESS_DETAIL_CWD_HIDDEN))
        FACT("Working folder", "(another account's - only it and root may see)");
    else
        FACT("Working folder", "%s", d != NULL && d->cwd[0] ? d->cwd : "unknown");
    /* When: the clock time is now minus the program's age. */
    uint64_t now_ms = app_now_ms();
    uint64_t age_s = now_ms > r->start_ms ? (now_ms - r->start_ms) / 1000 : 0;
    int64_t now_unix = app_unix_time();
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
    if (d != NULL) {
        /* K835: who is ended first when RAM runs out. */
        static const char *const meaning[4] = {
            [MEMORY_BAND_SYSTEM]     = "a service: never ended for a program's memory",
            [MEMORY_BAND_FRONT]      = "the app you are using: ended last of all programs",
            [MEMORY_BAND_APPS]       = "ended only after the Background programs",
            [MEMORY_BAND_BACKGROUND] = "among the first ended if memory runs out",
        };
        unsigned band = band_from_detail_flags(d->flags);
        FACT("Memory band", "%s - %s", band_name(band), meaning[band & 3u]);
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

static size_t facts_text(const struct subject *s, char *out, size_t size)
{
    static struct fact facts[FACTS_MAX];
    if (size == 0)
        return 0;
    size_t n = collect_facts(s, facts), used = 0;
    out[0] = '\0';
    for (size_t i = 0; i < n && used + 1 < size; i++)
        used += (size_t)snprintf(out + used, size - used, "%s: %s\n", facts[i].label,
                                 facts[i].value);
    return used < size ? used : size - 1;
}

size_t process_summary_text(int64_t pid, char *out, size_t size)
{
    /* The same facts as the Properties box, as plain text lines; a
     * subject of its own, so the box (if open) is not touched. */
    static struct subject s;
    if (size > 0)
        out[0] = '\0';
    if (!subject_of(pid, &s))
        return 0;
    return facts_text(&s, out, size);
}

/* ------------------------------------------------------------- the view -- */

static void buttons(kui_ui *ui, const char *first, enum kui_button_style first_variant,
                    uint32_t first_msg, uint32_t first_flags, const char *second,
                    enum kui_button_style second_variant, uint32_t second_msg)
{
    kui_box(ui, .height = KUI_GROW);
    kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(32), .gap = 8,
            .align_x = KUI_END) {
        kui_button(ui, first, KUI_KEY("first"), .variant = first_variant, .msg = first_msg,
                   .width = KUI_FIXED(150), .height = KUI_FIXED(32), .flags = first_flags);
        kui_button(ui, second, KUI_KEY("second"), .variant = second_variant, .msg = second_msg,
                   .width = KUI_FIXED(150), .height = KUI_FIXED(32));
    }
}

static int32_t wrapped_h(kui_ui *ui, enum kui_font_token font, const char *text, int32_t w)
{
    const struct gfx_font *f = kui_theme_font(kui_get_theme(ui), font, 100);
    return f != NULL ? gfx_text_wrapped_height(f, text, w) : 40;
}

static void open_box(kui_ui *ui, const char *title, int32_t w, int32_t h, const char *name)
{
    int32_t fw = 0, fh = 0;
    kui_frame_points(ui, &fw, &fh);
    if (w > fw - 32)
        w = fw - 32;
    if (h > fh - 16)
        h = fh - 16;
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("dialog", dlg.generation), .msg = MSG_DLG,
                              .width = KUI_FIXED(w), .height = KUI_FIXED(h), .name = name,
                              .pad = { .left = 24, .top = 18, .right = 24, .bottom = 24 }),
                    title);
}

static void end_box(kui_ui *ui)
{
    char title[PROGRAM_NAME_MAX + 48];
    if (dlg.tree)
        snprintf(title, sizeof title, "End %s and what it started?", dlg.name);
    else
        snprintf(title, sizeof title, "End %s?", dlg.name);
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
                 (long)pid, app.standalone ? "" : " - this one too");
    else
        snprintf(text, sizeof text, "PID %ld ends at once. Anything it has not saved is lost.",
                 (long)pid);
    open_box(ui, title, DIALOG_END_W, dlg.tree ? 250 : 190, "End a program");
    kui_text(ui, text, KUI_KEY("text"), .width = KUI_GROW, .flags = KUI_WRAP,
             .height = KUI_FIXED(wrapped_h(ui, KUI_F_BODY, text, DIALOG_END_W - 48)),
             .color = KUI_TOKEN(KUI_C_TEXT_2));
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
        kui_text(ui, list, KUI_KEY("programs"), .width = KUI_GROW, .flags = KUI_WRAP | KUI_CLIP,
                 .height = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
                 .color = KUI_TOKEN(KUI_C_TEXT_3), .name = "The programs that end");
    }
    /* Ending is the person's decision: an agent can't press it. */
    buttons(ui, dlg.tree ? "End all" : "End process", KUI_BUTTON_DANGER, MSG_DLG_OK,
            KUI_PERSON_ONLY, "Cancel", KUI_BUTTON_NORMAL, MSG_DLG_CANCEL);
    kui_close(ui);
}

/*
 * K835: the memory band's control under the facts. A program in Apps can
 * be moved to Background and back (its owner, or root); a service
 * (System) and the app in front (the desktop sets it) offer no change -
 * the reason is written in its place. The two buttons have keys of their
 * own ("band-background", "band-apps"), so an agent always finds the
 * same action under the same name. Moving into Apps - less likely to be
 * ended - is the person's choice (the kernel refuses an agent too):
 * KUI_PERSON_ONLY, and checked again in dialog_update.
 */
static void band_control(kui_ui *ui, const struct subject *s)
{
    unsigned band = band_from_detail_flags(s->details.flags);
    unsigned target = band == MEMORY_BAND_BACKGROUND ? MEMORY_BAND_APPS : MEMORY_BAND_BACKGROUND;
    struct band_context c;
    app_band_context(&s->row, true, band, false, &c);
    static char why[128];
    bool ok = band_move_allowed(&c, target, why, sizeof why);
    kui_row(ui, KUI_KEY("band"), .width = KUI_GROW, .height = KUI_FIXED(BAND_ROW_H),
            .align_y = KUI_CENTER, .gap = 12, .name = "Memory band") {
        if (band == MEMORY_BAND_SYSTEM || band == MEMORY_BAND_FRONT) {
            kui_text(ui, why, KUI_KEY("band-fixed"), .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3),
                     .name = "Why its memory band can't change");
        } else if (target == MEMORY_BAND_BACKGROUND) {
            kui_button(ui, "Move to Background", KUI_KEY("band-background"),
                       .msg = MSG_DLG_BAND, .value = (int32_t)MEMORY_BAND_BACKGROUND,
                       .width = KUI_FIXED(180), .height = KUI_FIXED(32),
                       .flags = ok ? 0 : KUI_DISABLED,
                       .tooltip = ok ? "If memory runs out, end it before your other apps"
                                     : why);
        } else {
            kui_button(ui, "Move to Apps", KUI_KEY("band-apps"),
                       .msg = MSG_DLG_BAND, .value = (int32_t)MEMORY_BAND_APPS,
                       .width = KUI_FIXED(180), .height = KUI_FIXED(32),
                       .flags = KUI_PERSON_ONLY | (ok ? 0 : KUI_DISABLED),
                       .tooltip = ok ? "If memory runs out, end it only after the "
                                       "Background programs"
                                     : why);
        }
    }
}

static void properties_box(kui_ui *ui)
{
    static struct fact facts[FACTS_MAX];
    const struct subject *s = &dlg.subject;
    size_t n = collect_facts(s, facts);
    char title[PROGRAM_NAME_MAX + 24];
    snprintf(title, sizeof title, "%s - Properties", s->row.name);
    bool band_row = s->have_details && !s->gone && !s->row.finished;
    open_box(ui, title, PROPS_W, 70 + (int32_t)n * LINE_H + 64 + (band_row ? BAND_ROW_H : 0),
             "Properties");
    /* Ctrl+C copies everything, as before (the box's own command). */
    kui_command(ui, KUI_KEY("copy"), .name = "Copy the properties", .msg = MSG_DLG_COPY,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'c'));
    kui_column(ui, KUI_KEY("facts"), .width = KUI_GROW, .height = KUI_GROW, .flags = KUI_CLIP,
               .pad = { .top = 6 }) {
        for (size_t i = 0; i < n; i++)
            kui_row(ui, KUI_KEY_N("fact", i), .width = KUI_GROW, .height = KUI_FIXED(LINE_H),
                    .align_y = KUI_CENTER, .name = facts[i].label) {
                kui_text(ui, facts[i].label, KUI_KEY("label"), .width = KUI_FIXED(LABEL_W),
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
                kui_text(ui, facts[i].value, KUI_KEY("value"), .width = KUI_GROW,
                         .color = KUI_TOKEN(s->gone && i == 3 ? KUI_C_DANGER : KUI_C_TEXT));
            }
    }
    if (band_row)
        band_control(ui, s);
    buttons(ui, "Copy", KUI_BUTTON_NORMAL, MSG_DLG_COPY, 0, "Close", KUI_BUTTON_PRIMARY,
            MSG_DLG_CANCEL);
    kui_close(ui);
}

static void service_box(kui_ui *ui)
{
    const char *verb = service_action_verb(dlg.action);
    char title[INIT_SERVICE_NAME_SIZE + 24], label[24], text[360];
    snprintf(title, sizeof title, "%c%s %s?", verb[0] - 'a' + 'A', verb + 1, dlg.service);
    snprintf(label, sizeof label, "%c%s", verb[0] - 'a' + 'A', verb + 1);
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
    open_box(ui, title, DIALOG_END_W, 210, "Confirm a service action");
    kui_text(ui, text, KUI_KEY("text"), .width = KUI_GROW, .flags = KUI_WRAP,
             .height = KUI_FIXED(wrapped_h(ui, KUI_F_BODY, text, DIALOG_END_W - 48)),
             .color = KUI_TOKEN(KUI_C_TEXT_2));
    buttons(ui, label, KUI_BUTTON_DANGER, MSG_DLG_OK, KUI_PERSON_ONLY, "Cancel",
            KUI_BUTTON_NORMAL, MSG_DLG_CANCEL);
    kui_close(ui);
}

static void add_box(kui_ui *ui)
{
    static const char hint[] = "The program and its arguments, as in a terminal: \"notepad "
                               "/home/you/todo.txt\". Only programs Kovalen trusts can start.";
    open_box(ui, "Add a startup app", PROPS_W, 250, "Add a startup app");
    dlg.agent_text_unseen = false;      /* this frame shows the command */
    kui_text(ui, hint, KUI_KEY("hint"), .width = KUI_GROW, .flags = KUI_WRAP,
             .height = KUI_FIXED(wrapped_h(ui, KUI_F_BODY, hint, PROPS_W - 48)),
             .color = KUI_TOKEN(KUI_C_TEXT_2));
    kui_field(ui, dlg.command, KUI_KEY("command"), .msg = MSG_DLG_FIELD,
              .max_length = sizeof dlg.command - 1, .width = KUI_GROW,
              .placeholder = "notepad", .name = "Command line");
    if (dlg.problem[0] != '\0')
        kui_text(ui, dlg.problem, KUI_KEY("problem"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .height = KUI_FIXED(wrapped_h(ui, KUI_F_BODY, dlg.problem, PROPS_W - 48)),
                 .color = KUI_TOKEN(KUI_C_DANGER));
    /* A startup app runs at every later login, as the person: adding one
     * is the person's decision (audit 17 H1). An agent can fill in the
     * box for the person to read, never press Add (nor Enter). */
    buttons(ui, "Add", KUI_BUTTON_PRIMARY, MSG_DLG_OK, KUI_PERSON_ONLY, "Cancel",
            KUI_BUTTON_NORMAL, MSG_DLG_CANCEL);
    kui_close(ui);
}

static void run_box(kui_ui *ui)
{
    static const char hint[] = "Type the name of a program and its arguments, as in a "
                               "terminal: \"notepad /home/you/todo.txt\". It runs as you; "
                               "only programs in a trusted place can start.";
    open_box(ui, "Run new task", PROPS_W, 282, "Run new task");
    dlg.agent_text_unseen = false;      /* this frame shows the command */
    kui_text(ui, hint, KUI_KEY("hint"), .width = KUI_GROW, .flags = KUI_WRAP,
             .height = KUI_FIXED(wrapped_h(ui, KUI_F_BODY, hint, PROPS_W - 48)),
             .color = KUI_TOKEN(KUI_C_TEXT_2));
    kui_field(ui, dlg.command, KUI_KEY("command"), .msg = MSG_DLG_FIELD,
              .max_length = sizeof dlg.command - 1, .width = KUI_GROW,
              .placeholder = "notepad", .name = "Program to run");
    /* K539: as root, through the system's root dialog. Ticking it is the
     * person's alone, as Run is. */
    kui_checkbox(ui, "Create this task with administrative privileges", KUI_KEY("admin"),
                 .checked = dlg.as_root, .msg = MSG_DLG_ADMIN, .flags = KUI_PERSON_ONLY,
                 .tooltip = "Runs it as root. The system asks for root's password; only the "
                            "system's own programs in /bin can run this way.");
    if (dlg.problem[0] != '\0')
        kui_text(ui, dlg.problem, KUI_KEY("problem"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .height = KUI_FIXED(wrapped_h(ui, KUI_F_BODY, dlg.problem, PROPS_W - 48)),
                 .color = KUI_TOKEN(KUI_C_DANGER), .name = "Why it didn't start");
    /* Starting a program is the person's decision: an agent can fill in
     * the box and read it, never press Run (nor Enter in the field). */
    buttons(ui, "Run", KUI_BUTTON_PRIMARY, MSG_DLG_OK, KUI_PERSON_ONLY, "Cancel",
            KUI_BUTTON_NORMAL, MSG_DLG_CANCEL);
    kui_close(ui);
}

void dialog_view(kui_ui *ui)
{
    switch (dlg.kind) {
    case DIALOG_END:        end_box(ui); break;
    case DIALOG_PROPERTIES: properties_box(ui); break;
    case DIALOG_SERVICE:    service_box(ui); break;
    case DIALOG_ADD:        add_box(ui); break;
    case DIALOG_RUN:        run_box(ui); break;
    case DIALOG_NONE:       break;
    }
}

/* The Properties box starts with the keys on Close, so Enter closes it
 * (as before): kui gives a new dialog's first control the keys. */
kui_id dialog_default_id(void)
{
    if (dlg.kind != DIALOG_PROPERTIES)
        return 0;
    return kui_child_id(kui_child_id(dialog_id(), kui_key("buttons")), kui_key("second"));
}

kui_id dialog_field_id(void)
{
    if (dlg.kind != DIALOG_ADD && dlg.kind != DIALOG_RUN)
        return 0;
    return kui_child_id(dialog_id(), kui_key("command"));
}

/* -------------------------------------------------------------- input -- */

static void copy_properties(void)
{
    static char text[2048];
    /* What the box shows (its last facts, also once the program ended). */
    size_t length = facts_text(&dlg.subject, text, sizeof text);
    int err = app_clipboard_put(text, length);
    if (err < 0)
        app_message(true, "Could not copy: %s.", error_name(-err));
    else
        app_message(false, "The properties of %s were copied.", dlg.subject.row.name);
}

static void primary(void)
{
    if (dlg.kind == DIALOG_END) {
        dlg.kind = DIALOG_NONE;
        app_end_programs(dlg.pids, dlg.count, dlg.name);
    } else if (dlg.kind == DIALOG_SERVICE) {
        dlg.kind = DIALOG_NONE;
        services_send(dlg.action, dlg.service);
    } else if (dlg.kind == DIALOG_ADD) {
        char why[sizeof dlg.problem];
        if (startup_add_command(dlg.command, why, sizeof why) == 0)
            dlg.kind = DIALOG_NONE;
        else
            snprintf(dlg.problem, sizeof dlg.problem, "Can't add it: %s.", why);
    } else if (dlg.kind == DIALOG_RUN && dlg.as_root) {
        char why[sizeof dlg.problem - 24];
        why[0] = '\0';
        int request = app_run_command_as_root(dlg.command, why, sizeof why);
        if (request > 0) {
            dlg.kind = DIALOG_NONE;
            app_message(false, "The system asks for root's password to run %s.", dlg.command);
        } else {
            snprintf(dlg.problem, sizeof dlg.problem, "Can't run it: %s.",
                     why[0] != '\0' ? why : error_name(request));
        }
    } else if (dlg.kind == DIALOG_RUN) {
        char why[sizeof dlg.problem - 24];
        why[0] = '\0';
        int64_t pid = app_run_command(dlg.command, why, sizeof why);
        if (pid >= 0) {
            dlg.kind = DIALOG_NONE;
            app_message(false, "Started %s.", dlg.command);
        } else {
            snprintf(dlg.problem, sizeof dlg.problem, "Can't run it: %s.",
                     why[0] != '\0' ? why : error_name((int)pid));
        }
    } else if (dlg.kind == DIALOG_PROPERTIES) {
        copy_properties();
    }
}

/* Audit 17 review M-3 (K1693): the person's Add or Run acts on the
 * command they were shown. kui hands update every queued message before
 * the next view, so an agent's text queued in the same turn as the
 * person's press would otherwise replace what the person read - a
 * startup app with the person's rights at every later login, outside
 * the agent's grants. An agent's change not yet drawn refuses the press,
 * saying so; the next frame shows the new text and the person decides
 * again. false: go on. */
static bool refuse_unseen_agent_text(void)
{
    if ((dlg.kind != DIALOG_ADD && dlg.kind != DIALOG_RUN) || !dlg.agent_text_unseen)
        return false;
    snprintf(dlg.problem, sizeof dlg.problem,
             "An assistant changed the command just now. Check it, then press %s again.",
             dlg.kind == DIALOG_ADD ? "Add" : "Run");
    return true;
}

/* The boxes whose main button only the person may press. */
static bool dialog_person_only(enum dialog_kind kind)
{
    return kind == DIALOG_END || kind == DIALOG_SERVICE || kind == DIALOG_ADD ||
           kind == DIALOG_RUN;
}

/* An agent (or anything but the person) pressed one: the box stays and
 * says which rule decided. */
static void refuse_not_person(void)
{
    const char *what = dlg.kind == DIALOG_ADD   ? "add a startup app"
                     : dlg.kind == DIALOG_RUN   ? "start a program"
                     : dlg.kind == DIALOG_END   ? "end a program"
                                                : "stop or start a service";
    if (dlg.kind == DIALOG_ADD || dlg.kind == DIALOG_RUN)
        snprintf(dlg.problem, sizeof dlg.problem, "Only the person can %s from here.", what);
    else
        app_message(true, "Only the person can %s: an agent's press was refused.", what);
}

bool dialog_update(const struct kui_msg *m)
{
    switch (m->msg) {
    case MSG_DLG:
        if (m->what == KUI_WHAT_CLOSE)  /* Esc, or the window's close */
            dialog_close();
        return true;
    case MSG_DLG_OK:
        /* End, a service action, Add and Run are the person's (their
         * buttons are KUI_PERSON_ONLY; checked again here, as for the
         * administrator box). Properties' Copy is anyone's. */
        if (dialog_person_only(dlg.kind) && m->source != KUI_SOURCE_PERSON) {
            refuse_not_person();
            return true;
        }
        if (!refuse_unseen_agent_text())
            primary();
        return true;
    case MSG_DLG_CANCEL:
        dialog_close();
        return true;
    case MSG_DLG_COPY:
        if (dlg.kind == DIALOG_PROPERTIES)
            copy_properties();
        return true;
    case MSG_DLG_BAND:
        /* K835: the Properties box's memory band button (band_control).
         * The band is the one the box shows - the kernel's last answer -
         * and the kernel checks again. */
        if (dlg.kind == DIALOG_PROPERTIES && dlg.subject.have_details && !dlg.subject.gone) {
            struct subject *s = &dlg.subject;
            unsigned target = m->value == (int32_t)MEMORY_BAND_APPS ? MEMORY_BAND_APPS
                                                                    : MEMORY_BAND_BACKGROUND;
            if (app_move_band(&s->row, true, band_from_detail_flags(s->details.flags), target,
                              m->source != KUI_SOURCE_PERSON))
                dialog_refresh();       /* show the new band at once */
        }
        return true;
    case MSG_DLG_ADMIN:
        /* kui_checkbox sends the new state; the person's only (the box is
         * KUI_PERSON_ONLY, and checked again here). */
        if (dlg.kind == DIALOG_RUN && m->source == KUI_SOURCE_PERSON) {
            dlg.as_root = m->value != 0;
            dlg.problem[0] = '\0';
        }
        return true;
    case MSG_DLG_FIELD:
        if (dlg.kind != DIALOG_ADD && dlg.kind != DIALOG_RUN)
            return true;
        if (m->text != NULL) {
            size_t n = m->text_len < sizeof dlg.command - 1 ? m->text_len
                                                            : sizeof dlg.command - 1;
            if (m->source == KUI_SOURCE_AGENT &&
                (n != strlen(dlg.command) || memcmp(dlg.command, m->text, n) != 0))
                dlg.agent_text_unseen = true;   /* K1693: not drawn yet */
            memcpy(dlg.command, m->text, n);
            dlg.command[n] = '\0';
        }
        if (m->value == KUI_EDIT_SUBMIT) {
            /* Enter in the Run box is pressing Run, in the Add box
             * pressing Add: the person's only, as the buttons are (an
             * agent's submit is not a way around them; audit 17 H1). */
            if (m->source != KUI_SOURCE_PERSON)
                refuse_not_person();
            else if (!refuse_unseen_agent_text())
                primary();
        } else
            dlg.problem[0] = '\0';
        return true;
    default:
        return false;
    }
}
