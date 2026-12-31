/*
 * klook.c - Kovalen Look (K570, the owner's design, December 2026).
 *
 * With the panel at the top and Settings > Panel > "Kovalen Look" on, a
 * maximized app gives up its title bar: the panel carries what it held.
 *
 *  ( Notepad ) ( [o][o] 2 v ) File  Edit  Format  View  ...   ( 15:42 )   [_][o][X]  v [us] (|)
 *    ^ the app's name          ^ its menu titles   ^ the rest  ^ clock      ^ its window   ^ the
 *      (the launcher, as                             (a menu)                 buttons        end zone
 *       "Applications" was)
 *
 * WHICH WINDOW
 * The topmost window shown, if it is a program's, maximized and not full
 * screen. Only one at a time; anything else on top of it - a normal
 * window, a dialog - ends the look for it and its title bar comes back.
 * A program with a menu bar tells us its titles (WM_MENUBAR; kui apps do
 * so by themselves). One without (a game, a viewer) merges all the same
 * (the owner, 23 December 2026): its title bar goes, its name and window
 * buttons are in the panel, and as there are no titles to make room for,
 * the centre zone (the clock) stays where it is. The desktop's own
 * windows never enter.
 *
 * WHAT THE WINDOW IS TOLD (wm/protocol.h, KOVALEN LOOK)
 * WM_EV_MENUBAR when it enters (with where each title's menu opens, in
 * its pixels) and when it leaves; then a new buffer of the new size, as
 * for any resize. A click on a title is WM_EV_MENU_OPEN: the app opens
 * its own menu, at the top of its window right under the panel - so the
 * menus look and work as they always did, and agents keep using kui_act
 * on them. The keyboard (Alt, F10, Alt+letter) stays the app's; the
 * titles it marks WM_MENU_FOCUSED and WM_MENU_OPEN light up here.
 *
 * THE PANEL
 * Titles go in the free stretch after the start zone; whatever stands in
 * the centre zone (the clock, by default) steps aside meanwhile - the
 * middle is all the app's (the owner, 23 December 2026); the window buttons sit
 * right before the end zone, small and touching, close rightmost. Titles
 * that don't fit go under a "..." button (a menu of them). The panel's
 * own parts are never covered: the titles only use the free stretch.
 * The texts are the program's, so they are cleaned (no control bytes,
 * cut to fit) and only ever drawn beside the app's own name.
 *
 * GETTING OUT (the owner's answers): restore the window (the panel's
 * restore button, a double-click on an empty part of the panel, or
 * dragging the app's name down - it comes off like a title bar), or put
 * another window on top, or turn the setting off.
 */
#include "desktop.h"
#include "panel_items.h"

#define TITLE_PAD       10          /* each side of a title's text          */
#define TITLE_MAX_W     160         /* a title at most (cut with "...")     */
#define MORE_W          30          /* the "..." button                     */
#define BUTTON_W        28          /* a window button (they touch)         */
#define SPACING         8           /* from the panel's parts               */
#define DOUBLE_MS       450         /* a double-click on the panel          */
#define NAME_MAX_W      200         /* the app's name on its button         */

enum hit { HIT_NONE, HIT_TITLE, HIT_MORE, HIT_MINIMIZE, HIT_MAXIMIZE, HIT_CLOSE };

/* Where everything goes now (worked out when asked: a dozen widths). */
struct look_layout {
    struct window  *w;
    uint32_t        count, shown;       /* titles; those in the panel        */
    struct gfx_rect title[WM_MENUBAR_MAX];
    struct gfx_rect more;               /* empty when all fit                */
    struct gfx_rect button[3];          /* minimize, maximize, close         */
};

static struct {
    uint32_t  id;                       /* the window in the look (0: none)  */
    enum hit  hover, pressed;
    int32_t   hover_title, pressed_title;
    uint64_t  last_click;               /* on an empty part: a double-click */
} kl = { .hover_title = -1, .pressed_title = -1 };

/* ------------------------------------------------------ which window -- */

static bool look_on(void)
{
    return desktop.layout == LAYOUT_PANTHEON && panel_shape_look(panel_shape_now());
}

/* The window that should be in the look now, or NULL. */
static struct window *candidate(void)
{
    if (!look_on() || windows_bar_hidden())
        return NULL;
    struct window *top = NULL;
    for (int i = stack_count - 1; i >= 0 && top == NULL; i--)
        if (!stack[i]->minimized)
            top = stack[i];
    /* a program's window, with a menu bar or without (the owner, 23
     * December 2026); never one of the desktop's own, but for the shell
     * scene's stand-in app */
    /* nor a system window (the file chooser, a question, the root
     * dialog): its frame carries the System mark, which the panel's menu
     * bar would hide (audit 15) */
    if (top == NULL || !top->maximized || top->fullscreen || top->system ||
        (top->client == NULL && !top->scene_program))
        return NULL;
    return top;
}

struct window *klook_window(void)
{
    struct window *w = kl.id != 0 ? window_find(kl.id) : NULL;
    return w != NULL && w->used ? w : NULL;
}

bool klook_hides_title(const struct window *w)
{
    return w != NULL && kl.id != 0 && w->id == kl.id;
}

const char *klook_app_name(void)
{
    struct window *w = klook_window();
    if (w == NULL)
        return NULL;
    if (w->app >= 0 && w->app < app_count && apps[w->app].name != NULL)
        return apps[w->app].name;
    return w->title[0] != '\0' ? w->title : "App";
}

/* ------------------------------------------------------------ layout -- */

static int32_t title_width(const struct wm_menu_title *t)
{
    int32_t w = gfx_text_width(desktop.font, t->text) + 2 * TITLE_PAD;
    return w > TITLE_MAX_W ? TITLE_MAX_W : w;
}

static void layout(struct look_layout *L)
{
    memset(L, 0, sizeof *L);
    L->w = klook_window();
    if (L->w == NULL)
        return;
    struct gfx_rect bar;
    int32_t from, to, end;
    panel_look_spans(&bar, &from, &to, &end);
    /* the buttons, touching, right before the end zone */
    int32_t bx = end - SPACING - 3 * BUTTON_W;
    for (int i = 0; i < 3; i++)
        L->button[i] = gfx_rect_make(bx + i * BUTTON_W, bar.y, BUTTON_W, bar.h);
    int32_t limit = to < bx - SPACING ? to : bx - SPACING;
    from += SPACING - 4;                /* the start zone left 4 px already */
    L->count = L->w->menubar.count;
    /* as many as fit; with any left over, room for "..." too */
    int32_t x = from;
    uint32_t fit = 0;
    for (; fit < L->count; fit++) {
        int32_t tw = title_width(&L->w->menubar.titles[fit]);
        if (x + tw > limit)
            break;
        x += tw;
    }
    if (fit < L->count) {
        while (fit > 0) {
            int32_t used = from;
            for (uint32_t i = 0; i < fit; i++)
                used += title_width(&L->w->menubar.titles[i]);
            if (used + MORE_W <= limit)
                break;
            fit--;
        }
    }
    x = from;
    for (uint32_t i = 0; i < fit; i++) {
        int32_t tw = title_width(&L->w->menubar.titles[i]);
        L->title[i] = gfx_rect_make(x, bar.y, tw, bar.h);
        x += tw;
    }
    L->shown = fit;
    if (fit < L->count && x + MORE_W <= limit)
        L->more = gfx_rect_make(x, bar.y, MORE_W, bar.h);
}

/* ------------------------------------------------- telling the window -- */

static void send_menubar(struct window *w, uint32_t count, const int32_t *x, int32_t top)
{
    struct wm_ev_menubar m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_EV_MENUBAR;
    m.header.window = w->id;
    m.count = count;
    m.top = top;
    for (uint32_t i = 0; i < count; i++)
        m.x[i] = x[i];
    if (w->client != NULL)
        client_send(w->client, &m, sizeof m, -1);
    w->look_sent = count;
    memcpy(w->look_x, m.x, sizeof w->look_x);  /* (zero past count) */
    w->look_top = top;
}

static void send_open(struct window *w, int32_t index)
{
    struct wm_ev_menu_open m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_EV_MENU_OPEN;
    m.header.window = w->id;
    m.index = index;
    if (w->client != NULL)
        client_send(w->client, &m, sizeof m, -1);
}

/* Where each title's menu opens in the window: under its title, or under
 * "..." for one that didn't fit; and how far down (an auto-hiding panel
 * lies over the window's top when it is out). */
static void places(const struct look_layout *L, int32_t x[WM_MENUBAR_MAX], int32_t *top)
{
    struct gfx_rect content = window_content(L->w);
    for (uint32_t i = 0; i < WM_MENUBAR_MAX; i++) {
        int32_t at = i < L->shown ? L->title[i].x
                   : !gfx_rect_empty(L->more) ? L->more.x : L->button[0].x;
        x[i] = i < L->count ? (at - content.x > 0 ? at - content.x : 0) : 0;
    }
    /* (the panel's whole rectangle: an auto-hiding one comes out over
     * the window, whose top is then under it) */
    struct gfx_rect bar;
    int32_t from, to, end;
    panel_look_spans(&bar, &from, &to, &end);
    *top = bar.y + bar.h - content.y > 0 ? bar.y + bar.h - content.y : 0;
}

void klook_update(void)
{
    struct window *now = candidate();
    struct window *was = klook_window();
    if (was != now) {
        kl.id = 0;
        kl.hover = kl.pressed = HIT_NONE;
        kl.hover_title = kl.pressed_title = -1;
        if (was != NULL) {
            send_menubar(was, 0, NULL, 0);  /* its bar comes back */
            window_look_changed(was);
        }
        if (now != NULL)
            kl.id = now->id;
        bar_changed();                  /* the panel shows it, or stops */
        damage(panel_rect());
    }
    if (now == NULL)
        return;
    struct look_layout L;
    layout(&L);
    int32_t x[WM_MENUBAR_MAX], top;
    places(&L, x, &top);
    bool entering = was != now;
    if (entering || now->look_sent != L.count || now->look_top != top ||
        memcmp(now->look_x, x, sizeof x) != 0)
        send_menubar(now, L.count, x, top);
    if (entering)
        window_look_changed(now);       /* no title bar: taller contents */
}

void klook_window_gone(struct window *w)
{
    if (klook_hides_title(w)) {
        kl.id = 0;
        kl.hover = kl.pressed = HIT_NONE;
        damage(panel_rect());
    }
}

/* WM_MENUBAR: kept clean - the panel draws these texts. */
void klook_menubar(struct window *w, const struct wm_menubar *m)
{
    struct wm_menubar clean;
    memset(&clean, 0, sizeof clean);
    clean.header = m->header;
    clean.count = m->count <= WM_MENUBAR_MAX ? m->count : 0;
    for (uint32_t i = 0; i < clean.count; i++) {
        const struct wm_menu_title *in = &m->titles[i];
        struct wm_menu_title *out = &clean.titles[i];
        size_t n = 0;
        for (; n + 1 < WM_MENU_TEXT_MAX && in->text[n] != '\0'; n++) {
            uint8_t c = (uint8_t)in->text[n];
            out->text[n] = c < 0x20 || c == 0x7F ? ' ' : (char)c;   /* no controls */
        }
        out->flags = in->flags & WM_MENU_FLAGS_KNOWN;
        out->access_at = in->access_at < n ? in->access_at : WM_MENU_NO_ACCESS;
    }
    if (memcmp(&clean, &w->menubar, sizeof clean) == 0)
        return;
    bool had = w->menubar.count > 0;
    w->menubar = clean;
    if (klook_hides_title(w) && had != (clean.count > 0))
        bar_changed();                  /* the centre zone steps aside, or back */
    if (klook_hides_title(w) || candidate() == w)
        damage(panel_rect());
}

/* ----------------------------------------------------------- drawing -- */

static bool any_focused(const struct window *w)
{
    for (uint32_t i = 0; i < w->menubar.count; i++)
        if (w->menubar.titles[i].flags & WM_MENU_FOCUSED)
            return true;
    return false;
}

static bool any_open(const struct window *w)
{
    for (uint32_t i = 0; i < w->menubar.count; i++)
        if (w->menubar.titles[i].flags & WM_MENU_OPEN)
            return true;
    return false;
}

static struct gfx_rect pill_of(struct gfx_rect r)
{
    int32_t h = r.h - 6 < 26 ? r.h - 6 : 26;
    return gfx_rect_make(r.x + 1, r.y + (r.h - h) / 2, r.w - 2, h);
}

void klook_draw(struct gfx_surface *s)
{
    struct look_layout L;
    layout(&L);
    if (L.w == NULL)
        return;
    bool keys = any_focused(L.w);
    for (uint32_t i = 0; i < L.shown; i++) {
        const struct wm_menu_title *t = &L.w->menubar.titles[i];
        struct gfx_rect r = L.title[i];
        bool open = (t->flags & WM_MENU_OPEN) != 0, focused = (t->flags & WM_MENU_FOCUSED) != 0;
        bool hot = kl.hover == HIT_TITLE && kl.hover_title == (int32_t)i;
        if (open || focused || hot)
            draw_flat_hover(s, pill_of(r), 6, open);
        uint32_t c = (t->flags & WM_MENU_ENABLED) ? FLAT_TEXT : look.text_3;
        struct gfx_rect text = gfx_rect_make(r.x + TITLE_PAD, r.y, r.w - 2 * TITLE_PAD, r.h);
        gfx_draw_text_in(s, desktop.font, text, t->text, GFX_ALIGN_LEFT, c);
        /* the access key, underlined while the keys are on the bar */
        if (keys && t->access_at != WM_MENU_NO_ACCESS) {
            int32_t ax = text.x + gfx_text_width_n(desktop.font, t->text, t->access_at);
            const char *p = t->text + t->access_at, *e = t->text + strlen(t->text);
            const char *q = p;
            (void)gfx_utf8_next(&q, e);
            int32_t aw = gfx_text_width_n(desktop.font, p, (size_t)(q - p));
            int32_t base = r.y + (r.h + desktop.font->line_height) / 2 - 1;
            if (ax + aw <= text.x + text.w)
                gfx_draw_hline(s, ax, base, aw, c);
        }
    }
    if (!gfx_rect_empty(L.more)) {
        bool hot = kl.hover == HIT_MORE;
        bool open_inside = false;       /* a menu of a title under "..." */
        for (uint32_t i = L.shown; i < L.count; i++)
            open_inside |= (L.w->menubar.titles[i].flags & (WM_MENU_OPEN | WM_MENU_FOCUSED)) != 0;
        if (hot || open_inside)
            draw_flat_hover(s, pill_of(L.more), 6, open_inside);
        float cx = (float)L.more.x + (float)L.more.w / 2.0f;
        float cy = (float)L.more.y + (float)L.more.h / 2.0f;
        for (int k = -1; k <= 1; k++)
            gfx_fill_circle(s, cx + 5.0f * (float)k, cy, 1.6f, FLAT_TEXT);
    }
    static const enum frame_part parts[3] = { PART_MINIMIZE, PART_MAXIMIZE, PART_CLOSE };
    for (int i = 0; i < 3; i++) {
        struct gfx_rect r = L.button[i];
        bool hot = kl.hover == (enum hit)(HIT_MINIMIZE + i);
        bool down = hot && kl.pressed == kl.hover;
        float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
        uint32_t c = FLAT_TEXT;
        if (hot && parts[i] == PART_CLOSE) {
            gfx_fill_round_rect(s, pill_of(r), 6, down ? gfx_rgb(0xA0, 0x28, 0x1C)
                                                       : gfx_rgb(0xD8, 0x3B, 0x2B));
            c = gfx_rgb(0xFF, 0xFF, 0xFF);
        } else if (hot) {
            draw_flat_hover(s, pill_of(r), 6, down);
        }
        window_flat_glyph(s, cx, cy, parts[i], true, c);
    }
}

struct gfx_rect klook_more_rect(void)
{
    struct look_layout L;
    layout(&L);
    return L.more;
}

/* ----------------------------------------------------------- pointer -- */

static enum hit hit_at(const struct look_layout *L, int32_t x, int32_t y, int32_t *title)
{
    *title = -1;
    for (uint32_t i = 0; i < L->shown; i++)
        if (gfx_rect_contains(L->title[i], x, y)) {
            *title = (int32_t)i;
            return HIT_TITLE;
        }
    if (gfx_rect_contains(L->more, x, y))
        return HIT_MORE;
    for (int i = 0; i < 3; i++)
        if (gfx_rect_contains(L->button[i], x, y))
            return (enum hit)(HIT_MINIMIZE + i);
    return HIT_NONE;
}

/* "..." chose title `index` (among those that didn't fit). */
static void more_chosen(int index, void *context)
{
    (void)context;
    struct window *w = klook_window();
    struct look_layout L;
    layout(&L);
    if (w != NULL && index >= 0 && L.shown + (uint32_t)index < L.count)
        send_open(w, (int32_t)(L.shown + (uint32_t)index));
}

static void open_more(const struct look_layout *L)
{
    struct menu_item items[WM_MENUBAR_MAX];
    int n = 0;
    for (uint32_t i = L->shown; i < L->count; i++, n++)
        items[n] = (struct menu_item){ .label = L->w->menubar.titles[i].text, .disabled = !(L->w->menubar.titles[i].flags & WM_MENU_ENABLED), .bold = false };
    if (n > 0) {
        if (any_open(L->w))
            send_open(L->w, -1);        /* the app's menu goes; ours opens */
        int32_t gap = panel_shape_now()->gap;
        menu_open(L->more.x, L->more.y + L->more.h + gap, false, items, n, more_chosen, NULL);
    }
}

bool klook_pointer(const struct input_event *e, bool on_part)
{
    struct look_layout L;
    layout(&L);
    if (L.w == NULL)
        return false;
    int32_t title;
    enum hit h = on_part ? HIT_NONE : hit_at(&L, e->x, e->y, &title);
    if (h != kl.hover || title != kl.hover_title) {
        kl.hover = h;
        kl.hover_title = title;
        damage(panel_rect());
        /* moving along the titles with a menu open: that one opens */
        if (h == HIT_TITLE && any_open(L.w) &&
            !(L.w->menubar.titles[title].flags & WM_MENU_OPEN) &&
            (L.w->menubar.titles[title].flags & WM_MENU_ENABLED))
            send_open(L.w, title);
    }
    bool left_down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool left_up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (left_down) {
        kl.pressed = h;
        kl.pressed_title = title;
        if (h == HIT_TITLE) {
            const struct wm_menu_title *t = &L.w->menubar.titles[title];
            if (t->flags & WM_MENU_OPEN)
                send_open(L.w, -1);     /* a second click closes it */
            else if (t->flags & WM_MENU_ENABLED)
                send_open(L.w, title);
            return true;
        }
        if (h == HIT_MORE) {
            open_more(&L);
            return true;
        }
        if (h != HIT_NONE) {
            damage(panel_rect());
            return true;
        }
        /* a press elsewhere on the panel: the app's menus close */
        if (any_open(L.w))
            send_open(L.w, -1);
        if (!on_part) {
            if (kl.last_click != 0 && desktop.now - kl.last_click < DOUBLE_MS) {
                kl.last_click = 0;
                window_toggle_maximize(L.w);    /* restored: out of the look */
                return true;
            }
            kl.last_click = desktop.now;
        }
        return false;
    }
    if (left_up && kl.pressed != HIT_NONE) {
        enum hit was = kl.pressed;
        kl.pressed = HIT_NONE;
        damage(panel_rect());
        if (was == h) {
            if (h == HIT_MINIMIZE)
                window_minimize(L.w);
            else if (h == HIT_MAXIMIZE)
                window_toggle_maximize(L.w);
            else if (h == HIT_CLOSE)
                window_ask_close(L.w);
        }
        return true;
    }
    return h != HIT_NONE && (e->changed & e->buttons) != 0;
}
