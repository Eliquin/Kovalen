/*
 * startup_page.c - the Startup apps page: the programs started in your
 * account after you log in, as Windows' Startup apps.
 *
 *   [on ]  Notepad      notepad /home/alice/todo.txt   Enabled   09:12:03  started (process 41)
 *   [off]  Music        music                          Disabled  -
 *
 * The list is the person's own (startup.h: /config/startup.conf, i.e.
 * their home's Settings), so this page edits only theirs: Enable /
 * Disable (the switch, or Space), Add (an app that comes with Kovalen, or
 * any program by its command line; Insert), Remove (Del). Each change is
 * saved at once (atomically, by the settings library); the desktop reads
 * the list at the next login. It shows what happened at the last login -
 * when each was started, and why one was not (not found, not in a trusted
 * place) - and whether it still runs.
 *
 * Who starts them is the desktop, as the person (never root: a session of
 * root starts none), and only what the execution control lets run: this
 * page adds nothing to the trusted places and starts nothing itself.
 *
 * THE PERSON'S ALONE (audit 17 H1). A startup app runs at every later
 * login with the person's full rights, outside any agent's identity,
 * grants and stop switch, so every change here - the switches, Enable /
 * Disable, Remove, a known app from the Add menu, and Add in the Add box
 * (button and Enter) - is KUI_PERSON_ONLY and refused again in update
 * for anything but the person. An agent may read the list, choose a row,
 * open the Add menu and fill in the Add box for the person to confirm.
 * Remove says the command line that went, so it can be added again.
 *
 * The page looks at the file again every 2 s while it is shown (a kui
 * timer, main.c): the desktop writes each login's results into it.
 */
#include "taskmgr.h"

#define ROW_H       30
#define HEAD_H      30
#define TOOLBAR_H   44
#define NOTE_H      28
#define CELL_PAD    10

static struct settings *prefs;          /* domain "startup", ours           */
static struct startup_entry entries[STARTUP_MAX];
static size_t entry_count;
static bool loaded;

void startup_page_load(void)
{
    if (prefs == NULL)
        prefs = settings_open(STARTUP_DOMAIN);
    else
        settings_refresh(prefs);
    entry_count = prefs != NULL ? startup_load(prefs, entries, STARTUP_MAX) : 0;
    loaded = true;
}

void startup_scene(const struct startup_entry *list, size_t count)
{
    if (prefs != NULL)
        settings_close(prefs);
    prefs = NULL;                       /* nothing is saved: changes say so */
    if (count > STARTUP_MAX)
        count = STARTUP_MAX;
    memcpy(entries, list, count * sizeof list[0]);
    entry_count = count;
    loaded = true;
}

/* The timer's look: the desktop writes each login's results. True if
 * the list changed. */
bool startup_page_poll(void)
{
    if (!loaded) {
        startup_page_load();
        return true;
    }
    if (prefs != NULL && settings_refresh(prefs)) {
        entry_count = startup_load(prefs, entries, STARTUP_MAX);
        return true;
    }
    return false;
}

static int selected_index(void)
{
    for (size_t i = 0; i < entry_count; i++)
        if (strcmp(entries[i].id, app.startup_selected) == 0)
            return (int)i;
    return -1;
}

/* Save, or say why not and show the file as it is. */
static bool save(const char *done)
{
    int err = prefs != NULL ? settings_save(prefs) : -ENOMEM;
    if (err < 0) {
        app_message(true, "Your startup apps could not be saved: %s.", error_name(err));
        settings_close(prefs);
        prefs = NULL;
        startup_page_load();            /* what the file really says */
        return false;
    }
    entry_count = startup_load(prefs, entries, STARTUP_MAX);
    if (done != NULL)
        app_message(false, "%s", done);
    return true;
}

static void set_enabled(int i, bool on)
{
    if (i < 0 || (size_t)i >= entry_count)
        return;
    if (prefs == NULL) {
        app_message(true, "%s could not be changed: your settings can't be opened.",
                    entries[i].name);
        return;
    }
    struct startup_entry e = entries[i];
    e.enabled = on;
    if (startup_store(prefs, &e) < 0) {
        app_message(true, "%s could not be changed.", e.name);
        return;
    }
    char text[120];
    snprintf(text, sizeof text, "%s %s at your next login.", e.name,
             on ? "will start" : "will not start");
    save(text);
}

static void remove_selected(void)
{
    int i = selected_index();
    if (i < 0) {
        app_message(false, "Select a startup app first.");
        return;
    }
    /* Said with its command line (audit 17 H1): what went, so the person
     * can add it again as it was. */
    char text[sizeof app.message], command[STARTUP_COMMAND_MAX];
    startup_command_text(&entries[i], command, sizeof command);
    snprintf(text, sizeof text, "%s (%s) was removed from your startup apps.", entries[i].name,
             command);
    if (prefs == NULL || startup_remove(prefs, entries[i].id) < 0) {
        app_message(true, "%s could not be removed.", entries[i].name);
        return;
    }
    if (save(text))
        app.startup_selected[0] = '\0';
}

/* Add a new entry (checked first). */
static int add_entry(struct startup_entry *e, char *why, size_t size)
{
    if (app.root_task) {                /* every way of adding comes here */
        snprintf(why, size, "adding a startup app is " ROOT_TASK_NOT_HERE);
        return -EPERM;
    }
    if (!loaded)
        startup_page_load();
    if (prefs == NULL) {
        snprintf(why, size, "your settings can't be opened");
        return -ENOMEM;
    }
    if (entry_count >= STARTUP_MAX) {
        snprintf(why, size, "there are %d startup apps already", STARTUP_MAX);
        return -ENOSPC;
    }
    if (startup_check(e, why, size) < 0)
        return -EINVAL;
    /* What the kernel would answer at login: a program outside the
     * trusted places is refused now, with the same words. */
    char path[STARTUP_PROGRAM_MAX + 8];
    startup_program_path(e->program, path, sizeof path);
    int err = security_check_exec(path);
    if (err == -EUNTRUSTED) {
        snprintf(why, size, "%s is not in a trusted place: Kovalen would not run it", path);
        return err;
    }
    if (err < 0) {
        snprintf(why, size, "%s: %s", path, err == -ENOENT ? "there is no such program"
                                                           : error_name(err));
        return err;
    }
    startup_new_id(entries, entry_count, e->program, e->id, sizeof e->id);
    if (e->name[0] == '\0')
        startup_default_name(e->program, e->name, sizeof e->name);
    e->enabled = true;
    err = startup_store(prefs, e);
    if (err < 0) {
        snprintf(why, size, "%s", error_name(err));
        return err;
    }
    char text[120];
    snprintf(text, sizeof text, "%s will start after you log in.", e->name);
    if (!save(text)) {
        snprintf(why, size, "it could not be saved");
        return -EIO;
    }
    strlcpy(app.startup_selected, e->id, sizeof app.startup_selected);
    return 0;
}

int startup_add_command(const char *command, char *why, size_t size)
{
    struct startup_entry e;
    memset(&e, 0, sizeof e);
    int err = startup_parse_command(command, &e, why, size);
    if (err < 0)
        return err;
    return add_entry(&e, why, size);
}

size_t startup_known(const char *const **names, bool *there, size_t max)
{
    const char *const *programs;
    size_t n = startup_known_apps(&programs, names);
    if (n > max)
        n = max;
    for (size_t i = 0; i < n; i++) {
        there[i] = false;
        for (size_t k = 0; k < entry_count; k++)
            if (strcmp(entries[k].program, programs[i]) == 0)
                there[i] = true;
    }
    return n;
}

void startup_add_known(size_t index)
{
    const char *const *programs, *const *names;
    size_t n = startup_known_apps(&programs, &names);
    if (index >= n)
        return;
    struct startup_entry e;
    memset(&e, 0, sizeof e);
    strlcpy(e.program, programs[index], sizeof e.program);
    strlcpy(e.name, names[index], sizeof e.name);
    char why[120];
    if (add_entry(&e, why, sizeof why) < 0)
        app_message(true, "%s can't be a startup app: %s.", names[index], why);
}

/* ------------------------------------------------------------- the view -- */

enum { BUTTON_ADD, BUTTON_REMOVE, BUTTON_TOGGLE, BUTTON_COUNT };

struct columns {
    int32_t name, command, status, impact, last, result, right;
    bool    has_command;
};

static void columns_of(int32_t w, struct columns *c)
{
    c->right = w - 8;
    c->name = 60;
    c->result = c->right - 210;
    c->last = c->result - 90;
    c->impact = c->last - 110;
    c->status = c->impact - 90;
    c->command = c->name + 150;
    c->has_command = c->status - c->command >= 100;
    if (!c->has_command)
        c->command = c->status;         /* narrow: no command column */
}

static bool is_root(void)
{
    return app.our_uid_known && app.our_uid == 0;
}

/* Still running from the last login? (Its pid, its name, ours.) */
static bool still_running(const struct startup_entry *e)
{
    if (e->last_pid <= 0)
        return false;
    const char *slash = strrchr(e->program, '/');
    const char *base = slash != NULL ? slash + 1 : e->program;
    const struct monitor *m = &app.monitor;
    for (size_t i = 0; i < m->row_count; i++)
        if (m->rows[i].pid == e->last_pid && !m->rows[i].finished &&
            strcmp(m->rows[i].name, base) == 0 && (!app.our_uid_known ||
                                                   m->rows[i].uid == app.our_uid))
            return true;
    return false;
}

static void cell(kui_ui *ui, uint64_t key, const char *text, int32_t w,
                 enum kui_color_token color)
{
    kui_text(ui, text, .key = key, .width = KUI_FIXED(w > 0 ? w : 0), .height = KUI_GROW,
             .color = KUI_TOKEN(color));
}

static void row(kui_ui *ui, size_t i, const struct columns *c, int sel)
{
    const struct startup_entry *e = &entries[i];
    char command[STARTUP_COMMAND_MAX], last[32], label[200];
    enum kui_color_token color = e->enabled ? KUI_C_TEXT : KUI_C_TEXT_3;
    bool running = still_running(e);
    const char *status = running ? "Running" : e->enabled ? "Enabled" : "Disabled";
    if (e->last_start > 0)
        format_clock(e->last_start, last, sizeof last);
    else
        strlcpy(last, "-", sizeof last);
    snprintf(label, sizeof label, "%s, %s", e->name, status);
    kui_item(ui, .value = (int32_t)i, KUI_KEY_N("app", i), .checked = (int)i == sel,
             .name = label) {
        kui_row(ui, KUI_KEY("cells"), .width = KUI_GROW, .height = KUI_GROW,
                .align_y = KUI_CENTER, .pad = { .left = 8 }) {
            kui_row(ui, KUI_KEY("switch-cell"), .width = KUI_FIXED(c->name - 8),
                    .align_y = KUI_CENTER) {
                kui_switch(ui, "", KUI_KEY("switch"), .checked = e->enabled,
                           .msg = MSG_ST_SWITCH_0 + (uint32_t)i, .flags = KUI_PERSON_ONLY,
                           .name = e->enabled ? "Starts at login" : "Doesn't start at login");
            }
            cell(ui, kui_key("name"), e->name, c->command - c->name - CELL_PAD, color);
            kui_box(ui, .width = KUI_FIXED(CELL_PAD));
            if (c->has_command) {
                startup_command_text(e, command, sizeof command);
                cell(ui, kui_key("program"), command, c->status - c->command - CELL_PAD,
                     KUI_C_TEXT_2);
                kui_box(ui, .width = KUI_FIXED(CELL_PAD));
            }
            cell(ui, kui_key("status"), status, 88, running ? KUI_C_GOOD : color);
            kui_box(ui, .width = KUI_FIXED(c->impact - c->status - 88));
            /* Startup impact (K146): the rating, thresholds in startup.h. */
            cell(ui, kui_key("impact"), startup_impact_text(e->impact), 106,
                 e->impact == STARTUP_IMPACT_HIGH   ? KUI_C_WARNING
                 : e->impact == STARTUP_IMPACT_NONE ? KUI_C_TEXT_3 : KUI_C_TEXT_2);
            kui_box(ui, .width = KUI_FIXED(c->last - c->impact - 106));
            cell(ui, kui_key("last"), last, 88, KUI_C_TEXT_2);
            kui_box(ui, .width = KUI_FIXED(c->result - c->last - 88));
            cell(ui, kui_key("result"), e->last_result[0] ? e->last_result : "-",
                 c->right - c->result,
                 e->last_result[0] && !e->last_ok ? KUI_C_DANGER : KUI_C_TEXT_3);
        }
    }
}

kui_id startup_add_button_id(void)
{
    static const char *const path[] = { "tm", "body", "content", "page", "startup", "toolbar",
                                        "add" };
    return view_id(path, 7);
}

void startup_view(kui_ui *ui)
{
    if (!loaded)
        startup_page_load();
    int32_t w = app.body_w, h = app.body_h;
    if (w <= 0 || h <= 0)
        return;
    struct columns c;
    columns_of(w, &c);
    int sel = selected_index();
    kui_column(ui, KUI_KEY("startup"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_row(ui, KUI_KEY("toolbar"), .width = KUI_GROW, .height = KUI_FIXED(TOOLBAR_H),
                .pad = { .left = 8, .top = 6, .bottom = 6 }, .gap = 8) {
            /* K539: run as administrator, a startup command added here
             * would be root's - off, as Run new task is. */
            bool can_add = entry_count < STARTUP_MAX && prefs != NULL && !app.root_task;
            kui_button(ui, "Add...", KUI_KEY("add"), .msg = MSG_ST_ADD,
                       .width = KUI_FIXED(text_width_points(ui, KUI_F_BODY, "Add...") + 40),
                       .height = KUI_FIXED(32), .flags = can_add ? 0 : KUI_DISABLED,
                       .tooltip = can_add ? "Add a startup app"
                                : app.root_task ? "Adding a startup app is " ROOT_TASK_NOT_HERE
                                : prefs == NULL ? "Your settings can't be opened"
                                                : "The list is full");
            kui_button(ui, "Remove", KUI_KEY("remove"), .msg = MSG_ST_REMOVE,
                       .width = KUI_FIXED(text_width_points(ui, KUI_F_BODY, "Remove") + 40),
                       .height = KUI_FIXED(32),
                       .flags = KUI_PERSON_ONLY | (sel >= 0 ? 0 : KUI_DISABLED),
                       .tooltip = sel >= 0 ? "Remove it from your startup apps (Del)"
                                           : "Select a startup app first");
            const char *toggle = sel >= 0 && !entries[sel].enabled ? "Enable" : "Disable";
            kui_button(ui, toggle, KUI_KEY("toggle"), .msg = MSG_ST_TOGGLE,
                       .width = KUI_FIXED(text_width_points(ui, KUI_F_BODY, "Disable") + 40),
                       .height = KUI_FIXED(32),
                       .flags = KUI_PERSON_ONLY | (sel >= 0 ? 0 : KUI_DISABLED),
                       .tooltip = sel >= 0 ? "Switch it on or off for your next login (Space)"
                                           : "Select a startup app first");
        }
        char note[240];
        if (is_root())
            snprintf(note, sizeof note, "You are root: startup apps never start in root's "
                     "session. This list is kept, but nothing in it runs.");
        else
            snprintf(note, sizeof note, "Started in your account after you log in, with your "
                     "rights only, from the places Kovalen trusts. Kept in %s.",
                     prefs != NULL ? settings_path(prefs) : "/config/startup.conf");
        kui_row(ui, KUI_KEY("note"), .width = KUI_GROW, .height = KUI_FIXED(NOTE_H),
                .pad = { .left = 8, .right = 8 }) {
            kui_text(ui, note, KUI_KEY("text"), .width = KUI_GROW, .height = KUI_GROW,
                     .color = KUI_TOKEN(is_root() ? KUI_C_WARNING : KUI_C_TEXT_3));
        }
        kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .height = KUI_FIXED(HEAD_H - 1)) {
            kui_box(ui, .width = KUI_FIXED(c.name));
            cell(ui, kui_key("name"), "Name", c.command - c.name, KUI_C_TEXT_2);
            if (c.has_command)
                cell(ui, kui_key("program"), "Program", c.status - c.command, KUI_C_TEXT_2);
            cell(ui, kui_key("status"), "Status", c.impact - c.status, KUI_C_TEXT_2);
            cell(ui, kui_key("impact"), "Startup impact", c.last - c.impact, KUI_C_TEXT_2);
            cell(ui, kui_key("last"), "Last start", c.result - c.last, KUI_C_TEXT_2);
            cell(ui, kui_key("result"), "At the last login", c.right - c.result, KUI_C_TEXT_2);
        }
        kui_separator(ui);
        if (entry_count == 0) {
            kui_column(ui, KUI_KEY("empty"), .width = KUI_GROW, .height = KUI_GROW,
                       .pad = KUI_EDGES(30)) {
                kui_text(ui, "No startup apps. Add one to have it open when you log in.",
                         KUI_KEY("text"), .width = KUI_GROW, .flags = KUI_WRAP,
                         .text_align = KUI_CENTER, .color = KUI_TOKEN(KUI_C_TEXT_3));
            }
        } else {
            /* A list: it scrolls (before the move, rows past the window's
             * bottom could not be reached). */
            struct kui_range in;
            kui_list(ui, in, KUI_KEY("rows"), .width = KUI_GROW, .height = KUI_GROW,
                     .count = (uint32_t)entry_count, .item_height = ROW_H, .value = sel,
                     .msg = MSG_ST_ROWS, .name = "Startup apps") {
                for (uint32_t i = in.first; i < in.first + in.count && i < entry_count; i++)
                    row(ui, i, &c, sel);
            }
        }
    }
}

/* ---------------------------------------------------------------- input -- */

static void open_add_menu(void)
{
    if (entry_count >= STARTUP_MAX || prefs == NULL)
        return;
    struct gfx_rect r;
    kui_ui *ui = kui_app_ui(app.kui);
    if (!kui_rect_of(ui, startup_add_button_id(), &r))
        r = gfx_rect_make(8, 8, 0, 0);
    app_open_menu(MENU_STARTUP_ADD, r.x, r.y + r.h + 2);
}

bool startup_refuse_agent(const struct kui_msg *m)
{
    if (m->source == KUI_SOURCE_PERSON)
        return false;
    app_message(true, "Only the person can change the startup apps: they run at every login "
                      "with the person's rights. An agent's change was refused.");
    return true;
}

bool startup_update(const struct kui_msg *m)
{
    int sel = selected_index();
    if (m->msg >= MSG_ST_SWITCH_0 && m->msg < MSG_ST_SWITCH_0 + STARTUP_MAX) {
        if (startup_refuse_agent(m))
            return true;
        int i = (int)(m->msg - MSG_ST_SWITCH_0);
        if ((size_t)i < entry_count) {
            strlcpy(app.startup_selected, entries[i].id, sizeof app.startup_selected);
            set_enabled(i, m->value != 0);
        }
        return true;
    }
    switch (m->msg) {
    case MSG_ST_ROWS:
        if (m->value >= 0 && (size_t)m->value < entry_count)
            strlcpy(app.startup_selected, entries[m->value].id, sizeof app.startup_selected);
        return true;
    case MSG_ST_ADD:
        if (app.root_task)
            app_message(true, "Adding a startup app is " ROOT_TASK_NOT_HERE ".");
        else
            open_add_menu();
        return true;
    case MSG_ST_REMOVE:
        if (!startup_refuse_agent(m))
            remove_selected();
        return true;
    case MSG_ST_TOGGLE:
        if (!startup_refuse_agent(m) && sel >= 0)
            set_enabled(sel, !entries[sel].enabled);
        return true;
    default:
        return false;
    }
}

bool startup_key(int32_t key, uint32_t mods)
{
    if (mods != 0)
        return false;
    int sel = selected_index();
    switch (key) {
    case KUI_KEY_UP:
        if (entry_count > 0)
            strlcpy(app.startup_selected, entries[sel <= 0 ? 0 : sel - 1].id,
                    sizeof app.startup_selected);
        return true;
    case KUI_KEY_DOWN:
        if (entry_count > 0)
            strlcpy(app.startup_selected,
                    entries[sel < 0 ? 0 : (size_t)sel + 1 < entry_count ? sel + 1 : sel].id,
                    sizeof app.startup_selected);
        return true;
    case KUI_KEY_SPACE:
    case ' ':
        if (sel >= 0)
            set_enabled(sel, !entries[sel].enabled);
        return sel >= 0;
    case KUI_KEY_DELETE:
        remove_selected();
        return true;
    case KUI_KEY_INSERT:
        dialog_add_startup();
        return true;
    default:
        return false;
    }
}
