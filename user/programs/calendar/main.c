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
 *   Esc          leave the search          Tab           the tool bar's controls
 *
 * The events live in CAL_EVENTS_FILE (user/include/calendar.h), shared
 * with the desktop: the app reads it again when it changes (it looks
 * every two seconds - one stat, no reading) and changes it one event at
 * a time, so the pop-up and the app never undo each other. The view and
 * the window's size are kept in the settings ("calendar" domain).
 *
 * THE WINDOW is the toolkit's (kui, TOOLKIT.md TK4): the tool bar's
 * buttons, tabs and search box, the banner and the dialogs are its
 * controls; the body - the views - is one custom element that draws them
 * (views.c) and follows the pointer itself (KUI_TRACK), so a drag and a
 * double-click are the calendar's own. Agents see the tool bar, the
 * dialogs and the commands (Find, New event) in the meaning tree.
 *
 * ROBUSTNESS
 * A file that can't be read, or lines that can't, are said in a banner
 * at the bottom, never silently dropped; a save that fails says why in
 * the editor and keeps what was typed. Nothing is allocated while the
 * window is open except by the store, whose failures are reported.
 */
#include "calapp.h"
#include "golden.h"
#include "kui_textgrow.h"

#define WINDOW_W_DEFAULT  940
#define WINDOW_H_DEFAULT  640
#define POLL_MS           2000              /* look for changes to the file */
#define DRAG_START_PX     4

struct calapp app;

/* ------------------------------------------------------------ helpers -- */

static bool same_target(const struct target *a, const struct target *b)
{
    return a->kind == b->kind && a->index == b->index && a->day == b->day && a->id == b->id;
}

void report_error(const char *what, int err)
{
    if (err == -ENOSPC || err == -EFBIG || err == -EBUSY || err == -ENOMEM)
        snprintf(app.message, sizeof app.message, "%s. %s", what, cal_store_error_text(err));
    else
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
    app.scroll = (minute - 60) * PX(HOUR_H) / 60;
    clamp_scroll();
}

static void save_prefs(void)
{
    static const char *const names[VIEW_COUNT] = { "month", "week", "day" };
    struct settings *p = app.prefs;
    if (strcmp(settings_get_string(p, "view", "mode", "month"), names[app.view]) != 0)
        settings_set_string(p, "view", "mode", names[app.view]);
    if (settings_get_bool(p, "view", "week_numbers", true) != app.week_numbers)
        settings_set_bool(p, "view", "week_numbers", app.week_numbers);
    if (app.width > 0 && app.height > 0) {
        if (app.width != settings_get_int(p, "window", "width", WINDOW_W_DEFAULT))
            settings_set_int(p, "window", "width", app.width);
        if (app.height != settings_get_int(p, "window", "height", WINDOW_H_DEFAULT))
            settings_set_int(p, "window", "height", app.height);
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
                      cal_day_number(v == VIEW_DAY ? app.selected
                                                   : cal_week_start(app.selected, app.week_start));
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

/* A click (press and release on the same target) in the body; `twice`
 * when it was a double-click. */
static void activate(const struct target *t, int32_t y, bool twice)
{
    struct cal_date day = cal_from_day_number(t->day);
    switch (t->kind) {
    case T_WEEK_NUMBERS:
        app.week_numbers = !app.week_numbers;
        save_prefs();
        break;
    case T_DAY:
        app.selected = day;
        if (app.view == VIEW_WEEK) {
            set_view(VIEW_DAY);             /* a day's header: that day */
            save_prefs();
        } else if (twice) {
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
        struct grid g;
        grid_layout(&g);
        int minute = grid_minute_at(&g, y) / 30 * 30;
        if (twice && minute >= 0 && minute < 1440)
            editor_open_new(day, minute);
        break;
    }
    case T_ALLDAY:
        app.selected = day;
        if (twice)
            editor_open_new(day, -1);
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

static void update_drag(int32_t x, int32_t y)
{
    if (!app.drag_moved && (x - app.drag_x) * (x - app.drag_x) + (y - app.drag_y) * (y - app.drag_y) <
                               DRAG_START_PX * DRAG_START_PX)
        return;
    app.drag_moved = true;
    struct grid g;
    grid_layout(&g);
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

/* The tool bar's search box (Ctrl+F and / put the keys there). */
kui_id calendar_search_id(void)
{
    static const char *const path[] = { "calendar", "toolbar", "controls", "search" };
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    for (size_t i = 0; i < sizeof path / sizeof path[0]; i++)
        id = kui_child_id(id, kui_key(path[i]));
    return id;
}

/* The body's pointer (KUI_TRACK): its messages, in the window's pixels. */
static void body_pointer(const struct kui_msg *m)
{
    int32_t x = m->x, y = m->y + PX(TOOLBAR_H);
    static bool twice;                      /* the press was a double-click */
    switch (m->what) {
    case KUI_WHAT_HOVER:
        if (!app.dragging)
            app.hover = body_hit(x, y);
        break;
    case KUI_WHAT_LEAVE:
        app.hover.kind = T_NONE;
        break;
    case KUI_WHAT_DOWN: {
        struct target at = body_hit(x, y);
        app.pressed = at;
        twice = m->last >= 2;
        /* an event in the week or day view: maybe the start of a drag */
        if (at.kind == T_EVENT && app.search[0] == '\0' && app.view != VIEW_MONTH) {
            const struct cal_event *ev = cal_store_find(&app.store, at.id);
            if (ev != NULL) {
                struct grid g;
                grid_layout(&g);
                app.dragging = true;
                app.drag_moved = false;
                app.drag_id = at.id;
                app.drag_day = at.day;
                app.drag_x = x;
                app.drag_y = y;
                app.drag_grab = ev->start == CAL_ALL_DAY ? 0 : grid_minute_at(&g, y) - ev->start;
                app.drop_day = at.day;
                app.drop_start = ev->start;
            }
        }
        break;
    }
    case KUI_WHAT_DRAG:
        if (app.dragging)
            update_drag(x, y);
        break;
    case KUI_WHAT_UP: {
        struct target was = app.pressed;
        app.pressed.kind = T_NONE;
        if (app.dragging) {
            app.dragging = false;
            if (app.drag_moved)
                drop();
            else if (m->value)
                activate(&was, y, twice);   /* a plain click */
            break;
        }
        struct target at = body_hit(x, y);
        if (m->value && was.kind != T_NONE && same_target(&was, &at))
            activate(&at, y, twice);
        app.hover = body_hit(x, y);
        break;
    }
    case KUI_WHAT_WHEEL:
        if (app.search[0] != '\0')
            break;
        if (app.view == VIEW_MONTH) {
            app.selected = calapp_step(app.selected, VIEW_MONTH, m->value < 0 ? -1 : 1);
        } else {
            app.scroll += (int32_t)m->value * (PX(HOUR_H) / 2);
            clamp_scroll();
        }
        app.hover = body_hit(x, y);
        break;
    default:
        break;
    }
}

/* A key no element used (the tool bar's buttons leave the arrows; the
 * search box keeps what it types). */
static void key(kui_app *a, const struct kui_msg *m)
{
    struct cal_date sel = app.selected;
    if (m->what == KUI_WHAT_TEXT) {
        if (m->text_len != 1)
            return;
        switch (m->text[0]) {
        case 't': case 'T': sel = app.today; break;
        case 'm': case 'M': set_view(VIEW_MONTH); save_prefs(); break;
        case 'w': case 'W': set_view(VIEW_WEEK); save_prefs(); break;
        case 'd': case 'D': set_view(VIEW_DAY); save_prefs(); break;
        case 'n': case 'N': new_event(app.selected); break;
        case '/':
            kui_act(kui_app_ui(a), calendar_search_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
            return;
        default: return;
        }
        app.selected = sel;
        return;
    }
    if (m->last != 0)
        return;                             /* Ctrl, Alt: the commands' */
    switch (m->value) {
    case KUI_KEY_LEFT:      sel = cal_add_days(sel, -1); break;
    case KUI_KEY_RIGHT:     sel = cal_add_days(sel, 1); break;
    case KUI_KEY_UP:
        if (app.view == VIEW_DAY) {
            app.scroll -= PX(HOUR_H);
            clamp_scroll();
        } else {
            sel = cal_add_days(sel, -7);
        }
        break;
    case KUI_KEY_DOWN:
        if (app.view == VIEW_DAY) {
            app.scroll += PX(HOUR_H);
            clamp_scroll();
        } else {
            sel = cal_add_days(sel, 7);
        }
        break;
    case KUI_KEY_PAGE_UP:   sel = calapp_step(sel, app.view, -1); break;
    case KUI_KEY_PAGE_DOWN: sel = calapp_step(sel, app.view, 1); break;
    case KUI_KEY_HOME:      sel = app.today; break;
    case KUI_KEY_ENTER:
        set_view(VIEW_DAY);
        save_prefs();
        break;
    case KUI_KEY_ESCAPE:
        if (app.search[0] != '\0')
            app.search[0] = '\0';
        else if (app.message[0] != '\0')
            app.message[0] = '\0';
        break;
    default:
        return;
    }
    app.selected = sel;
}

/* Every two seconds: the file changed (the desktop's pop-up, another
 * window)? The clock moved to another minute or day? */
static void poll(void)
{
    update_clock();
    int r = cal_store_refresh(&app.store);
    if (r < 0 && r != app.load_error) {
        app.load_error = r;
        app.banner_closed = false;
    } else if (r > 0) {
        app.load_error = 0;
    }
}

void calendar_update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)state;
    (void)user;
    app.version++;                          /* the body is drawn again */
    if (editor_message(m)) {
        if (app.editor.focus_to >= 0) {     /* the box a problem is in */
            kui_act(kui_app_ui(a), editor_field_id(app.editor.focus_to), KUI_ACT_FOCUS,
                    KUI_SOURCE_PROGRAM, 0);
            app.editor.focus_to = -1;
        }
        return;
    }
    if (m->msg >= MSG_VIEW && m->msg < MSG_VIEW + VIEW_COUNT) {
        app.search[0] = '\0';
        set_view((enum view)(m->msg - MSG_VIEW));
        save_prefs();
        return;
    }
    switch (m->msg) {
    case MSG_KEYS:
        key(a, m);
        break;
    case MSG_POLL:
        poll();
        break;
    case MSG_CLOSE:
        save_prefs();
        kui_quit(a, 0);
        break;
    case MSG_TODAY:
        app.selected = app.today;
        if (app.view != VIEW_MONTH)
            scroll_to(app.now_minute);
        break;
    case MSG_PREV:
    case MSG_NEXT:
        app.selected = calapp_step(app.selected, app.view, m->msg == MSG_PREV ? -1 : 1);
        break;
    case MSG_NEW:
        new_event(app.selected);
        break;
    case MSG_SEARCH: {
        size_t n = m->text_len < FIELD_MAX - 1 ? m->text_len : FIELD_MAX - 1;
        if (m->text != NULL)
            memcpy(app.search, m->text, n);
        app.search[n] = '\0';
        break;
    }
    case MSG_FIND:
        kui_act(kui_app_ui(a), calendar_search_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
        break;
    case MSG_BODY:
        body_pointer(m);
        break;
    case MSG_BANNER_CLOSE:
        if (app.message[0] != '\0')
            app.message[0] = '\0';
        else
            app.banner_closed = true;
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------- the view -- */

/* The tool bar's title: the month, the week or the day shown. */
static void title_text(char *out, size_t size)
{
    if (app.search[0] != '\0') {
        strlcpy(out, "Search", size);
        return;
    }
    if (app.view == VIEW_MONTH) {
        snprintf(out, size, "%s %d", cal_month_name(app.selected.month), (int)app.selected.year);
    } else if (app.view == VIEW_WEEK) {
        /* "30 Nov - 6 Dec 2026", "Nov 30 - Dec 6, 2026" or "2026-11-30 -
         * 12-06", as the person writes dates (K481): the year once when
         * both ends share it. */
        struct cal_date a = cal_week_start(app.selected, app.week_start), b = cal_add_days(a, 6);
        bool both = a.year != b.year, ymd = app.date_format == KUI_DATE_YMD;
        char from[40], to[40];
        system_date_text(from, sizeof from, app.date_format, NULL, a.year, a.month, a.day,
                         cal_month_short(a.month), both || ymd);
        system_date_text(to, sizeof to, app.date_format, NULL, b.year, b.month, b.day,
                         cal_month_short(b.month), both || !ymd);
        snprintf(out, size, "%s \xE2\x80\x93 %s", from, to);
    } else {
        /* "Fri 4 December 2026": the header below says "Friday". */
        system_date_text(out, size, app.date_format, cal_weekday_short(cal_weekday(app.selected)),
                         app.selected.year, app.selected.month, app.selected.day,
                         cal_month_name(app.selected.month), true);
    }
}

static void paint(void *user, struct gfx_surface *s, struct gfx_rect r,
                  const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    app.theme = theme;                      /* the same as the view's */
    app.scale = scale;
    paint_body(s, r);
}

/* The view tabs: the toolkit's tab without its side padding, so "Month"
 * fits the 60-point tab as it always has (the reference pictures). */
static uint32_t tab_template;

/* A tool bar button's width in points, as kui's button lays its label
 * out: the label in the body font and 16 points a side. (Measured here
 * because the title's room is worked out from it.) */
static int32_t button_w(kui_ui *ui, const char *label)
{
    return gfx_text_width(kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100), label) + 32;
}

void calendar_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    int32_t w, h;
    kui_frame_points(ui, &w, &h);
    app.width = w;                          /* the views' geometry follows it */
    app.height = h;
    /* The person's look, scale, week and dates (K481): the toolkit has
     * them; the body's painter and the titles follow. */
    const struct kui_choices *choices = kui_get_choices(ui);
    app.theme = kui_get_theme(ui);
    app.high_contrast = kui_high_contrast(ui);
    app.scale = kui_scale(ui);
    app.week_start = choices->week_start;
    app.date_format = choices->date_format;
    app.px_width = PX(w);
    app.px_height = PX(h);
    clamp_scroll();

    kui_command(ui, KUI_KEY("find"), .name = "Find events", .msg = MSG_FIND,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'f'));
    kui_command(ui, KUI_KEY("new"), .name = "New event", .msg = MSG_NEW,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'n'));

    kui_column(ui, KUI_KEY("calendar"), .width = KUI_FIXED(w), .height = KUI_FIXED(h)) {
        /* the tool bar: today, the arrows, the title; from the right the
         * new event button, the search box and the view tabs; a line
         * under it (drawn first, so the controls are on top) */
        int32_t today_w = button_w(ui, "Today");
        int32_t new_w = button_w(ui, "+ New event");
        int32_t search_w = w >= 900 ? 200 : w >= 760 ? 150 : 110;
        /* The view tabs: 60 points, wider by what "Month" (the longest)
         * grew at a bigger text size (K583: it was cut). */
        int32_t tab_w = kui_text_grown(ui, KUI_F_BODY, "Month", 60);
        int32_t title_x = 12 + today_w + 6 + 64 + 8;
        char title[80];
        title_text(title, sizeof title);
        if (kui_get_choices(ui)->text_size > 100) {
            /* At a bigger text size the search box gives the month's
             * name the room it needs, down to what its hint ("Search
             * events") needs: the title says where the person is, the
             * box keeps its words whole. At 100% nothing moves (K583). */
            const struct gfx_font *tf = kui_theme_font(kui_get_theme(ui), KUI_F_TITLE, 100);
            const struct gfx_font *bf = kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100);
            if (tf != NULL && bf != NULL) {
                int32_t want = gfx_text_width(tf, title) + 4;
                int32_t room = w - 12 - new_w - 10 - search_w - 12 - 3 * (tab_w + 2) - 16 -
                               title_x;
                int32_t least = gfx_text_width(bf, "Search events") + 2 * 12;
                int32_t spare = search_w > least ? search_w - least : 0;
                int32_t give = want - room;
                if (give > 0)
                    search_w -= give < spare ? give : spare;
            }
        }
        int32_t tabs_x = w - 12 - new_w - 10 - search_w - 12 - 3 * (tab_w + 2);
        int32_t title_w = tabs_x - 16 - title_x;
        kui_stack(ui, KUI_KEY("toolbar"), .width = KUI_GROW, .height = KUI_FIXED(TOOLBAR_H),
                  .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
            kui_column(ui, .width = KUI_GROW, .height = KUI_GROW) {
                kui_box(ui, .width = KUI_GROW, .height = KUI_GROW);
                kui_separator(ui);
            }
            kui_row(ui, KUI_KEY("controls"), .width = KUI_GROW, .height = KUI_GROW,
                    .pad = { .left = 12, .right = 12 }, .align_y = KUI_CENTER) {
                kui_button(ui, "Today", KUI_KEY("today"), .msg = MSG_TODAY,
                           .width = KUI_FIXED(today_w), .height = KUI_FIXED(LOOK_BUTTON_H));
                kui_box(ui, .width = KUI_FIXED(6));
                kui_button(ui, "", KUI_KEY("prev"), .variant = KUI_BUTTON_ICON,
                           .mark = KUI_MARK_CHEVRON_LEFT, .name = "Earlier", .msg = MSG_PREV,
                           .width = KUI_FIXED(30), .height = KUI_FIXED(LOOK_BUTTON_H));
                kui_box(ui, .width = KUI_FIXED(2));
                kui_button(ui, "", KUI_KEY("next"), .variant = KUI_BUTTON_ICON,
                           .mark = KUI_MARK_CHEVRON_RIGHT, .name = "Later", .msg = MSG_NEXT,
                           .width = KUI_FIXED(30), .height = KUI_FIXED(LOOK_BUTTON_H));
                kui_box(ui, .width = KUI_FIXED(10));
                kui_text(ui, title_w > 40 ? title : "", KUI_KEY("title"),
                         .width = KUI_FIXED(title_w > 0 ? title_w : 0),
                         .font = KUI_FONT(KUI_F_TITLE));
                kui_box(ui, .width = KUI_GROW);
                static const char *const names[VIEW_COUNT] = { "Month", "Week", "Day" };
                for (int v = 0; v < VIEW_COUNT; v++) {
                    kui_tab(ui, names[v], KUI_KEY_N("view", (uint64_t)v), .msg = MSG_VIEW + v,
                            .checked = app.view == (enum view)v && app.search[0] == '\0',
                            .width = KUI_FIXED(tab_w), .height = KUI_FIXED(LOOK_BUTTON_H),
                            .template_id = tab_template);
                    kui_box(ui, .width = KUI_FIXED(v < VIEW_COUNT - 1 ? 2 : 14));
                }
                kui_field(ui, app.search, KUI_KEY("search"), .msg = MSG_SEARCH,
                          .placeholder = "Search events", .max_length = FIELD_MAX - 1,
                          .width = KUI_FIXED(search_w), .height = KUI_FIXED(LOOK_FIELD_H),
                          .name = "Search events");
                kui_box(ui, .width = KUI_FIXED(10));
                kui_button(ui, "+ New event", KUI_KEY("new"), .variant = KUI_BUTTON_PRIMARY,
                           .msg = MSG_NEW, .width = KUI_FIXED(new_w),
                           .height = KUI_FIXED(LOOK_BUTTON_H));
            }
        }
        /* the body: the views, drawn and followed by the calendar itself */
        struct kui_painter painter = { .paint = paint, .version = app.version };
        char name[80];
        title_text(name, sizeof name);
        kui_custom(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW,
                   .painter = &painter, .msg = MSG_BODY, .flags = KUI_TRACK, .name = name);
        if (banner_height() > 0) {
            char text[256];
            banner_text(text, sizeof text);
            kui_infobar(ui, kui_key("banner"), KUI_C_WARNING, text, MSG_BANNER_CLOSE);
        }
    }
    editor_view(ui);
}

/* --------------------------------------------------------------- main -- */

static int usage(void)
{
    printf("usage: calendar [YYYY-MM-DD | --selftest]\n");
    return 2;
}

/* The view tabs' look (calendar_templates). */
int calendar_templates(kui_ui *ui)
{
    const struct kui_template *base = kui_template_builtin(KUI_TAB, KUI_TAB_PLAIN);
    if (base == NULL || base->part_count > KUI_TEMPLATE_PARTS)
        return -EINVAL;
    struct kui_part parts[KUI_TEMPLATE_PARTS];
    for (uint32_t i = 0; i < base->part_count; i++)
        parts[i] = base->parts[i];
    parts[0].props.pad = (struct kui_edges){ 0 };
    struct kui_template t = { sizeof t, "calendar-tab", parts, base->part_count };
    return kui_template_add(ui, &t, &tab_template);
}

/* Before the first frame: the tab look, and the poll every two seconds. */
static int setup(kui_app *a, void *user)
{
    (void)user;
    int err = calendar_templates(kui_app_ui(a));
    if (err < 0)
        return err;
    int id = kui_timer_start(a, MSG_POLL, POLL_MS, true);
    return id > 0 ? 0 : id;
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
    app.prefs = settings_open("calendar");          /* NULL: the defaults */
    const char *mode = settings_get_string(app.prefs, "view", "mode", "month");
    app.view = strcmp(mode, "week") == 0 ? VIEW_WEEK : strcmp(mode, "day") == 0 ? VIEW_DAY
                                                                               : VIEW_MONTH;
    app.week_numbers = settings_get_bool(app.prefs, "view", "week_numbers", true);
    cal_store_init(&app.store, CAL_EVENTS_FILE);
    reload();
    int32_t width = (int32_t)settings_get_int_in(app.prefs, "window", "width", WINDOW_W_DEFAULT,
                                                 560, 4096);
    int32_t height = (int32_t)settings_get_int_in(app.prefs, "window", "height", WINDOW_H_DEFAULT,
                                                  420, 4096);
    app.width = width;
    app.height = height;
    set_view(app.view);
    struct kui_app_def def = {
        .size = sizeof def, .title = "Calendar", .icon = "calendar", .width = width,
        .height = height, .resizable = true, .state = &app, .view = calendar_view,
        .update = calendar_update, .keys_msg = MSG_KEYS, .close_msg = MSG_CLOSE, .setup = setup,
    };
    int r = kui_run_app(&def);
    if (r < 0)
        printf("calendar: can't open a window: %s\n", error_name(r));
    cal_store_free(&app.store);
    settings_close(app.prefs);
    return r < 0 ? 1 : 0;
}
