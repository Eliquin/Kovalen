/*
 * tray.c - the tray: small icons of programs running in the background.
 *
 *   panel:   ... [ v ] [us] (power) (network) (sound) (bell) |
 *                  |
 *                  v        (the Classic taskbar has a [ ^ ] left of the
 *                            battery and the clock: it opens above)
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
 * window). A program may also give an icon a right-click MENU
 * (WM_TRAY_MENU: Search's Show, Index now, Settings, Quit): the desktop
 * draws it - the program may have no window to draw it in - and sends
 * back only the index of the item chosen (WM_EV_TRAY_MENU). The pictures come from /res by name, like a window's icon -
 * icon_get refuses odd names, so a program can't point it at other
 * files.
 */
#include "desktop.h"
#include "gates.h"

/* Room for every program to have an icon (audit 15: 16 places, four a
 * program, so four programs filled it): a program's first icon needs one
 * free place, its later ones wait for room beyond GATES_TRAY_KEEP. */
#define TRAY_MAX    32
_Static_assert(TRAY_MAX > GATES_TRAY_KEEP + WM_TRAY_PER_PROGRAM, "room for many programs");
#define COLUMNS     4
#define CELL        40
#define PAD         10
#define TIP_H       24
#define EMPTY_W     250

struct tray_item {
    bool                used;
    struct client      *client;
    uint32_t            id;
    const struct app_icon  *icon;
    /* "program: tooltip" - the kernel's name of the program first, so an
     * icon can't pose as one of the system's indicators ("Wi-Fi"); the
     * program's text cleaned (gates_clean_text). */
    char                tooltip[WM_PROGRAM_MAX + 2 + GFX_TEXT_SAFE_SIZE(WM_TRAY_TIP_MAX)];
    struct wm_tray_menu_item menu[WM_TRAY_MENU_ITEMS];
    int                 menu_count;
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

/* The menu being shown: a copy, so a program that changes or loses its
 * icon meanwhile can't pull the labels from under it. The choice goes to
 * the program only if it still has that icon. */
static struct {
    int64_t pid;
    uint32_t id;
    int map[WM_TRAY_MENU_ITEMS];        /* menu row -> the program's item  */
    char labels[WM_TRAY_MENU_ITEMS][WM_TRAY_LABEL_MAX];
} shown;

static void menu_chosen(int row, void *unused)
{
    (void)unused;
    if (row < 0 || row >= WM_TRAY_MENU_ITEMS || shown.map[row] < 0)
        return;
    struct client *c = client_of(shown.pid);
    struct tray_item *it = NULL;
    for (int i = 0; i < TRAY_MAX && c != NULL; i++)
        if (items[i].used && items[i].client == c && items[i].id == shown.id)
            it = &items[i];
    if (it == NULL)
        return;
    struct wm_ev_tray_menu m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_EV_TRAY_MENU;
    m.id = shown.id;
    m.item = (uint32_t)shown.map[row];
    client_send(c, &m, sizeof m, -1);
}

static void open_menu(const struct tray_item *it, int32_t x, int32_t y)
{
    struct menu_item list[WM_TRAY_MENU_ITEMS];
    memset(list, 0, sizeof list);       /* the fields a tray item has no word for */
    memset(&shown, 0, sizeof shown);
    shown.pid = it->client->pid;
    shown.id = it->id;
    for (int i = 0; i < it->menu_count; i++) {
        const struct wm_tray_menu_item *m = &it->menu[i];
        strlcpy(shown.labels[i], m->label, sizeof shown.labels[i]);
        bool separator = (m->flags & WM_TRAY_ITEM_SEPARATOR) != 0;
        list[i].label = separator ? NULL : shown.labels[i];
        list[i].disabled = (m->flags & WM_TRAY_ITEM_DISABLED) != 0;
        list[i].bold = (m->flags & WM_TRAY_ITEM_BOLD) != 0;
        shown.map[i] = separator || list[i].disabled ? -1 : i;
    }
    menu_open(x, y, false, list, it->menu_count, menu_chosen, NULL);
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
            if (button == BUTTON_RIGHT && items[at].menu_count > 0) {
                /* Its menu, where the click was; the flyout goes. */
                struct tray_item it = items[at];
                popup_close();
                open_menu(&it, e->x, e->y);
                return true;
            }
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

/* Where the flyout goes: next to the anchor (under the panel, above the
 * taskbar), kept on the screen. */
static struct gfx_rect place(struct gfx_rect anchor)
{
    int n = tray_count();
    return bar_flyout_rect(anchor, flyout_width(n), flyout_height(n));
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

/* A program's refused icon, in the log once per program (it may keep
 * asking): the rule that said no. */
static void refused(struct client *c, int error)
{
    if (c->tray_told)
        return;
    c->tray_told = true;
    program_log(LOG_PROBLEM, "desktop: %s's tray icon refused: %s", c->path,
                error == -EPERM ? "only the person's own programs (or root's) put icons in "
                                  "the tray"
                                : "the tray has no room for another icon of that program");
}

void tray_set(struct client *c, const struct wm_tray_set *m)
{
    if (m->id >= WM_TRAY_PER_PROGRAM)
        return;
    struct tray_item *it = find(c, m->id);
    if (it == NULL) {
        unsigned free_places = 0, mine = 0;
        struct tray_item *slot = NULL;
        for (int i = 0; i < TRAY_MAX; i++) {
            if (!items[i].used) {
                free_places++;
                if (slot == NULL)
                    slot = &items[i];
            } else if (items[i].client == c) {
                mine++;
            }
        }
        int admit = gates_tray_admit(free_places, mine, c->uid, desktop.uid);
        if (admit < 0 || slot == NULL) {
            refused(c, admit < 0 ? admit : -ENOSPC);
            return;
        }
        it = slot;
        memset(it, 0, sizeof *it);
        it->used = true;
        it->client = c;
        it->id = m->id;
    }
    it->icon = icon_get(m->icon[0] != '\0' ? m->icon : "app");
    char tip[GFX_TEXT_SAFE_SIZE(WM_TRAY_TIP_MAX)];
    gates_clean_text(m->tooltip, sizeof m->tooltip, tip, sizeof tip);
    if (tip[0] != '\0')
        snprintf(it->tooltip, sizeof it->tooltip, "%s: %s", c->program, tip);
    else
        snprintf(it->tooltip, sizeof it->tooltip, "%s", c->program);
    changed();
}

void tray_set_menu(struct client *c, const struct wm_tray_menu *m)
{
    struct tray_item *it = find(c, m->id);
    if (it == NULL)
        return;                         /* the icon first */
    int n = m->count > WM_TRAY_MENU_ITEMS ? WM_TRAY_MENU_ITEMS : (int)m->count;
    for (int i = 0; i < WM_TRAY_MENU_ITEMS; i++) {
        it->menu[i].flags = m->items[i].flags;
        /* cleaned as a title is (gates.h, TEXT) */
        gates_clean_text(m->items[i].label, sizeof m->items[i].label, it->menu[i].label,
                         sizeof it->menu[i].label);
    }
    it->menu_count = n;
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
