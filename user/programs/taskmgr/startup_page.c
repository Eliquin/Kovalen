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
 * any program by its command line), Remove (Del). Each change is saved
 * at once (atomically, by the settings library); the desktop reads the
 * list at the next login. It shows what happened at the last login - when
 * each was started, and why one was not (not found, not in a trusted
 * place) - and whether it still runs.
 *
 * Who starts them is the desktop, as the person (never root: a session of
 * root starts none), and only what the execution control lets run: this
 * page adds nothing to the trusted places and starts nothing itself.
 */
#include "taskmgr.h"

#define ROW_H       30
#define HEAD_H      30
#define TOOLBAR_H   44
#define NOTE_H      28
#define CELL_PAD    10

/* The menu actions of the Add button (main.c's menu_chosen_action passes
 * them on). */
#define STARTUP_MENU_KNOWN 300          /* + index into startup_known_apps */
#define STARTUP_MENU_OTHER 399

static struct settings *prefs;          /* domain "startup", ours           */
static struct startup_entry entries[STARTUP_MAX];
static size_t entry_count;
static bool loaded;
static uint64_t refreshed_at;

void startup_page_load(void)
{
    if (prefs == NULL)
        prefs = settings_open(STARTUP_DOMAIN);
    else
        settings_refresh(prefs);
    entry_count = startup_load(prefs, entries, STARTUP_MAX);
    loaded = true;
    refreshed_at = uptime_ms();
}

/* Look again now and then: the desktop writes each login's results. */
static void maybe_refresh(void)
{
    if (!loaded) {
        startup_page_load();
        return;
    }
    if (uptime_ms() - refreshed_at >= 2000) {
        refreshed_at = uptime_ms();
        if (prefs != NULL && settings_refresh(prefs))
            entry_count = startup_load(prefs, entries, STARTUP_MAX);
    }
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
    char text[120];
    snprintf(text, sizeof text, "%s was removed from your startup apps.", entries[i].name);
    if (startup_remove(prefs, entries[i].id) < 0) {
        app_message(true, "%s could not be removed.", entries[i].name);
        return;
    }
    if (save(text))
        app.startup_selected[0] = '\0';
}

/* Add a new entry (checked first). */
static int add_entry(struct startup_entry *e, char *why, size_t size)
{
    if (!loaded)
        startup_page_load();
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

static void add_known(size_t index)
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

void startup_menu_chosen(int action)
{
    if (action == STARTUP_MENU_OTHER)
        dialog_add_startup();
    else if (action >= STARTUP_MENU_KNOWN && action < STARTUP_MENU_OTHER)
        add_known((size_t)(action - STARTUP_MENU_KNOWN));
}

static void open_add_menu(int32_t x, int32_t y)
{
    const char *const *programs, *const *names;
    size_t n = startup_known_apps(&programs, &names);
    struct menu_item items[MENU_ITEMS_MAX];
    int count = 0;
    for (size_t i = 0; i < n && count < MENU_ITEMS_MAX - 2; i++) {
        bool there = false;
        for (size_t k = 0; k < entry_count; k++)
            if (strcmp(entries[k].program, programs[i]) == 0)
                there = true;
        items[count] = (struct menu_item){ .label = names[i],
                                           .action = STARTUP_MENU_KNOWN + (int)i,
                                           .enabled = !there };
        if (there)
            strlcpy(items[count].why, "It is in the list already", sizeof items[count].why);
        count++;
    }
    items[count++] = (struct menu_item){ .label = NULL };
    items[count++] = (struct menu_item){ .label = "Other program...",
                                         .action = STARTUP_MENU_OTHER, .enabled = true };
    menu_show(x, y, items, count, startup_menu_chosen);
}

/* -------------------------------------------------------------- layout -- */

enum { BUTTON_ADD, BUTTON_REMOVE, BUTTON_TOGGLE, BUTTON_COUNT };

struct startup_layout {
    struct gfx_rect buttons[BUTTON_COUNT], note, head, rows;
    size_t visible;
    int32_t x_switch, x_name, x_command, x_status, x_impact, x_last, x_result, right;
};

static bool is_root(void)
{
    return app.our_uid_known && app.our_uid == 0;
}

static void compute(const struct layout *l, struct startup_layout *d)
{
    struct gfx_rect b = l->body;
    static const char *const labels[BUTTON_COUNT] = { "Add...", "Remove", "Disable" };
    int32_t x = b.x + 8;
    for (int i = 0; i < BUTTON_COUNT; i++) {
        int32_t w = look_button_width(labels[i]) + 8;
        d->buttons[i] = gfx_rect_make(x, b.y + 6, w, 32);
        x += w + 8;
    }
    int32_t y = b.y + TOOLBAR_H;
    d->note = gfx_rect_make(b.x + 8, y, b.w - 16, NOTE_H);
    y += NOTE_H;
    d->head = gfx_rect_make(b.x, y, b.w, HEAD_H);
    y += HEAD_H;
    d->rows = gfx_rect_make(b.x, y, b.w, b.y + b.h - y > 0 ? b.y + b.h - y : 0);
    d->visible = d->rows.h / ROW_H > 0 ? (size_t)(d->rows.h / ROW_H) : 0;
    d->right = b.x + b.w - 8;
    d->x_switch = b.x + 8;
    d->x_name = b.x + 60;
    d->x_result = d->right - 210;
    d->x_last = d->x_result - 90;
    d->x_impact = d->x_last - 110;
    d->x_status = d->x_impact - 90;
    d->x_command = d->x_name + 150;
    if (d->x_status - d->x_command < 100)
        d->x_command = d->x_status;     /* narrow: no command column */
}

/* --------------------------------------------------------------- drawing -- */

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

void startup_draw(struct gfx_surface *s, const struct layout *l)
{
    maybe_refresh();
    struct startup_layout d;
    compute(l, &d);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, l->body);
    gfx_fill_rect(s, l->body, COLOR_PANEL);

    int sel = selected_index();
    const char *labels[BUTTON_COUNT] = {
        "Add...", "Remove", sel >= 0 && !entries[sel].enabled ? "Enable" : "Disable",
    };
    bool enabled[BUTTON_COUNT] = { entry_count < STARTUP_MAX && prefs != NULL, sel >= 0,
                                   sel >= 0 };
    for (int i = 0; i < BUTTON_COUNT; i++)
        look_button(s, d.buttons[i], labels[i], LOOK_BUTTON_NORMAL,
                    (app.hover_startup_button == i ? LOOK_HOT : 0) | (enabled[i] ? 0 : LOOK_OFF));

    char note[240];
    if (is_root())
        snprintf(note, sizeof note, "You are root: startup apps never start in root's "
                 "session. This list is kept, but nothing in it runs.");
    else
        snprintf(note, sizeof note, "Started in your account after you log in, with your "
                 "rights only, from the places Kovalen trusts. Kept in %s.",
                 prefs != NULL ? settings_path(prefs) : "/config/startup.conf");
    gfx_draw_text_in(s, fonts.normal, d.note, note, GFX_ALIGN_LEFT,
                     is_root() ? LOOK_WARNING : COLOR_TEXT_3);

    int32_t hy = d.head.y;
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_name, hy, 120, HEAD_H), "Name",
                     GFX_ALIGN_LEFT, COLOR_TEXT_2);
    if (d.x_command < d.x_status)
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_command, hy, 120, HEAD_H),
                         "Program", GFX_ALIGN_LEFT, COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_status, hy, 90, HEAD_H), "Status",
                     GFX_ALIGN_LEFT, COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_impact, hy, 108, HEAD_H),
                     "Startup impact", GFX_ALIGN_LEFT, COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_last, hy, 90, HEAD_H), "Last start",
                     GFX_ALIGN_LEFT, COLOR_TEXT_2);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_result, hy, 200, HEAD_H),
                     "At the last login", GFX_ALIGN_LEFT, COLOR_TEXT_2);
    gfx_draw_hline(s, d.head.x, d.head.y + d.head.h - 1, d.head.w, COLOR_STROKE);

    s->clip = gfx_rect_intersect(saved, d.rows);
    if (entry_count == 0)
        gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_inset(d.rows, 30),
                              "No startup apps. Add one to have it open when you log in.",
                              GFX_ALIGN_CENTER, COLOR_TEXT_3);
    char text[STARTUP_COMMAND_MAX];
    for (size_t i = 0; i < entry_count && i <= d.visible; i++) {
        const struct startup_entry *e = &entries[i];
        int32_t y = d.rows.y + (int32_t)i * ROW_H;
        struct gfx_rect pill = gfx_rect_make(d.rows.x + 2, y + 1, d.rows.w - 4, ROW_H - 2);
        if ((int)i == sel)
            gfx_fill_round_rect(s, pill, 6, COLOR_SELECTED);
        else if ((int)i == app.hover_startup)
            gfx_fill_round_rect(s, pill, 6, COLOR_HOVER);
        look_switch(s, d.x_switch + 42, y + ROW_H / 2, e->enabled, 0);
        uint32_t color = e->enabled ? COLOR_TEXT : COLOR_TEXT_3;
        gfx_draw_text_in(s, fonts.normal,
                         gfx_rect_make(d.x_name, y, d.x_command - d.x_name - CELL_PAD, ROW_H),
                         e->name, GFX_ALIGN_LEFT, color);
        if (d.x_command < d.x_status) {
            startup_command_text(e, text, sizeof text);
            gfx_draw_text_in(s, fonts.normal,
                             gfx_rect_make(d.x_command, y, d.x_status - d.x_command - CELL_PAD,
                                           ROW_H), text, GFX_ALIGN_LEFT, COLOR_TEXT_2);
        }
        bool running = still_running(e);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_status, y, 88, ROW_H),
                         running ? "Running" : e->enabled ? "Enabled" : "Disabled",
                         GFX_ALIGN_LEFT, running ? LOOK_GOOD : color);
        /* Startup impact (K146): the rating, thresholds in startup.h. */
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_impact, y, 106, ROW_H),
                         startup_impact_text(e->impact), GFX_ALIGN_LEFT,
                         e->impact == STARTUP_IMPACT_HIGH   ? LOOK_WARNING
                         : e->impact == STARTUP_IMPACT_NONE ? COLOR_TEXT_3 : COLOR_TEXT_2);
        if (e->last_start > 0)
            format_clock(e->last_start, text, sizeof text);
        else
            strlcpy(text, "-", sizeof text);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(d.x_last, y, 88, ROW_H), text,
                         GFX_ALIGN_LEFT, COLOR_TEXT_2);
        gfx_draw_text_in(s, fonts.normal,
                         gfx_rect_make(d.x_result, y, d.right - d.x_result, ROW_H),
                         e->last_result[0] ? e->last_result : "-", GFX_ALIGN_LEFT,
                         e->last_result[0] && !e->last_ok ? LOOK_DANGER : COLOR_TEXT_3);
    }
    s->clip = saved;
}

/* ---------------------------------------------------------------- input -- */

bool startup_pointer(const struct layout *l, const struct input_event *e)
{
    struct startup_layout d;
    compute(l, &d);
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool changed = false;
    int button = -1;
    for (int i = 0; i < BUTTON_COUNT; i++)
        if (gfx_rect_contains(d.buttons[i], e->x, e->y))
            button = i;
    int row = -1;
    if (gfx_rect_contains(d.rows, e->x, e->y)) {
        size_t i = (size_t)((e->y - d.rows.y) / ROW_H);
        if (i < entry_count)
            row = (int)i;
    }
    if (button != app.hover_startup_button || row != app.hover_startup) {
        app.hover_startup_button = button;
        app.hover_startup = row;
        changed = true;
    }
    if (!pressed)
        return changed;
    int sel = selected_index();
    switch (button) {
    case BUTTON_ADD:
        if (entry_count < STARTUP_MAX && prefs != NULL)
            open_add_menu(d.buttons[BUTTON_ADD].x, d.buttons[BUTTON_ADD].y +
                                                     d.buttons[BUTTON_ADD].h + 2);
        return true;
    case BUTTON_REMOVE:
        remove_selected();
        return true;
    case BUTTON_TOGGLE:
        if (sel >= 0)
            set_enabled(sel, !entries[sel].enabled);
        return true;
    default:
        break;
    }
    if (row >= 0) {
        strlcpy(app.startup_selected, entries[row].id, sizeof app.startup_selected);
        /* A click on the switch flips it. */
        if (e->x >= d.x_switch && e->x < d.x_switch + 48)
            set_enabled(row, !entries[row].enabled);
        return true;
    }
    return changed;
}

bool startup_key(const struct input_event *e)
{
    int sel = selected_index();
    switch (e->key) {
    case KEY_UP:
        if (entry_count > 0)
            strlcpy(app.startup_selected, entries[sel <= 0 ? 0 : sel - 1].id,
                    sizeof app.startup_selected);
        return true;
    case KEY_DOWN:
        if (entry_count > 0)
            strlcpy(app.startup_selected,
                    entries[sel < 0 ? 0 : (size_t)sel + 1 < entry_count ? sel + 1 : sel].id,
                    sizeof app.startup_selected);
        return true;
    case KEY_SPACE:
        if (sel >= 0)
            set_enabled(sel, !entries[sel].enabled);
        return sel >= 0;
    case KEY_DELETE:
        remove_selected();
        return true;
    case KEY_INSERT:
        dialog_add_startup();
        return true;
    default:
        return false;
    }
}
