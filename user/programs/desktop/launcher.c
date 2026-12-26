/*
 * launcher.c - the Pantheon layout's Applications launcher: a dark flyout
 * under the panel's Applications button. Its layout follows the owner's
 * sketch (16 December 2026):
 *
 *   +-------------------------------------------------------------------+
 *   | (o) Name                         [home] [Q] [gear] [lock] [power] |
 *   |-------------------------------------------------------------------|
 *   | [::] [ Q Search apps      ]                    | Pinned           |
 *   |                                                | [ic] Files       |
 *   |   [::::]    [icon]    [icon]    [icon]  [icon] | [ic] Notepad     |
 *   |  System T.   Files    Notepad  Calculator  ... | ...              |
 *   +-------------------------------------------------------------------+
 *
 * THE TOOLBAR: who is logged in (the round picture and the name), then
 * the person's home folder (Files), Search, Settings, Lock and the power
 * button (a menu: Shut down, Restart, Log off).
 *
 * THE LEFT SIDE: every program in the catalog, either as a grid of big
 * icons with stacks first - folders of apps (stacks.c), drawn as their
 * first four icons - or as a list sorted by name; the button left of the
 * search box switches between them ([launcher] view, kept). Clicking a
 * stack opens it ("<  System Tools" above its apps; Esc or the arrow goes
 * back). In the grid, dragging an app onto another makes a new stack,
 * onto a stack adds it, onto the "<" row takes it out again. Right-click
 * an app: open, pin or unpin, new stack, add to a stack, remove from its
 * stack; right-click a stack: open, rename, remove (its apps go back).
 *
 * THE RIGHT SIDE: the pinned apps, as a list (the same pins the panel
 * shows). Settings > Appearance hides it ([launcher] show_pinned).
 *
 * Typing searches every app at once (names and descriptions, stacks or
 * not); the arrows move through the grid or the list, Enter starts the
 * chosen one, Esc clears the search or closes. When nothing matches,
 * Enter runs what was typed as a command - the Run box without opening
 * it.
 */
#include "desktop.h"

#define LEFT_W      600                 /* the apps' side                  */
#define PINNED_W    232                 /* the pinned list's side          */
#define LAUNCHER_H  604
#define HEADER_H    64                  /* the toolbar                     */
#define TILE_W      110
#define TILE_H      104
#define ROW_H       36                  /* a row of the list view          */
#define PIN_ROW     40                  /* a row of the pinned list        */
#define SEARCH_H    32
#define SEARCH_W    420                 /* at most; the toggle is left of it */
#define TOOL_W      36                  /* a toolbar button                */
#define MARGIN      18
#define TITLE_H     34                  /* "<  Stack name" in a stack      */
#define DRAG_START  6                   /* pixels before a press drags     */

/* A tile: an app, or (app < 0) a stack. */
struct tile {
    int app;
    int stack;
};

/* The toolbar's buttons, left to right. */
enum tool { TOOL_HOME, TOOL_SEARCH, TOOL_SETTINGS, TOOL_LOCK, TOOL_POWER, TOOL_COUNT };
static const char *const tool_names[TOOL_COUNT] = {
    "Home folder", "Search", "Settings", "Lock", "Shut down or restart",
};

/* What else the pointer can be over (tiles have lc.hover). */
enum target { T_NONE, T_TOGGLE, T_TOOL, T_PIN };

static struct {
    struct text_box search;
    struct tile     shown[APPS_CATALOG_MAX + STACK_MAX];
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
    bool            list;               /* the list view (else the grid)   */
    bool            show_pinned;        /* the right side                  */
    int             scroll;             /* the list view: rows above       */
    int             pins[APPS_CATALOG_MAX]; /* the pinned apps shown       */
    int             pin_count;
    enum target     over, held;         /* the toolbar, toggle, pins       */
    int             over_index, held_index;
} lc;

/* ------------------------------------------------------------ geometry -- */

static int32_t left_w(void)
{
    return popup.rect.w - (lc.show_pinned ? PINNED_W : 0);
}

static struct gfx_rect body_rect(void)          /* the left side, under the toolbar */
{
    struct gfx_rect p = popup.rect;
    return gfx_rect_make(p.x, p.y + HEADER_H, left_w(), p.h - HEADER_H);
}

static struct gfx_rect pinned_rect(void)
{
    struct gfx_rect p = popup.rect;
    return gfx_rect_make(p.x + left_w(), p.y + HEADER_H, PINNED_W, p.h - HEADER_H);
}

static struct gfx_rect toggle_rect(void)
{
    struct gfx_rect b = body_rect();
    return gfx_rect_make(b.x + MARGIN, b.y + 14, SEARCH_H, SEARCH_H);
}

static struct gfx_rect search_rect(void)
{
    struct gfx_rect t = toggle_rect(), b = body_rect();
    int32_t x = t.x + t.w + 8;
    int32_t w = b.x + b.w - MARGIN - x;
    return gfx_rect_make(x, t.y, w < SEARCH_W ? w : SEARCH_W, SEARCH_H);
}

static struct gfx_rect tool_rect(int k)
{
    struct gfx_rect p = popup.rect;
    int32_t right = p.x + p.w - 14;
    return gfx_rect_make(right - (TOOL_COUNT - k) * (TOOL_W + 4) + 4,
                         p.y + (HEADER_H - TOOL_W) / 2, TOOL_W, TOOL_W);
}

static struct gfx_rect pin_row(int i)
{
    struct gfx_rect r = pinned_rect();
    return gfx_rect_make(r.x + 8, r.y + 46 + i * PIN_ROW, r.w - 18, PIN_ROW);
}

static bool in_stack(void)
{
    return lc.stack >= 0 && lc.search.length == 0 && !lc.list;
}

static struct gfx_rect title_rect(void)
{
    struct gfx_rect b = body_rect(), s = search_rect();
    return gfx_rect_make(b.x + MARGIN, s.y + s.h + 8, b.w - 2 * MARGIN, TITLE_H);
}

static int32_t tiles_top(void)
{
    struct gfx_rect s = search_rect();
    return s.y + s.h + 16 + (in_stack() ? TITLE_H : 0);
}

static int32_t tiles_bottom(void)
{
    return popup.rect.y + popup.rect.h - 8;
}

static int columns(void)
{
    if (lc.list)
        return 1;
    int c = (left_w() - 2 * MARGIN) / TILE_W;
    return c > 0 ? c : 1;
}

/* The list rows that fit. */
static int visible_rows(void)
{
    int n = (tiles_bottom() - tiles_top()) / ROW_H;
    return n > 0 ? n : 0;
}

static struct gfx_rect tile_rect(int i)
{
    struct gfx_rect b = body_rect();
    int32_t top = tiles_top();
    if (lc.list)
        return gfx_rect_make(b.x + MARGIN - 4, top + (i - lc.scroll) * ROW_H,
                             b.w - 2 * MARGIN + 8, ROW_H);
    int c = columns();
    int32_t lead = b.x + (b.w - c * TILE_W) / 2;
    return gfx_rect_make(lead + (i % c) * TILE_W, top + (i / c) * TILE_H, TILE_W, TILE_H);
}

/* Is tile i where it can be seen (the list scrolls)? */
static bool tile_shown(int i)
{
    return !lc.list || (i >= lc.scroll && i < lc.scroll + visible_rows());
}

/* --------------------------------------------------------------- what -- */

/* Alphabetical, ignoring case (ASCII letters). */
static int compare_names(const char *a, const char *b)
{
    for (;; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        char y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y || x == '\0')
            return (unsigned char)x - (unsigned char)y;
    }
}

static bool matches(int i)
{
    const struct app *a = &apps[i];
    return text_contains(a->name, lc.search.text) || text_contains(a->description, lc.search.text) ||
           (a->program != NULL && text_contains(a->program, lc.search.text));
}

/* The pinned apps, in the catalog's order. */
static void find_pins(void)
{
    lc.pin_count = 0;
    for (int i = 0; i < app_count && lc.pin_count < APPS_CATALOG_MAX; i++)
        if (app_pinned(i))
            lc.pins[lc.pin_count++] = i;
}

/* What is shown. The grid: the search's matches; else the open stack's
 * apps; else the stacks, then the apps in none - as many as fit. The
 * list: every app (or the search's matches) by name; it scrolls. */
static void filter(void)
{
    lc.count = 0;
    lc.scroll = 0;
    if (lc.stack >= app_stack_count || lc.list)
        lc.stack = -1;
    int max = (int)(sizeof lc.shown / sizeof lc.shown[0]);
    int rows = (tiles_bottom() - tiles_top()) / TILE_H;
    int fit = lc.list ? max : (rows > 0 ? rows : 0) * columns();
    if (fit > max)
        fit = max;
    if (lc.list) {
        for (int i = 0; i < app_count && lc.count < fit; i++)
            if (lc.search.length == 0 || matches(i))
                lc.shown[lc.count++] = (struct tile){ i, -1 };
        for (int i = 1; i < lc.count; i++)          /* by name: few, insertion */
            for (int j = i; j > 0 && compare_names(apps[lc.shown[j - 1].app].name,
                                                   apps[lc.shown[j].app].name) > 0; j--) {
                struct tile t = lc.shown[j];
                lc.shown[j] = lc.shown[j - 1];
                lc.shown[j - 1] = t;
            }
    } else if (lc.search.length > 0) {
        for (int i = 0; i < app_count && lc.count < fit; i++)
            if (matches(i))
                lc.shown[lc.count++] = (struct tile){ i, -1 };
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
    find_pins();
    lc.hover = -1;
    lc.pressed = -1;
    lc.selected = lc.count > 0 ? 0 : -1;
    if (lc.search.length == 0)
        lc.selected = -1;           /* nothing chosen until the arrows are used */
}

/* The list view: scroll so that row i can be seen. */
static void reveal(int i)
{
    if (!lc.list || i < 0)
        return;
    int n = visible_rows();
    if (i < lc.scroll)
        lc.scroll = i;
    else if (n > 0 && i >= lc.scroll + n)
        lc.scroll = i - n + 1;
}

static void scroll_by(int rows)
{
    int most = lc.count - visible_rows();
    lc.scroll += rows;
    if (lc.scroll > most)
        lc.scroll = most;
    if (lc.scroll < 0)
        lc.scroll = 0;
}

/* ------------------------------------------------------------ drawing -- */

static void draw_search(struct gfx_surface *s)
{
    struct gfx_rect r = search_rect();
    gfx_fill_round_rect(s, r, 8, look.field);
    gfx_draw_round_rect(s, r, 8, 1, look.field_border);
    /* A magnifier. */
    float cx = (float)r.x + 18.0f, cy = (float)r.y + (float)r.h / 2.0f - 1.0f;
    gfx_draw_circle(s, cx, cy, 5.0f, 1.6f, FLAT_TEXT_DIM);
    gfx_draw_line_smooth(s, cx + 3.6f, cy + 3.6f, cx + 7.5f, cy + 7.5f, 1.8f, FLAT_TEXT_DIM);

    int32_t tx = r.x + 34;
    struct gfx_rect text = gfx_rect_make(tx, r.y, r.w - 44, r.h);
    if (lc.search.length == 0) {
        gfx_draw_text_in(s, desktop.font, text, "Search apps", GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
        gfx_draw_vline(s, tx, r.y + 8, r.h - 16, FLAT_TEXT);
        return;
    }
    gfx_draw_text_in(s, desktop.font, text, lc.search.text, GFX_ALIGN_LEFT, FLAT_TEXT);
    int32_t cursor = tx + gfx_text_width_n(desktop.font, lc.search.text, lc.search.cursor);
    if (cursor < r.x + r.w - 10)
        gfx_draw_vline(s, cursor, r.y + 8, r.h - 16, FLAT_TEXT);
}

/* The view's button: four squares (the grid is on: press for the list) or
 * three lines (the list is on: press for the grid). It shows the view
 * that is on, lit, as a two-state button does. */
static void draw_toggle(struct gfx_surface *s)
{
    struct gfx_rect r = toggle_rect();
    bool hot = lc.over == T_TOGGLE;
    bool down = hot && lc.held == T_TOGGLE;
    shell_round_state(s, r, 8, shell_state_of(hot, down), hot ? (down ? 0x30 : 0x22) : 0x12,
                      true);
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    if (!lc.list) {
        for (int k = 0; k < 4; k++)
            gfx_fill_round_rect(s, gfx_rect_make((int32_t)cx - 7 + (k % 2) * 8,
                                                 (int32_t)cy - 7 + (k / 2) * 8, 6, 6), 1,
                                FLAT_TEXT);
    } else {
        for (int k = -1; k <= 1; k++) {
            gfx_fill_circle(s, cx - 6.0f, cy + (float)k * 5.0f, 1.3f, FLAT_TEXT);
            gfx_draw_line_smooth(s, cx - 3.0f, cy + (float)k * 5.0f, cx + 7.0f,
                                 cy + (float)k * 5.0f, 1.6f, FLAT_TEXT);
        }
    }
}

/* A house: the roof and the walls, with a door. */
static void draw_house(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    gfx_draw_line_smooth(s, cx - 8.0f, cy - 0.5f, cx, cy - 8.0f, 1.8f, color);
    gfx_draw_line_smooth(s, cx, cy - 8.0f, cx + 8.0f, cy - 0.5f, 1.8f, color);
    gfx_draw_line_smooth(s, cx - 5.5f, cy - 2.5f, cx - 5.5f, cy + 7.0f, 1.8f, color);
    gfx_draw_line_smooth(s, cx + 5.5f, cy - 2.5f, cx + 5.5f, cy + 7.0f, 1.8f, color);
    gfx_draw_line_smooth(s, cx - 5.5f, cy + 7.0f, cx + 5.5f, cy + 7.0f, 1.8f, color);
    gfx_fill_rect(s, gfx_rect_make((int32_t)cx - 1, (int32_t)cy + 2, 3, 5), color);
}

/* A gear: a ring with eight teeth around a hole. */
static void draw_gear(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    const float tau = 6.2831853f;
    gfx_draw_circle(s, cx, cy, 5.2f, 2.4f, color);
    for (int k = 0; k < 8; k++) {
        float a = tau * (float)k / 8.0f;
        gfx_draw_line_smooth(s, cx + 6.0f * gfx_cos(a), cy + 6.0f * gfx_sin(a),
                             cx + 8.6f * gfx_cos(a), cy + 8.6f * gfx_sin(a), 2.6f, color);
    }
}

static void draw_toolbar(struct gfx_surface *s)
{
    struct gfx_rect p = popup.rect;
    /* You: the round picture and your name. */
    float ax = (float)(p.x + MARGIN + 20), ay = (float)(p.y + HEADER_H / 2);
    if (look.high_contrast)             /* no grey disc: an edge round the picture */
        gfx_draw_circle(s, ax, ay, 19.5f, 1.0f, look.flyout_edge);
    else
        gfx_fill_circle(s, ax, ay, 20.0f, look.dark ? gfx_rgb(0x3A, 0x3A, 0x3A) : shell_tint(0x12));
    const struct app_icon *pic = icon_get("user");
    gfx_blit_scaled(s, gfx_rect_make((int32_t)ax - 14, (int32_t)ay - 14, 28, 28), &pic->large,
                    gfx_surface_rect(&pic->large), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
    static struct account_entry me;
    if (me.name[0] == '\0' && identity(&me) < 0)
        strlcpy(me.name, "Kovalen", sizeof me.name);
    int32_t tx = p.x + MARGIN + 50;
    struct gfx_rect first = tool_rect(0);
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(tx, p.y, first.x - tx - 8, HEADER_H),
                     me.name, GFX_ALIGN_LEFT, FLAT_TEXT);
    /* The buttons; the one under the pointer says what it does. */
    for (int k = 0; k < TOOL_COUNT; k++) {
        struct gfx_rect r = tool_rect(k);
        bool hot = lc.over == T_TOOL && lc.over_index == k;
        if (hot)
            draw_flat_hover(s, r, 8, lc.held == T_TOOL && lc.held_index == k);
        float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
        switch (k) {
        case TOOL_HOME:     draw_house(s, cx, cy, FLAT_TEXT); break;
        case TOOL_SEARCH:   draw_magnifier(s, cx, cy, FLAT_TEXT); break;
        case TOOL_SETTINGS: draw_gear(s, cx, cy, FLAT_TEXT); break;
        case TOOL_LOCK:     draw_padlock(s, cx, cy + 1.0f, FLAT_TEXT); break;
        default:            draw_power_glyph(s, cx, cy + 1.0f, FLAT_TEXT); break;
        }
    }
    if (lc.over == T_TOOL && lc.over_index >= 0 && lc.over_index < TOOL_COUNT) {
        int32_t w = gfx_text_width(desktop.font_small, tool_names[lc.over_index]);
        gfx_draw_text_in(s, desktop.font_small,
                         gfx_rect_make(first.x - w - 10, p.y, w, HEADER_H),
                         tool_names[lc.over_index], GFX_ALIGN_RIGHT, FLAT_TEXT_DIM);
    }
    gfx_draw_hline(s, p.x + 1, p.y + HEADER_H - 1, p.w - 2, shell_line(0x18));
}

static void draw_pinned(struct gfx_surface *s)
{
    struct gfx_rect r = pinned_rect();
    gfx_draw_vline(s, r.x, r.y + 12, r.h - 24, shell_line(0x18));
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(r.x + 18, r.y + 14, r.w - 36, 24),
                     "Pinned", GFX_ALIGN_LEFT, FLAT_TEXT);
    if (lc.pin_count == 0) {
        gfx_draw_text_wrapped(s, desktop.font_small,
                              gfx_rect_make(r.x + 18, r.y + 46, r.w - 36, 60),
                              "Right-click an app and choose Pin to keep it here.",
                              GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
        return;
    }
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, gfx_rect_make(r.x, r.y, r.w, r.h - 8)));
    for (int i = 0; i < lc.pin_count; i++) {
        struct gfx_rect row = pin_row(i);
        if (row.y + row.h > r.y + r.h - 8)
            break;                      /* more than fit: the rest stay hidden */
        if (lc.over == T_PIN && lc.over_index == i)
            draw_flat_hover(s, row, 8, lc.held == T_PIN && lc.held_index == i);
        const struct app *a = &apps[lc.pins[i]];
        const struct app_icon *icon = icon_get(a->icon);
        gfx_blit_scaled(s, gfx_rect_make(row.x + 8, row.y + (row.h - 24) / 2, 24, 24),
                        &icon->medium, gfx_surface_rect(&icon->medium),
                        GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(row.x + 42, row.y, row.w - 48, row.h),
                         a->name, GFX_ALIGN_LEFT, FLAT_TEXT);
    }
    s->clip = saved;
}

/* A stack: a rounded square with its first four icons. */
static void draw_stack_icon(struct gfx_surface *s, int32_t x, int32_t y, const struct stack *k)
{
    shell_round_state(s, gfx_rect_make(x, y, 48, 48), 10, SHELL_REST, 0x26, false);
    gfx_draw_round_rect(s, gfx_rect_make(x, y, 48, 48), 10, 1, shell_line(0x40));
    for (int j = 0; j < k->count && j < 4; j++) {
        const struct app_icon *icon = icon_get(apps[k->apps[j]].icon);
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

/* One app in the list view: its icon and name in a row. */
static void draw_list_row(struct gfx_surface *s, int i)
{
    struct gfx_rect t = tile_rect(i);
    if (i == lc.hover || i == lc.selected)
        draw_flat_hover(s, t, 8, i == lc.pressed);
    const struct app *a = &apps[lc.shown[i].app];
    const struct app_icon *icon = icon_get(a->icon);
    gfx_blit_scaled(s, gfx_rect_make(t.x + 10, t.y + (t.h - 24) / 2, 24, 24), &icon->medium,
                    gfx_surface_rect(&icon->medium), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(t.x + 46, t.y, t.w - 52, t.h), a->name,
                     GFX_ALIGN_LEFT, FLAT_TEXT);
}

static void launcher_draw(struct gfx_surface *s)
{
    draw_popup_shadow(s, popup.rect, 10);
    draw_flyout(s, popup.rect, 10);
    draw_toolbar(s);
    draw_toggle(s);
    draw_search(s);
    if (lc.show_pinned)
        draw_pinned(s);
    if (in_stack())
        draw_title(s);

    struct gfx_rect saved = s->clip;
    struct gfx_rect b = body_rect();
    gfx_set_clip(s, gfx_rect_intersect(saved, gfx_rect_make(b.x, tiles_top(), b.w,
                                                             tiles_bottom() - tiles_top())));
    for (int i = 0; i < lc.count; i++) {
        if (!tile_shown(i))
            continue;
        if (lc.list) {
            draw_list_row(s, i);
            continue;
        }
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
            const struct app_icon *icon = icon_get(apps[tile->app].icon);
            gfx_blend(s, t.x + (t.w - 48) / 2, t.y + 14, &icon->large,
                      gfx_surface_rect(&icon->large),
                      lc.dragging && tile->app == lc.drag_app ? 90 : 255);
            name = apps[tile->app].name;
        }
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(cell.x + 4, t.y + 68, cell.w - 8, 20),
                         name, GFX_ALIGN_CENTER, FLAT_TEXT);
    }
    s->clip = saved;
    if (lc.list && lc.count > visible_rows() && visible_rows() > 0) {
        /* where the list is: a thin bar at the right of the rows */
        int32_t top = tiles_top(), h = tiles_bottom() - top;
        int32_t bar = h * visible_rows() / lc.count;
        int32_t y = top + (int32_t)((int64_t)(h - bar) * lc.scroll /
                                    (lc.count - visible_rows()));
        gfx_fill_round_rect(s, gfx_rect_make(b.x + b.w - 8, y, 3, bar > 12 ? bar : 12), 1,
                            look.high_contrast ? look.text : shell_tint(0x40));  /* the thumb */
    }
    if (lc.dragging) {
        const struct app_icon *icon = icon_get(apps[lc.drag_app].icon);
        gfx_blend(s, lc.drag_x - 24, lc.drag_y - 24, &icon->large,
                  gfx_surface_rect(&icon->large), 220);
    }
    if (lc.count == 0 && lc.search.length > 0) {
        int32_t y = tiles_top() + 24;
        char text[TEXT_MAX + 40];
        snprintf(text, sizeof text, "No apps match \"%s\"", lc.search.text);
        gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(b.x + 20, y, b.w - 40, 22), text,
                         GFX_ALIGN_CENTER, FLAT_TEXT);
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(b.x + 20, y + 24, b.w - 40, 20),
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
    if (y < tiles_top() || y >= tiles_bottom())
        return -1;
    for (int i = 0; i < lc.count; i++)
        if (tile_shown(i) &&
            gfx_rect_contains(lc.list ? tile_rect(i) : gfx_rect_inset(tile_rect(i), 4), x, y))
            return i;
    return -1;
}

/* ----------------------------------------------------- the toolbar -- */

static int app_by_program(const char *program)
{
    for (int i = 0; i < app_count; i++)
        if (apps[i].program != NULL && strcmp(apps[i].program, program) == 0 &&
            apps[i].argument == NULL)
            return i;
    return -1;
}

enum { PM_SHUT_DOWN, PM_RESTART, PM_LOG_OFF, PM_COUNT };

static void power_chosen(int index, void *context)
{
    (void)context;
    switch (index) {
    case PM_SHUT_DOWN: power_action(POWER_OFF); break;
    case PM_RESTART:   power_action(POWER_RESTART); break;
    case PM_LOG_OFF:   log_off(); break;
    default:           break;
    }
}

static void tool_pressed(int k)
{
    switch (k) {
    case TOOL_HOME: {
        /* your home: /home/NAME, in Files */
        static struct account_entry me;
        char home[FILE_PATH_MAX];
        if (identity(&me) < 0 ||
            snprintf(home, sizeof home, "/home/%s", me.name) >= (int)sizeof home) {
            message_box("Applications", "Your home folder couldn't be found.", "info");
            return;
        }
        popup_close();
        const char *argv[] = { "files", home };
        if (program_launch_argv("files", argv, 2) < 0)
            message_box("Applications", "Files couldn't be started.", "info");
        return;
    }
    case TOOL_SEARCH:
    case TOOL_SETTINGS: {
        int app = app_by_program(k == TOOL_SEARCH ? "search" : "settings");
        popup_close();
        if (app >= 0)
            app_launch(app, NULL);
        return;
    }
    case TOOL_LOCK:
        popup_close();
        (void)lock_screen();            /* a failure is shown by lock.c */
        return;
    case TOOL_POWER: {
        /* a menu, not at once: one more click keeps work from going */
        struct gfx_rect r = tool_rect(TOOL_POWER);
        static const struct menu_item items[PM_COUNT] = {
            [PM_SHUT_DOWN] = { .label = "Shut down", .disabled = false, .bold = true },
            [PM_RESTART]   = { .label = "Restart", .disabled = false, .bold = false },
            [PM_LOG_OFF]   = { .label = "Log off", .disabled = false, .bold = false },
        };
        menu_open(r.x + r.w, r.y + r.h, false, items, PM_COUNT, power_chosen, NULL);
        return;
    }
    default:
        return;
    }
}

/* The toolbar's buttons, the view's toggle and the pinned rows. */
static enum target target_at(int32_t x, int32_t y, int *index)
{
    *index = -1;
    for (int k = 0; k < TOOL_COUNT; k++)
        if (gfx_rect_contains(tool_rect(k), x, y)) {
            *index = k;
            return T_TOOL;
        }
    if (gfx_rect_contains(toggle_rect(), x, y))
        return T_TOGGLE;
    if (lc.show_pinned) {
        struct gfx_rect r = pinned_rect();
        for (int i = 0; i < lc.pin_count; i++) {
            struct gfx_rect row = pin_row(i);
            if (row.y + row.h > r.y + r.h - 8)
                break;
            if (gfx_rect_contains(row, x, y)) {
                *index = i;
                return T_PIN;
            }
        }
    }
    return T_NONE;
}

/* The grid or the list, kept for the next time ([launcher] view). */
static void set_list(bool list)
{
    lc.list = list;
    settings_set_string(desktop.settings, "launcher", "view", list ? "list" : "grid");
    settings_save(desktop.settings);    /* a failure: only not kept */
    filter();
    damage(popup.rect);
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
    if (t.app < 0) {
        const struct menu_item items[SM_COUNT] = {
            [SM_OPEN]   = { .label = "Open", .disabled = false, .bold = true },
            [SM_RENAME] = { .label = "Rename", .disabled = false, .bold = false },
            [SM_SEP]    = { .label = NULL, .disabled = false, .bold = false },
            [SM_DELETE] = { .label = "Remove stack (keeps its apps)", .disabled = false, .bold = false },
        };
        menu_open(x, y, false, items, SM_COUNT, stack_menu_chosen, (void *)(uintptr_t)t.stack);
        return;
    }
    static char add_labels[STACK_MAX][STACK_NAME_MAX + 16];
    struct menu_item items[AM_ADD + STACK_MAX];
    int in = stack_of(t.app);
    items[AM_OPEN] = (struct menu_item){ .label = "Open", .disabled = false, .bold = true };
    /* a pin shows in the panel and in the launcher's Pinned list */
    items[AM_PIN] = (struct menu_item){ .label = app_pinned(t.app) ? "Unpin" : "Pin", .disabled = !app_pinnable(t.app), .bold = false };
    items[AM_SEP] = (struct menu_item){ .label = NULL, .disabled = false, .bold = false };
    items[AM_NEW_STACK] = (struct menu_item){ .label = "New stack with this app", .disabled = app_stack_count == STACK_MAX, .bold = false };
    items[AM_REMOVE] = (struct menu_item){ .label = "Remove from the stack", .disabled = in < 0, .bold = false };
    int n = AM_ADD;
    for (int k = 0; k < app_stack_count && n < 12; k++) {
        if (k == in)
            continue;
        snprintf(add_labels[n - AM_ADD], sizeof add_labels[0], "Add to %s", app_stacks[k].name);
        menu_stacks[n - AM_ADD] = k;
        items[n] = (struct menu_item){ .label = add_labels[n - AM_ADD], .disabled = false, .bold = false };
        n++;
    }
    lc.stack = in >= 0 ? in : -1;       /* where to come back to          */
    menu_open(x, y, false, items, n, app_menu_chosen, (void *)(uintptr_t)t.app);
}

enum { PN_OPEN, PN_UNPIN, PN_COUNT };

static void pin_menu_chosen(int index, void *context)
{
    int app = (int)(uintptr_t)context;
    if (index == PN_OPEN) {
        app_launch(app, NULL);
    } else if (index == PN_UNPIN) {
        app_set_pinned(app, false);
        launcher_open(lc.stack, false);
    }
}

static void pin_menu(int i, int32_t x, int32_t y)
{
    static const struct menu_item items[PN_COUNT] = {
        [PN_OPEN]  = { .label = "Open", .disabled = false, .bold = true },
        [PN_UNPIN] = { .label = "Unpin", .disabled = false, .bold = false },
    };
    menu_open(x, y, false, items, PN_COUNT, pin_menu_chosen, (void *)(uintptr_t)lc.pins[i]);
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
    if (lc.list && e->wheel != 0 && !lc.dragging) {
        scroll_by(-e->wheel * 3);       /* + is up: earlier rows */
        lc.hover = tile_at(e->x, e->y);
        damage(popup.rect);
        return true;
    }
    /* the toolbar, the toggle, the pinned rows */
    int index = -1;
    enum target t = lc.dragging ? T_NONE : target_at(e->x, e->y, &index);
    if (t != lc.over || index != lc.over_index) {
        lc.over = t;
        lc.over_index = index;
        damage(popup.rect);
    }
    if (t != T_NONE) {
        if (lc.hover != -1) {
            lc.hover = -1;
            damage(popup.rect);
        }
        if (down) {
            finish_rename(true);
            lc.held = t;
            lc.held_index = index;
            damage(popup.rect);
        } else if (up) {
            bool same = lc.held == t && lc.held_index == index;
            lc.held = T_NONE;
            damage(popup.rect);
            if (!same)
                return true;
            if (t == T_TOOL)
                tool_pressed(index);
            else if (t == T_TOGGLE)
                set_list(!lc.list);
            else if (t == T_PIN) {
                int app = lc.pins[index];
                popup_close();
                app_launch(app, NULL);
            }
        } else if (right_up && t == T_PIN) {
            pin_menu(index, e->x, e->y);
        }
        return true;
    }
    if (up && lc.held != T_NONE) {
        lc.held = T_NONE;               /* pressed there, let go elsewhere */
        damage(popup.rect);
    }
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
    } else if ((e->buttons & BUTTON_LEFT) && lc.pressed >= 0 && !lc.list &&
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
    case KEY_RIGHT: if (lc.list) return true; s = s < 0 ? 0 : s + 1; break;
    case KEY_LEFT:  if (lc.list) return true; s = s < 0 ? 0 : s - 1; break;
    case KEY_PAGE_DOWN: if (!lc.list) return true; s = s < 0 ? 0 : s + visible_rows(); break;
    case KEY_PAGE_UP:   if (!lc.list) return true; s = s < 0 ? 0 : s - visible_rows(); break;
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
        reveal(s);
        damage(popup.rect);
    }
    return true;
}

static void launcher_closed(void)
{
    lc.over = lc.held = T_NONE;
    damage(bar_rect());
}

/* Open it showing `stack` (-1: the top), typing its name if `rename`. */
static void launcher_open(int stack, bool rename)
{
    stacks_load();
    lc.show_pinned = settings_get_bool(desktop.settings, "launcher", "show_pinned", true);
    lc.list = strcmp(settings_get_string(desktop.settings, "launcher", "view", "grid"),
                     "list") == 0;
    lc.over = lc.held = T_NONE;
    int32_t want = LEFT_W + (lc.show_pinned ? PINNED_W : 0);
    if (lc.show_pinned && want > desktop.width - 8)
        lc.show_pinned = false;         /* a small screen: the apps first */
    want = LEFT_W + (lc.show_pinned ? PINNED_W : 0);
    int32_t w = want < desktop.width - 8 ? want : desktop.width - 8;
    /* Tall enough for the whole catalog (at most LAUNCHER_H), and that
     * size while searching too: the box doesn't jump as results go. */
    int c = (w - (lc.show_pinned ? PINNED_W : 0) - 2 * MARGIN) / TILE_W;
    if (c < 1)
        c = 1;
    int rows = (app_count + c - 1) / c;
    int32_t h = HEADER_H + 14 + SEARCH_H + 16 + TITLE_H + rows * TILE_H + 12;
    if (h > LAUNCHER_H)
        h = LAUNCHER_H;
    if (h > panel_flyout_room())
        h = panel_flyout_room();
    struct popup p = {
        .kind = POPUP_LAUNCHER,
        .rect = panel_flyout(panel_item_rect(PANEL_ITEM_APPS), panel_anchor_x(PANEL_ITEM_APPS, w), w, h),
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
