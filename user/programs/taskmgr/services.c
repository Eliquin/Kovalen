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
 * So a thread of its own asks: the list and a STATUS of each service
 * every 2 s while the page is shown (nothing while it is not), the
 * selected service's last lines, and the actions. It publishes each answer under a lock; the window's loop
 * takes it (services_poll) and redraws. Stopping a service is never
 * waited for either: initk answers "asked" and the next lists show it
 * stopping, then stopped.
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

/* ----------------------------------------------------- the asker thread -- */

struct answer {
    bool     read;                  /* initk was asked at least once        */
    int      error;                 /* the list's, 0 fine                    */
    size_t   count;
    size_t   total;                 /* initk's count (may exceed SERVICES_MAX) */
    struct service_row rows[SERVICES_MAX];
    uint64_t at_ms;
    uint64_t serial;                /* changes with every new answer        */
    /* The last action's answer. */
    uint64_t result_serial;
    enum service_action result_action;
    char     result_name[INIT_SERVICE_NAME_SIZE];
    uint8_t  result_flags;
    int      result;
    /* The selected service's last lines (root only). */
    char     log_name[INIT_SERVICE_NAME_SIZE];
    int      log_count;                 /* or a negative error              */
    struct init_log_line log[LOG_SHOWN];
};

static mutex_t lock = MUTEX_INIT;
static cond_t wake = COND_INIT;
static bool thread_running;
static bool active;                 /* the page is shown                    */
static bool refresh_asked;
static bool request_pending;
static enum service_action request_action;
static char request_name[INIT_SERVICE_NAME_SIZE];
static uint8_t request_flags;
static char log_wanted[INIT_SERVICE_NAME_SIZE];    /* the selected one     */
static struct answer shared;        /* under the lock                       */

/* The thread's own buffers (static: too big for its stack). */
static struct init_service_brief briefs[SERVICES_MAX];
static struct init_service_status statuses[SERVICES_MAX];
static int status_errors[SERVICES_MAX];
static struct answer fresh;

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
    for (int i = 0; i < n; i++) {
        status_errors[i] = init_service_name_valid(briefs[i].name)
                         ? init_client_status(briefs[i].name, &statuses[i]) : -EINVAL;
    }
    a->count = services_build(briefs, (size_t)n, statuses, status_errors, a->rows,
                              SERVICES_MAX);
    a->total = total;
    return 0;
}

static int asker(void *unused)
{
    (void)unused;
    uint64_t next = 0;
    for (;;) {
        mutex_lock(&lock);
        for (;;) {
            uint64_t now = uptime_ms();
            if (request_pending || refresh_asked || (active && now >= next))
                break;
            uint64_t wait = active && next > now ? next - now : 60000;
            cond_wait_timeout(&wake, &lock, wait);
        }
        bool act = request_pending;
        enum service_action action = request_action;
        char name[INIT_SERVICE_NAME_SIZE];
        memcpy(name, request_name, sizeof name);
        uint8_t flags = request_flags;
        request_pending = false;
        refresh_asked = false;
        mutex_unlock(&lock);

        int result = 0;
        if (act)
            result = init_client_control(service_action_op(action), name);
        fresh.error = ask_all(&fresh);
        fresh.read = true;
        fresh.at_ms = uptime_ms();
        /* The selected service's lines: root's to read (initk says so
         * too), so nothing is asked for anyone else. */
        mutex_lock(&lock);
        memcpy(fresh.log_name, log_wanted, sizeof fresh.log_name);
        mutex_unlock(&lock);
        fresh.log_count = 0;
        if (fresh.log_name[0] != '\0' && app.our_uid_known && app.our_uid == 0)
            fresh.log_count = init_client_log(fresh.log_name, fresh.log, LOG_SHOWN);

        mutex_lock(&lock);
        uint64_t serial = shared.serial, result_serial = shared.result_serial;
        shared.read = fresh.read;
        shared.error = fresh.error;
        shared.count = fresh.count;
        shared.total = fresh.total;
        memcpy(shared.rows, fresh.rows, fresh.count * sizeof fresh.rows[0]);
        shared.at_ms = fresh.at_ms;
        memcpy(shared.log_name, fresh.log_name, sizeof shared.log_name);
        shared.log_count = fresh.log_count;
        if (fresh.log_count > 0)
            memcpy(shared.log, fresh.log, (size_t)fresh.log_count * sizeof fresh.log[0]);
        shared.serial = serial + 1;
        shared.result_serial = result_serial;
        if (act) {
            shared.result_serial++;
            shared.result_action = action;
            memcpy(shared.result_name, name, sizeof name);
            shared.result_flags = flags;
            shared.result = result;
        }
        mutex_unlock(&lock);
        next = uptime_ms() + EVERY_MS;
    }
    return 0;
}

void services_start(void)
{
    if (thread_running)
        return;
    thread_t t;
    if (thread_create(&t, asker, NULL) == 0) {
        thread_detach(t);
        thread_running = true;
    }
}

void services_set_active(bool on)
{
    if (on)
        services_start();
    mutex_lock(&lock);
    bool was = active;
    active = on;
    if (on && !was)
        refresh_asked = true;           /* at once, not in 2 s */
    cond_signal(&wake);
    mutex_unlock(&lock);
}

void services_refresh_now(void)
{
    mutex_lock(&lock);
    refresh_asked = true;
    cond_signal(&wake);
    mutex_unlock(&lock);
}

/* ------------------------------------------------- the window's copy -- */

static struct answer view;          /* the window thread's                  */
static uint64_t seen_result;
static bool sending;                /* an action is on its way              */

bool services_poll(void)
{
    if (!thread_running)
        return false;
    bool changed = false;
    mutex_lock(&lock);
    if (strcmp(log_wanted, app.service_selected) != 0) {
        /* Another one selected: its lines now, not in 2 s. */
        strlcpy(log_wanted, app.service_selected, sizeof log_wanted);
        refresh_asked = true;
        cond_signal(&wake);
    }
    if (shared.serial != view.serial) {
        view = shared;
        changed = true;
    }
    mutex_unlock(&lock);
    if (changed && view.result_serial != seen_result) {
        seen_result = view.result_serial;
        sending = false;
        char text[400];
        service_error_text(view.result_action, view.result_name, view.result_flags,
                           view.result, text, sizeof text);
        /* Enabled or disabled at boot: whether it lasts, said plainly. */
        if (view.result == 0 && (view.result_action == SERVICE_ENABLE ||
                                 view.result_action == SERVICE_DISABLE)) {
            for (size_t i = 0; i < view.count; i++) {
                const char *note = init_boot_list_text(view.rows[i].boot_list);
                if (strcmp(view.rows[i].name, view.result_name) == 0 && note != NULL) {
                    size_t n = strlen(text);
                    snprintf(text + n, sizeof text - n, " %s", note);
                }
            }
        }
        app_message(view.result != 0 && view.result != -EALREADY, "%s", text);
    }
    return changed;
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
    mutex_lock(&lock);
    request_pending = true;
    request_action = a;
    strlcpy(request_name, name, sizeof request_name);
    request_flags = r != NULL && strcmp(r->name, name) == 0 ? r->flags : 0;
    cond_signal(&wake);
    mutex_unlock(&lock);
    sending = true;
    app_message(false, "Asking initk to %s %s...", service_action_verb(a), name);
}

void services_do(enum service_action a)
{
    struct service_context c;
    services_context(&c);
    char why[96];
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

/* ------------------------------------------------------------- layout -- */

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

struct services_layout {
    struct gfx_rect toolbar, buttons[SERVICE_BUTTONS], summary;
    struct gfx_rect table, head, rows, details;
    size_t visible;
    int32_t x_name, x_desc, x_state, x_pid, x_user, x_boot, x_restarts, x_notes, right;
};

static void compute(const struct layout *l, struct services_layout *d)
{
    struct gfx_rect b = l->body;
    d->toolbar = gfx_rect_make(b.x, b.y, b.w, TOOLBAR_H);
    int32_t x = b.x + 8;
    for (int i = 0; i < SERVICE_BUTTONS; i++) {
        /* The boot button as wide as its longer label: it does not move. */
        int32_t w = look_button_width(i == BUTTON_BOOT ? "Disable at boot" : button_label(i)) + 8;
        d->buttons[i] = gfx_rect_make(x, b.y + 6, w, 32);
        x += w + 8;
    }
    d->summary = gfx_rect_make(x + 8, b.y, b.x + b.w - x - 16, TOOLBAR_H);
    int32_t details_h = b.h > 300 ? DETAILS_H : 0;
    if (b.h > 520 && app.our_uid_known && app.our_uid == 0)
        details_h += LOG_SHOWN * LOG_LINE_H + 8;       /* its last lines */
    int32_t table_h = b.h - TOOLBAR_H - details_h - (details_h > 0 ? 8 : 0);
    if (table_h < 0) table_h = 0;
    d->table = gfx_rect_make(b.x, b.y + TOOLBAR_H, b.w, table_h);
    d->head = gfx_rect_make(b.x, d->table.y, b.w, HEAD_H);
    d->rows = gfx_rect_make(b.x, d->table.y + HEAD_H, b.w,
                            table_h - HEAD_H > 0 ? table_h - HEAD_H : 0);
    d->visible = d->rows.h > 0 ? (size_t)(d->rows.h / ROW_H) : 0;
    d->details = gfx_rect_make(b.x, d->table.y + table_h + 8, b.w, details_h);
    /* Columns: the description takes what is left. */
    int32_t w = b.w;
    d->x_name = b.x + 30;
    d->right = b.x + w - 8;
    d->x_restarts = d->right - 70;
    d->x_boot = d->x_restarts - 90;
    d->x_user = d->x_boot - 100;
    d->x_pid = d->x_user - 60;
    d->x_state = d->x_pid - 150;
    d->x_desc = d->x_name + 120;
    d->x_notes = 0;
    if (d->x_state - d->x_desc < 120)
        d->x_desc = d->x_state;         /* narrow: no description column */
}

/* --------------------------------------------------------------- drawing -- */

static uint32_t state_color(const struct service_row *r)
{
    if (r->flags & INIT_SERVICE_LEFT_OUT)
        return COLOR_TEXT_3;
    switch (r->state) {
    case INIT_STATE_READY:    return LOOK_GOOD;
    case INIT_STATE_FAILED:   return LOOK_DANGER;
    case INIT_STATE_STOPPED:  return COLOR_TEXT_3;
    default:                  return LOOK_WARNING;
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

static void draw_details(struct gfx_surface *s, struct gfx_rect r)
{
    if (r.h <= 0)
        return;
    look_card(s, r);
    const struct service_row *row = services_selected();
    struct gfx_rect inner = gfx_rect_inset(r, 14);
    if (row == NULL) {
        gfx_draw_text_in(s, fonts.normal, inner, "Select a service to see what initk says about it",
                         GFX_ALIGN_CENTER, COLOR_TEXT_3);
        return;
    }
    char line[256], since[48], last[64], notes[96];
    init_since_text(row->since_ms, since, sizeof since);
    if (row->detailed) {
        struct init_service_status st;
        memset(&st, 0, sizeof st);
        st.flags = row->flags;
        st.last_exit = row->last_exit;
        init_last_exit_text(&st, last, sizeof last);
    } else {
        strlcpy(last, "unknown", sizeof last);
    }
    init_flags_text(row->flags, notes, sizeof notes);
    int32_t y = r.y + 10;
    snprintf(line, sizeof line, "%s - %s", row->name,
             row->description[0] ? row->description : "(no description)");
    gfx_draw_text_in(s, fonts.bold, gfx_rect_make(r.x + 14, y, r.w - 28, 20), line,
                     GFX_ALIGN_LEFT, COLOR_TEXT);
    y += 22;
    service_state_text(row, line, sizeof line);
    char text[400];
    snprintf(text, sizeof text, "State: %s, since %s.  Last run ended: %s.", line, since, last);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 14, y, r.w - 28, 20), text,
                     GFX_ALIGN_LEFT, row->state == INIT_STATE_FAILED ? LOOK_DANGER : COLOR_TEXT_2);
    y += 22;
    snprintf(text, sizeof text, "Runs as %s%s%s%s; %s.  %s", row->user[0] ? row->user : "?",
             notes[0] ? " - " : "", notes, (row->flags & INIT_SERVICE_WANTED) ? ", should run"
                                                                            : ", should not run",
             row->boot == INIT_BOOT_REQUIRED ? "starts at every boot (the system needs it)"
             : row->boot == INIT_BOOT_DISABLED
                 ? (row->boot_list == INIT_BOOT_LIST_ENCRYPTED
                        ? "disabled at boot by root (stopped at a boot's first login: "
                          "encrypted homes)"
                        : row->boot_list == INIT_BOOT_LIST_MEMORY
                              ? "disabled by root for this boot only (homes in memory)"
                              : "disabled at boot by root")
                 : "starts at boot",
             !(app.our_uid_known && app.our_uid == 0)
                 ? "Only root may start, stop, restart, enable or disable services." : "");
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 14, y, r.w - 28, 20), text,
                     GFX_ALIGN_LEFT, COLOR_TEXT_3);
    y += 22;
    if (r.y + r.h - y < LOG_SHOWN * LOG_LINE_H)
        return;                         /* no room (or not root): no lines */
    /* Its last lines, newest at the bottom, as `service log` shows them. */
    y += 8;
    if (strcmp(view.log_name, row->name) != 0) {
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(r.x + 14, y, r.w - 28, LOG_LINE_H),
                         "Asking initk for its last lines...", GFX_ALIGN_LEFT, COLOR_TEXT_3);
        return;
    }
    if (view.log_count <= 0) {
        if (view.log_count < 0)
            snprintf(text, sizeof text, "Its last lines can't be read: %s.",
                     error_name(view.log_count));
        else
            snprintf(text, sizeof text, "initk has no lines about it yet.");
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(r.x + 14, y, r.w - 28, LOG_LINE_H), text,
                         GFX_ALIGN_LEFT, COLOR_TEXT_3);
        return;
    }
    for (int k = 0; k < view.log_count && k < LOG_SHOWN; k++) {
        const struct init_log_line *e = &view.log[k];
        char when[24];
        snprintf(when, sizeof when, "%lu.%03lu s", (unsigned long)(e->time_ms / 1000),
                 (unsigned long)(e->time_ms % 1000));
        snprintf(text, sizeof text, "%-11s %s", when, e->text);
        uint32_t color = e->level == INIT_LOG_FAIL ? LOOK_DANGER
                       : e->level == INIT_LOG_WARN ? LOOK_WARNING : COLOR_TEXT_2;
        gfx_draw_text_in(s, fonts.small,
                         gfx_rect_make(r.x + 14, y + k * LOG_LINE_H, r.w - 28, LOG_LINE_H), text,
                         GFX_ALIGN_LEFT, color);
    }
}

void services_draw(struct gfx_surface *s, const struct layout *l)
{
    struct services_layout d;
    compute(l, &d);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, l->body);
    gfx_fill_rect(s, l->body, COLOR_PANEL);

    /* The buttons: greyed out with the reason as initk would answer. */
    struct service_context c;
    services_context(&c);
    char why[96] = "";
    for (int i = 0; i < SERVICE_BUTTONS; i++) {
        char reason[96];
        bool ok = !sending && service_action_allowed(button_action(i), &c, reason,
                                                     sizeof reason);
        if (!ok && why[0] == '\0' && c.has_row)
            strlcpy(why, sending ? "Waiting for initk's answer" : reason, sizeof why);
        look_button(s, d.buttons[i], button_label(i), LOOK_BUTTON_NORMAL,
                    (app.hover_service_button == i ? LOOK_HOT : 0) | (ok ? 0 : LOOK_OFF));
    }
    char text[256];
    const char *problem = unavailable(text, sizeof text);
    if (problem == NULL) {
        size_t ready = 0, failed = 0;
        for (size_t i = 0; i < view.count; i++) {
            ready += view.rows[i].state == INIT_STATE_READY;
            failed += view.rows[i].state == INIT_STATE_FAILED;
        }
        char summary[200];
        snprintf(summary, sizeof summary, "%zu service%s: %zu ready, %zu failed%s%s", view.count,
                 view.count == 1 ? "" : "s", ready, failed, why[0] ? "  \xC2\xB7  " : "", why);
        gfx_draw_text_in(s, fonts.normal, d.summary, summary, GFX_ALIGN_LEFT,
                         failed > 0 ? LOOK_WARNING : COLOR_TEXT_2);
    }

    if (problem != NULL) {
        gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_inset(d.table, 40), problem,
                              GFX_ALIGN_CENTER, COLOR_TEXT_3);
        s->clip = saved;
        return;
    }

    /* The headings. */
    int32_t hy = d.head.y;
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_name, hy, 100, HEAD_H), "Name",
                     GFX_ALIGN_LEFT, COLOR_TEXT_2);
    if (d.x_desc < d.x_state)
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_desc, hy, 120, HEAD_H), "Description",
                         GFX_ALIGN_LEFT, COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_state, hy, 140, HEAD_H), "State",
                     GFX_ALIGN_LEFT, COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_pid, hy, 50, HEAD_H), "PID",
                     GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_user + 12, hy, 88, HEAD_H), "Account",
                     GFX_ALIGN_LEFT, COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_boot + 12, hy, 78, HEAD_H), "At boot",
                     GFX_ALIGN_LEFT, COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_restarts, hy, 62, HEAD_H), "Restarts",
                     GFX_ALIGN_RIGHT, COLOR_TEXT_2);
    gfx_draw_hline(s, d.head.x, d.head.y + d.head.h - 1, d.head.w, COLOR_STROKE);

    /* The rows. */
    if (app.service_scroll + d.visible > view.count)
        app.service_scroll = view.count > d.visible ? view.count - d.visible : 0;
    s->clip = gfx_rect_intersect(saved, d.rows);
    if (view.count == 0)
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.rows.x, d.rows.y + 20, d.rows.w, 24),
                         "initk has no services", GFX_ALIGN_CENTER, COLOR_TEXT_3);
    int selected = selected_index();
    for (size_t i = app.service_scroll; i < view.count && i <= app.service_scroll + d.visible;
         i++) {
        const struct service_row *r = &view.rows[i];
        int32_t y = d.rows.y + (int32_t)(i - app.service_scroll) * ROW_H;
        struct gfx_rect pill = gfx_rect_make(d.rows.x + 2, y + 1, d.rows.w - 4, ROW_H - 2);
        if ((int)i == selected)
            gfx_fill_round_rect(s, pill, 6, COLOR_SELECTED);
        else if ((int)i == app.hover_service)
            gfx_fill_round_rect(s, pill, 6, COLOR_HOVER);
        gfx_fill_circle(s, (float)(d.rows.x + 16), (float)y + ROW_H / 2.0f, 4.0f,
                        state_color(r));
        struct gfx_rect cell = gfx_rect_make(d.x_name, y, d.x_desc - d.x_name - CELL_PAD, ROW_H);
        if (d.x_desc >= d.x_state)
            cell.w = d.x_state - d.x_name - CELL_PAD;
        gfx_draw_text_in(s, fonts.normal, cell, r->name, GFX_ALIGN_LEFT, COLOR_TEXT);
        if (d.x_desc < d.x_state) {
            /* Critical and protected as small tags at the cell's end. */
            char tags[48];
            snprintf(tags, sizeof tags, "%s%s%s",
                     (r->flags & INIT_SERVICE_CRITICAL) ? "critical" : "",
                     (r->flags & INIT_SERVICE_CRITICAL) && (r->flags & INIT_SERVICE_PROTECTED)
                         ? " \xC2\xB7 " : "",
                     (r->flags & INIT_SERVICE_PROTECTED) ? "protected" : "");
            int32_t cell_w = d.x_state - d.x_desc - CELL_PAD;
            int32_t tags_w = tags[0] ? gfx_text_width(fonts.small, tags) + 12 : 0;
            if (tags_w > cell_w / 2)
                tags_w = 0;
            if (tags_w > 0)
                gfx_draw_text_in(s, fonts.small,
                                 gfx_rect_make(d.x_desc + cell_w - tags_w, y, tags_w, ROW_H),
                                 tags, GFX_ALIGN_RIGHT, LOOK_WARNING);
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_desc, y, cell_w - tags_w, ROW_H),
                             r->description, GFX_ALIGN_LEFT, COLOR_TEXT_2);
        }
        service_state_text(r, text, sizeof text);
        gfx_draw_text_in(s, fonts.normal,
                         gfx_rect_make(d.x_state, y, d.x_pid - d.x_state - CELL_PAD + 50, ROW_H),
                         text, GFX_ALIGN_LEFT, state_color(r));
        if (r->pid > 0)
            snprintf(text, sizeof text, "%ld", (long)r->pid);
        else
            strlcpy(text, "-", sizeof text);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_pid, y, 50, ROW_H), text,
                         GFX_ALIGN_RIGHT, COLOR_TEXT_2);
        snprintf(text, sizeof text, "%s", r->user[0] ? r->user : "?");
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_user + 12, y, 88, ROW_H), text,
                         GFX_ALIGN_LEFT, COLOR_TEXT_2);
        /* At boot (K148): "Required" quietly, "Disabled" so it is seen. */
        const char *boot = r->boot == INIT_BOOT_REQUIRED ? "Required"
                         : r->boot == INIT_BOOT_DISABLED ? "Disabled" : "Enabled";
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_boot + 12, y, 78, ROW_H), boot,
                         GFX_ALIGN_LEFT, r->boot == INIT_BOOT_DISABLED ? LOOK_WARNING
                                                                       : COLOR_TEXT_3);
        snprintf(text, sizeof text, "%u", r->restarts);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_restarts, y, 62, ROW_H), text,
                         GFX_ALIGN_RIGHT, r->restarts > 0 ? COLOR_TEXT : COLOR_TEXT_3);
    }
    s->clip = gfx_rect_intersect(saved, l->body);
    draw_details(s, d.details);
    s->clip = saved;
}

/* ---------------------------------------------------------------- input -- */

static void select_row(size_t i, const struct services_layout *d)
{
    if (view.count == 0)
        return;
    if (i >= view.count)
        i = view.count - 1;
    strlcpy(app.service_selected, view.rows[i].name, sizeof app.service_selected);
    if (i < app.service_scroll)
        app.service_scroll = i;
    else if (d->visible > 0 && i >= app.service_scroll + d->visible)
        app.service_scroll = i - d->visible + 1;
}

static void row_menu_chosen(int action)
{
    if (action >= 0 && action < SERVICE_ACTION_COUNT)
        services_do((enum service_action)action);
}

/* The row's menu: the buttons' actions, each greyed out with the reason
 * the buttons give (service_action_allowed), boot choice last. */
static void open_row_menu(int32_t x, int32_t y)
{
    static const char *const labels[SERVICE_ACTION_COUNT] = {
        [SERVICE_START] = "Start", [SERVICE_STOP] = "Stop", [SERVICE_RESTART] = "Restart",
        [SERVICE_ENABLE] = "Enable at boot", [SERVICE_DISABLE] = "Disable at boot",
    };
    static const enum service_action order[] = { SERVICE_START, SERVICE_STOP, SERVICE_RESTART,
                                                 SERVICE_ACTION_COUNT, SERVICE_ENABLE,
                                                 SERVICE_DISABLE };
    struct service_context c;
    services_context(&c);
    struct menu_item items[6];
    int n = 0;
    for (size_t k = 0; k < sizeof order / sizeof order[0]; k++) {
        if (order[k] == SERVICE_ACTION_COUNT) {
            items[n++] = (struct menu_item){ .label = NULL };
            continue;
        }
        char why[96];
        bool ok = !sending && service_action_allowed(order[k], &c, why, sizeof why);
        items[n] = (struct menu_item){ .label = labels[order[k]], .action = (int)order[k],
                                       .enabled = ok,
                                       .danger = order[k] == SERVICE_STOP };
        if (!ok)
            strlcpy(items[n].why, sending ? "Wait for the last action" : why,
                    sizeof items[n].why);
        n++;
    }
    menu_show(x, y, items, n, row_menu_chosen);
}

bool services_pointer(const struct layout *l, const struct input_event *e)
{
    struct services_layout d;
    compute(l, &d);
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool right = (e->changed & BUTTON_RIGHT) && (e->buttons & BUTTON_RIGHT);
    bool changed = false;
    int button = -1;
    for (int i = 0; i < SERVICE_BUTTONS; i++)
        if (gfx_rect_contains(d.buttons[i], e->x, e->y))
            button = i;
    int row = -1;
    if (gfx_rect_contains(d.rows, e->x, e->y)) {
        size_t i = app.service_scroll + (size_t)((e->y - d.rows.y) / ROW_H);
        if (i < view.count)
            row = (int)i;
    }
    if (button != app.hover_service_button || row != app.hover_service) {
        app.hover_service_button = button;
        app.hover_service = row;
        changed = true;
    }
    if (e->wheel != 0 && gfx_rect_contains(d.table, e->x, e->y)) {
        size_t step = 3;
        if (e->wheel > 0)
            app.service_scroll = app.service_scroll > step ? app.service_scroll - step : 0;
        else
            app.service_scroll += step;
        changed = true;
    }
    if (pressed) {
        if (button >= 0) {
            services_do(button_action(button));
            return true;
        }
        if (row >= 0) {
            select_row((size_t)row, &d);
            return true;
        }
    }
    if (right && row >= 0) {
        select_row((size_t)row, &d);
        open_row_menu(e->x, e->y);
        return true;
    }
    return changed;
}

bool services_key(const struct input_event *e)
{
    struct gfx_surface *surface = wm_window_surface(app.window);
    if (surface == NULL)
        return false;
    struct layout l;
    layout_compute(surface, &l);
    struct services_layout d;
    compute(&l, &d);
    int i = selected_index();
    size_t page = d.visible > 1 ? d.visible - 1 : 1;
    switch (e->key) {
    case KEY_UP:        select_row(i <= 0 ? 0 : (size_t)i - 1, &d); return true;
    case KEY_DOWN:      select_row(i < 0 ? 0 : (size_t)i + 1, &d); return true;
    case KEY_PAGE_UP:   select_row(i < 0 || (size_t)i < page ? 0 : (size_t)i - page, &d);
                        return true;
    case KEY_PAGE_DOWN: select_row(i < 0 ? page : (size_t)i + page, &d); return true;
    case KEY_HOME:      select_row(0, &d); return true;
    case KEY_END:       if (view.count > 0) select_row(view.count - 1, &d); return true;
    default:            return false;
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
