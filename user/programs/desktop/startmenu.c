/*
 * startmenu.c - the Start menu, Windows 7 style (as in ByteShell's
 * Windows 7 layout).
 *
 *   +--------------------------------------------------+
 *   | +----------------------------+     [user pic]    |
 *   | | [ic] Photos                |     Kovalen       |
 *   | | [ic] Graphics Demo         |     Music         |
 *   | | -------------------------- |     Run...        |
 *   | | [ic] (recently used)       |     About Kovalen |
 *   | |                            |                   |
 *   | | -------------------------- |                   |
 *   | |  >  All Programs           |                   |
 *   | +----------------------------+                   |
 *   | [Search programs and pictures ]  [Shut down][>]  |
 *   +--------------------------------------------------+
 *
 * The left panel shows one of three lists: the main one (pinned and
 * recent programs), All Programs, or search results. Typing anything
 * searches at once - the search box always has the keyboard, like in
 * Windows 7. Up/Down choose, Enter starts, Esc clears or closes.
 */
#include "desktop.h"

#define MENU_W        410
#define MENU_H_MAX    520
#define LEFT_W        256
#define ROW_BIG       40
#define ROW_SMALL     26
#define HEADER_ROW    24
#define LINK_ROW      30
#define BOTTOM_H      40
#define MAX_ROWS      48

enum view { VIEW_MAIN, VIEW_ALL, VIEW_SEARCH };
enum row_kind { ROW_APP, ROW_PICTURE, ROW_HEADER, ROW_SEPARATOR, ROW_TEXT };

struct row {
    enum row_kind kind;
    int           index;                /* app index or picture index      */
    const char   *text;                 /* headers and messages            */
    int32_t       y, h;                 /* relative to the list's top      */
};

/* The things the pointer can be over. */
enum target { T_NONE, T_ROW, T_ALL_BUTTON, T_LINK, T_SHUT_DOWN, T_POWER_MENU, T_SEARCH };

static struct {
    enum view       view;
    struct text_box search;
    struct row      rows[MAX_ROWS];
    int             row_count;
    int             selected;           /* row under the keyboard, or -1   */
    enum target     hover;
    int             hover_index;
    enum target     pressed;
} start;

/* The links in the right column: catalog entries. */
static const int links[] = { 2, 3, 4 };
#define LINK_COUNT ((int)(sizeof links / sizeof links[0]))

/* --------------------------------------------------------------- layout -- */

static struct gfx_rect left_panel(void)
{
    struct gfx_rect m = popup.rect;
    return gfx_rect_make(m.x + 8, m.y + 8, LEFT_W, m.h - 8 - BOTTOM_H);
}

static struct gfx_rect list_area(void)
{
    struct gfx_rect p = gfx_rect_inset(left_panel(), -4);
    p.h -= 34;                          /* the All Programs button below */
    return p;
}

static struct gfx_rect all_button(void)
{
    struct gfx_rect p = left_panel();
    return gfx_rect_make(p.x + 4, p.y + p.h - 32, p.w - 8, 28);
}

static struct gfx_rect search_box(void)
{
    struct gfx_rect p = left_panel();
    return gfx_rect_make(p.x, p.y + p.h + 7, p.w, 26);
}

static struct gfx_rect right_column(void)
{
    struct gfx_rect m = popup.rect;
    int32_t x = m.x + 8 + LEFT_W + 8;
    return gfx_rect_make(x, m.y + 6, m.x + m.w - 8 - x, m.h - 6 - BOTTOM_H);
}

static struct gfx_rect link_rect(int i)
{
    struct gfx_rect c = right_column();
    return gfx_rect_make(c.x, c.y + 96 + i * LINK_ROW, c.w, LINK_ROW - 2);
}

static struct gfx_rect shut_down_button(void)
{
    struct gfx_rect c = right_column();
    int32_t w = 84 + 22;
    int32_t x = c.x + (c.w - w) / 2;
    return gfx_rect_make(x, popup.rect.y + popup.rect.h - BOTTOM_H + 7, 84, 26);
}

static struct gfx_rect power_menu_button(void)
{
    struct gfx_rect b = shut_down_button();
    return gfx_rect_make(b.x + b.w - 1, b.y, 22, b.h);
}

/* ---------------------------------------------------------------- rows -- */

static void add_row(enum row_kind kind, int index, const char *text, int32_t h)
{
    if (start.row_count >= MAX_ROWS)
        return;
    int32_t y = start.row_count > 0
                ? start.rows[start.row_count - 1].y + start.rows[start.row_count - 1].h : 0;
    start.rows[start.row_count++] = (struct row){ kind, index, text, y, h };
}

static bool selectable(const struct row *r)
{
    return r->kind == ROW_APP || r->kind == ROW_PICTURE;
}

/* Alphabetical order of the catalog, for All Programs. */
static int compare_names(const char *a, const char *b)
{
    for (;; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        char y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y || x == '\0')
            return (unsigned char)x - (unsigned char)y;
    }
}

static void build_rows(void)
{
    start.row_count = 0;
    int32_t room = list_area().h;
    if (start.view == VIEW_MAIN) {
        bool any_pinned = false;
        for (int i = 0; i < app_count; i++)
            if (app_pinned(i)) {
                add_row(ROW_APP, i, NULL, ROW_BIG);
                any_pinned = true;
            }
        int recent[6];
        int n = apps_recent(recent, 6);
        bool separator = false;
        for (int k = 0; k < n; k++) {
            if (app_pinned(recent[k]))
                continue;
            if (!separator && any_pinned) {
                add_row(ROW_SEPARATOR, 0, NULL, 9);
                separator = true;
            }
            if (start.row_count > 0 &&
                start.rows[start.row_count - 1].y + start.rows[start.row_count - 1].h + ROW_BIG > room)
                break;
            add_row(ROW_APP, recent[k], NULL, ROW_BIG);
        }
    } else if (start.view == VIEW_ALL) {
        int order[32];
        int n = 0;
        for (int i = 0; i < app_count && n < 32; i++)
            order[n++] = i;
        for (int i = 1; i < n; i++)
            for (int j = i; j > 0 && compare_names(apps[order[j - 1]].name, apps[order[j]].name) > 0; j--) {
                int t = order[j];
                order[j] = order[j - 1];
                order[j - 1] = t;
            }
        for (int i = 0; i < n; i++)
            add_row(ROW_APP, order[i], NULL, ROW_SMALL);
    } else {
        const char *word = start.search.text;
        int found_apps = 0, found_pictures = 0;
        add_row(ROW_HEADER, 0, "Programs", HEADER_ROW);
        int header = start.row_count - 1;
        for (int i = 0; i < app_count; i++)
            if (text_contains(apps[i].name, word) ||
                (apps[i].program != NULL && text_contains(apps[i].program, word))) {
                add_row(ROW_APP, i, NULL, ROW_SMALL);
                found_apps++;
            }
        if (found_apps == 0)
            start.row_count = header;   /* no header for nothing */
        int pictures_header = start.row_count;
        add_row(ROW_HEADER, 0, "Pictures", HEADER_ROW);
        for (int i = 0; picture_name(i) != NULL; i++)
            if (text_contains(picture_name(i), word)) {
                add_row(ROW_PICTURE, i, NULL, ROW_SMALL);
                found_pictures++;
            }
        if (found_pictures == 0)
            start.row_count = pictures_header;
        if (found_apps + found_pictures == 0)
            add_row(ROW_TEXT, 0, "No items match your search.", ROW_SMALL);
    }
    /* Keep the keyboard selection on something selectable. */
    if (start.selected >= start.row_count || (start.selected >= 0 &&
                                              !selectable(&start.rows[start.selected])))
        start.selected = -1;
    if (start.view == VIEW_SEARCH && start.selected < 0)
        for (int i = 0; i < start.row_count; i++)
            if (selectable(&start.rows[i])) {
                start.selected = i;
                break;
            }
}

static struct gfx_rect row_rect(int i)
{
    struct gfx_rect l = list_area();
    return gfx_rect_make(l.x, l.y + start.rows[i].y, l.w, start.rows[i].h);
}

/* ------------------------------------------------------------- drawing -- */

static void draw_row(struct gfx_surface *s, int i)
{
    const struct row *row = &start.rows[i];
    struct gfx_rect r = row_rect(i);
    if (r.y + r.h > list_area().y + list_area().h)
        return;                         /* doesn't fit: not shown */
    switch (row->kind) {
    case ROW_SEPARATOR:
        gfx_draw_hline(s, r.x + 6, r.y + r.h / 2, r.w - 12, gfx_rgb(0xD6, 0xE5, 0xF5));
        return;
    case ROW_HEADER:
        gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(r.x + 6, r.y, r.w - 12, r.h),
                         row->text, GFX_ALIGN_LEFT, gfx_rgb(0x1E, 0x39, 0x5B));
        gfx_draw_hline(s, r.x + 6 + gfx_text_width(desktop.font_bold, row->text) + 8,
                       r.y + r.h / 2, r.w - 24 - gfx_text_width(desktop.font_bold, row->text),
                       gfx_rgb(0xD6, 0xE5, 0xF5));
        return;
    case ROW_TEXT:
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(r.x + 6, r.y, r.w - 12, r.h), row->text,
                         GFX_ALIGN_LEFT, TEXT_GREY);
        return;
    default:
        break;
    }
    bool hot = (start.hover == T_ROW && start.hover_index == i) || start.selected == i;
    struct gfx_rect box = gfx_rect_make(r.x, r.y + 1, r.w, r.h - 2);
    if (hot)
        draw_selection(s, box);
    const char *name;
    const struct app_icon *icon;
    if (row->kind == ROW_APP) {
        name = apps[row->index].name;
        icon = icon_get(apps[row->index].icon);
    } else {
        name = picture_name(row->index);
        icon = icon_get("image");
    }
    if (name == NULL)
        return;
    if (row->h >= ROW_BIG) {
        gfx_blend(s, r.x + 6, r.y + (r.h - 32) / 2, &icon->medium, gfx_surface_rect(&icon->medium),
                  255);
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(r.x + 46, r.y, r.w - 52, r.h), name,
                         GFX_ALIGN_LEFT, TEXT_DARK);
    } else {
        gfx_blend(s, r.x + 6, r.y + (r.h - 16) / 2, &icon->small, gfx_surface_rect(&icon->small),
                  255);
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(r.x + 30, r.y, r.w - 36, r.h), name,
                         GFX_ALIGN_LEFT, TEXT_DARK);
    }
}

static void start_draw(struct gfx_surface *s)
{
    struct gfx_rect m = popup.rect;
    draw_popup_shadow(s, m, 6);
    draw_dark_glass(s, m, 6);

    /* Left: the white panel and its list. */
    struct gfx_rect p = left_panel();
    gfx_fill_round_rect(s, p, 3, gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_round_rect(s, p, 3, 1, gfx_rgba(0, 0, 0, 0x90));
    build_rows();
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, list_area()));
    for (int i = 0; i < start.row_count; i++)
        draw_row(s, i);
    gfx_set_clip(s, saved);

    struct gfx_rect ab = all_button();
    gfx_draw_hline(s, ab.x + 2, ab.y - 3, ab.w - 4, gfx_rgb(0xD6, 0xE5, 0xF5));
    if (start.hover == T_ALL_BUTTON)
        draw_selection(s, ab);
    bool back = start.view != VIEW_MAIN;
    float ax = (float)ab.x + 14.0f, ay = (float)ab.y + 14.0f, d = back ? -3.0f : 3.0f;
    gfx_draw_line_smooth(s, ax - d, ay - 4.5f, ax + d, ay, 1.8f, TEXT_DARK);
    gfx_draw_line_smooth(s, ax + d, ay, ax - d, ay + 4.5f, 1.8f, TEXT_DARK);
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(ab.x + 28, ab.y, ab.w - 32, ab.h),
                     back ? "Back" : "All Programs", GFX_ALIGN_LEFT, TEXT_DARK);

    text_box_draw(s, search_box(), &start.search, "Search programs and pictures", true);

    /* Right: the user picture, the name, the links. */
    struct gfx_rect c = right_column();
    const struct app_icon *user = icon_get("user");
    struct gfx_rect pic = gfx_rect_make(c.x + (c.w - 58) / 2, c.y + 4, 58, 58);
    fill_round_gradient(s, pic, 4, gfx_rgba(255, 255, 255, 0x60), gfx_rgba(255, 255, 255, 0x20));
    gfx_draw_round_rect(s, pic, 4, 1, gfx_rgba(255, 255, 255, 0xA0));
    gfx_blend(s, pic.x + 5, pic.y + 5, &user->large, gfx_surface_rect(&user->large), 255);
    /* Who is logged in (this desktop runs as them). */
    static struct account_entry me;
    if (me.name[0] == '\0' && identity(&me) < 0)
        strlcpy(me.name, "Kovalen", sizeof me.name);
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(c.x + 10, c.y + 66, c.w - 20, 24),
                     me.name, GFX_ALIGN_LEFT, TEXT_LIGHT);
    for (int i = 0; i < LINK_COUNT; i++) {
        struct gfx_rect r = link_rect(i);
        if (start.hover == T_LINK && start.hover_index == i)
            draw_glass_hover(s, r, start.pressed == T_LINK);
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(r.x + 10, r.y, r.w - 20, r.h),
                         apps[links[i]].name, GFX_ALIGN_LEFT, TEXT_LIGHT);
    }

    /* Bottom right: Shut down, and the arrow for the other choices. */
    struct gfx_rect sd = shut_down_button(), pm = power_menu_button();
    fill_round_gradient(s, sd, 3, gfx_rgba(255, 255, 255, 0x40), gfx_rgba(255, 255, 255, 0x10));
    fill_round_gradient(s, pm, 3, gfx_rgba(255, 255, 255, 0x40), gfx_rgba(255, 255, 255, 0x10));
    if (start.hover == T_SHUT_DOWN)
        draw_glass_hover(s, sd, start.pressed == T_SHUT_DOWN);
    if (start.hover == T_POWER_MENU)
        draw_glass_hover(s, pm, start.pressed == T_POWER_MENU);
    gfx_draw_round_rect(s, sd, 3, 1, gfx_rgba(0, 0, 0, 0xA0));
    gfx_draw_round_rect(s, pm, 3, 1, gfx_rgba(0, 0, 0, 0xA0));
    gfx_draw_round_rect(s, gfx_rect_inset(sd, -1), 2, 1, gfx_rgba(255, 255, 255, 0x50));
    gfx_draw_round_rect(s, gfx_rect_inset(pm, -1), 2, 1, gfx_rgba(255, 255, 255, 0x50));
    gfx_draw_text_in(s, desktop.font, sd, "Shut down", GFX_ALIGN_CENTER, TEXT_LIGHT);
    float px = (float)pm.x + 11.0f, py = (float)pm.y + 13.0f;
    gfx_draw_line_smooth(s, px - 2.0f, py - 4.0f, px + 2.0f, py, 1.6f, TEXT_LIGHT);
    gfx_draw_line_smooth(s, px + 2.0f, py, px - 2.0f, py + 4.0f, 1.6f, TEXT_LIGHT);
}

/* ------------------------------------------------------------- actions -- */

static void run_row(int i)
{
    if (i < 0 || i >= start.row_count || !selectable(&start.rows[i]))
        return;
    struct row r = start.rows[i];
    popup_close();
    if (r.kind == ROW_APP) {
        app_launch(r.index, NULL);
    } else {
        const char *name = picture_name(r.index);
        if (name != NULL) {
            char path[FILE_PATH_MAX];
            snprintf(path, sizeof path, "/res/%s", name);
            app_launch(0, path);        /* Photos */
        }
    }
}

static void power_chosen(int index, void *context)
{
    (void)context;
    if (index == 0)
        power_action(POWER_RESTART);
    else if (index == 1)
        log_off();
}

static void set_view(enum view v)
{
    start.view = v;
    start.selected = -1;
    damage(popup.rect);
}

/* ------------------------------------------------------------- pointer -- */

static void hit_test(int32_t x, int32_t y, enum target *target, int *index)
{
    *target = T_NONE;
    *index = -1;
    if (gfx_rect_contains(list_area(), x, y)) {
        for (int i = 0; i < start.row_count; i++)
            if (selectable(&start.rows[i]) && gfx_rect_contains(row_rect(i), x, y)) {
                *target = T_ROW;
                *index = i;
            }
        return;
    }
    if (gfx_rect_contains(all_button(), x, y)) { *target = T_ALL_BUTTON; return; }
    if (gfx_rect_contains(search_box(), x, y)) { *target = T_SEARCH; return; }
    if (gfx_rect_contains(shut_down_button(), x, y)) { *target = T_SHUT_DOWN; return; }
    if (gfx_rect_contains(power_menu_button(), x, y)) { *target = T_POWER_MENU; return; }
    for (int i = 0; i < LINK_COUNT; i++)
        if (gfx_rect_contains(link_rect(i), x, y)) {
            *target = T_LINK;
            *index = i;
            return;
        }
}

static bool start_pointer(const struct input_event *e)
{
    build_rows();
    enum target t;
    int index;
    hit_test(e->x, e->y, &t, &index);
    if (t != start.hover || index != start.hover_index) {
        start.hover = t;
        start.hover_index = index;
        if (t == T_ROW)
            start.selected = -1;        /* the mouse takes over from the keys */
        damage(popup.rect);
    }
    bool left_down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool left_up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (left_down) {
        start.pressed = t;
        damage(popup.rect);
        return true;
    }
    if (!left_up)
        return true;
    enum target pressed = start.pressed;
    start.pressed = T_NONE;
    damage(popup.rect);
    if (pressed != t)
        return true;                    /* pressed on one thing, released on another */
    switch (t) {
    case T_ROW:
        run_row(index);
        break;
    case T_ALL_BUTTON:
        text_box_clear(&start.search);
        set_view(start.view == VIEW_MAIN ? VIEW_ALL : VIEW_MAIN);
        break;
    case T_LINK:
        popup_close();
        app_launch(links[index], NULL);
        break;
    case T_SHUT_DOWN:
        popup_close();
        power_action(POWER_OFF);
        break;
    case T_POWER_MENU: {
        struct gfx_rect b = power_menu_button();
        static const struct menu_item items[] = {
            { .label = "Restart", .disabled = false, .bold = false },
            { .label = "Log off", .disabled = false, .bold = false },
        };
        menu_open(b.x + b.w, b.y + b.h, true, items, 2, power_chosen, NULL);
        break;
    }
    default:
        break;
    }
    return true;
}

/* --------------------------------------------------------------- keys -- */

static void move_selection(int step)
{
    build_rows();
    int i = start.selected;
    for (int tries = 0; tries < start.row_count; tries++) {
        i = i < 0 ? (step > 0 ? 0 : start.row_count - 1)
                  : (i + step + start.row_count) % start.row_count;
        if (selectable(&start.rows[i]) &&
            row_rect(i).y + row_rect(i).h <= list_area().y + list_area().h) {
            start.selected = i;
            start.hover = T_NONE;
            damage(popup.rect);
            return;
        }
    }
}

static bool start_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    switch (e->key) {
    case KEY_ESCAPE:
        if (start.search.length > 0) {
            text_box_clear(&start.search);
            set_view(VIEW_MAIN);
        } else {
            popup_close();
        }
        return true;
    case KEY_UP:
        move_selection(-1);
        return true;
    case KEY_DOWN:
        move_selection(1);
        return true;
    case KEY_ENTER:
    case KEY_KP_ENTER:
        build_rows();
        run_row(start.selected);
        return true;
    default:
        break;
    }
    if (text_box_key(&start.search, e)) {
        set_view(start.search.length > 0 ? VIEW_SEARCH : VIEW_MAIN);
        damage(popup.rect);
    }
    return true;
}

static void start_closed(void)
{
    text_box_clear(&start.search);
    start.view = VIEW_MAIN;
    start.selected = -1;
    start.hover = T_NONE;
    start.pressed = T_NONE;
    damage(taskbar_rect());             /* the orb stops glowing */
}

void start_menu_toggle(void)
{
    if (popup.kind == POPUP_START) {
        popup_close();
        return;
    }
    int32_t h = desktop.work.h - 8 < MENU_H_MAX ? desktop.work.h - 8 : MENU_H_MAX;
    int32_t w = desktop.width - 4 < MENU_W ? desktop.width - 4 : MENU_W;
    struct popup p = {
        .kind = POPUP_START,
        .rect = gfx_rect_make(2, desktop.work.h - h, w, h),
        .draw = start_draw,
        .pointer = start_pointer,
        .key = start_key,
        .closed = start_closed,
    };
    start.view = VIEW_MAIN;
    start.selected = -1;
    popup_open(&p);
    damage(taskbar_rect());
}
