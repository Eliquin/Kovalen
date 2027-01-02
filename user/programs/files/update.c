/*
 * update.c - the explorer's update: every message the window gets (from
 * the person's keys and pointer, from an agent's kui_act, from timers
 * and tasks) turned into a call into main.c or commands.c.
 *
 * kui's list does the list's own keys (arrows, Shift and Ctrl with them,
 * Page Up/Down, Home/End, Enter, Space, Ctrl+A) and the pointer's clicks
 * on items; it says what the person did (MSG_LIST with KUI_WHAT_PRESS,
 * TOGGLE, RANGE...), and the selection - the items' own flags - is
 * changed here. The keys no element used come as MSG_KEYS: the
 * explorer's shortcuts, which are the same as before the move to kui
 * (README's Files section lists them).
 *
 * After every message, the work that waited for a box to close runs
 * (run_pending), so a question's answer acts once the box is gone.
 */
#include "files.h"

#define FIND_RESET_MS       1000    /* type-to-find: a pause starts afresh */
#define REFRESH_ON_FOCUS_MS 1000
#define WATCH_MS            2000

/* -------------------------------------------------------- type to find -- */

static char find_text[64];
static size_t find_length;
static uint64_t find_time;

/* Type-to-find: jump to the next item whose name starts with what was
 * typed in the last second. */
static void type_to_find(const char *bytes, size_t n)
{
    uint64_t now = uptime_ms();
    if (now - find_time > FIND_RESET_MS)
        find_length = 0;
    find_time = now;
    if (n == 0 || find_length + n >= sizeof find_text)
        return;
    memcpy(find_text + find_length, bytes, n);
    find_length += n;
    size_t count = app.list.count;
    if (count == 0)
        return;
    /* A single letter steps to the NEXT match (pressing "d" again goes
     * to the next "d..."); a longer prefix refines from the current. */
    size_t start = app.focus < 0 ? 0 : (size_t)app.focus + (find_length == n ? 1 : 0);
    for (size_t k = 0; k < count; k++) {
        size_t i = (start + k) % count;
        if (name_starts_with(item_name(&app.list, &app.list.items[i]), find_text, find_length)) {
            select_only((long)i);
            return;
        }
    }
}

/* ------------------------------------------------------ the path box -- */

static bool address_had_focus;

static void address_open(void)
{
    kui_ui *ui = kui_app_ui(app.kapp);
    if (!app.address_editing)
        strlcpy(app.address_text, app.mode == MODE_FOLDER ? app.list.path : "",
                sizeof app.address_text);
    app.address_editing = true;
    address_had_focus = false;
    kui_focus_soon(ui, view_address_id());
    kui_text_select(ui, view_address_id(), 0, (uint32_t)strlen(app.address_text));
}

static void address_close(void)
{
    app.address_editing = false;
    address_had_focus = false;
    strlcpy(app.address_text, app.mode == MODE_FOLDER ? app.list.path : "",
            sizeof app.address_text);
}

/* -------------------------------------------------------------- menus -- */

/* The Menu key or Shift+F10 with the keyboard outside the list: the menu
 * of the focused item (or of the folder), below it. */
static void menu_at_focus(void)
{
    kui_ui *ui = kui_app_ui(app.kapp);
    struct gfx_rect r;
    if (app.mode == MODE_COMPUTER) {
        if (kui_rect_of(ui, view_card_id(app.card_focus), &r))
            open_card_menu(app.card_focus, r.x + 40, r.y + r.h / 2);
        return;
    }
    int32_t x = 40, y = 120;
    if (kui_rect_of(ui, view_list_id(), &r)) {
        x = r.x + 40;
        y = r.y + 4;
    }
    if (app.selected > 0 && app.focus >= 0 && kui_rect_of(ui, view_item_id(app.focus), &r)) {
        x = r.x + (app.icons ? r.w / 2 : 40);
        y = r.y + r.h;
    }
    open_context_menu(x, y);
}

/* The toolbar's "..." button: the folder's own menu, under the button. */
static void folder_menu(void)
{
    struct gfx_rect r;
    clear_selection();
    if (kui_rect_of(kui_app_ui(app.kapp), view_button_id("more"), &r))
        open_context_menu(r.x + r.w, r.y + r.h + 4);
    else
        open_context_menu(40, 80);
}

/* --------------------------------------------------------------- keys -- */

static void delete_key(bool shift)
{
    if (shift || app.in_trash) {
        if (command_enabled(CMD_DELETE))
            command_run(CMD_DELETE);
    } else if (command_enabled(CMD_TRASH)) {
        command_run(CMD_TRASH);
    } else if (app.selected > 0 && app.trash[0] == '\0') {
        command_run(CMD_DELETE);        /* no Trash at all: ask, then for good */
    }
}

static void escape_key(kui_id focused)
{
    if (job_cancel() || count_cancel() || load_stop())
        return;                         /* the work first */
    if (focused == view_address_id() && app.address_editing) {
        address_close();
        return;
    }
    if (focused == view_search_id()) {
        if (app.search_text[0] != '\0')
            search_set("", 0);
        kui_focus_soon(kui_app_ui(app.kapp), view_list_id());
        return;
    }
    find_length = 0;
    if (app.selected == 0 && app.search_text[0] != '\0')
        search_set("", 0);
    clear_selection();
}

/* The Computer page's keys that its card list doesn't take. */
static void command_if(enum command c)
{
    if (command_enabled(c))
        command_run(c);
}

static void key(const struct kui_msg *m)
{
    uint32_t k = (uint32_t)m->value, mods = (uint32_t)m->last;
    bool ctrl = (mods & KUI_MOD_CTRL) != 0, shift = (mods & KUI_MOD_SHIFT) != 0;
    bool alt = (mods & KUI_MOD_ALT) != 0;
    kui_ui *ui = kui_app_ui(app.kapp);
    kui_id focused = kui_focused(ui);

    if (k == KUI_KEY_BACK) {
        go_history(-1);
        return;
    }
    if (k == KUI_KEY_FORWARD) {
        go_history(1);
        return;
    }
    if (alt) {
        switch (k) {
        case KUI_KEY_LEFT:  go_history(-1); break;
        case KUI_KEY_RIGHT: go_history(1); break;
        case KUI_KEY_UP:    go_up(); break;
        case 'd':           address_open(); break;
        case KUI_KEY_HOME:
            if (app.home[0] != '\0')
                navigate(app.home, true);
            break;
        case KUI_KEY_ENTER: command_run(CMD_PROPERTIES); break;
        case KUI_KEY_F4:    kui_quit(app.kapp, 0); break;
        default: break;
        }
        return;
    }
    /* In the path box or the search field, only these. */
    bool in_field = focused != 0 && (focused == view_address_id() || focused == view_search_id());
    switch (k) {
    case KUI_KEY_ESCAPE: escape_key(focused); return;
    case KUI_KEY_F5:     command_run(CMD_REFRESH); return;
    case KUI_KEY_F4:     address_open(); return;
    case KUI_KEY_MENU:   menu_at_focus(); return;
    case KUI_KEY_F10:
        if (shift)
            menu_at_focus();
        return;
    case KUI_KEY_DOWN:
        if (focused == view_search_id()) {
            /* To the results: the first one selected. */
            kui_focus_soon(ui, view_list_id());
            if (app.list.count > 0 && app.selected == 0)
                select_only(0);
        }
        return;
    default:
        break;
    }
    if (ctrl) {
        switch (k) {
        case 'l': address_open(); return;
        case 'f': kui_focus_soon(ui, view_search_id()); return;
        case 'w': kui_quit(app.kapp, 0); return;
        case 'r': command_run(CMD_REFRESH); return;
        case '1': set_view(false); return;
        case '2': set_view(true); return;
        default: break;
        }
    }
    if (in_field)
        return;                         /* the rest is the field's (or nothing) */
    if (app.mode == MODE_COMPUTER) {
        if (k == KUI_KEY_BACKSPACE)
            go_history(-1);
        return;
    }
    switch (k) {
    case KUI_KEY_BACKSPACE: go_up(); return;
    case KUI_KEY_F2:        command_if(CMD_RENAME); return;
    case KUI_KEY_DELETE:    delete_key(shift); return;
    case KUI_KEY_ENTER:     command_run(CMD_OPEN); return;
    default: break;
    }
    if (ctrl) {
        switch (k) {
        case 'a': command_run(CMD_SELECT_ALL); return;
        case 'i': command_run(CMD_INVERT_SELECTION); return;
        case 'c': command_if(CMD_COPY); return;
        case 'x': command_if(CMD_CUT); return;
        case 'v': command_run(CMD_PASTE); return;
        case 'd': command_if(CMD_STAR); return;
        case 'z': command_run(CMD_UNDO); return;
        case 'y': command_run(CMD_REDO); return;
        case 'n':
            if (shift)
                command_if(CMD_NEW_FOLDER);
            return;
        default: return;
        }
    }
}

/* ------------------------------------------------------------ the list -- */

static void list_message(const struct kui_msg *m)
{
    long i = (long)m->value;
    bool valid = i >= 0 && i < (long)app.list.count;
    find_length = 0;
    switch (m->what) {
    case KUI_WHAT_PRESS:
        if (valid)
            select_only(i);
        else
            clear_selection();
        break;
    case KUI_WHAT_TOGGLE:
        if (valid) {
            set_selected(i, !app.list.items[i].selected);
            set_focus(i);
            app.anchor = i;
        }
        break;
    case KUI_WHAT_RANGE:
    case KUI_WHAT_RANGE_ADD:
        if (valid || (m->last >= 0 && m->last < (long)app.list.count))
            select_range(app.anchor >= 0 ? app.anchor : i, (long)m->last,
                         m->what == KUI_WHAT_RANGE_ADD);
        break;
    case KUI_WHAT_ALL:
        command_run(CMD_SELECT_ALL);
        break;
    case KUI_WHAT_CURRENT:
        if (valid)
            set_focus(i);
        break;
    case KUI_WHAT_ACTIVATE:
        if (valid) {
            if (!app.list.items[i].selected)
                select_only(i);
            command_run(CMD_OPEN);
        }
        break;
    case KUI_WHAT_MENU:
        if (!valid)
            clear_selection();
        else if (!app.list.items[i].selected)
            select_only(i);
        else
            set_focus(i);
        open_context_menu(m->x, m->y);
        break;
    case KUI_WHAT_DRAG:
        if (!valid)
            break;
        if (!app.list.items[i].selected)
            select_only(i);
        start_drag();
        break;
    default:
        break;
    }
}

static void cards_message(const struct kui_msg *m)
{
    int i = (int)m->value;
    if (i < 0 || i >= app.volume_count)
        return;
    app.card_focus = i;
    if (m->what == KUI_WHAT_ACTIVATE)
        open_volume(i);                 /* mounts it first if it isn't */
    else if (m->what == KUI_WHAT_MENU)
        open_card_menu(i, m->x, m->y);
}

/* Which place sent it: a place's own .value is not its number (a nav
 * item says 1 when pressed, a drive's is its bar's fill), so by its id. */
static int place_of(kui_id element)
{
    for (int i = 0; i < app.place_count; i++)
        if (view_place_id(i) == element)
            return i;
    return -1;
}

static void place_message(const struct kui_msg *m)
{
    int i = place_of(m->element);
    if (i < 0)
        return;
    if (m->what == KUI_WHAT_MENU) {
        open_place_menu(i, m->x, m->y);
        return;
    }
    const struct place *p = &app.places[i];
    if (p->kind == PLACE_DRIVE) {
        open_volume(p->volume);         /* mounts one that isn't */
        return;
    }
    char target[FILE_PATH_MAX];
    strlcpy(target, p->path, sizeof target);
    navigate(target, true);
}

static void head_message(const struct kui_msg *m)
{
    /* (A heading's .value is the direction it asks for: which one it is
     * comes from its id.) */
    static const enum sort_key keys[COL_COUNT] = { SORT_NAME, SORT_DATE, SORT_TYPE, SORT_SIZE };
    if (m->what != KUI_WHAT_PRESS)
        return;
    for (int c = 0; c < COL_COUNT; c++)
        if (m->element == view_head_id((enum column)c))
            sort_by(keys[c], true);
}

static void crumb_message(const struct kui_msg *m)
{
    static struct crumb crumbs[MAX_CRUMBS];
    int n = view_crumbs(crumbs, MAX_CRUMBS);
    if (m->value < 0 || m->value >= n)
        return;
    if (m->value == n - 1 && strcmp(crumbs[n - 1].target, app.list.path) == 0)
        return;                         /* where we are */
    char target[FILE_PATH_MAX];
    strlcpy(target, crumbs[m->value].target, sizeof target);
    navigate(target, true);
}

static void address_message(const struct kui_msg *m)
{
    if (m->text != NULL) {
        size_t n = m->text_len < sizeof app.address_text - 1 ? m->text_len
                                                             : sizeof app.address_text - 1;
        memcpy(app.address_text, m->text, n);
        app.address_text[n] = '\0';
    }
    if (m->value != KUI_EDIT_SUBMIT)
        return;
    char typed[FILE_PATH_MAX];
    strlcpy(typed, app.address_text, sizeof typed);
    address_close();
    if (typed[0] != '\0')
        navigate(typed, true);
    kui_focus_soon(kui_app_ui(app.kapp), view_list_id());
}

static void search_message(const struct kui_msg *m)
{
    if (m->value == KUI_EDIT_SUBMIT) {
        kui_focus_soon(kui_app_ui(app.kapp), view_list_id());
        if (app.list.count > 0 && app.selected == 0)
            select_only(0);
        return;
    }
    if (m->text != NULL)
        search_set(m->text, m->text_len);
}

/* --------------------------------------------------------------- setup -- */

int files_setup(kui_app *a, void *user)
{
    (void)user;
    app.kapp = a;
    int err = view_templates(kui_app_ui(a));
    if (err < 0) {
        files_log("can't add the window's templates: %s", error_name(err));
        return err;
    }
    if (!app.headless) {
        int e = kui_accept_drops(a, MSG_DROP);
        if (e < 0 && e != -ENOSYS)
            files_log("drops can't come to this window: %s", error_name(e));
    }
    files_timer(MSG_WATCH, WATCH_MS, true);
    if (!app.scene)
        files_start();
    return 0;
}

/* -------------------------------------------------------------- update -- */

static void handle(kui_app *a, const struct kui_msg *m)
{
    switch (m->msg) {
    case MSG_KEYS:
        if (m->what == KUI_WHAT_KEY)
            key(m);
        else if (m->what == KUI_WHAT_TEXT && m->text != NULL && app.mode != MODE_COMPUTER) {
            kui_id f = kui_focused(kui_app_ui(a));
            if (f != view_address_id() && f != view_search_id())
                type_to_find(m->text, m->text_len);
        }
        break;
    case MSG_CLOSE:        kui_quit(a, 0); break;
    case MSG_BACK:         go_history(-1); break;
    case MSG_FORWARD:      go_history(1); break;
    case MSG_UP:           go_up(); break;
    case MSG_REFRESH_BUTTON: command_run(CMD_REFRESH); break;
    case MSG_CRUMB:        crumb_message(m); break;
    case MSG_EDIT_PATH:    address_open(); break;
    case MSG_ADDRESS:      address_message(m); break;
    case MSG_SEARCH:       search_message(m); break;
    case MSG_VIEW_LIST:    set_view(false); break;
    case MSG_VIEW_ICONS:   set_view(true); break;
    case MSG_FOLDER_MENU:  folder_menu(); break;
    case MSG_PLACE:        place_message(m); break;
    case MSG_EJECT:
        if (m->value >= 0 && m->value < app.place_count &&
            app.places[m->value].kind == PLACE_DRIVE) {
            char target[FILE_PATH_MAX];
            strlcpy(target, app.places[m->value].path, sizeof target);
            eject_drive(target);
        }
        break;
    case MSG_HEAD:         head_message(m); break;
    case MSG_LIST:         list_message(m); break;
    case MSG_CARDS:        cards_message(m); break;
    case MSG_STATUS_CLOSE: app.status[0] = '\0'; break;
    case MSG_COMMAND:
        if (m->value >= 0 && m->value < CMD_COUNT && command_enabled((enum command)m->value))
            command_run((enum command)m->value);
        break;
    case MSG_DROP:         drop_message(m); break;
    case MSG_LOADED:       load_done(m); files_start_fallback(); break;
    case MSG_LOAD_TICK:    load_tick(); break;
    case MSG_JOB_DONE:     job_done(m); break;
    case MSG_JOB_TICK:     job_tick(); break;
    case MSG_COUNTED:      counted(m); break;
    case MSG_EJECTED:      ejected(m); break;
    case MSG_SNIFFED:      selection_sniffed(m); break;
    case MSG_WATCH:        watch_tick(); break;
    case MSG_STATUS_TICK:  status_tick(); break;
    case MSG_CHILDREN:     children_tick(); break;
    case MSG_STEP_ASIDE:   step_aside_tick(); break;
    case MSG_SHOWN:
        if (m->value == 0) {
            menu_close();               /* clicked elsewhere */
        } else if (!dialog_open() && uptime_ms() - files_last_load() > REFRESH_ON_FOCUS_MS &&
                   !app.scene) {
            /* Coming back to the window: things may have changed meanwhile
             * (a program saved a file, a folder was deleted, another window
             * starred something). The settings and stars are cheap to read
             * again; the folder is read again only when its time says it
             * changed (audit 18 F3: every Alt+Tab back re-read a 100 000-
             * entry folder, its selection and scroll rebuilt). */
            settings_refresh(files_prefs);
            load_starred();
            if (folder_needs_reading())
                reload(NULL, 0);
        }
        break;
    default:
        break;
    }
}

void files_update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)state;
    (void)user;
    /* app.agent: this message came from an agent. Note that kui gives a
     * task's result the source of the message that started it
     * (kui_task_start: an agent's paste's MSG_JOB_DONE is AGENT too),
     * so a check on app.agent in job_done, counted or ejected judges the
     * work's asker, not the moment; work kept for later (run_pending)
     * keeps its own asker (pending_paste_agent), never this. */
    app.agent = m->source == KUI_SOURCE_AGENT;
    if (!dialog_update(a, m) && !menu_update(m))
        handle(a, m);
    app.agent = false;
    /* The path box closes when the keyboard leaves it (a click elsewhere,
     * Tab). */
    if (app.address_editing) {
        kui_id f = kui_focused(kui_app_ui(a));
        if (f == view_address_id())
            address_had_focus = true;
        else if (address_had_focus && !dialog_open())
            address_close();
    }
    run_pending();
    kui_frame_points(kui_app_ui(a), &app.width, &app.height);
}
