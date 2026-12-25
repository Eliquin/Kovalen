/*
 * snip.c - the capture screen for Snip (wm/protocol.h, "SNIP";
 * docs/SNIP.md).
 *
 * The desktop takes the picture itself, so no program ever reads the
 * screen: /bin/snip only asks (WM_SNIP), and gets the part the PERSON
 * chose. The steps:
 *
 *   1. WM_SNIP passes the rules (the same rules 1 and 2 as the
 *      Magnifier's: the system's /bin/snip, this desktop's child, run as
 *      the person; one capture at a time; not while locked or while the
 *      root dialog is up). After its delay (0-10 s; the screen keeps
 *      working meanwhile, so a menu can be opened for the picture):
 *   2. the FREEZE: the whole scene is drawn once more into a picture of
 *      its own, as a frame draws it, but without the pointer and without
 *      the asking program's windows (Snip keeps out of its own snips);
 *   3. CHOOSING: every frame shows that picture dimmed, the part being
 *      chosen clear with a 2 px accent outline and its size, a small bar
 *      with the three ways (rectangle, window, whole screen) and an X,
 *      and a hint. All of the pointer and the keys are the capture's: a
 *      drag (rectangle), a click on a window, or the screen button takes
 *      the picture; Esc or X ends it with nothing taken;
 *   4. the chosen part is copied out of the frozen picture into shared
 *      memory made for Snip alone and sent READ-only with WM_EV_SNIP.
 * A lock, the root dialog coming up, or Snip ending stops it at once.
 *
 * Cost: the frozen picture is one screen of memory, held only while
 * choosing. Each frame repaints only what changed (the old and new
 * outline, label, the bar's hover); the dimming is a shift per pixel of
 * the damaged part, not a second copy of the screen.
 */
#include "desktop.h"

#define LINE        2                   /* the outline, as the Magnifier's */
#define BAR_BUTTON  40
#define BAR_H       48
#define HINT_H      26
#define START_WAIT_MS 2000              /* Super+Shift+S: one Snip starting */

enum phase { IDLE, WAITING, CHOOSING };
enum snip_part { SP_NONE = -1, SP_RECT = 0, SP_WINDOW = 1, SP_SCREEN = 2, SP_CLOSE = 3 };

static struct {
    enum phase phase;
    int64_t    owner_pid;
    uint32_t   mode;                    /* enum wm_snip_mode               */
    uint64_t   due;                     /* WAITING: when to freeze (ms)    */
    struct gfx_surface frozen;          /* CHOOSING: the screen as it was  */
    bool       dragging;
    int32_t    ax, ay;                  /* the drag's start                */
    struct gfx_rect sel;                /* the part shown clear (may be 0) */
    int        hover;                   /* enum snip_part under the pointer     */
    bool       freezing;                /* drawing the frozen picture now  */
    int64_t    starting_pid;            /* Super+Shift+S's Snip            */
    uint64_t   starting_at;
} snip = { .hover = SP_NONE };

static const char *const result_words[WM_SNIP_RESULT_COUNT] = {
    [WM_SNIP_OK]          = "",
    [WM_SNIP_CANCELLED]   = "you cancelled the snip",
    [WM_SNIP_NOT_SNIP]    = "only the system's Snip, started from the desktop, may take snips",
    [WM_SNIP_NOT_PERSON]  = "it must run as you - not as root, another account or an agent",
    [WM_SNIP_BUSY]        = "a snip is being taken already",
    [WM_SNIP_LOCKED]      = "the screen was locked, or a system dialog was up",
    [WM_SNIP_BAD_REQUEST] = "that way or delay is out of range",
    [WM_SNIP_NO_MEMORY]   = "the desktop has no memory for the picture",
};

/* Rules 1 and 2 (protocol.h): the system's Snip, run by the person. */
static uint32_t sender_rule(const struct client *c)
{
    struct process_details d;
    if (process_details(c->pid, &d) < 0)
        return WM_SNIP_NOT_SNIP;
    if (!(d.flags & PROCESS_DETAIL_SYSTEM) || d.parent_pid != desktop.pid ||
        strcmp(d.path, WM_SNIP_PROGRAM) != 0)
        return WM_SNIP_NOT_SNIP;
    if ((d.flags & PROCESS_DETAIL_AGENT) || d.uid == 0 || desktop.uid == 0 ||
        d.uid != desktop.uid)
        return WM_SNIP_NOT_PERSON;
    return WM_SNIP_OK;
}

static void answer(struct client *c, uint32_t result, int32_t w, int32_t h, int handle)
{
    if (c == NULL) {
        if (handle >= 0)
            handle_close(handle);
        return;
    }
    struct wm_ev_snip m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_EV_SNIP;
    m.result = result < WM_SNIP_RESULT_COUNT ? result : WM_SNIP_NOT_SNIP;
    m.mode = snip.mode;
    m.width = w;
    m.height = h;
    strlcpy(m.text, result_words[m.result], sizeof m.text);
    if (handle >= 0)
        client_send_rights(c, &m, sizeof m, handle, RIGHT_READ);
    else
        client_send(c, &m, sizeof m, -1);
}

/* Back to the live screen. */
static void finish(void)
{
    if (snip.phase == CHOOSING)
        damage_all();
    if (snip.frozen.pixels != NULL)
        gfx_surface_free(&snip.frozen); /* one screen: never kept idle */
    memset(&snip.frozen, 0, sizeof snip.frozen);
    snip.phase = IDLE;
    snip.owner_pid = 0;
    snip.dragging = false;
    snip.sel = gfx_rect_make(0, 0, 0, 0);
    snip.hover = SP_NONE;
}

static void stop(uint32_t result)
{
    if (snip.phase == IDLE)
        return;
    struct client *owner = client_of(snip.owner_pid);
    finish();
    answer(owner, result, 0, 0, -1);
}

/* ------------------------------------------------------------ freezing -- */

bool snip_freezing(void)
{
    return snip.freezing;
}

bool snip_hides(const struct window *w)
{
    return snip.freezing && w->client != NULL && w->client->pid == snip.owner_pid;
}

static void freeze(void)
{
    if (gfx_surface_alloc(&snip.frozen, desktop.width, desktop.height) < 0) {
        memset(&snip.frozen, 0, sizeof snip.frozen);
        stop(WM_SNIP_NO_MEMORY);
        return;
    }
    snip.freezing = true;               /* no pointer, no Snip windows */
    compose_scene(&snip.frozen);        /* its clip: all of it */
    snip.freezing = false;
    popup_close();                      /* a menu stays in the picture only */
    snip.phase = CHOOSING;
    snip.dragging = false;
    snip.sel = gfx_rect_make(0, 0, 0, 0);
    snip.hover = SP_NONE;
    damage_all();
}

void snip_request(struct client *c, const struct wm_snip *m)
{
    uint32_t rule = sender_rule(c);
    if (rule != WM_SNIP_OK) {
        answer(c, rule, 0, 0, -1);
        return;
    }
    if (m->mode >= WM_SNIP_MODE_COUNT || m->delay_s > WM_SNIP_DELAY_MAX) {
        answer(c, WM_SNIP_BAD_REQUEST, 0, 0, -1);
        return;
    }
    if (snip.phase != IDLE) {
        answer(c, WM_SNIP_BUSY, 0, 0, -1);
        return;
    }
    if (lock_requested() || portal_root_window() != NULL) {
        answer(c, WM_SNIP_LOCKED, 0, 0, -1);
        return;
    }
    snip.owner_pid = c->pid;
    snip.mode = m->mode;
    snip.phase = WAITING;
    snip.due = desktop.now + (uint64_t)m->delay_s * 1000u;
    if (m->delay_s == 0)
        freeze();                       /* (whole screen too: taken only on a click) */
}

void snip_client_gone(struct client *c)
{
    if (snip.phase != IDLE && c != NULL && c->pid == snip.owner_pid)
        finish();
}

void snip_screen_locked(void)
{
    stop(WM_SNIP_LOCKED);
}

uint64_t snip_tick(void)
{
    if (snip.phase == IDLE)
        return UINT64_MAX;
    if (portal_root_window() != NULL || lock_requested()) {
        stop(WM_SNIP_LOCKED);
        return UINT64_MAX;
    }
    if (snip.phase != WAITING)
        return UINT64_MAX;
    if (desktop.now >= snip.due) {
        freeze();
        return UINT64_MAX;
    }
    return snip.due - desktop.now;
}

bool snip_capturing(void)
{
    return snip.phase == CHOOSING;
}

/* Super+Shift+S. A Snip of the person's already running (the real one,
 * by rules 1 and 2) is summoned - it asks for a snip itself, as its New
 * - so the key never starts a crowd of them; otherwise one is started
 * with --new (and not again while that one is starting). Nothing while
 * a capture goes on. */
void snip_start(void)
{
    if (snip.phase != IDLE)
        return;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &clients[i];
        if (!c->used || c->uid != desktop.uid || sender_rule(c) != WM_SNIP_OK)
            continue;
        for (int k = stack_count - 1; k >= 0; k--)
            if (stack[k]->client == c) {
                window_activate(stack[k]);
                break;
            }
        struct wm_ev_summon m;
        memset(&m, 0, sizeof m);
        m.header.type = WM_EV_SUMMON;
        m.reason = WM_SUMMON_SHORTCUT;
        client_send(c, &m, sizeof m, -1);
        return;
    }
    if (snip.starting_pid != 0 && desktop.now - snip.starting_at < START_WAIT_MS) {
        struct process_details d;
        if (process_details(snip.starting_pid, &d) == 0 && !(d.flags & PROCESS_DETAIL_FINISHED))
            return;                     /* still starting: it will ask */
    }
    const char *argv[2] = { WM_SNIP_PROGRAM, "--new" };
    int64_t pid = program_launch_argv_pid(WM_SNIP_PROGRAM, argv, 2);
    if (pid < 0) {
        char text[120];
        snprintf(text, sizeof text, "Snip couldn't be started: %s.", error_name((int)pid));
        notify("Snip", text, "info");
        return;
    }
    snip.starting_pid = pid;
    snip.starting_at = desktop.now;
}

/* ------------------------------------------------------------ the parts -- */

static struct gfx_rect snipbar_rect(void)
{
    int32_t w = 4 * (BAR_BUTTON + 4) + 8 + 12;
    return gfx_rect_make((desktop.width - w) / 2, 24, w, BAR_H);
}

static struct gfx_rect button_rect(int part)
{
    struct gfx_rect b = snipbar_rect();
    int32_t x = b.x + 8 + part * (BAR_BUTTON + 4) + (part == SP_CLOSE ? 12 : 0);
    return gfx_rect_make(x, b.y + 6, BAR_BUTTON, BAR_H - 12);
}

static const char *hint_text(void)
{
    switch (snip.mode) {
    case WM_SNIP_WINDOW: return "Click a window to snip it.   Esc: cancel";
    case WM_SNIP_SCREEN: return "Click anywhere to snip the whole screen.   Esc: cancel";
    default:             return "Drag to choose the part to snip.   Esc: cancel";
    }
}

static struct gfx_rect hint_rect(void)
{
    struct gfx_rect b = snipbar_rect();
    int32_t w = gfx_text_width(desktop.font, hint_text()) + 24;
    return gfx_rect_make((desktop.width - w) / 2, b.y + b.h + 10, w, HINT_H);
}

/* The label with the size, under the part (above it at the bottom). */
static struct gfx_rect label_rect(struct gfx_rect sel, char *text, size_t size)
{
    snprintf(text, size, "%d x %d", sel.w, sel.h);
    int32_t w = gfx_text_width(desktop.font_bold, text) + 12, h = 20;
    int32_t y = sel.y + sel.h + 8;
    if (y + h > desktop.height)
        y = sel.y - h - 8 >= 0 ? sel.y - h - 8 : sel.y + 8;
    int32_t x = sel.x;
    if (x + w > desktop.width)
        x = desktop.width - w;
    return gfx_rect_make(x < 0 ? 0 : x, y, w, h);
}

/* Everything the part's decoration covers: outline and label. */
static struct gfx_rect decor_rect(struct gfx_rect sel)
{
    if (gfx_rect_empty(sel))
        return sel;
    char text[32];
    struct gfx_rect l = label_rect(sel, text, sizeof text);
    struct gfx_rect o = gfx_rect_make(sel.x - LINE, sel.y - LINE, sel.w + 2 * LINE,
                                      sel.h + 2 * LINE);
    return gfx_rect_union(o, l);
}

static void set_sel(struct gfx_rect r)
{
    struct gfx_rect screen = gfx_rect_make(0, 0, desktop.width, desktop.height);
    r = gfx_rect_intersect(r, screen);
    if (r.x == snip.sel.x && r.y == snip.sel.y && r.w == snip.sel.w && r.h == snip.sel.h)
        return;
    damage(decor_rect(snip.sel));
    snip.sel = r;
    damage(decor_rect(snip.sel));
}

/* The topmost window under (x, y) that the frozen picture shows. */
static struct gfx_rect window_under(int32_t x, int32_t y)
{
    for (int i = stack_count - 1; i >= 0; i--) {
        struct window *w = stack[i];
        if (w->minimized || (w->client != NULL && w->client->pid == snip.owner_pid))
            continue;
        if (gfx_rect_contains(w->frame, x, y))
            return w->frame;
    }
    return gfx_rect_make(0, 0, 0, 0);
}

static int part_at(int32_t x, int32_t y)
{
    for (int p = SP_RECT; p <= SP_CLOSE; p++)
        if (gfx_rect_contains(button_rect(p), x, y))
            return p;
    return SP_NONE;
}

/* ----------------------------------------------------------- the taking -- */

static void take(struct gfx_rect r)
{
    struct gfx_rect screen = gfx_rect_make(0, 0, snip.frozen.width, snip.frozen.height);
    r = gfx_rect_intersect(r, screen);
    if (gfx_rect_empty(r))
        return;
    struct client *owner = client_of(snip.owner_pid);
    uint64_t bytes = (uint64_t)r.w * (uint64_t)r.h * 4u;
    int handle = owner != NULL ? shm_create(bytes) : -1;
    uint32_t *copy = NULL;
    if (handle >= 0) {
        int err;
        copy = shm_map(handle, MAP_READ | MAP_WRITE, &err);
        if (copy == NULL) {
            handle_close(handle);
            handle = -1;
        }
    }
    if (copy != NULL) {
        for (int32_t y = 0; y < r.h; y++)
            memcpy(copy + (int64_t)y * r.w,
                   snip.frozen.pixels + (int64_t)(r.y + y) * snip.frozen.stride + r.x,
                   (size_t)r.w * 4u);
        memory_unmap(copy);
    }
    finish();
    if (handle < 0)
        answer(owner, WM_SNIP_NO_MEMORY, 0, 0, -1);
    else
        answer(owner, WM_SNIP_OK, r.w, r.h, handle);
}

static void choose_mode(uint32_t mode)
{
    if (mode == snip.mode)
        return;
    damage(hint_rect());
    snip.mode = mode;
    damage(snipbar_rect());
    damage(hint_rect());
    snip.dragging = false;
    set_sel(gfx_rect_make(0, 0, 0, 0));
}

bool snip_pointer(const struct input_event *e)
{
    if (snip.phase != CHOOSING)
        return false;
    int32_t x = e->x, y = e->y;
    bool pressed = (e->changed & e->buttons & BUTTON_LEFT) != 0;
    bool released = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);

    int hover = snip.dragging ? SP_NONE : part_at(x, y);
    if (hover != snip.hover) {
        snip.hover = hover;
        damage(snipbar_rect());
    }
    if (snip.dragging) {
        int32_t x0 = snip.ax < x ? snip.ax : x, y0 = snip.ay < y ? snip.ay : y;
        int32_t x1 = snip.ax < x ? x : snip.ax, y1 = snip.ay < y ? y : snip.ay;
        set_sel(gfx_rect_make(x0, y0, x1 - x0 + 1, y1 - y0 + 1));
        if (released) {
            snip.dragging = false;
            if (snip.sel.w >= 2 && snip.sel.h >= 2)
                take(snip.sel);         /* finishes the capture */
            else
                set_sel(gfx_rect_make(0, 0, 0, 0));
        }
        return true;
    }
    if (pressed && hover != SP_NONE) {
        if (hover == SP_CLOSE)
            stop(WM_SNIP_CANCELLED);
        else
            choose_mode((uint32_t)hover);
        return true;
    }
    switch (snip.mode) {
    case WM_SNIP_WINDOW:
        set_sel(hover == SP_NONE ? window_under(x, y) : gfx_rect_make(0, 0, 0, 0));
        if (pressed && !gfx_rect_empty(snip.sel))
            take(snip.sel);
        break;
    case WM_SNIP_SCREEN:
        if (pressed)
            take(gfx_rect_make(0, 0, desktop.width, desktop.height));
        break;
    default:
        if (pressed) {
            snip.dragging = true;
            snip.ax = x;
            snip.ay = y;
            set_sel(gfx_rect_make(x, y, 1, 1));
        }
        break;
    }
    return true;
}

bool snip_key(const struct input_event *e)
{
    if (snip.phase != CHOOSING)
        return false;
    if (e->key == KEY_L && (e->modifiers & MOD_SUPER))
        return false;                   /* Super+L still locks (and stops us) */
    if (e->key == KEY_ESCAPE && e->action == KEY_ACTION_PRESS)
        stop(WM_SNIP_CANCELLED);
    return true;                        /* every other key is ours: unused */
}

/* ------------------------------------------------------------ drawing -- */

static void draw_dimmed(struct gfx_surface *s)
{
    struct gfx_rect c = gfx_rect_intersect(s->clip, gfx_rect_make(0, 0, snip.frozen.width,
                                                                  snip.frozen.height));
    for (int32_t y = c.y; y < c.y + c.h; y++) {
        const uint32_t *from = snip.frozen.pixels + (int64_t)y * snip.frozen.stride + c.x;
        uint32_t *to = s->pixels + (int64_t)y * s->stride + c.x;
        for (int32_t x = 0; x < c.w; x++)
            to[x] = ((from[x] >> 1) & 0x007F7F7Fu) | 0xFF000000u;   /* half as bright */
    }
}

static void icon(struct gfx_surface *s, int part, int32_t cx, int32_t cy, uint32_t c)
{
    switch (part) {
    case SP_RECT:                     /* a dashed square */
        for (int32_t k = -7; k < 7; k += 3) {
            gfx_draw_hline(s, cx + k, cy - 6, 2, c);
            gfx_draw_hline(s, cx + k, cy + 6, 2, c);
            gfx_draw_vline(s, cx - 7, cy + k, 2, c);
            gfx_draw_vline(s, cx + 7, cy + k, 2, c);
        }
        break;
    case SP_WINDOW:                   /* a window with its title bar */
        gfx_draw_round_rect(s, gfx_rect_make(cx - 8, cy - 6, 16, 13), 2, 1, c);
        gfx_fill_rect(s, gfx_rect_make(cx - 8, cy - 6, 16, 3), c);
        break;
    case SP_SCREEN:                   /* a monitor */
        gfx_draw_round_rect(s, gfx_rect_make(cx - 8, cy - 6, 16, 11), 1, 1, c);
        gfx_draw_hline(s, cx - 4, cy + 7, 8, c);
        gfx_draw_vline(s, cx, cy + 5, 2, c);
        break;
    default:                            /* X */
        gfx_draw_line_smooth(s, (float)cx - 5, (float)cy - 5, (float)cx + 5, (float)cy + 5,
                             1.5f, c);
        gfx_draw_line_smooth(s, (float)cx + 5, (float)cy - 5, (float)cx - 5, (float)cy + 5,
                             1.5f, c);
        break;
    }
}

static void draw_bar(struct gfx_surface *s)
{
    struct gfx_rect b = snipbar_rect();
    gfx_draw_shadow(s, gfx_rect_make(b.x, b.y + 3, b.w, b.h), 10, 14, look.window_shadow);
    gfx_fill_round_rect(s, b, 10, look.flyout | 0xFF000000u);
    gfx_draw_round_rect(s, b, 10, 1, look.flyout_edge);
    for (int p = SP_RECT; p <= SP_CLOSE; p++) {
        struct gfx_rect r = button_rect(p);
        bool chosen = p != SP_CLOSE && (uint32_t)p == snip.mode;
        if (chosen) {
            gfx_fill_round_rect(s, r, 6, look.selected);
            gfx_draw_round_rect(s, r, 6, 1, look.accent);
        } else if (p == snip.hover) {
            gfx_fill_round_rect(s, r, 6, look.hover);
        }
        icon(s, p, r.x + r.w / 2, r.y + r.h / 2, look.text);
    }
    struct gfx_rect close = button_rect(SP_CLOSE);
    gfx_draw_vline(s, close.x - 8, b.y + 12, b.h - 24, look.separator);
    struct gfx_rect h = hint_rect();
    gfx_fill_round_rect(s, h, HINT_H / 2, gfx_rgba(0, 0, 0, 0xB0));
    gfx_draw_text_in(s, desktop.font, h, hint_text(), GFX_ALIGN_CENTER, 0xFFFFFFFFu);
}

void snip_draw(struct gfx_surface *s)
{
    draw_dimmed(s);
    if (!gfx_rect_empty(snip.sel)) {
        struct gfx_rect r = snip.sel;
        gfx_blit(s, r.x, r.y, &snip.frozen, r);
        gfx_draw_rect(s, gfx_rect_make(r.x - LINE, r.y - LINE, r.w + 2 * LINE, r.h + 2 * LINE),
                      LINE, look.accent);
        char text[32];
        struct gfx_rect l = label_rect(r, text, sizeof text);
        gfx_fill_round_rect(s, l, 4, look.accent);
        gfx_draw_text_in(s, desktop.font_bold, l, text, GFX_ALIGN_CENTER, look.on_accent);
    }
    draw_bar(s);
    wm_cursor_draw(s, desktop.cursor, desktop.pointer_x, desktop.pointer_y);
}

void snip_state(struct snip_state *out)
{
    out->phase = (int)snip.phase;
    out->mode = snip.mode;
    out->owner_pid = snip.owner_pid;
    out->sel = snip.sel;
    out->bar = snipbar_rect();
}
