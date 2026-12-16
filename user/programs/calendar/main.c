/*
 * calendar - the Calendar app: your events by month, week or day.
 *
 *   calendar               open it on today
 *   calendar 2026-12-04    open it on that day (the desktop's calendar
 *                          pop-up does this with its "Open Calendar")
 *   calendar --selftest    test the calendar library and the app's
 *                          arithmetic, no window; exit code 0 = all
 *                          passed (used by the kernel tests)
 *
 * THE VIEWS
 *   Month   a grid of weeks with the events as chips; today in a blue
 *           circle, weekends darker, ISO week numbers on the left ("Wk"
 *           switches them off and on). Double-click a day: a new event.
 *   Week    seven day columns with a time grid; events as blocks, side
 *           by side where they overlap; a red line for "now". DRAG an
 *           event to another day or time (it snaps to quarter hours; a
 *           repeating event moves as a whole series). Double-click a
 *           free time: a new event there.
 *   Day     the same for one day, with more room.
 * Clicking an event opens the editor (editor.c): every field, checked
 * before saving, and Delete (asks first). The search box lists every
 * event whose title, place or notes contain what is typed.
 *
 * KEYS
 *   Left/Right   the day before/after      Up/Down   a week earlier/later
 *   PageUp/Down  the previous/next month, week or day (the mouse wheel
 *                too, in the month view; it scrolls the time in the others)
 *   Home or T    today      M / W / D   the views     Enter  that day's view
 *   N, Ctrl+N    a new event               Ctrl+F or /   search
 *   Esc          leave the search          Alt+F4        close
 *
 * The events live in CAL_EVENTS_FILE (user/include/calendar.h), shared
 * with the desktop: the app reads it again when it changes (it looks
 * every two seconds - one stat, no reading) and changes it one event at
 * a time, so the pop-up and the app never undo each other. The view and
 * the window's size are kept in the settings ("calendar" domain).
 *
 * ROBUSTNESS
 * A file that can't be read, or lines that can't, are said in a banner
 * at the bottom, never silently dropped; a save that fails says why in
 * the editor and keeps what was typed. Nothing is allocated while the
 * window is open except by the store, whose failures are reported.
 */
#include "calapp.h"
#include "golden.h"

#define WINDOW_W_DEFAULT  940
#define WINDOW_H_DEFAULT  640
#define POLL_MS           2000              /* look for changes to the file */
#define DOUBLE_CLICK_MS   450
#define DRAG_START_PX     4
#define WHEEL_PX          (HOUR_H / 2)

struct calapp app;

/* ------------------------------------------------------------ helpers -- */

void target_add(enum target_kind kind, int index, int64_t day, uint32_t id, struct gfx_rect r)
{
    if (app.target_count >= TARGETS_MAX)
        return;                             /* (far more than fit on screen) */
    struct target *t = &app.targets[app.target_count++];
    t->kind = kind;
    t->index = index;
    t->day = day;
    t->id = id;
    t->rect = r;
}

static bool modal_kind(enum target_kind k)
{
    if (app.editor.confirm)
        return k == T_CF_CANCEL || k == T_CF_DELETE;
    if (app.editor.open)
        return k >= T_ED_FIELD && k <= T_ED_SAVE;
    return k < T_ED_FIELD;
}

/* What is under (x, y): the last one drawn there (it is on top). */
static struct target hit(int32_t x, int32_t y)
{
    for (int i = app.target_count - 1; i >= 0; i--) {
        const struct target *t = &app.targets[i];
        if (modal_kind(t->kind) && gfx_rect_contains(t->rect, x, y))
            return *t;
    }
    struct target none = { T_NONE, 0, 0, 0, { 0, 0, 0, 0 } };
    return none;
}

static bool same_target(const struct target *a, const struct target *b)
{
    return a->kind == b->kind && a->index == b->index && a->day == b->day && a->id == b->id;
}

static void show(void)
{
    if (app.gone || !app.visible)
        return;                             /* minimized: drawn when shown */
    struct gfx_surface *s = wm_window_surface(app.window);
    paint(s);
    if (wm_window_present(app.window, NULL, 0) == -EPIPE)
        app.gone = true;
}

void request_repaint(void)
{
    show();
}

void report_error(const char *what, int err)
{
    snprintf(app.message, sizeof app.message, "%s: %s.", what, error_name(-err));
}

void reload(void)
{
    int err = cal_store_load(&app.store);
    app.load_error = err < 0 ? err : 0;
    app.banner_closed = false;
}

static void update_clock(void)
{
    cal_now(&app.today, &app.now_minute, NULL);
}

/* Scroll the time grid so `minute` is near the top (an hour above it). */
static void scroll_to(int minute)
{
    app.scroll = (minute - 60) * HOUR_H / 60;
    clamp_scroll(wm_window_surface(app.window));
}

static void save_prefs(void)
{
    static const char *const names[VIEW_COUNT] = { "month", "week", "day" };
    struct settings *p = app.prefs;
    struct gfx_surface *s = wm_window_surface(app.window);
    if (strcmp(settings_get_string(p, "view", "mode", "month"), names[app.view]) != 0)
        settings_set_string(p, "view", "mode", names[app.view]);
    if (settings_get_bool(p, "view", "week_numbers", true) != app.week_numbers)
        settings_set_bool(p, "view", "week_numbers", app.week_numbers);
    if (!wm_standalone() && s != NULL) {
        if (s->width != settings_get_int(p, "window", "width", WINDOW_W_DEFAULT))
            settings_set_int(p, "window", "width", s->width);
        if (s->height != settings_get_int(p, "window", "height", WINDOW_H_DEFAULT))
            settings_set_int(p, "window", "height", s->height);
    }
    if (settings_dirty(p))
        settings_save(p);                   /* a failure only loses the view */
}

/* ------------------------------------------------------------ actions -- */

static void set_view(enum view v)
{
    app.view = v;
    if (v != VIEW_MONTH) {
        int64_t col = cal_day_number(app.today) -
                      cal_day_number(v == VIEW_DAY ? app.selected : calapp_week_start(app.selected));
        scroll_to(col >= 0 && col < (v == VIEW_DAY ? 1 : 7) ? app.now_minute : 8 * 60);
    }
}

static void new_event(struct cal_date date)
{
    /* Today: the next full hour; any other day: 09:00. */
    int start = 9 * 60;
    if (cal_same(date, app.today) && app.now_minute < 23 * 60)
        start = (app.now_minute / 60 + 1) * 60;
    editor_open_new(date, start);
}

/* A press and release on the same target. */
static void activate(const struct target *t, int32_t x, int32_t y)
{
    if (app.editor.open) {
        editor_click(t, x);
        return;
    }
    if (t->kind != T_SEARCH)
        app.search_focus = false;
    uint64_t now = uptime_ms();
    bool double_click = (t->kind == T_DAY || t->kind == T_SLOT || t->kind == T_ALLDAY) &&
                        app.last_click_day == t->day && now - app.last_click_ms < DOUBLE_CLICK_MS;
    app.last_click_ms = double_click ? 0 : now;
    app.last_click_day = t->day;
    struct cal_date day = cal_from_day_number(t->day);
    switch (t->kind) {
    case T_TODAY:
        app.selected = app.today;
        if (app.view != VIEW_MONTH)
            scroll_to(app.now_minute);
        break;
    case T_PREV: case T_NEXT:
        app.selected = calapp_step(app.selected, app.view, t->kind == T_PREV ? -1 : 1);
        break;
    case T_VIEW:
        field_set(&app.search, "", FIELD_MAX);
        set_view((enum view)t->index);
        save_prefs();
        break;
    case T_SEARCH:
        app.search_focus = true;
        field_click(&app.search, t->rect, x);
        break;
    case T_NEW:
        new_event(app.selected);
        break;
    case T_WEEK_NUMBERS:
        app.week_numbers = !app.week_numbers;
        save_prefs();
        break;
    case T_DAY:
        app.selected = day;
        if (app.view == VIEW_WEEK) {
            set_view(VIEW_DAY);             /* a day's header: that day */
            save_prefs();
        } else if (double_click) {
            editor_open_new(day, -1);
        }
        break;
    case T_EVENT: {
        const struct cal_event *e = cal_store_find(&app.store, t->id);
        if (e != NULL)
            editor_open_event(e);
        break;
    }
    case T_MORE:
        app.selected = day;
        set_view(VIEW_DAY);
        break;
    case T_SLOT: {
        app.selected = day;
        struct gfx_surface *s = wm_window_surface(app.window);
        struct grid g;
        grid_layout(s, &g);
        int minute = grid_minute_at(&g, y) / 30 * 30;
        if (double_click && minute >= 0 && minute < 1440)
            editor_open_new(day, minute);
        break;
    }
    case T_ALLDAY:
        app.selected = day;
        if (double_click)
            editor_open_new(day, -1);
        break;
    case T_BANNER_CLOSE:
        if (app.message[0] != '\0')
            app.message[0] = '\0';
        else
            app.banner_closed = true;
        break;
    default:
        break;
    }
}

/* The drag ended over (drop_day, drop_start): move the event there. */
static void drop(void)
{
    const struct cal_event *e = cal_store_find(&app.store, app.drag_id);
    if (e == NULL)
        return;                             /* deleted meanwhile           */
    struct cal_event moved = *e;
    /* The series moves by as many days as this occurrence did. */
    struct cal_date first = cal_add_days(e->date, app.drop_day - app.drag_day);
    calapp_move(&moved, first, e->start == CAL_ALL_DAY ? 0 : app.drop_start);
    if (cal_same(moved.date, e->date) && moved.start == e->start)
        return;
    int err = cal_store_update(&app.store, &moved);
    if (err < 0)
        report_error("The event couldn't be moved", err);
    else
        app.selected = cal_from_day_number(app.drop_day);
}

/* ------------------------------------------------------------- input -- */

static struct target pressed;

static void update_drag(int32_t x, int32_t y)
{
    if (!app.drag_moved && (x - app.drag_x) * (x - app.drag_x) + (y - app.drag_y) * (y - app.drag_y) <
                               DRAG_START_PX * DRAG_START_PX)
        return;
    app.drag_moved = true;
    struct grid g;
    grid_layout(wm_window_surface(app.window), &g);
    int c = grid_column_at(&g, x);
    if (c < 0)
        c = x < g.x ? 0 : g.days - 1;
    app.drop_day = g.first + c;
    app.drop_start = calapp_snap(grid_minute_at(&g, y) - app.drag_grab);
    if (app.drop_start < 0)
        app.drop_start = 0;
    if (app.drop_start > 1440 - 15)
        app.drop_start = 1440 - 15;
}

static void on_pointer(const struct input_event *e)
{
    app.pointer_x = e->x;
    app.pointer_y = e->y;
    bool down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool repaint = false;

    if (app.dragging) {
        if (up) {
            app.dragging = false;
            if (app.drag_moved)
                drop();
            else
                activate(&pressed, e->x, e->y);     /* a plain click */
            pressed.kind = T_NONE;
            show();
            return;
        }
        int64_t old_day = app.drop_day;
        int old_start = app.drop_start;
        bool was_moved = app.drag_moved;
        update_drag(e->x, e->y);
        if (app.drag_moved != was_moved || app.drop_day != old_day || app.drop_start != old_start)
            show();
        return;
    }

    struct target at = hit(e->x, e->y);
    if (!same_target(&at, &app.hover)) {
        app.hover = at;
        repaint = true;
    }

    if (e->wheel != 0 && !app.editor.open && app.search.length == 0) {
        if (app.view == VIEW_MONTH) {
            app.selected = calapp_step(app.selected, VIEW_MONTH, e->wheel > 0 ? -1 : 1);
        } else {
            app.scroll -= e->wheel * WHEEL_PX;
            clamp_scroll(wm_window_surface(app.window));
        }
        app.hover = hit(e->x, e->y);
        repaint = true;
    }

    if (down) {
        pressed = at;
        /* An event in the week or day view: maybe the start of a drag. */
        if (at.kind == T_EVENT && !app.editor.open && app.search.length == 0 &&
            app.view != VIEW_MONTH) {
            const struct cal_event *ev = cal_store_find(&app.store, at.id);
            if (ev != NULL) {
                struct grid g;
                grid_layout(wm_window_surface(app.window), &g);
                app.dragging = true;
                app.drag_moved = false;
                app.drag_id = at.id;
                app.drag_day = at.day;
                app.drag_x = e->x;
                app.drag_y = e->y;
                app.drag_grab = ev->start == CAL_ALL_DAY ? 0 : grid_minute_at(&g, e->y) - ev->start;
                app.drop_day = at.day;
                app.drop_start = ev->start;
            }
        }
    } else if (up) {
        struct target was = pressed;
        pressed.kind = T_NONE;
        if (was.kind != T_NONE && same_target(&was, &at)) {
            activate(&at, e->x, e->y);
            app.hover = hit(e->x, e->y);
            repaint = true;
        }
    }
    if (repaint)
        show();
}

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    if (app.editor.open) {
        editor_key(e);
        show();
        return;
    }
    bool ctrl = (e->modifiers & (MOD_LEFT_CTRL | MOD_RIGHT_CTRL)) != 0;
    if (e->modifiers & MOD_LEFT_ALT)
        return;                             /* Alt+F4 and such: the desktop's */
    if ((ctrl && e->key == KEY_F) || (!app.search_focus && e->codepoint == '/')) {
        app.search_focus = true;
        show();
        return;
    }
    if (ctrl && e->key == KEY_N) {
        new_event(app.selected);
        show();
        return;
    }
    if (app.search_focus) {
        if (e->key == KEY_ESCAPE) {
            field_set(&app.search, "", FIELD_MAX);
            app.search_focus = false;
        } else if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER || e->key == KEY_TAB ||
                   e->key == KEY_DOWN) {
            app.search_focus = false;
        } else if (!field_key(&app.search, e)) {
            return;
        }
        show();
        return;
    }
    if (ctrl)
        return;
    struct cal_date sel = app.selected;
    switch (e->key) {
    case KEY_LEFT:      sel = cal_add_days(sel, -1); break;
    case KEY_RIGHT:     sel = cal_add_days(sel, 1); break;
    case KEY_UP:
        if (app.view == VIEW_DAY) {
            app.scroll -= HOUR_H;
            clamp_scroll(wm_window_surface(app.window));
        } else {
            sel = cal_add_days(sel, -7);
        }
        break;
    case KEY_DOWN:
        if (app.view == VIEW_DAY) {
            app.scroll += HOUR_H;
            clamp_scroll(wm_window_surface(app.window));
        } else {
            sel = cal_add_days(sel, 7);
        }
        break;
    case KEY_PAGE_UP:   sel = calapp_step(sel, app.view, -1); break;
    case KEY_PAGE_DOWN: sel = calapp_step(sel, app.view, 1); break;
    case KEY_HOME:      sel = app.today; break;
    case KEY_ENTER: case KEY_KP_ENTER:
        set_view(VIEW_DAY);
        save_prefs();
        break;
    case KEY_ESCAPE:
        if (app.search.length > 0)
            field_set(&app.search, "", FIELD_MAX);
        else if (app.message[0] != '\0')
            app.message[0] = '\0';
        break;
    case KEY_TAB:
        app.search_focus = true;
        break;
    default:
        switch (e->codepoint) {
        case 't': case 'T': sel = app.today; break;
        case 'm': case 'M': set_view(VIEW_MONTH); save_prefs(); break;
        case 'w': case 'W': set_view(VIEW_WEEK); save_prefs(); break;
        case 'd': case 'D': set_view(VIEW_DAY); save_prefs(); break;
        case 'n': case 'N': new_event(app.selected); break;
        default: return;
        }
        break;
    }
    app.selected = sel;
    show();
}

/* --------------------------------------------------------------- main -- */

static int usage(void)
{
    printf("usage: calendar [YYYY-MM-DD | --selftest]\n");
    return 2;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return calendar_selftest();
    if (argc == 4 && strcmp(argv[1], "--selftest") == 0) {
        int i = 2;
        if (!golden_option(argc, argv, &i))
            return usage();
        return calendar_selftest();
    }
    if (argc == 5 && strcmp(argv[1], "--selftest") == 0 && strcmp(argv[2], "save") == 0)
        return calendar_save_only(argv[3], argv[4]);
    struct cal_date start;
    bool have_date = false;
    if (argc == 2) {
        if (!cal_parse_date(argv[1], &start))
            return usage();
        have_date = true;
    } else if (argc > 2) {
        return usage();
    }

    update_clock();
    app.selected = have_date ? start : app.today;
    app.visible = true;
    field_set(&app.search, "", FIELD_MAX);
    app.prefs = settings_open("calendar");          /* NULL: the defaults */
    const char *mode = settings_get_string(app.prefs, "view", "mode", "month");
    app.view = strcmp(mode, "week") == 0 ? VIEW_WEEK : strcmp(mode, "day") == 0 ? VIEW_DAY
                                                                               : VIEW_MONTH;
    app.week_numbers = settings_get_bool(app.prefs, "view", "week_numbers", true);
    cal_store_init(&app.store, CAL_EVENTS_FILE);
    reload();

    int err = 0;
    int32_t width = (int32_t)settings_get_int_in(app.prefs, "window", "width", WINDOW_W_DEFAULT,
                                                 560, 4096);
    int32_t height = (int32_t)settings_get_int_in(app.prefs, "window", "height", WINDOW_H_DEFAULT,
                                                  420, 4096);
    app.window = wm_window_open("Calendar", width, height, WM_FLAG_RESIZABLE, "calendar", &err);
    if (app.window == NULL && (width != WINDOW_W_DEFAULT || height != WINDOW_H_DEFAULT))
        app.window = wm_window_open("Calendar", WINDOW_W_DEFAULT, WINDOW_H_DEFAULT,
                                    WM_FLAG_RESIZABLE, "calendar", &err);   /* too big here */
    if (app.window == NULL) {
        printf("calendar: can't open a window: %s\n", error_name(err));
        cal_store_free(&app.store);
        settings_close(app.prefs);
        return 1;
    }
    set_view(app.view);
    show();

    int status = 0;
    uint64_t next_poll = uptime_ms() + POLL_MS;
    while (!app.gone) {
        uint64_t now = uptime_ms();
        if (now >= next_poll) {
            /* The file changed (the desktop's pop-up, another window)?
             * The clock moved to another minute or day? */
            next_poll = now + POLL_MS;
            struct cal_date old_today = app.today;
            int old_minute = app.now_minute;
            update_clock();
            int r = cal_store_refresh(&app.store);
            if (r < 0 && r != app.load_error) {
                app.load_error = r;
                app.banner_closed = false;
            } else if (r > 0) {
                app.load_error = 0;
            }
            if (r != 0 || !cal_same(old_today, app.today) ||
                (app.view != VIEW_MONTH && old_minute != app.now_minute))
                show();
            continue;
        }
        struct wm_event e;
        int got = wm_wait_event(&e, next_poll - now);
        if (got < 0) {
            status = got;
            break;
        }
        if (got == 0)
            continue;
        bool quit = false;
        switch (e.type) {
        case WM_EVENT_GONE:
            app.gone = true;
            break;
        case WM_EVENT_CLOSE:
            quit = true;
            break;
        case WM_EVENT_KEY:
            if ((e.input.modifiers & MOD_LEFT_ALT) && e.input.key == KEY_F4 &&
                e.input.action == KEY_ACTION_PRESS && wm_standalone())
                quit = true;                /* the desktop does this itself */
            else
                on_key(&e.input);
            break;
        case WM_EVENT_POINTER:
            on_pointer(&e.input);
            break;
        case WM_EVENT_RESIZE:
            clamp_scroll(wm_window_surface(app.window));
            show();
            break;
        case WM_EVENT_FOCUS:
            if (!e.on) {
                app.hover.kind = T_NONE;
                app.dragging = false;
                pressed.kind = T_NONE;
                show();
            }
            break;
        case WM_EVENT_VISIBLE:
            app.visible = e.on;
            if (e.on)
                show();
            break;
        default:
            break;
        }
        if (quit)
            break;
    }
    if (!app.gone)
        save_prefs();
    wm_window_close(app.window);
    cal_store_free(&app.store);
    settings_close(app.prefs);
    if (status < 0)
        printf("calendar: %s\n", error_name(-status));
    return 0;
}
