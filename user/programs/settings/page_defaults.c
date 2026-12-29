/*
 * page_defaults.c - Apps > Default apps: which app opens each type of
 * file (as Windows' Settings > Apps > Default apps).
 *
 * The choices live in the "defaultapps" settings domain and are read by
 * fileops' default_apps.c, which is what Files, the desktop's icons and
 * the Run box open a file with - so a choice made here is the one every
 * place uses, at once, with nothing to restart. Their Open with menus put
 * the default first and end with "Choose the default app...", which opens
 * this page.
 *
 * For each type (Pictures, Music, Video, Text files, Documents, PDF
 * files, Archives, App packages, Other files) the person picks one of
 * Kovalen's apps, an installed app with a window, or any program on the
 * computer by its place, through the system's file chooser. A choice is
 * checked before it is written (default_app_check: a program, that the
 * person may run, nobody else may change, in a trusted place) and the
 * refusal says why; a choice that no longer works (a program deleted, an
 * app uninstalled) is shown with the reason, and files of that type open
 * with Kovalen's own app meanwhile.
 *
 * The page is the person's alone (person_only): an agent may read every
 * choice in the meaning tree, but not change one (docs/AI.md 3.1).
 *
 * Web and e-mail links are not here: nothing on Kovalen opens a link yet
 * (no browser, no e-mail app), and a setting nothing reads would be a
 * fake (PLAN.md K893).
 */
#include "settingsapp.h"
#include "fileops/fileops.h"
#include "app_catalog.h"

enum { ID_CHANGE = 1, ID_RESET, ID_PICK, ID_USE, ID_BROWSE, ID_CANCEL };

#define REFRESH_MS 5000

/* What each type opens with now, as the page shows it. */
static struct {
    struct default_choice choice;       /* as stored                        */
    char title[64];                     /* what the person calls it         */
    char problem[160];                  /* why it can't be used now, or ""  */
} now[DT_COUNT];
static uint64_t refreshed_at;

/* The apps the dialog offers: Kovalen's own (with a program) and the
 * installed ones with a window. */
#define CANDIDATES_MAX 64
struct candidate {
    struct default_choice choice;
    char title[64];
    bool suggested;                     /* opens this type well             */
};
static struct candidate candidates[CANDIDATES_MAX];
static int candidate_count;
static struct app_catalog catalog;
static bool catalog_ready;

static struct {
    bool              open;
    enum default_type type;
    int               pick;             /* a candidate, or -1               */
    char              error[200];
} sheet;

static void load(void)
{
    for (int t = 0; t < DT_COUNT; t++) {
        default_app_read((enum default_type)t, &now[t].choice);
        default_choice_title((enum default_type)t, &now[t].choice, now[t].title,
                             sizeof now[t].title);
        if (default_app_check(&now[t].choice, now[t].problem, sizeof now[t].problem) == 0)
            now[t].problem[0] = '\0';
        else if (now[t].problem[0] == '\0')
            strlcpy(now[t].problem, "It can't be used now.", sizeof now[t].problem);
    }
    refreshed_at = uptime_ms();
}

static void enter(void)
{
    load();
}

static bool tick(void)
{
    if (uptime_ms() - refreshed_at < REFRESH_MS || sheet.open)
        return false;
    load();                             /* `config` or a removed app */
    return true;
}

static void leave(void)
{
    sheet.open = false;
}

/* Does built-in program `program` open type `t` well (the dialog's
 * "Suggested")? The type's own, and Paint for pictures. */
static bool suggested_for(enum default_type t, const char *program)
{
    const struct default_type_info *info = default_type_info(t);
    if (info != NULL && strcmp(info->builtin, program) == 0)
        return true;
    return t == DT_PICTURES && strcmp(program, "paint") == 0;
}

static void add_candidate(enum default_choice_kind kind, const char *value, const char *title,
                          bool suggested)
{
    if (candidate_count >= CANDIDATES_MAX)
        return;
    struct candidate *c = &candidates[candidate_count];
    c->choice.kind = kind;
    strlcpy(c->choice.value, value, sizeof c->choice.value);
    strlcpy(c->title, title, sizeof c->title);
    c->suggested = suggested;
    candidate_count++;
}

/* The dialog's list for type t: Kovalen's own app for it first, then the
 * suggested ones, then the others by the Start menu's order, then the
 * installed apps. */
static void fill_candidates(enum default_type t)
{
    candidate_count = 0;
    const struct default_type_info *info = default_type_info(t);
    char builtin_title[96];
    snprintf(builtin_title, sizeof builtin_title, "%s (Kovalen's choice)",
             info != NULL ? info->builtin_title : "Notepad");
    add_candidate(DC_BUILTIN, "", builtin_title, true);
    const struct app_catalog_builtin *list;
    size_t n = app_catalog_builtins(&list);
    for (int pass = 0; pass < 2; pass++)
        for (size_t i = 0; i < n; i++) {
            if (list[i].program == NULL || list[i].own != NULL)
                continue;
            bool good = suggested_for(t, list[i].program);
            if (good != (pass == 0))
                continue;
            if (info != NULL && strcmp(list[i].program, info->builtin) == 0)
                continue;               /* it is the first entry */
            if (default_name_ok(list[i].program))
                add_candidate(DC_SYSTEM, list[i].program, list[i].title, good);
        }
    if (!catalog_ready) {
        app_catalog_init(&catalog);
        catalog_ready = true;
    }
    (void)app_catalog_refresh(&catalog);
    for (int i = 0; i < catalog.count; i++) {
        const struct app_catalog_app *a = &catalog.apps[i];
        if (a->argument[0] != '\0' || !default_name_ok(a->name))
            continue;                   /* a command-line app */
        const char *title = app_catalog_titled(&catalog, a->name);
        bool good = info != NULL && strcmp(a->name, info->builtin) == 0;
        add_candidate(DC_APP, a->name, title != NULL ? title : a->name, good);
    }
}

static bool same_choice(const struct default_choice *a, const struct default_choice *b)
{
    return a->kind == b->kind && strcmp(a->value, b->value) == 0;
}

static void open_sheet(enum default_type t)
{
    if ((unsigned)t >= DT_COUNT)
        return;
    memset(&sheet, 0, sizeof sheet);
    sheet.type = t;
    sheet.pick = -1;
    fill_candidates(t);
    for (int i = 0; i < candidate_count; i++)
        if (same_choice(&candidates[i].choice, &now[t].choice))
            sheet.pick = i;
    sheet.open = true;
}

/* Write choice c for the dialog's type; true if it was. */
static bool use(const struct default_choice *c)
{
    enum default_type t = sheet.type;
    const struct default_type_info *info = default_type_info(t);
    if (app_root_task()) {
        strlcpy(sheet.error, "Settings run as administrator doesn't change anyone's default "
                "apps: open Settings as yourself.", sizeof sheet.error);
        return false;
    }
    char why[200] = "";
    int err = default_app_write(t, c, why, sizeof why);
    if (err < 0) {
        snprintf(sheet.error, sizeof sheet.error, "%s",
                 why[0] != '\0' ? why : error_name(err));
        return false;
    }
    load();
    app_toast(false, "%s now open with %s.", info != NULL ? info->title : "Files",
              now[t].title);
    sheet.open = false;
    return true;
}

static void reset_all(void)
{
    if (app_root_task()) {
        app_toast(true, "Settings run as administrator doesn't change default apps.");
        return;
    }
    int err = default_apps_reset();
    load();
    if (err < 0)
        app_toast(true, "The default apps couldn't be reset: %s.", error_name(err));
    else
        app_toast(false, "Every type of file opens with Kovalen's own apps again.");
}

/* ----------------------------------------------------------------- view -- */

static void view_sheet(kui_ui *ui)
{
    if (!sheet.open)
        return;
    const struct default_type_info *info = default_type_info(sheet.type);
    char title[80];
    snprintf(title, sizeof title, "Open %s with", info != NULL ? info->title : "files");
    kui_dialog_open(ui, KUI_P(.flags = PAGE_DIALOG_FLAGS, .key = kui_key("choose"),
                              .msg = PM(ID_CANCEL), .width = KUI_FIXED(440), .gap = 10), title);
    struct kui_range in;
    kui_list(ui, in, .key = kui_key("apps"), .width = KUI_GROW, .height = KUI_FIXED(240),
             .count = (uint32_t)candidate_count, .value = sheet.pick, .msg = PM(ID_PICK),
             .item_height = 36, .name = "Apps") {
        for (uint32_t i = in.first; i < in.first + in.count && i < (uint32_t)candidate_count;
             i++) {
            const struct candidate *c = &candidates[i];
            kui_item(ui, .value = (int32_t)i, KUI_KEY_N("app", i),
                     .checked = (int)i == sheet.pick, .name = c->title) {
                kui_row(ui, .width = KUI_GROW, .pad = { .left = 8, .right = 8 },
                        .align_y = KUI_CENTER) {
                    kui_text(ui, c->title, .width = KUI_GROW);
                    if (c->suggested && c->choice.kind != DC_BUILTIN)
                        kui_text(ui, "Suggested", .font = KUI_FONT(KUI_F_CAPTION),
                                 .color = KUI_TOKEN(KUI_C_TEXT_3));
                    else if (c->choice.kind == DC_APP)
                        kui_text(ui, "Installed app", .font = KUI_FONT(KUI_F_CAPTION),
                                 .color = KUI_TOKEN(KUI_C_TEXT_3));
                }
            }
        }
    }
    kui_text(ui, "Or any program on this computer, by its place. It must be a program you "
                 "may run, that no other account may change, in a trusted place (Privacy & "
                 "Security).",
             .key = kui_key("note"), .flags = KUI_WRAP, .width = KUI_GROW,
             .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
    if (sheet.error[0] != '\0')
        part_status(ui, sheet.error, DOT_DANGER);
    kui_row(ui, .key = kui_key("buttons"), .width = KUI_GROW, .gap = 8, .align_x = KUI_END) {
        kui_button(ui, "Choose a Program...", .key = kui_key("browse"), .msg = PM(ID_BROWSE),
                   .name = "Choose a program by its place",
                   .flags = app_root_task() ? KUI_DISABLED : 0);
        kui_box(ui, .key = kui_key("space"), .width = KUI_GROW, .height = KUI_FIXED(1));
        kui_button(ui, "Cancel", .key = kui_key("cancel"), .msg = PM(ID_CANCEL));
        kui_button(ui, "Use", .key = kui_key("ok"), .msg = PM(ID_USE),
                   .variant = KUI_BUTTON_PRIMARY, .flags = sheet.pick >= 0 ? 0 : KUI_DISABLED);
    }
    kui_close(ui);
}

static void view(kui_ui *ui)
{
    int chosen = 0, broken = 0;
    for (int t = 0; t < DT_COUNT; t++) {
        chosen += now[t].choice.kind != DC_BUILTIN;
        broken += now[t].problem[0] != '\0';
    }
    char line[120];
    if (broken > 0)
        snprintf(line, sizeof line, "%d of your choices can't be used now: Kovalen's own app "
                 "opens those", broken);
    else if (chosen == 0)
        strlcpy(line, "Every type of file opens with Kovalen's own app", sizeof line);
    else
        snprintf(line, sizeof line, "%d type%s of file open with an app you chose", chosen,
                 chosen == 1 ? "" : "s");
    part_hero(ui, ICON_APPS, "Default apps", line, broken > 0 ? DOT_WARNING : DOT_NONE);

    part_heading(ui, "Open files with");
    part_card_open(ui, "types");
    for (int t = 0; t < DT_COUNT; t++) {
        const struct default_type_info *info = default_type_info((enum default_type)t);
        if (t > 0)
            part_line(ui);
        char detail[256];
        if (now[t].problem[0] != '\0')
            snprintf(detail, sizeof detail, "%s can't be used: %s %s opens them meanwhile.",
                     now[t].title, now[t].problem, info->builtin_title);
        else
            strlcpy(detail, info->examples, sizeof detail);
        char name[96];
        snprintf(name, sizeof name, "Change the default app for %s", info->title);
        part_row_open(ui, info->title, detail);
        kui_button(ui, now[t].title, .key = kui_key("ctl"), .msg = PMC(ID_CHANGE, t),
                   .name = name);
        part_close(ui);
    }
    part_close(ui);
    part_note(ui, "Files, the desktop and the Run box open a file with the app chosen here; "
                  "their Open with menus show it first. A program file always runs itself, "
                  "and a folder opens in Files.");

    part_heading(ui, "Links");
    part_card_open(ui, "links");
    part_value(ui, "Web links and e-mail links",
               "Kovalen has no web browser or e-mail app yet, so nothing opens a link. When "
               "one comes, its links are chosen here.",
               "Not available");
    part_close(ui);

    part_heading(ui, "Reset");
    part_card_open(ui, "reset");
    part_action(ui, "Reset to Kovalen's apps", "Every type of file opens with the app Kovalen "
                "comes with", "Reset", ID_RESET, 0, PART_NORMAL, chosen > 0 && !app_root_task());
    part_close(ui);
    view_sheet(ui);
}

static void chosen_program(const struct kui_msg *m)
{
    if (m->value >= 0)
        handle_close((int)m->value);    /* the opened file: not needed */
    if (m->value == -ECANCELED)
        return;
    if (m->value < 0) {
        snprintf(sheet.error, sizeof sheet.error, "That file couldn't be opened: %s.",
                 error_name((int)m->value));
        return;
    }
    struct default_choice c = { .kind = DC_PATH };
    if (m->text == NULL || m->text_len == 0 || m->text_len >= sizeof c.value) {
        strlcpy(sheet.error, "The chosen path is too long.", sizeof sheet.error);
        return;
    }
    memcpy(c.value, m->text, m->text_len);
    c.value[m->text_len] = '\0';
    (void)use(&c);                      /* checked there; the refusal shown */
}

static void update(int id, int value, const struct kui_msg *m)
{
    switch (id) {
    case ID_CHANGE:
        open_sheet((enum default_type)value);
        break;
    case ID_RESET:
        reset_all();
        break;
    case ID_PICK:
        if (m->value >= 0 && m->value < candidate_count) {
            sheet.pick = (int)m->value;
            sheet.error[0] = '\0';
            if (m->what == KUI_WHAT_ACTIVATE)
                (void)use(&candidates[sheet.pick].choice);
        }
        break;
    case ID_USE:
        if (sheet.pick >= 0 && sheet.pick < candidate_count)
            (void)use(&candidates[sheet.pick].choice);
        break;
    case ID_BROWSE:
        if (m->what == KUI_WHAT_CHOSEN) {
            if (sheet.open)
                chosen_program(m);
            else if (m->value >= 0)
                handle_close((int)m->value);
            break;
        }
        if (app_root_task())
            break;
        sheet.error[0] = '\0';
        int r = app_choose(ID_BROWSE, WM_CHOOSE_OPEN, "/", "");
        if (r < 0)
            snprintf(sheet.error, sizeof sheet.error,
                     r == -EBUSY ? "A file chooser is open already."
                                 : "The file chooser couldn't be opened: %s.",
                     error_name(r));
        break;
    case ID_CANCEL:
        sheet.open = false;
        break;
    default:
        break;
    }
}

const struct page page_defaults = {
    .name = "Default apps",
    .key = "apps/defaults",
    .aliases = "defaults|default-apps|defaultapps|open-with",
    .keywords = "Open files with|Open with=Open files with|File types=Open files with|"
                "Pictures|Music|Video|Text files|Documents|PDF files|Archives|App packages|"
                "Other files|Photos=Pictures|Zip=Archives|Kapp=App packages|"
                "Links|Web links=Links|Browser=Links|E-mail=Links|Email=Links|Mail=Links|"
                "Reset to Kovalen's apps|Reset defaults=Reset to Kovalen's apps",
    .icon = ICON_APPS,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
    .leave = leave,
    .person_only = true,
};
