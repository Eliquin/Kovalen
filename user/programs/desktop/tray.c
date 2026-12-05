/*
 * tray.c - the tray: small icons of programs running in the background.
 *
 *   panel:   ... [ v ] [us] (power) (network) (sound) (bell) |
 *                  |
 *                  v
 *            +--------------------+
 *            |  [M]  [D]  [T]     |    one cell per icon, four a row
 *            |  Music - playing   |    the tooltip of the one under
 *            +--------------------+    the pointer
 *
 * Like Windows' notification-area overflow: a program that keeps working
 * without a window - a music player, a download - puts an icon here with
 * WM_TRAY_SET (wm_tray_set in the library) and gets the clicks back as
 * WM_EV_TRAY. A program may have WM_TRAY_PER_PROGRAM icons, each named by
 * its own id; the tray holds TRAY_MAX in all. Its icons go when it closes
 * its connection or dies (client_remove calls tray_client_gone).
 *
 * The desktop never runs anything for a tray icon: a click is only a
 * message to the program, which decides what it means (usually: show my
 * window). The pictures come from /res by name, like a window's icon -
 * icon_get refuses odd names, so a program can't point it at other
 * files.
 */
#include "desktop.h"

#define TRAY_MAX    16
#define COLUMNS     4
#define CELL        40
#define PAD         10
#define TIP_H       24
#define EMPTY_W     250

struct tray_item {
    bool                used;
    struct client      *client;
    uint32_t            id;
    const struct icon  *icon;
    char                tooltip[WM_TRAY_TIP_MAX];
};

static struct tray_item items[TRAY_MAX];
static int hovered = -1;                /* items[] index under the pointer */
static int pressed = -1;

int tray_count(void)
{
    int n = 0;
    for (int i = 0; i < TRAY_MAX; i++)
        n += items[i].used;
    return n;
}

/* The used items in the order they came, at most TRAY_MAX. */
static int in_order(int *out)
{
    int n = 0;
    for (int i = 0; i < TRAY_MAX; i++)
        if (items[i].used)
            out[n++] = i;
    return n;
}

/* ------------------------------------------------------------ layout -- */

static int32_t flyout_width(int n)
{
    if (n == 0)
        return EMPTY_W;
    int cols = n < COLUMNS ? n : COLUMNS;
    int32_t w = 2 * PAD + cols * CELL;
    return w < 260 ? 260 : w;           /* room for the tooltip line */
}

static int32_t flyout_height(int n)
{
    if (n == 0)
        return 2 * PAD + TIP_H + 4;
    int rows = (n + COLUMNS - 1) / COLUMNS;
    return 2 * PAD + rows * CELL + TIP_H;
}

static struct gfx_rect cell_rect(int slot)
{
    struct gfx_rect p = popup.rect;
    return gfx_rect_make(p.x + PAD + (slot % COLUMNS) * CELL, p.y + PAD + (slot / COLUMNS) * CELL,
                         CELL, CELL);
}

/* Which items[] index is at (x, y), or -1. */
static int item_at(int32_t x, int32_t y)
{
    int order[TRAY_MAX];
    int n = in_order(order);
    for (int k = 0; k < n; k++)
        if (gfx_rect_contains(cell_rect(k), x, y))
            return order[k];
    return -1;
}

/* ------------------------------------------------------------- flyout -- */

static void tray_draw(struct gfx_surface *s)
{
    struct gfx_rect p = popup.rect;
    draw_popup_shadow(s, p, 10);
    draw_flyout(s, p, 10);
    int order[TRAY_MAX];
    int n = in_order(order);
    if (n == 0) {
        gfx_draw_text_in(s, desktop.font, gfx_rect_inset(p, PAD),
                         "No apps running in the background", GFX_ALIGN_CENTER, FLAT_TEXT_DIM);
        return;
    }
    for (int k = 0; k < n; k++) {
        const struct tray_item *it = &items[order[k]];
        struct gfx_rect c = cell_rect(k);
        if (order[k] == hovered)
            draw_flat_hover(s, gfx_rect_inset(c, 3), 8, order[k] == pressed);
        gfx_blit_scaled(s, gfx_rect_make(c.x + (CELL - 20) / 2, c.y + (CELL - 20) / 2, 20, 20),
                        &it->icon->medium, gfx_surface_rect(&it->icon->medium),
                        GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
    }
    const char *tip = hovered >= 0 ? items[hovered].tooltip : "";
    gfx_draw_text_in(s, desktop.font_small,
                     gfx_rect_make(p.x + PAD, p.y + p.h - PAD - TIP_H + 4, p.w - 2 * PAD, TIP_H - 4),
                     tip, GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
}

static void send_click(const struct tray_item *it, uint32_t button)
{
    struct wm_ev_tray m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_EV_TRAY;
    m.id = it->id;
    m.button = button;
    client_send(it->client, &m, sizeof m, -1);
}

static bool tray_pointer(const struct input_event *e)
{
    int at = item_at(e->x, e->y);
    if (at != hovered) {
        hovered = at;
        damage(popup.rect);
    }
    uint32_t buttons = BUTTON_LEFT | BUTTON_RIGHT | BUTTON_MIDDLE;
    uint32_t down = e->changed & e->buttons & buttons;
    uint32_t up = e->changed & ~e->buttons & buttons;
    if (down) {
        pressed = at;
        damage(popup.rect);
    } else if (up) {
        int was = pressed;
        pressed = -1;
        if (was >= 0 && was == at && items[at].used) {
            uint32_t button = (up & BUTTON_LEFT) ? BUTTON_LEFT
                            : (up & BUTTON_RIGHT) ? BUTTON_RIGHT : BUTTON_MIDDLE;
            send_click(&items[at], button);
            popup_close();
            return true;
        }
        damage(popup.rect);
    }
    return true;
}

static bool tray_key(const struct input_event *e)
{
    if (e->action != KEY_ACTION_RELEASE && e->key == KEY_ESCAPE)
        popup_close();
    return true;
}

static void tray_closed(void)
{
    hovered = pressed = -1;
    damage(bar_rect());
}

/* Where the flyout goes: under the anchor, kept on the screen. */
static struct gfx_rect place(struct gfx_rect anchor)
{
    int n = tray_count();
    int32_t w = flyout_width(n), h = flyout_height(n);
    int32_t x = anchor.x + anchor.w / 2 - w / 2;
    if (x + w > desktop.width - 4)
        x = desktop.width - 4 - w;
    if (x < 4)
        x = 4;
    return gfx_rect_make(x, desktop.work.y + 4, w, h);
}

static struct gfx_rect last_anchor;

void tray_toggle(struct gfx_rect anchor)
{
    if (popup.kind == POPUP_TRAY) {
        popup_close();
        return;
    }
    last_anchor = anchor;
    struct popup p = {
        .kind = POPUP_TRAY,
        .rect = place(anchor),
        .draw = tray_draw,
        .pointer = tray_pointer,
        .key = tray_key,
        .closed = tray_closed,
    };
    hovered = pressed = -1;
    popup_open(&p);
    damage(bar_rect());
}

/* Something changed: the panel (the chevron's tooltip count) and, when
 * open, the flyout's size. */
static void changed(void)
{
    damage(bar_rect());
    if (popup.kind == POPUP_TRAY) {
        hovered = pressed = -1;
        popup_resize(place(last_anchor));
    }
}

/* ----------------------------------------------------- from programs -- */

static struct tray_item *find(const struct client *c, uint32_t id)
{
    for (int i = 0; i < TRAY_MAX; i++)
        if (items[i].used && items[i].client == c && items[i].id == id)
            return &items[i];
    return NULL;
}

void tray_set(struct client *c, const struct wm_tray_set *m)
{
    if (m->id >= WM_TRAY_PER_PROGRAM)
        return;
    struct tray_item *it = find(c, m->id);
    if (it == NULL) {
        for (int i = 0; i < TRAY_MAX && it == NULL; i++)
            if (!items[i].used)
                it = &items[i];
        if (it == NULL)
            return;                     /* full: the program just has none */
        memset(it, 0, sizeof *it);
        it->used = true;
        it->client = c;
        it->id = m->id;
    }
    it->icon = icon_get(m->icon[0] != '\0' ? m->icon : "app");
    strlcpy(it->tooltip, m->tooltip, sizeof it->tooltip);
    changed();
}

void tray_remove(struct client *c, uint32_t id)
{
    struct tray_item *it = find(c, id);
    if (it == NULL)
        return;
    memset(it, 0, sizeof *it);
    changed();
}

void tray_client_gone(struct client *c)
{
    bool any = false;
    for (int i = 0; i < TRAY_MAX; i++)
        if (items[i].used && items[i].client == c) {
            memset(&items[i], 0, sizeof items[i]);
            any = true;
        }
    if (any)
        changed();
}
