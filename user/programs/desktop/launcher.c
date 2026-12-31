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
 * button (a menu: Shut down, Restart, Log off). Settings > Personalisation
 * > Panel hides any of them ([launcher] hidden_shortcuts, K1030), but Lock
 * and Power stay while the panel's own power menu is hidden: a mouse
 * always has a way to lock and shut down (launcher_prefs.h, K1031).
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
 * THE SIZE (K1032, K1033): snug to the icons. The grid's spacing, its
 * margin and its most columns are the person's ([launcher] columns,
 * column_spacing, row_spacing, margin); the window is as wide as those
 * columns (fewer when there are fewer tiles) and as tall as the tallest
 * view - the top, or a stack with its title - up to the room the panel's
 * edge leaves; past that the grid scrolls (the wheel, the arrows, a thin
 * bar shows where; K1035: an app dragged near the top or bottom edge of
 * the rows scrolls them by itself, a row at a time - faster nearer the
 * edge, at most one row every AUTOSCROLL_FAST ms - and the wheel works
 * mid-drag, so an app can be dropped on a tile out of view).
 * launcher_fit() (user/lib/launcher_prefs.c) works it out; the panel's
 * flyout code keeps it on the screen at any edge.
 *
 * Typing searches every app at once (names and descriptions, stacks or
 * not); the arrows move through the grid or the list, Enter starts the
 * chosen one, Esc clears the search or closes. When nothing matches,
 * Enter runs what was typed as a command - the Run box without opening
 * it.
 */
#include "desktop.h"

#include "launcher_prefs.h"

/* The fixed parts' sizes are launcher_prefs.h's (launcher_fit uses them). */
#define PINNED_W    LAUNCHER_PINNED_W   /* the pinned list's side          */
#define HEADER_H    LAUNCHER_HEADER_H   /* the toolbar                     */
#define ROW_H       36                  /* a row of the list view          */
#define PIN_ROW     40                  /* a row of the pinned list        */
#define SEARCH_H    32
#define SEARCH_W    420                 /* at most; the toggle is left of it */
#define TOOL_W      LAUNCHER_TOOL_W     /* a toolbar button                */
#define MARGIN      LAUNCHER_EDGE       /* the toolbar's and search's edge */
#define TITLE_H     LAUNCHER_TITLE_H    /* "<  Stack name" in a stack      */
#define DRAG_START  6                   /* pixels before a press drags     */
/* K1035: an app dragged near the grid's top or bottom edge scrolls it, a
 * row at a time: every AUTOSCROLL_SLOW ms just inside the band, faster
 * the nearer the edge, at most one row every AUTOSCROLL_FAST ms. */
#define AUTOSCROLL_BAND 36              /* pixels from the edge            */
#define AUTOSCROLL_SLOW 450
#define AUTOSCROLL_FAST 150

/* A tile: an app, or (app < 0) a stack. */
struct tile {
    int app;
    int stack;
};

/* The toolbar's buttons, left to right (launcher_prefs.h names them). */
enum tool {
    TOOL_HOME = LAUNCHER_TOOL_HOME, TOOL_SEARCH = LAUNCHER_TOOL_SEARCH,
    TOOL_SETTINGS = LAUNCHER_TOOL_SETTINGS, TOOL_LOCK = LAUNCHER_TOOL_LOCK,
    TOOL_POWER = LAUNCHER_TOOL_POWER, TOOL_COUNT = LAUNCHER_TOOL_COUNT
};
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
    uint64_t        autoscroll_at;      /* K1035: the next row's time, 0: none */
    int             hover;              /* tile under the pointer, or -1   */
    int             pressed;
    int             selected;           /* tile under the keyboard          */
    bool            list;               /* the list view (else the grid)   */
    bool            show_pinned;        /* the right side, shown           */
    bool            pinned_wanted;      /* ... as [launcher] show_pinned says */
    int             scroll;             /* rows above (the list or the grid) */
    struct launcher_prefs prefs;        /* [launcher], read at each open   */
    bool            panel_power;        /* the panel shows its power menu  */
    int             columns;            /* the grid's (launcher_fit)       */
    int             tools[TOOL_COUNT];  /* the buttons drawn, left to right */
    int             tool_count;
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

/* The k-th button drawn (lc.tools[k] says which). */
static struct gfx_rect tool_rect(int k)
{
    struct gfx_rect p = popup.rect;
    int32_t right = p.x + p.w - LAUNCHER_TOOL_RIGHT;
    return gfx_rect_make(right - (lc.tool_count - k) * LAUNCHER_TOOL_STEP +
                         (LAUNCHER_TOOL_STEP - TOOL_W),
                         p.y + (HEADER_H - TOOL_W) / 2, TOOL_W, TOOL_W);
}

/* The place among the drawn buttons of button `tool`, or -1. */
static int tool_place(int tool)
{
    for (int k = 0; k < lc.tool_count; k++)
        if (lc.tools[k] == tool)
            return k;
    return -1;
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
    return lc.columns > 0 ? lc.columns : 1;
}

/* A row's height: the list's, or the grid's spacing. */
static int32_t row_h(void)
{
    return lc.list ? ROW_H : lc.prefs.row;
}

/* The whole rows that fit (a part row is not drawn). */
static int visible_rows(void)
{
    int n = (tiles_bottom() - tiles_top()) / row_h();
    return n > 0 ? n : 0;
}

/* The rows the shown tiles take. */
static int total_rows(void)
{
    int c = columns();
    return (lc.count + c - 1) / c;
}

static struct gfx_rect tile_rect(int i)
{
    struct gfx_rect b = body_rect();
    int32_t top = tiles_top();
    if (lc.list)
        return gfx_rect_make(b.x + MARGIN - 4, top + (i - lc.scroll) * ROW_H,
                             b.w - 2 * MARGIN + 8, ROW_H);
    int c = columns();
    int32_t w = lc.prefs.column, h = lc.prefs.row;
    int32_t lead = b.x + (b.w - c * w) / 2;     /* centred: the margin either side */
    return gfx_rect_make(lead + (i % c) * w, top + (i / c - lc.scroll) * h, w, h);
}

/* Is tile i where it can be seen (the list and the grid scroll by rows)? */
static bool tile_shown(int i)
{
    int row = i / columns();
    return row >= lc.scroll && row < lc.scroll + visible_rows();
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
    /* Every tile: what doesn't fit is scrolled to (K1033). */
    int fit = (int)(sizeof lc.shown / sizeof lc.shown[0]);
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

/* Scroll so that tile i's row can be seen. */
static void reveal(int i)
{
    if (i < 0)
        return;
    int row = i / columns();
    int n = visible_rows();
    if (row < lc.scroll)
        lc.scroll = row;
    else if (n > 0 && row >= lc.scroll + n)
        lc.scroll = row - n + 1;
}

static void scroll_by(int rows)
{
    int most = total_rows() - visible_rows();
    lc.scroll += rows;
    if (lc.scroll > most)
        lc.scroll = most;
    if (lc.scroll < 0)
        lc.scroll = 0;
}

/*
 * K1035: while an app is dragged in the grid, is the pointer in the band
 * along the top or the bottom of the rows shown, with rows to scroll to
 * that way? -1 up, +1 down, 0 neither; *every: the time between rows
 * there (AUTOSCROLL_SLOW at the band's inner side down to AUTOSCROLL_FAST
 * at the edge and past it). Only over the grid's side (not the pinned
 * list), and not above the rows (the search box, a stack's "<" row:
 * dropping there means something). Pure geometry: the self-test drives
 * it through launcher_tick.
 */
static int autoscroll_direction(int32_t x, int32_t y, uint64_t *every)
{
    struct gfx_rect b = body_rect();
    int vis = visible_rows();
    if (!lc.dragging || lc.list || vis <= 0 || x < b.x || x >= b.x + b.w)
        return 0;
    int32_t top = tiles_top(), bottom = top + vis * row_h();
    int32_t band = AUTOSCROLL_BAND < row_h() / 2 ? AUTOSCROLL_BAND : row_h() / 2;
    if (band < 1)
        return 0;
    int32_t depth;                      /* 0..band: how far into the band  */
    int direction;
    if (y >= top && y < top + band && lc.scroll > 0) {
        direction = -1;
        depth = top + band - y;
    } else if (y >= bottom - band && lc.scroll < total_rows() - vis) {
        direction = 1;
        depth = y >= bottom ? band : y - (bottom - band);
    } else {
        return 0;
    }
    *every = AUTOSCROLL_SLOW -
             (uint64_t)(AUTOSCROLL_SLOW - AUTOSCROLL_FAST) * (uint64_t)depth / (uint64_t)band;
    return direction;
}

uint64_t launcher_tick(void)
{
    uint64_t every = 0;
    int direction = popup.kind == POPUP_LAUNCHER
                  ? autoscroll_direction(lc.drag_x, lc.drag_y, &every) : 0;
    if (direction == 0) {
        lc.autoscroll_at = 0;           /* left the band, or at the end   */
        return UINT64_MAX;
    }
    if (lc.autoscroll_at == 0) {
        /* Just in the band: the first row after a moment, so a drag that
         * only passes through doesn't jump. */
        lc.autoscroll_at = desktop.now + every;
    } else if (desktop.now >= lc.autoscroll_at) {
        scroll_by(direction);
        lc.hover = -1;
        damage(popup.rect);
        /* From now, not from when it was due: a late pass never makes
         * up rows (the speed stays bounded). */
        lc.autoscroll_at = desktop.now + every;
        if (autoscroll_direction(lc.drag_x, lc.drag_y, &every) == 0) {
            lc.autoscroll_at = 0;       /* that was the last row          */
            return UINT64_MAX;
        }
    }
    return lc.autoscroll_at > desktop.now ? lc.autoscroll_at - desktop.now : 0;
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
    /* the first button drawn (with none: the name runs to the edge) */
    struct gfx_rect first = lc.tool_count > 0 ? tool_rect(0)
                          : gfx_rect_make(p.x + p.w - LAUNCHER_TOOL_RIGHT, p.y, 0, 0);
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(tx, p.y, first.x - tx - 8, HEADER_H),
                     me.name, GFX_ALIGN_LEFT, FLAT_TEXT);
    /* The buttons; the one under the pointer says what it does. */
    for (int k = 0; k < lc.tool_count; k++) {
        struct gfx_rect r = tool_rect(k);
        bool hot = lc.over == T_TOOL && lc.over_index == k;
        if (hot)
            draw_flat_hover(s, r, 8, lc.held == T_TOOL && lc.held_index == k);
        float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
        switch (lc.tools[k]) {
        case TOOL_HOME:     glyph_home(s, cx, cy, 1.0f, FLAT_TEXT); break;
        case TOOL_SEARCH:   draw_magnifier(s, cx, cy, FLAT_TEXT); break;
        case TOOL_SETTINGS: glyph_gear(s, cx, cy, 1.0f, FLAT_TEXT); break;
        case TOOL_LOCK:     draw_padlock(s, cx, cy + 1.0f, FLAT_TEXT); break;
        default:            draw_power_glyph(s, cx, cy + 1.0f, FLAT_TEXT); break;
        }
    }
    if (lc.over == T_TOOL && lc.over_index >= 0 && lc.over_index < lc.tool_count) {
        const char *what = tool_names[lc.tools[lc.over_index]];
        int32_t w = gfx_text_width(desktop.font_small, what);
        gfx_draw_text_in(s, desktop.font_small,
                         gfx_rect_make(first.x - w - 10, p.y, w, HEADER_H),
                         what, GFX_ALIGN_RIGHT, FLAT_TEXT_DIM);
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
    if (total_rows() > visible_rows() && visible_rows() > 0) {
        /* where the list or the grid is: a thin bar at the right of the rows */
        int32_t top = tiles_top(), h = tiles_bottom() - top;
        int32_t bar = h * visible_rows() / total_rows();
        int32_t y = top + (int32_t)((int64_t)(h - bar) * lc.scroll /
                                    (total_rows() - visible_rows()));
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
        int place = tool_place(TOOL_POWER);
        if (place < 0)
            return;                     /* not drawn: not pressed */
        struct gfx_rect r = tool_rect(place);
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
    for (int k = 0; k < lc.tool_count; k++)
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
    desk_save_soon();                   /* saving.c: off the screen's path */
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
    if (e->wheel != 0) {
        scroll_by(-e->wheel * 3);       /* + is up: earlier rows */
        lc.hover = tile_at(e->x, e->y);
        if (lc.dragging) {              /* K1035: the wheel works mid-drag */
            lc.drag_x = e->x;
            lc.drag_y = e->y;
        }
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
                tool_pressed(lc.tools[index]);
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
            lc.autoscroll_at = 0;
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

/* [launcher] and the panel's power menu, as they are now (K1030-K1033).
 * True if anything the launcher draws differs from what it had. */
static bool read_prefs(void)
{
    struct settings *st = desktop.settings;
    struct launcher_prefs p;
    launcher_prefs_read(&p, settings_get_string(st, "launcher", "hidden_shortcuts", ""),
                        settings_get_int(st, "launcher", "columns", LAUNCHER_COLUMNS_DEFAULT),
                        settings_get_int(st, "launcher", "column_spacing",
                                         LAUNCHER_COLUMN_DEFAULT),
                        settings_get_int(st, "launcher", "row_spacing", LAUNCHER_ROW_DEFAULT),
                        settings_get_int(st, "launcher", "margin", LAUNCHER_MARGIN_DEFAULT),
                        settings_get_int(st, "launcher", "max_height", 0));
    bool power = panel_items_shown(panel_arrangement(), PANEL_ITEM_POWER);
    bool pinned = settings_get_bool(st, "launcher", "show_pinned", true);
    bool changed = memcmp(&p, &lc.prefs, sizeof p) != 0 || power != lc.panel_power ||
                   pinned != lc.pinned_wanted;
    lc.prefs = p;
    lc.panel_power = power;
    lc.pinned_wanted = pinned;
    lc.show_pinned = pinned;            /* place() drops it on a narrow screen */
    lc.tool_count = 0;
    for (int t = 0; t < TOOL_COUNT; t++)
        if (launcher_tool_shown(&p, t, power))
            lc.tools[lc.tool_count++] = t;
    return changed;
}

/* The tiles the views hold: the top's, and the biggest stack's. */
static void count_tiles(int *top, int *biggest)
{
    *top = app_stack_count;
    *biggest = 0;
    for (int i = 0; i < app_count; i++)
        if (stack_of(i) < 0)
            (*top)++;
    for (int k = 0; k < app_stack_count; k++)
        if (app_stacks[k].count > *biggest)
            *biggest = app_stacks[k].count;
}

/* Where it goes and how big: snug to the grid (launcher_fit), beside the
 * panel's Applications item, on the screen. Sets lc.columns and
 * lc.show_pinned (dropped on a narrow screen). The same size while
 * searching: the box doesn't jump as results come and go. */
static struct gfx_rect place(void)
{
    struct launcher_fit_in in = { .pinned = lc.show_pinned, .tools = lc.tool_count,
                                  .room_w = panel_flyout_room_across(),
                                  .room_h = panel_flyout_room() };
    count_tiles(&in.top_tiles, &in.stack_tiles);
    struct launcher_box box;
    launcher_fit(&lc.prefs, &in, &box);
    lc.columns = box.columns;
    lc.show_pinned = box.pinned;
    return panel_flyout(panel_item_rect(PANEL_ITEM_APPS),
                        panel_anchor_x(PANEL_ITEM_APPS, box.w), box.w, box.h);
}

/* Open it showing `stack` (-1: the top), typing its name if `rename`. */
static void launcher_open(int stack, bool rename)
{
    stacks_load();
    (void)read_prefs();
    lc.list = strcmp(settings_get_string(desktop.settings, "launcher", "view", "grid"),
                     "list") == 0;
    lc.over = lc.held = T_NONE;
    struct popup p = {
        .kind = POPUP_LAUNCHER,
        .rect = place(),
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

/* Settings changed (the desktop reads them every two seconds, and the
 * panel's arrangement with them): an open launcher takes the new buttons
 * and size at once, keeping what was typed - unless the person is in the
 * middle of a drag or a rename; then the next open shows them. */
void launcher_settings_changed(void)
{
    if (!lc.dragging && !lc.renaming)
        stacks_forget();                /* [apps] and [stacks] may have changed too */
    if (popup.kind != POPUP_LAUNCHER || lc.dragging || lc.renaming)
        return;
    stacks_load();
    bool shown = lc.show_pinned;
    if (!read_prefs()) {
        lc.show_pinned = shown;         /* nothing new: as it was placed */
        return;
    }
    lc.over = lc.held = T_NONE;
    popup_resize(place());
    filter();
    damage(popup.rect);
}

void launcher_toggle(void)
{
    if (popup.kind == POPUP_LAUNCHER) {
        popup_close();
        return;
    }
    launcher_open(-1, false);
}

int launcher_shown_tools(int *out, int max)
{
    int n = 0;
    for (int k = 0; k < lc.tool_count && n < max; k++)
        out[n++] = lc.tools[k];
    return n;
}

struct gfx_rect launcher_tile_box(int i)
{
    if (i < 0 || i >= lc.count || lc.shown[i].app < 0)
        return gfx_rect_make(0, 0, 0, 0);
    return tile_rect(i);
}

void launcher_grid_facts(int *columns_out, int *rows_visible, int *rows_total, int *scroll)
{
    *scroll = lc.scroll;
    *columns_out = columns();
    *rows_visible = visible_rows();
    *rows_total = total_rows();
}
