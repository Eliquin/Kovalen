/*
 * services.c - the Services page: every system service initk (process 1)
 * runs, as Windows' Services tab:
 *
 *   Name       Description                 State    PID  Account   Restarts
 *   accountk   The accounts and the pass...  ready   3    accountk  0   critical, protected
 *   netk       DHCP and the Wi-Fi key ha...  ready   5    netk      0
 *
 * with Start, Stop and Restart for the selected one, and below the table
 * what initk says about it: why it is in its state (why it failed), since
 * when, how its last run ended - and, for root, its last lines (K148,
 * INIT_MSG_LOG: initk's lines about it and what its processes logged).
 *
 * EVERYTHING GOES THROUGH initk's PORT (docs/SERVICES.md section 6), with
 * initk's own rules: only root may start, stop or restart; nobody stops
 * the protected services (securityk, accountk), root included. The page
 * greys a button out with the reason when initk would refuse (model.c,
 * service_action_allowed), and shows initk's own answer when it refuses
 * anyway - it never decides anything itself.
 *
 * THE WINDOW NEVER WAITS FOR initk
 * initk answers from its event loop, normally at once; when it is busy
 * (stopping a service that takes its time) an answer can take seconds.
 * So the asking is a kui task (a worker thread): the list and a STATUS of
 * each service every 2 s while the page is shown (a kui timer; nothing
 * while it is not), the selected service's last lines, and the actions.
 * One task at a time: it fills its own buffers, and its message
 * (MSG_SERVICES_DONE) hands them to the window, which keeps its copy.
 * An action asked while a task runs waits for it and goes next. When the
 * window closes kui cancels the task and waits for it: initk's calls
 * have their own time-outs, so that is bounded. Stopping a service is
 * never waited for either: initk answers "asked" and the next lists show
 * it stopping, then stopped.
 */
#include "taskmgr.h"

#define EVERY_MS        2000
#define ROW_H           28
#define HEAD_H          30
#define TOOLBAR_H       44
#define DETAILS_H       96
#define LOG_SHOWN       4               /* the selected service's last lines (root) */
#define LOG_LINE_H      20
#define CELL_PAD        10

/* ------------------------------------------------------- the asking task -- */

struct answer {
    bool     read;                  /* initk was asked at least once        */
    int      error;                 /* the list's, 0 fine                    */
    size_t   count;
    size_t   total;                 /* initk's count (may exceed SERVICES_MAX) */
    struct service_row rows[SERVICES_MAX];
    /* The selected service's last lines (root only). */
    char     log_name[INIT_SERVICE_NAME_SIZE];
    int      log_count;                 /* or a negative error              */
    struct init_log_line log[LOG_SHOWN];
};

/* What one task is asked to do, and what it found. Owned by the task
 * from kui_task_start until its message arrives; the window touches it
 * only in between. */
static struct ask {
    bool     act;                   /* an action first                       */
    enum service_action action;
    char     name[INIT_SERVICE_NAME_SIZE];
    uint8_t  flags;                 /* the service's, for the answer's text  */
    bool     root;                  /* its last lines are root's to read     */
    char     log_name[INIT_SERVICE_NAME_SIZE];
    int      result;                /* the action's                          */
    struct answer answer;
} ask;

static int task_id;                 /* > 0 while one runs                    */
static int timer_id;                /* the 2-second timer while shown        */
static bool active;                 /* the page is shown                     */
static bool again;                  /* ask again when the task is back       */
static bool pending;                /* an action waits for the task          */
static enum service_action pending_action;
static char pending_name[INIT_SERVICE_NAME_SIZE];
static uint8_t pending_flags;

/* The buffers for initk's answers (static: too big for a stack). Only
 * one task runs at a time, and the command line asks without a window. */
static struct init_service_brief briefs[SERVICES_MAX];
static struct init_service_status statuses[SERVICES_MAX];
static int status_errors[SERVICES_MAX];

/* Ask initk for everything. Returns the list's error (0 fine). */
static int ask_all(struct answer *a)
{
    size_t total = 0;
    int n = init_client_list(briefs, SERVICES_MAX, &total);
    if (n < 0) {
        a->count = 0;
        a->total = 0;
        return n;
    }
    if (n > SERVICES_MAX)
        n = SERVICES_MAX;               /* never trust a count past the buffer */
    for (int i = 0; i < n; i++)
        status_errors[i] = init_service_name_valid(briefs[i].name)
                         ? init_client_status(briefs[i].name, &statuses[i]) : -EINVAL;
    a->count = services_build(briefs, (size_t)n, statuses, status_errors, a->rows,
                              SERVICES_MAX);
    a->total = total;
    return 0;
}

static int64_t asking(void *data, const kui_task *task)
{
    struct ask *q = data;
    q->result = 0;
    if (q->act)
        q->result = init_client_control(service_action_op(q->action), q->name);
    if (kui_task_cancelled(task))
        return -ECANCELED;
    q->answer.error = ask_all(&q->answer);
    q->answer.read = true;
    /* The selected service's lines: root's to read (initk says so too),
     * so nothing is asked for anyone else. */
    memcpy(q->answer.log_name, q->log_name, sizeof q->answer.log_name);
    q->answer.log_count = 0;
    if (q->log_name[0] != '\0' && q->root && !kui_task_cancelled(task))
        q->answer.log_count = init_client_log(q->log_name, q->answer.log, LOG_SHOWN);
    return 0;
}

/* Start a task if none runs: the pending action (if any) and a fresh
 * list. */
static void ask_now(void)
{
    if (app.kui == NULL || app.scene)
        return;
    if (task_id > 0) {
        again = true;
        return;
    }
    memset(&ask, 0, sizeof ask);
    ask.act = pending;
    if (pending) {
        ask.action = pending_action;
        memcpy(ask.name, pending_name, sizeof ask.name);
        ask.flags = pending_flags;
    }
    ask.root = app.our_uid_known && app.our_uid == 0;
    strlcpy(ask.log_name, app.service_selected, sizeof ask.log_name);
    int id = kui_task_start(app.kui, MSG_SERVICES_DONE, asking, &ask);
    if (id < 0) {
        /* No worker: say so once, and try at the next tick. */
        if (pending)
            app_message(true, "initk could not be asked: %s.", error_name(id));
        pending = false;
        return;
    }
    task_id = id;
    pending = false;
    again = false;
}

void services_set_active(bool on)
{
    if (on == active)
        return;
    active = on;
    if (app.kui == NULL || app.scene)
        return;
    if (on) {
        if (timer_id <= 0) {
            int id = kui_timer_start(app.kui, MSG_SERVICES, EVERY_MS, true);
            timer_id = id > 0 ? id : 0;
        }
        ask_now();                      /* at once, not in 2 s */
    } else if (timer_id > 0) {
        kui_timer_stop(app.kui, timer_id);
        timer_id = 0;
    }
}

void services_refresh_now(void)
{
    ask_now();
}

/* ------------------------------------------------- the window's copy -- */

static struct answer view;          /* what the page shows                   */
static bool sending;                /* an action is on its way              */

/* The task came back: take its answer, and say how the action went. */
static void answered(const struct kui_msg *m)
{
    task_id = 0;
    if (m->value == -ECANCELED)
        return;
    view = ask.answer;
    if (ask.act) {
        sending = false;
        char text[400];
        service_error_text(ask.action, ask.name, ask.flags, ask.result, text, sizeof text);
        /* Enabled or disabled at boot: whether it lasts, said plainly. */
        if (ask.result == 0 && (ask.action == SERVICE_ENABLE || ask.action == SERVICE_DISABLE)) {
            for (size_t i = 0; i < view.count; i++) {
                const char *note = init_boot_list_text(view.rows[i].boot_list);
                if (strcmp(view.rows[i].name, ask.name) == 0 && note != NULL) {
                    size_t n = strlen(text);
                    snprintf(text + n, sizeof text - n, " %s", note);
                }
            }
        }
        app_message(ask.result != 0 && ask.result != -EALREADY, "%s", text);
    }
    /* Another one selected meanwhile: its lines now, not in 2 s. */
    if (pending || again || strcmp(view.log_name, app.service_selected) != 0)
        ask_now();
}

void services_scene(const struct service_row *rows, size_t count)
{
    memset(&view, 0, sizeof view);
    if (count > SERVICES_MAX)
        count = SERVICES_MAX;
    memcpy(view.rows, rows, count * sizeof rows[0]);
    view.count = view.total = count;
    view.read = true;
    sending = false;
}

static int selected_index(void)
{
    if (app.service_selected[0] == '\0')
        return -1;
    for (size_t i = 0; i < view.count; i++)
        if (strcmp(view.rows[i].name, app.service_selected) == 0)
            return (int)i;
    return -1;
}

const struct service_row *services_selected(void)
{
    int i = selected_index();
    return i < 0 ? NULL : &view.rows[i];
}

bool services_sending(void)
{
    return sending;
}

void services_context(struct service_context *c)
{
    memset(c, 0, sizeof *c);
    c->init_up = view.read && view.error == 0;
    c->we_are_root = app.our_uid_known && app.our_uid == 0;
    const struct service_row *r = services_selected();
    if (r != NULL) {
        c->has_row = true;
        c->state = r->state;
        c->flags = r->flags;
        c->boot = r->boot;
    }
}

void services_send(enum service_action a, const char *name)
{
    const struct service_row *r = services_selected();
    pending = true;
    pending_action = a;
    strlcpy(pending_name, name, sizeof pending_name);
    pending_flags = r != NULL && strcmp(r->name, name) == 0 ? r->flags : 0;
    sending = true;
    app_message(false, "Asking initk to %s %s...", service_action_verb(a), name);
    ask_now();
}

void services_do(enum service_action a)
{
    struct service_context c;
    services_context(&c);
    char why[96];
    if (sending) {
        app_message(false, "Wait for initk's answer to the last action.");
        return;
    }
    if (!service_action_allowed(a, &c, why, sizeof why)) {
        app_message(false, "%s.", why);
        return;
    }
    const struct service_row *r = services_selected();
    if (r == NULL)
        return;
    /* Stopping (or restarting) what the session or the boot rests on
     * asks first: sessionk ends everyone's session with it. */
    if ((a == SERVICE_STOP || a == SERVICE_RESTART) &&
        (r->flags & (INIT_SERVICE_CRITICAL | INIT_SERVICE_SESSION | INIT_SERVICE_ACCOUNTS))) {
        dialog_confirm_service(a, r);
        return;
    }
    services_send(a, r->name);
}

/* ------------------------------------------------------------- the view -- */

/* The toolbar: Start, Stop, Restart, and one button for the selected
 * service's start at boot (K148): "Disable at boot", or "Enable at boot"
 * when it is disabled. */
#define SERVICE_BUTTONS 4
#define BUTTON_BOOT     3

static enum service_action button_action(int button)
{
    if (button < BUTTON_BOOT)
        return (enum service_action)button;
    const struct service_row *r = services_selected();
    return r != NULL && r->boot == INIT_BOOT_DISABLED ? SERVICE_ENABLE : SERVICE_DISABLE;
}

static const char *button_label(int button)
{
    static const char *const labels[BUTTON_BOOT] = { "Start", "Stop", "Restart" };
    if (button < BUTTON_BOOT)
        return labels[button];
    return button_action(button) == SERVICE_ENABLE ? "Enable at boot" : "Disable at boot";
}

static enum kui_color_token state_color(const struct service_row *r)
{
    if (r->flags & INIT_SERVICE_LEFT_OUT)
        return KUI_C_TEXT_3;
    switch (r->state) {
    case INIT_STATE_READY:    return KUI_C_GOOD;
    case INIT_STATE_FAILED:   return KUI_C_DANGER;
    case INIT_STATE_STOPPED:  return KUI_C_TEXT_3;
    default:                  return KUI_C_WARNING;
    }
}

/* Why nothing can be shown, or NULL. */
static const char *unavailable(char *text, size_t size)
{
    if (!view.read)
        return "Asking initk, the service manager...";
    if (view.error == -ENOENT)
        return "initk, the service manager, is not running (there is no process 1), so there "
               "are no services to show. This is so in a rescue boot and in the kernel's tests.";
    if (view.error == -ETIMEDOUT)
        return "initk did not answer. It may be busy; the page asks again every 2 seconds.";
    if (view.error < 0) {
        snprintf(text, size, "initk could not be asked: %s.", error_name(view.error));
        return text;
    }
    return NULL;
}

/* The columns, in points from the page's left: the description takes
 * what is left, and goes when the page is narrow. */
struct columns {
    int32_t name, desc, state, pid, user, boot, restarts, right;
    bool    has_desc;
};

static void columns_of(int32_t w, struct columns *c)
{
    c->name = 30;
    c->right = w - 8;
    c->restarts = c->right - 70;
    c->boot = c->restarts - 90;
    c->user = c->boot - 100;
    c->pid = c->user - 60;
    c->state = c->pid - 150;
    c->desc = c->name + 120;
    c->has_desc = c->state - c->desc >= 120;
    if (!c->has_desc)
        c->desc = c->state;
}

static void cell(kui_ui *ui, uint64_t key, const char *text, int32_t w, enum kui_align align,
                 enum kui_color_token color)
{
    kui_text(ui, text, .key = key, .width = KUI_FIXED(w > 0 ? w : 0), .height = KUI_GROW,
             .text_align = align, .color = KUI_TOKEN(color));
}

static void toolbar(kui_ui *ui, int32_t w)
{
    struct service_context c;
    services_context(&c);
    char why[96] = "";
    kui_row(ui, KUI_KEY("toolbar"), .width = KUI_GROW, .height = KUI_FIXED(TOOLBAR_H),
            .pad = { .left = 8, .top = 6, .bottom = 6 }, .gap = 8, .align_y = KUI_CENTER) {
        for (int i = 0; i < SERVICE_BUTTONS; i++) {
            /* Greyed out with the reason initk would answer. */
            static char reasons[SERVICE_BUTTONS][96];
            bool ok = !sending && service_action_allowed(button_action(i), &c, reasons[i],
                                                         sizeof reasons[i]);
            if (sending)
                strlcpy(reasons[i], "Waiting for initk's answer", sizeof reasons[i]);
            if (!ok && why[0] == '\0' && c.has_row)
                strlcpy(why, reasons[i], sizeof why);
            /* The boot button as wide as its longer label: it does not move. */
            const char *widest = i == BUTTON_BOOT ? "Disable at boot" : button_label(i);
            kui_button(ui, button_label(i), KUI_KEY_N("button", (uint64_t)i),
                       .width = KUI_FIXED(text_width_points(ui, KUI_F_BODY, widest) + 40),
                       .height = KUI_FIXED(32), .msg = MSG_SVC_BUTTON_0 + (uint32_t)i,
                       .flags = ok ? 0 : KUI_DISABLED, .tooltip = ok ? NULL : reasons[i]);
        }
        char text[256];
        if (unavailable(text, sizeof text) == NULL) {
            size_t ready = 0, failed = 0;
            for (size_t i = 0; i < view.count; i++) {
                ready += view.rows[i].state == INIT_STATE_READY;
                failed += view.rows[i].state == INIT_STATE_FAILED;
            }
            char summary[200];
            snprintf(summary, sizeof summary, "%zu service%s: %zu ready, %zu failed%s%s",
                     view.count, view.count == 1 ? "" : "s", ready, failed,
                     why[0] ? "  \xC2\xB7  " : "", why);
            kui_box(ui, .width = KUI_FIXED(8));
            kui_text(ui, summary, KUI_KEY("summary"), .width = KUI_GROW,
                     .color = KUI_TOKEN(failed > 0 ? KUI_C_WARNING : KUI_C_TEXT_2));
        }
    }
    (void)w;
}

static void row(kui_ui *ui, size_t i, const struct columns *c)
{
    const struct service_row *r = &view.rows[i];
    char state[160], pid[24], label[320];
    service_state_text(r, state, sizeof state);
    if (r->pid > 0)
        snprintf(pid, sizeof pid, "%ld", (long)r->pid);
    else
        strlcpy(pid, "-", sizeof pid);
    /* At boot (K148): "Required" quietly, "Disabled" so it is seen. */
    const char *boot = r->boot == INIT_BOOT_REQUIRED ? "Required"
                     : r->boot == INIT_BOOT_DISABLED ? "Disabled" : "Enabled";
    char restarts[16];
    snprintf(restarts, sizeof restarts, "%u", r->restarts);
    snprintf(label, sizeof label, "%s, %s, %s", r->name, state, boot);
    kui_item(ui, .value = (int32_t)i, KUI_KEY_N("service", i),
             .checked = (int)i == selected_index(), .name = label) {
        kui_row(ui, .width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER,
                .pad = { .left = 12 }) {
            kui_box(ui, KUI_KEY("dot"), .width = KUI_FIXED(8), .height = KUI_FIXED(8),
                    .radius = 4, .background = KUI_TOKEN(state_color(r)));
            kui_box(ui, .width = KUI_FIXED(10));
            cell(ui, kui_key("name"), r->name, c->desc - c->name - CELL_PAD, KUI_START,
                 KUI_C_TEXT);
            kui_box(ui, .width = KUI_FIXED(CELL_PAD));
            if (c->has_desc) {
                /* Critical and protected as small tags at the cell's end. */
                char tags[48];
                snprintf(tags, sizeof tags, "%s%s%s",
                         (r->flags & INIT_SERVICE_CRITICAL) ? "critical" : "",
                         (r->flags & INIT_SERVICE_CRITICAL) &&
                             (r->flags & INIT_SERVICE_PROTECTED) ? " \xC2\xB7 " : "",
                         (r->flags & INIT_SERVICE_PROTECTED) ? "protected" : "");
                int32_t cell_w = c->state - c->desc - CELL_PAD;
                int32_t tags_w = tags[0] ? text_width_points(ui, KUI_F_CAPTION, tags) + 12 : 0;
                if (tags_w > cell_w / 2)
                    tags_w = 0;
                cell(ui, kui_key("description"), r->description, cell_w - tags_w, KUI_START,
                     KUI_C_TEXT_2);
                if (tags_w > 0)
                    kui_text(ui, tags, KUI_KEY("tags"), .width = KUI_FIXED(tags_w),
                             .height = KUI_GROW, .text_align = KUI_END,
                             .font = KUI_FONT(KUI_F_CAPTION),
                             .color = KUI_TOKEN(KUI_C_WARNING));
                kui_box(ui, .width = KUI_FIXED(CELL_PAD));
            }
            cell(ui, kui_key("state"), state, c->pid - c->state - CELL_PAD, KUI_START,
                 state_color(r));
            kui_box(ui, .width = KUI_FIXED(CELL_PAD));
            cell(ui, kui_key("pid"), pid, 50, KUI_END, KUI_C_TEXT_2);
            kui_box(ui, .width = KUI_FIXED(c->user + 12 - (c->pid + 50)));
            cell(ui, kui_key("account"), r->user[0] ? r->user : "?", 88, KUI_START,
                 KUI_C_TEXT_2);
            kui_box(ui, .width = KUI_FIXED(c->boot + 12 - (c->user + 100)));
            cell(ui, kui_key("boot"), boot, 78, KUI_START,
                 r->boot == INIT_BOOT_DISABLED ? KUI_C_WARNING : KUI_C_TEXT_3);
            cell(ui, kui_key("restarts"), restarts, 62, KUI_END,
                 r->restarts > 0 ? KUI_C_TEXT : KUI_C_TEXT_3);
        }
    }
}

static void headings(kui_ui *ui, const struct columns *c)
{
    kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .height = KUI_FIXED(HEAD_H - 1)) {
        kui_box(ui, .width = KUI_FIXED(c->name));
        cell(ui, kui_key("name"), "Name", c->desc - c->name, KUI_START, KUI_C_TEXT_2);
        if (c->has_desc)
            cell(ui, kui_key("description"), "Description", c->state - c->desc, KUI_START,
                 KUI_C_TEXT_2);
        cell(ui, kui_key("state"), "State", c->pid - c->state, KUI_START, KUI_C_TEXT_2);
        cell(ui, kui_key("pid"), "PID", 50, KUI_END, KUI_C_TEXT_2);
        kui_box(ui, .width = KUI_FIXED(c->user + 12 - (c->pid + 50)));
        cell(ui, kui_key("account"), "Account", 88, KUI_START, KUI_C_TEXT_2);
        kui_box(ui, .width = KUI_FIXED(c->boot + 12 - (c->user + 100)));
        cell(ui, kui_key("boot"), "At boot", 78, KUI_START, KUI_C_TEXT_2);
        cell(ui, kui_key("restarts"), "Restarts", 62, KUI_END, KUI_C_TEXT_2);
    }
    kui_separator(ui);
}

static void details_body(kui_ui *ui, int32_t h)
{
    const struct service_row *r = services_selected();
    {
        if (r == NULL) {
            kui_text(ui, "Select a service to see what initk says about it", KUI_KEY("none"),
                     .width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER,
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
            return;
        }
        char line[256], since[48], last[64], notes[96], text[400];
        init_since_text(r->since_ms, since, sizeof since);
        if (r->detailed) {
            struct init_service_status st;
            memset(&st, 0, sizeof st);
            st.flags = r->flags;
            st.last_exit = r->last_exit;
            init_last_exit_text(&st, last, sizeof last);
        } else {
            strlcpy(last, "unknown", sizeof last);
        }
        init_flags_text(r->flags, notes, sizeof notes);
        snprintf(line, sizeof line, "%s - %s", r->name,
                 r->description[0] ? r->description : "(no description)");
        kui_text(ui, line, KUI_KEY("title"), .width = KUI_GROW, .height = KUI_FIXED(20),
                 .font = KUI_FONT(KUI_F_STRONG));
        service_state_text(r, line, sizeof line);
        snprintf(text, sizeof text, "State: %s, since %s.  Last run ended: %s.", line, since,
                 last);
        kui_text(ui, text, KUI_KEY("state"), .width = KUI_GROW, .height = KUI_FIXED(20),
                 .color = KUI_TOKEN(r->state == INIT_STATE_FAILED ? KUI_C_DANGER
                                                                   : KUI_C_TEXT_2));
        bool root = app.our_uid_known && app.our_uid == 0;
        snprintf(text, sizeof text, "Runs as %s%s%s%s; %s.  %s", r->user[0] ? r->user : "?",
                 notes[0] ? " - " : "", notes,
                 (r->flags & INIT_SERVICE_WANTED) ? ", should run" : ", should not run",
                 r->boot == INIT_BOOT_REQUIRED ? "starts at every boot (the system needs it)"
                 : r->boot == INIT_BOOT_DISABLED
                     ? (r->boot_list == INIT_BOOT_LIST_ENCRYPTED
                            ? "disabled at boot by root (stopped at a boot's first login: "
                              "encrypted homes)"
                            : r->boot_list == INIT_BOOT_LIST_MEMORY
                                  ? "disabled by root for this boot only (homes in memory)"
                                  : "disabled at boot by root")
                     : "starts at boot",
                 root ? "" : "Only root may start, stop, restart, enable or disable services.");
        kui_text(ui, text, KUI_KEY("runs"), .width = KUI_GROW, .height = KUI_FIXED(20),
                 .color = KUI_TOKEN(KUI_C_TEXT_3));
        if (h < DETAILS_H + LOG_SHOWN * LOG_LINE_H + 8)
            return;                     /* no room (or not root): no lines */
        /* Its last lines, newest at the bottom, as `service log` shows them. */
        kui_box(ui, .height = KUI_FIXED(8));
        if (strcmp(view.log_name, r->name) != 0 || view.log_count <= 0) {
            if (strcmp(view.log_name, r->name) != 0)
                strlcpy(text, "Asking initk for its last lines...", sizeof text);
            else if (view.log_count < 0)
                snprintf(text, sizeof text, "Its last lines can't be read: %s.",
                         error_name(view.log_count));
            else
                strlcpy(text, "initk has no lines about it yet.", sizeof text);
            kui_text(ui, text, KUI_KEY("log-none"), .width = KUI_GROW,
                     .height = KUI_FIXED(LOG_LINE_H), .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
            return;
        }
        for (int k = 0; k < view.log_count && k < LOG_SHOWN; k++) {
            const struct init_log_line *e = &view.log[k];
            char when[24];
            snprintf(when, sizeof when, "%lu.%03lu s", (unsigned long)(e->time_ms / 1000),
                     (unsigned long)(e->time_ms % 1000));
            snprintf(text, sizeof text, "%-11s %s", when, e->text);
            kui_text(ui, text, KUI_KEY_N("log", (uint64_t)k), .width = KUI_GROW,
                     .height = KUI_FIXED(LOG_LINE_H), .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(e->level == INIT_LOG_FAIL ? KUI_C_DANGER
                                        : e->level == INIT_LOG_WARN ? KUI_C_WARNING
                                                                    : KUI_C_TEXT_2));
        }
    }
}

static void details(kui_ui *ui, int32_t h)
{
    kui_card(ui, KUI_KEY("details"), .width = KUI_GROW, .height = KUI_FIXED(h), .gap = 2,
             .name = "What initk says")
        details_body(ui, h);
}

kui_id services_list_id(void)
{
    static const char *const path[] = { "tm", "body", "content", "page", "services", "table",
                                        "rows" };
    return view_id(path, 7);
}

void services_view(kui_ui *ui)
{
    int32_t w = app.body_w, h = app.body_h;
    if (w <= 0 || h <= 0)
        return;
    bool root = app.our_uid_known && app.our_uid == 0;
    int32_t details_h = h > 300 ? DETAILS_H : 0;
    if (h > 520 && root)
        details_h += LOG_SHOWN * LOG_LINE_H + 8;       /* its last lines */
    int32_t table_h = h - TOOLBAR_H - details_h - (details_h > 0 ? 8 : 0);
    if (table_h < 0)
        table_h = 0;
    struct columns c;
    columns_of(w, &c);
    kui_column(ui, KUI_KEY("services"), .width = KUI_GROW, .height = KUI_GROW) {
        toolbar(ui, w);
        char text[256];
        const char *problem = unavailable(text, sizeof text);
        kui_column(ui, KUI_KEY("table"), .width = KUI_GROW, .height = KUI_FIXED(table_h)) {
            if (problem != NULL) {
                kui_column(ui, KUI_KEY("problem"), .width = KUI_GROW, .height = KUI_GROW,
                           .pad = KUI_EDGES(40), .align_y = KUI_CENTER) {
                    kui_text(ui, problem, KUI_KEY("text"), .width = KUI_GROW,
                             .flags = KUI_WRAP, .text_align = KUI_CENTER,
                             .color = KUI_TOKEN(KUI_C_TEXT_3));
                }
            } else {
                headings(ui, &c);
                if (view.count == 0) {
                    kui_column(ui, KUI_KEY("empty"), .width = KUI_GROW, .pad = { .top = 20 }) {
                        kui_text(ui, "initk has no services", KUI_KEY("text"),
                                 .width = KUI_GROW, .height = KUI_FIXED(24),
                                 .text_align = KUI_CENTER, .color = KUI_TOKEN(KUI_C_TEXT_3));
                    }
                } else {
                    struct kui_range in;
                    kui_list(ui, in, KUI_KEY("rows"), .width = KUI_GROW, .height = KUI_GROW,
                             .count = (uint32_t)view.count, .item_height = ROW_H,
                             .value = selected_index(), .msg = MSG_SVC_ROWS,
                             .name = "Services") {
                        for (uint32_t i = in.first; i < in.first + in.count && i < view.count;
                             i++)
                            row(ui, i, &c);
                    }
                }
            }
        }
        if (problem == NULL && details_h > 0) {
            kui_box(ui, .height = KUI_FIXED(8));
            details(ui, details_h);
        }
    }
}

/* ---------------------------------------------------------------- input -- */

static void select_row(size_t i)
{
    if (view.count == 0)
        return;
    if (i >= view.count)
        i = view.count - 1;
    strlcpy(app.service_selected, view.rows[i].name, sizeof app.service_selected);
    /* Its last lines at once, not at the next tick. */
    if (app.our_uid_known && app.our_uid == 0)
        ask_now();
}

bool services_update(const struct kui_msg *m)
{
    if (m->msg == MSG_SERVICES) {
        if (active)
            ask_now();
        return true;
    }
    if (m->msg == MSG_SERVICES_DONE) {
        answered(m);
        return true;
    }
    if (m->msg == MSG_SVC_ROWS) {
        if (m->value >= 0)
            select_row((size_t)m->value);
        if (m->what == KUI_WHAT_MENU && services_selected() != NULL)
            app_open_menu(MENU_SERVICE, m->x, m->y);
        return true;
    }
    if (m->msg >= MSG_SVC_BUTTON_0 && m->msg < MSG_SVC_BUTTON_0 + SERVICE_BUTTONS) {
        services_do(button_action((int)(m->msg - MSG_SVC_BUTTON_0)));
        return true;
    }
    return false;
}

bool services_key(int32_t key, uint32_t mods)
{
    if (mods != 0 || view.count == 0)
        return false;
    int i = selected_index();
    /* A page of rows: what the table shows, from the page's height. */
    int32_t rows_h = app.body_h - TOOLBAR_H - HEAD_H - (app.body_h > 300 ? DETAILS_H + 8 : 0);
    size_t visible = rows_h > ROW_H ? (size_t)(rows_h / ROW_H) : 1;
    size_t page = visible > 1 ? visible - 1 : 1;
    switch (key) {
    case KUI_KEY_UP:        select_row(i <= 0 ? 0 : (size_t)i - 1); return true;
    case KUI_KEY_DOWN:      select_row(i < 0 ? 0 : (size_t)i + 1); return true;
    case KUI_KEY_PAGE_UP:   select_row(i < 0 || (size_t)i < page ? 0 : (size_t)i - page);
                            return true;
    case KUI_KEY_PAGE_DOWN: select_row(i < 0 ? page : (size_t)i + page); return true;
    case KUI_KEY_HOME:      select_row(0); return true;
    case KUI_KEY_END:       select_row(view.count - 1); return true;
    default:                return false;
    }
}

/* ----------------------------------------------------- without a window -- */

static int cli_error(int err)
{
    if (err == -ENOENT && !init_client_up())
        printf("taskmgr: initk is not running (no process 1)\n");
    else if (err == -ETIMEDOUT)
        printf("taskmgr: initk did not answer\n");
    else
        printf("taskmgr: can't ask initk: %s\n", error_name(err));
    return 1;
}

int services_cli(int argc, char **argv)
{
    static struct answer fresh;         /* too big for the stack */
    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;
    fresh.error = ask_all(&fresh);
    if (fresh.error < 0)
        return cli_error(fresh.error);
    if (argc == 2 && strcmp(argv[1], "--services") == 0) {
        for (size_t i = 0; i < fresh.count; i++) {
            const struct service_row *r = &fresh.rows[i];
            char state[160], notes[96];
            service_state_text(r, state, sizeof state);
            init_flags_text(r->flags, notes, sizeof notes);
            printf("%-12s %-22s pid %-4ld as %-10s restarts %u%s%s\n", r->name, state,
                   (long)r->pid, r->user[0] ? r->user : "?", r->restarts,
                   notes[0] ? "  " : "", notes);
        }
        printf("taskmgr: %zu services\n", fresh.count);
        return 0;
    }
    if (argc != 4 || strcmp(argv[1], "--service") != 0)
        return 2;
    enum service_action a = SERVICE_ACTION_COUNT;
    for (int k = 0; k < SERVICE_ACTION_COUNT; k++)
        if (strcmp(argv[2], service_action_verb((enum service_action)k)) == 0)
            a = (enum service_action)k;
    if (a == SERVICE_ACTION_COUNT || !init_service_name_valid(argv[3]))
        return 2;
    struct service_context c = { .init_up = true, .we_are_root = root };
    for (size_t i = 0; i < fresh.count; i++)
        if (strcmp(fresh.rows[i].name, argv[3]) == 0) {
            c.has_row = true;
            c.state = fresh.rows[i].state;
            c.flags = fresh.rows[i].flags;
            c.boot = fresh.rows[i].boot;
        }
    /* What the page would say beforehand - and then initk is asked all
     * the same: the test checks that initk refuses too, not only us. */
    char why[96], text[200];
    if (!service_action_allowed(a, &c, why, sizeof why))
        printf("taskmgr: the page would not offer it: %s\n", why);
    int err = init_client_control(service_action_op(a), argv[3]);
    service_error_text(a, argv[3], c.flags, err, text, sizeof text);
    printf("taskmgr: %s\n", text);
    if (err == 0 && (a == SERVICE_ENABLE || a == SERVICE_DISABLE)) {
        struct init_service_status st;
        if (init_client_status(argv[3], &st) == 0 && init_boot_list_text(st.boot_list) != NULL)
            printf("taskmgr: %s\n", init_boot_list_text(st.boot_list));
    }
    return err == 0 || err == -EALREADY ? 0 : 1;
}
