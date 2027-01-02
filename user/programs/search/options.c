/*
 * options.c - Search's Settings window (app.h): a second kui window of
 * the same program (kui_window_open), opened by the gear in the status
 * bar, Ctrl+, or the tray menu. Its view describes it from `app` and the
 * state below; its messages come to options_update (kui_msg.window is
 * its number).
 *
 *   +-------------------------------------------------+
 *   |  Search settings                                |
 *   |  [General] [Folders] [Left out]                 |
 *   |  +-------------------------------------------+  |
 *   |  | Refresh the index                         |  |
 *   |  | (1 h) (6 h) (12 h) (24 h) (Never)         |  |
 *   |  | Indexed 2 hours ago        [ Index now ]  |  |
 *   |  +-------------------------------------------+  |
 *   |  | Removable drives                    (o-)  |  |
 *   |  | Hidden files and folders            (-o)  |  |
 *   |  | Minimize to the tray                (o-)  |  |
 *   |  | Start in the tray at login          (-o)  |  |
 *   |  | Ctrl+Space opens Search             (o-)  |  |
 *   |  +-------------------------------------------+  |
 *   +-------------------------------------------------+
 *
 * Folders and Left out are lists of full paths with a Remove button
 * each and a field to add one. Every change is saved at once (prefs.c);
 * a change to where the walk goes indexes again. Esc closes the window,
 * Ctrl+Tab goes to the next page.
 */
#include "app.h"

#define WIN_W     540
#define WIN_H     560
#define PAD       20
#define ROW       44            /* a switch's row                         */
#define LIST_ROW  32            /* a folder in a list                     */
#define FIELD_MAX SEARCH_PLACE_MAX

enum page { PAGE_GENERAL, PAGE_FOLDERS, PAGE_SKIP, PAGE_COUNT };
static const char *const page_names[PAGE_COUNT] = { "General", "Folders", "Left out" };

enum toggle { SW_REMOVABLE, SW_HIDDEN, SW_TRAY, SW_START_TRAY, SW_CTRL_SPACE, SW_COUNT };
static const char *const toggle_names[SW_COUNT] = {
    "Removable drives (USB)", "Hidden files and folders", "Minimize to the tray",
    "Start in the tray at login", "Ctrl+Space opens Search",
};
static const char *const toggle_notes[SW_COUNT] = {
    "Index what is on them while they are plugged in",
    "Names starting with a dot, and those marked hidden",
    "The minimize button puts Search next to the clock",
    "Search waits in the tray, its index ready",
    "Anywhere on the desktop, even from the tray",
};

static struct {
    enum page page;
    bool    start_in_tray;          /* read when opened (startup.conf)    */
    char    field[FIELD_MAX];
    char    message[96];            /* "There is no folder" under the field */
    int     focus_tries;            /* the box to take the keys: tries left */
} o;

static bool toggle_value(int t)
{
    switch (t) {
    case SW_REMOVABLE:  return app.prefs.removable;
    case SW_HIDDEN:     return app.prefs.hidden;
    case SW_TRAY:       return app.prefs.tray;
    case SW_START_TRAY: return o.start_in_tray;
    default:            return app.prefs.ctrl_space;
    }
}

/* ------------------------------------------------------------- the view -- */

/* kui_card with padding of its own (kui_card's is 12 all round). Every
 * card holds a choice of what Search collects: the person's alone
 * (KUI_PERSON_ONLY; audit 17 review M-2, options_update). */
#define card(ui, ...)                                                          \
    kui_column((ui), .background = KUI_TOKEN(KUI_C_CARD),                     \
               .border = KUI_TOKEN(KUI_C_CARD_BORDER), .radius = 8,           \
               .flags = KUI_PERSON_ONLY, __VA_ARGS__)

static void general(kui_ui *ui)
{
    /* the refresh: five choices, then the status and Index now */
    card(ui, KUI_KEY("refresh"), .width = KUI_GROW, .gap = 12,
             .pad = { .left = 16, .top = 14, .right = 16, .bottom = 14 }) {
        kui_text(ui, "Refresh the index", KUI_KEY("title"), .font = KUI_FONT(KUI_F_STRONG));
        kui_row(ui, KUI_KEY("choices"), .gap = 8) {
            for (int i = 0; i < SEARCH_REFRESH_CHOICE_COUNT; i++) {
                char label[16];
                uint32_t h = search_refresh_choices[i];
                if (h == 0)
                    strlcpy(label, "Never", sizeof label);
                else
                    snprintf(label, sizeof label, "Every %u h", h);
                bool on = app.prefs.refresh_hours == h;
                kui_button(ui, label, KUI_KEY_N("every", (uint64_t)i),
                           .variant = on ? KUI_BUTTON_PRIMARY : KUI_BUTTON_NORMAL,
                           .checked = on, .msg = MSG_OPT_REFRESH_0 + (uint32_t)i);
            }
        }
        char status[128];
        index_status(status, sizeof status);
        bool busy = search_indexing();
        kui_row(ui, KUI_KEY("now"), .width = KUI_GROW, .align_y = KUI_CENTER, .gap = 16) {
            kui_text(ui, status, KUI_KEY("status"), .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_2));
            kui_button(ui, busy ? "Indexing..." : "Index now", KUI_KEY("index"),
                       .msg = MSG_OPT_INDEX_NOW, .flags = busy ? KUI_DISABLED : 0);
        }
    }
    /* the switches */
    card(ui, KUI_KEY("switches"), .width = KUI_GROW,
             .pad = { .left = 16, .top = 4, .right = 16, .bottom = 4 }) {
        for (int t = 0; t < SW_COUNT; t++) {
            bool enabled = t != SW_TRAY || tray_available();
            kui_row(ui, KUI_KEY_N("sw", (uint64_t)t), .width = KUI_GROW,
                    .height = KUI_FIXED(ROW), .align_y = KUI_CENTER) {
                kui_column(ui, KUI_KEY("words"), .width = KUI_GROW, .gap = 2) {
                    kui_text(ui, toggle_names[t], KUI_KEY("name"),
                             .color = KUI_TOKEN(enabled ? KUI_C_TEXT : KUI_C_TEXT_3));
                    kui_text(ui, toggle_notes[t], KUI_KEY("note"),
                             .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
                }
                kui_switch(ui, "", KUI_KEY("switch"), .checked = toggle_value(t),
                           .msg = MSG_OPT_SWITCH_0 + (uint32_t)t, .name = toggle_names[t],
                           .flags = enabled ? 0 : KUI_DISABLED);
            }
            if (t + 1 < SW_COUNT)
                kui_separator(ui);
        }
    }
}

static void folder_list(kui_ui *ui, char list[][SEARCH_PLACE_MAX], size_t count, size_t max,
                        const char *title, const char *note, const char *empty)
{
    card(ui, KUI_KEY_N("list", (uint64_t)o.page), .width = KUI_GROW,
             .pad = { .left = 16, .top = 12, .right = 16, .bottom = 16 }) {
        kui_text(ui, title, KUI_KEY("title"), .font = KUI_FONT(KUI_F_STRONG));
        kui_text(ui, note, KUI_KEY("note"), .width = KUI_GROW, .pad = { .top = 4, .bottom = 8 },
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
        if (count == 0)
            kui_text(ui, empty, KUI_KEY("none"), .width = KUI_GROW,
                     .height = KUI_FIXED(LIST_ROW), .color = KUI_TOKEN(KUI_C_TEXT_3));
        for (size_t i = 0; i < count; i++) {
            kui_row(ui, KUI_KEY_N("place", (uint64_t)i), .width = KUI_GROW,
                    .height = KUI_FIXED(LIST_ROW), .align_y = KUI_CENTER, .gap = 16) {
                kui_text(ui, list[i], KUI_KEY("path"), .width = KUI_GROW);
                char what[SEARCH_PLACE_MAX + 16];
                snprintf(what, sizeof what, "Remove %s", list[i]);
                kui_button(ui, "Remove", KUI_KEY("remove"), .variant = KUI_BUTTON_FLAT,
                           .msg = MSG_OPT_REMOVE_0 + (uint32_t)i, .name = what);
            }
            kui_separator(ui);
        }
        kui_row(ui, KUI_KEY("adding"), .width = KUI_GROW, .gap = 8, .pad = { .top = 12 }) {
            kui_field(ui, o.field, KUI_KEY("field"), .width = KUI_GROW, .msg = MSG_OPT_FIELD,
                      .max_length = FIELD_MAX - 1, .placeholder = "/disk1/Photos",
                      .name = "A folder to add");
            bool can = o.field[0] != '\0' && count < max;
            kui_button(ui, "Add", KUI_KEY("add"), .variant = KUI_BUTTON_PRIMARY,
                       .msg = MSG_OPT_ADD, .flags = can ? 0 : KUI_DISABLED);
        }
        if (o.message[0] != '\0')
            kui_text(ui, o.message, KUI_KEY("message"), .pad = { .top = 8 },
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_WARNING));
    }
}

void options_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    kui_column(ui, KUI_KEY("settings"), .width = KUI_GROW, .height = KUI_GROW, .gap = 14,
               .pad = { .left = PAD, .top = 16, .right = PAD, .bottom = PAD },
               .background = KUI_TOKEN(KUI_C_WINDOW)) {
        kui_text(ui, "Search settings", KUI_KEY("heading"), .font = KUI_FONT(KUI_F_TITLE));
        kui_row(ui, KUI_KEY("tabs"), .gap = 6) {
            for (int i = 0; i < PAGE_COUNT; i++)
                kui_tab(ui, page_names[i], KUI_KEY_N("page", (uint64_t)i),
                        .checked = o.page == (enum page)i, .msg = MSG_OPT_PAGE_0 + (uint32_t)i);
        }
        if (o.page == PAGE_GENERAL)
            general(ui);
        else if (o.page == PAGE_FOLDERS)
            folder_list(ui, app.prefs.folders, app.prefs.folder_count, SEARCH_PLACES_MAX,
                        "Folders to index", "Search looks through these and everything in them.",
                        "None: the whole computer (/)");
        else
            folder_list(ui, app.prefs.skip, app.prefs.skip_count, PREFS_SKIP_MAX,
                        "Folders to leave out",
                        "Never indexed. Settings, other homes and the index itself never are.",
                        "Nothing besides the built-in places");
    }
}

/* ------------------------------------------------------------ changes -- */

/* A setting changed: saved now (not in a scene); `walk`, index again. */
static void saved(bool walk)
{
    if (!app.scene) {
        int err = prefs_save(app.settings, &app.prefs);
        if (err < 0)
            app.save_error = err;
    }
    if (walk) {
        app.want_walk = true;
        app.restart_walk = true;
    }
}

static void toggle(int t)
{
    switch (t) {
    case SW_REMOVABLE:
        app.prefs.removable = !app.prefs.removable;
        saved(true);
        return;
    case SW_HIDDEN:
        app.prefs.hidden = !app.prefs.hidden;
        saved(true);
        return;
    case SW_TRAY:
        if (!tray_available())
            return;
        app.prefs.tray = !app.prefs.tray;
        break;
    case SW_START_TRAY:
        /* kept in startup.conf, not search.conf */
        if (app.scene)
            o.start_in_tray = !o.start_in_tray;
        else if (prefs_set_start_in_tray(!o.start_in_tray) == 0)
            o.start_in_tray = prefs_start_in_tray();
        return;
    default:
        app.prefs.ctrl_space = !app.prefs.ctrl_space;
        break;
    }
    saved(false);
}

static void add_folder(void)
{
    char path[FIELD_MAX];
    strlcpy(path, o.field, sizeof path);
    size_t n = strlen(path);
    while (n > 0 && path[n - 1] == ' ')
        path[--n] = '\0';
    struct file_info info;
    if (path[0] != '/') {
        snprintf(o.message, sizeof o.message, "A full path, starting with /");
        return;
    }
    if (file_stat(path, &info) < 0 || info.type != FILE_TYPE_DIR) {
        snprintf(o.message, sizeof o.message, "There is no folder %s", path);
        return;
    }
    bool ok = o.page == PAGE_FOLDERS
        ? prefs_list_add(app.prefs.folders, &app.prefs.folder_count, SEARCH_PLACES_MAX, path)
        : prefs_list_add(app.prefs.skip, &app.prefs.skip_count, PREFS_SKIP_MAX, path);
    if (!ok) {
        snprintf(o.message, sizeof o.message, "Already there, or the list is full");
        return;
    }
    o.message[0] = '\0';
    o.field[0] = '\0';
    saved(true);
}

static void remove_folder(size_t i)
{
    if (o.page == PAGE_FOLDERS) {
        if (i >= app.prefs.folder_count)
            return;
        prefs_list_remove(app.prefs.folders, &app.prefs.folder_count, i);
        /* none left: the whole computer, as the list says */
        if (app.prefs.folder_count == 0)
            prefs_list_add(app.prefs.folders, &app.prefs.folder_count, SEARCH_PLACES_MAX, "/");
    } else {
        if (i >= app.prefs.skip_count)
            return;
        prefs_list_remove(app.prefs.skip, &app.prefs.skip_count, i);
    }
    saved(true);
}

/* The box of a folder list, in the settings window. */
static kui_id field_id(void)
{
    kui_id id = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("settings"));
    id = kui_child_id(id, kui_key_n("list", (uint64_t)o.page));
    return kui_child_id(kui_child_id(id, kui_key("adding")), kui_key("field"));
}

static void go_to(enum page page)
{
    if (o.page == page)
        return;
    o.page = page;
    o.message[0] = '\0';
    o.field[0] = '\0';
    /* a folder list's box takes the keys once it is there: after this
     * update's frame (a timer's message comes after it) */
    o.focus_tries = page == PAGE_GENERAL ? 0 : 3;
    if (o.focus_tries > 0 && app.kui != NULL)
        (void)kui_timer_start(app.kui, MSG_OPT_FOCUS, 1, false);
}

static void focus_box(void)
{
    if (o.focus_tries == 0 || app.options_window == 0)
        return;
    o.focus_tries--;
    kui_ui *ui = kui_window_ui(app.kui, app.options_window);
    if (ui != NULL && kui_act(ui, field_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0) == 0)
        o.focus_tries = 0;
    else if (o.focus_tries > 0)
        (void)kui_timer_start(app.kui, MSG_OPT_FOCUS, 1, false);
}

/* ------------------------------------------------------------- window -- */

void options_open(void)
{
    if (app.options_window != 0 && kui_window_is_open(app.kui, app.options_window)) {
        (void)kui_window_to_front(app.kui, app.options_window);
        return;
    }
    struct kui_window_def def = { .size = sizeof def, .title = "Search settings",
                                  .icon = "search", .width = WIN_W, .height = WIN_H,
                                  .view = options_view, .close_msg = MSG_OPT_CLOSE };
    int id = kui_window_open(app.kui, &def);
    if (id < 0)
        return;                         /* no room for a window: nothing opens */
    app.options_window = (uint32_t)id;
    o.page = PAGE_GENERAL;
    o.message[0] = '\0';
    o.field[0] = '\0';
    o.focus_tries = 0;
    o.start_in_tray = app.scene ? false : prefs_start_in_tray();
}

void options_close(void)
{
    if (app.options_window != 0)
        (void)kui_window_close(app.kui, app.options_window);
    app.options_window = 0;
}

/* Audit 17 review M-2 (K1692): what Search collects is the person's
 * choice. Showing a hidden name, indexing a removable drive, a folder
 * taken off "Left out" (or the last one off "Folders": then the whole
 * computer), Index now - each widens the names in the results, past any
 * folder an agent was granted; and every choice here is kept in the
 * person's settings. So an agent only looks: it may change the page
 * (to read it) and close the window; everything else is refused here,
 * besides KUI_PERSON_ONLY on the cards. Timers an agent's page change
 * started (MSG_OPT_FOCUS) carry its source and stay allowed. */
static bool agent_may(uint32_t msg)
{
    return (msg >= MSG_OPT_PAGE_0 && msg < MSG_OPT_PAGE_0 + PAGE_COUNT) ||
           msg == MSG_OPT_CLOSE || msg == MSG_OPT_FOCUS;
}

static bool options_message(uint32_t msg)
{
    return (msg >= MSG_OPT_PAGE_0 && msg < MSG_OPT_PAGE_0 + PAGE_COUNT) ||
           (msg >= MSG_OPT_REFRESH_0 && msg < MSG_OPT_REFRESH_0 + SEARCH_REFRESH_CHOICE_COUNT) ||
           (msg >= MSG_OPT_SWITCH_0 && msg < MSG_OPT_SWITCH_0 + SW_COUNT) ||
           (msg >= MSG_OPT_REMOVE_0 && msg < MSG_OPT_REMOVE_0 + PREFS_SKIP_MAX) ||
           msg == MSG_OPT_CLOSE || msg == MSG_OPT_INDEX_NOW || msg == MSG_OPT_FIELD ||
           msg == MSG_OPT_ADD || msg == MSG_OPT_FOCUS;
}

bool options_update(const struct kui_msg *m)
{
    if (m->source == KUI_SOURCE_AGENT && options_message(m->msg) && !agent_may(m->msg))
        return true;                    /* refused: the person's choice (K1692) */
    if (m->msg >= MSG_OPT_PAGE_0 && m->msg < MSG_OPT_PAGE_0 + PAGE_COUNT) {
        go_to((enum page)(m->msg - MSG_OPT_PAGE_0));
        return true;
    }
    if (m->msg >= MSG_OPT_REFRESH_0 && m->msg < MSG_OPT_REFRESH_0 + SEARCH_REFRESH_CHOICE_COUNT) {
        uint32_t h = search_refresh_choices[m->msg - MSG_OPT_REFRESH_0];
        if (app.prefs.refresh_hours != h) {
            app.prefs.refresh_hours = h;
            saved(false);
        }
        return true;
    }
    if (m->msg >= MSG_OPT_SWITCH_0 && m->msg < MSG_OPT_SWITCH_0 + SW_COUNT) {
        toggle((int)(m->msg - MSG_OPT_SWITCH_0));
        return true;
    }
    if (m->msg >= MSG_OPT_REMOVE_0 && m->msg < MSG_OPT_REMOVE_0 + PREFS_SKIP_MAX) {
        remove_folder(m->msg - MSG_OPT_REMOVE_0);
        return true;
    }
    switch (m->msg) {
    case MSG_OPT_CLOSE:
        options_close();
        return true;
    case MSG_OPT_FOCUS:
        focus_box();
        return true;
    case MSG_OPT_INDEX_NOW:
        if (!search_indexing())
            app.want_walk = true;
        return true;
    case MSG_OPT_FIELD:
        if (m->text != NULL) {
            size_t n = m->text_len < FIELD_MAX - 1 ? m->text_len : FIELD_MAX - 1;
            memcpy(o.field, m->text, n);
            o.field[n] = '\0';
        }
        if (m->value == KUI_EDIT_SUBMIT && o.field[0] != '\0')
            add_folder();
        else if (m->value != KUI_EDIT_SUBMIT)
            o.message[0] = '\0';
        return true;
    case MSG_OPT_ADD:
        if (o.field[0] != '\0')
            add_folder();
        return true;
    case MSG_KEYS:
        /* keys no element of the window used: Esc closes, Ctrl+Tab pages */
        if (m->window == 0)
            return false;
        if (m->what == KUI_WHAT_KEY && m->value == KUI_KEY_ESCAPE)
            options_close();
        else if (m->what == KUI_WHAT_KEY && m->value == KUI_KEY_TAB && (m->last & KUI_MOD_CTRL))
            go_to((enum page)((o.page + ((m->last & KUI_MOD_SHIFT) ? PAGE_COUNT - 1 : 1)) %
                              PAGE_COUNT));
        return true;
    default:
        return false;
    }
}
