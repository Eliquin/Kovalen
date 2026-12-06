/*
 * launcher.c - the Pantheon layout's Applications launcher, as in
 * ByteShell's: a dark flyout under the panel's Applications button.
 *
 *   +------------------------------------------------+
 *   |  ( Q  Search apps                           )  |
 *   |                                                |
 *   |   [::::]    [icon]    [icon]    [icon]  [icon]  |
 *   |  System T.   Files    Notepad  Calculator  ...  |
 *   |                                                |
 *   +------------------------------------------------+
 *
 * Every program in the catalog, as a grid of big icons, with stacks
 * first: folders of apps (stacks.c), drawn as their first four icons.
 * Clicking a stack opens it ("<  System Tools" above its apps; Esc or the
 * arrow goes back). Dragging an app onto another makes a new stack,
 * onto a stack adds it, onto the "<" row takes it out again. Right-click
 * an app: open, pin or unpin, new stack, add to a stack, remove from its
 * stack; right-click a stack: open, rename, remove (its apps go back).
 *
 * Typing searches every app at once (names and descriptions, stacks or
 * not); the arrows move through the grid, Enter starts the chosen one, Esc
 * clears the search or closes. When nothing matches, Enter runs what was
 * typed as a command - the Run box without opening it.
 */
#include "desktop.h"

#define LAUNCHER_W  600
#define LAUNCHER_H  540
#define TILE_W      110
#define TILE_H      104
#define SEARCH_H    36
#define MARGIN      18
#define TITLE_H     34                  /* "<  Stack name" in a stack      */
#define DRAG_START  6                   /* pixels before a press drags     */

/* A tile: an app, or (app < 0) a stack. */
struct tile {
    int app;
    int stack;
};

static struct {
    struct text_box search;
    struct tile     shown[64];
    int             count;
    int             stack;              /* the open stack, or -1           */
    bool            renaming;           /* typing the open stack's name    */
    struct text_box name;
    int             press_x, press_y;
    bool            dragging;           /* an app tile follows the pointer */
    int             drag_app;
    int32_t         drag_x, drag_y;
    int             hover;              /* tile under the pointer, or -1   */
    int             pressed;
    int             selected;           /* tile under the keyboard          */
} lc;

static struct gfx_rect search_rect(void)
{
    struct gfx_rect p = popup.rect;
    return gfx_rect_make(p.x + MARGIN, p.y + MARGIN, p.w - 2 * MARGIN, SEARCH_H);
}

static bool in_stack(void)
{
    return lc.stack >= 0 && lc.search.length == 0;
}

static struct gfx_rect title_rect(void)
{
    struct gfx_rect p = popup.rect;
    return gfx_rect_make(p.x + MARGIN, p.y + MARGIN + SEARCH_H + 8, p.w - 2 * MARGIN, TITLE_H);
}

static int32_t tiles_top(void)
{
    return popup.rect.y + MARGIN + SEARCH_H + 16 + (in_stack() ? TITLE_H : 0);
}

static int columns(void)
{
    int c = (popup.rect.w - 2 * MARGIN) / TILE_W;
    return c > 0 ? c : 1;
}

static struct gfx_rect tile_rect(int i)
{
    struct gfx_rect p = popup.rect;
    int c = columns();
    int32_t lead = p.x + (p.w - c * TILE_W) / 2;
    int32_t top = tiles_top();
    return gfx_rect_make(lead + (i % c) * TILE_W, top + (i / c) * TILE_H, TILE_W, TILE_H);
}

/* What is shown: the search's matches; else the open stack's apps; else
 * the stacks, then the apps in none. */
static void filter(void)
{
    lc.count = 0;
    if (lc.stack >= app_stack_count)
        lc.stack = -1;
    int max = (int)(sizeof lc.shown / sizeof lc.shown[0]);
    int rows = (popup.rect.y + popup.rect.h - 8 - tiles_top()) / TILE_H;
    int fit = (rows > 0 ? rows : 0) * columns();
    if (fit > max)
        fit = max;
    if (lc.search.length > 0) {
        for (int i = 0; i < app_count && lc.count < fit; i++) {
            const struct app *a = &apps[i];
            if (!text_contains(a->name, lc.search.text) &&
                !text_contains(a->description, lc.search.text) &&
                (a->program == NULL || !text_contains(a->program, lc.search.text)))
                continue;
            lc.shown[lc.count++] = (struct tile){ i, -1 };
        }
    } else if (lc.stack >= 0) {
        const struct stack *k = &app_stacks[lc.stack];
        for (int j = 0; j < k->count && lc.count < fit; j++)
            lc.shown[lc.count++] = (struct tile){ k->apps[j], lc.stack };
    } else {
        for (int i = 0; i < app_stack_count && lc.count < fit; i++)
            lc.shown[lc.count++] = (struct tile){ -1, i };
        for (int i = 0; i < app_count && lc.count < fit; i++)
            if (stack_of(i) < 0)
                lc.shown[lc.count++] = (struct tile){ i, -1 };
    }
    lc.hover = -1;
    lc.pressed = -1;
    lc.selected = lc.count > 0 ? 0 : -1;
    if (lc.search.length == 0)
        lc.selected = -1;           /* nothing chosen until the arrows are used */
}

static void draw_search(struct gfx_surface *s)
{
    struct gfx_rect r = search_rect();
    gfx_fill_round_rect(s, r, 8, gfx_rgba(0, 0, 0, 0x40));
    gfx_draw_round_rect(s, r, 8, 1, gfx_rgba(0x80, 0x80, 0x80, 0x60));
    /* A magnifier. */
    float cx = (float)r.x + 20.0f, cy = (float)r.y + (float)r.h / 2.0f - 1.0f;
    gfx_draw_circle(s, cx, cy, 5.5f, 1.6f, FLAT_TEXT_DIM);
    gfx_draw_line_smooth(s, cx + 4.0f, cy + 4.0f, cx + 8.0f, cy + 8.0f, 1.8f, FLAT_TEXT_DIM);

    int32_t tx = r.x + 38;
    struct gfx_rect text = gfx_rect_make(tx, r.y, r.w - 48, r.h);
    if (lc.search.length == 0) {
        gfx_draw_text_in(s, desktop.font, text, "Search apps", GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
        gfx_draw_vline(s, tx, r.y + 9, r.h - 18, FLAT_TEXT);
        return;
    }
    gfx_draw_text_in(s, desktop.font, text, lc.search.text, GFX_ALIGN_LEFT, FLAT_TEXT);
    int32_t cursor = tx + gfx_text_width_n(desktop.font, lc.search.text, lc.search.cursor);
    if (cursor < r.x + r.w - 10)
        gfx_draw_vline(s, cursor, r.y + 9, r.h - 18, FLAT_TEXT);
}

/* A stack: a rounded square with its first four icons. */
static void draw_stack_icon(struct gfx_surface *s, int32_t x, int32_t y, const struct stack *k)
{
    gfx_fill_round_rect(s, gfx_rect_make(x, y, 48, 48), 10, gfx_rgba(0xff, 0xff, 0xff, 0x26));
    gfx_draw_round_rect(s, gfx_rect_make(x, y, 48, 48), 10, 1, gfx_rgba(0xff, 0xff, 0xff, 0x40));
    for (int j = 0; j < k->count && j < 4; j++) {
        const struct icon *icon = icon_get(apps[k->apps[j]].icon);
        gfx_blend(s, x + 6 + (j % 2) * 20, y + 6 + (j / 2) * 20, &icon->small,
                  gfx_surface_rect(&icon->small), 255);
    }
}

static void draw_title(struct gfx_surface *s)
{
    struct gfx_rect r = title_rect();
    if (lc.dragging && gfx_rect_contains(r, lc.drag_x, lc.drag_y))
        draw_flat_hover(s, r, 8, false);
    /* The back arrow. */
    float cx = (float)r.x + 14.0f, cy = (float)r.y + (float)r.h / 2.0f;
    gfx_draw_line_smooth(s, cx + 3.0f, cy - 6.0f, cx - 3.0f, cy, 1.8f, FLAT_TEXT);
    gfx_draw_line_smooth(s, cx - 3.0f, cy, cx + 3.0f, cy + 6.0f, 1.8f, FLAT_TEXT);
    struct gfx_rect text = gfx_rect_make(r.x + 30, r.y + 4, r.w - 30, r.h - 8);
    if (lc.renaming) {
        text_box_draw(s, text, &lc.name, "Stack name", true);
        return;
    }
    const char *hint = lc.dragging ? "  (drop here to take it out)" : "";
    char line[STACK_NAME_MAX + 40];
    snprintf(line, sizeof line, "%s%s", app_stacks[lc.stack].name, hint);
    gfx_draw_text_in(s, desktop.font_bold, text, line, GFX_ALIGN_LEFT, FLAT_TEXT);
}

static void launcher_draw(struct gfx_surface *s)
{
    draw_popup_shadow(s, popup.rect, 10);
    draw_flyout(s, popup.rect, 10);
    draw_search(s);
    if (in_stack())
        draw_title(s);

    for (int i = 0; i < lc.count; i++) {
        const struct tile *tile = &lc.shown[i];
        struct gfx_rect t = tile_rect(i);
        struct gfx_rect cell = gfx_rect_inset(t, 4);
        bool target = lc.dragging && gfx_rect_contains(cell, lc.drag_x, lc.drag_y) &&
                      tile->app != lc.drag_app && !in_stack();
        if (i == lc.hover || i == lc.selected || target)
            draw_flat_hover(s, cell, 8, i == lc.pressed || target);
        const char *name;
        if (tile->app < 0) {
            draw_stack_icon(s, t.x + (t.w - 48) / 2, t.y + 14, &app_stacks[tile->stack]);
            name = app_stacks[tile->stack].name;
        } else {
            const struct icon *icon = icon_get(apps[tile->app].icon);
            gfx_blend(s, t.x + (t.w - 48) / 2, t.y + 14, &icon->large,
                      gfx_surface_rect(&icon->large),
                      lc.dragging && tile->app == lc.drag_app ? 90 : 255);
            name = apps[tile->app].name;
        }
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(cell.x + 4, t.y + 68, cell.w - 8, 20),
                         name, GFX_ALIGN_CENTER, FLAT_TEXT);
    }
    if (lc.dragging) {
        const struct icon *icon = icon_get(apps[lc.drag_app].icon);
        gfx_blend(s, lc.drag_x - 24, lc.drag_y - 24, &icon->large,
                  gfx_surface_rect(&icon->large), 220);
    }
    if (lc.count == 0 && lc.search.length > 0) {
        struct gfx_rect p = popup.rect;
        int32_t y = p.y + MARGIN + SEARCH_H + 40;
        char text[TEXT_MAX + 40];
        snprintf(text, sizeof text, "No apps match \"%s\"", lc.search.text);
        gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(p.x + 20, y, p.w - 40, 22), text,
                         GFX_ALIGN_CENTER, FLAT_TEXT);
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(p.x + 20, y + 24, p.w - 40, 20),
                         "Press Enter to run it as a command", GFX_ALIGN_CENTER, FLAT_TEXT_DIM);
    }
}

static void launcher_open(int stack, bool rename);

static void open_stack(int stack)
{
    lc.stack = stack;
    lc.renaming = false;
    text_box_clear(&lc.search);
    filter();
    damage(popup.rect);
}

static void start_rename(void)
{
    if (lc.stack < 0)
        return;
    lc.renaming = true;
    text_box_clear(&lc.name);
    strlcpy(lc.name.text, app_stacks[lc.stack].name, sizeof lc.name.text);
    lc.name.length = lc.name.cursor = strlen(lc.name.text);
    damage(popup.rect);
}

static void finish_rename(bool keep)
{
    if (!lc.renaming)
        return;
    lc.renaming = false;
    if (keep)
        stack_rename(lc.stack, lc.name.text);
    damage(popup.rect);
}

static void launch(int i)
{
    if (i < 0 || i >= lc.count)
        return;
    if (lc.shown[i].app < 0) {
        open_stack(lc.shown[i].stack);
        return;
    }
    int app = lc.shown[i].app;
    popup_close();
    app_launch(app, NULL);
}

static int tile_at(int32_t x, int32_t y)
{
    for (int i = 0; i < lc.count; i++)
        if (gfx_rect_contains(gfx_rect_inset(tile_rect(i), 4), x, y))
            return i;
    return -1;
}

/* ------------------------------------------------- right-click menus -- */

enum { AM_OPEN, AM_PIN, AM_SEP, AM_NEW_STACK, AM_REMOVE, AM_ADD };   /* AM_ADD + stack */

static int menu_stacks[STACK_MAX];      /* the "Add to" rows' stacks       */

static void app_menu_chosen(int index, void *context)
{
    int app = (int)(uintptr_t)context;
    int back = lc.stack;
    switch (index) {
    case AM_OPEN:
        app_launch(app, NULL);
        return;
    case AM_PIN:
        app_set_pinned(app, !app_pinned(app));
        break;
    case AM_NEW_STACK: {
        int k = stack_create(app, -1);
        if (k >= 0) {
            launcher_open(k, true);
            return;
        }
        message_box("Applications", "There can be at most 8 stacks.", "info");
        return;
    }
    case AM_REMOVE:
        stack_remove_app(app);
        if (back >= app_stack_count)
            back = -1;
        break;
    default:
        if (index >= AM_ADD && index - AM_ADD < STACK_MAX) {
            int k = menu_stacks[index - AM_ADD];
            stack_add(k, app);
            back = stack_of(app);
        }
        break;
    }
    launcher_open(back, false);
}

enum { SM_OPEN, SM_RENAME, SM_SEP, SM_DELETE, SM_COUNT };

static void stack_menu_chosen(int index, void *context)
{
    int k = (int)(uintptr_t)context;
    switch (index) {
    case SM_OPEN:   launcher_open(k, false); break;
    case SM_RENAME: launcher_open(k, true); break;
    case SM_DELETE: stack_delete(k); launcher_open(-1, false); break;
    default:        break;
    }
}

static void tile_menu(int i, int32_t x, int32_t y)
{
    const struct tile t = lc.shown[i];
    popup_close();                      /* one pop-up at a time: the menu */
    if (t.app < 0) {
        const struct menu_item items[SM_COUNT] = {
            [SM_OPEN]   = { "Open", false, true },
            [SM_RENAME] = { "Rename", false, false },
            [SM_SEP]    = { NULL, false, false },
            [SM_DELETE] = { "Remove stack (keeps its apps)", false, false },
        };
        menu_open(x, y, false, items, SM_COUNT, stack_menu_chosen, (void *)(uintptr_t)t.stack);
        return;
    }
    static char add_labels[STACK_MAX][STACK_NAME_MAX + 16];
    struct menu_item items[AM_ADD + STACK_MAX];
    int in = stack_of(t.app);
    items[AM_OPEN] = (struct menu_item){ "Open", false, true };
    items[AM_PIN] = (struct menu_item){ app_pinned(t.app) ? "Unpin from the panel"
                                                          : "Pin to the panel",
                                        !app_pinnable(t.app), false };
    items[AM_SEP] = (struct menu_item){ NULL, false, false };
    items[AM_NEW_STACK] = (struct menu_item){ "New stack with this app",
                                              app_stack_count == STACK_MAX, false };
    items[AM_REMOVE] = (struct menu_item){ "Remove from the stack", in < 0, false };
    int n = AM_ADD;
    for (int k = 0; k < app_stack_count && n < 12; k++) {
        if (k == in)
            continue;
        snprintf(add_labels[n - AM_ADD], sizeof add_labels[0], "Add to %s", app_stacks[k].name);
        menu_stacks[n - AM_ADD] = k;
        items[n] = (struct menu_item){ add_labels[n - AM_ADD], false, false };
        n++;
    }
    lc.stack = in >= 0 ? in : -1;       /* where to come back to          */
    menu_open(x, y, false, items, n, app_menu_chosen, (void *)(uintptr_t)t.app);
}

/* ------------------------------------------------------ the pointer -- */

static void drop(int32_t x, int32_t y)
{
    int app = lc.drag_app;
    if (in_stack()) {
        if (gfx_rect_contains(title_rect(), x, y)) {
            stack_remove_app(app);
            lc.stack = lc.stack < app_stack_count ? lc.stack : -1;
        }
        filter();
        return;
    }
    int i = tile_at(x, y);
    if (i < 0 || lc.search.length > 0)
        return;
    struct tile t = lc.shown[i];
    if (t.app < 0) {
        stack_add(t.stack, app);
        filter();
    } else if (t.app != app) {
        int k = stack_create(t.app, app);
        if (k >= 0) {
            open_stack(k);
            start_rename();
        } else {
            message_box("Applications", "There can be at most 8 stacks.", "info");
        }
    }
}

static bool launcher_pointer(const struct input_event *e)
{
    int i = tile_at(e->x, e->y);
    bool down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool right_up = (e->changed & BUTTON_RIGHT) && !(e->buttons & BUTTON_RIGHT);
    if (lc.dragging) {
        lc.drag_x = e->x;
        lc.drag_y = e->y;
        damage(popup.rect);
        if (up) {
            lc.dragging = false;
            lc.pressed = -1;
            drop(e->x, e->y);
        }
        return true;
    }
    if (i != lc.hover) {
        lc.hover = i;
        damage(popup.rect);
    }
    if (right_up && i >= 0) {
        finish_rename(true);
        tile_menu(i, e->x, e->y);
        return true;
    }
    if (down) {
        if (lc.renaming && !gfx_rect_contains(title_rect(), e->x, e->y))
            finish_rename(true);
        if (in_stack() && !lc.renaming && i < 0 &&
            gfx_rect_contains(gfx_rect_make(title_rect().x, title_rect().y, 30, TITLE_H), e->x,
                              e->y)) {
            open_stack(-1);             /* the back arrow */
            return true;
        }
        lc.pressed = i;
        lc.press_x = e->x;
        lc.press_y = e->y;
        damage(popup.rect);
    } else if (up) {
        int was = lc.pressed;
        lc.pressed = -1;
        damage(popup.rect);
        if (i >= 0 && i == was)
            launch(i);
    } else if ((e->buttons & BUTTON_LEFT) && lc.pressed >= 0 &&
               lc.shown[lc.pressed].app >= 0 && lc.search.length == 0) {
        int dx = e->x - lc.press_x, dy = e->y - lc.press_y;
        if (dx * dx + dy * dy >= DRAG_START * DRAG_START) {
            lc.dragging = true;
            lc.drag_app = lc.shown[lc.pressed].app;
            lc.drag_x = e->x;
            lc.drag_y = e->y;
            damage(popup.rect);
        }
    }
    return true;
}

static bool launcher_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    if (lc.renaming) {
        if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER || e->key == KEY_ESCAPE)
            finish_rename(e->key != KEY_ESCAPE);
        else if (text_box_key(&lc.name, e))
            damage(popup.rect);
        return true;
    }
    int c = columns();
    int s = lc.selected;
    switch (e->key) {
    case KEY_ESCAPE:
        if (lc.search.length > 0) {
            text_box_clear(&lc.search);
            filter();
            damage(popup.rect);
        } else if (lc.stack >= 0) {
            open_stack(-1);
        } else {
            popup_close();
        }
        return true;
    case KEY_ENTER: case KEY_KP_ENTER:
        if (lc.count == 0 && lc.search.length > 0) {
            char command[TEXT_MAX];
            strlcpy(command, lc.search.text, sizeof command);
            popup_close();
            if (program_launch(command) < 0) {
                char text[TEXT_MAX + 64];
                snprintf(text, sizeof text, "\"%s\" couldn't be started.", command);
                message_box("Applications", text, "info");
            }
        } else {
            launch(s < 0 ? 0 : s);
        }
        return true;
    case KEY_RIGHT: s = s < 0 ? 0 : s + 1; break;
    case KEY_LEFT:  s = s < 0 ? 0 : s - 1; break;
    case KEY_DOWN:  s = s < 0 ? 0 : s + c; break;
    case KEY_UP:    s = s < 0 ? 0 : s - c; break;
    default:
        if (text_box_key(&lc.search, e)) {
            filter();
            damage(popup.rect);
        }
        return true;
    }
    if (lc.count == 0)
        return true;
    if (s < 0) s = 0;
    if (s >= lc.count) s = lc.count - 1;
    if (s != lc.selected) {
        lc.selected = s;
        damage(popup.rect);
    }
    return true;
}

static void launcher_closed(void)
{
    damage(bar_rect());
}

/* Open it showing `stack` (-1: the top), typing its name if `rename`. */
static void launcher_open(int stack, bool rename)
{
    stacks_load();
    int32_t w = LAUNCHER_W < desktop.width - 8 ? LAUNCHER_W : desktop.width - 8;
    /* Tall enough for the whole catalog (at most LAUNCHER_H), and that
     * size while searching too: the box doesn't jump as results go. */
    int c = (w - 2 * MARGIN) / TILE_W;
    if (c < 1)
        c = 1;
    int rows = (app_count + c - 1) / c;
    int32_t h = MARGIN + SEARCH_H + 16 + TITLE_H + rows * TILE_H + 12;
    if (h > LAUNCHER_H)
        h = LAUNCHER_H;
    if (h > desktop.work.h - 8)
        h = desktop.work.h - 8;
    struct popup p = {
        .kind = POPUP_LAUNCHER,
        .rect = gfx_rect_make(4, desktop.work.y + 4, w, h),
        .draw = launcher_draw,
        .pointer = launcher_pointer,
        .key = launcher_key,
        .closed = launcher_closed,
    };
    popup_open(&p);
    lc.dragging = false;
    open_stack(stack >= 0 && stack < app_stack_count ? stack : -1);
    if (rename)
        start_rename();
    damage(bar_rect());
}

void launcher_toggle(void)
{
    if (popup.kind == POPUP_LAUNCHER) {
        popup_close();
        return;
    }
    launcher_open(-1, false);
}
