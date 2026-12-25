/*
 * page_startup.c - Apps > Startup apps: the programs started in your own
 * account once you have logged in (as Windows' Settings > Apps > Startup).
 *
 * The list is the person's own (startup.h: /config/startup.conf, i.e.
 * /home/NAME/Settings/startup.conf), read and written with lib/startup.c -
 * the same code the Task Manager's Startup apps page and the desktop's
 * runner use, so the three always agree on what an entry is, which
 * programs may be one and how heavy each was at the last login. Nothing
 * here needs root: the file is the person's, and the programs start with
 * exactly their rights. Root's sessions start none (startup_run refuses
 * uid 0), and the page says so.
 *
 * What it does:
 *   - one row per entry: its name, its command, its impact at the last
 *     login (startup_impact_text, measured by the desktop) and the last
 *     login's result; a switch to start it or not; Remove
 *   - Add an App...: a dialog with the apps that come with Kovalen
 *     (startup_known_apps) and a command line for anything else. The
 *     entry is checked before it is written, with the words the login
 *     would use: startup_check, then SECURITY_CHECK_EXEC (a program
 *     outside the trusted places is refused now, not at the next login)
 *   - the file is looked at again every 2 s (the desktop writes each
 *     login's results; the Task Manager or `config` may change it too)
 *
 * A save that fails is said in a toast, and the page shows the file as
 * it really is again (the change is not kept in memory only).
 */
#include "settingsapp.h"
#include "security.h"
#include "startup.h"

enum { ID_ENABLE = 1, ID_REMOVE, ID_ADD, ID_PICK, ID_COMMAND, ID_OK, ID_CANCEL, ID_TASKS };

#define REFRESH_MS 2000

static struct settings *prefs;          /* domain "startup", the person's  */
static struct startup_entry entries[STARTUP_MAX];
static size_t entry_count;
static uint64_t refreshed_at;
static struct account_entry me;
static bool have_me;

static struct {
    bool open;
    int  pick;                          /* a known app, or -1: the command  */
    char command[STARTUP_COMMAND_MAX];
    char error[160];
} sheet;

static void load(void)
{
    if (prefs == NULL)
        prefs = settings_open(STARTUP_DOMAIN);
    else
        settings_refresh(prefs);
    entry_count = startup_load(prefs, entries, STARTUP_MAX);
    refreshed_at = uptime_ms();
}

static void enter(void)
{
    have_me = identity(&me) == 0;
    load();
}

static bool tick(void)
{
    if (uptime_ms() - refreshed_at < REFRESH_MS)
        return false;
    refreshed_at = uptime_ms();
    if (prefs != NULL && settings_refresh(prefs)) {
        entry_count = startup_load(prefs, entries, STARTUP_MAX);
        return true;
    }
    return false;
}

/* Save, or say why not and show the file as it is. */
static bool save(const char *done)
{
    int err = prefs != NULL ? settings_save(prefs) : -ENOMEM;
    if (err < 0) {
        app_toast(true, "Your startup apps could not be saved: %s.", error_name(err));
        settings_close(prefs);
        prefs = NULL;
        load();                         /* what the file really says */
        return false;
    }
    entry_count = startup_load(prefs, entries, STARTUP_MAX);
    if (done != NULL)
        app_toast(false, "%s", done);
    return true;
}

static void set_enabled(int i, bool on)
{
    if (i < 0 || (size_t)i >= entry_count || entries[i].enabled == on)
        return;
    struct startup_entry e = entries[i];
    e.enabled = on;
    if (startup_store(prefs, &e) < 0) {
        app_toast(true, "%s could not be changed.", e.name);
        return;
    }
    char text[120];
    snprintf(text, sizeof text, "%s %s at your next login.", e.name,
             on ? "will start" : "will not start");
    save(text);
}

static void remove_entry(int i)
{
    if (i < 0 || (size_t)i >= entry_count)
        return;
    char text[120];
    snprintf(text, sizeof text, "%s was removed from your startup apps.", entries[i].name);
    if (startup_remove(prefs, entries[i].id) < 0) {
        app_toast(true, "%s could not be removed.", entries[i].name);
        return;
    }
    save(text);
}

/* Add `e` (checked first, with the login's own words). */
static int add_entry(struct startup_entry *e, char *why, size_t size)
{
    if (entry_count >= STARTUP_MAX) {
        snprintf(why, size, "There are %d startup apps already.", STARTUP_MAX);
        return -ENOSPC;
    }
    if (startup_check(e, why, size) < 0)
        return -EINVAL;
    char path[STARTUP_PROGRAM_MAX + 8];
    startup_program_path(e->program, path, sizeof path);
    int err = security_check_exec(path);
    if (err == -EUNTRUSTED) {
        snprintf(why, size, "%s is not in a trusted place: Kovalen would not run it.", path);
        return err;
    }
    if (err < 0) {
        snprintf(why, size, "%s: %s.", path, err == -ENOENT ? "there is no such program"
                                                            : error_name(err));
        return err;
    }
    startup_new_id(entries, entry_count, e->program, e->id, sizeof e->id);
    if (e->name[0] == '\0')
        startup_default_name(e->program, e->name, sizeof e->name);
    e->enabled = true;
    err = startup_store(prefs, e);
    if (err < 0) {
        snprintf(why, size, "%s.", error_name(err));
        return err;
    }
    char text[120];
    snprintf(text, sizeof text, "%s will start after you log in.", e->name);
    if (!save(text)) {
        snprintf(why, size, "It could not be saved.");
        return -EIO;
    }
    return 0;
}

static bool known_in_list(const char *program)
{
    for (size_t i = 0; i < entry_count; i++)
        if (strcmp(entries[i].program, program) == 0)
            return true;
    return false;
}

static void submit(void)
{
    struct startup_entry e;
    memset(&e, 0, sizeof e);
    const char *const *programs, *const *names;
    size_t known = startup_known_apps(&programs, &names);
    int err;
    if (sheet.pick >= 0 && (size_t)sheet.pick < known) {
        strlcpy(e.program, programs[sheet.pick], sizeof e.program);
        strlcpy(e.name, names[sheet.pick], sizeof e.name);
    } else if (sheet.command[0] != '\0') {
        err = startup_parse_command(sheet.command, &e, sheet.error, sizeof sheet.error);
        if (err < 0)
            return;
    } else {
        strlcpy(sheet.error, "Choose an app, or type a command.", sizeof sheet.error);
        return;
    }
    err = add_entry(&e, sheet.error, sizeof sheet.error);
    if (err == 0)
        sheet.open = false;
}

/* ----------------------------------------------------------------- view -- */

static void view_sheet(kui_ui *ui)
{
    if (!sheet.open)
        return;
    const char *const *programs, *const *names;
    size_t known = startup_known_apps(&programs, &names);
    kui_dialog_open(ui, KUI_P(.flags = PAGE_DIALOG_FLAGS, .key = kui_key("add"), .msg = PM(ID_CANCEL),
                              .width = KUI_FIXED(420), .gap = 10), "Add a Startup App");
    kui_text(ui, "Apps that come with Kovalen", .key = kui_key("known-label"),
             .color = KUI_TOKEN(KUI_C_TEXT_2));
    struct kui_range in;
    kui_list(ui, in, .key = kui_key("known"), .width = KUI_GROW, .height = KUI_FIXED(220),
             .count = (uint32_t)known, .value = sheet.pick, .msg = PM(ID_PICK),
             .item_height = 36, .name = "Apps that come with Kovalen") {
        for (uint32_t i = in.first; i < in.first + in.count && i < known; i++) {
            bool there = known_in_list(programs[i]);
            kui_item(ui, .value = (int32_t)i, KUI_KEY_N("app", i),
                     .checked = (int)i == sheet.pick, .name = names[i]) {
                kui_row(ui, .width = KUI_GROW, .pad = { .left = 8, .right = 8 },
                        .align_y = KUI_CENTER) {
                    kui_text(ui, names[i], .width = KUI_GROW);
                    if (there)
                        kui_text(ui, "in the list", .font = KUI_FONT(KUI_F_CAPTION),
                                 .color = KUI_TOKEN(KUI_C_TEXT_3));
                }
            }
        }
    }
    kui_text(ui, "Or a command", .key = kui_key("command-label"),
             .color = KUI_TOKEN(KUI_C_TEXT_2));
    kui_field(ui, sheet.command, .key = kui_key("command"), .name = "Command",
              .placeholder = "notepad /home/you/todo.txt", .msg = PM(ID_COMMAND),
              .max_length = sizeof sheet.command - 1, .width = KUI_GROW);
    kui_text(ui, "A program in /bin or another trusted place, then its arguments; double "
                 "quotes keep spaces in one. It starts with your rights, never root's.",
             .key = kui_key("note"), .flags = KUI_WRAP, .width = KUI_GROW,
             .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
    if (sheet.error[0] != '\0')
        part_status(ui, sheet.error, DOT_DANGER);
    kui_row(ui, .key = kui_key("buttons"), .width = KUI_GROW, .gap = 8, .align_x = KUI_END) {
        kui_button(ui, "Cancel", .key = kui_key("cancel"), .msg = PM(ID_CANCEL));
        kui_button(ui, "Add", .key = kui_key("ok"), .msg = PM(ID_OK),
                   .variant = KUI_BUTTON_PRIMARY);
    }
    kui_close(ui);
}

static void view(kui_ui *ui)
{
    bool root = have_me && me.uid == 0;
    size_t on = 0;
    for (size_t i = 0; i < entry_count; i++)
        on += entries[i].enabled;
    char line[120];
    if (root)
        strlcpy(line, "Root's sessions start no apps by themselves", sizeof line);
    else if (entry_count == 0)
        strlcpy(line, "Nothing starts by itself when you log in", sizeof line);
    else
        snprintf(line, sizeof line, "%zu of %zu start when you log in", on, entry_count);
    part_hero(ui, ICON_STARTUP, "Startup apps", line, root ? DOT_GREY : DOT_NONE);

    part_heading(ui, "Your startup apps");
    part_card_open(ui, "apps");
    if (entry_count == 0)
        part_value(ui, "No startup apps", "Add an app to have it open after you log in",
                   NULL);
    for (size_t i = 0; i < entry_count; i++) {
        const struct startup_entry *e = &entries[i];
        if (i > 0)
            part_line(ui);
        char command[STARTUP_COMMAND_MAX], detail[STARTUP_COMMAND_MAX + 160];
        startup_command_text(e, command, sizeof command);
        int n = snprintf(detail, sizeof detail, "%s, impact: %s", command,
                         startup_impact_text(e->impact));
        if (n > 0 && (size_t)n < sizeof detail && e->last_start != 0)
            snprintf(detail + n, sizeof detail - (size_t)n, ", last login: %s",
                     e->last_result[0] ? e->last_result : (e->last_ok ? "started" : "failed"));
        kui_row(ui, KUI_KEY_N("entry", (uint64_t)i), .width = KUI_GROW, .gap = 12,
                .min_height = 52, .align_y = KUI_CENTER,
                .pad = { .left = 14, .right = 14, .top = 6, .bottom = 6 }, .name = e->name) {
            kui_column(ui, .width = KUI_GROW, .gap = 2) {
                kui_text(ui, e->name, .flags = KUI_WRAP, .width = KUI_GROW);
                kui_text(ui, detail, .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(e->last_start != 0 && !e->last_ok ? KUI_C_DANGER
                                                                              : KUI_C_TEXT_3),
                         .flags = KUI_WRAP, .width = KUI_GROW);
            }
            kui_button(ui, "Remove", .key = kui_key("remove"), .msg = PMC(ID_REMOVE, i),
                       .name = "Remove from the startup apps");
            kui_switch(ui, "", .key = kui_key("ctl"), .name = "Start when you log in",
                       .checked = e->enabled, .msg = PMC(ID_ENABLE, i));
        }
    }
    part_close(ui);
    part_card_open(ui, "add");
    part_action(ui, "Add an App", "One that comes with Kovalen, or any trusted program",
                "Add...", ID_ADD, 0, PART_PRIMARY, entry_count < STARTUP_MAX && prefs != NULL);
    part_line(ui);
    part_action(ui, "Task Manager", "Its Startup apps tab shows the same list, with more detail", "Open",
                ID_TASKS, 0, PART_NORMAL, true);
    part_close(ui);
    part_note(ui, "Startup apps open after your desktop is on the screen, one after another; "
                  "nothing waits for them, and one that fails is skipped. Impact is what an "
                  "app used in its first 10 seconds at the last login: High is more than 1 s "
                  "of processor time or 3 MB read. Each account has its own list.");
    view_sheet(ui);
}

static void update(int id, int value, const struct kui_msg *m)
{
    switch (id) {
    case ID_ENABLE:
        set_enabled(value, m->value != 0);
        break;
    case ID_REMOVE:
        remove_entry(value);
        break;
    case ID_ADD:
        memset(&sheet, 0, sizeof sheet);
        sheet.pick = -1;
        sheet.open = true;
        break;
    case ID_TASKS:
        app_launch_with("/bin/taskmgr", NULL);
        break;
    case ID_PICK:
        if (m->value >= 0) {
            sheet.pick = (int)m->value;
            sheet.command[0] = '\0';
            sheet.error[0] = '\0';
        }
        if (m->what == KUI_WHAT_ACTIVATE)
            submit();
        break;
    case ID_COMMAND:
        part_text(m, sheet.command, sizeof sheet.command);
        sheet.pick = -1;                /* typing chooses the command */
        sheet.error[0] = '\0';
        if (m->value == KUI_EDIT_SUBMIT)
            submit();
        break;
    case ID_OK:
        submit();
        break;
    case ID_CANCEL:
        sheet.open = false;
        break;
    default:
        break;
    }
}

const struct page page_startup = {
    .name = "Startup apps",
    .key = "apps/startup",
    .aliases = "startup|autostart|login-apps",
    .keywords = "Your startup apps|Start at login=Your startup apps|"
                "Autostart=Your startup apps|Startup impact=Your startup apps|"
                "Add an App|Run at login=Your startup apps",
    .icon = ICON_STARTUP,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,    .person_only = true,
};
